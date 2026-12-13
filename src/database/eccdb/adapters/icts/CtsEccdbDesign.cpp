// SPDX-License-Identifier: MulanPSL-2.0

#include <algorithm>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <ranges>
#include <unordered_map>
#include <utility>
#include <vector>

#include "CtsClockTraceEccdb.h"
#include "CtsEccdbAdapter.hh"
#include "CtsEccdbEndpointDetail.h"
#include "Logger.hh"
#include "context/DatabaseContext.h"
#include "design/Clock.hh"
#include "design/Design.hh"
#include "design/DesignStore.h"
#include "design/Inst.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "geometry/PhysicalDesignService.h"
#include "liberty/Lib.hh"
#include "library/LibraryStore.h"

namespace eccdb::adapter::icts {

namespace detail {

namespace {

auto isOutputLike(LibraryMasterTermDirection direction) -> bool
{
  return direction == LibraryMasterTermDirection::kOutput || direction == LibraryMasterTermDirection::kOutputTriState;
}

auto averageInstancePinLocation(const PhysicalDesignService& physical, DesignInstanceTermId pin, Point fallback) -> Point
{
  int64_t sum_x = 0;
  int64_t sum_y = 0;
  int64_t count = 0;
  if (physical.isPlaced(physical.design().netlistStorage().instanceTerm(pin).instance)) {
    physical.forEachPlacedInstancePinGeometry(pin, PhysicalGeometryVisitor{.rectangle =
                                                                               [&](const PhysicalLayerRect& shape) {
                                                                                 const auto center = shape.rectangle.center();
                                                                                 sum_x += center.x;
                                                                                 sum_y += center.y;
                                                                                 ++count;
                                                                               },
                                                                           .polygon =
                                                                               [&](const PhysicalLayerPolygon& shape) {
                                                                                 for (const auto point : shape.points) {
                                                                                   sum_x += point.x;
                                                                                   sum_y += point.y;
                                                                                   ++count;
                                                                                 }
                                                                               }});
  }
  if (count == 0) {
    return fallback;
  }
  return Point{static_cast<int32_t>(sum_x / count), static_cast<int32_t>(sum_y / count)};
}

// Match iDB's RECT pin-anchor arithmetic: sum master-local rectangle
// endpoints, divide once, then apply the instance placement transform.
// Keep the original placed-center algorithm above for polygon pins: iDB
// decomposes those into rectangles, which is a separate compatibility case.
// This matches direct RECT inputs; expanded PATH/ITERATE geometry no longer
// carries the LEF item provenance needed to reproduce iDB's ignored items.

}  // namespace

auto resolveDriverIndex(const std::vector<NativeEndpoint>& endpoints) -> std::optional<std::size_t>
{
  std::vector<std::size_t> candidates;
  for (std::size_t index = 0U; index < endpoints.size(); ++index) {
    if (endpoints[index].is_instance && isOutputLike(endpoints[index].instance_direction)) {
      candidates.push_back(index);
    }
  }
  if (candidates.size() == 1U) {
    return candidates.front();
  }
  if (!candidates.empty()) {
    return std::nullopt;
  }
  for (std::size_t index = 0U; index < endpoints.size(); ++index) {
    if (!endpoints[index].is_instance && endpoints[index].block_direction == DesignBlockTermDirection::kInput) {
      candidates.push_back(index);
    }
  }
  if (candidates.size() == 1U) {
    return candidates.front();
  }
  if (!candidates.empty()) {
    return std::nullopt;
  }
  for (std::size_t index = 0U; index < endpoints.size(); ++index) {
    if (!endpoints[index].is_instance && endpoints[index].block_direction == DesignBlockTermDirection::kInOut) {
      candidates.push_back(index);
    }
  }
  if (candidates.empty()) {
    for (std::size_t index = 0U; index < endpoints.size(); ++index) {
      if (endpoints[index].is_instance && endpoints[index].instance_direction == LibraryMasterTermDirection::kInOut) {
        candidates.push_back(index);
      }
    }
  }
  return candidates.size() == 1U ? std::optional<std::size_t>{candidates.front()} : std::nullopt;
}

auto averageInstancePinLocationLikeIdb(const PhysicalDesignService& physical, DesignInstanceTermId pin, Point fallback) -> Point
{
  const auto& instance_term = physical.design().netlistStorage().instanceTerm(pin);
  if (!physical.isPlaced(instance_term.instance)) {
    return fallback;
  }

  int64_t sum_x = 0;
  int64_t sum_y = 0;
  int64_t endpoint_count = 0;
  bool has_polygon = false;
  const PhysicalGeometryVisitor visitor{.rectangle =
                                            [&](const PhysicalLayerRect& shape) {
                                              const auto& rectangle = shape.rectangle;
                                              sum_x += static_cast<int64_t>(rectangle.ll_x) + rectangle.ur_x;
                                              sum_y += static_cast<int64_t>(rectangle.ll_y) + rectangle.ur_y;
                                              endpoint_count += 2;
                                            },
                                        .polygon = [&](const PhysicalLayerPolygon&) { has_polygon = true; }};
  for (const auto master_pin : physical.masterPorts(instance_term.master_term)) {
    physical.forEachMasterPinGeometry(master_pin, visitor);
  }
  if (has_polygon) {
    return averageInstancePinLocation(physical, pin, fallback);
  }
  if (endpoint_count == 0) {
    return fallback;
  }

  const Point master_average{static_cast<int32_t>(sum_x / endpoint_count), static_cast<int32_t>(sum_y / endpoint_count)};
  return physical.placeInstanceMasterPoint(instance_term.instance, master_average);
}

auto averageBlockPinLocation(const PhysicalDesignService& physical, DesignBlockTermId pin, Point fallback) -> Point
{
  int64_t sum_x = 0;
  int64_t sum_y = 0;
  int64_t count = 0;
  physical.forEachIoPinGeometry(pin, PhysicalGeometryVisitor{.rectangle =
                                                                 [&](const PhysicalLayerRect& shape) {
                                                                   const auto center = shape.rectangle.center();
                                                                   sum_x += center.x;
                                                                   sum_y += center.y;
                                                                   ++count;
                                                                 },
                                                             .polygon =
                                                                 [&](const PhysicalLayerPolygon& shape) {
                                                                   for (const auto point : shape.points) {
                                                                     sum_x += point.x;
                                                                     sum_y += point.y;
                                                                     ++count;
                                                                   }
                                                                 }});
  if (count == 0) {
    return fallback;
  }
  return Point{static_cast<int32_t>(sum_x / count), static_cast<int32_t>(sum_y / count)};
}

}  // namespace detail

namespace {

using detail::averageBlockPinLocation;
using detail::averageInstancePinLocationLikeIdb;
using detail::NativeEndpoint;
using detail::resolveDriverIndex;

auto isMacroMaster(LibraryCellMasterType type) -> bool
{
  return type == LibraryCellMasterType::kBlock || type == LibraryCellMasterType::kBlockBlackbox
         || type == LibraryCellMasterType::kBlockSoft;
}

auto toCtsPinType(const LibraryMasterTerm& term) -> ::icts::PinType
{
  if (term.use == LibraryMasterTermUse::kClock) {
    return ::icts::PinType::kClock;
  }
  if (term.direction == LibraryMasterTermDirection::kOutput || term.direction == LibraryMasterTermDirection::kOutputTriState) {
    return ::icts::PinType::kOut;
  }
  if (term.direction == LibraryMasterTermDirection::kInput) {
    return ::icts::PinType::kIn;
  }
  if (term.direction == LibraryMasterTermDirection::kInOut) {
    return ::icts::PinType::kInOut;
  }
  return ::icts::PinType::kOther;
}

auto toCtsPinType(const DesignBlockTerm& term) -> ::icts::PinType
{
  if (term.use == DesignSignalUse::kClock) {
    return ::icts::PinType::kClock;
  }
  if (term.direction == DesignBlockTermDirection::kOutput) {
    return ::icts::PinType::kOut;
  }
  if (term.direction == DesignBlockTermDirection::kInput) {
    return ::icts::PinType::kIn;
  }
  if (term.direction == DesignBlockTermDirection::kInOut) {
    return ::icts::PinType::kInOut;
  }
  return ::icts::PinType::kOther;
}

auto classifyInst(const LibraryCellMaster& master, idb::LibCell* liberty_cell) -> ::icts::InstType
{
  if (isMacroMaster(master.type)) {
    return ::icts::InstType::kMacroBlock;
  }
  if (liberty_cell == nullptr) {
    return ::icts::InstType::kUnknown;
  }
  if (liberty_cell->isICG()) {
    return ::icts::InstType::kClockGate;
  }
  if (liberty_cell->isSequentialCell()) {
    return ::icts::InstType::kFlipFlop;
  }
  if (liberty_cell->isBuffer()) {
    return ::icts::InstType::kBuffer;
  }
  if (liberty_cell->isInverter()) {
    return ::icts::InstType::kInverter;
  }
  return ::icts::InstType::kUnknown;
}

template <typename Id>
auto idKey(Id id) -> uint64_t
{
  return static_cast<uint64_t>(id.packed());
}

auto collectEndpoints(const PhysicalDesignService& physical, DesignNetId net) -> std::vector<NativeEndpoint>
{
  std::vector<NativeEndpoint> endpoints;
  physical.forEachNetPin(
      net, PhysicalNetPinVisitor{
               .instance_pin =
                   [&](DesignInstanceTermId pin, const DesignInstanceTerm&, const DesignInstance& instance, const LibraryMasterTerm& term) {
                     endpoints.push_back(NativeEndpoint{.is_instance = true,
                                                        .instance_term = pin,
                                                        .instance_direction = term.direction,
                                                        .debug_name = instance.name + "/" + term.name});
                   },
               .io_pin =
                   [&](DesignBlockTermId pin, const DesignBlockTerm& term) {
                     endpoints.push_back(NativeEndpoint{
                         .is_instance = false, .block_term = pin, .block_direction = term.direction, .debug_name = term.name});
                   }});
  return endpoints;
}

class NativeDesignMaterializer
{
 public:
  NativeDesignMaterializer(DatabaseContext& context, CtsLibertyCellLookup liberty_cell_lookup, ::icts::Design& design)
      : _context(context), _physical(context), _liberty_cell_lookup(std::move(liberty_cell_lookup)), _design(design)
  {
  }

  auto materialize(const std::vector<::icts::ClockTraceClockTarget>& targets) -> bool
  {
    _design.clearClocks();
    _design.clearTopologyObjects();
    _inst_by_id.clear();
    _pin_by_instance_term.clear();
    _pin_by_block_term.clear();
    _net_by_id.clear();

    for (const auto& target : targets) {
      if (!materializeClock(target)) {
        _design.clearClocks();
        _design.clearTopologyObjects();
        return false;
      }
    }
    return true;
  }

 private:
  auto materializeClock(const ::icts::ClockTraceClockTarget& target) -> bool
  {
    auto* clock = _design.makeClock(target.clock_name, target.clock_net_name);
    if (!clock)
      return false;
    auto* root = materializeNet(target.clock_net_name);
    if (!root)
      return false;
    clock->set_clock_source(root->get_driver());
    clock->set_clock_source_net(root);

    std::unordered_set<::icts::Pin*> propagation_inputs;
    for (const auto& step : target.propagation_steps) {
      auto* input = materializeNet(step.input_net_name);
      auto* output = materializeNet(step.output_net_name);
      auto* inst = _design.findInst(step.inst_name);
      if (!input || !output || !inst)
        return false;
      const auto input_pin = std::ranges::find_if(
          input->get_loads(), [&](auto* pin) { return pin->get_inst() == inst && pin->get_name() == step.input_pin_name; });
      auto* output_pin = output->get_driver();
      if (input_pin == input->get_loads().end() || output_pin->get_inst() != inst || output_pin->get_name() != step.output_pin_name) {
        return false;
      }

      using TraceKind = ::icts::ClockTracePropagationKind;
      using PropagationKind = ::icts::ClockPropagationKind;
      auto kind = PropagationKind::kBuffer;
      switch (step.kind) {
        case TraceKind::kBuffer:
          break;
        case TraceKind::kInverter:
          kind = PropagationKind::kInverter;
          break;
        case TraceKind::kClockGate:
          kind = PropagationKind::kClockGate;
          break;
        case TraceKind::kIoPad:
          kind = PropagationKind::kIoPad;
          inst->set_type(::icts::InstType::kIoPad);
          (*input_pin)->set_type(::icts::PinType::kIn);
          break;
        case TraceKind::kClockMux:
          kind = PropagationKind::kClockMux;
          inst->set_type(::icts::InstType::kMux);
          break;
      }
      output_pin->set_type(::icts::PinType::kOut);
      if (input != root)
        clock->add_net(input);
      if (output != root)
        clock->add_net(output);
      const auto status = clock->addPropagationArc({.inst = inst,
                                                    .input_pin = *input_pin,
                                                    .output_pin = output_pin,
                                                    .kind = kind,
                                                    .origin = ::icts::ClockPropagationOrigin::kTracedInput,
                                                    .path_buffer_weight = kind == PropagationKind::kClockGate ? 0 : 1});
      if (!status.ok()) {
        ::icts::Logger::getInst().warn(::icts::Loc::current(), "CTS native input: ", status.message);
        return false;
      }
      propagation_inputs.insert(*input_pin);
    }

    const auto add_loads = [&](const ::icts::Net& net) {
      for (auto* pin : net.get_loads()) {
        if (!propagation_inputs.contains(pin) || pin->get_inst()->is_clock_gate())
          clock->add_load(pin);
      }
    };
    if (target.terminal_net_names.empty())
      add_loads(*root);
    for (const auto& name : target.terminal_net_names) {
      auto* net = materializeNet(name);
      if (!net)
        return false;
      if (net != root)
        clock->add_net(net);
      add_loads(*net);
    }
    return true;
  }

  auto materializeNet(const std::string& name) -> ::icts::Net*
  {
    const auto net_id = _physical.design().netlistStorage().findRegularNet(name);
    if (!net_id)
      return nullptr;
    if (const auto iter = _net_by_id.find(idKey(net_id)); iter != _net_by_id.end())
      return iter->second;
    auto* net = ensureNet(net_id);
    if (!net)
      return nullptr;

    const auto endpoints = collectEndpoints(_physical, net_id);
    const auto driver = resolveDriverIndex(endpoints);
    if (!driver) {
      ::icts::Logger::getInst().warn(::icts::Loc::current(), "CTS native input: clock net \"", name, "\" has no unique driver.");
      return nullptr;
    }

    for (std::size_t index = 0; index < endpoints.size(); ++index) {
      auto* pin = ensurePin(endpoints[index]);
      if (!pin)
        return nullptr;
      pin->set_net(net);
      if (index == *driver) {
        net->set_driver(pin);
      } else if (pin->is_io()) {
        net->add_ignore_load(pin);
      } else {
        if (pin->get_inst()->get_type() == ::icts::InstType::kUnknown) {
          pin->get_inst()->set_type(::icts::InstType::kBoundaryLoad);
        }
        net->add_load(pin);
      }
    }
    return net;
  }

  auto ensureNet(DesignNetId net_id) -> ::icts::Net*
  {
    const auto key = idKey(net_id);
    if (const auto iter = _net_by_id.find(key); iter != _net_by_id.end()) {
      return iter->second;
    }
    const auto& net_data = _context.design().netlistStorage().net(net_id);
    auto* net = _design.makeNet(net_data.name);
    if (net != nullptr) {
      _net_by_id.emplace(key, net);
    }
    return net;
  }

  auto ensureInst(DesignInstanceId inst_id) -> ::icts::Inst*
  {
    const auto key = idKey(inst_id);
    if (const auto iter = _inst_by_id.find(key); iter != _inst_by_id.end()) {
      return iter->second;
    }
    const auto& netlist = _context.design().netlistStorage();
    const auto& library = *_context.library();
    const auto& instance = netlist.instance(inst_id);
    const auto& master = library.cellMasterStorage().cellMaster(instance.master);
    auto* inst = _design.makeInst(instance.name);
    if (inst == nullptr) {
      return nullptr;
    }
    inst->set_name(instance.name);
    inst->set_cell_master(master.name);
    inst->set_type(classifyInst(master, _liberty_cell_lookup ? _liberty_cell_lookup(master.name) : nullptr));
    inst->set_location(::icts::Point<int>{instance.origin.x, instance.origin.y});
    _inst_by_id.emplace(key, inst);
    return inst;
  }

  auto ensurePin(const NativeEndpoint& endpoint) -> ::icts::Pin*
  {
    if (endpoint.is_instance) {
      const auto key = idKey(endpoint.instance_term);
      if (const auto iter = _pin_by_instance_term.find(key); iter != _pin_by_instance_term.end()) {
        return iter->second;
      }
      const auto& netlist = _context.design().netlistStorage();
      const auto& library = *_context.library();
      const auto& term = netlist.instanceTerm(endpoint.instance_term);
      const auto& instance = netlist.instance(term.instance);
      const auto& master_term = library.masterTermStorage().masterTerm(term.master_term);
      auto* inst = ensureInst(term.instance);
      if (inst == nullptr) {
        return nullptr;
      }
      auto* pin = _design.makePin(master_term.name);
      if (pin == nullptr) {
        return nullptr;
      }
      pin->set_name(master_term.name);
      pin->set_type(toCtsPinType(master_term));
      const auto location = averageInstancePinLocationLikeIdb(_physical, endpoint.instance_term, instance.origin);
      pin->set_location(::icts::Point<int>{location.x, location.y});
      pin->set_inst(inst);
      pin->set_io(false);
      if (!_design.indexPin(pin)) {
        return nullptr;
      }
      inst->add_pin(pin);
      _pin_by_instance_term.emplace(key, pin);
      return pin;
    }

    const auto key = idKey(endpoint.block_term);
    if (const auto iter = _pin_by_block_term.find(key); iter != _pin_by_block_term.end()) {
      return iter->second;
    }
    const auto& term = _context.design().netlistStorage().blockTerm(endpoint.block_term);
    auto* pin = _design.makePin(term.name);
    if (pin == nullptr) {
      return nullptr;
    }
    pin->set_name(term.name);
    pin->set_type(toCtsPinType(term));
    const auto location = averageBlockPinLocation(_physical, endpoint.block_term, Point{});
    pin->set_location(::icts::Point<int>{location.x, location.y});
    pin->set_inst(nullptr);
    pin->set_io(true);
    if (!_design.indexPin(pin)) {
      return nullptr;
    }
    _pin_by_block_term.emplace(key, pin);
    return pin;
  }

  DatabaseContext& _context;
  PhysicalDesignService _physical;
  CtsLibertyCellLookup _liberty_cell_lookup;
  ::icts::Design& _design;
  std::unordered_map<uint64_t, ::icts::Inst*> _inst_by_id;
  std::unordered_map<uint64_t, ::icts::Pin*> _pin_by_instance_term;
  std::unordered_map<uint64_t, ::icts::Pin*> _pin_by_block_term;
  std::unordered_map<uint64_t, ::icts::Net*> _net_by_id;
};

}  // namespace

::icts::ClockTraceBuild CtsEccdbAdapter::traceSdcClocks(const ::icts::SdcClockTraceInput& input) const
{
  if (!isDesignReady() || input.clock_data == nullptr) {
    return {.status = ::icts::ClockTraceBuildStatusCode::kAmbiguousOwnership,
            .message = "native_clock_trace_requires_eccdb_context_and_sdc_data"};
  }
  return traceNativeClocks(PhysicalDesignService{*_context}, *input.clock_data, _liberty_cell_lookup);
}

bool CtsEccdbAdapter::readTraceClockTargets(::icts::Design& design, const std::vector<::icts::ClockTraceClockTarget>& clock_targets)
{
  if (!isDesignReady()) {
    return false;
  }
  try {
    NativeDesignMaterializer materializer{*_context, _liberty_cell_lookup, design};
    return materializer.materialize(clock_targets);
  } catch (const std::exception& error) {
    design.clearClocks();
    design.clearTopologyObjects();
    ::icts::Logger::getInst().warn(::icts::Loc::current(),
                                   "CTS native input failed while materializing EccDB clock objects: ", error.what());
    return false;
  }
}

}  // namespace eccdb::adapter::icts
