// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
//
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************

#include "IOCellPlacer.hpp"

#include <fnmatch.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <deque>
#include <fstream>
#include <limits>
#include <numeric>
#include <queue>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include "DataManager.hpp"
#include "Logger.hpp"

namespace ifp {

namespace {

using ResiduePath = std::pair<int64_t, size_t>;

std::unordered_map<int64_t, ResiduePath> reachableResidues(const std::vector<int64_t>& widths, int64_t step, int64_t limit)
{
  std::priority_queue<ResiduePath, std::vector<ResiduePath>, std::greater<>> pending;
  std::unordered_map<int64_t, ResiduePath> reached;
  pending.emplace(0, 0);
  while (!pending.empty()) {
    auto [amount, via] = pending.top();
    pending.pop();
    if (!reached.emplace(amount % step, ResiduePath{amount, via}).second) {
      continue;
    }
    for (size_t i = 0; i < widths.size(); ++i) {
      const int64_t next = amount + widths[i];
      if (next <= limit && !reached.contains(next % step)) {
        pending.emplace(next, i);
      }
    }
  }
  return reached;
}

int64_t atLeast(int64_t base, int64_t minimum, int64_t step)
{
  return base + (std::max<int64_t>(0, minimum - base) + step - 1) / step * step;
}

// Repeatedly taking the freest side merges four descending progressions.
std::array<int64_t, 4> distributeRing(const std::array<int64_t, 4>& free, int64_t width, int64_t count)
{
  int64_t high = *std::max_element(free.begin(), free.end());
  int64_t low = high - (count - 1) * width;
  while (low < high) {
    const int64_t mid = low + (high - low + 1) / 2;
    int64_t available = 0;
    for (auto span : free) {
      if (span >= mid) {
        available += 1 + (span - mid) / width;
      }
    }
    if (available >= count) {
      low = mid;
    } else {
      high = mid - 1;
    }
  }
  std::array<int64_t, 4> counts{};
  for (size_t i = 0; i < free.size(); ++i) {
    if (free[i] > low) {
      counts[i] = (free[i] - low + width - 1) / width;
      count -= counts[i];
    }
  }
  for (size_t i = 0; i < free.size() && count > 0; ++i) {
    if (free[i] - counts[i] * width == low) {
      ++counts[i];
      --count;
    }
  }
  return counts;
}

bool naturalNameLess(std::string_view a, std::string_view b)
{
  auto is_digit = [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; };
  size_t ia = 0;
  size_t ib = 0;
  while (ia < a.size() && ib < b.size()) {
    if (is_digit(a[ia]) && is_digit(b[ib])) {
      size_t ea = ia;
      while (ea < a.size() && is_digit(a[ea])) {
        ++ea;
      }
      size_t eb = ib;
      while (eb < b.size() && is_digit(b[eb])) {
        ++eb;
      }
      size_t sa = ia;
      while (sa < ea && a[sa] == '0') {
        ++sa;
      }
      size_t sb = ib;
      while (sb < eb && b[sb] == '0') {
        ++sb;
      }
      const size_t len_a = ea - sa;
      const size_t len_b = eb - sb;
      if (len_a != len_b) {
        return len_a < len_b;
      }
      const std::string_view sig_a = a.substr(sa, len_a);
      const std::string_view sig_b = b.substr(sb, len_b);
      if (sig_a != sig_b) {
        return sig_a < sig_b;
      }
      const size_t raw_a = ea - ia;
      const size_t raw_b = eb - ib;
      if (raw_a != raw_b) {
        return raw_a < raw_b;
      }
      ia = ea;
      ib = eb;
    } else {
      if (a[ia] != b[ib]) {
        return static_cast<unsigned char>(a[ia]) < static_cast<unsigned char>(b[ib]);
      }
      ++ia;
      ++ib;
    }
  }
  return ia == a.size() && ib < b.size();
}

// Extract normalized bus/interface family key (e.g. "gpio_pads[3].u_pad" -> "gpio", "u_spi_mosi_pad" -> "u_spi",
// "pad_jtag_tdo_o" -> "pad_jtag") so related bus/interface signals stay grouped on the same edge when feasible.
std::string busGroupKey(std::string_view raw_name)
{
  const size_t dot = raw_name.find('.');
  if (dot != std::string_view::npos && dot > 0) {
    raw_name = raw_name.substr(0, dot);
  }
  std::string s;
  s.reserve(raw_name.size());
  for (char c : raw_name) {
    if (c != '\\') {
      s.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
  }

  auto core_stem_len = [](std::string_view stem) -> size_t {
    for (std::string_view pfx : {"g_iocell_", "u_iocell_", "iocell_", "io_pad_", "iopad_", "pad_", "io_", "u_", "i_", "g_"}) {
      if (stem.starts_with(pfx)) {
        stem.remove_prefix(pfx.size());
        break;
      }
    }
    return stem.size();
  };

  bool changed = true;
  while (changed && s.size() > 1) {
    changed = false;
    if (s.back() == ']') {
      const size_t lb = s.rfind('[');
      if (lb != std::string::npos && lb > 0 && lb + 1 < s.size() - 1
          && std::all_of(s.begin() + static_cast<std::ptrdiff_t>(lb + 1), s.end() - 1,
                         [](char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; })) {
        s.erase(lb);
        changed = true;
        continue;
      }
    }
    size_t d = s.size();
    while (d > 0 && std::isdigit(static_cast<unsigned char>(s[d - 1])) != 0) {
      --d;
    }
    if (d < s.size() && d >= 1) {
      s.erase(d);
      if (s.size() > 1 && s.back() == '_') {
        s.pop_back();
      }
      changed = true;
      continue;
    }
    for (std::string_view sfx : {"_iocell", "_iopad", "_pads", "_pad", "_cell", "_inst", "_ni", "_no", "_io", "_i", "_o"}) {
      if (s.size() > sfx.size() && std::string_view(s).ends_with(sfx)) {
        const std::string_view cand = std::string_view(s).substr(0, s.size() - sfx.size());
        if (core_stem_len(cand) >= 1) {
          s.erase(s.size() - sfx.size());
          changed = true;
          break;
        }
      }
    }
  }

  for (std::string_view proto : {"_mosi", "_miso", "_sclk", "_sck", "_csn",  "_cs",  "_ss",   "_scl", "_sda",
                                 "_rxd",  "_txd",  "_cts",  "_rts", "_rx",   "_tx",  "_trst", "_tck", "_tdi",
                                 "_tdo",  "_tms",  "_cmd",  "_data", "_dat", "_clk", "_cd",   "_wp"}) {
    if (s.size() > proto.size() && std::string_view(s).ends_with(proto)) {
      const std::string_view cand = std::string_view(s).substr(0, s.size() - proto.size());
      if (core_stem_len(cand) >= 2) {
        s.erase(s.size() - proto.size());
      }
      break;
    }
  }
  return s;
}

std::pair<int64_t, int64_t> pointEdgeMetrics(IOEdgeType edge, const PlanarRect& die, int64_t px, int64_t py)
{
  switch (edge) {
    case IOEdgeType::kBottom:
      return {py - die.get_ll_y(), px - die.get_ll_x()};
    case IOEdgeType::kRight:
      return {die.get_ur_x() - px, py - die.get_ll_y()};
    case IOEdgeType::kTop:
      return {die.get_ur_y() - py, die.get_ur_x() - px};
    case IOEdgeType::kLeft:
      return {px - die.get_ll_x(), die.get_ur_y() - py};
    default:
      return {0, 0};
  }
}

std::pair<int64_t, int64_t> rectEdgeMetrics(IOEdgeType edge, const PlanarRect& die, const PlanarRect& macro_box, const PlanarRect& rect)
{
  const int64_t cx = (int64_t{rect.get_ll_x()} + rect.get_ur_x()) / 2;
  const int64_t cy = (int64_t{rect.get_ll_y()} + rect.get_ur_y()) / 2;
  const int64_t mw = std::max<int64_t>(0, int64_t{macro_box.get_ur_x()} - macro_box.get_ll_x());
  const int64_t mh = std::max<int64_t>(0, int64_t{macro_box.get_ur_y()} - macro_box.get_ll_y());
  constexpr int64_t kFaceTol = 100;
  switch (edge) {
    case IOEdgeType::kBottom: {
      const bool exposed = std::abs(int64_t{rect.get_ll_y()} - macro_box.get_ll_y()) <= kFaceTol;
      const int64_t dist = (int64_t{rect.get_ll_y()} - die.get_ll_y()) + (exposed ? 0 : mh / 2);
      return {dist, cx - die.get_ll_x()};
    }
    case IOEdgeType::kRight: {
      const bool exposed = std::abs(int64_t{rect.get_ur_x()} - macro_box.get_ur_x()) <= kFaceTol;
      const int64_t dist = (die.get_ur_x() - int64_t{rect.get_ur_x()}) + (exposed ? 0 : mw / 2);
      return {dist, cy - die.get_ll_y()};
    }
    case IOEdgeType::kTop: {
      const bool exposed = std::abs(int64_t{rect.get_ur_y()} - macro_box.get_ur_y()) <= kFaceTol;
      const int64_t dist = (die.get_ur_y() - int64_t{rect.get_ur_y()}) + (exposed ? 0 : mh / 2);
      return {dist, die.get_ur_x() - cx};
    }
    case IOEdgeType::kLeft: {
      const bool exposed = std::abs(int64_t{rect.get_ll_x()} - macro_box.get_ll_x()) <= kFaceTol;
      const int64_t dist = (int64_t{rect.get_ll_x()} - die.get_ll_x()) + (exposed ? 0 : mw / 2);
      return {dist, die.get_ur_y() - cy};
    }
    default:
      return pointEdgeMetrics(edge, die, cx, cy);
  }
}

struct PadMacroLink
{
  int32_t macro_idx = -1;
  int32_t hop = 1;
  bool is_dedicated_pg = false;
  bool is_power = false;
  bool is_ground = false;
  std::set<std::string> macro_pins;
};

struct MacroPadCluster
{
  int32_t id = -1;
  int32_t macro_idx = -1;
  bool placed = false;
  int64_t total_width = 0;
  std::vector<std::pair<int32_t, PadMacroLink>> members;
};

}  // namespace

// ============================================================================
// FillerSolver implementation
// ============================================================================

bool IOCellPlacer::FillerSolver::isExact(int64_t gap) const
{
  if (gap < 0 || gcd <= 0 || (gap % gcd) != 0) {
    return false;
  }
  if (gap == 0) {
    return true;
  }
  const int64_t u = gap / gcd;
  const auto it = reached.find(u % min_unit);
  return it != reached.end() && u >= it->second.first;
}

IOCellPlacer::FillerDecomposition IOCellPlacer::FillerSolver::decompose(int64_t gap) const
{
  FillerDecomposition result{0, std::vector<int64_t>(units.size(), 0)};
  if (gap <= 0 || units.empty()) {
    return result;
  }
  const int64_t target = (gap + gcd - 1) / gcd;
  const int64_t bound = (min_unit - 1) * max_unit;
  const int64_t peeled = std::max<int64_t>(0, target - bound) / max_unit;
  const int64_t remaining = target - peeled * max_unit;
  result.length = peeled * max_unit;
  result.counts[max_idx] = peeled;
  const int64_t limit = (remaining + min_unit - 1) / min_unit * min_unit;

  if (limit <= 1024 * 1024) {
    std::vector<int32_t> cost(static_cast<size_t>(limit + 1), INT32_MAX);
    std::vector<int32_t> choice(static_cast<size_t>(limit + 1), -1);
    cost[0] = 0;
    for (int64_t amount = 1; amount <= limit; ++amount) {
      for (size_t i = 0; i < units.size(); ++i) {
        const int64_t prev = amount - units[i];
        if (prev >= 0 && cost[static_cast<size_t>(prev)] < cost[static_cast<size_t>(amount)] - 1) {
          cost[static_cast<size_t>(amount)] = cost[static_cast<size_t>(prev)] + 1;
          choice[static_cast<size_t>(amount)] = static_cast<int32_t>(i);
        }
      }
    }
    int64_t amount = remaining;
    while (cost[static_cast<size_t>(amount)] == INT32_MAX) {
      ++amount;
    }
    result.length += amount;
    while (amount > 0) {
      const auto i = static_cast<size_t>(choice[static_cast<size_t>(amount)]);
      ++result.counts[i];
      amount -= units[i];
    }
  } else {
    int64_t best = limit;
    int64_t base = 0;
    for (const auto& [residue, path] : reached) {
      const auto candidate = atLeast(path.first, remaining, min_unit);
      if (candidate < best) {
        best = candidate;
        base = path.first;
      }
    }
    result.length += best;
    result.counts[min_idx] += (best - base) / min_unit;
    while (base > 0) {
      const auto i = reached.at(base % min_unit).second;
      ++result.counts[i];
      base -= units[i];
    }
  }
  result.length *= gcd;
  return result;
}

std::optional<int64_t> IOCellPlacer::FillerSolver::snapExactGap(int64_t want, int64_t lo, int64_t hi, int64_t remaining) const
{
  if (lo > hi) {
    return std::nullopt;
  }
  auto ok = [&](int64_t cand) -> bool { return cand >= lo && cand <= hi && isExact(cand) && isExact(remaining - cand); };
  const int64_t target = std::clamp(want, lo, hi);
  if (ok(target)) {
    return target;
  }
  const int64_t base = (target / gcd) * gcd;
  const int64_t max_steps = std::max<int64_t>(64, min_unit * 2);
  for (int64_t step = 0; step <= max_steps; ++step) {
    const int64_t delta = step * gcd;
    if (ok(base + delta)) {
      return base + delta;
    }
    if (step > 0 && ok(base - delta)) {
      return base - delta;
    }
  }
  const int64_t lo_aligned = ((lo + gcd - 1) / gcd) * gcd;
  for (int64_t step = 0; step <= max_steps; ++step) {
    const int64_t cand = lo_aligned + step * gcd;
    if (cand > hi) {
      break;
    }
    if (ok(cand)) {
      return cand;
    }
  }
  const int64_t hi_aligned = (hi / gcd) * gcd;
  for (int64_t step = 0; step <= max_steps; ++step) {
    const int64_t cand = hi_aligned - step * gcd;
    if (cand < lo) {
      break;
    }
    if (ok(cand)) {
      return cand;
    }
  }
  return std::nullopt;
}

void IOCellPlacer::FillerSolver::fitOppositeSides(int32_t& required, int64_t first, int64_t second) const
{
  const int64_t step = min_unit * gcd;
  const int64_t delta = first - second;
  if (required < 0 || delta == 0 || step == gcd || delta % gcd != 0) {
    return;
  }
  const auto full_reached = reachableResidues(widths, step, INT32_MAX - std::min(first, second));
  int64_t best = INT64_MAX;
  for (const auto& [residue, path] : full_reached) {
    const int64_t other = ((residue + delta) % step + step) % step;
    if (auto it = full_reached.find(other); it != full_reached.end()) {
      const auto base = std::max(first + path.first, second + it->second.first);
      best = std::min(best, atLeast(base, required, step));
    }
  }
  if (best <= INT32_MAX) {
    required = static_cast<int32_t>(best);
  }
}

IOCellPlacer::FillerSolver IOCellPlacer::buildFillerSolver() const
{
  const auto& masters = FPDM.getDatabase().get_cell_master_map();
  auto has_continuous_pg_abutment = [&](const std::string& master_name) -> bool {
    const auto& master = masters.at(master_name);
    const auto& pg_shapes = master.get_pg_pin_shapes();
    if (pg_shapes.empty()) {
      return true;
    }
    const int32_t w = master.get_width();
    std::map<std::string, std::pair<int32_t, int32_t>> span_by_pin;
    for (const auto& s : pg_shapes) {
      auto [it, inserted] = span_by_pin.emplace(s.get_pin_name(), std::pair{s.get_ll_x(), s.get_ur_x()});
      if (!inserted) {
        it->second.first = std::min(it->second.first, s.get_ll_x());
        it->second.second = std::max(it->second.second, s.get_ur_x());
      }
    }
    for (const auto& [_, span] : span_by_pin) {
      if (span.first > 0 || span.second < w) {
        return false;
      }
    }
    return true;
  };

  FillerSolver solver;
  int64_t all_gcd = 0;
  int64_t cont_gcd = 0;
  std::vector<std::string> skipped_fillers;
  for (size_t j = 0; j < _definition.filler_masters.size(); ++j) {
    const auto& fname = _definition.filler_masters[j].master_name;
    const int64_t w = masters.at(fname).get_width();
    all_gcd = std::gcd(all_gcd, w);
    if (has_continuous_pg_abutment(fname)) {
      cont_gcd = std::gcd(cont_gcd, w);
      solver.active_indices.push_back(j);
    } else {
      skipped_fillers.push_back(fname);
    }
  }
  if (solver.active_indices.empty() || cont_gcd != all_gcd) {
    solver.active_indices.clear();
    for (size_t j = 0; j < _definition.filler_masters.size(); ++j) {
      solver.active_indices.push_back(j);
    }
    skipped_fillers.clear();
  } else if (!skipped_fillers.empty()) {
    std::string joined;
    for (const auto& s : skipped_fillers) {
      if (!joined.empty()) {
        joined += ", ";
      }
      joined += s;
    }
    FPLOG.warn(Loc::current(), "Skipping IO filler master(s) with non-abutting PG pins to keep IO rings continuous: ", joined, ".");
  }

  solver.gcd = 0;
  solver.widths.reserve(solver.active_indices.size());
  for (size_t j : solver.active_indices) {
    solver.widths.push_back(masters.at(_definition.filler_masters[j].master_name).get_width());
    solver.gcd = std::gcd(solver.gcd, solver.widths.back());
  }
  solver.units.reserve(solver.widths.size());
  for (int64_t w : solver.widths) {
    solver.units.push_back(w / solver.gcd);
  }
  const auto [smallest, widest] = std::minmax_element(solver.units.begin(), solver.units.end());
  solver.min_idx = static_cast<size_t>(smallest - solver.units.begin());
  solver.max_idx = static_cast<size_t>(widest - solver.units.begin());
  solver.min_unit = *smallest;
  solver.max_unit = *widest;
  solver.reached = reachableResidues(solver.units, solver.min_unit, (solver.min_unit - 1) * solver.max_unit);
  return solver;
}

// ============================================================================
// Canonical geometry, power naming, and PG projection helpers
// ============================================================================

int64_t IOCellPlacer::Edge::length() const
{
  const auto& die = FPDM.getDatabase().get_die();
  return horizontal ? int64_t{die.get_ur_x()} - die.get_ll_x() : int64_t{die.get_ur_y()} - die.get_ll_y();
}

bool IOCellPlacer::isRotated(PlacementOrientation orient)
{
  return orient == PlacementOrientation::kE || orient == PlacementOrientation::kW || orient == PlacementOrientation::kFE || orient == PlacementOrientation::kFW;
}

std::pair<int32_t, int32_t> IOCellPlacer::edgeOffsetToDieCoord(const Edge& edge, const PlanarRect& die, int64_t offset, int32_t placed_w, int32_t placed_h)
{
  int64_t x = die.get_ll_x();
  int64_t y = die.get_ll_y();
  switch (edge.type) {
    case IOEdgeType::kBottom:
      x += offset;
      break;
    case IOEdgeType::kRight:
      x = int64_t{die.get_ur_x()} - placed_w;
      y += offset;
      break;
    case IOEdgeType::kTop:
      x = int64_t{die.get_ur_x()} - offset - placed_w;
      y = int64_t{die.get_ur_y()} - placed_h;
      break;
    case IOEdgeType::kLeft:
      y = int64_t{die.get_ur_y()} - offset - placed_h;
      break;
    default:
      FPLOG.error(Loc::current(), "Invalid IO edge.");
  }
  return {static_cast<int32_t>(x), static_cast<int32_t>(y)};
}

void IOCellPlacer::assignPlannedPowerNames(size_t side_idx, std::vector<CellRun>& cells) const
{
  const auto& instances = FPDM.getDatabase().get_instance_list();
  const auto& edge = kEdges[side_idx];
  for (auto& c : cells) {
    if (c.name.empty() && c.instance_idx >= 0) {
      c.name = instances[c.instance_idx].get_name();
    }
  }
  std::map<std::string, int32_t> power_seq;
  std::vector<size_t> order(cells.size());
  for (size_t k = 0; k < cells.size(); ++k) {
    order[k] = k;
  }
  // Match normalizePowerInstanceNames(): bottom/top sort by ascending x, left/right by descending y.
  if (edge.type == IOEdgeType::kTop || edge.type == IOEdgeType::kRight) {
    std::reverse(order.begin(), order.end());
  }
  for (size_t idx : order) {
    if (!cells[idx].name.empty()) {
      continue;
    }
    if (const auto* pm = powerMember(cells[idx].master); pm != nullptr) {
      const int32_t seq = power_seq[pm->prefix]++;
      cells[idx].name = "IO_POWER_" + pm->prefix + "_" + std::string(edge.name) + "_" + std::to_string(seq);
    } else {
      cells[idx].name = std::string(edge.name) + "_" + cells[idx].master + "_" + std::to_string(cells[idx].offset);
    }
  }
}

std::vector<std::pair<int64_t, int64_t>> IOCellPlacer::corePGLayerSpans(const std::string& master_name) const
{
  const auto& db = FPDM.getDatabase();
  const auto& master = db.get_cell_master_map().at(master_name);
  const auto* member = powerMember(master_name);
  const auto& allowed_layers = _config.pg_io_core_connect.pin_layers;
  std::map<std::string, std::pair<int64_t, int64_t>> by_layer;
  for (const auto& shape : master.get_pg_pin_shapes()) {
    if (member != nullptr && !member->pin_name.empty() && shape.get_pin_name() != member->pin_name) {
      continue;
    }
    if (!db.get_routing_layer_name_to_idx_map().contains(shape.get_layer_name())) {
      continue;
    }
    if (!allowed_layers.empty() && std::ranges::find(allowed_layers, shape.get_layer_name()) == allowed_layers.end()) {
      continue;
    }
    auto [it, inserted] = by_layer.emplace(shape.get_layer_name(), std::pair<int64_t, int64_t>{shape.get_ll_x(), shape.get_ur_x()});
    if (!inserted) {
      it->second.first = std::min<int64_t>(it->second.first, shape.get_ll_x());
      it->second.second = std::max<int64_t>(it->second.second, shape.get_ur_x());
    }
  }
  std::vector<std::pair<int64_t, int64_t>> spans;
  spans.reserve(by_layer.size());
  for (const auto& [_, span] : by_layer) {
    if (span.first < span.second) {
      spans.push_back(span);
    }
  }
  if (spans.empty()) {
    spans.emplace_back(0, master.get_width());
  }
  return spans;
}

std::pair<int64_t, int64_t> IOCellPlacer::singleCellCorePGBounds(const Edge& edge, const PlanarRect& die, const PlanarRect& core, int64_t corner,
                                                                 const std::string& master_name) const
{
  const int32_t dbu = std::max(1, FPDM.getDatabase().get_micron_dbu());
  const int64_t min_pg_overlap = std::max<int64_t>(1, 4 * dbu);
  int64_t lo = std::numeric_limits<int64_t>::lowest() / 4;
  int64_t hi = std::numeric_limits<int64_t>::max() / 4;
  for (const auto& [px0, px1] : corePGLayerSpans(master_name)) {
    const int64_t pw = std::max<int64_t>(1, px1 - px0);
    const int64_t req = std::min<int64_t>(pw / 2, min_pg_overlap);
    int64_t cell_lo = lo;
    int64_t cell_hi = hi;
    switch (edge.type) {
      case IOEdgeType::kBottom:
        cell_lo = (int64_t{core.get_ll_x()} + req) - (int64_t{die.get_ll_x()} + corner + px1);
        cell_hi = (int64_t{core.get_ur_x()} - req) - (int64_t{die.get_ll_x()} + corner + px0);
        break;
      case IOEdgeType::kRight:
        cell_lo = (int64_t{core.get_ll_y()} + req) - (int64_t{die.get_ll_y()} + corner + px1);
        cell_hi = (int64_t{core.get_ur_y()} - req) - (int64_t{die.get_ll_y()} + corner + px0);
        break;
      case IOEdgeType::kTop:
        cell_lo = (int64_t{die.get_ur_x()} - corner - px1) - (int64_t{core.get_ur_x()} - req);
        cell_hi = (int64_t{die.get_ur_x()} - corner - px0) - (int64_t{core.get_ll_x()} + req);
        break;
      case IOEdgeType::kLeft:
        cell_lo = (int64_t{die.get_ur_y()} - corner - px1) - (int64_t{core.get_ur_y()} - req);
        cell_hi = (int64_t{die.get_ur_y()} - corner - px0) - (int64_t{core.get_ll_y()} + req);
        break;
      default:
        break;
    }
    lo = std::max(lo, cell_lo);
    hi = std::min(hi, cell_hi);
  }
  return {lo, hi};
}

bool IOCellPlacer::checkSidePowerSpacing(size_t side_idx, const std::vector<CellRun>& cells, const std::vector<int64_t>& gaps) const
{
  if (_config.io_cell_power_groups_per_side[side_idx].has_value()) {
    return true;
  }
  const size_t n_members = _definition.power_members.size();
  const int64_t power_spacing = effectivePowerSpacingDbu();
  if (n_members == 0 || power_spacing <= 0) {
    return true;
  }
  const auto& masters = FPDM.getDatabase().get_cell_master_map();
  size_t power_count = 0;
  int64_t previous_end = 0;
  int64_t cursor = 0;
  for (size_t k = 0; k < cells.size(); ++k) {
    const int64_t w = masters.at(cells[k].master).get_width();
    if (powerMember(cells[k].master) != nullptr) {
      if (power_count > 0 && power_count % n_members == 0 && cursor - previous_end > power_spacing) {
        return false;
      }
      ++power_count;
      previous_end = cursor + w;
    }
    cursor += w;
    if (k < gaps.size()) {
      cursor += gaps[k];
    }
  }
  return true;
}

// ============================================================================
// Stage 1 & 2: Macro-affiliated clustering + Digital bus grouping & side assignment
// ============================================================================

std::array<IOCellPlacer::SideSignalPlan, 4> IOCellPlacer::planSideSignals(const PlanarRect& die, int64_t corner, int64_t single_pkg_span,
                                                                          int64_t spacing) const
{
  std::array<SideSignalPlan, 4> plans;
  const auto& db = FPDM.getDatabase();
  const auto& masters = db.get_cell_master_map();
  const auto& instances = db.get_instance_list();
  const auto& name_to_idx = db.get_instance_name_to_idx_map();
  const int32_t max_sigs = _config.io_cell_power_max_signals_per_group;
  const int32_t min_groups = effectiveMinGroupsPerSide();

  std::vector<int32_t> signal_pads;
  std::vector<int32_t> macros;
  for (size_t i = 0; i < instances.size(); ++i) {
    const auto& instance = instances[i];
    if (instance.is_delete_instance() || isGeneratedBondPad(instance)) {
      continue;
    }
    if (isSignalMaster(instance.get_master_name())) {
      signal_pads.push_back(static_cast<int32_t>(i));
    } else if (instance.get_macro()) {
      macros.push_back(static_cast<int32_t>(i));
    }
  }
  if (signal_pads.empty()) {
    return plans;
  }

  auto max_signal_cap = [&](size_t s, int64_t line_len) -> int64_t {
    if (line_len <= single_pkg_span) {
      return 0;
    }
    if (_config.io_cell_power_groups_per_side[s].has_value()) {
      const int64_t fixed_pkgs = *_config.io_cell_power_groups_per_side[s];
      return std::max<int64_t>(0, line_len - fixed_pkgs * single_pkg_span);
    }
    if (single_pkg_span <= 0 || spacing <= 0) {
      return line_len - single_pkg_span;
    }
    const int64_t edge_min = (line_len + spacing + single_pkg_span - 1) / (spacing + single_pkg_span);
    const int64_t min_pkgs = std::max<int64_t>(min_groups, edge_min);
    int64_t best = 0;
    for (int64_t pkgs = min_pkgs; pkgs * single_pkg_span < line_len; ++pkgs) {
      best = std::max(best, std::min(pkgs * spacing, line_len - pkgs * single_pkg_span));
    }
    return best;
  };

  std::array<int64_t, 4> avail_signal_cap{};
  std::array<int64_t, 4> used_signal_width{};
  for (size_t s = 0; s < kEdges.size(); ++s) {
    avail_signal_cap[s] = max_signal_cap(s, kEdges[s].length() - 2 * corner);
  }

  std::unordered_set<std::string> global_supply_nets;
  if (!_config.core_power_net.empty()) {
    global_supply_nets.insert(_config.core_power_net);
  }
  if (!_config.core_ground_net.empty()) {
    global_supply_nets.insert(_config.core_ground_net);
  }
  for (const auto& member : _definition.power_members) {
    if (!member.net_name.empty()) {
      global_supply_nets.insert(member.net_name);
    }
  }

  // Stage 2 helper: group unclustered digital pads into BusGroups, compute optional 2-hop placed-macro
  // barycenter edge preference, and solve 4-side contiguous partition with intact-bus-first penalty.
  struct MediumNet
  {
    std::vector<int32_t> insts;
  };
  std::vector<MediumNet> medium_nets;
  std::unordered_map<int32_t, std::vector<size_t>> inst_to_medium_nets;
  const bool any_placed_macro = std::any_of(macros.begin(), macros.end(), [&](int32_t m) { return instances[m].get_placed(); });
  if (any_placed_macro) {
    for (const Net& net : db.get_net_list()) {
      if (global_supply_nets.contains(net.get_name())) {
        continue;
      }
      std::vector<int32_t> terms;
      for (const NetPin& pin : net.get_net_pin_list()) {
        if (pin.get_io()) {
          continue;
        }
        const auto it = name_to_idx.find(pin.get_instance_name());
        if (it != name_to_idx.end() && !instances[it->second].is_delete_instance()) {
          terms.push_back(it->second);
        }
      }
      std::sort(terms.begin(), terms.end());
      terms.erase(std::unique(terms.begin(), terms.end()), terms.end());
      if (terms.size() >= 2 && terms.size() <= 16) {
        const size_t mid = medium_nets.size();
        for (int32_t idx : terms) {
          inst_to_medium_nets[idx].push_back(mid);
        }
        medium_nets.push_back({std::move(terms)});
      }
    }
  }

  auto assign_digital_buses = [&](std::vector<int32_t> pads) {
    if (pads.empty()) {
      return;
    }
    std::sort(pads.begin(), pads.end(), [&](int32_t a, int32_t b) {
      return naturalNameLess(instances[a].get_name(), instances[b].get_name());
    });

    struct BusGroup
    {
      std::string key;
      std::vector<int32_t> members;
      std::optional<size_t> preferred_side;
      double ring_order_key = 0.0;
    };
    std::vector<BusGroup> groups;
    std::unordered_map<std::string, size_t> key_to_group;
    for (int32_t p_idx : pads) {
      const std::string key = busGroupKey(instances[p_idx].get_name());
      auto [it, inserted] = key_to_group.emplace(key, groups.size());
      if (inserted) {
        groups.push_back({key, {p_idx}, std::nullopt, 0.0});
      } else {
        groups[it->second].members.push_back(p_idx);
      }
    }

    // 2-hop placed-macro barycenter affinity for digital bus groups in post-floorplan.
    if (any_placed_macro && !medium_nets.empty()) {
      for (auto& grp : groups) {
        std::unordered_map<int32_t, int64_t> macro_weights;
        for (int32_t p_idx : grp.members) {
          const auto n1_it = inst_to_medium_nets.find(p_idx);
          if (n1_it == inst_to_medium_nets.end()) {
            continue;
          }
          for (size_t n1 : n1_it->second) {
            for (int32_t hop1 : medium_nets[n1].insts) {
              if (hop1 == p_idx) {
                continue;
              }
              if (instances[hop1].get_macro() && instances[hop1].get_placed()) {
                macro_weights[hop1] += 2;
                continue;
              }
              const auto n2_it = inst_to_medium_nets.find(hop1);
              if (n2_it == inst_to_medium_nets.end()) {
                continue;
              }
              for (size_t n2 : n2_it->second) {
                if (n2 == n1) {
                  continue;
                }
                for (int32_t hop2 : medium_nets[n2].insts) {
                  if (instances[hop2].get_macro() && instances[hop2].get_placed()) {
                    macro_weights[hop2] += 1;
                  }
                }
              }
            }
          }
        }
        if (!macro_weights.empty()) {
          std::array<int64_t, 4> side_dist{};
          for (const auto& [m_idx, wt] : macro_weights) {
            const auto& r = instances[m_idx].get_bounding_rect();
            const int64_t cx = (int64_t{r.get_ll_x()} + r.get_ur_x()) / 2;
            const int64_t cy = (int64_t{r.get_ll_y()} + r.get_ur_y()) / 2;
            for (size_t s = 0; s < 4; ++s) {
              side_dist[s] += wt * pointEdgeMetrics(kEdges[s].type, die, cx, cy).first;
            }
          }
          grp.preferred_side = static_cast<size_t>(std::min_element(side_dist.begin(), side_dist.end()) - side_dist.begin());
        }
      }
    }

    const size_t g_cnt = groups.size();
    for (size_t g = 0; g < g_cnt; ++g) {
      groups[g].ring_order_key = groups[g].preferred_side.has_value()
                                     ? (static_cast<double>(*groups[g].preferred_side) + 0.5)
                                     : (4.0 * (static_cast<double>(g) + 0.5) / static_cast<double>(std::max<size_t>(1, g_cnt)));
    }
    std::stable_sort(groups.begin(), groups.end(), [&](const BusGroup& a, const BusGroup& b) {
      if (a.ring_order_key != b.ring_order_key) {
        return a.ring_order_key < b.ring_order_key;
      }
      return naturalNameLess(instances[a.members.front()].get_name(), instances[b.members.front()].get_name());
    });

    std::vector<int32_t> ordered_pads;
    std::vector<int32_t> pad_bus_id;
    std::vector<int64_t> bus_total_w(groups.size(), 0);
    std::vector<std::optional<size_t>> pad_pref_side;
    ordered_pads.reserve(pads.size());
    pad_bus_id.reserve(pads.size());
    pad_pref_side.reserve(pads.size());
    for (size_t g = 0; g < groups.size(); ++g) {
      for (int32_t p_idx : groups[g].members) {
        ordered_pads.push_back(p_idx);
        pad_bus_id.push_back(static_cast<int32_t>(g));
        pad_pref_side.push_back(groups[g].preferred_side);
        bus_total_w[g] += masters.at(instances[p_idx].get_master_name()).get_width();
      }
    }

    const size_t n = ordered_pads.size();
    std::vector<int64_t> pref_w(n + 1, 0);
    for (size_t k = 0; k < n; ++k) {
      pref_w[k + 1] = pref_w[k] + masters.at(instances[ordered_pads[k]].get_master_name()).get_width();
    }
    const int64_t total_final_w = used_signal_width[0] + used_signal_width[1] + used_signal_width[2] + used_signal_width[3] + pref_w[n];
    const int64_t balanced_side_w = (total_final_w + 3) / 4;

    struct SliceCost
    {
      int64_t overflow = std::numeric_limits<int64_t>::max();
      __int128 penalty_sq = 0;
    };
    std::array<std::vector<SliceCost>, 4> dp;
    std::array<std::vector<size_t>, 4> prev;
    for (size_t s = 0; s < 4; ++s) {
      dp[s].resize(n + 1);
      prev[s].assign(n + 1, 0);
    }

    // When multiple distinct bus families exist, protect sub-edge buses (SPI, I2C, UART, JTAG, etc.) from mid-bus corner splits.
    constexpr int64_t kBusSplitFactor = 6;
    auto side_cost = [&](size_t s, size_t i_beg, size_t j_end) -> SliceCost {
      const int64_t slice_w = pref_w[j_end] - pref_w[i_beg];
      const int64_t final_w = used_signal_width[s] + slice_w;
      const int64_t ov = std::max<int64_t>(0, final_w - avail_signal_cap[s]);
      __int128 sq = static_cast<__int128>(final_w) * static_cast<__int128>(final_w);
      if (final_w == 0 && n >= 4 && avail_signal_cap[s] > 0) {
        sq += static_cast<__int128>(total_final_w) * static_cast<__int128>(total_final_w);
      }
      if (groups.size() > 1 && i_beg < j_end && i_beg > 0 && pad_bus_id[i_beg - 1] == pad_bus_id[i_beg]) {
        const int64_t g_w = bus_total_w[static_cast<size_t>(pad_bus_id[i_beg])];
        const int64_t factor = (g_w <= (balanced_side_w * 3) / 2) ? kBusSplitFactor : 2;
        const int64_t w_cut = (pref_w[i_beg + 1] - pref_w[i_beg - 1]) / 2;
        sq += static_cast<__int128>(factor) * static_cast<__int128>(w_cut) * static_cast<__int128>(w_cut);
      }
      for (size_t k = i_beg; k < j_end; ++k) {
        if (pad_pref_side[k].has_value() && *pad_pref_side[k] != s) {
          const int64_t wk = pref_w[k + 1] - pref_w[k];
          sq += static_cast<__int128>(2) * static_cast<__int128>(wk) * static_cast<__int128>(wk);
        }
      }
      return {ov, sq};
    };

    for (size_t j = 0; j <= n; ++j) {
      dp[0][j] = side_cost(0, 0, j);
      prev[0][j] = 0;
    }
    for (size_t s = 1; s < 4; ++s) {
      for (size_t j = 0; j <= n; ++j) {
        for (size_t i = 0; i <= j; ++i) {
          const SliceCost sc = side_cost(s, i, j);
          const int64_t cand_ov = dp[s - 1][i].overflow + sc.overflow;
          const __int128 cand_sq = dp[s - 1][i].penalty_sq + sc.penalty_sq;
          if (cand_ov < dp[s][j].overflow || (cand_ov == dp[s][j].overflow && cand_sq <= dp[s][j].penalty_sq)) {
            dp[s][j] = {cand_ov, cand_sq};
            prev[s][j] = i;
          }
        }
      }
    }

    std::array<size_t, 5> cuts{};
    cuts[4] = n;
    for (size_t s = 3; s > 0; --s) {
      cuts[s] = prev[s][cuts[s + 1]];
    }
    cuts[0] = 0;
    for (size_t s = 0; s < 4; ++s) {
      if (cuts[s] >= cuts[s + 1]) {
        continue;
      }
      std::vector<SignalSlot> slice;
      slice.reserve(cuts[s + 1] - cuts[s]);
      for (size_t k = cuts[s]; k < cuts[s + 1]; ++k) {
        slice.push_back({ordered_pads[k], -1});
      }
      used_signal_width[s] += (pref_w[cuts[s + 1]] - pref_w[cuts[s]]);
      const bool insert_before_trailing_cluster
          = !plans[s].slots.empty() && plans[s].desired_cluster_center.has_value()
            && (*plans[s].desired_cluster_center > kEdges[s].length() / 2);
      auto insert_pos = insert_before_trailing_cluster ? plans[s].slots.begin() : plans[s].slots.end();
      plans[s].slots.insert(insert_pos, slice.begin(), slice.end());
    }
  };

  if (macros.empty()) {
    assign_digital_buses(signal_pads);
    return plans;
  }

  // Stage 1: Macro-affiliated 1-hop (including dedicated analog pg_connect) + guarded 2-hop clustering.
  auto pattern_matches = [](const std::string& pattern, const std::string& value) {
    return pattern == "*" || fnmatch(pattern.c_str(), value.c_str(), 0) == 0;
  };
  struct GlobalMacroBinding
  {
    int32_t macro_idx = -1;
    std::string pin_name;
    bool is_power = false;
  };
  std::unordered_map<std::string, std::vector<GlobalMacroBinding>> global_macro_bindings;
  for (const auto& gc : _config.pg_connect_list) {
    if (gc.get_net_name().empty() || gc.get_pin_name().empty() || global_supply_nets.contains(gc.get_net_name())) {
      continue;
    }
    std::vector<GlobalMacroBinding> matched;
    for (int32_t macro_idx : macros) {
      if (!pattern_matches(gc.get_instance_pattern(), instances[macro_idx].get_name())
          || !pattern_matches(gc.get_master_pattern(), instances[macro_idx].get_master_name())) {
        continue;
      }
      const auto m_it = masters.find(instances[macro_idx].get_master_name());
      if (m_it == masters.end()) {
        continue;
      }
      const auto& pg_shapes = m_it->second.get_pg_pin_shapes();
      const bool has_pin = std::any_of(pg_shapes.begin(), pg_shapes.end(), [&](const auto& s) { return s.get_pin_name() == gc.get_pin_name(); });
      if (has_pin) {
        matched.push_back({macro_idx, gc.get_pin_name(), gc.get_net_type() == PGNetType::kPower});
      }
    }
    if (!matched.empty() && matched.size() <= 4) {
      auto& dst = global_macro_bindings[gc.get_net_name()];
      dst.insert(dst.end(), matched.begin(), matched.end());
    }
  }

  std::unordered_set<int32_t> signal_pad_set(signal_pads.begin(), signal_pads.end());
  struct SmallNet
  {
    std::vector<std::pair<int32_t, std::string>> terminals;
  };
  std::vector<SmallNet> small_nets;
  std::unordered_map<int32_t, std::vector<size_t>> inst_to_small_nets;

  struct DirectAgg
  {
    int32_t link_count = 0;
    bool is_dedicated_pg = false;
    bool is_power = false;
    bool is_ground = false;
    std::set<std::string> macro_pins;
  };
  std::unordered_map<int32_t, std::map<int32_t, DirectAgg>> direct_links;

  for (const Net& net : db.get_net_list()) {
    if (global_supply_nets.contains(net.get_name())) {
      continue;
    }
    std::vector<std::pair<int32_t, std::string>> terms;
    std::unordered_set<int32_t> seen_inst;
    for (const NetPin& pin : net.get_net_pin_list()) {
      if (pin.get_io()) {
        continue;
      }
      const auto it = name_to_idx.find(pin.get_instance_name());
      if (it == name_to_idx.end()) {
        continue;
      }
      const int32_t idx = it->second;
      if (instances[idx].is_delete_instance()) {
        continue;
      }
      seen_inst.insert(idx);
      terms.emplace_back(idx, pin.get_pin_name());
    }
    bool via_global_connect = false;
    bool gc_is_power = false;
    if (const auto gc_it = global_macro_bindings.find(net.get_name()); gc_it != global_macro_bindings.end()) {
      for (const auto& b : gc_it->second) {
        if (seen_inst.insert(b.macro_idx).second) {
          terms.emplace_back(b.macro_idx, b.pin_name);
        }
        via_global_connect = true;
        gc_is_power = gc_is_power || b.is_power;
      }
    }
    if (seen_inst.size() < 2 || seen_inst.size() > 32) {
      continue;
    }
    std::vector<std::pair<int32_t, std::string>> net_pads;
    std::vector<std::pair<int32_t, std::string>> net_macros;
    for (const auto& [idx, pname] : terms) {
      if (signal_pad_set.contains(idx)) {
        net_pads.emplace_back(idx, pname);
      } else if (instances[idx].get_macro()) {
        net_macros.emplace_back(idx, pname);
      }
    }
    if (!net_pads.empty() && !net_macros.empty()) {
      const bool is_pg = net.get_pdn() || net.get_power() || net.get_ground() || via_global_connect;
      const bool is_pwr = net.get_power() || (via_global_connect && gc_is_power);
      const bool is_gnd = net.get_ground() || (via_global_connect && !gc_is_power);
      for (const auto& [p_idx, p_pin] : net_pads) {
        bool pad_pg = is_pg;
        if (!pad_pg) {
          if (const auto m_it = masters.find(instances[p_idx].get_master_name()); m_it != masters.end()) {
            const auto& pg_shapes = m_it->second.get_pg_pin_shapes();
            pad_pg = std::any_of(pg_shapes.begin(), pg_shapes.end(), [&](const auto& s) { return s.get_pin_name() == p_pin; });
          }
        }
        for (const auto& [m_idx, m_pin] : net_macros) {
          auto& agg = direct_links[p_idx][m_idx];
          ++agg.link_count;
          agg.is_dedicated_pg = agg.is_dedicated_pg || pad_pg;
          agg.is_power = agg.is_power || is_pwr;
          agg.is_ground = agg.is_ground || is_gnd;
          if (!m_pin.empty()) {
            agg.macro_pins.insert(m_pin);
          }
        }
      }
    }
    if (seen_inst.size() <= 4) {
      const size_t sn_idx = small_nets.size();
      small_nets.push_back({std::move(terms)});
      for (int32_t idx : seen_inst) {
        inst_to_small_nets[idx].push_back(sn_idx);
      }
    }
  }

  std::unordered_map<int32_t, PadMacroLink> pad_affinity;
  std::unordered_map<int32_t, int32_t> direct_pad_count;
  for (int32_t p_idx : signal_pads) {
    const auto it = direct_links.find(p_idx);
    if (it == direct_links.end() || it->second.empty()) {
      continue;
    }
    int32_t best_macro = -1;
    const DirectAgg* best_agg = nullptr;
    for (const auto& [m_idx, agg] : it->second) {
      if (best_agg == nullptr || std::tie(agg.is_dedicated_pg, agg.link_count) > std::tie(best_agg->is_dedicated_pg, best_agg->link_count)) {
        best_macro = m_idx;
        best_agg = &agg;
      }
    }
    if (best_macro >= 0) {
      pad_affinity[p_idx] = {best_macro, 1, best_agg->is_dedicated_pg, best_agg->is_power, best_agg->is_ground, best_agg->macro_pins};
      ++direct_pad_count[best_macro];
    }
  }

  for (int32_t p_idx : signal_pads) {
    if (pad_affinity.contains(p_idx)) {
      continue;
    }
    const auto sn_it = inst_to_small_nets.find(p_idx);
    if (sn_it == inst_to_small_nets.end()) {
      continue;
    }
    std::map<int32_t, std::set<std::string>> reached;
    for (size_t n1 : sn_it->second) {
      for (const auto& [cell_idx, _] : small_nets[n1].terminals) {
        if (cell_idx == p_idx || signal_pad_set.contains(cell_idx) || instances[cell_idx].get_macro()) {
          continue;
        }
        const auto cn_it = inst_to_small_nets.find(cell_idx);
        if (cn_it == inst_to_small_nets.end()) {
          continue;
        }
        for (size_t n2 : cn_it->second) {
          if (n2 == n1) {
            continue;
          }
          for (const auto& [m_idx, m_pin] : small_nets[n2].terminals) {
            if (instances[m_idx].get_macro() && direct_pad_count[m_idx] >= 2) {
              reached[m_idx].insert(m_pin);
            }
          }
        }
      }
    }
    if (reached.size() == 1) {
      const auto& [m_idx, pins] = *reached.begin();
      pad_affinity[p_idx] = {m_idx, 2, false, false, false, pins};
    }
  }

  std::map<int32_t, std::vector<std::pair<int32_t, PadMacroLink>>> grouped;
  for (int32_t p_idx : signal_pads) {
    if (const auto it = pad_affinity.find(p_idx); it != pad_affinity.end()) {
      grouped[it->second.macro_idx].emplace_back(p_idx, it->second);
    }
  }
  std::vector<MacroPadCluster> clusters;
  std::unordered_set<int32_t> clustered_pads;
  for (auto& [m_idx, members] : grouped) {
    const bool placed = instances[m_idx].get_placed();
    const bool has_pg = std::any_of(members.begin(), members.end(), [](const auto& kv) { return kv.second.is_dedicated_pg; });
    if (members.size() < 2 && !(placed && has_pg)) {
      continue;
    }
    MacroPadCluster cluster;
    cluster.id = static_cast<int32_t>(clusters.size());
    cluster.macro_idx = m_idx;
    cluster.placed = placed;
    for (const auto& [p_idx, _] : members) {
      cluster.total_width += masters.at(instances[p_idx].get_master_name()).get_width();
      clustered_pads.insert(p_idx);
    }
    cluster.members = std::move(members);
    clusters.push_back(std::move(cluster));
  }
  if (clusters.empty()) {
    assign_digital_buses(signal_pads);
    return plans;
  }

  std::vector<int32_t> unclustered_pads;
  int64_t total_signal_width = 0;
  for (int32_t p_idx : signal_pads) {
    total_signal_width += masters.at(instances[p_idx].get_master_name()).get_width();
    if (!clustered_pads.contains(p_idx)) {
      unclustered_pads.push_back(p_idx);
    }
  }
  const int64_t balanced_budget = (total_signal_width + 3) / 4;

  std::sort(clusters.begin(), clusters.end(), [&](const MacroPadCluster& a, const MacroPadCluster& b) {
    return std::tie(b.placed, b.total_width, instances[a.macro_idx].get_name())
           < std::tie(a.placed, a.total_width, instances[b.macro_idx].get_name());
  });

  auto pin_rects_for_member = [&](const Instance& macro, const PadMacroLink& link) -> std::vector<PlanarRect> {
    std::vector<PlanarRect> rects;
    if (!macro.get_placed()) {
      return rects;
    }
    for (const auto& shape : macro.get_pin_shape_list()) {
      if (link.macro_pins.contains(shape.get_pin_name())) {
        rects.push_back(shape);
      }
    }
    if (rects.empty()) {
      rects.push_back(macro.get_bounding_rect());
    }
    return rects;
  };

  auto member_edge_metrics = [&](const Instance& macro, const PadMacroLink& link, size_t side) -> std::pair<int64_t, int64_t> {
    const auto rects = pin_rects_for_member(macro, link);
    int64_t best_dist = std::numeric_limits<int64_t>::max();
    int64_t along_sum = 0;
    for (const auto& r : rects) {
      const auto [d, along] = rectEdgeMetrics(kEdges[side].type, die, macro.get_bounding_rect(), r);
      best_dist = std::min(best_dist, d);
      along_sum += along;
    }
    return {best_dist, rects.empty() ? 0 : along_sum / static_cast<int64_t>(rects.size())};
  };

  auto sort_members_for_side = [&](std::vector<std::pair<int32_t, PadMacroLink>>& members, const Instance& macro, bool placed, size_t side) {
    if (placed) {
      std::sort(members.begin(), members.end(), [&](const auto& a, const auto& b) {
        const auto [da, ta] = member_edge_metrics(macro, a.second, side);
        const auto [db_dist, tb] = member_edge_metrics(macro, b.second, side);
        const int32_t pg_a = a.second.is_dedicated_pg ? 0 : 1;
        const int32_t pg_b = b.second.is_dedicated_pg ? 0 : 1;
        const int32_t gnd_a = a.second.is_ground ? 1 : 0;
        const int32_t gnd_b = b.second.is_ground ? 1 : 0;
        if (std::tie(ta, da, pg_a, gnd_a) != std::tie(tb, db_dist, pg_b, gnd_b)) {
          return std::tie(ta, da, pg_a, gnd_a) < std::tie(tb, db_dist, pg_b, gnd_b);
        }
        return naturalNameLess(instances[a.first].get_name(), instances[b.first].get_name());
      });
    } else {
      std::sort(members.begin(), members.end(), [&](const auto& a, const auto& b) {
        const int32_t pg_a = a.second.is_dedicated_pg ? 0 : 1;
        const int32_t pg_b = b.second.is_dedicated_pg ? 0 : 1;
        const int32_t gnd_a = a.second.is_ground ? 1 : 0;
        const int32_t gnd_b = b.second.is_ground ? 1 : 0;
        if (std::tie(a.second.hop, pg_a, gnd_a) != std::tie(b.second.hop, pg_b, gnd_b)) {
          return std::tie(a.second.hop, pg_a, gnd_a) < std::tie(b.second.hop, pg_b, gnd_b);
        }
        return naturalNameLess(instances[a.first].get_name(), instances[b.first].get_name());
      });
    }
  };

  for (auto& cluster : clusters) {
    const Instance& macro = instances[cluster.macro_idx];
    size_t primary_side = 0;
    size_t corner_adj_side = 1;
    if (cluster.placed) {
      std::array<int64_t, 4> edge_score{};
      for (size_t s = 0; s < kEdges.size(); ++s) {
        int64_t score = 0;
        for (const auto& [p_idx, link] : cluster.members) {
          const int64_t w = link.is_dedicated_pg ? 4 : (link.hop == 1 ? 2 : 1);
          score += w * member_edge_metrics(macro, link, s).first;
        }
        edge_score[s] = score;
      }
      primary_side = static_cast<size_t>(std::min_element(edge_score.begin(), edge_score.end()) - edge_score.begin());
      const size_t next_s = (primary_side + 1) % 4;
      const size_t prev_s = (primary_side + 3) % 4;
      corner_adj_side = edge_score[next_s] <= edge_score[prev_s] ? next_s : prev_s;
    } else {
      int64_t best_slack = std::numeric_limits<int64_t>::lowest();
      for (size_t s = 0; s < kEdges.size(); ++s) {
        const int64_t slack = avail_signal_cap[s] - used_signal_width[s];
        if (slack > best_slack) {
          best_slack = slack;
          primary_side = s;
        }
      }
      corner_adj_side = (primary_side + 1) % 4;
    }

    sort_members_for_side(cluster.members, macro, cluster.placed, primary_side);

    auto record_center = [&](size_t side, const std::vector<std::pair<int32_t, PadMacroLink>>& slice) {
      if (!cluster.placed || slice.empty() || plans[side].desired_cluster_center.has_value()) {
        return;
      }
      int64_t weighted_sum = 0;
      int64_t weight_total = 0;
      for (const auto& [_, link] : slice) {
        const int64_t w = link.is_dedicated_pg ? 4 : (link.hop == 1 ? 2 : 1);
        weighted_sum += w * member_edge_metrics(macro, link, side).second;
        weight_total += w;
      }
      if (weight_total > 0) {
        plans[side].desired_cluster_center = weighted_sum / weight_total;
        plans[side].desired_cluster_id = cluster.id;
      }
    };

    const int64_t remaining_primary = std::max<int64_t>(0, avail_signal_cap[primary_side] - used_signal_width[primary_side]);
    const int64_t remaining_adj = std::max<int64_t>(0, avail_signal_cap[corner_adj_side] - used_signal_width[corner_adj_side]);
    const bool avoid_mid_cluster_pkg_split
        = (spacing > 0 && cluster.total_width > spacing
           && cluster.total_width <= std::min(remaining_primary, spacing) + std::min(remaining_adj, spacing))
          || (max_sigs > 0 && static_cast<int32_t>(cluster.members.size()) > max_sigs && cluster.total_width <= remaining_primary + remaining_adj
              && static_cast<int32_t>(cluster.members.size()) <= 2 * max_sigs);
    if (cluster.total_width <= remaining_primary && !avoid_mid_cluster_pkg_split) {
      for (const auto& [p_idx, _] : cluster.members) {
        plans[primary_side].slots.push_back({p_idx, cluster.id});
        used_signal_width[primary_side] += masters.at(instances[p_idx].get_master_name()).get_width();
      }
      record_center(primary_side, cluster.members);
    } else {
      int64_t max_primary = remaining_primary;
      if (spacing > 0 && cluster.total_width > spacing && cluster.total_width - std::min(remaining_primary, spacing) <= remaining_adj) {
        max_primary = std::min(remaining_primary, spacing);
      }
      const int64_t min_primary = std::max<int64_t>(0, cluster.total_width - remaining_adj);
      const int64_t target_primary = std::max<int64_t>(0, balanced_budget - used_signal_width[primary_side]);
      const int64_t primary_budget = min_primary <= max_primary
                                         ? std::clamp(target_primary, min_primary, max_primary)
                                         : std::max(remaining_primary, std::max<int64_t>((cluster.total_width + 1) / 2, target_primary));
      const bool wrap_at_head = (corner_adj_side == (primary_side + 3) % 4);
      std::vector<std::pair<int32_t, PadMacroLink>> primary_slice;
      std::vector<std::pair<int32_t, PadMacroLink>> adj_slice;
      int64_t acc = 0;
      if (wrap_at_head) {
        for (auto it = cluster.members.rbegin(); it != cluster.members.rend(); ++it) {
          const int64_t w = masters.at(instances[it->first].get_master_name()).get_width();
          if (acc + w <= primary_budget || primary_slice.empty()) {
            primary_slice.push_back(*it);
            acc += w;
          } else {
            adj_slice.push_back(*it);
          }
        }
        std::reverse(primary_slice.begin(), primary_slice.end());
        std::reverse(adj_slice.begin(), adj_slice.end());
      } else {
        for (const auto& member : cluster.members) {
          const int64_t w = masters.at(instances[member.first].get_master_name()).get_width();
          if (acc + w <= primary_budget || primary_slice.empty()) {
            primary_slice.push_back(member);
            acc += w;
          } else {
            adj_slice.push_back(member);
          }
        }
      }
      sort_members_for_side(adj_slice, macro, cluster.placed, corner_adj_side);
      for (const auto& [p_idx, _] : primary_slice) {
        plans[primary_side].slots.push_back({p_idx, cluster.id});
        used_signal_width[primary_side] += masters.at(instances[p_idx].get_master_name()).get_width();
      }
      for (const auto& [p_idx, _] : adj_slice) {
        plans[corner_adj_side].slots.push_back({p_idx, cluster.id});
        used_signal_width[corner_adj_side] += masters.at(instances[p_idx].get_master_name()).get_width();
      }
      record_center(primary_side, primary_slice);
      record_center(corner_adj_side, adj_slice);
    }
  }

  assign_digital_buses(std::move(unclustered_pads));
  return plans;
}

// ============================================================================
// Stage 3: Per-side power group sizing (4 constraints + netlist floor)
// ============================================================================

std::array<int64_t, 4> IOCellPlacer::sizePowerGroups(const std::array<std::vector<AtomicSignalUnit>, 4>& side_units,
                                                     const std::array<int64_t, 4>& side_line_len, const std::array<int64_t, 4>& side_sig_width,
                                                     const std::array<int64_t, 4>& side_sig_count, int64_t single_pkg_span, int64_t spacing,
                                                     const FillerSolver& filler_solver) const
{
  const auto& db = FPDM.getDatabase();
  const int32_t max_sigs = _config.io_cell_power_max_signals_per_group;
  const int32_t min_groups = effectiveMinGroupsPerSide();

  std::map<std::string, int64_t> netlist_power_counts;
  for (const auto& instance : db.get_instance_list()) {
    if (!instance.is_delete_instance() && instance.is_from_netlist() && powerMember(instance.get_master_name()) != nullptr) {
      ++netlist_power_counts[instance.get_master_name()];
    }
  }
  // Each validated package contains one slot per distinct power master.
  int64_t required_groups = 0;
  for (const auto& member : _definition.power_members) {
    required_groups = std::max(required_groups, netlist_power_counts[member.master_name]);
  }

  std::array<int64_t, 4> target_groups{};
  for (size_t i = 0; i < kEdges.size(); ++i) {
    if (_config.io_cell_power_groups_per_side[i].has_value()) {
      target_groups[i] = *_config.io_cell_power_groups_per_side[i];
    } else {
      const int64_t n_min = min_groups;
      const int64_t n_sso = (max_sigs > 0 && side_sig_count[i] > 0) ? (side_sig_count[i] + max_sigs - 1) / max_sigs : 0;
      const int64_t n_edge
          = (side_line_len[i] > 0 && spacing + single_pkg_span > 0) ? (side_line_len[i] + spacing + single_pkg_span - 1) / (spacing + single_pkg_span) : 1;
      int64_t n_sig_w = (side_sig_width[i] > 0 && spacing > 0) ? (side_sig_width[i] + spacing - 1) / spacing : 0;
      if (n_sig_w >= 2 && static_cast<int64_t>(side_units[i].size()) >= n_sig_w
          && (n_sig_w + 1) * single_pkg_span + side_sig_width[i] <= side_line_len[i]) {
        ++n_sig_w;
      }
      target_groups[i] = std::max({n_min, n_sso, n_edge, n_sig_w});
    }
  }

  int64_t total_planned_groups = target_groups[0] + target_groups[1] + target_groups[2] + target_groups[3];
  if (total_planned_groups >= required_groups) {
    return target_groups;
  }
  const auto& masters = db.get_cell_master_map();
  const int64_t corner = masters.at(_definition.corner_master_name).get_width();
  std::array<int64_t, 4> depths{};
  for (size_t s = 0; s < kEdges.size(); ++s) {
    for (const auto& member : _definition.power_members) {
      depths[s] = std::max<int64_t>(depths[s], masters.at(member.master_name).get_height());
    }
    for (const auto& unit : side_units[s]) {
      for (const auto& slot : unit.slots) {
        const auto& pad = db.get_instance_list()[slot.instance_idx];
        depths[s] = std::max<int64_t>(depths[s], masters.at(pad.get_master_name()).get_height());
      }
    }
  }
  while (total_planned_groups < required_groups) {
    int32_t best_side = -1;
    std::tuple<bool, int, int64_t, int64_t> best;
    for (size_t s = 0; s < kEdges.size(); ++s) {
      if (_config.io_cell_power_groups_per_side[s].has_value()) {
        continue;
      }
      const int64_t rem = side_line_len[s] - side_sig_width[s] - target_groups[s] * single_pkg_span;
      const int64_t keepout = depths[s] > corner ? std::max<int64_t>(0, depths[(s + 1) % 4] - corner) : 0;
      const int64_t after = rem - single_pkg_span;
      // Prefer a side that closes exactly after adding the package. If all sides
      // overflow, retain the deficit so the capacity report can request growth.
      const int exact_gain = int(filler_solver.isExact(after)) - int(filler_solver.isExact(rem));
      const auto score = std::tuple{after >= keepout, exact_gain, after - keepout, side_line_len[s] / (target_groups[s] + 1)};
      if (best_side < 0 || score > best) {
        best_side = static_cast<int32_t>(s);
        best = score;
      }
    }
    if (best_side < 0) {
      break;
    }
    ++target_groups[best_side];
    ++total_planned_groups;
  }
  return target_groups;
}

// ============================================================================
// Stage 4: Plan A1 + Analog/Digital Dual-Zone Block Assembly
// ============================================================================

std::array<std::vector<IOCellPlacer::SideBlock>, 4> IOCellPlacer::buildSideBlocks(
    const std::array<SideSignalPlan, 4>& signal_plans, const std::array<std::vector<AtomicSignalUnit>, 4>& side_units,
    const std::array<int64_t, 4>& side_line_len, const std::array<int64_t, 4>& side_sig_width, const std::array<int64_t, 4>& side_sig_count,
    std::array<int64_t, 4>& target_groups, std::array<int64_t, 4>& free, int64_t corner, int64_t single_pkg_span, int64_t spacing) const
{
  const auto& db = FPDM.getDatabase();
  const auto& masters = db.get_cell_master_map();
  const auto& instances = db.get_instance_list();
  const int32_t max_sigs = _config.io_cell_power_max_signals_per_group;

  auto partition_units = [&](const std::vector<AtomicSignalUnit>& units, size_t s, size_t k_chunks,
                             bool weight_ends_half = false) -> std::vector<std::pair<size_t, size_t>> {
    const size_t u_cnt = units.size();
    if (u_cnt == 0 || k_chunks == 0) {
      return {};
    }
    k_chunks = std::min(k_chunks, u_cnt);
    if (k_chunks == 1) {
      return {{0, u_cnt}};
    }
    std::vector<int64_t> pref_w(u_cnt + 1, 0);
    for (size_t u = 0; u < u_cnt; ++u) {
      pref_w[u + 1] = pref_w[u] + units[u].width;
    }
    const bool check_sp = !_config.io_cell_power_groups_per_side[s].has_value() && spacing > 0;
    struct ChunkCost
    {
      int64_t overflow = std::numeric_limits<int64_t>::max();
      __int128 sum_sq = 0;
    };
    std::vector<std::vector<ChunkCost>> dp(k_chunks, std::vector<ChunkCost>(u_cnt + 1));
    std::vector<std::vector<size_t>> prev(k_chunks, std::vector<size_t>(u_cnt + 1, 0));
    auto chunk_cost = [&](size_t c_idx, size_t u_beg, size_t u_end) -> ChunkCost {
      const int64_t cw = pref_w[u_end] - pref_w[u_beg];
      const bool interior = !weight_ends_half || (c_idx > 0 && c_idx + 1 < k_chunks);
      const int64_t ov = (check_sp && interior && (u_end - u_beg > 1) && cw > spacing) ? (cw - spacing) : 0;
      const int64_t scale = (weight_ends_half && (c_idx == 0 || c_idx + 1 == k_chunks)) ? 2 : 1;
      return {ov, static_cast<__int128>(scale) * static_cast<__int128>(cw) * static_cast<__int128>(cw)};
    };
    for (size_t j = 1; j <= u_cnt - (k_chunks - 1); ++j) {
      dp[0][j] = chunk_cost(0, 0, j);
      prev[0][j] = 0;
    }
    for (size_t c = 1; c < k_chunks; ++c) {
      const size_t min_j = c + 1;
      const size_t max_j = u_cnt - (k_chunks - 1 - c);
      for (size_t j = min_j; j <= max_j; ++j) {
        for (size_t i = c; i < j; ++i) {
          if (dp[c - 1][i].overflow == std::numeric_limits<int64_t>::max()) {
            continue;
          }
          const ChunkCost cc = chunk_cost(c, i, j);
          const int64_t cand_ov = dp[c - 1][i].overflow + cc.overflow;
          const __int128 cand_sq = dp[c - 1][i].sum_sq + cc.sum_sq;
          if (cand_ov < dp[c][j].overflow || (cand_ov == dp[c][j].overflow && cand_sq <= dp[c][j].sum_sq)) {
            dp[c][j] = {cand_ov, cand_sq};
            prev[c][j] = i;
          }
        }
      }
    }
    std::vector<std::pair<size_t, size_t>> ranges(k_chunks);
    size_t cur_end = u_cnt;
    for (size_t c = k_chunks; c-- > 0;) {
      const size_t cur_beg = (c == 0) ? 0 : prev[c][cur_end];
      ranges[c] = {cur_beg, cur_end};
      cur_end = cur_beg;
    }
    return ranges;
  };

  auto compute_chunks_for_units = [&](const std::vector<AtomicSignalUnit>& units, size_t s, int64_t n_groups) -> size_t {
    if (units.empty() || n_groups <= 1) {
      return units.empty() ? 0 : 1;
    }
    int64_t u_sig_cnt = 0;
    int64_t u_sig_w = 0;
    for (const auto& u : units) {
      u_sig_cnt += static_cast<int64_t>(u.slots.size());
      u_sig_w += u.width;
    }
    const bool explicit_side = _config.io_cell_power_groups_per_side[s].has_value();
    const int64_t k_sso = (max_sigs > 0) ? std::max<int64_t>(1, (u_sig_cnt + max_sigs - 1) / max_sigs - 1) : 1;
    const int64_t k_span = (!explicit_side && spacing > 0) ? std::max<int64_t>(1, (u_sig_w + spacing - 1) / spacing) : 1;
    const int64_t max_interior = std::min<int64_t>(n_groups - 1, static_cast<int64_t>(units.size()));
    size_t k_sig = static_cast<size_t>(std::clamp<int64_t>(std::max(k_sso, k_span), 1, std::max<int64_t>(1, max_interior)));
    if (!explicit_side && spacing > 0) {
      while (k_sig < static_cast<size_t>(max_interior)) {
        const auto ranges = partition_units(units, s, k_sig);
        bool overflow = false;
        for (const auto& [ub, ue] : ranges) {
          if (ue - ub > 1) {
            int64_t cw = 0;
            for (size_t u = ub; u < ue; ++u) {
              cw += units[u].width;
            }
            if (cw > spacing) {
              overflow = true;
              break;
            }
          }
        }
        if (!overflow) {
          break;
        }
        ++k_sig;
      }
    }
    return k_sig;
  };

  for (size_t i = 0; i < kEdges.size(); ++i) {
    if (_config.io_cell_power_groups_per_side[i].has_value() || spacing <= 0 || side_units[i].size() <= 1 || target_groups[i] < 2) {
      continue;
    }
    for (int32_t retry = 0; retry < 4; ++retry) {
      const size_t k_sig = compute_chunks_for_units(side_units[i], i, target_groups[i]);
      const auto ranges = partition_units(side_units[i], i, k_sig);
      bool overflow = false;
      for (const auto& [ub, ue] : ranges) {
        if (ue - ub > 1) {
          int64_t cw = 0;
          for (size_t u = ub; u < ue; ++u) {
            cw += side_units[i][u].width;
          }
          if (cw > spacing) {
            overflow = true;
            break;
          }
        }
      }
      if (!overflow || (target_groups[i] + 1) * single_pkg_span + side_sig_width[i] > side_line_len[i]) {
        break;
      }
      ++target_groups[i];
    }
  }

  for (size_t i = 0; i < kEdges.size(); ++i) {
    free[i] = side_line_len[i] - (target_groups[i] * single_pkg_span + side_sig_width[i]);
  }

  // Distribute ring/POC cells as individual count=1 runs to the freest sides.
  std::array<std::vector<CellRun>, 4> side_ring_cells;
  for (const auto& ring : _definition.ring_members) {
    const int64_t width = masters.at(ring.master_name).get_width();
    const auto counts = distributeRing(free, width, ring.count);
    for (size_t i = 0; i < counts.size(); ++i) {
      for (int64_t c = 0; c < counts[i]; ++c) {
        side_ring_cells[i].push_back({Role::kRing, ring.master_name, 0, 1, -1});
      }
      free[i] -= counts[i] * width;
    }
  }

  std::array<std::vector<SideBlock>, 4> side_blocks;
  std::map<std::string, int32_t> ring_name_seq;

  for (size_t s = 0; s < kEdges.size(); ++s) {
    const Edge& edge = kEdges[s];
    const auto& members = _definition.power_members;
    const auto& units = side_units[s];
    const int64_t n_groups = target_groups[s];
    auto& blocks = side_blocks[s];
    int64_t emitted_pkgs = 0;
    // Attach ring_cells directly onto the IO-supply end of the outer power package so local +X adjacency
    // matches across all 4 edges (leading start of pkg 0 on reverse_package Right/Top; trailing end of pkg N-1 on Bottom/Left).
    const int64_t ring_target_pkg = edge.reverse_package ? 0 : (n_groups - 1);

    auto append_ring = [&](SideBlock& blk) {
      for (auto rr : side_ring_cells[s]) {
        const int64_t w = masters.at(rr.master).get_width();
        rr.name = "IO_RING_" + rr.master + "_" + std::to_string(ring_name_seq[rr.master]++);
        blk.cells.push_back(std::move(rr));
        blk.width += w;
      }
    };
    auto append_power_pkg = [&](SideBlock& blk) {
      const bool attach_ring = !side_ring_cells[s].empty() && (emitted_pkgs == ring_target_pkg);
      ++emitted_pkgs;
      if (attach_ring && edge.reverse_package) {
        append_ring(blk);
      }
      blk.has_power = true;
      for (size_t j = 0; j < members.size(); ++j) {
        const auto& member = members[edge.reverse_package ? members.size() - 1 - j : j];
        const int64_t w = masters.at(member.master_name).get_width();
        blk.cells.push_back({Role::kPower, member.master_name, 0, 1, -1});
        blk.width += w;
      }
      if (attach_ring && !edge.reverse_package) {
        append_ring(blk);
      }
    };
    auto append_unit = [&](SideBlock& blk, const AtomicSignalUnit& unit) {
      const size_t beg_idx = blk.cells.size();
      for (const auto& slot : unit.slots) {
        const std::string& mname = instances[slot.instance_idx].get_master_name();
        const int64_t w = masters.at(mname).get_width();
        blk.cells.push_back({Role::kSignal, mname, 0, 1, slot.instance_idx, instances[slot.instance_idx].get_name()});
        blk.width += w;
      }
      if (unit.cluster_id >= 0 && unit.cluster_id == signal_plans[s].desired_cluster_id) {
        blk.has_desired_cluster = true;
        blk.cluster_begin_idx = beg_idx;
        blk.cluster_end_idx = blk.cells.size();
      }
    };

    auto append_a1_zone = [&](const std::vector<AtomicSignalUnit>& zone_units, int64_t zone_groups, bool sig_after_single_pwr) {
      if (zone_groups <= 0) {
        return;
      }
      if (zone_units.empty()) {
        for (int64_t g = 0; g < zone_groups; ++g) {
          SideBlock blk;
          append_power_pkg(blk);
          blocks.push_back(std::move(blk));
        }
        return;
      }
      if (zone_groups == 1) {
        SideBlock blk;
        if (sig_after_single_pwr) {
          append_power_pkg(blk);
          for (const auto& u : zone_units) {
            append_unit(blk, u);
          }
        } else {
          for (const auto& u : zone_units) {
            append_unit(blk, u);
          }
          append_power_pkg(blk);
        }
        blocks.push_back(std::move(blk));
        return;
      }
      int64_t z_sig_w = 0;
      for (const auto& u : zone_units) {
        z_sig_w += u.width;
      }
      const bool explicit_side = _config.io_cell_power_groups_per_side[s].has_value();
      const bool tight_flank_spill
          = !explicit_side && spacing > 0 && z_sig_w > (zone_groups - 1) * spacing
            && static_cast<int64_t>(zone_units.size()) >= zone_groups
            && (n_groups + 1) * single_pkg_span + side_sig_width[s] > side_line_len[s];
      if (tight_flank_spill) {
        const size_t k_total = std::min<size_t>(static_cast<size_t>(zone_groups + 1), zone_units.size());
        const auto ranges = partition_units(zone_units, s, k_total, /*weight_ends_half=*/true);
        SideBlock core_blk;
        for (size_t c = 0; c < ranges.size(); ++c) {
          for (size_t u = ranges[c].first; u < ranges[c].second; ++u) {
            append_unit(core_blk, zone_units[u]);
          }
          if (c < static_cast<size_t>(zone_groups)) {
            append_power_pkg(core_blk);
          }
        }
        for (size_t g = ranges.size(); g < static_cast<size_t>(zone_groups); ++g) {
          append_power_pkg(core_blk);
        }
        blocks.push_back(std::move(core_blk));
        return;
      }
      const size_t k_sig = compute_chunks_for_units(zone_units, s, zone_groups);
      const auto ranges = partition_units(zone_units, s, k_sig);
      const int64_t extra = zone_groups - (static_cast<int64_t>(ranges.size()) + 1);
      const int64_t extra_left = extra / 2;
      const int64_t extra_right = extra - extra_left;
      for (int64_t g = 0; g < extra_left; ++g) {
        SideBlock blk;
        append_power_pkg(blk);
        blocks.push_back(std::move(blk));
      }
      SideBlock core_blk;
      append_power_pkg(core_blk);
      for (const auto& [ub, ue] : ranges) {
        for (size_t u = ub; u < ue; ++u) {
          append_unit(core_blk, zone_units[u]);
        }
        append_power_pkg(core_blk);
      }
      blocks.push_back(std::move(core_blk));
      for (int64_t g = 0; g < extra_right; ++g) {
        SideBlock blk;
        append_power_pkg(blk);
        blocks.push_back(std::move(blk));
      }
    };

    // Check for placed macro/analog cluster requiring Dual-Zone Analog/Digital Decoupling.
    std::optional<size_t> cluster_u_idx;
    if (signal_plans[s].desired_cluster_center.has_value() && signal_plans[s].desired_cluster_id >= 0) {
      for (size_t u = 0; u < units.size(); ++u) {
        if (units[u].cluster_id == signal_plans[s].desired_cluster_id) {
          cluster_u_idx = u;
          break;
        }
      }
    }

    if (cluster_u_idx.has_value()) {
      const AtomicSignalUnit& macro_unit = units[*cluster_u_idx];
      std::vector<AtomicSignalUnit> digital_units;
      for (size_t u = 0; u < units.size(); ++u) {
        if (u != *cluster_u_idx) {
          digital_units.push_back(units[u]);
        }
      }
      const int64_t x_target = *signal_plans[s].desired_cluster_center - corner;
      const bool macro_upper = (x_target >= side_line_len[s] / 2);

      if (n_groups == 1) {
        // Single power group on side: place PWR_0 between digital_units and macro_unit so PG separates analog & digital.
        SideBlock blk;
        if (macro_upper) {
          for (const auto& du : digital_units) {
            append_unit(blk, du);
          }
          append_power_pkg(blk);
          append_unit(blk, macro_unit);
        } else {
          append_unit(blk, macro_unit);
          append_power_pkg(blk);
          for (const auto& du : digital_units) {
            append_unit(blk, du);
          }
        }
        blocks.push_back(std::move(blk));
      } else {
        // Dual-Zone Decoupling (N_s >= 2):
        //   1. AnchorBlock places pure [macro_unit] on the corner-facing side of [PWR_near] (aligned directly to x_target).
        //   2. Far digital/supply zone covers the opposite half of Core with [digital_units] + remaining (N_s - 1) power groups.
        const int64_t dist_near_end = macro_upper ? std::max<int64_t>(0, side_line_len[s] - x_target) : std::max<int64_t>(0, x_target);
        const bool need_corner_extra_pwr
            = !_config.io_cell_power_groups_per_side[s].has_value() && spacing > 0 && dist_near_end > spacing + macro_unit.width && n_groups >= 3;
        const int64_t corner_extra = need_corner_extra_pwr ? 1 : 0;
        const int64_t far_groups = n_groups - 1 - corner_extra;

        if (macro_upper) {
          append_a1_zone(digital_units, far_groups, /*sig_after_single_pwr=*/true);
          SideBlock anchor_blk;
          append_power_pkg(anchor_blk);
          append_unit(anchor_blk, macro_unit);
          blocks.push_back(std::move(anchor_blk));
          for (int64_t g = 0; g < corner_extra; ++g) {
            SideBlock cblk;
            append_power_pkg(cblk);
            blocks.push_back(std::move(cblk));
          }
        } else {
          for (int64_t g = 0; g < corner_extra; ++g) {
            SideBlock cblk;
            append_power_pkg(cblk);
            blocks.push_back(std::move(cblk));
          }
          SideBlock anchor_blk;
          append_unit(anchor_blk, macro_unit);
          append_power_pkg(anchor_blk);
          blocks.push_back(std::move(anchor_blk));
          append_a1_zone(digital_units, far_groups, /*sig_after_single_pwr=*/false);
        }
      }
    } else {
      (void) side_sig_count;
      append_a1_zone(units, n_groups, /*sig_after_single_pwr=*/true);
    }

    // Pre-assign planned power names once across all blocks on side s so bondpad exclusions and diagnostics match normalizePowerInstanceNames.
    std::vector<CellRun> flat;
    for (const auto& blk : blocks) {
      flat.insert(flat.end(), blk.cells.begin(), blk.cells.end());
    }
    assignPlannedPowerNames(s, flat);
    size_t cursor_idx = 0;
    for (auto& blk : blocks) {
      for (auto& c : blk.cells) {
        c.name = std::move(flat[cursor_idx++].name);
      }
    }
  }

  return side_blocks;
}

// ============================================================================
// Stage 5: Unified Parametric Side Layout Solver (used by base & bondpad modes)
// ============================================================================

IOCellPlacer::SideLayoutResult IOCellPlacer::solveSideLayout(size_t side_idx, const std::vector<SideBlock>& blocks, const SideSignalPlan& sig_plan,
                                                             const std::vector<int64_t>& min_cell_gaps, int64_t tail, int64_t corner_reserve,
                                                             bool center_when_free, bool strict_pg_projection, const PlanarRect& die,
                                                             const PlanarRect& core, const FillerSolver& filler_solver) const
{
  SideLayoutResult res;
  const auto& db = FPDM.getDatabase();
  const auto& masters = db.get_cell_master_map();
  const Edge& edge = kEdges[side_idx];
  const int64_t corner = masters.at(_definition.corner_master_name).get_width();
  const int64_t line_len = edge.length() - 2 * corner;
  const int64_t avail_len = line_len - tail;
  const int32_t dbu = std::max(1, db.get_micron_dbu());
  const int64_t spacing = effectivePowerSpacingDbu();
  const bool enforce_spacing = !_config.io_cell_power_groups_per_side[side_idx].has_value() && spacing > 0;
  const bool has_core = core.get_width() > 0 && core.get_height() > 0;
  const bool check_pg = _config.pg_io_core_connect.enabled && has_core;

  auto emit_std_fillers = [&](std::vector<CellRun>& dst, int64_t& cur_from_corner, int64_t gap) -> bool {
    if (gap < 0) {
      return false;
    }
    if (gap == 0) {
      return true;
    }
    const FillerDecomposition fd = filler_solver.decompose(gap);
    if (fd.length != gap) {
      return false;
    }
    for (size_t j = 0; j < fd.counts.size(); ++j) {
      if (fd.counts[j] > 0) {
        dst.push_back({Role::kFiller, _definition.filler_masters[filler_solver.active_indices[j]].master_name, corner + cur_from_corner,
                       static_cast<int32_t>(fd.counts[j])});
        cur_from_corner += fd.counts[j] * filler_solver.widths[j];
      }
    }
    return true;
  };

  int64_t max_bondpad_overhang_dbu = 0;
  if (_config.io_cell_bond_pad.enable && _definition.bond_pads.configured) {
    for (const auto& [bp_name, _] : _definition.bond_pads.masters) {
      const auto [lmin, lmax] = bondPadLocalXRange(bp_name);
      const auto mit = masters.find(bp_name);
      const int64_t bw = mit != masters.end() ? mit->second.get_width() : 0;
      max_bondpad_overhang_dbu = std::max({max_bondpad_overhang_dbu, -lmin, bw > 0 ? (lmax - bw) : int64_t{0}});
    }
  }

  auto emit_gap_fillers = [&](std::vector<CellRun>& dst, int64_t& cur_from_corner, int64_t gap, const std::string& left_master,
                              const std::string& right_master, bool at_start_corner, bool at_end_corner, int64_t end_keepout) -> bool {
    if (gap < 0) {
      return false;
    }
    if (gap == 0) {
      return true;
    }
    if (!_definition.vss_filler.enabled) {
      return emit_std_fillers(dst, cur_from_corner, gap);
    }
    const std::string& vss_master = _definition.vss_filler.master_name;
    const auto& vss_cm = masters.at(vss_master);
    const int64_t w_vss = vss_cm.get_width();
    const int64_t vss_end_keepout = (at_end_corner && vss_cm.get_height() > corner) ? end_keepout : 0;
    if (w_vss <= 0 || gap < w_vss + vss_end_keepout) {
      return emit_std_fillers(dst, cur_from_corner, gap);
    }
    const bool forbid_left = !left_master.empty() && _definition.forbidden_adjacencies.contains({left_master, vss_master});
    const bool forbid_right = !right_master.empty() && _definition.forbidden_adjacencies.contains({vss_master, right_master});
    const bool forbid_self = _definition.forbidden_adjacencies.contains({vss_master, vss_master});
    const int64_t pref_iso = w_vss;
    const int64_t fallback_iso = std::min(w_vss, std::max<int64_t>(10 * dbu, max_bondpad_overhang_dbu));

    auto try_pack = [&](int64_t iso) -> bool {
      const int64_t req_L = forbid_left ? iso : 0;
      const int64_t req_R = std::max<int64_t>(forbid_right ? iso : 0, vss_end_keepout);
      if (req_L + w_vss + req_R > gap) {
        return false;
      }
      int64_t k_hi = (gap - req_L - req_R) / w_vss;
      if (forbid_self) {
        k_hi = std::min<int64_t>(k_hi, 1);
      }
      for (int64_t k = k_hi; k >= 1; --k) {
        const int64_t total_std = gap - k * w_vss;
        if (total_std < req_L + req_R) {
          continue;
        }
        int64_t left_std = -1;
        int64_t right_std = -1;
        if (req_L > 0 && req_R > 0) {
          if (const auto snapped_L = filler_solver.snapExactGap(req_L, req_L, total_std - req_R, total_std); snapped_L.has_value()) {
            left_std = *snapped_L;
            right_std = total_std - *snapped_L;
          }
        } else if (filler_solver.isExact(total_std)) {
          // Keep IO_FILL_VSS_* directly abutting legal active IO neighbors (no standard fillers between),
          // pushing sub-pitch remainder fillers toward forbidden-isolation or corner ends.
          const bool push_left = (req_L > 0) || (req_R == 0 && at_start_corner && !at_end_corner);
          left_std = push_left ? total_std : 0;
          right_std = push_left ? 0 : total_std;
        }
        if (left_std >= 0 && right_std >= 0) {
          if (!emit_std_fillers(dst, cur_from_corner, left_std)) {
            return false;
          }
          dst.push_back({Role::kGroundFiller, vss_master, corner + cur_from_corner, static_cast<int32_t>(k)});
          cur_from_corner += k * w_vss;
          return emit_std_fillers(dst, cur_from_corner, right_std);
        }
      }
      return false;
    };

    if (try_pack(pref_iso) || (fallback_iso < pref_iso && try_pack(fallback_iso))) {
      return true;
    }
    return emit_std_fillers(dst, cur_from_corner, gap);
  };

  const size_t num_blocks = blocks.size();
  std::vector<CellRun> flat_cells;
  std::vector<size_t> blk_begin(num_blocks, 0);
  std::vector<size_t> blk_end(num_blocks, 0);
  int64_t max_depth = 0;
  for (size_t m = 0; m < num_blocks; ++m) {
    blk_begin[m] = flat_cells.size();
    for (const auto& c : blocks[m].cells) {
      flat_cells.push_back(c);
      max_depth = std::max<int64_t>(max_depth, masters.at(c.master).get_height());
    }
    blk_end[m] = flat_cells.size();
  }
  res.plan.depth = max_depth;

  if (flat_cells.empty()) {
    res.required_line = filler_solver.decompose(std::max<int64_t>(tail, line_len)).length;
    int64_t cur = 0;
    if (!filler_solver.isExact(line_len) || line_len < tail
        || !emit_gap_fillers(res.plan.runs, cur, line_len, "", "", /*at_start_corner=*/true, /*at_end_corner=*/true, tail)) {
      res.fits = false;
      return res;
    }
    if (_definition.vss_filler.enabled) {
      for (const auto& r : res.plan.runs) {
        res.plan.depth = std::max<int64_t>(res.plan.depth, masters.at(r.master).get_height());
      }
    }
    res.fits = true;
    return res;
  }

  std::vector<int64_t> base_gaps(flat_cells.size() > 1 ? flat_cells.size() - 1 : 0, 0);
  for (size_t k = 0; k < base_gaps.size() && k < min_cell_gaps.size(); ++k) {
    base_gaps[k] = std::max<int64_t>(0, min_cell_gaps[k]);
  }

  // Compute expanded per-block geometry, exact Core PG projection bounds, and cluster midpoint offset.
  std::vector<int64_t> exp_width(num_blocks, 0);
  std::vector<int64_t> exp_first_pwr_rel(num_blocks, 0);
  std::vector<int64_t> exp_last_pwr_end(num_blocks, 0);
  std::vector<int64_t> blk_pg_lo(num_blocks, std::numeric_limits<int64_t>::lowest() / 4);
  std::vector<int64_t> blk_pg_hi(num_blocks, std::numeric_limits<int64_t>::max() / 4);
  std::vector<int64_t> exp_cluster_mid(num_blocks, 0);
  std::vector<std::vector<int64_t>> cell_rel_in_blk(num_blocks);

  for (size_t m = 0; m < num_blocks; ++m) {
    const size_t b0 = blk_begin[m];
    const size_t b1 = blk_end[m];
    auto& rels = cell_rel_in_blk[m];
    rels.assign(b1 - b0, 0);
    int64_t cur = 0;
    bool seen_pwr = false;
    for (size_t k = b0; k < b1; ++k) {
      rels[k - b0] = cur;
      const auto& cell = flat_cells[k];
      const int64_t w = masters.at(cell.master).get_width();
      if (powerMember(cell.master) != nullptr) {
        if (!seen_pwr) {
          seen_pwr = true;
          exp_first_pwr_rel[m] = cur;
        }
        exp_last_pwr_end[m] = cur + w;
      }
      if (check_pg && isCorePGMaster(cell.master)) {
        const auto [clo, chi] = singleCellCorePGBounds(edge, die, core, corner, cell.master);
        blk_pg_lo[m] = std::max(blk_pg_lo[m], clo - cur);
        blk_pg_hi[m] = std::min(blk_pg_hi[m], chi - cur);
      }
      cur += w;
      if (k + 1 < b1) {
        cur += base_gaps[k];
      }
    }
    exp_width[m] = cur;
    if (blocks[m].has_desired_cluster && blocks[m].cluster_begin_idx < blocks[m].cluster_end_idx) {
      const size_t cl0 = blocks[m].cluster_begin_idx;
      const size_t cl1 = blocks[m].cluster_end_idx - 1;
      const int64_t c_start = rels[cl0];
      const int64_t c_end = rels[cl1] + masters.at(blocks[m].cells[cl1].master).get_width();
      exp_cluster_mid[m] = (c_start + c_end) / 2;
    }
  }

  std::vector<int64_t> min_inter(num_blocks > 1 ? num_blocks - 1 : 0, 0);
  int64_t min_active_span = 0;
  for (size_t m = 0; m < num_blocks; ++m) {
    min_active_span += exp_width[m];
    if (m + 1 < num_blocks) {
      min_inter[m] = base_gaps[blk_end[m] - 1];
      min_active_span += min_inter[m];
    }
  }
  res.plan.active_span = min_active_span;
  res.required_line = min_active_span + tail + 2 * corner_reserve;

  if (!checkSidePowerSpacing(side_idx, flat_cells, base_gaps)) {
    res.fits = false;
    res.spacing_ok = false;
    return res;
  }

  const int64_t total_cells_and_internal_w = min_active_span - std::accumulate(min_inter.begin(), min_inter.end(), int64_t{0});
  const int64_t min_filler_needed = std::accumulate(min_inter.begin(), min_inter.end(), int64_t{0}) + tail;
  const int64_t actual_filler_budget = line_len - total_cells_and_internal_w;
  const FillerDecomposition total_fd = filler_solver.decompose(std::max(min_filler_needed, actual_filler_budget));
  if (min_active_span > avail_len || total_fd.length != actual_filler_budget) {
    res.fits = false;
    res.required_line = std::max(res.required_line, total_cells_and_internal_w + total_fd.length + 2 * corner_reserve);
    return res;
  }

  auto compute_bounds = [&](bool use_pg, int64_t res_pad, std::vector<int64_t>& min_s, std::vector<int64_t>& max_s) -> bool {
    min_s.assign(num_blocks, 0);
    max_s.assign(num_blocks, 0);
    for (size_t m = 0; m < num_blocks; ++m) {
      int64_t lo = (m == 0) ? res_pad : (min_s[m - 1] + exp_width[m - 1] + min_inter[m - 1]);
      if (use_pg) {
        lo = std::max(lo, blk_pg_lo[m]);
      }
      min_s[m] = lo;
    }
    for (size_t m = num_blocks; m-- > 0;) {
      int64_t hi = (m + 1 == num_blocks) ? (avail_len - res_pad - exp_width[m]) : (max_s[m + 1] - min_inter[m] - exp_width[m]);
      if (use_pg) {
        hi = std::min(hi, blk_pg_hi[m]);
      }
      max_s[m] = hi;
    }
    for (size_t m = 0; m < num_blocks; ++m) {
      if (min_s[m] > max_s[m]) {
        return false;
      }
    }
    return true;
  };

  std::vector<int64_t> min_s;
  std::vector<int64_t> max_s;
  int64_t active_reserve = corner_reserve;
  bool pg_active = check_pg && compute_bounds(true, active_reserve, min_s, max_s);
  if (!pg_active && check_pg && active_reserve > 0) {
    active_reserve = 0;
    pg_active = compute_bounds(true, 0, min_s, max_s);
  }
  if (!pg_active) {
    if (check_pg && strict_pg_projection) {
      res.fits = false;
      res.pg_ok = false;
      return res;
    }
    active_reserve = corner_reserve;
    if (!compute_bounds(false, active_reserve, min_s, max_s)) {
      active_reserve = 0;
      if (!compute_bounds(false, 0, min_s, max_s)) {
        res.fits = false;
        return res;
      }
    }
  }

  auto core_edge_window = [&]() -> std::pair<int64_t, int64_t> {
    if (!has_core) {
      return {0, avail_len};
    }
    switch (edge.type) {
      case IOEdgeType::kBottom:
        return {int64_t{core.get_ll_x()} - die.get_ll_x() - corner, int64_t{core.get_ur_x()} - die.get_ll_x() - corner};
      case IOEdgeType::kRight:
        return {int64_t{core.get_ll_y()} - die.get_ll_y() - corner, int64_t{core.get_ur_y()} - die.get_ll_y() - corner};
      case IOEdgeType::kTop:
        return {int64_t{die.get_ur_x()} - core.get_ur_x() - corner, int64_t{die.get_ur_x()} - core.get_ll_x() - corner};
      case IOEdgeType::kLeft:
        return {int64_t{die.get_ur_y()} - core.get_ur_y() - corner, int64_t{die.get_ur_y()} - core.get_ll_y() - corner};
      default:
        return {0, avail_len};
    }
  };
  const auto [core_lo_raw, core_hi_raw] = core_edge_window();
  int64_t win_lo = std::clamp<int64_t>(core_lo_raw, active_reserve, std::max<int64_t>(active_reserve, avail_len - active_reserve));
  int64_t win_hi = std::clamp<int64_t>(core_hi_raw, win_lo, std::max<int64_t>(win_lo, avail_len - active_reserve));
  if (win_hi - win_lo < min_active_span) {
    win_lo = active_reserve;
    win_hi = std::max<int64_t>(win_lo, avail_len - active_reserve);
  }

  std::vector<int64_t> target_start(num_blocks, 0);
  std::optional<size_t> cluster_blk_idx;
  if (sig_plan.desired_cluster_center.has_value()) {
    for (size_t m = 0; m < num_blocks; ++m) {
      if (blocks[m].has_desired_cluster) {
        cluster_blk_idx = m;
        break;
      }
    }
  }

  if (!center_when_free && !cluster_blk_idx.has_value()) {
    for (size_t m = 0; m < num_blocks; ++m) {
      target_start[m] = min_s[m];
    }
  } else if (cluster_blk_idx.has_value()) {
    const size_t c = *cluster_blk_idx;
    int64_t want_c = (*sig_plan.desired_cluster_center - corner) - exp_cluster_mid[c];
    const int64_t slack_room = std::max<int64_t>(0, avail_len - min_active_span);
    const int64_t corner_cushion = std::min<int64_t>(20 * dbu, slack_room / 4);
    if (c == 0 && num_blocks > 1 && (*sig_plan.desired_cluster_center - corner) < avail_len / 2) {
      want_c = std::max(want_c, corner_cushion);
    } else if (c + 1 == num_blocks && num_blocks > 1 && (*sig_plan.desired_cluster_center - corner) >= avail_len / 2) {
      want_c = std::min(want_c, avail_len - corner_cushion - exp_width[c]);
    }
    target_start[c] = std::clamp(want_c, min_s[c], max_s[c]);

    if (c > 0) {
      int64_t left_w = 0;
      for (size_t m = 0; m < c; ++m) {
        left_w += exp_width[m];
      }
      const int64_t left_lo = std::min(win_lo, target_start[c] - left_w);
      int64_t g_l = std::max<int64_t>(0, (target_start[c] - left_lo - left_w) / static_cast<int64_t>(c + 1));
      if (enforce_spacing) {
        g_l = std::min(g_l, spacing);
      }
      for (size_t m = c; m-- > 0;) {
        const int64_t next_x = target_start[m + 1];
        const int64_t step_gap = std::max(min_inter[m], g_l);
        target_start[m] = std::clamp(next_x - step_gap - exp_width[m], min_s[m], max_s[m]);
      }
    }
    if (c + 1 < num_blocks) {
      int64_t right_w = 0;
      for (size_t m = c + 1; m < num_blocks; ++m) {
        right_w += exp_width[m];
      }
      const int64_t c_end = target_start[c] + exp_width[c];
      const int64_t right_hi = std::max(win_hi, c_end + right_w);
      const size_t r_cnt = num_blocks - 1 - c;
      int64_t g_r = std::max<int64_t>(0, (right_hi - c_end - right_w) / static_cast<int64_t>(r_cnt + 1));
      if (enforce_spacing) {
        g_r = std::min(g_r, spacing);
      }
      for (size_t m = c + 1; m < num_blocks; ++m) {
        const int64_t prev_end = target_start[m - 1] + exp_width[m - 1];
        const int64_t step_gap = std::max(min_inter[m - 1], g_r);
        target_start[m] = std::clamp(prev_end + step_gap, min_s[m], max_s[m]);
      }
    }
  } else {
    const int64_t sum_exp_w = total_cells_and_internal_w;
    const int64_t win_span = std::max<int64_t>(min_active_span, win_hi - win_lo);
    int64_t g_raw = (num_blocks > 1) ? std::max<int64_t>(0, (win_span - sum_exp_w) / static_cast<int64_t>(num_blocks + 1)) : 0;
    std::vector<int64_t> inter_g(num_blocks > 1 ? num_blocks - 1 : 0, 0);
    int64_t assembly_w = sum_exp_w;
    for (size_t m = 0; m + 1 < num_blocks; ++m) {
      int64_t gm = std::max(min_inter[m], g_raw);
      if (enforce_spacing && blocks[m].has_power && blocks[m + 1].has_power) {
        const int64_t tail_non_pwr = exp_width[m] - exp_last_pwr_end[m];
        const int64_t head_non_pwr = exp_first_pwr_rel[m + 1];
        const int64_t max_gm = std::max(min_inter[m], spacing - tail_non_pwr - head_non_pwr);
        gm = std::min(gm, max_gm);
      }
      inter_g[m] = gm;
      assembly_w += gm;
    }
    int64_t cur_target = win_lo + (win_hi - win_lo - assembly_w) / 2;
    for (size_t m = 0; m < num_blocks; ++m) {
      target_start[m] = std::clamp(cur_target, min_s[m], max_s[m]);
      if (m + 1 < num_blocks) {
        cur_target = target_start[m] + exp_width[m] + inter_g[m];
      }
    }
  }

  for (size_t m = 1; m < num_blocks; ++m) {
    target_start[m] = std::max(target_start[m], target_start[m - 1] + exp_width[m - 1] + min_inter[m - 1]);
    if (enforce_spacing && blocks[m - 1].has_power && blocks[m].has_power) {
      const int64_t prev_p_end = target_start[m - 1] + exp_last_pwr_end[m - 1];
      const int64_t limit = prev_p_end + spacing - exp_first_pwr_rel[m];
      if (target_start[m] > limit && limit >= min_s[m]) {
        target_start[m] = limit;
      }
    }
  }
  for (size_t m = num_blocks; m-- > 1;) {
    target_start[m - 1] = std::min(target_start[m - 1], target_start[m] - min_inter[m - 1] - exp_width[m - 1]);
  }

  // Precompute suffix minimum filler budgets so every snapped block gap leaves enough exact filler budget for remaining blocks + tail.
  const int64_t min_trail_exact = filler_solver.decompose(std::max(tail, active_reserve)).length;
  std::vector<int64_t> suffix_min_filler(num_blocks, min_trail_exact);
  for (size_t m = num_blocks - 1; m-- > 0;) {
    suffix_min_filler[m] = suffix_min_filler[m + 1] + min_inter[m];
  }

  std::vector<CellRun> distributed;
  int64_t remaining = actual_filler_budget;
  int64_t cursor = 0;
  bool seen_power = false;
  int64_t prev_power_end = 0;
  int64_t first_active_start = -1;
  int64_t last_active_end = 0;

  for (size_t m = 0; m < num_blocks; ++m) {
    const int64_t lo_gap = (m == 0) ? active_reserve : min_inter[m - 1];
    int64_t hi_gap = remaining - suffix_min_filler[m];
    if (enforce_spacing && seen_power && blocks[m].has_power) {
      const int64_t max_allowed = std::max(lo_gap, prev_power_end + spacing - cursor - exp_first_pwr_rel[m]);
      hi_gap = std::min(hi_gap, max_allowed);
    }
    if (hi_gap < lo_gap) {
      res.fits = false;
      return res;
    }
    const int64_t want = std::clamp(target_start[m] - cursor, lo_gap, hi_gap);
    std::optional<int64_t> snapped_gap;
    if (pg_active && blocks[m].has_power) {
      const int64_t pref_lo = std::max(lo_gap, blk_pg_lo[m] - cursor);
      const int64_t pref_hi = std::min(hi_gap, blk_pg_hi[m] - cursor);
      if (pref_lo <= pref_hi) {
        snapped_gap = filler_solver.snapExactGap(want, pref_lo, pref_hi, remaining);
      }
      if (!snapped_gap.has_value() && strict_pg_projection) {
        res.fits = false;
        res.pg_ok = false;
        return res;
      }
    }
    if (!snapped_gap.has_value()) {
      snapped_gap = filler_solver.snapExactGap(want, lo_gap, hi_gap, remaining);
    }
    if (!snapped_gap.has_value()) {
      res.fits = false;
      return res;
    }

    const std::string left_m = (m == 0) ? std::string{} : flat_cells[blk_end[m - 1] - 1].master;
    const std::string& right_m = flat_cells[blk_begin[m]].master;
    if (!emit_gap_fillers(distributed, cursor, *snapped_gap, left_m, right_m, /*at_start_corner=*/(m == 0), /*at_end_corner=*/false, 0)) {
      res.fits = false;
      return res;
    }
    remaining -= *snapped_gap;

    const int64_t blk_start = cursor;
    if (first_active_start < 0) {
      first_active_start = blk_start;
    }
    const size_t b0 = blk_begin[m];
    const size_t b1 = blk_end[m];
    for (size_t k = b0; k < b1; ++k) {
      CellRun cell = flat_cells[k];
      cell.offset = corner + cursor;
      const int64_t w = masters.at(cell.master).get_width();
      distributed.push_back(std::move(cell));
      cursor += w;
      if (k + 1 < b1 && base_gaps[k] > 0) {
        if (!emit_gap_fillers(distributed, cursor, base_gaps[k], flat_cells[k].master, flat_cells[k + 1].master, false, false, 0)) {
          res.fits = false;
          return res;
        }
      }
    }
    last_active_end = cursor;
    if (blocks[m].has_power) {
      seen_power = true;
      prev_power_end = blk_start + exp_last_pwr_end[m];
    }
  }

  if (remaining < tail
      || !emit_gap_fillers(distributed, cursor, remaining, flat_cells.back().master, "", /*at_start_corner=*/false, /*at_end_corner=*/true, tail)
      || corner + cursor + corner != edge.length()) {
    res.fits = false;
    return res;
  }
  if (_definition.vss_filler.enabled) {
    for (const auto& r : distributed) {
      res.plan.depth = std::max<int64_t>(res.plan.depth, masters.at(r.master).get_height());
    }
  }

  res.fits = true;
  res.plan.runs = std::move(distributed);
  res.plan.active_span = (first_active_start >= 0) ? (last_active_end - first_active_start) : 0;
  res.required_line = std::max(res.required_line, res.plan.active_span + tail + 2 * corner_reserve);
  return res;
}

// ============================================================================
// Top-level ring planning & materialization entrypoints
// ============================================================================

IOCapacityReport IOCellPlacer::checkCapacity()
{
  prepareDefinition();
  _plan = std::make_unique<const IORingPlan>(buildRingPlan());
  return _plan->capacity;
}

IOCellPlacer::IORingPlan IOCellPlacer::buildRingPlan() const
{
  const auto& db = FPDM.getDatabase();
  const auto& masters = db.get_cell_master_map();
  const int64_t corner = masters.at(_definition.corner_master_name).get_width();
  const int64_t spacing = effectivePowerSpacingDbu();
  int64_t single_pkg_span = 0;
  for (const auto& member : _definition.power_members) {
    single_pkg_span += masters.at(member.master_name).get_width();
  }

  IORingPlan plan;
  plan.die = db.get_die();
  plan.core = db.get_core();
  auto& report = plan.capacity;
  for (const auto& edge : kEdges) {
    if (edge.length() <= 0 || edge.length() > INT32_MAX) {
      FPLOG.error(Loc::current(), "Invalid IO die dimension on ", edge.name, ".");
    }
  }

  const auto signal_plans = planSideSignals(plan.die, corner, single_pkg_span, spacing);

  std::array<std::vector<AtomicSignalUnit>, 4> side_units;
  std::array<int64_t, 4> side_line_len{};
  std::array<int64_t, 4> side_sig_width{};
  std::array<int64_t, 4> side_sig_count{};
  for (size_t i = 0; i < kEdges.size(); ++i) {
    side_line_len[i] = kEdges[i].length() - 2 * corner;
    const auto& slots = signal_plans[i].slots;
    side_sig_count[i] = static_cast<int64_t>(slots.size());
    for (const auto& slot : slots) {
      const int64_t w = masters.at(db.get_instance_list()[slot.instance_idx].get_master_name()).get_width();
      side_sig_width[i] += w;
      if (!side_units[i].empty() && slot.cluster_id >= 0 && side_units[i].back().cluster_id == slot.cluster_id) {
        side_units[i].back().slots.push_back(slot);
        side_units[i].back().width += w;
      } else {
        side_units[i].push_back({{slot}, w, slot.cluster_id});
      }
    }
  }

  const FillerSolver filler_solver = buildFillerSolver();
  auto target_groups = sizePowerGroups(side_units, side_line_len, side_sig_width, side_sig_count, single_pkg_span, spacing, filler_solver);
  std::array<int64_t, 4> free{};
  const auto side_blocks = buildSideBlocks(signal_plans, side_units, side_line_len, side_sig_width, side_sig_count, target_groups, free, corner,
                                           single_pkg_span, spacing);
  std::array<int64_t, 4> side_depths{};
  std::array<int64_t, 4> base_active_spans{};
  for (size_t i = 0; i < kEdges.size(); ++i) {
    auto& capacity = report.sides[i];
    capacity.edge = kEdges[i].type;
    capacity.edge_name = kEdges[i].name;
    capacity.line_length = side_line_len[i];
    capacity.group_count = target_groups[i];
    capacity.package_span = single_pkg_span;
    capacity.power_length = target_groups[i] * single_pkg_span;
    capacity.signal_length = side_sig_width[i];
    for (const auto& blk : side_blocks[i]) {
      base_active_spans[i] += blk.width;
      for (const auto& c : blk.cells) {
        side_depths[i] = std::max<int64_t>(side_depths[i], masters.at(c.master).get_height());
      }
    }
    plan.sides[i].depth = side_depths[i];
    plan.sides[i].active_span = base_active_spans[i];
  }

  std::array<int64_t, 4> tails{};
  for (size_t i = 0; i < kEdges.size(); ++i) {
    const auto& edge = kEdges[i];
    auto& capacity = report.sides[i];
    const int64_t next_depth = side_depths[(i + 1) % 4];
    const int64_t keepout = side_depths[i] > corner ? std::max<int64_t>(0, next_depth - corner) : 0;
    const int64_t tail = (keepout + filler_solver.gcd - 1) / filler_solver.gcd * filler_solver.gcd;
    tails[i] = tail;
    capacity.free_length = std::max<int64_t>(0, free[i]);
    capacity.required_line = base_active_spans[i] + tail;

    const auto fill = filler_solver.decompose(std::max(tail, free[i]));
    SideLayoutResult layout;
    if (fill.length == free[i]) {
      layout = solveSideLayout(i, side_blocks[i], signal_plans[i], {}, tail, /*corner_reserve=*/0, /*center_when_free=*/true,
                               /*strict_pg_projection=*/false, plan.die, plan.core, filler_solver);
    }
    if (fill.length != free[i] || !layout.fits) {
      report.fits = false;
      report.active_spans_fit &= free[i] >= keepout;
      int64_t req_line = base_active_spans[i] + fill.length;
      if (!_config.io_cell_power_groups_per_side[i].has_value() && spacing + single_pkg_span > 0) {
        int64_t cur_groups = target_groups[i];
        const int64_t tail_fill_len = filler_solver.decompose(tail).length;
        for (int32_t iter = 0; iter < 4; ++iter) {
          const int64_t need_groups = (req_line + spacing + single_pkg_span - 1) / (spacing + single_pkg_span);
          if (need_groups <= cur_groups) {
            break;
          }
          req_line = std::max(req_line, base_active_spans[i] + (need_groups - target_groups[i]) * single_pkg_span + tail_fill_len);
          cur_groups = need_groups;
        }
      }
      capacity.required_line = req_line;
      capacity.deficit = req_line - capacity.line_length;
      capacity.error = free[i] < keepout ? "Insufficient corner clearance or pad space" : "No exact filler solution";
      const int64_t required = capacity.required_line + 2 * corner;
      if (required > INT32_MAX) {
        report.error = "IO ring exceeds the supported die size.";
      } else {
        auto& dimension = edge.horizontal ? report.required_die_width_dbu : report.required_die_height_dbu;
        dimension = std::max(dimension, static_cast<int32_t>(required));
      }
      continue;
    }
    plan.sides[i].runs = std::move(layout.plan.runs);
  }

  if (report.fits && _config.io_cell_bond_pad.enable) {
    finalizeAutoBondPadPlan(plan, side_blocks, signal_plans, free, tails, filler_solver);
  }
  if (!report.fits && report.error.empty()) {
    auto occupied = [&](size_t i) { return 2 * corner + base_active_spans[i]; };
    filler_solver.fitOppositeSides(report.required_die_width_dbu, occupied(0), occupied(2));
    filler_solver.fitOppositeSides(report.required_die_height_dbu, occupied(1), occupied(3));
  }
  return plan;
}

bool IOCellPlacer::place()
{
  prepareDefinition();
  const bool file = _config.io_cell_mode == PlacementMode::kFile;
  if (file) {
    _plan = std::make_unique<const IORingPlan>(planFromFile());
  } else if (!_plan || _plan->die != FPDM.getDatabase().get_die() || _plan->core != FPDM.getDatabase().get_core()) {
    checkCapacity();
  }
  const auto plan = std::move(_plan);
  if (!plan->capacity.fits) {
    FPLOG.error(Loc::current(), "Cannot close IO ring with configured pads and fillers. ", plan->capacity.error);
  }
  resetExistingPlacement();
  placeCorners();
  if (file) {
    placeFromFile(*plan);
  } else {
    placeAuto(*plan);
  }
  verifyPlacement();
  normalizePowerInstanceNames();
  verifyAdjacencies();
  bindIOPins();
  placeBondPads();
  return true;
}

void IOCellPlacer::resetExistingPlacement()
{
  auto& instances = FPDM.getDatabase().get_instance_list();
  _power_instance_indices.clear();
  _ring_instance_indices.clear();
  _excluded_bond_instance_indices.clear();
  std::map<std::string, int32_t> remaining;
  for (const auto& member : _definition.ring_members) {
    remaining[member.master_name] = member.count;
  }
  for (const auto& instance : instances) {
    auto it = remaining.find(instance.get_master_name());
    if (instance.is_from_netlist() && it != remaining.end() && --it->second < 0) {
      FPLOG.error(Loc::current(), "Netlist ring instances exceed configured count for '", it->first, "'.");
    }
  }
  for (size_t index = 0; index < instances.size(); ++index) {
    auto& instance = instances[index];
    const auto& name = instance.get_name();
    const auto& master = instance.get_master_name();
    if (isExcludedBondHost(-1, name)) {
      _excluded_bond_instance_indices.insert(static_cast<int32_t>(index));
    }
    const bool generated_bond = isGeneratedBondPad(instance);
    const bool generated = !instance.is_from_netlist()
                           && (name.starts_with("IO_CORNER_") || name.starts_with("IO_FILL_") || name.starts_with("IO_POWER_") || name.starts_with("IO_RING_")
                               || generated_bond);
    if (generated) {
      instance.set_delete_instance(true);
    }
    if (generated_bond || (!instance.is_from_netlist() && (name.starts_with("IO_CORNER_") || name.starts_with("IO_FILL_")))) {
      instance.set_coord(-1, -1);
      instance.set_placed(false);
      instance.set_fixed(false);
      instance.set_placement_updated(false);
      continue;
    }
    if (instance.is_from_netlist() && instance.is_delete_instance()) {
      continue;
    }
    if (powerMember(master)) {
      _power_instance_indices.push_back(static_cast<int32_t>(index));
    } else if (isRingMaster(master) && !generated) {
      _ring_instance_indices.push_back(static_cast<int32_t>(index));
    } else if (!isSignalMaster(master)) {
      continue;
    }
    instance.set_coord(-1, -1);
    instance.set_placed(false);
    instance.set_fixed(false);
    instance.set_placement_updated(false);
  }
}

Instance& IOCellPlacer::createPhysicalInstance(const std::string& name, const std::string& master_name)
{
  auto& db = FPDM.getDatabase();
  auto& instances = db.get_instance_list();
  auto& indices = db.get_instance_name_to_idx_map();
  auto [it, added] = indices.emplace(name, static_cast<int32_t>(instances.size()));
  if (added) {
    instances.emplace_back();
  }
  auto& instance = instances.at(it->second);
  if (!added && (instance.is_from_netlist() || !instance.is_delete_instance())) {
    FPLOG.error(Loc::current(), "Cannot replace existing IO instance '", name, "'.");
  }
  const auto& master = db.get_cell_master_map().at(master_name);
  instance = Instance{};
  instance.set_name(name);
  instance.set_master_name(master_name);
  instance.set_width(master.get_width());
  instance.set_height(master.get_height());
  instance.set_new_instance(true);
  return instance;
}

void IOCellPlacer::placeCell(Instance& instance, const Edge& edge, int64_t offset, PlacementOrientation orient)
{
  const auto& db = FPDM.getDatabase();
  const auto& die = db.get_die();
  const auto& master = db.get_cell_master_map().at(instance.get_master_name());
  const int32_t width = isRotated(orient) ? master.get_height() : master.get_width();
  const int32_t height = isRotated(orient) ? master.get_width() : master.get_height();
  const auto [x, y] = edgeOffsetToDieCoord(edge, die, offset, width, height);
  if (orient == PlacementOrientation::kNone || width <= 0 || height <= 0 || x < die.get_ll_x() || y < die.get_ll_y()
      || int64_t{x} + width > die.get_ur_x() || int64_t{y} + height > die.get_ur_y()) {
    FPLOG.error(Loc::current(), "Invalid placement for '", instance.get_name(), "' on ", edge.name, ".");
  }
  instance.set_coord(x, y);
  instance.set_orient(orient);
  instance.set_bounding_rect(x, y, x + width, y + height);
  instance.set_fixed(true);
  instance.set_placed(true);
  instance.set_delete_instance(false);
  instance.set_placement_updated(!instance.is_new_instance());
  if (!instance.is_from_netlist() && instance.get_name().starts_with("IO_FILL_")) {
    if (instance.get_name().starts_with("IO_FILL_VSS_") && _config.io_cell_vss_filler.connect_to_core && !_definition.vss_filler.net_name.empty()
        && !_definition.vss_filler.pin_name.empty()) {
      instance.set_io_cell_net_name(_definition.vss_filler.net_name);
      instance.set_io_cell_pin_name(_definition.vss_filler.pin_name);
    } else {
      instance.set_io_cell_net_name("");
      instance.set_io_cell_pin_name("");
    }
  } else if (const auto* member = powerMember(instance.get_master_name())) {
    instance.set_io_cell_net_name(member->net_name);
    instance.set_io_cell_pin_name(member->pin_name);
  }
}

void IOCellPlacer::placeCorners()
{
  auto& db = FPDM.getDatabase();
  for (const auto& edge : kEdges) {
    const auto& master = _definition.corner_master_name;
    auto existing = db.get_instance_name_to_idx_map().find(edge.corner_name);
    Instance* corner = existing == db.get_instance_name_to_idx_map().end() ? nullptr : &db.get_instance_list().at(existing->second);
    if (!corner || corner->get_master_name() != master) {
      corner = &createPhysicalInstance(edge.corner_name, master);
    }
    placeCell(*corner, edge, 0, edge.orient);
  }
}

void IOCellPlacer::placeAuto(const IORingPlan& plan)
{
  auto& db = FPDM.getDatabase();
  auto& instances = db.get_instance_list();
  auto& indices = db.get_instance_name_to_idx_map();
  std::map<std::string, std::deque<int32_t>> available;
  for (auto* list : {&_power_instance_indices, &_ring_instance_indices}) {
    for (bool netlist : {true, false}) {
      for (auto index : *list) {
        const auto& cell = instances[index];
        if (cell.is_from_netlist() == netlist) {
          available[cell.get_master_name()].push_back(index);
        }
      }
    }
  }
  std::map<std::string, int32_t> counters;
  auto acquire = [&](const CellRun& run, const Edge& edge) -> Instance& {
    if (run.role == Role::kSignal) {
      return instances.at(run.instance_idx);
    }
    if (run.role == Role::kPower || run.role == Role::kRing) {
      auto& pool = available[run.master];
      if (!pool.empty()) {
        const auto index = pool.front();
        pool.pop_front();
        return instances[index];
      }
    }
    std::string prefix = "IO_POWER_TMP_";
    if (run.role == Role::kRing) {
      prefix = "IO_RING_" + run.master + "_";
    } else if (run.role == Role::kFiller) {
      prefix = std::string("IO_FILL_") + edge.name + "_";
    } else if (run.role == Role::kGroundFiller) {
      prefix = std::string("IO_FILL_VSS_") + edge.name + "_";
    }
    std::string name;
    do {
      name = prefix + std::to_string(counters[prefix]++);
    } while (indices.contains(name) && !instances.at(indices.at(name)).is_delete_instance());
    return createPhysicalInstance(name, run.master);
  };
  for (size_t i = 0; i < kEdges.size(); ++i) {
    const auto& edge = kEdges[i];
    for (const auto& run : plan.sides[i].runs) {
      int64_t offset = run.offset;
      const int32_t span = db.get_cell_master_map().at(run.master).get_width();
      for (int32_t j = 0; j < run.count; ++j) {
        placeCell(acquire(run, edge), edge, offset, edge.orient);
        offset += span;
      }
    }
  }
}

void IOCellPlacer::placeFromFile(const IORingPlan& plan)
{
  auto& db = FPDM.getDatabase();
  for (size_t i = 0; i < kEdges.size(); ++i) {
    for (const auto& run : plan.sides[i].runs) {
      auto& instance = run.instance_idx < 0 ? createPhysicalInstance(run.name, run.master) : db.get_instance_list().at(run.instance_idx);
      placeCell(instance, kEdges[i], run.offset, run.orient);
    }
  }
}

void IOCellPlacer::verifyPlacement() const
{
  auto& db = FPDM.getDatabase();
  for (auto index : _power_instance_indices) {
    const auto& pad = db.get_instance_list()[index];
    if (pad.is_from_netlist() && !pad.is_delete_instance() && !pad.get_placed()) {
      FPLOG.errorWithCode(Logger::kInfeasible, Loc::current(), "Unplaced netlist IO power pad '", pad.get_name(),
                          "'. Provide enough power groups for each pad master.");
    }
  }
  for (auto index : _ring_instance_indices) {
    auto& cell = db.get_instance_list()[index];
    if (!cell.get_placed()) {
      if (cell.is_from_netlist()) {
        FPLOG.error(Loc::current(), "Unplaced netlist ring instance '", cell.get_name(), "'.");
      } else {
        cell.set_delete_instance(true);
      }
    }
  }
  std::vector<const Instance*> placed;
  for (const auto& instance : db.get_instance_list()) {
    if (instance.is_delete_instance()) {
      continue;
    }
    if (!instance.get_placed() && isSignalMaster(instance.get_master_name())) {
      FPLOG.error(Loc::current(), "Missing placement for signal PAD '", instance.get_name(), "'.");
    }
    if (isIOMaster(instance.get_master_name())) {
      if (instance.get_placed()) {
        placed.push_back(&instance);
      } else if (instance.is_from_netlist()) {
        FPLOG.errorWithCode(Logger::kInfeasible, Loc::current(), "Unplaced netlist IO cell '", instance.get_name(), "'.");
      }
    }
  }
  std::ranges::sort(placed, {}, [](const Instance* cell) { return cell->get_bounding_rect().get_ll_x(); });
  for (size_t i = 0; i < placed.size(); ++i) {
    const auto& a = placed[i]->get_bounding_rect();
    for (size_t j = i + 1; j < placed.size(); ++j) {
      const auto& b = placed[j]->get_bounding_rect();
      if (b.get_ll_x() >= a.get_ur_x()) {
        break;
      }
      if (a.get_ll_y() < b.get_ur_y() && b.get_ll_y() < a.get_ur_y()) {
        FPLOG.error(Loc::current(), "Overlapping IO cells '", placed[i]->get_name(), "' and '", placed[j]->get_name(), "'.");
      }
    }
  }
}

void IOCellPlacer::normalizePowerInstanceNames()
{
  auto& db = FPDM.getDatabase();
  auto& indices = db.get_instance_name_to_idx_map();
  auto& instances = db.get_instance_list();
  const auto& die = db.get_die();
  std::map<std::string, std::string> renames;
  std::array<std::map<std::string, std::vector<int32_t>>, 4> groups;
  for (auto index : _power_instance_indices) {
    auto& instance = instances[index];
    if (!instance.get_placed() && instance.is_delete_instance() && !instance.is_from_netlist() && instance.get_name().starts_with("IO_POWER_")) {
      auto old = instance.get_name();
      std::string temp = "__IFP_UNUSED_POWER_" + std::to_string(index);
      while (indices.contains(temp)) {
        temp += "_";
      }
      renames.emplace(old, temp);
    }
  }
  for (size_t index = 0; index < instances.size(); ++index) {
    auto& instance = instances[index];
    const auto* member = powerMember(instance.get_master_name());
    if (!member || !instance.get_placed() || instance.is_delete_instance()
        || (!instance.is_from_netlist() && instance.get_name().starts_with("IO_FILL_"))) {
      continue;
    }
    const auto& rect = instance.get_bounding_rect();
    const bool on_edge[]
        = {rect.get_ll_y() == die.get_ll_y(), rect.get_ur_x() == die.get_ur_x(), rect.get_ur_y() == die.get_ur_y(), rect.get_ll_x() == die.get_ll_x()};
    for (size_t i = 0; i < kEdges.size(); ++i) {
      if (on_edge[i]) {
        groups[i][member->prefix].push_back(static_cast<int32_t>(index));
        break;
      }
    }
  }
  for (size_t i = 0; i < groups.size(); ++i) {
    const auto& edge = kEdges[i];
    size_t count = 0;
    for (const auto& member : _definition.power_members) {
      auto& role = groups[i][member.prefix];
      if (role.empty() || (count && role.size() != count)) {
        FPLOG.error(Loc::current(), "Incomplete IO power groups on ", edge.name, ".");
      }
      count = role.size();
      std::ranges::sort(role, [&](int32_t a, int32_t b) {
        const auto& lhs = instances[a].get_bounding_rect();
        const auto& rhs = instances[b].get_bounding_rect();
        return edge.horizontal ? lhs.get_ll_x() < rhs.get_ll_x() : lhs.get_ur_y() > rhs.get_ur_y();
      });
      for (size_t j = 0; j < count; ++j) {
        const auto& instance = instances[role[j]];
        if (_config.io_cell_bond_pad.enable && instance.is_from_netlist() && isExcludedBondHost(role[j], instance.get_name())) {
          continue;
        }
        const auto target = (instance.is_from_netlist() ? "" : "IO_POWER_") + member.prefix + "_" + edge.name + "_" + std::to_string(j);
        if (instance.get_name() != target) {
          renames.emplace(instance.get_name(), target);
        }
      }
    }
  }
  std::map<std::string, int32_t> targets;
  for (const auto& [old, name] : renames) {
    if ((indices.contains(name) && !renames.contains(name)) || !targets.emplace(name, indices.at(old)).second) {
      FPLOG.error(Loc::current(), "IO power instance name collision for '", name, "'.");
    }
  }
  for (const auto& [old, name] : renames) {
    indices.erase(old);
    auto& instance = instances[targets.at(name)];
    instance.set_name(name);
    if (!instance.is_new_instance()) {
      db.get_instance_rename_map()[old] = name;
    }
  }
  indices.insert(targets.begin(), targets.end());
  auto rename_pin = [&](auto& pin) {
    auto it = renames.find(pin.get_instance_name());
    if (it != renames.end()) {
      pin.set_instance_name(it->second);
    }
  };
  for (auto& net : db.get_net_list()) {
    for (auto& pin : net.get_net_pin_list()) {
      if (!pin.get_io()) {
        rename_pin(pin);
      }
    }
  }
  for (auto& pin : db.get_io_pin_list()) {
    rename_pin(pin);
  }
}

void IOCellPlacer::bindIOPins()
{
  auto& db = FPDM.getDatabase();
  const auto pg = powerGroundIOPinNames();
  std::map<std::string, std::string> bindings;
  for (const Net& net : db.get_net_list()) {
    std::vector<std::string> names;
    for (const auto& pin : net.get_net_pin_list()) {
      if (pin.get_io() && !pg.contains(pin.get_pin_name())) {
        names.push_back(pin.get_pin_name());
      }
    }
    if (names.empty()) {
      continue;
    }
    bool all_power = true;
    std::set<std::pair<std::string, std::string>> terminals;
    for (const auto& pin : net.get_net_pin_list()) {
      auto it = db.get_instance_name_to_idx_map().find(pin.get_instance_name());
      if (pin.get_io() || it == db.get_instance_name_to_idx_map().end()) {
        continue;
      }
      const auto& instance = db.get_instance_list()[it->second];
      const bool power = powerMember(instance.get_master_name()) != nullptr;
      if (!instance.get_placed() || instance.is_delete_instance() || instance.get_macro()
          || (!instance.is_from_netlist() && (instance.get_name().starts_with("IO_POWER_") || instance.get_name().starts_with("IO_FILL_")))
          || (!power && !isSignalMaster(instance.get_master_name()))) {
        continue;
      }
      terminals.emplace(instance.get_name(), pin.get_pin_name());
      all_power = all_power && power;
    }
    if (terminals.empty() || (terminals.size() > 1 && !all_power)) {
      FPLOG.error(Loc::current(), "IO net '", net.get_name(), "' has ", terminals.size(), " eligible PAD terminals.");
    }
    for (const auto& name : names) {
      if (!bindings.emplace(name, terminals.size() == 1 ? terminals.begin()->first : "").second) {
        FPLOG.error(Loc::current(), "IO pin '", name, "' is present on multiple nets.");
      }
    }
  }
  for (auto& io_pin : db.get_io_pin_list()) {
    if (pg.contains(io_pin.get_name())) {
      continue;
    }
    if (!bindings.contains(io_pin.get_name())) {
      FPLOG.error(Loc::current(), "No connected IO Cell terminal for IO pin '", io_pin.get_name(), "'.");
    }
    io_pin.set_instance_name(bindings.at(io_pin.get_name()));
    io_pin.set_port_list({});
    io_pin.set_new_port_list({});
    io_pin.set_coord(-1, -1);
    io_pin.set_orient(PlacementOrientation::kNone);
    io_pin.set_direct_location(true);
    io_pin.set_port_exist(false);
    io_pin.set_port_exist_updated(true);
    io_pin.set_placed(false);
    io_pin.set_fixed(false);
    io_pin.set_updated(true);
  }
}

IOCellPlacer::IORingPlan IOCellPlacer::planFromFile() const
{
  const auto& db = FPDM.getDatabase();
  IORingPlan plan;
  plan.die = db.get_die();
  plan.core = db.get_core();
  std::ifstream stream(_config.io_cell_file);
  if (!stream) {
    FPLOG.error(Loc::current(), "Failed to open IO Cell placement file '", _config.io_cell_file, "'.");
  }
  std::set<std::string> names;
  for (const auto& edge : kEdges) {
    names.insert(edge.corner_name);
  }
  std::string line;
  int32_t line_number = 0;
  while (std::getline(stream, line)) {
    ++line_number;
    std::istringstream input(line.substr(0, line.find('#')));
    std::string name, edge_name, master, orientation, extra;
    double offset = 0;
    if (!(input >> name)) {
      continue;
    }
    if (!(input >> edge_name >> offset) || !std::isfinite(offset) || offset < 0) {
      FPLOG.error(Loc::current(), "Invalid IO Cell placement at line ", line_number, ".");
    }
    input >> master >> orientation;
    if ((input >> extra) || !names.insert(name).second) {
      FPLOG.error(Loc::current(), "Duplicate IO instance or unexpected fields for '", name, "'.");
    }
    auto edge = std::ranges::find(kEdges, edge_name, &Edge::name);
    if (edge == kEdges.end()) {
      FPLOG.error(Loc::current(), "Invalid IO Cell edge '", edge_name, "'.");
    }
    const auto orient = orientation.empty() ? edge->orient : GetPlacementOrientationByName()(orientation);
    if (orient == PlacementOrientation::kNone) {
      FPLOG.error(Loc::current(), "Invalid IO cell orientation '", orientation, "'.");
    }
    auto existing = db.get_instance_name_to_idx_map().find(name);
    int32_t index = -1;
    if (existing != db.get_instance_name_to_idx_map().end()) {
      index = existing->second;
      const auto& current = db.get_instance_list()[index].get_master_name();
      if (!master.empty() && master != current) {
        FPLOG.error(Loc::current(), "Cannot change IO Cell master for '", name, "'.");
      }
      master = current;
    } else if (isSignalMaster(master)) {
      FPLOG.error(Loc::current(), "Unknown signal PAD instance '", name, "'.");
    }
    if (!isIOMaster(master)) {
      FPLOG.error(Loc::current(), "Invalid IO master '", master, "' for '", name, "'.");
    }
    auto& side = plan.sides[edge - kEdges.begin()];
    side.runs.push_back({Role::kFile, master, micronToDbu(offset), 1, index, name, orient});
  }
  for (size_t i = 0; i < kEdges.size(); ++i) {
    validateFileSide(kEdges[i], plan.sides[i]);
  }
  return plan;
}

void IOCellPlacer::validateFileSide(const Edge& edge, SidePlan& side) const
{
  const auto& masters = FPDM.getDatabase().get_cell_master_map();
  const int64_t corner = masters.at(_definition.corner_master_name).get_width();
  std::ranges::sort(side.runs, {}, &CellRun::offset);
  const auto& members = _definition.power_members;
  const size_t n = members.size();
  const int32_t spacing = effectivePowerSpacingDbu();
  size_t power_count = 0;
  size_t rotation = 0;
  int64_t previous_end = 0;
  int64_t cursor = corner;
  for (const auto& run : side.runs) {
    if (run.offset != cursor) {
      FPLOG.error(Loc::current(), "IO Cell placement file has a gap or overlap on ", edge.name, ".");
    }
    const auto& master = masters.at(run.master);
    cursor += edge.horizontal == isRotated(run.orient) ? master.get_height() : master.get_width();
    if (!powerMember(run.master)) {
      continue;
    }
    auto expected = [&](size_t index) -> const std::string& { return members[edge.reverse_package ? n - 1 - index : index].master_name; };
    if (power_count == 0) {
      while (expected(rotation) != run.master) {
        ++rotation;
      }
    }
    if (expected((rotation + power_count) % n) != run.master) {
      FPLOG.error(Loc::current(), "Incorrect power package order on ", edge.name, ".");
    }
    if (power_count > 0 && power_count % n == 0 && run.offset - previous_end > spacing) {
      FPLOG.error(Loc::current(), "IO power packages exceed target spacing on ", edge.name, ".");
    }
    ++power_count;
    previous_end = cursor;
  }
  if (cursor != edge.length() - corner || !power_count || power_count % n != 0) {
    FPLOG.error(Loc::current(), "Incomplete IO coverage or power package on ", edge.name, ".");
  }
}

}  // namespace ifp
