// SPDX-License-Identifier: MulanPSL-2.0

#include "CtsClockTraceEccdb.h"

#include <algorithm>
#include <deque>
#include <memory>
#include <unordered_map>
#include <unordered_set>

#include "Lib.hh"
#include "LibParserCpp.hh"
#include "TimingConstraints.hh"
#include "service/geometry/PhysicalDesignService.h"
#include "storage/design/DesignStore.h"

namespace eccdb::adapter::icts {
namespace {

using namespace ::icts;
using Step = ClockTracePropagationStep;
using Kind = ClockTracePropagationKind;
using CaseValues = std::unordered_map<std::string, SdcCaseValue>;

struct Visit
{
  DesignNetId net;
  std::string path;
  std::vector<Step> steps;
};

class ClockTracer
{
 public:
  ClockTracer(const PhysicalDesignService& physical, const SdcLibertyCellLookup& lookup)
      : _physical(physical), _netlist(physical.design().netlistStorage()), _lookup(lookup)
  {
  }

  auto run(const SdcClockData& data) -> ClockTraceBuild;

 private:
  auto resolve(const SdcObjectRef& ref) const -> DesignNetId;
  auto caseValue(const DesignInstance& inst, const LibraryMasterTerm& master, DesignInstanceTermId id) const
      -> std::optional<SdcCaseValue>;
  auto cell(const DesignInstance& instance) const -> idb::LibCell*
  {
    return _lookup ? _lookup(_physical.master(instance.master).name) : nullptr;
  }
  auto transitions(DesignNetId net, DesignInstanceId instance, const DesignInstance& inst,
                   const LibraryMasterTerm& input, idb::LibCell& lib, bool primary) const -> std::vector<Step>;
  auto hasClockSinks(DesignNetId net) const -> bool;
  void trace(const SdcClockDecl& declaration, DesignNetId root);

  const PhysicalDesignService& _physical;
  const DesignNetlistStorage& _netlist;
  const SdcLibertyCellLookup& _lookup;
  CaseValues _pin_cases;
  std::unordered_map<uint64_t, SdcCaseValue> _net_cases;
  std::unordered_map<uint64_t, std::string> _generated;
  std::unordered_map<uint64_t, std::string> _owners;
  ClockTraceBuild _build;
};

auto clockInput(idb::LibCell* lib, const LibraryMasterTerm& term) -> bool
{
  auto* port = lib ? lib->get_cell_port_or_port_bus(term.name.c_str()) : nullptr;
  return term.use == LibraryMasterTermUse::kClock || (port && (port->isClock() || port->get_clock_gate_clock_pin()));
}

auto isCombinational(idb::LibArc& arc) -> bool
{
  using enum idb::LibArc::TimingType;
  const auto type = arc.get_timing_type();
  return !arc.isDisableArc() && (type == kDefault || type == kComb || type == kCombRise || type == kCombFall);
}

using Expr = std::unique_ptr<LibertyExpr, decltype(&liberty_free_expr)>;

auto evaluate(LibertyExpr& expr, const auto& value) -> std::optional<bool>
{
  if (expr.port_name) return value(expr.port_name);
  if (expr.op == kOne) return true;
  if (expr.op == kZero) return false;
  const Expr left(liberty_get_expr_left(&expr), liberty_free_expr);
  const Expr right(liberty_get_expr_right(&expr), liberty_free_expr);
  const auto a = left ? evaluate(*left, value) : std::nullopt;
  const auto b = right ? evaluate(*right, value) : std::nullopt;
  switch (expr.op) {
    case kNot: return a ? std::optional{!*a} : std::nullopt;
    case kOr:
    case kPlus:
      if (a == true || b == true) return true;
      return a && b ? std::optional{false} : std::nullopt;
    case kAnd:
    case kMult:
      if (a == false || b == false) return false;
      return a && b ? std::optional{true} : std::nullopt;
    case kXor:
      if (a.has_value() && b.has_value()) return a.value_or(false) != b.value_or(false);
      return std::nullopt;
    default: return a;
  }
}

auto ClockTracer::resolve(const SdcObjectRef& ref) const -> DesignNetId
{
  using enum SdcObjectKind;
  if (ref.kind == kNet || ref.kind == kUnknown) {
    if (const auto net = _netlist.findRegularNet(ref.name)) return net;
  }
  if (ref.kind == kPin || ref.kind == kUnknown) {
    const auto separator = ref.name.find_last_of("/:");
    if (separator != std::string::npos) {
      if (const auto inst = _netlist.findInstance(ref.name.substr(0, separator))) {
        if (const auto pin = _netlist.findInstanceTerm(inst, ref.name.substr(separator + 1))) {
          return _netlist.instanceTerm(pin).net;
        }
      }
    }
  }
  if (ref.kind == kPort || ref.kind == kPin || ref.kind == kUnknown) {
    if (const auto pin = _netlist.findBlockTerm(ref.name)) return _netlist.blockTerm(pin).net;
    if (ref.kind == kPort) return _netlist.findRegularNet(ref.name);
  }
  return {};
}

auto ClockTracer::caseValue(const DesignInstance& inst, const LibraryMasterTerm& master, DesignInstanceTermId id) const
    -> std::optional<SdcCaseValue>
{
  for (const auto& name : {inst.name + "/" + master.name, inst.name + ":" + master.name, master.name}) {
    if (const auto entry = _pin_cases.find(name); entry != _pin_cases.end()) return entry->second;
  }
  const auto regular = _netlist.instanceTerm(id).net;
  if (regular) {
    if (const auto entry = _net_cases.find(regular.packed()); entry != _net_cases.end()) return entry->second;
  }
  const auto supply = regular ? regular : _netlist.specialNetForInstanceTerm(id);
  if (supply) {
    const auto use = _netlist.net(supply).use;
    if (use == DesignSignalUse::kPower) return SdcCaseValue::kOne;
    if (use == DesignSignalUse::kGround) return SdcCaseValue::kZero;
  }
  return std::nullopt;
}

auto ClockTracer::hasClockSinks(DesignNetId seed) const -> bool
{
  std::vector<DesignNetId> pending{seed};
  std::unordered_set<uint64_t> seen;
  while (!pending.empty()) {
    const auto net = pending.back();
    pending.pop_back();
    if (!seen.insert(net.packed()).second) continue;
    if (_generated.contains(net.packed()) || _netlist.net(net).use == DesignSignalUse::kClock) return true;
    bool sink = false;
    _physical.forEachNetPin(net, {.instance_pin = [&](auto, const auto& pin, const auto& inst, const auto& term) {
      auto* lib = cell(inst);
      if (clockInput(lib, term)) sink = true;
      if (!lib || (!lib->isBuffer() && !lib->isInverter())) return;
      idb::LibPort* input = nullptr;
      idb::LibPort* output = nullptr;
      lib->bufferPorts(input, output);
      if (input && output && term.name == input->get_port_name()) {
        if (const auto id = _netlist.findInstanceTerm(pin.instance, output->get_port_name())) {
          if (const auto next = _netlist.instanceTerm(id).net) pending.push_back(next);
        }
      }
    }});
    if (sink) return true;
  }
  return false;
}

auto ClockTracer::transitions(DesignNetId net, DesignInstanceId instance, const DesignInstance& inst,
                              const LibraryMasterTerm& input, idb::LibCell& lib, bool primary) const -> std::vector<Step>
{
  using enum LibraryMasterTermDirection;
  if ((input.direction != kInput && input.direction != kInOut)
      || (lib.isSequentialCell() && !lib.isICG())) {
    return {};
  }

  const auto& master = _physical.master(inst.master);
  const bool pad = master.type >= LibraryCellMasterType::kPad && master.type <= LibraryCellMasterType::kPadAreaIo;
  idb::LibPort* buffer_input = nullptr;
  idb::LibPort* buffer_output = nullptr;
  const bool buffer = lib.isBuffer();
  const bool inverter = lib.isInverter();
  if (buffer || inverter) lib.bufferPorts(buffer_input, buffer_output);
  const auto kind = lib.isICG() ? Kind::kClockGate : buffer ? Kind::kBuffer : inverter ? Kind::kInverter
                                      : pad ? Kind::kIoPad : Kind::kClockMux;
  if (kind == Kind::kClockGate && !clockInput(&lib, input)) return {};

  CaseValues cases;
  bool other_inputs_constrained = true;
  for (const auto id : _netlist.instanceTerms(instance)) {
    const auto& other = _netlist.instanceTerm(id);
    const auto& term = _physical.masterTerm(other.master_term);
    if (term.name == input.name || (term.direction != kInput && term.direction != kInOut)) continue;
    if (const auto value = caseValue(inst, term, id)) cases.emplace(term.name, *value);
    else if (term.use != LibraryMasterTermUse::kPower && term.use != LibraryMasterTermUse::kGround) other_inputs_constrained = false;
  }
  if (kind == Kind::kClockMux && !primary && !other_inputs_constrained) return {};
  const auto value = [&](const char* port) -> std::optional<bool> {
    const auto found = cases.find(port);
    if (found == cases.end()) return std::nullopt;
    if (found->second == SdcCaseValue::kZero) return false;
    if (found->second == SdcCaseValue::kOne) return true;
    return std::nullopt;
  };

  std::vector<Step> result;
  for (const auto id : _netlist.instanceTerms(instance)) {
    const auto& output = _netlist.instanceTerm(id);
    const auto& term = _physical.masterTerm(output.master_term);
    if (!output.net || output.net == net || (term.direction != kOutput && term.direction != kOutputTriState)
        || caseValue(inst, term, id)) continue;
    if (buffer || inverter) {
      if (!buffer_input || !buffer_output || input.name != buffer_input->get_port_name() || term.name != buffer_output->get_port_name()) continue;
    } else {
      if (kind == Kind::kClockMux && !hasClockSinks(output.net)) continue;
      const auto sets = lib.findLibertyArcSet(term.name.c_str());
      const auto active = [&](const auto& edge) {
        if (!edge || !isCombinational(*edge)) return false;
        if (cases.empty() || edge->get_when().empty()) return true;
        const Expr condition(liberty_convert_expr(liberty_parse_expr(edge->get_when().c_str())), liberty_free_expr);
        return !condition || evaluate(*condition, value) != false;
      };
      bool found = false;
      bool ambiguous = false;
      for (auto* set : sets) {
        for (const auto& edge : set->get_arcs()) {
          if (!active(edge)) continue;
          if (input.name == edge->get_src_port()) {
            found = true;
            ambiguous |= kind == Kind::kClockGate && !edge->isUnateArc();
          } else if (kind == Kind::kClockGate) {
            auto* source = lib.get_cell_port_or_port_bus(edge->get_src_port());
            ambiguous |= source && (source->isClock() || source->get_clock_gate_clock_pin());
          }
        }
      }
      if (!found || ambiguous) continue;
      if (kind == Kind::kClockMux && !cases.empty()) {
        auto* port = lib.get_cell_port_or_port_bus(term.name.c_str());
        if (auto* expr = port ? port->get_func_expr() : nullptr) {
          const auto low = evaluate(*expr, [&](const char* name) { return input.name == name ? std::optional{false} : value(name); });
          const auto high = evaluate(*expr, [&](const char* name) { return input.name == name ? std::optional{true} : value(name); });
          if (low && high && low == high) continue;
        }
      }
    }
    result.push_back({.inst_name = inst.name, .input_pin_name = input.name, .output_pin_name = term.name,
                      .input_net_name = _netlist.net(net).name, .output_net_name = _netlist.net(output.net).name,
                      .kind = kind, .ownership_reason = "sdc_reachable_owned_transition"});
  }
  // CTS models one physical propagation arc per instance.
  if (result.size() != 1) result.clear();
  return result;
}

void ClockTracer::trace(const SdcClockDecl& declaration, DesignNetId root)
{
  const auto& clock = declaration.clock_name;
  const auto& root_name = _netlist.net(root).name;
  const bool primary = declaration.kind == SdcClockDecl::Kind::kPrimary;
  ClockTraceClockTarget target{.clock_name = clock, .clock_net_name = root_name};
  const auto record = [&](std::string net, std::string status, std::string kind, std::string path, std::string reason,
                          std::size_t sequential = 0, std::size_t macros = 0, std::vector<Step> steps = {}) {
    _build.summary.records.push_back({.clock_name = clock, .net_name = std::move(net), .status = std::move(status),
        .target_kind = std::move(kind), .sequential_clock_sinks = sequential, .macro_clock_sinks = macros,
        .trace_path = std::move(path), .reason = std::move(reason), .clock_kind = primary ? "primary" : "generated",
        .master_clock_name = declaration.master_clock_name.empty() ? "n/a" : declaration.master_clock_name,
        .propagation_steps = std::move(steps)});
  };

  std::deque<Visit> pending{{root, root_name, {}}};
  std::unordered_set<uint64_t> visited;
  std::unordered_set<std::string> materialized_nets;
  std::unordered_set<std::string> materialized_steps;
  std::unordered_map<std::string, std::string> propagation_inputs;
  while (!pending.empty()) {
    auto visit = std::move(pending.front());
    pending.pop_front();
    const auto key = visit.net.packed();
    const auto& name = _netlist.net(visit.net).name;
    if (const auto boundary = _generated.find(key); visit.net != root && boundary != _generated.end() && boundary->second != clock) {
      record(name, "trace_stop", "generated_clock_boundary", visit.path, boundary->second);
      continue;
    }
    if (!visit.steps.empty()) {
      const auto& step = visit.steps.back();
      const auto [entry, inserted] = propagation_inputs.emplace(step.inst_name, step.input_pin_name);
      if (!inserted && entry->second != step.input_pin_name) {
        _build.status = ClockTraceBuildStatusCode::kAmbiguousOwnership;
        _build.message = "native_clock_trace_ambiguous_input:" + step.inst_name;
        record(name, "ambiguous", "clock_propagation", visit.path, _build.message);
        continue;
      }
    }
    if (!visited.insert(key).second) continue;
    const auto [owner, inserted] = _owners.emplace(key, clock);
    if (!inserted && owner->second != clock) {
      _build.status = ClockTraceBuildStatusCode::kAmbiguousOwnership;
      _build.message = "native_clock_trace_ambiguous_net:" + name;
      record(name, "ambiguous", "clock_net", visit.path, _build.message);
      continue;
    }

    std::size_t sequential = 0, macros = 0, gates = 0;
    bool io_boundary = false;
    _physical.forEachNetPin(visit.net, {
        .instance_pin = [&](auto pin_id, const auto& pin, const auto& inst, const auto& input) {
          auto* lib = cell(inst);
          const auto type = _physical.master(inst.master).type;
          if (input.direction == LibraryMasterTermDirection::kInput && clockInput(lib, input)) {
            if (lib && lib->isICG()) ++gates;
            else if (type >= LibraryCellMasterType::kBlock && type <= LibraryCellMasterType::kBlockSoft) ++macros;
            else if (!lib || lib->isSequentialCell()) ++sequential;
          }
          if (caseValue(inst, input, pin_id)) {
            record(name, "trace_stop", "case_analysis_boundary", visit.path, inst.name + "/" + input.name);
            return;
          }
          if (!lib) return;
          for (auto step : transitions(visit.net, pin.instance, inst, input, *lib, primary)) {
            const auto next = _netlist.findRegularNet(step.output_net_name);
            if (!next || visited.contains(next.packed())) continue;
            step.clock_name = clock;
            auto path = visit.path + " -> " + step.inst_name + "/" + step.output_pin_name + "->" + step.output_net_name;
            record(step.output_net_name, "trace_through", "clock_propagation", path, step.ownership_reason);
            auto steps = visit.steps;
            steps.push_back(std::move(step));
            pending.push_back({next, std::move(path), std::move(steps)});
          }
        },
        .io_pin = [&](auto, const auto& pin) { io_boundary |= pin.direction == DesignBlockTermDirection::kOutput; }});
    if (io_boundary) record(name, "trace_stop", "io_pin_clock_boundary", visit.path, "non_propagation_clock_boundary");
    if (visit.net == root || sequential || macros || gates) {
      for (const auto& step : visit.steps) {
        if (materialized_nets.insert(step.input_net_name).second) target.terminal_net_names.push_back(step.input_net_name);
        if (materialized_steps.insert(step.inst_name).second) target.propagation_steps.push_back(step);
      }
      if (materialized_nets.insert(name).second) target.terminal_net_names.push_back(name);
      record(name, "accepted", sequential ? "sequential_clock_sink" : macros ? "macro_clock_sink" : gates ? "clock_gate_ck" : "sdc_source",
             visit.path, "sdc_reachable_clock_sink_net", sequential, macros, visit.steps);
    }
  }
  _build.output.clock_targets.push_back(std::move(target));
}

auto ClockTracer::run(const SdcClockData& data) -> ClockTraceBuild
{
  for (const auto& analysis : data.case_analyses) {
    if (analysis.value == SdcCaseValue::kNone) continue;
    for (const auto& ref : analysis.objects) {
      if (ref.kind == SdcObjectKind::kPin || ref.kind == SdcObjectKind::kUnknown) _pin_cases[ref.name] = analysis.value;
      if (ref.kind != SdcObjectKind::kPin) {
        if (const auto net = resolve(ref)) _net_cases[net.packed()] = analysis.value;
      }
    }
  }
  for (const auto& clock : data.clocks) {
    if (clock.kind != SdcClockDecl::Kind::kGenerated || clock.is_virtual) continue;
    for (const auto& ref : clock.targets) {
      if (const auto net = resolve(ref)) _generated.try_emplace(net.packed(), clock.clock_name);
    }
  }
  for (const auto& clock : data.clocks) {
    if (clock.is_virtual || clock.clock_name.empty()) continue;
    std::unordered_set<uint64_t> roots;
    for (const auto& ref : clock.targets) {
      if (const auto net = resolve(ref); net && roots.insert(net.packed()).second) trace(clock, net);
    }
    if (roots.empty()) {
      _build.summary.records.push_back({.clock_name = clock.clock_name, .status = "rejected",
                                        .target_kind = "sdc_source", .reason = "no_resolved_seed_net"});
    }
  }
  if (!_build.ok()) _build.output.clock_targets.clear();
  return std::move(_build);
}

}  // namespace

auto traceNativeClocks(const PhysicalDesignService& physical, const ::icts::SdcClockData& data,
                       const ::icts::SdcLibertyCellLookup& lookup) -> ::icts::ClockTraceBuild
{
  return ClockTracer(physical, lookup).run(data);
}

}  // namespace eccdb::adapter::icts
