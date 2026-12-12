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

#include <deque>

#include "DataManager.hpp"

namespace ifp {

bool IOCellPlacer::place()
{
  prepareDefinition();
  const bool file = _config.io_cell_mode == PlacementMode::kFile;
  if (file) {
    _plan = std::make_unique<const IORingPlan>(planFromFile());
  } else if (!_plan || _plan->die != FPDM.getDatabase().get_die()) {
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
  warnUnusedPowerPads();
  bindIOPins();
  return true;
}

void IOCellPlacer::resetExistingPlacement()
{
  auto& instances = FPDM.getDatabase().get_instance_list();
  _power_instance_indices.clear();
  _ring_instance_indices.clear();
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
    const bool generated = !instance.is_from_netlist()
                           && (name.starts_with("IO_CORNER_") || name.starts_with("IO_FILL_") || name.starts_with("IO_POWER_") || name.starts_with("IO_RING_"));
    if (generated) {
      instance.set_delete_instance(true);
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
