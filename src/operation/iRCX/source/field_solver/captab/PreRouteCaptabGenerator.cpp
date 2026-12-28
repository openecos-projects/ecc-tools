#include "PreRouteCaptabGenerator.hpp"

#include <omp.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <map>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <vector>

#include "CaptabCommon.hpp"
#include "CaptabSceneFactory.hpp"
#include "sfs/fdm/FDM2DSolver.hpp"

namespace ircx::field_solver {

namespace {

constexpr double kEps0FfPerUm = 8.8541878128e-3;
constexpr double kPi = 3.14159265358979323846;

struct StreamFormatGuard
{
  std::ostream& os;
  std::ios::fmtflags flags;
  std::streamsize precision;
  explicit StreamFormatGuard(std::ostream& s) : os(s), flags(s.flags()), precision(s.precision()) {}
  ~StreamFormatGuard()
  {
    os.flags(flags);
    os.precision(precision);
  }
};

std::string sanitizeProcessName(const std::string& raw)
{
  std::string out;
  std::string cur;
  auto flush = [&]() {
    if (cur.empty()) return;
    if (!out.empty()) out.push_back('_');
    out += cur;
    cur.clear();
  };
  for (unsigned char uc : raw) {
    const char c = static_cast<char>(uc);
    if (c == '_' || c == '-' || c == '/' || c == '\\' || std::isspace(uc)) {
      flush();
    } else if (uc >= 0x21 && uc <= 0x7E) {
      cur.push_back(c);
    }
  }
  flush();
  return out.empty() ? "UNKNOWN_PROCESS" : out;
}

double effectiveErInRange(const std::vector<sfs::DielectricLayer>& slabs, double z0, double z1, double bg_er)
{
  if (z1 <= z0) return 4.0;
  double inv_sum = 0.0;
  double cov = 0.0;
  for (const auto& s : slabs) {
    const double lo = std::max(z0, s.z0);
    const double hi = std::min(z1, s.z1);
    if (hi > lo) {
      const double dz = hi - lo;
      inv_sum += dz / std::max(1.0, s.er);
      cov += dz;
    }
  }
  if (cov < (z1 - z0)) {
    inv_sum += ((z1 - z0) - cov) / std::max(1.0, bg_er);
  }
  return (inv_sum > 0.0) ? ((z1 - z0) / inv_sum) : std::max(1.0, bg_er);
}

// First-principles coaxial pillar + corner-fringe via capacitance estimate (fF/cut).
double estimateViaCapFf(double area_um2, double height_um, double er_eff, double pitch_um)
{
  if (area_um2 <= 0.0 || height_um <= 0.0) return 0.0;
  const double side = std::sqrt(area_um2);
  const double r_eq = side / std::sqrt(kPi);
  const double r_out = std::max(2.0 * r_eq, pitch_um);
  const double c_cyl = 2.0 * kPi * kEps0FfPerUm * er_eff * height_um / std::log(r_out / r_eq);
  return 1.6 * c_cyl;
}

// High-precision lossless geometry formatter (preserves sub-nanometer knots without noisy trailing zeros).
std::string formatGeomUm(double val)
{
  std::ostringstream ss;
  ss << std::setprecision(10) << std::defaultfloat << val;
  return ss.str();
}

const char* plateCfgName(opencaptab::PlateCfg pc)
{
  switch (pc) {
    case opencaptab::PlateCfg::kOpen:
      return "open";
    case opencaptab::PlateCfg::kBelow:
      return "below";
    case opencaptab::PlateCfg::kAbove:
      return "above";
    case opencaptab::PlateCfg::kBoth:
      return "both";
  }
  return "open";
}

struct PreRouteSolveJob
{
  int layer_idx = 0;
  int width_idx = 0;
  int space_idx = 0;
  opencaptab::PlateCfg plate = opencaptab::PlateCfg::kOpen;
  double w_drawn = 0.0;
  double s_drawn = -1.0;  // < 0 denotes inf
  double w_phys = 0.0;
  double s_phys = -1.0;
  bool has_below = false;
  bool has_above = false;

  double c_total = 0.0;
  double c_ground = 0.0;
  double c_left = 0.0;
  double c_right = 0.0;
  double c_below = 0.0;
  double c_above = 0.0;
  double residual = 0.0;
  double charge_closure = 0.0;
};

using JobKey = std::tuple<int, int, int, opencaptab::PlateCfg>;

struct PreRoutePlan
{
  std::vector<std::vector<double>> layer_widths;
  std::vector<std::vector<double>> layer_spaces;
  std::vector<PreRouteSolveJob> jobs;
};

// Stage 1: Populate LAYER_RC metadata and enumerate all validated (layer, width, space, plate) solve jobs.
PreRoutePlan buildJobsAndLayerMeta(const FieldStack& stack,
                                   const PreRouteCaptabOptions& options,
                                   double hns,
                                   PreRouteCaptabData& out_data)
{
  const int n_layers = static_cast<int>(stack.routing_layers.size());
  PreRoutePlan plan;
  plan.layer_widths.resize(static_cast<std::size_t>(n_layers));
  plan.layer_spaces.resize(static_cast<std::size_t>(n_layers));
  out_data.metals.reserve(stack.routing_layers.size());

  for (int idx = 0; idx < n_layers; ++idx) {
    const FieldLayer& fl = stack.routing_layers[static_cast<std::size_t>(idx)];
    if (!(fl.wmin > 0.0 && fl.smin > 0.0)) {
      throw std::runtime_error("PreRouteCaptabGenerator: layer '" + fl.design_name + "' missing positive WMIN/SMIN");
    }
    if (options.require_resistance && !fl.r_sheet_ohm.has_value()) {
      throw std::runtime_error("PreRouteCaptabGenerator: layer '" + fl.design_name +
                               "' missing scalar sheet resistance (set require_resistance=false to allow 0)");
    }

    const double min_w_drawn = fl.wmin / hns;
    const double min_s_drawn = fl.smin / hns;
    const double r_etch_drawn = fl.resistive_etch / hns;
    if (!std::isfinite(r_etch_drawn) || min_w_drawn - 2.0 * r_etch_drawn <= 0.0) {
      throw std::runtime_error("PreRouteCaptabGenerator: invalid resistive etch on layer '" + fl.design_name + "'");
    }
    const double gap_below =
        (idx == 0) ? (stack.gate_plane.has_value() ? (fl.z0 - stack.gate_plane->z1) : fl.z0)
                   : (fl.z0 - stack.routing_layers[static_cast<std::size_t>(idx - 1)].z1);
    const double gap_above =
        (idx + 1 < n_layers) ? (stack.routing_layers[static_cast<std::size_t>(idx + 1)].z0 - fl.z1) : -1.0;

    opencaptab::MetalLayer ml;
    ml.name = fl.design_name;
    ml.min_w_um = min_w_drawn;
    ml.min_s_um = min_s_drawn;
    ml.gap_below_um = std::max(0.0, gap_below);
    ml.gap_above_um = gap_above;
    ml.r_sheet_ohm = fl.r_sheet_ohm.value_or(0.0);
    ml.crt1 = fl.crt1;
    ml.crt2 = fl.crt2;
    ml.r_etch_um = r_etch_drawn;
    out_data.metals.push_back(ml);

    std::vector<double> ws = options.full_widths
                                 ? std::vector<double>{min_w_drawn, 2.0 * min_w_drawn, 4.0 * min_w_drawn}
                                 : std::vector<double>{min_w_drawn, 2.0 * min_w_drawn};
    plan.layer_widths[static_cast<std::size_t>(idx)] = ws;

    std::vector<double> sps;
    sps.reserve(options.spacing_ratios.size() + 1);
    for (double r : options.spacing_ratios) {
      sps.push_back(r * min_s_drawn);
    }
    sps.push_back(-1.0);  // explicit isolated wire (inf)
    plan.layer_spaces[static_cast<std::size_t>(idx)] = sps;

    const double dw = options.bake_etch ? (-2.0 * fl.capacitive_etch) : 0.0;
    const bool can_have_above = (idx + 1 < n_layers);
    const bool can_have_below = (idx > 0) || stack.gate_plane.has_value();

    for (int wi = 0; wi < static_cast<int>(ws.size()); ++wi) {
      const double wd = ws[static_cast<std::size_t>(wi)];
      const double w_phys = wd * hns + dw;
      if (!(w_phys > 0.0)) {
        throw std::runtime_error("PreRouteCaptabGenerator: non-positive physical width after etch on " +
                                 fl.design_name);
      }
      if (options.apply_side_tangent && std::abs(fl.side_tangent) > 1e-7 &&
          !(w_phys - std::abs(fl.side_tangent) * fl.thickness() > 0.0)) {
        throw std::runtime_error("PreRouteCaptabGenerator: non-positive tapered width on " + fl.design_name);
      }

      for (int si = 0; si < static_cast<int>(sps.size()); ++si) {
        const double sd = sps[static_cast<std::size_t>(si)];
        const bool has_nb = (sd >= 0.0);
        const double s_phys = has_nb ? (sd * hns - dw) : -1.0;
        if (has_nb && !(s_phys > 0.0)) {
          throw std::runtime_error("PreRouteCaptabGenerator: non-positive physical spacing after etch on " +
                                   fl.design_name);
        }
        if (has_nb && options.apply_side_tangent && std::abs(fl.side_tangent) > 1e-7 &&
            !(s_phys - std::abs(fl.side_tangent) * fl.thickness() > 0.0)) {
          throw std::runtime_error("PreRouteCaptabGenerator: closed facing gap after side_tangent on " +
                                   fl.design_name);
        }

        for (opencaptab::PlateCfg pc : opencaptab::kAllPlateCfgs) {
          const bool want_below = (pc == opencaptab::PlateCfg::kBelow || pc == opencaptab::PlateCfg::kBoth);
          const bool want_above = (pc == opencaptab::PlateCfg::kAbove || pc == opencaptab::PlateCfg::kBoth);
          if ((want_below && !can_have_below) || (want_above && !can_have_above)) {
            continue;
          }

          PreRouteSolveJob j;
          j.layer_idx = idx;
          j.width_idx = wi;
          j.space_idx = si;
          j.plate = pc;
          j.w_drawn = wd;
          j.s_drawn = sd;
          j.w_phys = w_phys;
          j.s_phys = s_phys;
          j.has_below = want_below;
          j.has_above = want_above;
          plan.jobs.push_back(j);
        }
      }
    }
  }

  for (const auto& fv : stack.via_layers) {
    if (!fv.is_inter_routing) continue;
    const FieldLayer* lo = stack.findRoutingByProcessName(fv.lower_process_name);
    const FieldLayer* hi = stack.findRoutingByProcessName(fv.upper_process_name);
    if (lo == nullptr || hi == nullptr) continue;
    if (options.require_resistance && !fv.r_via_ohm.has_value()) {
      throw std::runtime_error("PreRouteCaptabGenerator: via '" + fv.design_name +
                               "' missing scalar resistance (set require_resistance=false to allow 0)");
    }

    opencaptab::ViaLayer vl;
    vl.name = fv.design_name;
    vl.from_layer = lo->design_name;
    vl.to_layer = hi->design_name;
    vl.r_via_ohm = fv.r_via_ohm.value_or(0.0);
    vl.crt1 = fv.crt1;
    vl.crt2 = fv.crt2;
    if (options.override_via_cap_ff.has_value()) {
      vl.c_via_ff = *options.override_via_cap_ff;
    } else {
      const double er_eff = effectiveErInRange(stack.dielectric_layers, fv.z0, fv.z1, stack.background_er);
      vl.c_via_ff = estimateViaCapFf(fv.area_um2, fv.height(), er_eff, hi->wmin + hi->smin);
    }
    out_data.vias.push_back(std::move(vl));
  }

  return plan;
}

// Stage 2: Solve all multi-plate 2D cross-sections in parallel with uniform symmetric Neumann domain.
void solveJobsParallel(const FieldStack& stack,
                       const PreRouteCaptabOptions& options,
                       const sfs::fdm::FDM2DConfig& worker_cfg,
                       double hns,
                       double plane_si,
                       const sfs::Box2D& domain_box,
                       std::vector<PreRouteSolveJob>& jobs)
{
  const int n_threads = std::max(1, options.num_threads);
  std::string first_error;

#pragma omp parallel num_threads(n_threads)
  {
    sfs::fdm::FDM2DSolver local_solver(worker_cfg);

#pragma omp for schedule(dynamic, 4)
    for (std::size_t i = 0; i < jobs.size(); ++i) {
      try {
        PreRouteSolveJob& j = jobs[i];
        const FieldLayer& master = stack.routing_layers[static_cast<std::size_t>(j.layer_idx)];

        std::optional<FieldReferencePlane> lo_ref;
        std::optional<FieldReferencePlane> hi_ref;
        if (j.has_below) {
          if (j.layer_idx > 0) {
            lo_ref = stack.routing_layers[static_cast<std::size_t>(j.layer_idx - 1)].asReferencePlane();
          } else if (stack.gate_plane.has_value()) {
            lo_ref = *stack.gate_plane;
          }
        }
        if (j.has_above) {
          hi_ref = stack.routing_layers[static_cast<std::size_t>(j.layer_idx + 1)].asReferencePlane();
        }

        CaptabSceneRequest req;
        req.master = &master;
        req.lower_plane = lo_ref ? &*lo_ref : nullptr;
        req.upper_plane = hi_ref ? &*hi_ref : nullptr;
        req.master_width_si_um = j.w_phys;
        req.left_gap_si_um = j.s_phys;
        req.right_gap_si_um = j.s_phys;
        req.plane_width_si_um = plane_si;
        req.separate_vertical_conductors = true;
        req.apply_side_tangent = options.apply_side_tangent;
        req.explicit_domain = domain_box;

        const BuiltCaptabScene2D built = CaptabSceneFactory::build(stack, req);
        const sfs::SolveResult res = local_solver.solve(built.scene, /*master_id=*/0);
        captab_common::verifyFdmSolveResult(res, master.design_name, "PreRouteCaptabGenerator");

        const double c_self_si = res.total_self_capacitance();
        const double c_left_si = (built.left_cond_id >= 0) ? res.coupling_capacitance(built.left_cond_id) : 0.0;
        const double c_right_si = (built.right_cond_id >= 0) ? res.coupling_capacitance(built.right_cond_id) : 0.0;
        const double c_below_si = (built.below_cond_id >= 0) ? res.coupling_capacitance(built.below_cond_id) : 0.0;
        const double c_above_si = (built.above_cond_id >= 0) ? res.coupling_capacitance(built.above_cond_id) : 0.0;
        const double c_gnd_raw_si = c_self_si - c_left_si - c_right_si - c_below_si - c_above_si;

        if (!std::isfinite(c_self_si) || !std::isfinite(c_gnd_raw_si) || c_gnd_raw_si < -1e-6) {
          throw std::runtime_error("PreRouteCaptabGenerator: invalid signed capacitance decomposition on " +
                                   master.design_name);
        }

        j.c_total = c_self_si * hns;
        j.c_ground = std::max(0.0, c_gnd_raw_si) * hns;
        j.c_left = c_left_si * hns;
        j.c_right = c_right_si * hns;
        j.c_below = c_below_si * hns;
        j.c_above = c_above_si * hns;
        j.residual = res.stats.achieved_error;
        j.charge_closure = res.stats.charge_closure_error;
      } catch (const std::exception& e) {
#pragma omp critical
        {
          if (first_error.empty()) first_error = e.what();
        }
      }
    }
  }
  if (!first_error.empty()) {
    throw std::runtime_error(first_error);
  }
}

// Stage 3: Build-time physics quality gate (symmetry, conservation, spacing monotonicity, plate ordering).
std::map<JobKey, const PreRouteSolveJob*> verifyPhysicalQualityGate(const PreRoutePlan& plan,
                                                                    PreRouteCaptabStats& stats)
{
  std::map<JobKey, const PreRouteSolveJob*> job_map;
  for (const auto& j : plan.jobs) {
    stats.max_residual = std::max(stats.max_residual, j.residual);
    stats.max_charge_closure = std::max(stats.max_charge_closure, j.charge_closure);
    stats.max_symmetry_err = std::max(stats.max_symmetry_err, std::abs(j.c_left - j.c_right));
    const double sum5 = j.c_ground + j.c_below + j.c_above + j.c_left + j.c_right;
    stats.max_conservation_err = std::max(stats.max_conservation_err, std::abs(j.c_total - sum5));
    job_map[{j.layer_idx, j.width_idx, j.space_idx, j.plate}] = &j;
  }

  int mono_tot_vio = 0;
  int mono_lat_vio = 0;
  int plate_ord_vio = 0;
  const int n_layers = static_cast<int>(plan.layer_widths.size());
  for (int l = 0; l < n_layers; ++l) {
    const int nw = static_cast<int>(plan.layer_widths[static_cast<std::size_t>(l)].size());
    const int ns = static_cast<int>(plan.layer_spaces[static_cast<std::size_t>(l)].size());
    for (int wi = 0; wi < nw; ++wi) {
      for (opencaptab::PlateCfg pc : opencaptab::kAllPlateCfgs) {
        for (int si = 0; si + 1 < ns; ++si) {
          auto it0 = job_map.find({l, wi, si, pc});
          auto it1 = job_map.find({l, wi, si + 1, pc});
          if (it0 == job_map.end() || it1 == job_map.end()) continue;
          if (it1->second->c_total > it0->second->c_total + 1e-4) mono_tot_vio++;
          if (it1->second->c_left > it0->second->c_left + 1e-6) mono_lat_vio++;
        }
      }
      for (int si = 0; si < ns; ++si) {
        auto open_it = job_map.find({l, wi, si, opencaptab::PlateCfg::kOpen});
        auto bot_it = job_map.find({l, wi, si, opencaptab::PlateCfg::kBelow});
        auto top_it = job_map.find({l, wi, si, opencaptab::PlateCfg::kAbove});
        auto both_it = job_map.find({l, wi, si, opencaptab::PlateCfg::kBoth});
        if (open_it != job_map.end() && bot_it != job_map.end() &&
            open_it->second->c_total > bot_it->second->c_total + 1e-4) plate_ord_vio++;
        if (open_it != job_map.end() && top_it != job_map.end() &&
            open_it->second->c_total > top_it->second->c_total + 1e-4) plate_ord_vio++;
        if (bot_it != job_map.end() && both_it != job_map.end() &&
            bot_it->second->c_total > both_it->second->c_total + 1e-4) plate_ord_vio++;
        if (top_it != job_map.end() && both_it != job_map.end() &&
            top_it->second->c_total > both_it->second->c_total + 1e-4) plate_ord_vio++;
      }
    }
  }

  if (mono_tot_vio > 0 || mono_lat_vio > 0 || plate_ord_vio > 0 ||
      stats.max_symmetry_err >= 1e-5 || stats.max_conservation_err >= 1e-5) {
    std::ostringstream msg;
    msg << "PreRouteCaptabGenerator: physical quality gate FAILED (mono_tot=" << mono_tot_vio
        << ", mono_lat=" << mono_lat_vio << ", plate_ord=" << plate_ord_vio
        << ", max_sym=" << stats.max_symmetry_err << ", max_cons=" << stats.max_conservation_err << ")";
    throw std::runtime_error(msg.str());
  }
  return job_map;
}

}  // namespace

PreRouteCaptabData PreRouteCaptabGenerator::generate(const FieldStack& stack,
                                                     const PreRouteCaptabOptions& options,
                                                     PreRouteCaptabStats* out_stats)
{
  const auto t0 = std::chrono::steady_clock::now();

  if (stack.routing_layers.empty()) {
    throw std::runtime_error("PreRouteCaptabGenerator: FieldStack contains no routing layers");
  }
  if (!(std::isfinite(options.plane_width_um) && options.plane_width_um > 0.0) ||
      !(std::isfinite(options.domain_half_width_um) && options.domain_half_width_um > 0.0)) {
    throw std::runtime_error("PreRouteCaptabGenerator: plane_width_um and domain_half_width_um must be positive");
  }
  captab_common::validateSpacingRatios(options.spacing_ratios, "PreRouteCaptabGenerator");
  if (options.override_via_cap_ff.has_value() &&
      (!std::isfinite(*options.override_via_cap_ff) || *options.override_via_cap_ff < 0.0)) {
    throw std::runtime_error("PreRouteCaptabGenerator: override_via_cap_ff must be finite and >= 0");
  }

  std::string proc_name;
  if (!options.process_name.empty()) {
    for (unsigned char uc : options.process_name) {
      if (std::isspace(uc) || uc < 0x21 || uc > 0x7E) {
        throw std::runtime_error("PreRouteCaptabGenerator: process_name must be a single printable ASCII token: " +
                                 options.process_name);
      }
    }
    proc_name = options.process_name;
  } else {
    proc_name = sanitizeProcessName(stack.technology_name);
  }

  const double hns = (options.apply_half_node_scale && stack.geometry_scale > 0.0) ? stack.geometry_scale : 1.0;
  if (!(hns > 0.0 && hns <= 1.0 + 1e-12)) {
    throw std::runtime_error("PreRouteCaptabGenerator: invalid geometry_scale");
  }

  const sfs::fdm::FDM2DConfig worker_cfg = captab_common::prepareWorkerFdmConfig(options.fdm_config);
  const double plane_si = options.plane_width_um * hns;

  double max_stack_z = 0.0;
  for (const auto& ml : stack.routing_layers) max_stack_z = std::max(max_stack_z, ml.z1);
  for (const auto& dl : stack.dielectric_layers) max_stack_z = std::max(max_stack_z, dl.z1);
  const double half_dom_x = std::max(options.domain_half_width_um, 0.5 * plane_si + 50.0);
  const sfs::Box2D domain_box{-half_dom_x, 0.0, +half_dom_x, max_stack_z + 50.0};

  PreRouteCaptabData result;
  result.process_name = proc_name;
  result.temp_c = stack.nominal_temperature_c;

  PreRoutePlan plan = buildJobsAndLayerMeta(stack, options, hns, result);
  solveJobsParallel(stack, options, worker_cfg, hns, plane_si, domain_box, plan.jobs);

  PreRouteCaptabStats stats;
  const auto job_map = verifyPhysicalQualityGate(plan, stats);

  // Stage 4: Assemble deterministic ordered layer tables.
  const int n_layers = static_cast<int>(stack.routing_layers.size());
  result.layer_tables.reserve(static_cast<std::size_t>(n_layers));
  std::size_t total_rows = 0;
  for (int l = 0; l < n_layers; ++l) {
    PreRouteLayerTable ltab;
    ltab.layer_name = result.metals[static_cast<std::size_t>(l)].name;
    const int nw = static_cast<int>(plan.layer_widths[static_cast<std::size_t>(l)].size());
    const int ns = static_cast<int>(plan.layer_spaces[static_cast<std::size_t>(l)].size());
    for (opencaptab::PlateCfg pc : opencaptab::kAllPlateCfgs) {
      if (job_map.count({l, 0, 0, pc}) == 0) continue;
      for (int wi = 0; wi < nw; ++wi) {
        for (int si = 0; si < ns; ++si) {
          const PreRouteSolveJob* j = job_map.at({l, wi, si, pc});
          ltab.rows.push_back({j->plate, j->w_drawn, j->s_drawn, j->c_ground, j->c_below, j->c_above,
                               0.5 * (j->c_left + j->c_right)});
        }
      }
    }
    total_rows += ltab.rows.size();
    result.layer_tables.push_back(std::move(ltab));
  }

  stats.total_rows = total_rows;
  stats.solved_patterns = plan.jobs.size();
  stats.elapsed_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  if (out_stats != nullptr) {
    *out_stats = stats;
  }
  return result;
}

void PreRouteCaptabGenerator::writeStream(const PreRouteCaptabData& data, std::ostream& os)
{
  StreamFormatGuard guard(os);

  os << "# OpenCapTab 1.0 | Units: um, fF/um, fF/cut, ohm/sq, ohm, C\n"
     << "FORMAT   OPEN_CAPTAB 1.0\n"
     << "PROCESS  " << data.process_name << "\n"
     << "TEMP_C   " << std::fixed << std::setprecision(1) << data.temp_c << "\n\n";

  os << "BEGIN LAYER_RC\n"
     << "  # METAL name       min_w       min_s   gap_below   gap_above    r_sheet         crt1         crt2      r_etch\n";
  for (const auto& ml : data.metals) {
    os << "  METAL " << std::left << std::setw(6) << ml.name << std::right << " " << std::setw(11)
       << formatGeomUm(ml.min_w_um) << " " << std::setw(11) << formatGeomUm(ml.min_s_um) << " " << std::setw(11)
       << formatGeomUm(ml.gap_below_um) << " " << std::setw(11)
       << (ml.gap_above_um < 0.0 ? std::string("open") : formatGeomUm(ml.gap_above_um)) << " " << std::fixed
       << std::setprecision(5) << std::setw(10) << ml.r_sheet_ohm << " " << std::scientific << std::setprecision(4)
       << std::setw(12) << ml.crt1 << " " << std::setw(12) << ml.crt2 << " " << std::setw(11)
       << formatGeomUm(ml.r_etch_um) << "\n";
  }

  os << "\n  # VIA name    from   to        r_via    c_via         crt1         crt2\n";
  for (const auto& v : data.vias) {
    os << "  VIA   " << std::left << std::setw(7) << v.name << " " << std::setw(6) << v.from_layer << " "
       << std::setw(6) << v.to_layer << std::right << std::fixed << std::setprecision(5) << " " << std::setw(8)
       << v.r_via_ohm << " " << std::setw(8) << v.c_via_ff << std::scientific << std::setprecision(4) << " "
       << std::setw(12) << v.crt1 << " " << std::setw(12) << v.crt2 << "\n";
  }
  os << "END LAYER_RC\n\n";

  os << "BEGIN PREROUTE_CAP_TABLE\n"
     << "  # c_total = c_ground + c_below + c_above + 2 * c_lateral (c_lateral is per-side)\n";
  for (const auto& lt : data.layer_tables) {
    os << "\n  LAYER " << lt.layer_name << "\n"
       << "    # plate        width        space   c_ground    c_below    c_above  c_lateral\n";
    for (const auto& r : lt.rows) {
      os << "    " << std::left << std::setw(7) << plateCfgName(r.plate) << std::right << " " << std::setw(12)
         << formatGeomUm(r.width_um) << " " << std::setw(12)
         << (r.space_um < 0.0 ? std::string("inf") : formatGeomUm(r.space_um)) << std::fixed << std::setprecision(6)
         << " " << std::setw(10) << r.c_ground << " " << std::setw(10) << r.c_below << " " << std::setw(10)
         << r.c_above << " " << std::setw(10) << r.c_lateral << "\n";
    }
    os << "  END LAYER\n";
  }
  os << "END PREROUTE_CAP_TABLE\n";
}

PreRouteCaptabStats PreRouteCaptabGenerator::generateToFile(const FieldStack& stack,
                                                            const PreRouteCaptabOptions& options,
                                                            const std::string& output_path)
{
  PreRouteCaptabStats stats;
  const PreRouteCaptabData data = generate(stack, options, &stats);

  std::ostringstream buffer;
  writeStream(data, buffer);
  const std::string content = buffer.str();

  // Full round-trip validation against standalone OpenCapTab 1.0 reader before publishing
  {
    std::istringstream verify_in(content);
    const opencaptab::OpenCapTab parsed = opencaptab::OpenCapTab::load(verify_in);
    if (parsed.metals().size() != data.metals.size() || parsed.vias().size() != data.vias.size() ||
        parsed.preroute_tables().size() != data.layer_tables.size()) {
      throw std::runtime_error("PreRouteCaptabGenerator: round-trip table structure mismatch");
    }
    for (std::size_t i = 0; i < data.metals.size(); ++i) {
      const double diff = std::abs(parsed.metals()[i].r_etch_um - data.metals[i].r_etch_um);
      if (diff > 1e-8 * std::max(1.0, std::abs(data.metals[i].r_etch_um))) {
        throw std::runtime_error("PreRouteCaptabGenerator: round-trip r_etch mismatch on " + data.metals[i].name);
      }
    }
    for (const auto& lt : data.layer_tables) {
      const auto& grid = parsed.preroute_tables().at(lt.layer_name);
      std::size_t parsed_rows = 0;
      for (const auto& [_, mat] : grid.plates) {
        for (const auto& row : mat) parsed_rows += row.size();
      }
      if (parsed_rows != lt.rows.size()) {
        throw std::runtime_error("PreRouteCaptabGenerator: round-trip row count mismatch on " + lt.layer_name);
      }
    }
  }

  captab_common::writeFileAtomically(output_path, content, "PreRouteCaptabGenerator");
  return stats;
}

}  // namespace ircx::field_solver
