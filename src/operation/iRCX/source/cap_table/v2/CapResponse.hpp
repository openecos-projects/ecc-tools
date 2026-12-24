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
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>

#include "CapLibrary.hpp"
#include "TensorInterpolation.hpp"

namespace ircx::cap_v2 {

struct LateralNeighbor
{
  double width_um = 0.0;
  double gap_um = 0.0;
};

struct FiniteNeighbor
{
  std::uint16_t layer_idx = ContextId::kNone;
  double width_um = 0.0;
  double offset_um = 0.0;  // signed center_other - center_master (um)
};

struct BaseQuery
{
  ContextId context;
  double master_width_um = 0.0;
  std::optional<LateralNeighbor> left;
  std::optional<LateralNeighbor> right;
};

struct PairQuery
{
  ContextId context;  // master, lower, upper, other
  double master_width_um = 0.0;
  double other_width_um = 0.0;
  double offset_um = 0.0;  // signed center_other - center_master (um)
  std::optional<LateralNeighbor> left;
  std::optional<LateralNeighbor> right;
};

enum class QueryStatus : std::uint8_t
{
  kOk = 0,
  kMissingContext = 1,
  kInvalidGeometry = 2,
  kOutOfDomain = 3,
};

struct BaseCapResult
{
  QueryStatus status = QueryStatus::kOk;
  double c_ref = 0.0;
  double c_below = 0.0;
  double c_above = 0.0;
  double c_left = 0.0;
  double c_right = 0.0;

  double self() const { return c_ref + c_below + c_above + c_left + c_right; }
};

struct PairCapResult
{
  QueryStatus status = QueryStatus::kOk;
  double c_finite = 0.0;  // Mutual coupling master <-> finite conductor (fF/um)
  double d_ref = 0.0;     // Charge diverted from substrate
  double d_below = 0.0;   // Charge diverted from lower reference plane
  double d_above = 0.0;   // Charge diverted from upper reference plane
  double d_left = 0.0;    // Charge diverted from left lateral neighbor
  double d_right = 0.0;   // Charge diverted from right lateral neighbor
};

// Map non-negative center-to-center offset |d| into dimensionless piecewise coordinate xi >= 0:
//   Overlap region (|d| <= d2 = (W+V)/2): xi = |d| / d2  in [0, 1]
//   Gap region     (|d| >  d2):           xi = 1 + asinh((|d| - d2) / h)  > 1
inline double xiFromOffsetAbs(double abs_offset_um, double w_um, double v_um, double h_um)
{
  const double d2 = 0.5 * (w_um + v_um);
  const double d = std::max(0.0, abs_offset_um);
  if (d <= d2) {
    return (d2 > 0.0) ? (d / d2) : 0.0;
  }
  const double h = std::max(1e-4, h_um);
  return 1.0 + std::asinh((d - d2) / h);
}

inline double offsetAbsFromXi(double xi, double w_um, double v_um, double h_um)
{
  const double d2 = 0.5 * (w_um + v_um);
  const double x = std::max(0.0, xi);
  if (x <= 1.0) {
    return x * d2;
  }
  const double h = std::max(1e-4, h_um);
  return d2 + h * std::sinh(x - 1.0);
}

inline double xiFromSignedOffset(double signed_offset_um, double w_um, double v_um, double h_um)
{
  const double mag = xiFromOffsetAbs(std::abs(signed_offset_um), w_um, v_um, h_um);
  return (signed_offset_um < 0.0) ? -mag : mag;
}

inline double layerVerticalGap(const ProcessLayerMeta& a, const ProcessLayerMeta& b)
{
  return std::max(b.z0_um - a.z1_um, a.z0_um - b.z1_um);
}

// Evaluate base cross-section capacitance vector (fF/um) using post-etch physical coordinates:
//   C = A * W + F_iso(W) + dS_L(W, g_L, w_L) + dS_R(W, g_R, w_R) + J_LR(...)
// Structural zeros (absent lower/upper plane, absent left/right neighbor) are preserved exactly.
inline BaseCapResult evaluateBase(const CapLibrary& lib, const BaseQuery& q)
{
  BaseCapResult res;
  if (!std::isfinite(q.master_width_um) || q.master_width_um <= 0.0) {
    res.status = QueryStatus::kInvalidGeometry;
    return res;
  }
  auto valid_nb = [](const std::optional<LateralNeighbor>& nb) {
    return !nb.has_value() ||
           (std::isfinite(nb->width_um) && nb->width_um > 0.0 && std::isfinite(nb->gap_um) && nb->gap_um > 0.0);
  };
  if (!valid_nb(q.left) || !valid_nb(q.right)) {
    res.status = QueryStatus::kInvalidGeometry;
    return res;
  }

  ContextId base_ctx;
  base_ctx.master = q.context.master;
  base_ctx.lower = q.context.lower;
  base_ctx.upper = q.context.upper;

  const ContextAreaCoeff* area = lib.findAreaCoeff(base_ctx);
  const TensorTable* iso = lib.findTensor(ResponseKind::kIsolated, base_ctx);
  if (area == nullptr || iso == nullptr || iso->dims() != 1 || iso->channels() != 3) {
    res.status = QueryStatus::kMissingContext;
    return res;
  }

  const double w = q.master_width_um;
  std::array<double, 3> iso_f{};
  const std::array<double, 1> iso_coord{w};
  evaluateTensor(lib, *iso, iso_coord, iso_f);

  double c_ref = area->area_ref_ff_per_um2 * w + iso_f[0];
  double c_below = area->area_below_ff_per_um2 * w + iso_f[1];
  double c_above = area->area_above_ff_per_um2 * w + iso_f[2];
  double c_left = 0.0;
  double c_right = 0.0;

  const bool has_left = q.left.has_value() && q.left->gap_um <= lib.header.lateral_window_um;
  const bool has_right = q.right.has_value() && q.right->gap_um <= lib.header.lateral_window_um;

  if (has_left || has_right) {
    const TensorTable* side = lib.findTensor(ResponseKind::kLateralSide, base_ctx);
    if (side == nullptr || side->dims() != 3 || side->channels() != 4) {
      res.status = QueryStatus::kMissingContext;
      return res;
    }
    if (has_left) {
      std::array<double, 4> sl{};
      const std::array<double, 3> coord{w, q.left->gap_um, q.left->width_um};
      evaluateTensor(lib, *side, coord, sl);
      c_ref += sl[0];
      c_below += sl[1];
      c_above += sl[2];
      c_left = sl[3];
    }
    if (has_right) {
      std::array<double, 4> sr{};
      const std::array<double, 3> coord{w, q.right->gap_um, q.right->width_um};
      evaluateTensor(lib, *side, coord, sr);
      c_ref += sr[0];
      c_below += sr[1];
      c_above += sr[2];
      c_right = sr[3];
    }
  }

  if (has_left && has_right) {
    if (const TensorTable* joint = lib.findTensor(ResponseKind::kLateralInteraction, base_ctx)) {
      if (joint->channels() == 5 && (joint->dims() == 3 || joint->dims() == 5)) {
        std::array<double, 5> jv{};
        if (joint->dims() == 3) {
          const std::array<double, 3> coord{w, q.left->gap_um, q.right->gap_um};
          evaluateTensor(lib, *joint, coord, jv);
        } else {
          const std::array<double, 5> coord{w, q.left->gap_um, q.left->width_um, q.right->gap_um, q.right->width_um};
          evaluateTensor(lib, *joint, coord, jv);
        }
        c_ref += jv[0];
        c_below += jv[1];
        c_above += jv[2];
        c_left += jv[3];
        c_right += jv[4];
      }
    }
  }

  if (base_ctx.lower == ContextId::kSubstrate) c_below = 0.0;
  if (base_ctx.upper == ContextId::kOpen) c_above = 0.0;
  if (!has_left) c_left = 0.0;
  if (!has_right) c_right = 0.0;

  res.c_ref = std::max(0.0, c_ref);
  res.c_below = std::max(0.0, c_below);
  res.c_above = std::max(0.0, c_above);
  res.c_left = std::max(0.0, c_left);
  res.c_right = std::max(0.0, c_right);
  res.status = QueryStatus::kOk;
  return res;
}

// Evaluate cross-layer finite conductor coupling and charge redistribution (fF/um):
//   Pair(W, V, |xi|) + PairSide(W, V, xi_signed, g_s) + PairInteraction(|xi|, g_L, g_R)
// If `base_opt` is provided, applies physical conservation (0 <= D_i <= C_i_base and sum(D_i) <= C_f).
inline PairCapResult evaluateLayerPair(const CapLibrary& lib, const PairQuery& q,
                                       const BaseCapResult* base_opt = nullptr)
{
  PairCapResult res;
  if (q.context.master >= lib.layers.size() || q.context.other >= lib.layers.size() ||
      q.context.master == q.context.other || !std::isfinite(q.master_width_um) || q.master_width_um <= 0.0 ||
      !std::isfinite(q.other_width_um) || q.other_width_um <= 0.0 || !std::isfinite(q.offset_um)) {
    res.status = QueryStatus::kInvalidGeometry;
    return res;
  }

  ContextId pair_ctx;
  pair_ctx.master = q.context.master;
  pair_ctx.lower = q.context.lower;
  pair_ctx.upper = q.context.upper;
  pair_ctx.other = q.context.other;

  const TensorTable* pair_tbl = lib.findTensor(ResponseKind::kLayerPair, pair_ctx);
  if (pair_tbl == nullptr) {
    // Fallback to open-context pair tensor for non-adjacent spans (>= 2).
    ContextId open_ctx = pair_ctx;
    open_ctx.lower = ContextId::kSubstrate;
    open_ctx.upper = ContextId::kOpen;
    pair_tbl = lib.findTensor(ResponseKind::kLayerPair, open_ctx);
    if (pair_tbl == nullptr) {
      res.status = QueryStatus::kMissingContext;
      return res;
    }
    pair_ctx = open_ctx;
  }

  const double h = layerVerticalGap(lib.layers[q.context.master], lib.layers[q.context.other]);
  const double edge_gap = std::max(0.0, std::abs(q.offset_um) - 0.5 * (q.master_width_um + q.other_width_um));
  if (edge_gap > lib.header.lateral_window_um) {
    res.status = QueryStatus::kOk;
    return res;
  }

  const double xi_abs = xiFromOffsetAbs(std::abs(q.offset_um), q.master_width_um, q.other_width_um, h);
  const AxisDef& xi_axis = lib.axes[pair_tbl->axis_ids[2]];
  const double xi_max = xi_axis.knots.empty() ? xi_abs : xi_axis.knots.back();

  double tail_scale = 1.0;
  double xi_eval = xi_abs;
  if (xi_abs > xi_max) {
    xi_eval = xi_max;
    const double gap_max = std::max(0.0, offsetAbsFromXi(xi_max, q.master_width_um, q.other_width_um, h) -
                                             0.5 * (q.master_width_um + q.other_width_um));
    const double z_lo = (pair_ctx.lower == ContextId::kSubstrate) ? 0.0 : lib.layers[pair_ctx.lower].z1_um;
    if (pair_ctx.upper != ContextId::kOpen) {
      // Vertically confined parallel-plate waveguide: fundamental harmonic mode decays as exp(-pi * dgap / H).
      constexpr double kPi = 3.14159265358979323846;
      const double cavity_h = std::max(h, lib.layers[pair_ctx.upper].z0_um - z_lo);
      tail_scale = std::exp(-kPi * std::max(0.0, edge_gap - gap_max) / std::max(1e-4, cavity_h));
    } else {
      // Open-top half-space above ground plane at z_lo: 2D line-charge image Green's function decay.
      const double zm = std::max(1e-3, 0.5 * (lib.layers[pair_ctx.master].z0_um + lib.layers[pair_ctx.master].z1_um) - z_lo);
      const double zo = std::max(1e-3, 0.5 * (lib.layers[pair_ctx.other].z0_um + lib.layers[pair_ctx.other].z1_um) - z_lo);
      const double dz_diff = std::abs(zm - zo);
      const double dz_sum = zm + zo;
      auto img_green = [&](double dx) {
        const double r2_dir = dx * dx + dz_diff * dz_diff;
        const double r2_img = dx * dx + dz_sum * dz_sum;
        return 0.5 * std::log(std::max(1.0 + 1e-12, r2_img / std::max(1e-12, r2_dir)));
      };
      const double g0 = img_green(gap_max);
      const double g1 = img_green(edge_gap);
      tail_scale = (g0 > 0.0) ? std::clamp(g1 / g0, 0.0, 1.0) : 0.0;
    }
  }

  std::array<double, 4> pv{};
  const std::array<double, 3> pcoord{q.master_width_um, q.other_width_um, xi_eval};
  evaluateTensor(lib, *pair_tbl, pcoord, pv);

  // Analytical parallel-plate area extension when either wire exceeds the sampled pair width domain
  // and the two conductors overlap horizontally, preventing wide-bus mutual capacitance saturation.
  double wide_overlap_delta = 0.0;
  double extra_ov = 0.0;
  const AxisDef& w_axis = lib.axes[pair_tbl->axis_ids[0]];
  const AxisDef& v_axis = lib.axes[pair_tbl->axis_ids[1]];
  const double w_max = w_axis.knots.empty() ? q.master_width_um : w_axis.knots.back();
  const double v_max = v_axis.knots.empty() ? q.other_width_um : v_axis.knots.back();
  if ((q.master_width_um > w_max || q.other_width_um > v_max) && edge_gap == 0.0) {
    const double abs_off = std::abs(q.offset_um);
    const double ov_actual = std::max(
        0.0, std::min(0.5 * q.master_width_um, abs_off + 0.5 * q.other_width_um) -
                 std::max(-0.5 * q.master_width_um, abs_off - 0.5 * q.other_width_um));
    const double wc = std::min(q.master_width_um, w_max);
    const double vc = std::min(q.other_width_um, v_max);
    const double off_c = offsetAbsFromXi(xi_eval, wc, vc, h);
    const double ov_clamped =
        std::max(0.0, std::min(0.5 * wc, off_c + 0.5 * vc) - std::max(-0.5 * wc, off_c - 0.5 * vc));
    extra_ov = std::max(0.0, ov_actual - ov_clamped);
    if (extra_ov > 0.0) {
      double area_pair = 0.0;
      const bool other_above = lib.layers[pair_ctx.other].z0_um >= lib.layers[pair_ctx.master].z1_um;
      ContextId actx;
      actx.master = pair_ctx.master;
      actx.lower = other_above ? ContextId::kSubstrate : pair_ctx.other;
      actx.upper = other_above ? pair_ctx.other : ContextId::kOpen;
      if (const ContextAreaCoeff* ac = lib.findAreaCoeff(actx)) {
        area_pair = other_above ? ac->area_above_ff_per_um2 : ac->area_below_ff_per_um2;
      }
      if (area_pair > 0.0) {
        wide_overlap_delta = area_pair * extra_ov;
      }
    }
  }

  double c_f0 = std::max(0.0, pv[0]) * tail_scale + wide_overlap_delta;
  double d_ref = pv[1] * tail_scale;
  double d_below = pv[2] * tail_scale;
  double d_above = pv[3] * tail_scale;
  if (wide_overlap_delta > 0.0) {
    // Excess parallel-plate overlap shields the opposite vertical reference directly under/over the overlap.
    const bool other_above = lib.layers[pair_ctx.other].z0_um >= lib.layers[pair_ctx.master].z1_um;
    if (const ContextAreaCoeff* ac = lib.findAreaCoeff({pair_ctx.master, pair_ctx.lower, pair_ctx.upper})) {
      if (other_above) {
        if (pair_ctx.upper != ContextId::kOpen) {
          d_above += std::min(wide_overlap_delta, ac->area_above_ff_per_um2 * extra_ov);
        }
      } else if (pair_ctx.lower != ContextId::kSubstrate) {
        d_below += std::min(wide_overlap_delta, ac->area_below_ff_per_um2 * extra_ov);
      } else {
        d_ref += std::min(wide_overlap_delta, ac->area_ref_ff_per_um2 * extra_ov);
      }
    }
  }
  double d_left = 0.0;
  double d_right = 0.0;

  const bool has_left = q.left.has_value() && q.left->gap_um <= lib.header.lateral_window_um;
  const bool has_right = q.right.has_value() && q.right->gap_um <= lib.header.lateral_window_um;

  double rf_l = 1.0;
  double rf_r = 1.0;
  if ((has_left || has_right) && c_f0 > 0.0) {
    if (const TensorTable* pside = lib.findTensor(ResponseKind::kLayerPairSide, pair_ctx)) {
      if (pside->dims() == 4 && pside->channels() == 5) {
        if (has_left) {
          const double xi_l = xiFromSignedOffset(q.offset_um, q.master_width_um, q.other_width_um, h);
          std::array<double, 5> sv{};
          const std::array<double, 4> scoord{q.master_width_um, q.other_width_um, xi_l, q.left->gap_um};
          evaluateTensor(lib, *pside, scoord, sv);
          rf_l = std::clamp(sv[0], 0.0, 1.0);
          d_ref += sv[1] * tail_scale;
          d_below += sv[2] * tail_scale;
          d_above += sv[3] * tail_scale;
          d_left = sv[4] * tail_scale;
        }
        if (has_right) {
          // Mirror geometry so right neighbor becomes left neighbor: negate offset.
          const double xi_r = xiFromSignedOffset(-q.offset_um, q.master_width_um, q.other_width_um, h);
          std::array<double, 5> sv{};
          const std::array<double, 4> scoord{q.master_width_um, q.other_width_um, xi_r, q.right->gap_um};
          evaluateTensor(lib, *pside, scoord, sv);
          rf_r = std::clamp(sv[0], 0.0, 1.0);
          d_ref += sv[1] * tail_scale;
          d_below += sv[2] * tail_scale;
          d_above += sv[3] * tail_scale;
          d_right = sv[4] * tail_scale;
        }
      }
    }
  }

  double rf_total = rf_l * rf_r;
  if (has_left && has_right && c_f0 > 0.0) {
    if (const TensorTable* pboth = lib.findTensor(ResponseKind::kLayerPairInteraction, pair_ctx)) {
      if (pboth->dims() == 3 && pboth->channels() == 6) {
        const bool mirror = (q.offset_um < 0.0);
        const double gl = mirror ? q.right->gap_um : q.left->gap_um;
        const double gr = mirror ? q.left->gap_um : q.right->gap_um;
        std::array<double, 6> bv{};
        const std::array<double, 3> bcoord{xi_eval, gl, gr};
        evaluateTensor(lib, *pboth, bcoord, bv);
        rf_total = std::clamp(rf_total + bv[0], 0.0, 1.0);
        d_ref += bv[1] * tail_scale;
        d_below += bv[2] * tail_scale;
        d_above += bv[3] * tail_scale;
        d_left += (mirror ? bv[5] : bv[4]) * tail_scale;
        d_right += (mirror ? bv[4] : bv[5]) * tail_scale;
      }
    }
  }

  const double c_f = c_f0 * rf_total;
  if (pair_ctx.lower == ContextId::kSubstrate) d_below = 0.0;
  if (pair_ctx.upper == ContextId::kOpen) d_above = 0.0;
  if (!has_left) d_left = 0.0;
  if (!has_right) d_right = 0.0;

  d_ref = std::max(0.0, d_ref);
  d_below = std::max(0.0, d_below);
  d_above = std::max(0.0, d_above);
  d_left = std::max(0.0, d_left);
  d_right = std::max(0.0, d_right);

  if (base_opt != nullptr) {
    d_ref = std::min(d_ref, base_opt->c_ref);
    d_below = std::min(d_below, base_opt->c_below);
    d_above = std::min(d_above, base_opt->c_above);
    d_left = std::min(d_left, base_opt->c_left);
    d_right = std::min(d_right, base_opt->c_right);
  }
  const double d_sum = d_ref + d_below + d_above + d_left + d_right;
  if (d_sum > c_f && d_sum > 0.0) {
    const double s = c_f / d_sum;
    d_ref *= s;
    d_below *= s;
    d_above *= s;
    d_left *= s;
    d_right *= s;
  }

  res.c_finite = c_f;
  res.d_ref = d_ref;
  res.d_below = d_below;
  res.d_above = d_above;
  res.d_left = d_left;
  res.d_right = d_right;
  res.status = QueryStatus::kOk;
  return res;
}

// Apply a PairCapResult directly onto a BaseCapResult, returning the conserved total coupling C_f.
inline double applyPairRedistribution(BaseCapResult& base, const PairCapResult& pair)
{
  if (pair.status != QueryStatus::kOk) {
    return 0.0;
  }
  base.c_ref = std::max(0.0, base.c_ref - pair.d_ref);
  base.c_below = std::max(0.0, base.c_below - pair.d_below);
  base.c_above = std::max(0.0, base.c_above - pair.d_above);
  base.c_left = std::max(0.0, base.c_left - pair.d_left);
  base.c_right = std::max(0.0, base.c_right - pair.d_right);
  return pair.c_finite;
}

// Per-layer crossing retention factor R(coverage, pitch_over_h) in [0, 1].
inline double evaluateRetention(const CapLibrary& lib, std::uint16_t master, std::uint16_t cross_layer,
                                double coverage, double pitch_over_h = 1.5)
{
  const double c = std::clamp(coverage, 0.0, 1.0);
  if (c <= 0.0) return 0.0;
  if (c >= 1.0) return 1.0;
  ContextId ctx;
  ctx.master = master;
  ctx.other = cross_layer;
  ctx.lower = ContextId::kNone;
  ctx.upper = ContextId::kNone;
  const TensorTable* tbl = lib.findTensor(ResponseKind::kRetention, ctx);
  if (tbl == nullptr || tbl->dims() != 2 || tbl->channels() != 1) {
    return c;
  }
  double out = 1.0;
  const std::array<double, 2> coord{c, std::max(0.1, pitch_over_h)};
  evaluateTensor(lib, *tbl, coord, {&out, 1});
  return std::clamp(out, 0.0, 1.0);
}

// Per-layer single-screen corridor transmission factor T(coverage, pitch_over_h) in [0, 1].
inline double evaluateTransmission(const CapLibrary& lib, std::uint16_t layer_a, std::uint16_t layer_b,
                                   std::uint16_t screen, double coverage, double pitch_over_h = 1.5)
{
  const double c = std::clamp(coverage, 0.0, 1.0);
  if (c <= 0.0) return 1.0;
  if (c >= 1.0) return 0.0;
  const std::uint16_t lo = std::min(layer_a, layer_b);
  const std::uint16_t hi = std::max(layer_a, layer_b);
  ContextId ctx;
  ctx.master = lo;
  ctx.other = hi;
  ctx.screen1 = screen;
  ctx.lower = ContextId::kNone;
  ctx.upper = ContextId::kNone;
  const TensorTable* tbl = lib.findTensor(ResponseKind::kTransmission, ctx);
  if (tbl == nullptr || tbl->dims() != 2 || tbl->channels() != 1) {
    return (1.0 - c) / (1.0 + 3.5 * c);
  }
  double out = 1.0;
  const std::array<double, 2> coord{c, std::max(0.1, pitch_over_h)};
  evaluateTensor(lib, *tbl, coord, {&out, 1});
  return std::clamp(out, 0.0, 1.0);
}

// Two-screen corridor transmission combining per-layer single-screen curves with alignment-aware interaction.
// `alignment` in [0, 1]: 0 = staggered (max screening), 1 = aligned (min screening).
inline double evaluateTwoScreenTransmission(const CapLibrary& lib, std::uint16_t layer_a, std::uint16_t layer_b,
                                            std::uint16_t screen1, double cov1, std::uint16_t screen2, double cov2,
                                            double alignment = 0.5, double pitch_over_h = 1.5)
{
  const double c1 = std::clamp(cov1, 0.0, 1.0);
  const double c2 = std::clamp(cov2, 0.0, 1.0);
  if (c1 >= 1.0 || c2 >= 1.0) return 0.0;
  const double t1 = evaluateTransmission(lib, layer_a, layer_b, screen1, c1, pitch_over_h);
  const double t2 = evaluateTransmission(lib, layer_a, layer_b, screen2, c2, pitch_over_h);
  if (c1 <= 0.0) return t2;
  if (c2 <= 0.0) return t1;
  const double prod = t1 * t2;

  const std::uint16_t lo = std::min(layer_a, layer_b);
  const std::uint16_t hi = std::max(layer_a, layer_b);
  const bool swap_s = (screen1 > screen2);
  ContextId ctx;
  ctx.master = lo;
  ctx.other = hi;
  ctx.screen1 = swap_s ? screen2 : screen1;
  ctx.screen2 = swap_s ? screen1 : screen2;
  ctx.lower = ContextId::kNone;
  ctx.upper = ContextId::kNone;
  const TensorTable* tbl = lib.findTensor(ResponseKind::kTransmissionInteraction, ctx);
  if (tbl == nullptr || tbl->dims() != 3 || tbl->channels() != 1) {
    return std::clamp(prod, 0.0, 1.0);
  }
  double ratio = 1.0;
  const std::array<double, 3> coord{swap_s ? c2 : c1, swap_s ? c1 : c2, std::clamp(alignment, 0.0, 1.0)};
  evaluateTensor(lib, *tbl, coord, {&ratio, 1});
  return std::clamp(prod * ratio, 0.0, 1.0);
}

}  // namespace ircx::cap_v2
