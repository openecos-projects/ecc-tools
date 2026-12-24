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
#include <cstddef>
#include <span>
#include <stdexcept>

#include "CapLibrary.hpp"

namespace ircx::cap_v2 {

inline constexpr double kLogFloor = 1e-18;

inline double transformAxisCoord(double x, const AxisDef& axis)
{
  switch (axis.transform) {
    case AxisTransform::kLinear:
    case AxisTransform::kPiecewiseOffset:
      return x;
    case AxisTransform::kLog:
      return std::log(std::max(x, kLogFloor));
    case AxisTransform::kAsinh:
      return std::asinh(x / axis.scale);
  }
  return x;
}

struct AxisBracket
{
  std::size_t lo = 0;
  std::size_t hi = 0;
  double t = 0.0;  // Normalized position in transformed coordinate space, in [0, 1].
};

inline AxisBracket locateAxisBracket(const AxisDef& axis, double x)
{
  const auto& knots = axis.knots;
  const std::size_t n = knots.size();
  if (n <= 1 || x <= knots.front()) {
    return {0, 0, 0.0};
  }
  if (x >= knots.back()) {
    return {n - 1, n - 1, 0.0};
  }
  const auto it = std::lower_bound(knots.begin(), knots.end(), x);
  const std::size_t hi = static_cast<std::size_t>(it - knots.begin());
  if (knots[hi] == x) {
    return {hi, hi, 0.0};
  }
  const std::size_t lo = hi - 1;
  const double u0 = transformAxisCoord(knots[lo], axis);
  const double u1 = transformAxisCoord(knots[hi], axis);
  const double ux = transformAxisCoord(x, axis);
  const double denom = u1 - u0;
  const double t = (denom > 0.0) ? std::clamp((ux - u0) / denom, 0.0, 1.0) : 0.0;
  return {lo, hi, t};
}

namespace detail {

// Fritsch-Carlson monotone piecewise cubic Hermite (PCHIP) interior slope at knot i,
// given transformed knot intervals h_prev = u[i]-u[i-1], h_next = u[i+1]-u[i]
// and secant slopes d_prev, d_next.
inline double pchipInteriorSlope(double h_prev, double d_prev, double h_next, double d_next)
{
  if (d_prev == 0.0 || d_next == 0.0 || (d_prev > 0.0) != (d_next > 0.0)) {
    return 0.0;
  }
  const double w1 = 2.0 * h_next + h_prev;
  const double w2 = h_next + 2.0 * h_prev;
  return (w1 + w2) / (w1 / d_prev + w2 / d_next);
}

// Shape-preserving non-centered three-point endpoint slope for PCHIP.
inline double pchipEndpointSlope(double h0, double d0, double h1, double d1)
{
  double slope = ((2.0 * h0 + h1) * d0 - h0 * d1) / (h0 + h1);
  if ((slope > 0.0) != (d0 > 0.0) && slope != 0.0) {
    return 0.0;
  }
  if ((d0 > 0.0) != (d1 > 0.0) && std::abs(slope) > 3.0 * std::abs(d0)) {
    return 3.0 * d0;
  }
  return slope;
}

// Evaluate 1D Fritsch-Carlson PCHIP on interval [lo, lo + 1] at transformed coordinate u_x.
// Stencil values: y_m1 (at lo-1 if has_m1), y0 (at lo), y1 (at lo+1), y_p2 (at lo+2 if has_p2).
inline double evalPchipInterval(const AxisDef& axis, std::size_t lo, double ux, bool has_m1, double y_m1, double y0,
                                double y1, bool has_p2, double y_p2)
{
  const double u0 = transformAxisCoord(axis.knots[lo], axis);
  const double u1 = transformAxisCoord(axis.knots[lo + 1], axis);
  const double h = u1 - u0;
  if (!(h > 0.0)) {
    return y0;
  }
  const double d0 = (y1 - y0) / h;

  double m0 = d0;
  double m1 = d0;

  if (has_m1) {
    const double um1 = transformAxisCoord(axis.knots[lo - 1], axis);
    const double hm1 = u0 - um1;
    const double dm1 = (y0 - y_m1) / hm1;
    m0 = pchipInteriorSlope(hm1, dm1, h, d0);
  } else if (has_p2) {
    const double u2 = transformAxisCoord(axis.knots[lo + 2], axis);
    const double h1 = u2 - u1;
    const double d1 = (y_p2 - y1) / h1;
    m0 = pchipEndpointSlope(h, d0, h1, d1);
  }

  if (has_p2) {
    const double u2 = transformAxisCoord(axis.knots[lo + 2], axis);
    const double h1 = u2 - u1;
    const double d1 = (y_p2 - y1) / h1;
    m1 = pchipInteriorSlope(h, d0, h1, d1);
  } else if (has_m1) {
    const double um1 = transformAxisCoord(axis.knots[lo - 1], axis);
    const double hm1 = u0 - um1;
    const double dm1 = (y0 - y_m1) / hm1;
    m1 = pchipEndpointSlope(h, d0, hm1, dm1);
  }

  const double t = std::clamp((ux - u0) / h, 0.0, 1.0);
  const double t2 = t * t;
  const double t3 = t2 * t;
  const double h00 = 2.0 * t3 - 3.0 * t2 + 1.0;
  const double h10 = t3 - 2.0 * t2 + t;
  const double h01 = -2.0 * t3 + 3.0 * t2;
  const double h11 = t3 - t2;
  return h00 * y0 + h10 * h * m0 + h01 * y1 + h11 * h * m1;
}

inline bool isLogValueTransform(ValueTransform tr)
{
  return tr == ValueTransform::kLogPositive || tr == ValueTransform::kLogGeomNormalized;
}

}  // namespace detail

// Evaluate an arbitrary ND TensorTable at physical coordinates `coords` (length == table.dims()).
// Uses multilinear interpolation on kLinear axes and Fritsch-Carlson shape-preserving cubic Hermite
// (PCHIP) on the designated kPchip axis (at most one per tensor). Zero heap allocations.
inline void evaluateTensor(const CapLibrary& lib, const TensorTable& table, std::span<const double> coords,
                           std::span<double> out)
{
  const std::size_t nd = table.dims();
  const std::size_t nc = table.channels();
  if (coords.size() != nd || out.size() != nc) {
    throw std::invalid_argument("cap_v2::evaluateTensor: coordinate or output dimension mismatch");
  }
  if (nd == 0 || nd > kMaxTensorDims || nc == 0 || nc > kMaxTensorChannels) {
    throw std::invalid_argument("cap_v2::evaluateTensor: unsupported tensor dimensions");
  }

  std::array<std::size_t, kMaxTensorDims> strides{};
  std::size_t stride = nc;
  for (std::size_t d = nd; d-- > 0;) {
    strides[d] = stride;
    stride *= lib.axes[table.axis_ids[d]].knots.size();
  }

  std::array<AxisBracket, kMaxTensorDims> brackets{};
  std::size_t pchip_dim = kMaxTensorDims;
  for (std::size_t d = 0; d < nd; ++d) {
    const AxisDef& ax = lib.axes[table.axis_ids[d]];
    brackets[d] = locateAxisBracket(ax, coords[d]);
    if (ax.interp == AxisInterp::kPchip && brackets[d].lo != brackets[d].hi) {
      pchip_dim = d;
    }
  }

  // Gather all linear-interpolated axes (excluding the active PCHIP axis, if any).
  std::array<std::size_t, kMaxTensorDims> lin_dims{};
  std::size_t n_lin = 0;
  std::size_t fixed_offset = 0;
  for (std::size_t d = 0; d < nd; ++d) {
    if (d == pchip_dim) {
      continue;
    }
    if (brackets[d].lo == brackets[d].hi) {
      fixed_offset += brackets[d].lo * strides[d];
    } else {
      lin_dims[n_lin++] = d;
    }
  }

  auto eval_linear_slice = [&](std::size_t base_offset, std::array<double, kMaxTensorChannels>& slice_out,
                               std::array<bool, kMaxTensorChannels>& all_zero) {
    slice_out.fill(0.0);
    all_zero.fill(true);
    const std::size_t n_corners = std::size_t(1) << n_lin;
    for (std::size_t mask = 0; mask < n_corners; ++mask) {
      std::size_t off = base_offset;
      double weight = 1.0;
      for (std::size_t i = 0; i < n_lin; ++i) {
        const std::size_t d = lin_dims[i];
        const bool hi_bit = ((mask >> i) & 1u) != 0;
        off += (hi_bit ? brackets[d].hi : brackets[d].lo) * strides[d];
        weight *= hi_bit ? brackets[d].t : (1.0 - brackets[d].t);
      }
      for (std::size_t c = 0; c < nc; ++c) {
        const double raw = static_cast<double>(table.payload[off + c]);
        if (detail::isLogValueTransform(table.channel_transforms[c])) {
          if (raw > 0.0) {
            all_zero[c] = false;
          }
          slice_out[c] += weight * std::log(std::max(raw, kLogFloor));
        } else {
          all_zero[c] = false;
          slice_out[c] += weight * raw;
        }
      }
    }
  };

  if (pchip_dim == kMaxTensorDims) {
    std::array<double, kMaxTensorChannels> val{};
    std::array<bool, kMaxTensorChannels> all_zero{};
    eval_linear_slice(fixed_offset, val, all_zero);
    for (std::size_t c = 0; c < nc; ++c) {
      if (detail::isLogValueTransform(table.channel_transforms[c])) {
        out[c] = all_zero[c] ? 0.0 : std::exp(val[c]);
      } else {
        out[c] = val[c];
      }
    }
    return;
  }

  // Evaluate 2..4 slices along the active PCHIP axis (each slice already multilinearly reduced).
  const AxisDef& pax = lib.axes[table.axis_ids[pchip_dim]];
  const std::size_t lo = brackets[pchip_dim].lo;
  const std::size_t n_knots = pax.knots.size();
  const bool has_m1 = (lo > 0);
  const bool has_p2 = (lo + 2 < n_knots);
  const std::size_t pstride = strides[pchip_dim];

  std::array<double, kMaxTensorChannels> ym1{}, y0{}, y1{}, yp2{};
  std::array<bool, kMaxTensorChannels> zm1{}, z0{}, z1{}, zp2{};
  zm1.fill(true);
  zp2.fill(true);

  if (has_m1) {
    eval_linear_slice(fixed_offset + (lo - 1) * pstride, ym1, zm1);
  }
  eval_linear_slice(fixed_offset + lo * pstride, y0, z0);
  eval_linear_slice(fixed_offset + (lo + 1) * pstride, y1, z1);
  if (has_p2) {
    eval_linear_slice(fixed_offset + (lo + 2) * pstride, yp2, zp2);
  }

  const double ux = transformAxisCoord(coords[pchip_dim], pax);
  for (std::size_t c = 0; c < nc; ++c) {
    const bool is_log = detail::isLogValueTransform(table.channel_transforms[c]);
    if (is_log && z0[c] && z1[c]) {
      out[c] = 0.0;
      continue;
    }
    const double interp_val =
        detail::evalPchipInterval(pax, lo, ux, has_m1, ym1[c], y0[c], y1[c], has_p2, yp2[c]);
    out[c] = is_log ? std::exp(interp_val) : interp_val;
  }
}

}  // namespace ircx::cap_v2
