// SPDX-License-Identifier: MulanPSL-2.0

#include "ClockTreePackBuilder.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <map>
#include <numeric>
#include <optional>
#include <span>
#include <stdexcept>
#include <tuple>
#include <unordered_map>

#include "CTSAPI.hh"
#include "ClockTreeData.hpp"
#include "service/geometry/PhysicalDesignService.h"
#include "storage/design/DesignStore.h"

namespace ecc::scripting {
namespace {

using namespace eccdb;

std::string joinDiagnostics(const std::vector<std::string>& messages)
{
  std::string result;
  for (const auto& message : messages) {
    if (message.empty())
      continue;
    if (!result.empty())
      result += '\n';
    result += message;
  }
  return result;
}

uint8_t transition(std::string_view name)
{
  return static_cast<uint8_t>(name == "fall" ? ClockEdgeTransition::kFall : ClockEdgeTransition::kRise);
}

std::optional<Point> pinPosition(const PhysicalDesignService& physical, std::string_view instance, std::string_view pin)
{
  const auto& netlist = physical.design().netlistStorage();
  int64_t x = 0;
  int64_t y = 0;
  int64_t count = 0;
  const auto add = [&](Point point) {
    x += point.x;
    y += point.y;
    ++count;
  };
  const PhysicalGeometryVisitor visitor{.rectangle = [&](const PhysicalLayerRect& shape) { add(shape.rectangle.center()); },
                                        .polygon =
                                            [&](const PhysicalLayerPolygon& shape) {
                                              for (const auto point : shape.points)
                                                add(point);
                                            }};
  std::optional<Point> origin;
  if (instance.empty()) {
    if (const auto term = netlist.findBlockTerm(pin)) {
      physical.forEachBlockPin(term, [&](DesignBlockPinId id, const DesignBlockPin& block_pin) {
        if (block_pin.placement_status == DesignPlacementStatus::kUnplaced)
          return;
        origin = origin.value_or(block_pin.origin);
        physical.forEachBlockPinGeometry(id, visitor);
      });
    }
  } else if (const auto id = netlist.findInstance(instance); id && physical.isPlaced(id)) {
    origin = physical.instance(id).origin;
    if (const auto term = netlist.findInstanceTerm(id, pin)) {
      physical.forEachPlacedInstancePinGeometry(term, visitor);
    }
  }
  if (count != 0)
    return Point{static_cast<int32_t>(x / count), static_cast<int32_t>(y / count)};
  return origin;
}

class PackWriter
{
 public:
  PackWriter(const DatabaseContext& context, const ClockTreeMetadata& metadata) : physical(context), _diagnostics(metadata.diagnostics)
  {
    auto& meta = _pack->meta;
    meta.stage = static_cast<uint16_t>(metadata.stage);
    meta.analysis_source = static_cast<uint16_t>(metadata.source);
    meta.temperature_c = metadata.temperature_c;
    if (physical.hasDesignInfo())
      meta.dbu_per_micron = physical.databaseUnitsPerMicron();
    string(meta.rc_corner_offset, meta.rc_corner_size, metadata.rc_corner);
    string(meta.liberty_corner_offset, meta.liberty_corner_size, metadata.liberty_corner);
  }

  void startClock(std::string_view name)
  {
    ClockRecord clock{};
    clock.clock_id = _pack->clocks.size();
    clock.node_first = _pack->nodes.size();
    clock.edge_first = _pack->edges.size();
    clock.root_node_first = _pack->roots.size();
    clock.flags = kClockTopologyValid;
    if (!name.empty())
      clock.flags |= kClockNameValid;
    string(clock.name_offset, clock.name_size, name);
    _pack->clocks.push_back(clock);
  }

  ClockRecord& clock() { return _pack->clocks.back(); }
  ClockRecord& clock(uint32_t id) { return _pack->clocks[id]; }

  uint32_t node(ClockNodeKind kind, std::string_view instance, std::string_view pin, std::string_view master, bool sink,
                std::optional<Point> position = {})
  {
    ClockNodeRecord row{};
    row.node_id = _pack->nodes.size();
    row.clock_id = clock().clock_id;
    row.kind = static_cast<uint8_t>(kind);
    string(row.instance_offset, row.instance_size, instance);
    string(row.pin_offset, row.pin_size, pin);
    string(row.master_offset, row.master_size, master);
    if (!position)
      position = pinPosition(physical, instance, pin);
    if (position) {
      row.x = position->x;
      row.y = position->y;
      row.flags |= kClockNodePositionValid;
    }
    if (sink || kind == ClockNodeKind::kSink) {
      row.flags |= kClockNodeSink;
      ++clock().sink_count;
    }
    ++clock().node_count;
    _pack->nodes.push_back(row);
    return row.node_id;
  }

  void root(uint32_t id)
  {
    auto& node = _pack->nodes[id];
    if (node.flags & kClockNodeRoot)
      return;
    node.flags |= kClockNodeRoot;
    _pack->roots.push_back(id);
    ++clock().root_node_count;
    clock().flags |= kClockRootsValid;
  }

  void edge(uint32_t from, uint32_t to, bool cell, bool inverting, std::string_view net, std::string_view master, uint64_t object = 0)
  {
    ClockEdgeRecord row{};
    row.edge_id = _pack->edges.size();
    row.from_node = from;
    row.to_node = to;
    row.kind = static_cast<uint8_t>(cell ? ClockEdgeKind::kCell : ClockEdgeKind::kNet);
    row.polarity = static_cast<uint8_t>(inverting ? ClockEdgeTransition::kFall : ClockEdgeTransition::kRise);
    row.object_ref = object;
    string(row.net_offset, row.net_size, net);
    string(row.cell_offset, row.cell_size, master);
    _pack->edges.push_back(row);
    ++clock().edge_count;
  }

  void timing(uint32_t id, std::string_view analysis, std::string_view source, std::string_view local, std::optional<double> arrival,
              std::optional<double> slew, std::optional<uint32_t> predecessor)
  {
    ClockTimingRecord row{};
    row.node_id = id;
    row.source_edge = transition(source);
    row.local_edge = transition(local);
    if (arrival && std::isfinite(*arrival) && *arrival >= 0.0) {
      row.arrival_ns = *arrival;
      row.flags |= kClockTimingArrivalValid;
      clock().flags |= kClockTimingValid;
      auto& flags = _pack->nodes[id].flags;
      if (!(flags & kClockNodeTimingValid))
        ++_timed_nodes;
      flags |= kClockNodeTimingValid;
    }
    if (slew && std::isfinite(*slew) && *slew >= 0.0) {
      row.slew_ns = *slew;
      row.flags |= kClockTimingSlewValid;
    }
    if (row.flags == 0)
      return;
    if (predecessor && *predecessor != id) {
      row.predecessor_node = *predecessor;
      row.flags |= kClockTimingPredecessorValid;
    }
    string(row.scenario_offset, row.scenario_size, analysis);
    _pack->timing.push_back(row);
  }

  void clockDiagnostics(std::string_view name, const std::vector<std::string>& messages)
  {
    string(clock().diagnostics_offset, clock().diagnostics_size, joinDiagnostics(messages));
    for (const auto& message : messages) {
      if (message.empty())
        continue;
      auto diagnostic = std::string{name} + ": " + message;
      if (std::find(_diagnostics.begin(), _diagnostics.end(), diagnostic) == _diagnostics.end()) {
        _diagnostics.push_back(std::move(diagnostic));
      }
    }
  }

  std::unique_ptr<ClockTreePack> finish()
  {
    auto& pack = *_pack;
    auto& meta = pack.meta;
    auto status = ClockTreeStatus::kNoClocks;
    if (pack.clocks.empty()) {
      _diagnostics.emplace_back("no clock networks were found in the stage design");
    } else if (_timed_nodes == 0) {
      status = ClockTreeStatus::kTopologyOnly;
      _diagnostics.emplace_back("clock graph has no valid insertion timing");
    } else {
      status = _timed_nodes == pack.nodes.size() ? ClockTreeStatus::kCompleteTiming : ClockTreeStatus::kPartialTiming;
    }
    string(meta.diagnostics_offset, meta.diagnostics_size, joinDiagnostics(_diagnostics));
    meta.status = static_cast<uint16_t>(status);
    meta.clock_count = pack.clocks.size();
    meta.root_count = pack.roots.size();
    meta.node_count = pack.nodes.size();
    meta.edge_count = pack.edges.size();
    meta.timing_count = pack.timing.size();
    meta.string_size = pack.strings.size();
    uint64_t fingerprint = 1469598103934665603ULL;
    const auto hash = [&](const auto& records) {
      for (const auto byte : std::as_bytes(std::span{records})) {
        fingerprint ^= std::to_integer<uint8_t>(byte);
        fingerprint *= 1099511628211ULL;
      }
    };
    hash(pack.clocks);
    hash(pack.roots);
    hash(pack.nodes);
    hash(pack.edges);
    hash(pack.timing);
    hash(pack.strings);
    meta.producer_fingerprint = fingerprint;
    return std::move(_pack);
  }

  const PhysicalDesignService physical;

 private:
  void string(uint32_t& offset, uint32_t& size, std::string_view value)
  {
    const auto [it, inserted] = _strings.try_emplace(std::string{value}, _pack->strings.size());
    if (inserted)
      _pack->strings.append(value);
    offset = it->second;
    size = value.size();
  }

  std::unique_ptr<ClockTreePack> _pack = std::make_unique<ClockTreePack>();
  std::unordered_map<std::string, uint32_t> _strings;
  std::vector<std::string> _diagnostics;
  size_t _timed_nodes = 0;
};

ClockNodeKind bufferKind(std::string_view role, bool output)
{
  if (role == "inverter")
    return output ? ClockNodeKind::kInverterOutput : ClockNodeKind::kInverterInput;
  if (role == "clock_gate")
    return output ? ClockNodeKind::kIcgOutput : ClockNodeKind::kIcgInput;
  return output ? ClockNodeKind::kBufferOutput : ClockNodeKind::kBufferInput;
}

ClockNodeKind nodeKind(std::string_view kind, std::string_view role, bool port)
{
  if (kind == "source" || kind == "root_port" || kind == "internal_root") {
    return port ? ClockNodeKind::kRootPort : ClockNodeKind::kInternalRoot;
  }
  if (kind == "sink")
    return ClockNodeKind::kSink;
  if (kind == "macro_boundary")
    return ClockNodeKind::kMacroBoundary;
  if (kind == "icg_input" || kind == "icg_output")
    return bufferKind("clock_gate", kind == "icg_output");
  if (kind == "inverter_input" || kind == "inverter_output")
    return bufferKind("inverter", kind == "inverter_output");
  if (kind == "buffer_input" || kind == "buffer_output")
    return bufferKind(role, kind == "buffer_output");
  return ClockNodeKind::kOtherBoundary;
}

uint64_t nodeKey(const icts::CTSClockGraphNode& node)
{
  return node.id;
}
const std::string& nodeKey(const ista::ClockTreeNodeData& node)
{
  return node.name;
}

auto timingValues(const icts::CTSClockGraphTimingState& state)
{
  return std::pair{state.arrival_valid ? std::optional{state.arrival_ns} : std::nullopt,
                   state.slew_valid ? std::optional{state.slew_ns} : std::nullopt};
}

auto timingValues(const ista::ClockTreeTimingStateData& state)
{
  return std::pair{state.arrival_ns, state.slew_ns};
}

bool hasPredecessor(const icts::CTSClockGraphTimingState& state)
{
  return state.predecessor != UINT64_MAX;
}
bool hasPredecessor(const ista::ClockTreeTimingStateData& state)
{
  return !state.predecessor.empty();
}

template <typename Network>
void writeGraphClock(PackWriter& writer, const Network& clock, std::vector<std::string> diagnostics, bool use_graph_positions)
{
  writer.startClock(clock.name);
  using Key = typename std::decay_t<decltype(clock.roots)>::value_type;
  std::unordered_map<Key, uint32_t> nodes;
  nodes.reserve(clock.nodes.size());
  for (const auto& node : clock.nodes) {
    const auto position = use_graph_positions && node.position_valid ? std::optional{Point{node.x_dbu, node.y_dbu}} : std::nullopt;
    const auto kind = nodeKind(node.kind, node.cell_role, node.instance_name.empty());
    const auto id = writer.node(kind, node.instance_name, node.pin_name, node.master, node.sink, position);
    if (!nodes.emplace(nodeKey(node), id).second)
      throw std::invalid_argument("duplicate node in clock " + clock.name);
  }
  for (const auto& root : clock.roots) {
    if (const auto found = nodes.find(root); found != nodes.end()) {
      writer.root(found->second);
    } else {
      diagnostics.emplace_back("clock root references an unknown node");
    }
  }
  for (const auto& edge : clock.edges) {
    const auto from = nodes.find(edge.from);
    const auto to = nodes.find(edge.to);
    if (from == nodes.end() || to == nodes.end()) {
      diagnostics.emplace_back("clock edge references an unknown node");
      continue;
    }
    writer.edge(from->second, to->second, edge.cell_arc, edge.negative_unate, edge.net_name, edge.cell_master);
  }
  for (const auto& node : clock.nodes) {
    const auto id = nodes.at(nodeKey(node));
    for (const auto& state : node.timing_states) {
      std::optional<uint32_t> predecessor;
      if (hasPredecessor(state)) {
        const auto found = nodes.find(state.predecessor);
        if (found != nodes.end() && found->second != id) {
          predecessor = found->second;
        } else {
          diagnostics.emplace_back("invalid timing predecessor for " + node.name);
        }
      }
      const auto [arrival, slew] = timingValues(state);
      writer.timing(id, state.analysis, state.source_edge, state.local_edge, arrival, slew, predecessor);
    }
  }
  writer.clockDiagnostics(clock.name, diagnostics);
}

struct TopologyPin
{
  std::string_view instance;
  std::string_view pin;
  std::string_view master;
  bool input;
  bool output;
  bool port;
  bool clock_input = false;
};

struct TopologyEdge
{
  uint32_t from;
  uint32_t to;
  std::string_view net;
  bool cell = false;
  bool inverting = false;
  uint64_t object = 0;
};

class UnionFind
{
 public:
  explicit UnionFind(size_t size) : _parent(size) { std::iota(_parent.begin(), _parent.end(), 0U); }

  uint32_t find(uint32_t id)
  {
    while (_parent[id] != id) {
      _parent[id] = _parent[_parent[id]];
      id = _parent[id];
    }
    return id;
  }

  void unite(uint32_t from, uint32_t to) { _parent[find(to)] = find(from); }

 private:
  std::vector<uint32_t> _parent;
};

std::string_view cellRole(std::string master)
{
  std::transform(master.begin(), master.end(), master.begin(), [](unsigned char ch) { return std::tolower(ch); });
  if (master.find("icg") != std::string::npos || master.find("clock_gate") != std::string::npos
      || master.find("clockgate") != std::string::npos)
    return "clock_gate";
  if (master.find("inv") != std::string::npos)
    return "inverter";
  return "buffer";
}

}  // namespace

eccdb::ClockTreeStage parseClockTreeStage(std::string_view stage)
{
  if (stage == "post_floorplan")
    return ClockTreeStage::kPostFloorplan;
  if (stage == "cts")
    return ClockTreeStage::kCts;
  if (stage == "filler")
    return ClockTreeStage::kFiller;
  throw std::invalid_argument("unknown clock tree stage: " + std::string{stage});
}

std::unique_ptr<eccdb::ClockTreePack> buildTopologyClockTreePack(const DatabaseContext& context, ClockTreeStage stage)
{
  PackWriter writer(context, {.stage = stage, .source = ClockTreeAnalysisSource::kNone});
  const auto& physical = writer.physical;
  std::vector<TopologyPin> pins;
  std::vector<TopologyEdge> edges;
  std::map<std::string_view, std::vector<uint32_t>> instances;
  physical.forEachRegularNet([&](DesignNetId id, const DesignNet& net) {
    if (net.use != DesignSignalUse::kClock)
      return;
    const auto first = static_cast<uint32_t>(pins.size());
    std::optional<uint32_t> driver;
    std::optional<uint32_t> port;
    physical.forEachNetPin(
        id, {.instance_pin =
                 [&](DesignInstanceTermId, const DesignInstanceTerm&, const DesignInstance& inst, const LibraryMasterTerm& term) {
                   using enum LibraryMasterTermDirection;
                   const auto index = static_cast<uint32_t>(pins.size());
                   const bool output = term.direction == kOutput || term.direction == kOutputTriState || term.direction == kInOut;
                   if (output && !driver)
                     driver = index;
                   instances[inst.name].push_back(index);
                   pins.push_back({inst.name, term.name, physical.master(inst.master).name,
                                   term.direction == kInput || term.direction == kInOut, output, false,
                                   term.use == LibraryMasterTermUse::kClock});
                 },
             .io_pin =
                 [&](DesignBlockTermId, const DesignBlockTerm& pin) {
                   const bool input = pin.direction == DesignBlockTermDirection::kInput || pin.direction == DesignBlockTermDirection::kInOut;
                   if (!port || (input && !pins[*port].input))
                     port = pins.size();
                   pins.push_back({{}, pin.name, {}, input, false, true});
                 }});
    const auto source = driver.value_or(port.value_or(first));
    for (uint32_t index = first; index < pins.size(); ++index) {
      if (index != source)
        edges.push_back({source, index, net.name, false, false, static_cast<uint64_t>(id.packed())});
    }
  });

  std::vector<bool> propagates(pins.size());
  for (const auto& [instance, indices] : instances) {
    const auto role = cellRole(std::string{pins[indices.front()].master});
    for (const auto input : indices) {
      if (!pins[input].input)
        continue;
      for (const auto output : indices) {
        if (input == output || !pins[output].output)
          continue;
        edges.push_back({input, output, {}, true, role == "inverter", static_cast<uint64_t>(physical.design().netlistStorage().findInstance(instance).packed())});
        propagates[input] = true;
      }
    }
  }

  UnionFind components(pins.size());
  std::vector<bool> incoming(pins.size());
  for (const auto& edge : edges) {
    components.unite(edge.from, edge.to);
    incoming[edge.to] = true;
  }
  struct Component
  {
    std::vector<uint32_t> pins;
    std::vector<const TopologyEdge*> edges;
  };
  std::map<uint32_t, Component> groups;
  for (uint32_t index = 0; index < pins.size(); ++index)
    groups[components.find(index)].pins.push_back(index);
  for (const auto& edge : edges)
    groups.at(components.find(edge.from)).edges.push_back(&edge);

  std::vector<uint32_t> global(pins.size());
  for (auto& [group, component] : groups) {
    const auto root = [&](uint32_t id) { return (pins[id].port && pins[id].input) || !incoming[id]; };
    std::sort(component.pins.begin(), component.pins.end(), [&](uint32_t lhs, uint32_t rhs) {
      return std::tuple{!root(lhs), pins[lhs].instance, pins[lhs].pin} < std::tuple{!root(rhs), pins[rhs].instance, pins[rhs].pin};
    });
    const auto& first = pins[component.pins.front()];
    writer.startClock(first.port ? std::string{first.pin} : std::string{first.instance} + "/" + std::string{first.pin});
    for (const auto id : component.pins) {
      const auto& pin = pins[id];
      const bool is_root = root(id) || (id == component.pins.front() && writer.clock().root_node_count == 0);
      const bool sink = pin.clock_input && !pin.output && !propagates[id];
      auto kind = pin.port ? ClockNodeKind::kOtherBoundary : bufferKind(cellRole(std::string{pin.master}), pin.output);
      if (is_root)
        kind = pin.port && pin.input ? ClockNodeKind::kRootPort : ClockNodeKind::kInternalRoot;
      else if (sink)
        kind = ClockNodeKind::kSink;
      global[id] = writer.node(kind, pin.instance, pin.pin, pin.master, sink);
      if (is_root)
        writer.root(global[id]);
    }
    for (const auto* edge : component.edges) {
      writer.edge(global[edge->from], global[edge->to], edge->cell, edge->inverting, edge->net,
                  edge->cell ? pins[edge->from].master : std::string_view{}, edge->object);
    }
  }
  return writer.finish();
}

std::unique_ptr<eccdb::ClockTreePack> buildCtsClockTreePack(const DatabaseContext& context, const icts::CTSClockGraph& graph)
{
  PackWriter writer(context, {.stage = ClockTreeStage::kCts,
                              .source = ClockTreeAnalysisSource::kCtsFastSta,
                              .diagnostics = {"Committed CTS FastSTA clock graph"}});
  for (const auto& clock : graph.clocks)
    writeGraphClock(writer, clock, {clock.diagnostic}, true);
  return writer.finish();
}

std::unique_ptr<eccdb::ClockTreePack> buildStaClockTreePack(const DatabaseContext& context, const ista::ClockTreeGraphData& graph,
                                                            const ClockTreeMetadata& metadata)
{
  auto combined = metadata;
  combined.diagnostics.insert(combined.diagnostics.end(), graph.diagnostics.begin(), graph.diagnostics.end());
  PackWriter writer(context, combined);
  std::unordered_map<std::string_view, uint32_t> ids;
  for (const auto& clock : graph.clocks) {
    writeGraphClock(writer, clock, clock.diagnostics, false);
    ids.emplace(clock.name, writer.clock().clock_id);
    writer.clock().source_edge = transition(clock.source_edge);
  }
  for (uint32_t id = 0; id < graph.clocks.size(); ++id) {
    const auto& master = graph.clocks[id].master_clock_name;
    if (const auto found = ids.find(master); !master.empty() && found != ids.end()) {
      writer.clock(id).master_clock_id = found->second;
    }
  }
  return writer.finish();
}

}  // namespace ecc::scripting
