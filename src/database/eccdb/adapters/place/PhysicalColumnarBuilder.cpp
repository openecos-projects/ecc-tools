// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <boost/polygon/polygon.hpp>
#include <cassert>
#include <functional>
#include <limits>
#include <numeric>
#include <ranges>
#include <span>
#include <unordered_map>

#include "PlaceSession.h"
#include "adapters/common/TimingPinLocation.h"
#include "geometry/PhysicalDesignService.h"
#include "session/ChipSession.h"

namespace eccdb {
namespace {
namespace bp = boost::polygon;
using namespace boost::polygon::operators;
using Box = bp::rectangle_data<int32_t>;
using PolygonSet = bp::polygon_90_set_data<int32_t>;

Box box(Rect r)
{
  return {r.ll_x, r.ll_y, r.ur_x, r.ur_y};
}
Rect rect(const Box& b)
{
  return {bp::xl(b), bp::yl(b), bp::xh(b), bp::yh(b)};
}

void appendRect(std::vector<int32_t>& column, Rect r)
{
  column.insert(column.end(), {r.ll_x, r.ll_y, r.ur_x, r.ur_y});
}

// An empty ordinal span preserves the pin order of the connectivity export.
void buildNodePinMap(PlaceTable& table, std::size_t node_count, const std::vector<int32_t>& pin_nodes,
                     std::span<const uint16_t> terminal_ordinals)
{
  auto& starts = table.column<int32_t>("flat_node2pin_start_map");
  auto& pins = table.column<int32_t>("flat_node2pin_map");
  starts.assign(node_count + 1, 0);
  for (const auto node : pin_nodes) {
    assert(node >= 0 && static_cast<std::size_t>(node) < node_count);
    ++starts[static_cast<std::size_t>(node) + 1];
  }
  std::partial_sum(starts.begin(), starts.end(), starts.begin());

  auto next = starts;
  pins.resize(pin_nodes.size());
  for (std::size_t pin = 0; pin < pin_nodes.size(); ++pin) {
    const auto node = pin_nodes[pin];
    pins[next[node]++] = static_cast<int32_t>(pin);
  }
  if (terminal_ordinals.empty())
    return;

  assert(terminal_ordinals.size() == pins.size());
  for (std::size_t node = 0; node < node_count; ++node) {
    std::sort(pins.begin() + starts[node], pins.begin() + starts[node + 1],
              [&](int32_t a, int32_t b) { return terminal_ordinals[a] < terminal_ordinals[b]; });
  }
}

const char* orientation(DesignOrientation value)
{
  constexpr const char* names[] = {"N_R0", "S_R180", "E_R270", "W_R90", "FN_MY", "FS_MX", "FE_MY90", "FW_MX90"};
  return names[static_cast<unsigned>(value)];
}

}  // namespace

bool PlaceSession::macro(LibraryCellMasterType type)
{
  return type >= LibraryCellMasterType::kBlock && type <= LibraryCellMasterType::kBlockSoft;
}

bool PlaceSession::pad(LibraryCellMasterType type)
{
  return type >= LibraryCellMasterType::kPad && type <= LibraryCellMasterType::kPadAreaIo;
}

std::shared_ptr<PlaceTable> PlaceSession::buildPhysical()
{
  const PhysicalDesignService physical(_db->context());
  const auto& design = _db->design();
  const auto& netlist = design.netlistStorage();
  const auto& constraints = design.constraintStorage();
  auto result = std::make_shared<PlaceTable>();
  auto& t = *result;
  const Rect core = physical.coreBounds();
  auto& names = t.strings["node_names"];
  auto& masters = t.strings["node_master_names"];
  auto& orients = t.strings["node_orient"];
  auto& xs = t.column<float>("node_x");
  auto& ys = t.column<float>("node_y");
  auto& widths = t.column<float>("node_size_x");
  auto& heights = t.column<float>("node_size_y");
  auto& hard_macro = t.column<uint8_t>("node_is_hard_macro");
  auto& macro_candidate = t.column<uint8_t>("macro_writeback_candidate");
  auto& original = t.column<int32_t>("node2orig_node_map");
  std::vector<DesignInstanceId> node_to_instance;
  auto addNode = [&](std::string name, std::string master, std::string orient, Rect bounds, DesignInstanceId id, int32_t ordinal, bool hard,
                     bool candidate) {
    names.push_back(std::move(name));
    masters.push_back(std::move(master));
    orients.push_back(std::move(orient));
    xs.push_back(bounds.ll_x);
    ys.push_back(bounds.ll_y);
    widths.push_back(bounds.width());
    heights.push_back(bounds.height());
    hard_macro.push_back(hard);
    macro_candidate.push_back(candidate);
    original.push_back(ordinal);
    node_to_instance.push_back(id);
  };

  struct InstanceRow
  {
    DesignInstanceId id;
    int32_t ordinal;
    bool fixed;
  };
  std::vector<InstanceRow> instances;
  decltype(_movable_blocks_and_pads) movable_blocks_and_pads;
  physical.forEachInstance([&](auto id, const DesignInstance& inst, auto) {
    const auto type = physical.master(inst.master).type;
    const auto status = inst.placement_status;
    const bool block_or_pad = macro(type) || pad(type);
    const bool fixed = status == DesignPlacementStatus::kFixed || status == DesignPlacementStatus::kCover
                       || (block_or_pad && status == DesignPlacementStatus::kPlaced && !_movable_blocks_and_pads.contains(id.packed()));
    if (block_or_pad && !fixed)
      movable_blocks_and_pads.insert(id.packed());
    instances.push_back({id, static_cast<int32_t>(instances.size()), fixed});
  });
  // EnTT views iterate in reverse dense order. Consume insertion order to
  // keep node IDs consistent with DEF component order and append new ECOs.
  std::reverse(instances.begin(), instances.end());
  for (std::size_t i = 0; i < instances.size(); ++i)
    instances[i].ordinal = i;
  const auto fixed_begin = std::stable_partition(instances.begin(), instances.end(), [](const auto& row) { return !row.fixed; });
  const int32_t movable = static_cast<int32_t>(fixed_begin - instances.begin());
  std::unordered_map<uint64_t, int32_t> instance_nodes, io_nodes;
  PolygonSet bodies, halos, rows, blockages, rails, rail_density;
  for (const auto& entry : instances) {
    const auto& inst = netlist.instance(entry.id);
    const auto& master = physical.master(inst.master);
    const auto orient = inst.orientation;
    const bool rotated = orient == DesignOrientation::kE || orient == DesignOrientation::kW || orient == DesignOrientation::kFE
                         || orient == DesignOrientation::kFW;
    const auto width = static_cast<int32_t>(rotated ? master.height : master.width);
    const auto height = static_cast<int32_t>(rotated ? master.width : master.height);
    const Rect body{inst.origin.x, inst.origin.y, inst.origin.x + width, inst.origin.y + height};
    Rect expanded = body;
    if (inst.flags & DesignInstanceFlag::kHasHalo)
      expanded = body.enlarged(inst.halo.left, inst.halo.bottom, inst.halo.right, inst.halo.top);
    if (entry.fixed) {
      bodies.insert(box(body));
      if (expanded != body)
        halos.insert(box(expanded));
    }
    instance_nodes.emplace(entry.id.packed(), names.size());
    addNode(inst.name, master.name, orientation(orient), entry.fixed ? body : expanded, entry.id, entry.ordinal, macro(master.type),
            macro(master.type) && !entry.fixed);
  }

  auto& row_boxes = t.column<int32_t>("rows", {4});
  std::vector<std::pair<int32_t, DesignOrientation>> row_orientations;
  int32_t row_height = 0, site_width = 0;
  auto row_ids = design.floorplanStorage().rows();
  for (const auto id : row_ids) {
    const auto& row = design.floorplanStorage().row(id);
    const Rect bounds = physical.rowBounds(id);
    rows.insert(box(bounds));
    appendRect(row_boxes, bounds);
    row_orientations.emplace_back(bounds.ll_y, row.orientation);
    if (row_height == 0) {
      const auto& site = physical.site(row.site);
      row_height = site.height;
      site_width = site.width;
    }
  }
  std::stable_sort(row_orientations.begin(), row_orientations.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

  for (auto id : constraints.blockages()) {
    const auto& blockage = constraints.blockage(id);
    if (blockage.kind == DesignBlockageKind::kPlacement)
      for (const auto rectangle : blockage.geometry.rects)
        blockages.insert(box(rectangle));
  }
  auto& rail_boxes = t.column<int32_t>("m2_pg_rail_boxes", {4});
  auto& density_boxes = t.column<int32_t>("m2_pg_rail_density_boxes", {4});
  if (_options.include_m2_pg_rail_blockage || _options.include_m2_pg_rail_density) {
    std::vector<TechRoutingLayerId> layers;
    physical.forEachRoutingLayer([&](auto id, auto, auto, const auto&, const auto&) { layers.push_back(id); });
    if (layers.size() > 1) {
      const auto special_nets = netlist.specialNets();
      for (const auto id : std::views::reverse(special_nets)) {
        const auto& net = netlist.net(id);
        if (net.use != DesignSignalUse::kPower && net.use != DesignSignalUse::kGround)
          continue;
        physical.design().routingStorage().forEachNetWireShape(id, [&](auto, const auto&, auto shape_id, const DesignRouteShape& shape, const auto*) {
          if (shape.layer != layers[1] || !std::holds_alternative<DesignRouteSegment>(shape.geometry))
            return;
          const auto bounds = design.routingStorage().shapeBoundingBox(shape_id);
          if (bounds.hasArea()) {
            rails.insert(box(bounds));
            appendRect(rail_boxes, bounds);
          }
        });
      }
    }
    if (_options.include_m2_pg_rail_blockage)
      blockages += rails;
    else
      rail_density += rails;
  }
  rail_density -= bodies;
  rail_density -= halos;
  rail_density -= blockages;
  std::vector<Box> rectangles;
  rail_density.get_rectangles(rectangles);
  for (const auto& b : rectangles)
    appendRect(density_boxes, rect(b));

  PolygonSet obstacles;
  obstacles.insert(box(core));
  obstacles -= rows;
  obstacles += blockages;
  obstacles += halos;
  obstacles -= bodies;
  rectangles.clear();
  obstacles.get_rectangles(rectangles);
  for (const auto& b : rectangles)
    addNode("blockage" + std::to_string(names.size()), "", "R0", rect(b), {}, -1, false, false);
  const auto blockage_count = static_cast<int32_t>(rectangles.size());
  const auto terminals = static_cast<int32_t>(names.size()) - movable;
  obstacles += bodies;
  obstacles &= box(core);
  const auto fixed_area = static_cast<double>(bp::area(obstacles));

  adapters::MasterPinAnchors anchors{physical};
  std::vector<DesignBlockTermId> io_order = netlist.blockTerms();
  std::ranges::reverse(io_order);
  for (const auto id : io_order) {
    const auto& term = netlist.blockTerm(id);
    Point point{-1, -1};
    bool placed = false;
    if (!term.pins.empty()) {
      const auto& pin = netlist.blockPin(term.pins.front());
      placed = (pin.flags & DesignBlockPinFlag::kHasPlacement) && pin.placement_status != DesignPlacementStatus::kUnplaced;
      if (placed) {
        point = pin.origin;
      } else if (pin.flags & DesignBlockPinFlag::kExplicit) {
        // Preserve the existing geometry fallback for an unplaced PORT.
        adapters::detail::TimingPinAverage average;
        physical.forEachBlockPinGeometry(term.pins.front(), {.rectangle = [&](const auto& shape) { average.add(shape.rectangle); }});
        point = average.location().value_or(point);
      }
    }
    if (!placed && term.net) {
      physical.forEachNetPin(term.net, {.instance_pin = [&](auto, const auto& iterm, const auto& inst, const auto& master_term) {
                               if (master_term.name == "PAD" && pad(physical.master(inst.master).type)
                                   && inst.placement_status != DesignPlacementStatus::kUnplaced) {
                                 const auto local = anchors.get(iterm.master_term);
                                 point = local ? physical.placeInstanceMasterPoint(iterm.instance, *local) : inst.origin;
                               }
                             }});
    }
    io_nodes.emplace(id.packed(), names.size());
    addNode(term.name, "", "R0", {point.x, point.y, point.x + 1, point.y + 1}, {}, -1, false, false);
  }

  auto& pin_names = t.strings["pin_names"];
  auto& pin_direct = t.strings["pin_direct"];
  auto& net_names = t.strings["net_names"];
  auto& clock_nets = t.strings["clock_net_names"];
  auto& pin_node = t.column<int32_t>("pin2node_map");
  auto& pin_net = t.column<int32_t>("pin2net_map");
  auto& offset_x = t.column<float>("pin_offset_x");
  auto& offset_y = t.column<float>("pin_offset_y");
  auto& net_pins = t.column<int32_t>("flat_net2pin_map");
  auto& net_start = t.column<int32_t>("flat_net2pin_start_map");
  auto& weights = t.column<float>("net_weights");
  std::vector<uint16_t> terminal_ordinals;
  int32_t movable_pins = 0;
  net_start.push_back(0);
  const auto regular_nets = netlist.regularNets();
  for (const auto id : std::views::reverse(regular_nets)) {
    const auto& net = netlist.net(id);
    if (net.use == DesignSignalUse::kClock)
      clock_nets.push_back(net.name);
    if (net.use == DesignSignalUse::kPower || net.use == DesignSignalUse::kGround || netlist.instanceTerms(id).empty())
      continue;
    const int32_t first = pin_names.size();
    int32_t driver = -1, first_io = -1, io_input = -1, io_inout = -1;
    auto addPin = [&](int32_t node, std::string name, Point offset, uint16_t ordinal) {
      const int32_t index = pin_names.size();
      pin_names.push_back(std::move(name));
      pin_direct.push_back(orients[node]);
      pin_node.push_back(node);
      if (!_options.rebuild_timing_carrier)
        terminal_ordinals.push_back(ordinal);
      pin_net.push_back(net_names.size());
      offset_x.push_back(offset.x);
      offset_y.push_back(offset.y);
      movable_pins += node < movable;
      return index;
    };
    auto pins = netlist.instanceTerms(id);
    std::vector<DesignInstanceTermId> ordered;
    if (const auto found = _carrier_pin_order.find(id.entity());
        _options.rebuild_timing_carrier && found != _carrier_pin_order.end()) {
      const auto& order = found->second;
      ordered.assign(pins.begin(), pins.end());
      // Newly inserted buffer pins follow the pre-existing pins in connection order.
      std::ranges::stable_sort(ordered, {}, std::cref(order));
      pins = ordered;
    }
    for (const auto pin : pins) {
      const auto& term = physical.instanceTerm(pin);
      const auto& inst = physical.instance(term.instance);
      const auto& master_term = physical.masterTerm(term.master_term);
      const auto anchor = anchors.get(term.master_term);
      Point point{-1 - inst.origin.x, -1 - inst.origin.y};
      if (anchor && inst.placement_status == DesignPlacementStatus::kUnplaced) {
        point = *anchor;
      } else if (anchor) {
        const auto& master = physical.master(inst.master);
        point = placeMasterPoint(*anchor, {}, inst.orientation, master.width, master.height);
      }
      const auto node = instance_nodes.at(term.instance.packed());
      const auto index = addPin(node, inst.name + ":" + master_term.name, point, term.term_ordinal);
      if (driver < 0
          && (master_term.direction == LibraryMasterTermDirection::kOutput
              || master_term.direction == LibraryMasterTermDirection::kOutputTriState))
        driver = index;
    }
    physical.forEachNetPin(id, {
                                   .io_pin =
                                       [&](auto pin, const auto& term) {
                                         const auto index = addPin(io_nodes.at(pin.packed()), term.name, {}, 0);
                                         if (first_io < 0)
                                           first_io = index;
                                         if (io_input < 0 && term.direction == DesignBlockTermDirection::kInput)
                                           io_input = index;
                                         if (io_inout < 0 && term.direction == DesignBlockTermDirection::kInOut)
                                           io_inout = index;
                                       },
                               });
    if (driver < 0)
      driver = io_input >= 0 ? io_input : io_inout >= 0 ? io_inout : first_io >= 0 ? first_io : first;
    net_pins.push_back(driver);
    for (int32_t pin = first; pin < static_cast<int32_t>(pin_names.size()); ++pin)
      if (pin != driver)
        net_pins.push_back(pin);
    net_start.push_back(net_pins.size());
    net_names.push_back(net.name);
    weights.push_back(1.0f);
  }

  buildNodePinMap(t, names.size(), pin_node, terminal_ordinals);

  auto& fence_map = t.column<int32_t>("node2fence_region_map");
  fence_map.assign(names.size(), std::numeric_limits<int32_t>::max());
  auto& region_boxes = t.column<int32_t>("flat_region_boxes", {4});
  auto& region_start = t.column<int32_t>("flat_region_boxes_start");
  std::unordered_map<uint64_t, int32_t> fence_ids;
  const auto regions = constraints.regions();
  for (auto id : std::views::reverse(regions)) {
    const auto& region = constraints.region(id);
    if (region.type == DesignRegionType::kFence)
      fence_ids.emplace(id.packed(), region_start.size());
    region_start.push_back(region_boxes.size() / 4);
    for (const auto rectangle : region.rectangles)
      appendRect(region_boxes, rectangle);
  }
  region_start.push_back(region_boxes.size() / 4);
  auto setFence = [&](DesignInstanceId inst, DesignRegionId region) {
    const auto node = instance_nodes.at(inst.packed());
    const auto fence = fence_ids.find(region.packed());
    if (node < movable && fence != fence_ids.end())
      fence_map[node] = fence->second;
  };
  for (const auto& entry : instances)
    setFence(entry.id, netlist.instance(entry.id).region);
  for (auto id : constraints.groups()) {
    const auto& group = constraints.group(id);
    for (auto instance : group.instances)
      setFence(instance, group.region);
  }

  t.scalars = {
      {"num_nodes", static_cast<int32_t>(names.size())},
      {"num_terminals", terminals},
      {"num_terminal_NIs", static_cast<int32_t>(io_nodes.size())},
      {"num_place_blockages", blockage_count},
      {"num_movable_pins", movable_pins},
      {"dbu", physical.databaseUnitsPerMicron()},
      {"row_height", row_height},
      {"site_width", site_width},
      {"xl", core.ll_x},
      {"yl", core.ll_y},
      {"xh", core.ur_x},
      {"yh", core.ur_y},
      {"routing_grid_xl", core.ll_x},
      {"routing_grid_yl", core.ll_y},
      {"routing_grid_xh", core.ur_x},
      {"routing_grid_yh", core.ur_y},
      {"num_routing_grids_x", int32_t{0}},
      {"num_routing_grids_y", int32_t{0}},
      {"total_fixed_node_area", fixed_area},
      {"total_space_area", static_cast<double>(core.area()) - fixed_area},
      {"m2_pg_rail_blockage_rects", static_cast<int32_t>(rail_boxes.size() / 4)},
  };
  _movable_blocks_and_pads = std::move(movable_blocks_and_pads);
  _node_to_instance = std::move(node_to_instance);
  _rows = std::move(row_orientations);
  return result;
}

}  // namespace eccdb
