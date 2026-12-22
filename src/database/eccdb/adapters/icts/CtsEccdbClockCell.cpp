// SPDX-License-Identifier: MulanPSL-2.0

#include "CtsEccdbClockCell.h"

#include <memory>
#include <utility>

#include "LibParserCpp.hh"
#include "design/DesignStore.h"
#include "liberty/Lib.hh"

namespace eccdb::adapter::icts::detail {
namespace {

using ::icts::InstType;
using Direction = LibraryMasterTermDirection;

auto isMacro(LibraryCellMasterType type) -> bool
{
  return type == LibraryCellMasterType::kBlock || type == LibraryCellMasterType::kBlockBlackbox
         || type == LibraryCellMasterType::kBlockSoft;
}

auto inputLike(Direction direction) -> bool
{
  return direction == Direction::kInput || direction == Direction::kInOut;
}

auto outputLike(Direction direction) -> bool
{
  return direction == Direction::kOutput || direction == Direction::kOutputTriState || direction == Direction::kInOut;
}

// Child nodes are owned handles, while the root belongs to the Liberty port.
auto expressionUses(LibertyExpr* expression, const std::string& input) -> bool
{
  if (!expression || input.empty()) return false;
  using Child = std::unique_ptr<LibertyExpr, decltype(&liberty_free_expr)>;
  std::vector<Child> pending;
  const auto visit = [&](LibertyExpr* node) {
    if (node->port_name && input == node->port_name) return true;
    Child left(liberty_get_expr_left(node), liberty_free_expr);
    Child right(liberty_get_expr_right(node), liberty_free_expr);
    if (left) pending.push_back(std::move(left));
    if (right) pending.push_back(std::move(right));
    return false;
  };
  if (visit(expression)) return true;
  while (!pending.empty()) {
    auto node = std::move(pending.back());
    pending.pop_back();
    if (visit(node.get())) return true;
  }
  return false;
}

auto anyArc(eccdb::LibCell& cell, const auto& matches) -> bool
{
  for (const auto& group : cell.get_cell_arcs()) {
    if (!group) continue;
    for (const auto& arc : group->get_arcs()) {
      if (arc && matches(*arc)) return true;
    }
  }
  return false;
}

auto clockEvidence(eccdb::LibCell& cell, const std::string& pin) -> bool
{
  return anyArc(cell, [&](eccdb::LibArc& arc) {
    if (pin != arc.get_src_port()) return false;
    if (arc.isCheckArc()) return true;
    using Timing = eccdb::LibArc::TimingType;
    auto type = arc.get_timing_type();
    if (type != Timing::kRisingEdge && type != Timing::kFallingEdge) return false;
    auto* output = cell.get_cell_port_or_port_bus(arc.get_snk_port());
    return output && output->isOutput();
  });
}

auto transparentDataArc(eccdb::LibCell& cell, const std::string& clock) -> bool
{
  return anyArc(cell, [&](eccdb::LibArc& arc) {
    using Timing = eccdb::LibArc::TimingType;
    const auto type = arc.get_timing_type();
    if (type != Timing::kComb && type != Timing::kCombRise && type != Timing::kCombFall && type != Timing::kDefault) return false;
    if (clock == arc.get_src_port()) return false;
    auto* input = cell.get_cell_port_or_port_bus(arc.get_src_port());
    auto* output = cell.get_cell_port_or_port_bus(arc.get_snk_port());
    return input && input->isInput() && output && output->isOutput();
  });
}

}  // namespace

ClockCellReader::ClockCellReader(const PhysicalDesignService& physical, const CtsLibertyCellLookup& lookup,
                                 const std::vector<::icts::ClockTraceClockTarget>& targets)
    : _physical(physical), _lookup(lookup)
{
  // Tracing does not change the DEF USE on the caller's database.
  for (const auto& target : targets) {
    _clock_nets.insert(target.clock_net_name);
    _clock_nets.insert(target.terminal_net_names.begin(), target.terminal_net_names.end());
    for (const auto& step : target.propagation_steps) {
      _clock_nets.insert(step.input_net_name);
      _clock_nets.insert(step.output_net_name);
    }
  }
}

auto ClockCellReader::isGateOutput(const DesignInstance& instance, const LibraryMasterTerm& term) const -> bool
{
  auto* cell = _lookup ? _lookup(_physical.master(instance.master).name) : nullptr;
  if (!cell || !cell->isICG()) return false;
  auto* port = cell->get_cell_port_or_port_bus(term.name.c_str());
  return port && port->isOutput();
}

auto ClockCellReader::hasClockSink(DesignNetId net) const -> bool
{
  const auto& store = _physical.design().netlistStorage();
  for (auto id : store.resolvedInstanceTerms(net)) {
    const auto& pin = store.instanceTerm(id);
    const auto& term = _physical.masterTerm(pin.master_term);
    if (!inputLike(term.direction)) continue;
    if (term.use == LibraryMasterTermUse::kClock) return true;
    const auto& master = _physical.master(store.instance(pin.instance).master);
    auto* cell = _lookup ? _lookup(master.name) : nullptr;
    if (!cell) continue;
    auto* port = cell->get_cell_port_or_port_bus(term.name.c_str());
    const bool clock = port && (port->isClock() || port->get_is_clock_pin());
    if ((isMacro(master.type) && clock) || (cell->isSequentialCell() && !cell->isICG() && (clock || clockEvidence(*cell, term.name)))) {
      return true;
    }
  }
  return false;
}

auto ClockCellReader::feedsClockSinks(DesignInstanceId id, eccdb::LibCell& cell, const std::string& input) const -> bool
{
  for (auto pin_id : _physical.instanceTerms(id)) {
    const auto& pin = _physical.instanceTerm(pin_id);
    const auto& term = _physical.masterTerm(pin.master_term);
    if (!pin.net || !outputLike(term.direction)) continue;
    auto* port = cell.get_cell_port_or_port_bus(term.name.c_str());
    if (port && expressionUses(port->get_func_expr(), input) && hasClockSink(pin.net)) return true;
  }
  return false;
}

auto ClockCellReader::classify(DesignInstanceId id) -> InstType
{
  const auto& store = _physical.design().netlistStorage();
  const auto& master = _physical.master(store.instance(id).master);
  if (isMacro(master.type)) return InstType::kMacroBlock;
  if (master.type >= LibraryCellMasterType::kPad && master.type <= LibraryCellMasterType::kPadAreaIo) return InstType::kIoPad;
  auto* cell = _lookup ? _lookup(master.name) : nullptr;
  if (cell && cell->isICG()) return InstType::kClockGate;

  LibraryMasterTermId first;
  bool has_clock_term = false;
  bool has_clock_net = false;
  unsigned inputs = 0;
  for (auto pin_id : store.instanceTerms(id)) {
    const auto& pin = store.instanceTerm(pin_id);
    const auto& term = _physical.masterTerm(pin.master_term);
    has_clock_term |= term.use == LibraryMasterTermUse::kClock;
    if (!pin.net) continue;
    const auto& net = store.net(pin.net);
    if (net.use != DesignSignalUse::kClock && !_clock_nets.contains(net.name)) continue;
    has_clock_net = true;
    if (inputLike(term.direction) && ++inputs == 1) first = pin.master_term;
  }
  if (cell && cell->isSequentialCell()) {
    if (!first) return InstType::kFlipFlop;
    const auto [it, added] = _sequential_types.try_emplace(std::pair{cell, first.packed()}, InstType::kFlipFlop);
    if (added && transparentDataArc(*cell, _physical.masterTerm(first).name)) it->second = InstType::kLatch;
    return it->second;
  }
  if (cell && (cell->isBuffer() || cell->isInverter())) {
    eccdb::LibPort* input = nullptr;
    eccdb::LibPort* output = nullptr;
    cell->bufferPorts(input, output);
    if (input && output && store.findInstanceTerm(id, input->get_port_name()) && store.findInstanceTerm(id, output->get_port_name())) {
      return cell->isBuffer() ? InstType::kBuffer : InstType::kInverter;
    }
  }
  if (inputs > 1) return InstType::kMux;
  if (cell && first && feedsClockSinks(id, *cell, _physical.masterTerm(first).name)) return InstType::kClockLogic;
  if (has_clock_term) return InstType::kFlipFlop;
  return has_clock_net ? InstType::kBoundaryLoad : InstType::kUnknown;
}

}  // namespace eccdb::adapter::icts::detail
