// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the License at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "CharacterizationScene.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#include "CaptabCommon.hpp"
#include "sfs/core/SceneBuilder.hpp"
#include "sfs/fdm/FDM2DSolver.hpp"

namespace ircx::field_solver::v2 {
namespace {

constexpr double kEps0FfPerUm = 8.8541878128e-3;  // vacuum permittivity in fF/um

std::vector<sfs::DielectricLayer> clipDielectricSlabs(const std::vector<sfs::DielectricLayer>& slabs,
                                                      double z_lo, double z_hi)
{
  constexpr double kEps = 1e-9;
  std::vector<sfs::DielectricLayer> out;
  out.reserve(slabs.size());
  for (const auto& s : slabs) {
    const double a = std::max(s.z0, z_lo);
    const double b = std::min(s.z1, z_hi);
    if (b > a + kEps) {
      out.emplace_back(a, b, s.er);
    }
  }
  return out;
}

double seriesElectricalThickness(const FieldStack& stack, double z_lo, double z_hi)
{
  if (!(z_hi > z_lo)) {
    return 0.0;
  }
  double covered = 0.0;
  double d_el = 0.0;
  for (const auto& s : stack.dielectric_layers) {
    const double a = std::max(s.z0, z_lo);
    const double b = std::min(s.z1, z_hi);
    if (b > a) {
      const double dz = b - a;
      covered += dz;
      d_el += dz / std::max(1e-6, s.er);
    }
  }
  const double remainder = std::max(0.0, (z_hi - z_lo) - covered);
  if (remainder > 0.0) {
    d_el += remainder / std::max(1e-6, stack.background_er);
  }
  return d_el;
}

struct DomainHint
{
  bool active = false;
  double xmin = 0.0;
  double xmax = 0.0;
  double zmax = 0.0;
  double min_dim = 1.0;
};

SolvedBaseRow solveBaseInternal(const FieldStack& stack, const BaseSceneSpec& spec,
                                const sfs::fdm::FDM2DConfig& base_config, const DomainHint& hint,
                                const FieldLayer* finite_layer, double finite_w, double finite_offset,
                                double* out_c_finite)
{
  if (spec.master_idx >= stack.routing_layers.size() || !std::isfinite(spec.master_width_um) ||
      spec.master_width_um <= 0.0) {
    throw std::invalid_argument("v2::solveBaseScene: invalid master specification");
  }
  const FieldLayer& master = stack.routing_layers[spec.master_idx];
  const FieldLayer* lower_plane =
      (spec.lower_idx == cap_v2::ContextId::kSubstrate) ? nullptr : &stack.routing_layers.at(spec.lower_idx);
  const FieldLayer* upper_plane =
      (spec.upper_idx == cap_v2::ContextId::kOpen) ? nullptr : &stack.routing_layers.at(spec.upper_idx);

  const double mw = spec.master_width_um;
  double xmin = -0.5 * mw;
  double xmax = +0.5 * mw;
  double zmax_w = master.z1;
  double min_dim = std::min(mw, master.z1 - master.z0);

  if (spec.left.has_value()) {
    if (!(spec.left->width_um > 0.0 && spec.left->gap_um > 0.0)) {
      throw std::invalid_argument("v2::solveBaseScene: invalid left neighbor");
    }
    xmin = std::min(xmin, -0.5 * mw - spec.left->gap_um - spec.left->width_um);
    min_dim = std::min({min_dim, spec.left->width_um, spec.left->gap_um});
  }
  if (spec.right.has_value()) {
    if (!(spec.right->width_um > 0.0 && spec.right->gap_um > 0.0)) {
      throw std::invalid_argument("v2::solveBaseScene: invalid right neighbor");
    }
    xmax = std::max(xmax, +0.5 * mw + spec.right->gap_um + spec.right->width_um);
    min_dim = std::min({min_dim, spec.right->width_um, spec.right->gap_um});
  }
  if (finite_layer != nullptr) {
    xmin = std::min(xmin, finite_offset - 0.5 * finite_w);
    xmax = std::max(xmax, finite_offset + 0.5 * finite_w);
    zmax_w = std::max(zmax_w, finite_layer->z1);
    min_dim = std::min({min_dim, finite_w, finite_layer->z1 - finite_layer->z0});
  }
  if (hint.active) {
    xmin = std::min(xmin, hint.xmin);
    xmax = std::max(xmax, hint.xmax);
    zmax_w = std::max(zmax_w, hint.zmax);
    min_dim = std::min(min_dim, hint.min_dim);
  }

  double z_lo = 0.0;
  double z_hi = stack.dielectric_layers.empty() ? (zmax_w + 5.0) : stack.dielectric_layers.back().z1;
  if (lower_plane != nullptr) {
    const double pthick = lower_plane->z1 - lower_plane->z0;
    z_lo = std::max(lower_plane->z0, lower_plane->z1 - std::min(0.05, pthick));
  }
  if (upper_plane != nullptr) {
    const double pthick = upper_plane->z1 - upper_plane->z0;
    z_hi = std::min(upper_plane->z1, upper_plane->z0 + std::min(0.05, pthick));
  }

  const double active_z_span = std::max(0.5, zmax_w - z_lo);
  const double plane_ext = std::max(12.0, 3.0 * active_z_span);
  const double px0 = xmin - plane_ext;
  const double px1 = xmax + plane_ext;

  sfs::SceneBuilder2D builder(/*unit_to_um=*/1.0);
  builder.set_background_er(stack.background_er);
  const auto clipped = clipDielectricSlabs(stack.dielectric_layers, z_lo, z_hi);
  for (const auto& dl : clipped) {
    builder.add_dielectric_layer(dl.z0, dl.z1, dl.er);
  }

  if (lower_plane != nullptr || upper_plane != nullptr) {
    sfs::DomainBoundary2D bnd;
    bnd.xl = sfs::BoundaryMode::Open;
    bnd.xr = sfs::BoundaryMode::Open;
    bnd.zl = sfs::BoundaryMode::Grounded;
    bnd.zr = (upper_plane != nullptr) ? sfs::BoundaryMode::Grounded : sfs::BoundaryMode::Open;
    bnd.explicit_domain = sfs::Box2D(px0, z_lo, px1, z_hi);
    builder.set_boundary(bnd);
  } else if (hint.active) {
    sfs::DomainBoundary2D bnd;
    bnd.xl = sfs::BoundaryMode::Open;
    bnd.xr = sfs::BoundaryMode::Open;
    bnd.zl = sfs::BoundaryMode::Grounded;
    bnd.zr = sfs::BoundaryMode::Open;
    bnd.explicit_domain = sfs::Box2D(px0, z_lo, px1, z_hi);
    builder.set_boundary(bnd);
  } else {
    builder.set_boundary(sfs::DomainBoundary2D::chip_default());
  }

  auto add_wire = [&](const FieldLayer& layer, const std::string& name, double cx, double w) -> int {
    const int cid = builder.add_conductor(name);
    if (spec.apply_side_tangent && std::abs(layer.side_tangent) > 1e-7) {
      builder.add_trapezoid_box(cid, cx, w, layer.z0, layer.z1, layer.side_tangent, /*num_slices=*/3);
    } else {
      builder.add_box(cid, cx - 0.5 * w, layer.z0, cx + 0.5 * w, layer.z1);
    }
    return cid;
  };

  (void)add_wire(master, master.process_name, 0.0, mw);

  int left_id = -1;
  int right_id = -1;
  int finite_id = -1;
  int below_id = -1;
  int above_id = -1;
  if (spec.left.has_value()) {
    const double cx = -0.5 * mw - spec.left->gap_um - 0.5 * spec.left->width_um;
    left_id = add_wire(master, "left", cx, spec.left->width_um);
  }
  if (spec.right.has_value()) {
    const double cx = +0.5 * mw + spec.right->gap_um + 0.5 * spec.right->width_um;
    right_id = add_wire(master, "right", cx, spec.right->width_um);
  }
  if (finite_layer != nullptr) {
    finite_id = add_wire(*finite_layer, "finite", finite_offset, finite_w);
  }
  if (lower_plane != nullptr) {
    below_id = builder.add_conductor("below");
    builder.add_box(below_id, px0, z_lo, px1, lower_plane->z1);
  }
  if (upper_plane != nullptr) {
    above_id = builder.add_conductor("above");
    builder.add_box(above_id, px0, upper_plane->z0, px1, z_hi);
  }

  sfs::fdm::FDM2DConfig cfg = base_config;
  cfg.exec.num_threads = 1;
  cfg.grid.h_min = std::clamp(0.03 * min_dim, 0.0025, 0.025);
  cfg.grid.h_max = std::clamp((px1 - px0) / 60.0, 1.0, 10.0);
  if (cfg.grid.stretch_ratio <= 1.0) {
    cfg.grid.stretch_ratio = 1.25;
  }
  cfg.grid.open_padding_xy = std::max(cfg.grid.open_padding_xy, 5.0);
  cfg.grid.open_padding_z = std::max(cfg.grid.open_padding_z, 5.0);
  cfg.grid.coord_eps = 1e-6;
  cfg.validate();

  sfs::fdm::FDM2DSolver solver(cfg);
  const sfs::SolveResult res = solver.solve(std::move(builder).build(), /*master_id=*/0);
  captab_common::verifyFdmSolveResult(res, master.process_name, "CapLibraryBuilderV3");

  const auto& row = res.capacitances;
  if (row.empty() || !std::isfinite(row[0]) || row[0] <= 0.0) {
    throw std::runtime_error("v2::solveBaseScene: invalid self capacitance on " + master.process_name);
  }

  double sum_all = 0.0;
  for (double c : row) {
    if (!std::isfinite(c)) {
      throw std::runtime_error("v2::solveBaseScene: nonfinite Maxwell entry on " + master.process_name);
    }
    sum_all += c;
  }
  if (sum_all < -1e-4 * row[0]) {
    throw std::runtime_error("v2::solveBaseScene: negative reference ground exceeds tolerance on " +
                             master.process_name);
  }

  SolvedBaseRow out;
  out.c_ref = std::max(0.0, sum_all);
  out.c_left = (left_id >= 0) ? std::max(0.0, -row[static_cast<std::size_t>(left_id)]) : 0.0;
  out.c_right = (right_id >= 0) ? std::max(0.0, -row[static_cast<std::size_t>(right_id)]) : 0.0;
  out.c_below = (below_id >= 0) ? std::max(0.0, -row[static_cast<std::size_t>(below_id)]) : 0.0;
  out.c_above = (above_id >= 0) ? std::max(0.0, -row[static_cast<std::size_t>(above_id)]) : 0.0;
  out.achieved_error = res.stats.achieved_error;
  out.charge_closure_error = res.stats.charge_closure_error;
  if (out_c_finite != nullptr) {
    *out_c_finite = (finite_id >= 0) ? std::max(0.0, -row[static_cast<std::size_t>(finite_id)]) : 0.0;
  }
  return out;
}

double solvePeriodicCoupling(const FieldStack& stack, double pitch, double z_lo, double z_hi,
                             const std::function<void(sfs::SceneBuilder2D&)>& populate,
                             const sfs::fdm::FDM2DConfig& base_config, int target_cond_id, const std::string& tag,
                             double* max_res, double* max_closure)
{
  sfs::SceneBuilder2D builder(/*unit_to_um=*/1.0);
  builder.set_background_er(stack.background_er);
  for (const auto& dl : clipDielectricSlabs(stack.dielectric_layers, z_lo, z_hi)) {
    builder.add_dielectric_layer(dl.z0, dl.z1, dl.er);
  }
  sfs::DomainBoundary2D bnd;
  bnd.xl = sfs::BoundaryMode::Neumann;
  bnd.xr = sfs::BoundaryMode::Neumann;
  bnd.zl = sfs::BoundaryMode::Grounded;
  bnd.zr = sfs::BoundaryMode::Grounded;
  bnd.explicit_domain = sfs::Box2D(-0.5 * pitch, z_lo, +0.5 * pitch, z_hi);
  builder.set_boundary(bnd);
  populate(builder);

  sfs::fdm::FDM2DConfig cfg = base_config;
  cfg.exec.num_threads = 1;
  cfg.grid.h_min = std::clamp(0.02 * std::min(pitch, z_hi - z_lo), 0.0025, 0.02);
  cfg.grid.h_max = std::clamp(pitch / 24.0, 0.02, 0.5);
  cfg.grid.stretch_ratio = 1.2;
  cfg.grid.coord_eps = 1e-6;
  cfg.validate();

  sfs::fdm::FDM2DSolver solver(cfg);
  const sfs::SolveResult res = solver.solve(std::move(builder).build(), /*master_id=*/0);
  captab_common::verifyFdmSolveResult(res, tag, "CapLibraryBuilderV3");
  if (max_res != nullptr) *max_res = std::max(*max_res, res.stats.achieved_error);
  if (max_closure != nullptr) *max_closure = std::max(*max_closure, res.stats.charge_closure_error);
  if (target_cond_id < 0 || static_cast<std::size_t>(target_cond_id) >= res.capacitances.size()) {
    throw std::runtime_error("v2::solvePeriodicCoupling: invalid target conductor id");
  }
  return std::max(0.0, -res.capacitances[static_cast<std::size_t>(target_cond_id)]);
}

void addGratingBars(sfs::SceneBuilder2D& builder, int cid, double pitch, double coverage, double shift_frac,
                    double z0, double z1)
{
  const double c = std::clamp(coverage, 0.0, 1.0);
  if (c <= 0.0) return;
  const double half_p = 0.5 * pitch;
  const double w = c * pitch;
  // Center of bar wrapped into [-half_p, +half_p], split across periodic boundary if needed.
  double cx = std::fmod(shift_frac, 1.0);
  if (cx < 0.0) cx += 1.0;
  cx = (cx - 0.5) * pitch;  // shift_frac=0.5 -> cx=0, shift_frac=0 -> cx=-half_p
  double x0 = cx - 0.5 * w;
  double x1 = cx + 0.5 * w;
  auto add_clipped = [&](double a, double b) {
    const double lo = std::max(-half_p, a);
    const double hi = std::min(+half_p, b);
    if (hi > lo + 1e-7) {
      builder.add_box(cid, lo, z0, hi, z1);
    }
  };
  add_clipped(x0, x1);
  if (x0 < -half_p) add_clipped(x0 + pitch, x1 + pitch);
  if (x1 > +half_p) add_clipped(x0 - pitch, x1 - pitch);
}

}  // namespace

double computeParallelPlateCoeff(const FieldStack& stack, double z_lo, double z_hi)
{
  const double d_el = seriesElectricalThickness(stack, z_lo, z_hi);
  return (d_el > 0.0) ? (kEps0FfPerUm / d_el) : 0.0;
}

cap_v2::ContextAreaCoeff computeContextAreaCoeff(const FieldStack& stack, const cap_v2::ContextId& ctx)
{
  if (ctx.master >= stack.routing_layers.size()) {
    throw std::invalid_argument("v2::computeContextAreaCoeff: master index out of range");
  }
  const FieldLayer& m = stack.routing_layers[ctx.master];
  cap_v2::ContextAreaCoeff ac;
  ac.context.master = ctx.master;
  ac.context.lower = ctx.lower;
  ac.context.upper = ctx.upper;

  if (ctx.lower == cap_v2::ContextId::kSubstrate) {
    ac.area_ref_ff_per_um2 = computeParallelPlateCoeff(stack, 0.0, m.z0);
    ac.area_below_ff_per_um2 = 0.0;
  } else {
    const FieldLayer& lo = stack.routing_layers.at(ctx.lower);
    ac.area_ref_ff_per_um2 = 0.0;
    ac.area_below_ff_per_um2 = computeParallelPlateCoeff(stack, lo.z1, m.z0);
  }

  if (ctx.upper == cap_v2::ContextId::kOpen) {
    ac.area_above_ff_per_um2 = 0.0;
  } else {
    const FieldLayer& hi = stack.routing_layers.at(ctx.upper);
    ac.area_above_ff_per_um2 = computeParallelPlateCoeff(stack, m.z1, hi.z0);
  }
  return ac;
}

double computeEffectiveElectricalHeight(const FieldStack& stack, const cap_v2::ContextId& ctx)
{
  const FieldLayer& m = stack.routing_layers.at(ctx.master);
  const double d_lo = (ctx.lower == cap_v2::ContextId::kSubstrate)
                          ? seriesElectricalThickness(stack, 0.0, m.z0)
                          : seriesElectricalThickness(stack, stack.routing_layers.at(ctx.lower).z1, m.z0);
  if (ctx.upper == cap_v2::ContextId::kOpen) {
    return d_lo;
  }
  const double d_hi = seriesElectricalThickness(stack, m.z1, stack.routing_layers.at(ctx.upper).z0);
  if (d_lo <= 0.0) return d_hi;
  if (d_hi <= 0.0) return d_lo;
  return 1.0 / (1.0 / d_lo + 1.0 / d_hi);
}

SolvedBaseRow solveBaseScene(const FieldStack& stack, const BaseSceneSpec& spec,
                             const sfs::fdm::FDM2DConfig& base_config)
{
  return solveBaseInternal(stack, spec, base_config, DomainHint{}, nullptr, 0.0, 0.0, nullptr);
}

SolvedPairRow solvePairScene(const FieldStack& stack, const PairSceneSpec& spec,
                             const sfs::fdm::FDM2DConfig& base_config)
{
  if (spec.other_idx >= stack.routing_layers.size() || spec.other_idx == spec.base.master_idx ||
      !(spec.other_width_um > 0.0) || !std::isfinite(spec.offset_um)) {
    throw std::invalid_argument("v2::solvePairScene: invalid finite conductor spec");
  }
  const FieldLayer& master = stack.routing_layers.at(spec.base.master_idx);
  const FieldLayer& other = stack.routing_layers[spec.other_idx];

  DomainHint hint;
  hint.active = true;
  hint.xmin = std::min(-0.5 * spec.base.master_width_um, spec.offset_um - 0.5 * spec.other_width_um);
  hint.xmax = std::max(+0.5 * spec.base.master_width_um, spec.offset_um + 0.5 * spec.other_width_um);
  hint.zmax = std::max(master.z1, other.z1);
  hint.min_dim = std::min({spec.base.master_width_um, master.z1 - master.z0, spec.other_width_um, other.z1 - other.z0});

  SolvedPairRow out;
  out.base = solveBaseInternal(stack, spec.base, base_config, hint, nullptr, 0.0, 0.0, nullptr);
  out.with_finite = solveBaseInternal(stack, spec.base, base_config, hint, &other, spec.other_width_um, spec.offset_um,
                                      &out.c_finite);
  out.achieved_error = std::max(out.base.achieved_error, out.with_finite.achieved_error);
  out.charge_closure_error = std::max(out.base.charge_closure_error, out.with_finite.charge_closure_error);
  return out;
}

double solveRetentionFactor(const FieldStack& stack, std::uint16_t master_idx, std::uint16_t cross_idx,
                            double coverage, double pitch_over_h, const sfs::fdm::FDM2DConfig& base_config,
                            double* max_res, double* max_closure)
{
  const double c = std::clamp(coverage, 0.0, 1.0);
  if (c <= 0.0) return 0.0;
  if (c >= 1.0) return 1.0;

  const FieldLayer& m = stack.routing_layers.at(master_idx);
  const FieldLayer& p = stack.routing_layers.at(cross_idx);
  const bool cross_below = (p.z1 <= m.z0);
  const double h = cross_below ? (m.z0 - p.z1) : (p.z0 - m.z1);
  if (!(h > 0.0)) return c;
  const double pitch = std::max(0.05, pitch_over_h * h);
  const double half_p = 0.5 * pitch;

  // Bounded periodic cell extending slightly beyond the crossing layer to give far ground behind the grating.
  const double z_lo = cross_below ? std::max(0.0, p.z0 - std::max(0.5, 2.0 * h))
                                  : std::max(0.0, m.z0 - std::min(0.05, m.z1 - m.z0));
  const double z_hi = cross_below ? std::min(stack.dielectric_layers.back().z1, m.z1 + std::min(0.05, m.z1 - m.z0))
                                  : std::min(stack.dielectric_layers.back().z1, p.z1 + std::max(0.5, 2.0 * h));

  auto build_cell = [&](double cov, sfs::SceneBuilder2D& b) {
    const int c_master = b.add_conductor("master");
    b.add_box(c_master, -half_p, m.z0, +half_p, m.z1);
    const int c_cross = b.add_conductor("cross");
    addGratingBars(b, c_cross, pitch, cov, /*shift_frac=*/0.5, p.z0, p.z1);
  };

  const double c_solid = solvePeriodicCoupling(stack, pitch, z_lo, z_hi,
                                               [&](sfs::SceneBuilder2D& b) { build_cell(1.0, b); }, base_config, 1,
                                               m.process_name + "_ret_solid", max_res, max_closure);
  if (!(c_solid > 0.0)) return c;
  const double c_grat = solvePeriodicCoupling(stack, pitch, z_lo, z_hi,
                                              [&](sfs::SceneBuilder2D& b) { build_cell(c, b); }, base_config, 1,
                                              m.process_name + "_ret", max_res, max_closure);
  return std::clamp(c_grat / c_solid, 0.0, 1.0);
}

double solveTransmissionFactor(const FieldStack& stack, std::uint16_t layer_a, std::uint16_t layer_b,
                               std::uint16_t screen1_idx, double cov1, std::uint16_t screen2_idx, double cov2,
                               double alignment, double pitch_over_h, const sfs::fdm::FDM2DConfig& base_config,
                               double* max_res, double* max_closure)
{
  const double c1 = std::clamp(cov1, 0.0, 1.0);
  const double c2 = (screen2_idx == cap_v2::ContextId::kNone) ? 0.0 : std::clamp(cov2, 0.0, 1.0);
  if (c1 >= 1.0 || c2 >= 1.0) return 0.0;
  if (c1 <= 0.0 && c2 <= 0.0) return 1.0;

  const FieldLayer& lo = stack.routing_layers.at(std::min(layer_a, layer_b));
  const FieldLayer& hi = stack.routing_layers.at(std::max(layer_a, layer_b));
  const double h = hi.z0 - lo.z1;
  if (!(h > 0.0)) return 1.0;

  const double pitch = std::max(0.08, pitch_over_h * h);
  const double half_p = 0.5 * pitch;
  const double z_lo = std::max(lo.z0, lo.z1 - std::min(0.05, lo.z1 - lo.z0));
  const double z_hi = std::min(hi.z1, hi.z0 + std::min(0.05, hi.z1 - hi.z0));

  auto build_open = [&](sfs::SceneBuilder2D& b) {
    const int ca = b.add_conductor("lo");
    b.add_box(ca, -half_p, z_lo, +half_p, lo.z1);
    const int cb = b.add_conductor("hi");
    b.add_box(cb, -half_p, hi.z0, +half_p, z_hi);
  };
  const double c_open =
      solvePeriodicCoupling(stack, pitch, z_lo, z_hi, build_open, base_config, 1, lo.process_name + "_tra_open",
                            max_res, max_closure);
  if (!(c_open > 0.0)) return 0.0;

  const FieldLayer& s1 = stack.routing_layers.at(screen1_idx);
  const FieldLayer* s2 =
      (screen2_idx == cap_v2::ContextId::kNone) ? nullptr : &stack.routing_layers.at(screen2_idx);
  // alignment = 1.0 -> shift2 = 0.5 (aligned with shift1=0.5); alignment = 0.0 -> shift2 = 0.0 (staggered by pitch/2).
  const double shift2 = 0.5 * std::clamp(alignment, 0.0, 1.0);

  auto build_screened = [&](sfs::SceneBuilder2D& b) {
    build_open(b);
    if (c1 > 0.0) {
      const int cs1 = b.add_conductor("s1");
      addGratingBars(b, cs1, pitch, c1, /*shift_frac=*/0.5, s1.z0, s1.z1);
    }
    if (s2 != nullptr && c2 > 0.0) {
      const int cs2 = b.add_conductor("s2");
      addGratingBars(b, cs2, pitch, c2, shift2, s2->z0, s2->z1);
    }
  };
  const double c_scr =
      solvePeriodicCoupling(stack, pitch, z_lo, z_hi, build_screened, base_config, 1, lo.process_name + "_tra",
                            max_res, max_closure);
  return std::clamp(c_scr / c_open, 0.0, 1.0);
}

}  // namespace ircx::field_solver::v2
