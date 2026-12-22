// SPDX-License-Identifier: MulanPSL-2.0

#include <algorithm>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <unordered_set>
#include <unordered_map>
#include <utility>
#include <vector>

#include "CtsClockTraceEccdb.h"
#include "CtsEccdbAdapter.hh"
#include "CtsEccdbEndpointDetail.h"
#include "CtsEccdbClockCell.h"
#include "Logger.hh"
#include "adapters/common/PolygonRectDecomposer.h"
#include "adapters/common/TimingPinLocation.h"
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
  return candidates.size() == 1U ? std::optional<std::size_t>{candidates.front()} : std::nullopt;
}

auto averageInstancePinLocationLikeIdb(const PhysicalDesignService& physical, DesignInstanceTermId pin, Point fallback) -> Point
{
  const auto& instance_term = physical.design().netlistStorage().instanceTerm(pin);
  if (!physical.isPlaced(instance_term.instance)) {
    return fallback;
  }

  const auto anchor = adapters::timingMasterPinLocation(physical, instance_term.master_term);
  return anchor ? physical.placeInstanceMasterPoint(instance_term.instance, *anchor) : fallback;
}

static auto rectangleVisitor(std::function<void(const PhysicalLayerRect&)> visit) -> PhysicalGeometryVisitor
{
  return {.rectangle = visit, .polygon = [visit](const PhysicalLayerPolygon& shape) {
    for (const auto& rect : decomposePolygonToRectangles(shape.points)) {
      visit(PhysicalLayerRect{.layer = shape.layer, .rectangle = rect});
    }
  }};
}

static void visitPlacedPort(const PhysicalDesignService& physical, DesignBlockTermId port, const PhysicalGeometryVisitor& visitor)
{
  physical.forEachBlockPin(port, [&](DesignBlockPinId pin, const DesignBlockPin& data) {
    if ((data.flags & DesignBlockPinFlag::kHasPlacement) && data.placement_status != DesignPlacementStatus::kUnplaced) {
      physical.forEachBlockPinGeometry(pin, visitor);
    }
  });
}

auto averageBlockPinLocation(const PhysicalDesignService& physical, DesignBlockTermId pin, Point fallback) -> Point
{
  if (const auto anchor = adapters::timingBlockPinLocation(physical, pin)) {
    return *anchor;
  }
  int64_t sum_x = 0;
  int64_t sum_y = 0;
  int64_t count = 0;
  visitPlacedPort(physical, pin, rectangleVisitor([&](const PhysicalLayerRect& shape) {
    const auto center = shape.rectangle.center();
    sum_x += center.x;
    sum_y += center.y;
    ++count;
  }));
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

auto placementStatus(DesignPlacementStatus status) -> ::icts::PlacementStatus
{
  using Status = ::icts::PlacementStatus;
  switch (status) {
    case DesignPlacementStatus::kPlaced: return Status::kPlaced;
    case DesignPlacementStatus::kUnplaced: return Status::kUnplaced;
    case DesignPlacementStatus::kFixed: return Status::kFixed;
    case DesignPlacementStatus::kCover: return Status::kCover;
  }
  return Status::kUnknown;
}

auto overlapsExternalTerminal(const PhysicalDesignService& physical, DesignNetId id) -> bool
{
  const auto& store = physical.design().netlistStorage();
  const auto ports = store.blockTerms(id);
  if (ports.size() != 1) return false;
  const auto pins = store.resolvedInstanceTerms(id);
  if (pins.size() != 1 || !physical.isPlaced(store.instanceTerm(pins.front()).instance)) return false;
  std::vector<PhysicalLayerRect> pads;
  physical.forEachPlacedInstancePinGeometry(pins.front(), detail::rectangleVisitor([&](const PhysicalLayerRect& pad) {
    if (pad.rectangle.hasArea()) pads.push_back(pad);
  }));
  bool found = false;
  detail::visitPlacedPort(physical, ports.front(), detail::rectangleVisitor([&](const PhysicalLayerRect& ext) {
    if (found || !ext.rectangle.hasArea()) return;
    found = std::ranges::any_of(pads, [&](const PhysicalLayerRect& pad) {
      return ext.layer == pad.layer && ext.rectangle.intersects(pad.rectangle);
    });
  }));
  return found;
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

template <typename Id>
auto idKey(Id id) -> uint64_t
{
  return static_cast<uint64_t>(id.packed());
}

auto collectEndpoints(const PhysicalDesignService& physical, DesignNetId net, const detail::ClockCellReader& cells) -> std::vector<NativeEndpoint>
{
  std::vector<NativeEndpoint> endpoints;
  physical.forEachNetPin(
      net, PhysicalNetPinVisitor{
               .instance_pin =
                   [&](DesignInstanceTermId pin, const DesignInstanceTerm&, const DesignInstance& instance, const LibraryMasterTerm& term) {
                     endpoints.push_back(NativeEndpoint{.is_instance = true,
                                                        .instance_term = pin,
                                                        .instance_direction = cells.isGateOutput(instance, term) ? LibraryMasterTermDirection::kOutput : term.direction,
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
  NativeDesignMaterializer(DatabaseContext& context, const CtsLibertyCellLookup& lookup, ::icts::Design& design,
                           const std::vector<::icts::ClockTraceClockTarget>& targets)
      : _context(context), _physical(context), _cells(_physical, lookup, targets), _design(design)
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
    // Intermediate clock nets exclude untraced logic loads. Remember only
    // those physical endpoints, after every clock sharing the net was read.
    ::icts::Design::InputNetBypass bypass;
    ::icts::Design::InputStagePins stages;
    std::unordered_set<const ::icts::Pin*> stage_pins;
    for (const auto* clock : _design.get_clocks()) {
      for (const auto& arc : clock->get_propagation_arcs()) {
        if (arc.kind != ::icts::ClockPropagationKind::kBuffer && arc.kind != ::icts::ClockPropagationKind::kInverter) continue;
        stage_pins.insert(arc.input_pin);
        stage_pins.insert(arc.output_pin);
      }
    }
    const auto& store = _physical.design().netlistStorage();
    for (const auto& [key, net] : _net_by_id) {
      const auto id = store.findRegularNet(net->get_name());
      if (!id || key != idKey(id)) throw std::invalid_argument("clock input net disappeared");
      for (const auto term : store.instanceTerms(id)) {
        const auto found = _pin_by_instance_term.find(idKey(term));
        if (found == _pin_by_instance_term.end()) {
          const auto& pin = store.instanceTerm(term);
          const auto& master = _context.library()->masterTermStorage().masterTerm(pin.master_term);
          if (master.direction != LibraryMasterTermDirection::kInput || _cells.isGateOutput(store.instance(pin.instance), master))
            throw std::invalid_argument("untraced clock driver");
          bypass[net->get_name()].push_back({key, idKey(term), true});
        } else if (stage_pins.contains(found->second)) {
          stages[::icts::Design::getPinFullName(found->second)] = {key, idKey(term), true};
        }
      }
      for (const auto term : store.blockTerms(id)) {
        if (_pin_by_block_term.contains(idKey(term))) continue;
        if (store.blockTerm(term).direction != DesignBlockTermDirection::kOutput)
          throw std::invalid_argument("untraced clock port driver");
        bypass[net->get_name()].push_back({key, idKey(term), false});
      }
    }
    _design.rememberInputObjects(std::move(bypass), std::move(stages));
    return true;
  }

 private:
  auto materializeClock(const ::icts::ClockTraceClockTarget& target) -> bool
  {
    const bool direct = target.terminal_net_names.empty();
    if (direct && !target.propagation_steps.empty()) return false;
    auto* clock = _design.makeClock(target.clock_name, target.clock_net_name);
    if (!clock) return false;
    auto* root = readNet(target.clock_net_name, direct ? NetScope::kTerminal : NetScope::kSource);
    if (!root) return false;
    clock->set_clock_source(root->get_driver());
    clock->set_clock_source_net(root);
    if (direct) {
      clock->set_loads(root->get_loads());
      return true;
    }

    // An intermediate net only exposes the propagation pins proved by the
    // trace. Its other loads are added only when it is also a terminal net.
    std::unordered_set<::icts::Pin*> explicit_inputs;
    std::unordered_set<::icts::Inst*> selected_muxes;
    const auto& store = _physical.design().netlistStorage();
    for (const auto& step : target.propagation_steps) {
      if (!step.clock_name.empty() && step.clock_name != target.clock_name) return false;
      const auto id = store.findInstance(step.inst_name);
      if (!id) return false;
      auto* input_pin = tracedPin(id, step.input_pin_name, step.input_net_name);
      auto* output_pin = tracedPin(id, step.output_pin_name, step.output_net_name);
      if (!input_pin || !output_pin) return false;
      auto* inst = input_pin->get_inst();
      auto* input = input_pin->get_net();
      auto* output = output_pin->get_net();
      if (output->get_driver() && output->get_driver() != output_pin) return false;

      using Trace = ::icts::ClockTracePropagationKind;
      using Kind = ::icts::ClockPropagationKind;
      const bool selected = step.kind == Trace::kModeSelectedMux;
      auto kind = Kind::kBuffer;
      switch (step.kind) {
        case Trace::kBuffer:
          break;
        case Trace::kInverter:
          kind = Kind::kInverter;
          break;
        case Trace::kClockGate:
          kind = Kind::kClockGate;
          break;
        case Trace::kIoPad:
          kind = Kind::kIoPad;
          input_pin->set_type(::icts::PinType::kIn);
          break;
        case Trace::kClockMux:
        case Trace::kModeSelectedMux:
          kind = Kind::kClockMux;
          inst->set_type(::icts::InstType::kMux);
          if (selected) selected_muxes.insert(inst);
          break;
      }
      input->add_load(input_pin);
      output->set_driver(output_pin);
      explicit_inputs.insert(input_pin);
      if (input != root) clock->add_net(input);
      if (output != root) clock->add_net(output);
      const auto status = clock->addPropagationArc({.inst = inst,
                                                    .input_pin = input_pin,
                                                    .output_pin = output_pin,
                                                    .kind = kind,
                                                    .origin = ::icts::ClockPropagationOrigin::kTracedInput,
                                                    .path_buffer_weight = kind == Kind::kClockGate ? 0 : 1,
                                                    .mode_selected_mux = selected});
      if (!status.ok()) {
        ::icts::Logger::getInst().warn(::icts::Loc::current(), "CTS native input: ", status.message);
        return false;
      }
    }

    for (const auto& name : target.terminal_net_names) {
      auto* net = readNet(name, NetScope::kTerminal);
      if (!net) return false;
      if (net != root) clock->add_net(net);
      for (auto* pin : net->get_loads()) {
        auto* inst = pin->get_inst();
        // A mode-disabled mux input still presents a physical load, but the
        // clock tree must not balance it. Gating inputs remain sinks.
        if ((!explicit_inputs.contains(pin) && !selected_muxes.contains(inst)) || inst->is_clock_gate()) {
          clock->add_load(pin);
        }
      }
    }
    return true;
  }

  auto tracedPin(DesignInstanceId id, const std::string& pin_name, const std::string& net_name) -> ::icts::Pin*
  {
    const auto& store = _physical.design().netlistStorage();
    const auto term = store.findInstanceTerm(id, pin_name);
    if (!term) return nullptr;
    const auto net = store.instanceTerm(term).net;
    if (!net || net != store.findRegularNet(net_name)) return nullptr;
    auto* connection = ensureNet(net);
    auto* pin = ensurePin({.is_instance = true, .instance_term = term});
    if (!connection || !pin || (pin->get_net() && pin->get_net() != connection)) return nullptr;
    pin->set_net(connection);
    return pin;
  }

  enum class NetScope { kSource, kTerminal };

  auto readNet(const std::string& name, NetScope scope) -> ::icts::Net*
  {
    const auto id = _physical.design().netlistStorage().findRegularNet(name);
    if (!id) return nullptr;
    auto* net = ensureNet(id);
    if (!net) return nullptr;
    const auto endpoints = collectEndpoints(_physical, id, _cells);
    const auto driver = resolveDriverIndex(endpoints);
    if (!driver) {
      ::icts::Logger::getInst().warn(::icts::Loc::current(), "CTS native input: clock net \"", name, "\" has no unique driver.");
      return nullptr;
    }
    auto* source = ensurePin(endpoints[*driver]);
    if (!source || (net->get_driver() && net->get_driver() != source)) return nullptr;
    source->set_net(net);
    net->set_driver(source);
    auto loads = net->get_loads();
    std::unordered_set<::icts::Pin*> connected(loads.begin(), loads.end());
    connected.reserve(endpoints.size());
    for (std::size_t index = 0; index < endpoints.size(); ++index) {
      if (index == *driver || (scope == NetScope::kSource && endpoints[index].is_instance)) continue;
      auto* pin = ensurePin(endpoints[index]);
      if (!pin) return nullptr;
      pin->set_net(net);
      if (pin->is_io()) {
        net->add_ignore_load(pin);
      } else if (connected.insert(pin).second) {
        loads.push_back(pin);
      }
    }
    net->set_loads(std::move(loads));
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
      net->set_external_pad_terminal_overlap(overlapsExternalTerminal(_physical, net_id));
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
    inst->set_placement_status(placementStatus(instance.placement_status));
    inst->set_type(_cells.classify(inst_id));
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
      pin->set_type(_cells.isGateOutput(instance, master_term) ? ::icts::PinType::kOut : toCtsPinType(master_term));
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
    const auto location = averageBlockPinLocation(_physical, endpoint.block_term, Point{-1, -1});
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
  detail::ClockCellReader _cells;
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
  return traceNativeClocks(PhysicalDesignService{*_context}, *input.clock_data, _liberty_cell_lookup, input.max_fanout, input.workers);
}

bool CtsEccdbAdapter::readTraceClockTargets(::icts::Design& design, const std::vector<::icts::ClockTraceClockTarget>& clock_targets)
{
  if (!isDesignReady()) {
    return false;
  }
  try {
    NativeDesignMaterializer materializer{*_context, _liberty_cell_lookup, design, clock_targets};
    if (!materializer.materialize(clock_targets)) {
      return false;
    }
    return true;
  } catch (const std::exception& error) {
    design.clearClocks();
    design.clearTopologyObjects();
    ::icts::Logger::getInst().warn(::icts::Loc::current(),
                                   "CTS native input failed while materializing EccDB clock objects: ", error.what());
    return false;
  }
}

}  // namespace eccdb::adapter::icts
