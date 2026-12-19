#include "CaptabGenerator.hpp"

#include <omp.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iomanip>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <utility>

#include "CaptabCommon.hpp"
#include "CaptabSceneFactory.hpp"
#include "grid/PatternGrid.hpp"
#include "sfs/fdm/FDM2DSolver.hpp"

namespace ircx::field_solver {

namespace {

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

struct CanonicalTask
{
  std::size_t section_idx = 0;
  std::size_t left_idx = 0;
  std::size_t right_idx = 0;
  int master_idx = 0;
  int lower_idx = -1;
  int upper_idx = -1;
  double width_si = 0.0;
  double left_gap_si = -1.0;
  double right_gap_si = -1.0;
  double ground_si = 0.0;
  double left_si = 0.0;
  double right_si = 0.0;
  double ground_low_si = 0.0;
  double ground_high_si = 0.0;
  double residual = 0.0;
  double charge_closure = 0.0;
};

void buildSectionsAndTasks(const FieldStack& stack,
                           const CaptabOptions& options,
                           double scale,
                           std::vector<CaptabSection>& sections,
                           std::vector<CanonicalTask>& tasks)
{
  const int n_layers = static_cast<int>(stack.routing_layers.size());
  const std::size_t n_axis = 1 + options.spacing_ratios.size();

  for (int m = 0; m < n_layers; ++m) {
    const FieldLayer& ml = stack.routing_layers[static_cast<std::size_t>(m)];
    if (!(ml.nominal_width > 0.0 && ml.smin > 0.0)) {
      throw std::runtime_error("CaptabGenerator: routing layer '" + ml.design_name +
                               "' missing positive WMIN / SMIN in process file");
    }

    const double width_si = options.nominal_width_is_drawn ? (ml.nominal_width * scale) : ml.nominal_width;
    const double width_out = options.nominal_width_is_drawn ? ml.nominal_width : (ml.nominal_width / scale);

    std::vector<double> axis_si(n_axis, -1.0);
    std::vector<double> axis_out(n_axis, -1.0);
    for (std::size_t r_idx = 0; r_idx < options.spacing_ratios.size(); ++r_idx) {
      const double g_si = options.spacing_ratios[r_idx] * ml.smin;
      axis_si[1 + r_idx] = g_si;
      axis_out[1 + r_idx] = g_si / scale;
    }

    for (int b = -1; b < m; ++b) {
      for (int u = m; u < n_layers; ++u) {
        const std::size_t sec_idx = sections.size();
        CaptabSection sec;
        sec.master_layer = ml.design_name;
        sec.below_layer = (b < 0) ? "SUBSTRATE" : stack.routing_layers[static_cast<std::size_t>(b)].design_name;
        sec.above_layer = (u == m) ? "-" : stack.routing_layers[static_cast<std::size_t>(u)].design_name;
        sec.width = width_out;
        sec.rows.resize(n_axis * n_axis);

        for (std::size_t li = 0; li < n_axis; ++li) {
          for (std::size_t ri = 0; ri < n_axis; ++ri) {
            CaptabRowResult& row = sec.rows[li * n_axis + ri];
            row.left_gap = axis_out[li];
            row.right_gap = axis_out[ri];
          }
        }
        sections.push_back(std::move(sec));

        // Exploit 2D mirror symmetry: only solve canonical pairs (li <= ri)
        for (std::size_t li = 0; li < n_axis; ++li) {
          for (std::size_t ri = li; ri < n_axis; ++ri) {
            CanonicalTask task;
            task.section_idx = sec_idx;
            task.left_idx = li;
            task.right_idx = ri;
            task.master_idx = m;
            task.lower_idx = b;
            task.upper_idx = (u == m) ? -1 : u;
            task.width_si = width_si;
            task.left_gap_si = axis_si[li];
            task.right_gap_si = axis_si[ri];
            tasks.push_back(task);
          }
        }
      }
    }
  }
}

void solveCanonicalTasks(const FieldStack& stack,
                         const CaptabOptions& options,
                         const sfs::fdm::FDM2DConfig& worker_cfg,
                         double plane_si,
                         std::vector<CanonicalTask>& tasks)
{
  const int n_threads = std::max(1, options.num_threads);
  std::string first_error;

#pragma omp parallel num_threads(n_threads)
  {
    sfs::fdm::FDM2DSolver local_solver(worker_cfg);

#pragma omp for schedule(dynamic, 16)
    for (std::size_t i = 0; i < tasks.size(); ++i) {
      try {
        CanonicalTask& t = tasks[i];
        const FieldLayer& master = stack.routing_layers[static_cast<std::size_t>(t.master_idx)];
        std::optional<FieldReferencePlane> lo_ref;
        std::optional<FieldReferencePlane> hi_ref;
        if (t.lower_idx >= 0) {
          lo_ref = stack.routing_layers[static_cast<std::size_t>(t.lower_idx)].asReferencePlane();
        }
        if (t.upper_idx >= 0) {
          hi_ref = stack.routing_layers[static_cast<std::size_t>(t.upper_idx)].asReferencePlane();
        }

        CaptabSceneRequest req;
        req.master = &master;
        req.lower_plane = lo_ref ? &*lo_ref : nullptr;
        req.upper_plane = hi_ref ? &*hi_ref : nullptr;
        req.master_width_si_um = t.width_si;
        req.left_gap_si_um = t.left_gap_si;
        req.right_gap_si_um = t.right_gap_si;
        req.plane_width_si_um = plane_si;
        req.separate_vertical_conductors = false;
        req.apply_side_tangent = true;

        const BuiltCaptabScene2D built = CaptabSceneFactory::build(stack, req);

        sfs::SolveResult res;
        double g_lo = 0.0;
        double g_hi = 0.0;
        if (options.directional_ground) {
          std::vector<int> lateral_ids;
          if (built.left_cond_id >= 0) lateral_ids.push_back(built.left_cond_id);
          if (built.right_cond_id >= 0) lateral_ids.push_back(built.right_cond_id);
          sfs::fdm::DirectionalGroundResult2D dir =
              local_solver.solve_with_directional_ground(built.scene, /*master_id=*/0, lateral_ids, /*split_x=*/0.0);
          res = std::move(dir.solve);
          g_lo = dir.ground_low;
          g_hi = dir.ground_high;
        } else {
          res = local_solver.solve(built.scene, /*master_id=*/0);
        }

        captab_common::verifyFdmSolveResult(res, master.design_name, "CaptabGenerator");

        const double c_self = res.total_self_capacitance();
        const double c_left = (built.left_cond_id >= 0) ? res.coupling_capacitance(built.left_cond_id) : 0.0;
        const double c_right = (built.right_cond_id >= 0) ? res.coupling_capacitance(built.right_cond_id) : 0.0;
        const double c_gnd = std::max(0.0, c_self - c_left - c_right);
        if (!std::isfinite(c_gnd) || !std::isfinite(c_left) || !std::isfinite(c_right)) {
          throw std::runtime_error("CaptabGenerator: non-finite 2D FDM capacitance on layer " + master.design_name);
        }

        t.ground_si = c_gnd;
        t.left_si = (t.left_gap_si < 0.0) ? 0.0 : c_left;
        t.right_si = (t.right_gap_si < 0.0) ? 0.0 : c_right;
        t.residual = res.stats.achieved_error;
        t.charge_closure = res.stats.charge_closure_error;

        if (options.directional_ground) {
          if (!std::isfinite(g_lo) || !std::isfinite(g_hi) || g_lo < 0.0 || g_hi < 0.0) {
            throw std::runtime_error("CaptabGenerator: invalid directional ground on layer " + master.design_name);
          }
          const double g_sum = g_lo + g_hi;
          if (std::abs(g_sum - c_gnd) > 1e-6 * std::max(1.0, c_gnd)) {
            throw std::runtime_error("CaptabGenerator: directional ground sum mismatch on layer " + master.design_name);
          }
          if (g_sum > 0.0) {
            t.ground_low_si = g_lo * (c_gnd / g_sum);
            t.ground_high_si = std::max(0.0, c_gnd - t.ground_low_si);
          } else {
            t.ground_low_si = 0.5 * c_gnd;
            t.ground_high_si = 0.5 * c_gnd;
          }
        }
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

}  // namespace

std::vector<CaptabSection> CaptabGenerator::generateSections(const FieldStack& stack,
                                                             const CaptabOptions& options,
                                                             CaptabGenStats* out_stats)
{
  const auto t0 = std::chrono::steady_clock::now();

  if (stack.routing_layers.empty()) {
    throw std::runtime_error("CaptabGenerator: FieldStack contains no routing layers");
  }
  if (!(std::isfinite(options.plane_width_um) && options.plane_width_um > 0.0)) {
    throw std::runtime_error("CaptabGenerator: plane_width_um must be positive");
  }
  captab_common::validateSpacingRatios(options.spacing_ratios, "CaptabGenerator");

  const double scale = (options.apply_half_node_scale && stack.geometry_scale > 0.0) ? stack.geometry_scale : 1.0;
  const double plane_si = options.plane_width_um * scale;
  const sfs::fdm::FDM2DConfig worker_cfg = captab_common::prepareWorkerFdmConfig(options.fdm_config);
  const std::size_t n_axis = 1 + options.spacing_ratios.size();

  std::vector<CaptabSection> sections;
  std::vector<CanonicalTask> tasks;
  buildSectionsAndTasks(stack, options, scale, sections, tasks);
  solveCanonicalTasks(stack, options, worker_cfg, plane_si, tasks);

  // Scatter canonical solutions to full (li, ri) and mirror (ri, li) Cartesian entries
  double max_res = 0.0;
  double max_closure = 0.0;
  for (const CanonicalTask& t : tasks) {
    max_res = std::max(max_res, t.residual);
    max_closure = std::max(max_closure, t.charge_closure);
    CaptabSection& sec = sections[t.section_idx];
    const double g_out = t.ground_si * scale;
    const double l_out = t.left_si * scale;
    const double r_out = t.right_si * scale;
    const double gl_out = t.ground_low_si * scale;
    const double gh_out = t.ground_high_si * scale;

    CaptabRowResult& direct = sec.rows[t.left_idx * n_axis + t.right_idx];
    direct.ground = g_out;
    direct.left = l_out;
    direct.right = r_out;
    direct.has_directional_ground = options.directional_ground;
    direct.ground_low = gl_out;
    direct.ground_high = gh_out;

    if (t.left_idx != t.right_idx) {
      CaptabRowResult& mirror = sec.rows[t.right_idx * n_axis + t.left_idx];
      mirror.ground = g_out;
      mirror.left = r_out;
      mirror.right = l_out;
      mirror.has_directional_ground = options.directional_ground;
      mirror.ground_low = gh_out;
      mirror.ground_high = gl_out;
    }
  }

  std::size_t total_rows = 0;
  for (const auto& sec : sections) {
    total_rows += sec.rows.size();
  }
  if (out_stats != nullptr) {
    out_stats->total_rows = total_rows;
    out_stats->solved_patterns = tasks.size();
    out_stats->elapsed_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    out_stats->max_residual = max_res;
    out_stats->max_charge_closure = max_closure;
  }
  return sections;
}

void CaptabGenerator::writeStream(const std::vector<CaptabSection>& sections, std::ostream& os)
{
  StreamFormatGuard guard(os);
  for (const auto& sec : sections) {
    os << "P " << sec.master_layer << ' ' << sec.below_layer << ' ' << sec.above_layer << ' '
       << std::setprecision(12) << sec.width << '\n';
    for (const auto& r : sec.rows) {
      os << std::setprecision(12) << r.left_gap << ' ' << r.right_gap << ' ' << std::setprecision(15) << r.ground
         << ' ' << r.left << ' ' << r.right;
      if (r.has_directional_ground) {
        os << ' ' << r.ground_low << ' ' << r.ground_high;
      }
      os << '\n';
    }
  }
}

CaptabGenStats CaptabGenerator::generateToFile(const FieldStack& stack,
                                               const CaptabOptions& options,
                                               const std::string& output_path)
{
  CaptabGenStats stats;
  const std::vector<CaptabSection> sections = generateSections(stack, options, &stats);

  std::ostringstream buffer;
  writeStream(sections, buffer);
  const std::string content = buffer.str();

  // Validate against iRCX's authoritative PatternGrid parser in memory before publishing
  {
    std::istringstream verify_in(content);
    ircx::pattern::PatternGrid validator;
    validator.read(verify_in);
  }

  captab_common::writeFileAtomically(output_path, content, "CaptabGenerator");
  return stats;
}

}  // namespace ircx::field_solver
