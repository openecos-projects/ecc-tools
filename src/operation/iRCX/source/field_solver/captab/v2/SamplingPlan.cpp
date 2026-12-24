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
#include "SamplingPlan.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

#include "CharacterizationScene.hpp"

namespace ircx::field_solver::v2 {
namespace {

std::vector<double> dedupSorted(std::vector<double> values, double rel_tol = 1e-6)
{
  std::sort(values.begin(), values.end());
  std::vector<double> out;
  out.reserve(values.size());
  for (double v : values) {
    if (!std::isfinite(v) || v <= 0.0) continue;
    if (out.empty() || v > out.back() * (1.0 + rel_tol)) {
      out.push_back(v);
    }
  }
  return out;
}

std::vector<std::size_t> pickLogSubsetIndices(const std::vector<double>& full, std::size_t target_count)
{
  const std::size_t n = full.size();
  if (n <= target_count) {
    std::vector<std::size_t> all(n);
    for (std::size_t i = 0; i < n; ++i) all[i] = i;
    return all;
  }
  std::vector<std::size_t> picked;
  picked.reserve(target_count);
  picked.push_back(0);
  const double l0 = std::log(full.front());
  const double l1 = std::log(full.back());
  for (std::size_t k = 1; k + 1 < target_count; ++k) {
    const double target = l0 + (l1 - l0) * static_cast<double>(k) / static_cast<double>(target_count - 1);
    std::size_t best = 0;
    double best_d = 1e30;
    for (std::size_t i = 1; i + 1 < n; ++i) {
      const double d = std::abs(std::log(full[i]) - target);
      if (d < best_d) {
        best_d = d;
        best = i;
      }
    }
    if (best > picked.back()) {
      picked.push_back(best);
    }
  }
  if (picked.back() != n - 1) {
    picked.push_back(n - 1);
  }
  return picked;
}

std::vector<double> buildGapAxis(double smin, double window_um, const std::vector<double>& mults)
{
  std::vector<double> raw;
  raw.reserve(mults.size() + 2);
  for (double m : mults) {
    const double g = m * smin;
    if (g > 0.0 && g <= window_um * (1.0 + 1e-9)) {
      raw.push_back(std::min(g, window_um));
    }
  }
  if (raw.empty() || raw.back() < window_um * 0.99) {
    raw.push_back(window_um);
  }
  return dedupSorted(std::move(raw));
}

}  // namespace

LayerSamplingGrid buildLayerSamplingGrid(const FieldLayer& layer, double lateral_window_um, SamplingPreset preset)
{
  if (!(layer.wmin > 0.0 && layer.smin > 0.0 && lateral_window_um > 0.0)) {
    throw std::invalid_argument("v2::buildLayerSamplingGrid: invalid layer minimum dimensions or window");
  }
  const double wref = (layer.nominal_width > 0.0) ? std::min(layer.wmin, layer.nominal_width) : layer.wmin;
  const double wmax = std::max(8.0, 16.0 * wref);

  LayerSamplingGrid grid;
  std::vector<double> iso_w_mults;
  std::vector<double> gap_mults;
  std::vector<double> wn_mults;
  std::vector<double> pair_w_mults;
  std::vector<double> pair_side_w_mults;
  std::vector<double> pair_side_g_mults;
  std::vector<double> pair_both_g_mults;
  std::size_t joint_w_target = 4;
  std::size_t joint_g_target = 9;
  std::size_t joint_wn_target = 3;

  switch (preset) {
    case SamplingPreset::kAccurate:
      iso_w_mults = {0.5, 1.0, 1.5, 2.5, 4.5, 8.0, 16.0};
      gap_mults = {0.5, 1.0, 1.35, 1.85, 2.6, 3.8, 5.8, 9.0, 14.0, 24.0, 42.0, 80.0};
      wn_mults = {0.5, 1.0, 3.5, 14.0};
      pair_w_mults = {0.7, 1.0, 2.0, 5.0, 14.0};
      pair_side_w_mults = {1.0, 4.0};
      pair_side_g_mults = {1.0, 2.0, 4.5, 12.0, 40.0};
      pair_both_g_mults = {1.0, 2.5, 7.0, 24.0};
      joint_w_target = 4;
      joint_g_target = 9;
      joint_wn_target = 3;
      break;
    case SamplingPreset::kCompact:
      iso_w_mults = {0.5, 1.0, 1.75, 3.5, 8.0, 16.0};
      gap_mults = {0.5, 1.0, 1.5, 2.3, 3.8, 6.5, 12.0, 24.0, 50.0};
      wn_mults = {0.5, 1.0, 4.0, 14.0};
      pair_w_mults = {1.0, 2.2, 6.0, 14.0};
      pair_side_w_mults = {1.0, 4.0};
      pair_side_g_mults = {1.0, 2.2, 6.0, 20.0};
      pair_both_g_mults = {1.0, 3.0, 12.0};
      joint_w_target = 3;
      joint_g_target = 7;
      joint_wn_target = 3;
      break;
    case SamplingPreset::kFast:
      iso_w_mults = {0.5, 1.0, 2.5, 8.0, 16.0};
      gap_mults = {0.5, 1.0, 1.8, 3.5, 8.0, 20.0};
      wn_mults = {0.5, 1.0, 4.0};
      pair_w_mults = {1.0, 3.0, 10.0};
      pair_side_w_mults = {1.0, 4.0};
      pair_side_g_mults = {1.0, 3.0, 12.0};
      pair_both_g_mults = {1.0, 4.0, 16.0};
      joint_w_target = 3;
      joint_g_target = 5;
      joint_wn_target = 2;
      break;
  }

  auto scale_vec = [&](const std::vector<double>& mults, bool add_wmax) {
    std::vector<double> raw;
    for (double m : mults) raw.push_back(m * wref);
    if (add_wmax && wmax > raw.back() * 1.15) raw.push_back(wmax);
    return dedupSorted(std::move(raw));
  };

  grid.iso_master_widths = scale_vec(iso_w_mults, true);
  grid.side_master_widths = grid.iso_master_widths;
  grid.side_w_to_iso_indices.resize(grid.side_master_widths.size());
  for (std::size_t i = 0; i < grid.side_master_widths.size(); ++i) {
    grid.side_w_to_iso_indices[i] = i;
  }
  grid.side_gaps = buildGapAxis(layer.smin, lateral_window_um, gap_mults);
  grid.side_neighbor_widths = scale_vec(wn_mults, false);

  grid.joint_w_indices = pickLogSubsetIndices(grid.side_master_widths, joint_w_target);
  grid.joint_g_indices = pickLogSubsetIndices(grid.side_gaps, joint_g_target);
  grid.joint_wn_indices = pickLogSubsetIndices(grid.side_neighbor_widths, joint_wn_target);

  grid.pair_widths = scale_vec(pair_w_mults, false);
  grid.pair_side_widths = scale_vec(pair_side_w_mults, false);
  grid.pair_side_gaps = buildGapAxis(layer.smin, lateral_window_um, pair_side_g_mults);
  grid.pair_both_gaps = buildGapAxis(layer.smin, lateral_window_um, pair_both_g_mults);
  return grid;
}

GlobalPairAndScreenAxes buildGlobalPairAndScreenAxes(SamplingPreset preset)
{
  GlobalPairAndScreenAxes ax;
  switch (preset) {
    case SamplingPreset::kAccurate:
      ax.pair_xi_abs = {0.0, 0.35, 0.70, 1.0, 1.25, 1.60, 2.05, 2.55, 3.15, 3.85, 4.70, 5.75};
      // Asymmetric denser knots on negative (same-side) branch to resolve lateral-neighbor shadow transition.
      ax.pair_xi_signed = {-4.00, -3.00, -2.30, -1.80, -1.45, -1.20, -1.00, -0.65, -0.30, 0.0, 0.60, 1.25, 2.20, 3.70};
      ax.pair_both_xi_abs = {0.0, 0.55, 1.0, 1.45, 2.0, 2.8, 3.8};
      ax.retention_cov = {0.0, 0.10, 0.25, 0.45, 0.65, 0.85, 1.0};
      ax.transmission_cov = {0.0, 0.15, 0.35, 0.55, 0.75, 1.0};
      ax.pitch_over_h = {0.25, 0.75, 1.75, 4.0};
      ax.two_screen_cov = {0.0, 0.25, 0.50, 0.75};
      ax.two_screen_align = {0.0, 0.5, 1.0};
      break;
    case SamplingPreset::kCompact:
      ax.pair_xi_abs = {0.0, 0.50, 1.0, 1.40, 1.95, 2.65, 3.55, 4.60, 5.75};
      ax.pair_xi_signed = {-3.80, -2.60, -1.95, -1.50, -1.20, -1.00, -0.65, 0.0, 0.85, 1.80, 3.50};
      ax.pair_both_xi_abs = {0.0, 0.8, 1.45, 2.3, 3.6};
      ax.retention_cov = {0.0, 0.15, 0.35, 0.60, 0.85, 1.0};
      ax.transmission_cov = {0.0, 0.20, 0.45, 0.70, 1.0};
      ax.pitch_over_h = {0.25, 0.85, 2.20, 4.50};
      ax.two_screen_cov = {0.0, 0.25, 0.50, 0.75};
      ax.two_screen_align = {0.0, 0.5, 1.0};
      break;
    case SamplingPreset::kFast:
      ax.pair_xi_abs = {0.0, 0.50, 1.0, 1.55, 2.40, 3.60, 5.20};
      ax.pair_xi_signed = {-3.50, -2.20, -1.55, -1.25, -1.00, -0.60, 0.0, 1.0, 2.80};
      ax.pair_both_xi_abs = {0.0, 1.0, 1.6, 2.8};
      ax.retention_cov = {0.0, 0.25, 0.55, 0.85, 1.0};
      ax.transmission_cov = {0.0, 0.25, 0.60, 1.0};
      ax.pitch_over_h = {0.35, 1.40, 3.50};
      ax.two_screen_cov = {0.0, 0.30, 0.65};
      ax.two_screen_align = {0.0, 1.0};
      break;
  }
  return ax;
}

bool requires5DJointResidual(const FieldStack& stack, const cap_v2::ContextId& ctx, SamplingPreset preset)
{
  if (preset == SamplingPreset::kFast) {
    return false;
  }
  if (ctx.lower == cap_v2::ContextId::kSubstrate && ctx.upper == cap_v2::ContextId::kOpen) {
    return true;
  }
  const FieldLayer& m = stack.routing_layers.at(ctx.master);
  const double thick = std::max(1e-4, m.z1 - m.z0);
  const double h_eff = computeEffectiveElectricalHeight(stack, ctx);
  return (ctx.upper == cap_v2::ContextId::kOpen && h_eff > 3.0 * thick);
}

}  // namespace ircx::field_solver::v2
