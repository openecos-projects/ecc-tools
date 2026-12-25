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
#include <deque>
#include <limits>
#include <numeric>
#include <queue>
#include <unordered_map>
#include <unordered_set>

#include "DataManager.hpp"

namespace ifp {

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
  warnUnusedPowerPads();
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
    if (generated_bond) {
      instance.set_coord(-1, -1);
      instance.set_placed(false);
      instance.set_fixed(false);
      instance.set_placement_updated(false);
      continue;
    }
    if (powerMember(master)) {
      _power_instance_indices.push_back(index);
    } else if (isRingMaster(master) && !generated) {
      _ring_instance_indices.push_back(index);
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
  auto [it, added] = indices.emplace(name, instances.size());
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

bool IOCellPlacer::isRotated(PlacementOrientation orient)
{
  return orient == PlacementOrientation::kE || orient == PlacementOrientation::kW || orient == PlacementOrientation::kFE || orient == PlacementOrientation::kFW;
}

void IOCellPlacer::placeCell(Instance& instance, const Edge& edge, int64_t offset, PlacementOrientation orient)
{
  const auto& db = FPDM.getDatabase();
  const auto& die = db.get_die();
  const auto& master = db.get_cell_master_map().at(instance.get_master_name());
  const int64_t width = isRotated(orient) ? master.get_height() : master.get_width();
  const int64_t height = isRotated(orient) ? master.get_width() : master.get_height();
  int64_t x = die.get_ll_x();
  int64_t y = die.get_ll_y();
  switch (edge.type) {
    case IOEdgeType::kBottom:
      x += offset;
      break;
    case IOEdgeType::kRight:
      x = die.get_ur_x() - width;
      y += offset;
      break;
    case IOEdgeType::kTop:
      x = die.get_ur_x() - offset - width;
      y = die.get_ur_y() - height;
      break;
    case IOEdgeType::kLeft:
      y = die.get_ur_y() - offset - height;
      break;
    default:
      FPLOG.error(Loc::current(), "Invalid IO edge.");
  }
  if (orient == PlacementOrientation::kNone || width <= 0 || height <= 0 || x < die.get_ll_x() || y < die.get_ll_y() || x + width > die.get_ur_x()
      || y + height > die.get_ur_y()) {
    FPLOG.error(Loc::current(), "Invalid placement for '", instance.get_name(), "' on ", edge.name, ".");
  }
  instance.set_coord(x, y);
  instance.set_orient(orient);
  instance.set_bounding_rect(x, y, x + width, y + height);
  instance.set_fixed(true);
  instance.set_placed(true);
  instance.set_delete_instance(false);
  instance.set_placement_updated(!instance.is_new_instance());
  if (const auto* member = powerMember(instance.get_master_name())) {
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
  // Consume original netlist pads before reusing generated ones.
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
    auto& pool = available[run.master];
    if (!pool.empty()) {
      const auto index = pool.front();
      pool.pop_front();
      return instances[index];
    }
    std::string prefix = "IO_POWER_TMP_";
    if (run.role == Role::kRing) {
      prefix = "IO_RING_" + run.master + "_";
    } else if (run.role == Role::kFiller) {
      prefix = std::string("IO_FILL_") + edge.name + "_";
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
    if (instance.get_placed() && isIOMaster(instance.get_master_name())) {
      placed.push_back(&instance);
    }
  }
  // Sorting by x prunes disjoint pairs. Abutting boxes share no interior.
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
      // Freed names may be needed by the new ring, even before IDB deletion.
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
    if (!member || !instance.get_placed() || instance.is_delete_instance()) {
      continue;
    }
    const auto& rect = instance.get_bounding_rect();
    const bool on_edge[]
        = {rect.get_ll_y() == die.get_ll_y(), rect.get_ur_x() == die.get_ur_x(), rect.get_ur_y() == die.get_ur_y(), rect.get_ll_x() == die.get_ll_x()};
    for (size_t i = 0; i < kEdges.size(); ++i) {
      if (on_edge[i]) {
        groups[i][member->prefix].push_back(index);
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
        // Preserve the original name of a netlist power pad explicitly excluded from bondpads so
        // pre->post floorplan reloads and downstream chip_finish retain the exact exclusion identity.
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
  // Resolve all old names before updating any index so swaps remain valid.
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

void IOCellPlacer::warnUnusedPowerPads() const
{
  for (auto index : _power_instance_indices) {
    const auto& pad = FPDM.getDatabase().get_instance_list()[index];
    if (!pad.get_placed() && pad.is_from_netlist()) {
      FPLOG.warn(Loc::current(), "Unused netlist IO power pad '", pad.get_name(), "' remains unplaced.");
    }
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
          || (!instance.is_from_netlist() && instance.get_name().starts_with("IO_POWER_")) || (!power && !isSignalMaster(instance.get_master_name()))) {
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
  // Signal pins are logical in IO cell mode. PG ports are exported separately.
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

}  // namespace ifp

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

struct SignalSlot
{
  int32_t instance_idx = -1;
  int32_t cluster_id = -1;
};

struct SideSignalPlan
{
  std::vector<SignalSlot> slots;
  std::optional<int64_t> desired_cluster_center;
};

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
  plan.core = db.get_core();
  auto& report = plan.capacity;
  for (const auto& edge : kEdges) {
    if (edge.length() <= 0 || edge.length() > INT32_MAX) {
      FPLOG.error(Loc::current(), "Invalid IO die dimension on ", edge.name, ".");
    }
  }
  std::vector<int32_t> signal_pads;
  std::vector<int32_t> macros;
  for (size_t i = 0; i < db.get_instance_list().size(); ++i) {
    const auto& instance = db.get_instance_list()[i];
    if (instance.is_delete_instance() || isGeneratedBondPad(instance)) {
      continue;
    }
    if (isSignalMaster(instance.get_master_name())) {
      signal_pads.push_back(static_cast<int32_t>(i));
    } else if (instance.get_macro()) {
      macros.push_back(static_cast<int32_t>(i));
    }
  }

  auto build_side_signal_plans = [&]() -> std::array<SideSignalPlan, 4> {
    std::array<SideSignalPlan, 4> plans;
    auto assign_round_robin = [&]() {
      size_t next_side = 0;
      for (int32_t idx : signal_pads) {
        plans[next_side++ % 4].slots.push_back({idx, -1});
      }
    };
    if (signal_pads.empty() || macros.empty()) {
      assign_round_robin();
      return plans;
    }

    const auto& instances = db.get_instance_list();
    const auto& name_to_idx = db.get_instance_name_to_idx_map();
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

    // Index non-global global_connect entries that bind a small set of macros (e.g. dedicated analog macro supply).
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

    // 1-hop pad-to-macro links.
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

    // Guarded 2-hop affinity: pull pads connected via a single low-fanout glue cell (e.g. clock mux)
    // into a macro that already owns >= 2 direct IO pads.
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
        for (const auto& [cell_idx, unused_pin] : small_nets[n1].terminals) {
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

    // Assemble active macro clusters and unclustered digital pads.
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
      for (const auto& [p_idx, link] : members) {
        cluster.total_width += masters.at(instances[p_idx].get_master_name()).get_width();
        clustered_pads.insert(p_idx);
      }
      cluster.members = std::move(members);
      clusters.push_back(std::move(cluster));
    }
    if (clusters.empty()) {
      assign_round_robin();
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

    int64_t single_pkg_span = 0;
    for (const auto& member : _definition.power_members) {
      single_pkg_span += masters.at(member.master_name).get_width();
    }
    auto max_signal_cap = [&](int64_t line_len) -> int64_t {
      if (line_len <= single_pkg_span) {
        return 0;
      }
      if (single_pkg_span <= 0 || spacing <= 0) {
        return line_len - single_pkg_span;
      }
      int64_t best = 0;
      for (int64_t pkgs = 1; pkgs * single_pkg_span < line_len; ++pkgs) {
        best = std::max(best, std::min(pkgs * spacing, line_len - pkgs * single_pkg_span));
      }
      return best;
    };
    std::array<int64_t, 4> avail_signal_cap{};
    std::array<int64_t, 4> used_signal_width{};
    for (size_t s = 0; s < kEdges.size(); ++s) {
      avail_signal_cap[s] = max_signal_cap(kEdges[s].length() - 2 * corner);
    }
    const int64_t balanced_budget = (total_signal_width + 3) / 4;

    // Sort clusters deterministically: placed first, then largest width, then macro name.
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
        const auto [d, along] = rectEdgeMetrics(kEdges[side].type, plan.die, macro.get_bounding_rect(), r);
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
          return std::tie(ta, da, pg_a, gnd_a, instances[a.first].get_name())
                 < std::tie(tb, db_dist, pg_b, gnd_b, instances[b.first].get_name());
        });
      } else {
        std::sort(members.begin(), members.end(), [&](const auto& a, const auto& b) {
          const int32_t pg_a = a.second.is_dedicated_pg ? 0 : 1;
          const int32_t pg_b = b.second.is_dedicated_pg ? 0 : 1;
          const int32_t gnd_a = a.second.is_ground ? 1 : 0;
          const int32_t gnd_b = b.second.is_ground ? 1 : 0;
          return std::tie(a.second.hop, pg_a, gnd_a, instances[a.first].get_name())
                 < std::tie(b.second.hop, pg_b, gnd_b, instances[b.first].get_name());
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
        for (const auto& [p_idx, link] : slice) {
          const int64_t w = link.is_dedicated_pg ? 4 : (link.hop == 1 ? 2 : 1);
          weighted_sum += w * member_edge_metrics(macro, link, side).second;
          weight_total += w;
        }
        if (weight_total > 0) {
          plans[side].desired_cluster_center = weighted_sum / weight_total;
        }
      };

      const int64_t remaining_primary = std::max<int64_t>(0, avail_signal_cap[primary_side] - used_signal_width[primary_side]);
      const int64_t remaining_adj = std::max<int64_t>(0, avail_signal_cap[corner_adj_side] - used_signal_width[corner_adj_side]);
      const bool avoid_mid_cluster_pkg_split = spacing > 0 && cluster.total_width > spacing
                                               && cluster.total_width <= std::min(remaining_primary, spacing) + std::min(remaining_adj, spacing);
      if (cluster.total_width <= remaining_primary && !avoid_mid_cluster_pkg_split) {
        for (const auto& [p_idx, link] : cluster.members) {
          plans[primary_side].slots.push_back({p_idx, cluster.id});
          used_signal_width[primary_side] += masters.at(instances[p_idx].get_master_name()).get_width();
        }
        record_center(primary_side, cluster.members);
      } else {
        // Wrap contiguously around the shared corner so the cluster stays physically adjacent without forcing die growth or mid-cluster power splits.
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
        for (const auto& [p_idx, link] : primary_slice) {
          plans[primary_side].slots.push_back({p_idx, cluster.id});
          used_signal_width[primary_side] += masters.at(instances[p_idx].get_master_name()).get_width();
        }
        for (const auto& [p_idx, link] : adj_slice) {
          plans[corner_adj_side].slots.push_back({p_idx, cluster.id});
          used_signal_width[corner_adj_side] += masters.at(instances[p_idx].get_master_name()).get_width();
        }
        record_center(primary_side, primary_slice);
        record_center(corner_adj_side, adj_slice);
      }
    }

    // Balance remaining unclustered digital pads across the 4 sides by smallest used signal width.
    for (int32_t p_idx : unclustered_pads) {
      size_t best_side = 0;
      for (size_t s = 1; s < kEdges.size(); ++s) {
        if (used_signal_width[s] < used_signal_width[best_side]) {
          best_side = s;
        }
      }
      plans[best_side].slots.push_back({p_idx, -1});
      used_signal_width[best_side] += masters.at(instances[p_idx].get_master_name()).get_width();
    }
    return plans;
  };

  const auto side_signal_plans = build_side_signal_plans();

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
    const auto& slots = side_signal_plans[i].slots;
    std::unordered_map<int32_t, int64_t> cluster_span;
    for (const auto& slot : slots) {
      if (slot.cluster_id >= 0) {
        cluster_span[slot.cluster_id] += masters.at(db.get_instance_list()[slot.instance_idx].get_master_name()).get_width();
      }
    }
    int32_t prev_cluster = -1;
    for (const auto& slot : slots) {
      const auto& name = db.get_instance_list()[slot.instance_idx].get_master_name();
      const int64_t width = masters.at(name).get_width();
      const bool starting_cluster = slot.cluster_id >= 0 && slot.cluster_id != prev_cluster;
      if (starting_cluster && run > 0 && cluster_span[slot.cluster_id] <= spacing && run + cluster_span[slot.cluster_id] > spacing) {
        // Place digital power package at the cluster boundary instead of splitting the analog/macro cluster.
        add_package();
        run = 0;
      } else if (run > 0 && run + width > spacing) {
        add_package();
        run = 0;
      }
      append(side, name, Role::kSignal, 1, slot.instance_idx);
      capacity.signal_length += width;
      run += width;
      prev_cluster = slot.cluster_id;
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

  // Detect IO fillers whose PG pins fail to span both abutment edges (0 and width) in LEF.
  // Skip them when the remaining continuous fillers preserve the same filler width GCD so
  // the IO power rings stay unbroken around corners and leading filler spans.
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
    for (const auto& [pin_name, span] : span_by_pin) {
      if (span.first > 0 || span.second < w) {
        return false;
      }
    }
    return true;
  };

  int64_t all_gcd = 0;
  int64_t cont_gcd = 0;
  std::vector<size_t> active_filler_indices;
  std::vector<std::string> skipped_fillers;
  for (size_t j = 0; j < _definition.filler_masters.size(); ++j) {
    const auto& fname = _definition.filler_masters[j].master_name;
    const int64_t w = masters.at(fname).get_width();
    all_gcd = std::gcd(all_gcd, w);
    if (has_continuous_pg_abutment(fname)) {
      cont_gcd = std::gcd(cont_gcd, w);
      active_filler_indices.push_back(j);
    } else {
      skipped_fillers.push_back(fname);
    }
  }
  if (active_filler_indices.empty() || cont_gcd != all_gcd) {
    active_filler_indices.clear();
    for (size_t j = 0; j < _definition.filler_masters.size(); ++j) {
      active_filler_indices.push_back(j);
    }
    skipped_fillers.clear();
  } else if (!skipped_fillers.empty()) {
    std::string joined;
    for (const auto& s : skipped_fillers) {
      if (!joined.empty()) joined += ", ";
      joined += s;
    }
    FPLOG.warn(Loc::current(), "Skipping IO filler master(s) with non-abutting PG pins to keep IO rings continuous: ", joined, ".");
  }

  int64_t gcd = 0;
  std::vector<int64_t> widths;
  widths.reserve(active_filler_indices.size());
  for (size_t j : active_filler_indices) {
    widths.push_back(masters.at(_definition.filler_masters[j].master_name).get_width());
    gcd = std::gcd(gcd, widths.back());
  }
  const size_t widest_idx = static_cast<size_t>(std::max_element(widths.begin(), widths.end()) - widths.begin());
  const int64_t widest_filler = widths[widest_idx];
  std::array<SidePlan, 4> base_sides;
  std::array<int64_t, 4> tails{};
  std::array<std::optional<int64_t>, 4> desired_centers{};
  if (_config.io_cell_bond_pad.enable) {
    base_sides = plan.sides;
    for (size_t i = 0; i < kEdges.size(); ++i) {
      desired_centers[i] = side_signal_plans[i].desired_cluster_center;
    }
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
    tails[i] = tail;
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
    // If a placed macro cluster sits on this edge, optionally split the free filler span
    // into coarse leading fillers (multiples of widest_filler) + trailing fillers so the
    // cluster aligns directly across from the macro without inserting fine micro-fillers mid-edge.
    int64_t leading_shift = 0;
    int64_t leading_widest_count = 0;
    Fill trail_fill = fill;
    if (side_signal_plans[i].desired_cluster_center.has_value() && free[i] > tail && widest_filler > 0) {
      std::unordered_set<int32_t> edge_clustered;
      for (const auto& slot : side_signal_plans[i].slots) {
        if (slot.cluster_id >= 0) {
          edge_clustered.insert(slot.instance_idx);
        }
      }
      int64_t c_lo = std::numeric_limits<int64_t>::max();
      int64_t c_hi = std::numeric_limits<int64_t>::lowest();
      for (const auto& r : side.runs) {
        if (r.role == Role::kSignal && edge_clustered.contains(r.instance_idx)) {
          const int64_t w = masters.at(r.master).get_width();
          c_lo = std::min(c_lo, r.offset);
          c_hi = std::max(c_hi, r.offset + w);
        }
      }
      if (c_lo < c_hi) {
        const int64_t cluster_mid = (c_lo + c_hi) / 2;
        const int64_t desired_lead = std::clamp<int64_t>(*side_signal_plans[i].desired_cluster_center - cluster_mid, 0, free[i] - tail);
        const int64_t count = desired_lead / widest_filler;
        const int64_t cand_lead_len = count * widest_filler;
        if (cand_lead_len > 0 && cand_lead_len <= free[i] - tail) {
          const auto cand_trail = solveFiller(free[i] - cand_lead_len, widths, gcd);
          if (cand_lead_len + cand_trail.length == free[i]) {
            leading_shift = cand_lead_len;
            leading_widest_count = count;
            trail_fill = cand_trail;
          }
        }
      }
    }

    if (leading_shift > 0) {
      std::vector<CellRun> shifted;
      shifted.reserve(side.runs.size() + 1);
      shifted.push_back(
          {Role::kFiller, _definition.filler_masters[active_filler_indices[widest_idx]].master_name, corner, static_cast<int32_t>(leading_widest_count)});
      for (auto& r : side.runs) {
        r.offset += leading_shift;
        shifted.push_back(std::move(r));
      }
      side.runs = std::move(shifted);
    }

    int64_t cursor = corner + leading_shift + side.active_span;
    for (size_t j = 0; j < widths.size(); ++j) {
      if (trail_fill.counts[j] > 0) {
        side.runs.push_back(
            {Role::kFiller, _definition.filler_masters[active_filler_indices[j]].master_name, cursor, static_cast<int32_t>(trail_fill.counts[j])});
        cursor += trail_fill.counts[j] * widths[j];
      }
    }
    if (cursor + corner != edge.length()) {
      FPLOG.error(Loc::current(), "Unclosed IO ring on ", edge.name, ".");
    }
  }
  if (report.fits && _config.io_cell_bond_pad.enable) {
    finalizeAutoBondPadPlan(plan, base_sides, free, tails, desired_centers, active_filler_indices, widths, gcd, [&](int64_t gap) {
      const Fill f = solveFiller(gap, widths, gcd);
      return std::pair<int64_t, std::vector<int64_t>>{f.length, f.counts};
    });
  }
  if (!report.fits && report.error.empty()) {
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
