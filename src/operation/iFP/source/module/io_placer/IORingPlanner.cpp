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
#include <numeric>
#include <queue>
#include <unordered_map>

#include "DataManager.hpp"
#include "IOCellPlacer.hpp"

namespace ifp {
namespace {

struct Fill
{
  int64_t length = 0;
  std::vector<int64_t> counts;
};

// The minimum sum for a residue represents all larger sums with that
// residue by adding copies of the smallest filler. Record its last coin too.
using Path = std::pair<int64_t, size_t>;
std::unordered_map<int64_t, Path> reachableResidues(const std::vector<int64_t>& widths, int64_t step, int64_t limit)
{
  std::priority_queue<Path, std::vector<Path>, std::greater<>> pending;
  std::unordered_map<int64_t, Path> reached;
  pending.emplace(0, 0);
  while (!pending.empty()) {
    auto [amount, via] = pending.top();
    pending.pop();
    if (!reached.emplace(amount % step, Path{amount, via}).second) {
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

// Return the smallest representable length >= gap, including its exact decomposition.
Fill solveFiller(int64_t gap, const std::vector<int64_t>& widths, int64_t gcd)
{
  std::vector<int64_t> units;
  for (auto width : widths) {
    units.push_back(width / gcd);
  }
  const auto [smallest, widest] = std::minmax_element(units.begin(), units.end());
  const int64_t step = *smallest;
  const int64_t max_w = *widest;
  const int64_t target = (gap + gcd - 1) / gcd;
  // Each residue modulo step has a shortest path with at most step-1 coins.
  // Above this bound every amount is reachable, so peeling cannot lose a solution.
  const int64_t bound = (step - 1) * max_w;
  const int64_t peeled = std::max<int64_t>(0, target - bound) / max_w;
  const int64_t remaining = target - peeled * max_w;
  Fill result{peeled * max_w, std::vector<int64_t>(units.size())};
  result.counts[widest - units.begin()] = peeled;
  const int64_t limit = (remaining + step - 1) / step * step;

  if (limit <= 1024 * 1024) {
    std::vector<int32_t> cost(limit + 1, INT32_MAX), choice(limit + 1, -1);
    cost[0] = 0;
    for (int64_t amount = 1; amount <= limit; ++amount) {
      for (size_t i = 0; i < units.size(); ++i) {
        const int64_t prev = amount - units[i];
        if (prev >= 0 && cost[prev] < cost[amount] - 1) {
          cost[amount] = cost[prev] + 1;
          choice[amount] = i;
        }
      }
    }
    int64_t amount = remaining;
    while (cost[amount] == INT32_MAX) {
      ++amount;
    }
    result.length += amount;
    while (amount > 0) {
      const auto i = choice[amount];
      ++result.counts[i];
      amount -= units[i];
    }
  } else {
    // Large coprime LEF widths can make even the reduced window huge. Store
    // only the least reachable amount for each residue, then add small fillers.
    const auto reached = reachableResidues(units, step, limit);
    int64_t best = limit;
    int64_t base = 0;
    for (const auto& [residue, path] : reached) {
      const auto candidate = atLeast(path.first, remaining, step);
      if (candidate < best) {
        best = candidate;
        base = path.first;
      }
    }
    result.length += best;
    result.counts[smallest - units.begin()] += (best - base) / step;
    while (base > 0) {
      const auto i = reached.at(base % step).second;
      ++result.counts[i];
      base -= units[i];
    }
  }
  result.length *= gcd;
  return result;
}

// Repeatedly taking the freest side merges four descending progressions.
// Find the last selected free span without expanding large configured counts.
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

// Opposite sides share one dimension. Their individual next fillable
// lengths need not coincide, even when their gaps are on the same grid.
void fitOppositeSides(int32_t& required, int64_t first, int64_t second, const std::vector<int64_t>& widths, int64_t gcd)
{
  const int64_t step = *std::min_element(widths.begin(), widths.end());
  const int64_t delta = first - second;
  if (required < 0 || delta == 0 || step == gcd || delta % gcd != 0) {
    // Incompatible residues require a change of ring assignment on resize.
    return;
  }
  const auto reached = reachableResidues(widths, step, INT32_MAX - std::min(first, second));
  int64_t best = INT64_MAX;
  for (const auto& [residue, path] : reached) {
    const int64_t other = ((residue + delta) % step + step) % step;
    if (auto it = reached.find(other); it != reached.end()) {
      const auto base = std::max(first + path.first, second + it->second.first);
      best = std::min(best, atLeast(base, required, step));
    }
  }
  if (best <= INT32_MAX) {
    required = best;
  }
}

}  // namespace

int64_t IOCellPlacer::Edge::length() const
{
  const auto& die = FPDM.getDatabase().get_die();
  return horizontal ? int64_t{die.get_ur_x()} - die.get_ll_x() : int64_t{die.get_ur_y()} - die.get_ll_y();
}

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
  const int64_t spacing = micronToDbu(_config.io_cell_power_spacing_micron);
  IORingPlan plan;
  plan.die = db.get_die();
  auto& report = plan.capacity;
  for (const auto& edge : kEdges) {
    if (edge.length() <= 0 || edge.length() > INT32_MAX) {
      FPLOG.error(Loc::current(), "Invalid IO die dimension on ", edge.name, ".");
    }
  }
  std::array<std::vector<int32_t>, 4> signals;
  size_t next_side = 0;
  for (size_t i = 0; i < db.get_instance_list().size(); ++i) {
    const auto& instance = db.get_instance_list()[i];
    if (!instance.is_delete_instance() && isSignalMaster(instance.get_master_name())) {
      signals[next_side++ % 4].push_back(i);
    }
  }

  auto append = [&](SidePlan& side, const std::string& name, Role role, int32_t count = 1, int32_t index = -1) {
    const auto& master = masters.at(name);
    const int64_t span = int64_t{master.get_width()} * count;
    if (span <= 0 || master.get_height() <= 0 || side.active_span + span + 2 * corner > INT32_MAX) {
      FPLOG.error(Loc::current(), "Invalid or unrepresentable IO span for '", name, "'.");
    }
    side.runs.push_back({role, name, corner + side.active_span, count, index});
    side.active_span += span;
    side.depth = std::max<int64_t>(side.depth, master.get_height());
  };

  std::array<int64_t, 4> free{};
  for (size_t i = 0; i < kEdges.size(); ++i) {
    const Edge& edge = kEdges[i];
    auto& side = plan.sides[i];
    auto& capacity = report.sides[i];
    capacity.edge = edge.type;
    capacity.edge_name = edge.name;
    capacity.line_length = edge.length() - 2 * corner;
    auto add_package = [&] {
      const auto& members = _definition.power_members;
      const int64_t start = side.active_span;
      for (size_t j = 0; j < members.size(); ++j) {
        const auto& member = members[edge.reverse_package ? members.size() - 1 - j : j];
        append(side, member.master_name, Role::kPower);
      }
      ++capacity.group_count;
      capacity.package_span = side.active_span - start;
      capacity.power_length += capacity.package_span;
    };
    int64_t run = 0;
    for (int32_t index : signals[i]) {
      const auto& name = db.get_instance_list()[index].get_master_name();
      const int64_t width = masters.at(name).get_width();
      if (run > 0 && run + width > spacing) {
        add_package();
        run = 0;
      }
      append(side, name, Role::kSignal, 1, index);
      capacity.signal_length += width;
      run += width;
    }
    add_package();
    free[i] = capacity.line_length - side.active_span;
  }

  for (const auto& ring : _definition.ring_members) {
    const int64_t width = masters.at(ring.master_name).get_width();
    const auto counts = distributeRing(free, width, ring.count);
    for (size_t i = 0; i < counts.size(); ++i) {
      if (counts[i]) {
        append(plan.sides[i], ring.master_name, Role::kRing, counts[i]);
        free[i] -= counts[i] * width;
      }
    }
  }

  int64_t gcd = 0;
  std::vector<int64_t> widths;
  for (const auto& filler : _definition.filler_masters) {
    widths.push_back(masters.at(filler.master_name).get_width());
    gcd = std::gcd(gcd, widths.back());
  }
  for (size_t i = 0; i < kEdges.size(); ++i) {
    const auto& edge = kEdges[i];
    auto& side = plan.sides[i];
    auto& capacity = report.sides[i];
    // At every corner this edge ends and the next one starts. The ending
    // edge alone reserves a shallow filler tail, keeping both spans abutted.
    const int64_t next_depth = plan.sides[(i + 1) % 4].depth;
    const int64_t keepout = side.depth > corner ? std::max<int64_t>(0, next_depth - corner) : 0;
    const int64_t tail = (keepout + gcd - 1) / gcd * gcd;
    const auto fill = solveFiller(std::max(tail, free[i]), widths, gcd);
    capacity.free_length = std::max<int64_t>(0, free[i]);
    capacity.required_line = side.active_span + tail;
    if (fill.length != free[i]) {
      report.fits = false;
      report.active_spans_fit &= free[i] >= keepout;
      capacity.required_line = side.active_span + fill.length;
      capacity.deficit = fill.length - free[i];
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
    int64_t cursor = corner + side.active_span;
    for (size_t j = 0; j < widths.size(); ++j) {
      if (fill.counts[j] > 0) {
        side.runs.push_back({Role::kFiller, _definition.filler_masters[j].master_name, cursor, static_cast<int32_t>(fill.counts[j])});
        cursor += fill.counts[j] * widths[j];
      }
    }
    if (cursor + corner != edge.length()) {
      FPLOG.error(Loc::current(), "Unclosed IO ring on ", edge.name, ".");
    }
  }
  if (!report.fits) {
    auto occupied = [&](size_t i) { return 2 * corner + plan.sides[i].active_span; };
    fitOppositeSides(report.required_die_width_dbu, occupied(0), occupied(2), widths, gcd);
    fitOppositeSides(report.required_die_height_dbu, occupied(1), occupied(3), widths, gcd);
  }
  return plan;
}

IOCellPlacer::IORingPlan IOCellPlacer::planFromFile() const
{
  const auto& db = FPDM.getDatabase();
  IORingPlan plan;
  plan.die = db.get_die();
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
  const int32_t spacing = micronToDbu(_config.io_cell_power_spacing_micron);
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
