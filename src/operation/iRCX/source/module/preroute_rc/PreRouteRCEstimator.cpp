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
#include "PreRouteRCEstimator.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "preroute/OpenCapTab.hpp"

namespace ircx {
namespace {

using opencaptab::PlateCfg;

constexpr std::size_t kOpen = static_cast<std::size_t>(PlateCfg::kOpen);
constexpr std::size_t kBelow = static_cast<std::size_t>(PlateCfg::kBelow);
constexpr std::size_t kAbove = static_cast<std::size_t>(PlateCfg::kAbove);
constexpr std::size_t kBoth = static_cast<std::size_t>(PlateCfg::kBoth);

struct Cap4
{
  double ground = 0.0;
  double below = 0.0;
  double above = 0.0;
  double lateral = 0.0;

  [[nodiscard]] double total() const noexcept { return ground + below + above + 2.0 * lateral; }
  [[nodiscard]] bool isFinite() const noexcept { return std::isfinite(ground) && std::isfinite(below) && std::isfinite(above) && std::isfinite(lateral); }
};

inline Cap4 lerpCap(const Cap4& a, const Cap4& b, double t) noexcept
{
  return {
      a.ground + t * (b.ground - a.ground),
      a.below + t * (b.below - a.below),
      a.above + t * (b.above - a.above),
      a.lateral + t * (b.lateral - a.lateral),
  };
}

inline double clamp01PreserveNaN(double x) noexcept
{
  return x < 0.0 ? 0.0 : (x > 1.0 ? 1.0 : x);
}

enum class ShieldMode : std::uint8_t
{
  kZero = 0,
  kFixedOne = 1,
  kGrating = 2,
};

struct ShieldGeom
{
  ShieldMode mode = ShieldMode::kZero;
  double w_over_p = 0.0;
  double alpha = 0.0;

  static ShieldGeom grating(const WireRule& neighbor, double gap)
  {
    const double ratio = neighbor.width_um / neighbor.pitch_um;
    const double alpha = gap / (neighbor.width_um + gap);
    if (!std::isfinite(ratio) || !std::isfinite(alpha)) {
      throw std::invalid_argument("PreRouteRCEstimator: non-finite grating geometry");
    }
    return {ShieldMode::kGrating, ratio, alpha};
  }

  [[nodiscard]] double eval(double u_neighbor) const noexcept
  {
    if (mode == ShieldMode::kZero) {
      return 0.0;
    }
    if (mode == ShieldMode::kFixedOne) {
      return 1.0;
    }
    const double u = clamp01PreserveNaN(u_neighbor);
    if (std::isnan(u)) {
      return u;
    }
    const double d = clamp01PreserveNaN(w_over_p * u);
    return d / std::max(1e-9, d + (1.0 - d) * alpha);
  }
};

struct CompiledRule
{
  double r_ohm_per_um = 0.0;
  Cap4 cap[4][5];  // [plate][spacing_knot: 0..3 finite, 4 inf]
  ShieldGeom lower;
  ShieldGeom upper;
};

struct LayerGrid
{
  std::vector<double> widths_um;
  std::vector<double> inv_spaces;  // Ascending, inv_spaces.front() == 0.0 (s = inf)
  std::array<bool, 4> has_plate = {false, false, false, false};
  std::array<std::vector<std::vector<Cap4>>, 4> plates;  // [plate][w_idx][inv_s_idx]
};

LayerGrid compileGrid(const opencaptab::LayerCapGrid& source, const std::string& layer)
{
  // OpenCapTab guarantees a rectangular grid with an open plate and an explicit inf knot.
  const bool has_below = source.plates.contains(PlateCfg::kBelow);
  const bool has_above = source.plates.contains(PlateCfg::kAbove);
  if (source.plates.contains(PlateCfg::kBoth) != (has_below && has_above)) {
    throw std::runtime_error("PreRouteRCEstimator: inconsistent plate configuration on layer '" + layer + "'");
  }

  auto requireZero = [&](double& value, const char* context) {
    if (value > 1e-6) {
      throw std::runtime_error(std::string("PreRouteRCEstimator: non-zero ") + context + " in layer " + layer);
    }
    value = 0.0;
  };

  LayerGrid grid;
  grid.widths_um = source.widths_um;
  grid.inv_spaces = source.inv_spaces;
  for (const auto& [plate, rows] : source.plates) {
    const auto index = static_cast<std::size_t>(plate);
    grid.has_plate[index] = true;
    auto& mat = grid.plates[index];
    mat.reserve(rows.size());
    for (const auto& entries : rows) {
      auto& row = mat.emplace_back();
      row.reserve(entries.size());
      for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto& entry = entries[i];
        Cap4 cap{entry.c_ground, entry.c_below, entry.c_above, entry.c_lateral};
        if (grid.inv_spaces[i] == 0.0) {
          requireZero(cap.lateral, "c_lateral at inf spacing");
        }
        if (plate == PlateCfg::kOpen || plate == PlateCfg::kAbove) {
          requireZero(cap.below, "c_below without lower plate");
        }
        if (plate == PlateCfg::kOpen || plate == PlateCfg::kBelow) {
          requireZero(cap.above, "c_above without upper plate");
        }
        row.push_back(cap);
      }
    }
  }
  return grid;
}

Cap4 interpSpacingRow(const std::vector<double>& inv_spaces, const std::vector<Cap4>& row, double q_inv_s) noexcept
{
  if (q_inv_s <= inv_spaces.front()) {
    return row.front();
  }
  if (q_inv_s >= inv_spaces.back()) {
    return row.back();
  }
  const auto it = std::upper_bound(inv_spaces.begin(), inv_spaces.end(), q_inv_s);
  const auto hi = static_cast<std::size_t>(it - inv_spaces.begin());
  const std::size_t lo = hi - 1;
  const double t = (q_inv_s - inv_spaces[lo]) / (inv_spaces[hi] - inv_spaces[lo]);
  return lerpCap(row[lo], row[hi], t);
}

// Query or extrapolate (for w > w_max using isolated-wire common area slopes) a single plate entry.
Cap4 evalPlate(const LayerGrid& grid, std::size_t plate, double width_um, double space_um)
{
  const auto& ws = grid.widths_um;
  const auto& mat = grid.plates[plate];
  const double q_inv_s = std::isinf(space_um) ? 0.0 : (1.0 / space_um);
  constexpr double kRelTol = 1e-9;

  if (width_um < ws.front() * (1.0 - kRelTol)) {
    throw std::invalid_argument("PreRouteRCEstimator: width_um is below characterized minimum width");
  }
  if (width_um <= ws.front()) {
    return interpSpacingRow(grid.inv_spaces, mat.front(), q_inv_s);
  }
  if (width_um <= ws.back() * (1.0 + kRelTol)) {
    if (width_um >= ws.back()) {
      return interpSpacingRow(grid.inv_spaces, mat.back(), q_inv_s);
    }
    const auto it = std::upper_bound(ws.begin(), ws.end(), width_um);
    const auto hi = static_cast<std::size_t>(it - ws.begin());
    const std::size_t lo = hi - 1;
    const double t = (width_um - ws[lo]) / (ws[hi] - ws[lo]);
    return lerpCap(interpSpacingRow(grid.inv_spaces, mat[lo], q_inv_s), interpSpacingRow(grid.inv_spaces, mat[hi], q_inv_s), t);
  }

  // Controlled wide-wire extrapolation (w > w_max): C(w, s) = A*w + F(s).
  // Derive common nonnegative area slopes from isolated entries (inv_spaces[0] == 0.0)
  // and freeze lateral coupling so spacing monotonicity is preserved identically.
  if (ws.size() < 2) {
    throw std::invalid_argument("PreRouteRCEstimator: cannot extrapolate wide wire with single width knot");
  }
  const std::size_t i1 = ws.size() - 1;
  const std::size_t i0 = i1 - 1;
  const double inv_dw = 1.0 / (ws[i1] - ws[i0]);
  const Cap4& iso0 = mat[i0].front();
  const Cap4& iso1 = mat[i1].front();
  const double ag = std::max(0.0, (iso1.ground - iso0.ground) * inv_dw);
  const double ab = std::max(0.0, (iso1.below - iso0.below) * inv_dw);
  const double aa = std::max(0.0, (iso1.above - iso0.above) * inv_dw);

  const double dw = width_um - ws[i1];
  Cap4 out = interpSpacingRow(grid.inv_spaces, mat[i1], q_inv_s);
  out.ground += dw * ag;
  out.below += dw * ab;
  out.above += dw * aa;
  return out;
}

double tempFactor(double crt1, double crt2, double dt, const char* ctx)
{
  const double f = 1.0 + dt * (crt1 + dt * crt2);
  if (!std::isfinite(f) || f <= 0.0) {
    throw std::invalid_argument(std::string("PreRouteRCEstimator: non-positive temperature factor in ") + ctx);
  }
  return f;
}

}  // namespace

struct PreRouteRCEstimator::Impl
{
  double cluster_gamma = 1.0;
  std::size_t num_metals = 0;
  std::map<std::string, std::uint32_t, std::less<>> metal_index;
  std::map<std::string, std::uint32_t, std::less<>> via_index;
  std::vector<CompiledRule> rules;
  std::vector<ViaRC> vias;
  std::vector<std::optional<ViaId>> adjacent_vias;
};

PreRouteRCEstimator::PreRouteRCEstimator(std::unique_ptr<const Impl> impl) noexcept : _impl(std::move(impl))
{
}
PreRouteRCEstimator::~PreRouteRCEstimator() = default;
PreRouteRCEstimator::PreRouteRCEstimator(PreRouteRCEstimator&&) noexcept = default;
PreRouteRCEstimator& PreRouteRCEstimator::operator=(PreRouteRCEstimator&&) noexcept = default;

PreRouteRCEstimator PreRouteRCEstimator::load(const std::string& captab_path, double temp_c, std::span<const WireRule> overrides,
                                              std::span<const WireRule> extra, double cluster_gamma)
{
  std::ifstream in(captab_path);
  if (!in) {
    throw std::runtime_error("PreRouteRCEstimator: cannot open file: " + captab_path);
  }
  return load(in, temp_c, overrides, extra, cluster_gamma);
}

PreRouteRCEstimator PreRouteRCEstimator::load(std::istream& in, double temp_c, std::span<const WireRule> overrides, std::span<const WireRule> extra,
                                              double cluster_gamma)
{
  if (!std::isfinite(temp_c)) {
    throw std::invalid_argument("PreRouteRCEstimator: temp_c must be finite");
  }
  if (!std::isfinite(cluster_gamma) || cluster_gamma <= 0.0) {
    throw std::invalid_argument("PreRouteRCEstimator: cluster_gamma must be finite and > 0");
  }

  const auto tab = opencaptab::OpenCapTab::load(in);
  const auto& metals = tab.metals();
  const std::size_t n_metals = metals.size();
  auto impl = std::make_unique<Impl>();
  impl->cluster_gamma = cluster_gamma;
  impl->num_metals = n_metals;

  // Build nominal rules (one per metal) and apply sparse overrides.
  std::vector<LayerGrid> grids;
  grids.reserve(n_metals);
  std::vector<WireRule> nominal(n_metals);
  for (std::size_t m = 0; m < n_metals; ++m) {
    const auto& ml = metals[m];
    const auto index = static_cast<std::uint32_t>(m);
    impl->metal_index.emplace(ml.name, index);
    grids.push_back(compileGrid(tab.preroute_tables().at(ml.name), ml.name));
    nominal[m] = WireRule{index, ml.min_w_um, ml.min_s_um, ml.min_w_um + ml.min_s_um};
  }
  std::vector<bool> seen_override(n_metals, false);
  for (const auto& ov : overrides) {
    if (ov.metal >= n_metals) {
      throw std::invalid_argument("PreRouteRCEstimator: override metal index out of range");
    }
    if (seen_override[ov.metal]) {
      throw std::invalid_argument("PreRouteRCEstimator: duplicate override for metal index");
    }
    seen_override[ov.metal] = true;
    nominal[ov.metal] = ov;
  }

  // Validate all rules upfront (nominal + extra).
  auto validateRule = [&](const WireRule& r) {
    if (r.metal >= n_metals) {
      throw std::invalid_argument("PreRouteRCEstimator: WireRule metal index out of range");
    }
    if (!std::isfinite(r.width_um) || r.width_um <= 0.0 || !std::isfinite(r.first_gap_um) || r.first_gap_um <= 0.0 || !std::isfinite(r.pitch_um)
        || r.pitch_um <= 0.0) {
      throw std::invalid_argument("PreRouteRCEstimator: WireRule dimensions must be finite and > 0");
    }
  };
  for (const auto& r : nominal) {
    validateRule(r);
  }
  for (const auto& r : extra) {
    validateRule(r);
  }

  // Precompute per-metal temperature-adjusted sheet resistance and neighbor shielding geometry.
  const double dt = temp_c - tab.corner_temp_c();
  std::vector<double> r_sheet_t(n_metals, 0.0);
  std::vector<ShieldGeom> lower_shield(n_metals);
  std::vector<ShieldGeom> upper_shield(n_metals);

  for (std::size_t m = 0; m < n_metals; ++m) {
    const auto& ml = metals[m];
    const auto& grid = grids[m];
    r_sheet_t[m] = ml.r_sheet_ohm * tempFactor(ml.crt1, ml.crt2, dt, ml.name.c_str());

    if (grid.has_plate[kBelow]) {
      if (m == 0) {
        lower_shield[m].mode = ShieldMode::kFixedOne;  // Gate plane beneath bottom metal.
      } else {
        lower_shield[m] = ShieldGeom::grating(nominal[m - 1], ml.gap_below_um);
      }
    }
    if (grid.has_plate[kAbove] && m + 1 < n_metals && ml.gap_above_um >= 0.0) {
      upper_shield[m] = ShieldGeom::grating(nominal[m + 1], ml.gap_above_um);
    }
  }

  auto compileRule = [&](const WireRule& r) -> CompiledRule {
    const auto m = r.metal;
    const auto& grid = grids[m];
    const double w_eff = r.width_um - 2.0 * metals[m].r_etch_um;
    if (!std::isfinite(w_eff)) {
      throw std::invalid_argument("PreRouteRCEstimator: non-finite effective wire width on " + metals[m].name);
    }
    if (w_eff <= 0.0) {
      throw std::invalid_argument("PreRouteRCEstimator: non-positive effective wire width on " + metals[m].name);
    }
    CompiledRule cr;
    cr.r_ohm_per_um = r_sheet_t[m] / w_eff;
    if (!std::isfinite(cr.r_ohm_per_um)) {
      throw std::invalid_argument("PreRouteRCEstimator: non-finite wire resistance on " + metals[m].name);
    }
    cr.lower = lower_shield[m];
    cr.upper = upper_shield[m];

    const std::array<double, 5> spaces = {
        r.first_gap_um,
        r.first_gap_um + r.pitch_um,
        r.first_gap_um + 2.0 * r.pitch_um,
        r.first_gap_um + 3.0 * r.pitch_um,
        std::numeric_limits<double>::infinity(),
    };

    const bool hb = grid.has_plate[kBelow];
    const bool ha = grid.has_plate[kAbove];
    const bool is_extrap = (r.width_um > grid.widths_um.back() * (1.0 + 1e-9));

    for (std::size_t k = 0; k < 5; ++k) {
      const Cap4 c_open = evalPlate(grid, kOpen, r.width_um, spaces[k]);
      const Cap4 c_below = hb ? evalPlate(grid, kBelow, r.width_um, spaces[k]) : c_open;
      const Cap4 c_above = ha ? evalPlate(grid, kAbove, r.width_um, spaces[k]) : c_open;
      const Cap4 c_both = (hb && ha) ? evalPlate(grid, kBoth, r.width_um, spaces[k]) : (hb ? c_below : c_above);

      if (!c_open.isFinite() || !c_below.isFinite() || !c_above.isFinite() || !c_both.isFinite()) {
        throw std::invalid_argument("PreRouteRCEstimator: non-finite wire capacitance on " + metals[m].name);
      }
      if (is_extrap) {
        constexpr double kOrdTol = 1e-5;
        if ((hb && c_below.total() + kOrdTol < c_open.total()) || (ha && c_above.total() + kOrdTol < c_open.total())
            || (hb && ha && (c_both.total() + kOrdTol < c_below.total() || c_both.total() + kOrdTol < c_above.total()))) {
          throw std::invalid_argument("PreRouteRCEstimator: wide-wire extrapolation violated plate ordering");
        }
      }
      cr.cap[kOpen][k] = c_open;
      cr.cap[kBelow][k] = c_below;
      cr.cap[kAbove][k] = c_above;
      cr.cap[kBoth][k] = c_both;
    }
    return cr;
  };

  impl->rules.reserve(n_metals + extra.size());
  for (const auto& r : nominal) {
    impl->rules.push_back(compileRule(r));
  }
  for (const auto& r : extra) {
    impl->rules.push_back(compileRule(r));
  }

  impl->vias.reserve(tab.vias().size());
  impl->adjacent_vias.resize(n_metals);
  for (const auto& vl : tab.vias()) {
    impl->via_index.emplace(vl.name, static_cast<std::uint32_t>(impl->vias.size()));
    const double rv = vl.r_via_ohm * tempFactor(vl.crt1, vl.crt2, dt, vl.name.c_str());
    if (!std::isfinite(rv) || !std::isfinite(vl.c_via_ff)) {
      throw std::invalid_argument("PreRouteRCEstimator: non-finite VIA R/C on " + vl.name);
    }
    const auto from = impl->metal_index.at(vl.from_layer);
    const auto to = impl->metal_index.at(vl.to_layer);
    const auto bottom = std::min(from, to);
    if (std::max(from, to) == bottom + 1 && !impl->adjacent_vias[bottom]) {
      impl->adjacent_vias[bottom] = static_cast<ViaId>(impl->vias.size());
    }
    impl->vias.emplace_back(rv, vl.c_via_ff);
  }
  return PreRouteRCEstimator(std::move(impl));
}

std::size_t PreRouteRCEstimator::metalCount() const noexcept
{
  return _impl->num_metals;
}

std::size_t PreRouteRCEstimator::wireCount() const noexcept
{
  return _impl->rules.size();
}

std::size_t PreRouteRCEstimator::viaCount() const noexcept
{
  return _impl->vias.size();
}

std::optional<std::uint32_t> PreRouteRCEstimator::findMetal(std::string_view name) const noexcept
{
  const auto it = _impl->metal_index.find(name);
  if (it == _impl->metal_index.end()) {
    return std::nullopt;
  }
  return it->second;
}

WireId PreRouteRCEstimator::nominalWire(std::uint32_t metal) const
{
  if (metal >= _impl->num_metals) {
    throw std::out_of_range("PreRouteRCEstimator::nominalWire: metal index out of range");
  }
  return static_cast<WireId>(metal);
}

WireId PreRouteRCEstimator::extraWire(std::size_t index) const
{
  if (index >= _impl->rules.size() - _impl->num_metals) {
    throw std::out_of_range("PreRouteRCEstimator::extraWire: extra index out of range");
  }
  return static_cast<WireId>(_impl->num_metals + index);
}

std::optional<ViaId> PreRouteRCEstimator::findVia(std::string_view name) const noexcept
{
  const auto it = _impl->via_index.find(name);
  if (it == _impl->via_index.end()) {
    return std::nullopt;
  }
  return static_cast<ViaId>(it->second);
}

std::optional<ViaId> PreRouteRCEstimator::viaForLayer(std::uint32_t bottom_metal) const noexcept
{
  return bottom_metal < _impl->adjacent_vias.size() ? _impl->adjacent_vias[bottom_metal] : std::nullopt;
}

WireRC PreRouteRCEstimator::wireRC(WireId id, double length_um, Utilization u) const noexcept
{
  if (length_um <= 0.0) {
    return WireRC{};
  }
  const auto& rule = _impl->rules[static_cast<std::size_t>(id)];
  const double u_same = clamp01PreserveNaN(u.same);
  const double q = (_impl->cluster_gamma == 1.0) ? u_same : std::pow(u_same, _impl->cluster_gamma);

  // Order-2 renewal: P(K=k) = k p^2 r^(k-1), E[K] = 2/p - 1 = 1/q.
  // Evaluate the open tail P(K>=5) directly to retain precision near q=1.
  const double p = 2.0 * q / (1.0 + q);
  const double r = (1.0 - q) / (1.0 + q);
  const double p2 = p * p, r2 = r * r, r3 = r2 * r, r4 = r2 * r2;
  const double w0 = p2, w1 = 2.0 * p2 * r, w2 = 3.0 * p2 * r2, w3 = 4.0 * p2 * r3;
  const double w4 = r4 * (1.0 + 4.0 * p);
  auto evalPlateExp = [&](std::size_t plate) noexcept -> Cap4 {
    const auto& c = rule.cap[plate];
    auto component
        = [&](double Cap4::*field) { return w0 * (c[0].*field) + w1 * (c[1].*field) + w2 * (c[2].*field) + w3 * (c[3].*field) + w4 * (c[4].*field); };
    return {component(&Cap4::ground), component(&Cap4::below), component(&Cap4::above), component(&Cap4::lateral)};
  };

  const double sb = rule.lower.eval(u.below);
  const double st = rule.upper.eval(u.above);
  const Cap4 lo = lerpCap(evalPlateExp(kOpen), evalPlateExp(kBelow), sb);
  const Cap4 hi = lerpCap(evalPlateExp(kAbove), evalPlateExp(kBoth), sb);
  const Cap4 c = lerpCap(lo, hi, st);

  const double cg = length_um * c.ground;
  const double cb = length_um * c.below;
  const double ca = length_um * c.above;
  const double cl = length_um * c.lateral;
  return WireRC{
      length_um * rule.r_ohm_per_um, cg + cb + ca + 2.0 * cl, cg, cb, ca, cl,
  };
}

ViaRC PreRouteRCEstimator::viaRC(ViaId id, int32_t cut_count) const noexcept
{
  const int32_t cuts = cut_count > 1 ? cut_count : 1;
  const auto v = _impl->vias[static_cast<std::size_t>(id)];
  return ViaRC{v.r_ohm() / cuts, v.c_ff()};
}

}  // namespace ircx
