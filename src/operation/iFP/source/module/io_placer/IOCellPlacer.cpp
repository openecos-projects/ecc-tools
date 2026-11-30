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
#include <numeric>
#include <queue>
#include <unordered_map>

#include "DataManager.hpp"
#include "PlacementTransform.hpp"
#include "Logger.hpp"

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
  return 4;
}

struct EmbeddedPort
{
  int32_t x = 0;
  int32_t y = 0;
  PlanarRect rect;
};

int64_t alignDown(int64_t value, int64_t step)
{
  return value - ((value % step + step) % step);
}

int64_t alignUp(int64_t value, int64_t step)
{
  return alignDown(value + step - 1, step);
}

std::optional<EmbeddedPort> tryBuildEmbeddedPort(const PlanarRect& pad_rect, int64_t min_w, int64_t max_w, int64_t min_area,
                                                 int64_t snap)
{
  const int64_t bx0 = alignUp(pad_rect.get_ll_x(), snap);
  const int64_t bx1 = alignDown(pad_rect.get_ur_x(), snap);
  const int64_t by0 = alignUp(pad_rect.get_ll_y(), snap);
  const int64_t by1 = alignDown(pad_rect.get_ur_y(), snap);
  const int64_t avail_w = bx1 - bx0;
  const int64_t avail_h = by1 - by0;
  if (avail_w < min_w || avail_h < min_w) {
    return std::nullopt;
  }

  int64_t side = min_w;
  if (min_area > 0) {
    int64_t root = static_cast<int64_t>(std::sqrt(static_cast<long double>(min_area)));
    while (root * root < min_area) {
      ++root;
    }
    while (root > 0 && (root - 1) * (root - 1) >= min_area) {
      --root;
    }
    side = std::max(side, root);
  }
  if (max_w > 0 && side > max_w) {
    side = max_w;
  }
  side = alignUp(side, snap);
  if (max_w > 0 && side > max_w) {
    side = alignDown(max_w, snap);
  }
  if (side < min_w) {
    return std::nullopt;
  }
  const int64_t even_side = alignUp(side, 2 * snap);
  if (even_side <= avail_w && even_side <= avail_h && (max_w <= 0 || even_side <= max_w)) {
    side = even_side;
  }

  int64_t w = std::min(side, avail_w);
  int64_t h = std::min(side, avail_h);
  if (w * h < min_area) {
    auto grow = [snap, min_area](int64_t& dim, int64_t other, int64_t avail) {
      dim = std::min(avail, std::max(dim, alignUp((min_area - 1) / other + 1, snap)));
    };
    if (avail_w >= avail_h) {
      grow(w, h, avail_w);
      if (w * h < min_area) {
        grow(h, w, avail_h);
      }
    } else {
      grow(h, w, avail_h);
      if (w * h < min_area) {
        grow(w, h, avail_w);
      }
    }
  }
  const int64_t short_side = std::min(w, h);
  if (w <= 0 || h <= 0 || w > avail_w || h > avail_h || short_side < min_w || w * h < min_area || (max_w > 0 && short_side > max_w)) {
    return std::nullopt;
  }

  auto place_axis = [snap](int64_t lo, int64_t hi, int64_t span) {
    const int64_t ll = std::clamp(alignDown(lo + (hi - lo - span) / 2, snap), lo, hi - span);
    const int64_t ur = ll + span;
    const int64_t origin = std::clamp(alignDown(ll + span / 2, snap), ll, ur);
    return std::tuple<int32_t, int32_t, int32_t>(static_cast<int32_t>(origin), static_cast<int32_t>(ll), static_cast<int32_t>(ur));
  };
  const auto [cx, ll_x, ur_x] = place_axis(bx0, bx1, w);
  const auto [cy, ll_y, ur_y] = place_axis(by0, by1, h);
  return EmbeddedPort{cx, cy, PlanarRect(ll_x, ll_y, ur_x, ur_y)};
}

std::optional<EmbeddedPort> buildEmbeddedPort(const PlanarRect& pad_rect, const RoutingLayer& layer, int32_t manufacture_grid)
{
  const int64_t min_w = std::max<int64_t>(1, layer.get_min_width());
  const int64_t max_w = std::max<int64_t>(0, layer.get_max_width());
  const int64_t min_area = std::max<int64_t>(0, layer.get_min_area());
  const int64_t grid = std::max<int64_t>(1, manufacture_grid);
  if (auto aligned = tryBuildEmbeddedPort(pad_rect, min_w, max_w, min_area, grid)) {
    return aligned;
  }
  return grid > 1 ? tryBuildEmbeddedPort(pad_rect, min_w, max_w, min_area, 1) : std::nullopt;
}

}  // namespace

bool IOCellPlacer::isPowerMaster(const IOCellDefinition& definition, const std::string& master)
{
  for (const IOCellPowerMember& member : definition.power_members) {
    if (member.master_name == master) {
      return true;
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
    std::vector<IOPort> absolute_ports;
    std::vector<IOPort> relative_ports;
    const auto& bindings = _port_bindings.at(io_pin.get_name());
    for (const PortBinding& binding : bindings) {
      const Instance& instance = database.get_instance_list().at(database.get_instance_name_to_idx_map().at(binding.instance_name));
      if (!instance.get_placed() || instance.is_delete_instance()) {
        FPLOG.error(Loc::current(), "IO pin '", io_pin.get_name(), "' refers to unplaced PAD '", binding.instance_name, "'.");
        return false;
      }
      // Embed one compact, DRC-legal access rectangle inside the highest-layer
      // PAD shape instead of duplicating the full pad metal slab at top level.
      const InstancePinShape* access = nullptr;
      const RoutingLayer* access_layer = nullptr;
      int access_order = -1;
      int64_t access_area = -1;
      for (const InstancePinShape& shape : instance.get_pin_shape_list()) {
        if (shape.get_pin_name() != binding.pin_name) {
          continue;
        }
        const RoutingLayer* layer = nullptr;
        auto layer_iter = database.get_routing_layer_name_to_idx_map().find(shape.get_layer_name());
        if (layer_iter != database.get_routing_layer_name_to_idx_map().end()) {
          layer = &database.get_routing_layer_list()[layer_iter->second];
        }
        if (layer == nullptr) {
          continue;
        }
        const PlanarRect local_rect(shape.get_ll_x(), shape.get_ll_y(), shape.get_ur_x(), shape.get_ur_y());
        if (!buildEmbeddedPort(local_rect, *layer, 1).has_value()) {
          continue;
        }
        const int64_t area = (static_cast<int64_t>(shape.get_ur_x()) - shape.get_ll_x())
                             * (static_cast<int64_t>(shape.get_ur_y()) - shape.get_ll_y());
        if (layer->get_order() > access_order || (layer->get_order() == access_order && area > access_area)) {
          access = &shape;
          access_layer = layer;
          access_order = layer->get_order();
          access_area = area;
        }
      }
      if (access == nullptr || access_layer == nullptr) {
        FPLOG.error(Loc::current(), "No legal routing access rectangle for IO pin '", io_pin.get_name(), "' on PAD '", binding.instance_name, "/",
                    binding.pin_name, "'.");
        return false;
      }
      const auto rect = placeRect(instance, {access->get_ll_x(), access->get_ll_y(), access->get_ur_x(), access->get_ur_y()});
      const std::optional<EmbeddedPort> embedded = buildEmbeddedPort(rect, *access_layer, database.get_manufacture_grid());
      if (!embedded.has_value()) {
        FPLOG.error(Loc::current(), "Failed to build legal embedded port for IO pin '", io_pin.get_name(), "' on PAD '", binding.instance_name,
                    "/", binding.pin_name, "'.");
        return false;
      }
      const int32_t x = embedded->x;
      const int32_t y = embedded->y;
      const PlanarRect& port_rect = embedded->rect;
      IOPort port;
      port.set_layer_name(access->get_layer_name());
      port.set_coord(x, y);
      port.set_placed(true);
      port.set_rect(port_rect.get_ll_x(), port_rect.get_ll_y(), port_rect.get_ur_x(), port_rect.get_ur_y());
      absolute_ports.push_back(port);
      port.set_rect(port_rect.get_ll_x() - x, port_rect.get_ll_y() - y, port_rect.get_ur_x() - x, port_rect.get_ur_y() - y);
      relative_ports.push_back(port);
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
