// SPDX-License-Identifier: MulanPSL-2.0
#include "BoundaryRegionSynthesis.hh"

#include <deque>
#include <ranges>
#include <unordered_set>

#include "ClockDAG.hh"
#include "Logger.hh"
#include "design/Design.hh"
#include "design/Net.hh"
#include "design/Pin.hh"

namespace icts {
namespace {
auto isTreeStage(ClockPropagationKind kind) -> bool
{
  return kind == ClockPropagationKind::kBuffer || kind == ClockPropagationKind::kInverter;
}

// The naming an inserted distribution region carries. Gates keep the historical `_icg_N`
// form so existing benchmark outputs stay byte-identical; the other boundary stages name
// themselves.
// A stage that belongs to a clock tree itself. Everything else -- a clock gate, an IO pad,
// a clock mux -- is a boundary that starts its own distribution region.
auto regionSuffix(ClockPropagationKind kind, std::size_t index) -> std::string
{
  switch (kind) {
    case ClockPropagationKind::kClockMux:
      return "_mux_" + std::to_string(index);
    case ClockPropagationKind::kIoPad:
      return "_pad_" + std::to_string(index);
    case ClockPropagationKind::kInverter:
      return "_inv_" + std::to_string(index);
    case ClockPropagationKind::kBuffer:
      return "_buf_" + std::to_string(index);
    case ClockPropagationKind::kClockGate:
      break;
  }
  return "_icg_" + std::to_string(index);
}
}  // namespace

auto makeBoundaryRegionPlan(Clock& clock, Design& design, const std::function<bool(const ClockPropagationArc&)>& extra_boundary)
    -> std::optional<BoundaryRegionPlan>
{
  // Every traced stage that is not itself a clock-tree element starts a distribution
  // region downstream of it: a clock gate, an IO pad, or a clock mux. The sinks behind
  // such a stage need their own tree rooted at the stage's output, because that output is
  // a new root of the clock, not an existing tree that already drives them.
  BoundaryRegionPlan plan;
  for (const auto& arc : clock.get_propagation_arcs()) {
    if (arc.kind == ClockPropagationKind::kClockGate || arc.kind == ClockPropagationKind::kIoPad || arc.kind == ClockPropagationKind::kClockMux
        || (extra_boundary && extra_boundary(arc)))
      plan.arcs.push_back(arc);
  }
  plan.no_parent = plan.arcs.size();
  if (plan.arcs.empty())
    return plan;
  if (!design.get_clock_dag().is_valid() && !design.rebuildClockDAG()) {
    CTSLOG.warn(Loc::current(), "Synthesis: cannot order boundary regions: ", design.get_clock_dag().get_status());
    return std::nullopt;
  }
  std::ranges::sort(plan.arcs, {}, [](const ClockPropagationArc& arc) -> const std::string& { return arc.inst->get_name(); });
  std::unordered_map<int, std::size_t> region_index_by_kind;
  for (const auto& stage : plan.arcs) {
    const auto index = region_index_by_kind[static_cast<int>(stage.kind)]++;
    plan.suffixes.emplace(stage.output_pin, regionSuffix(stage.kind, index));
  }
  // The DAG determines dependencies. Independent regions keep their normal
  // alphabetical publication order, including the order of layout exports.
  plan.parent.assign(plan.arcs.size(), plan.no_parent);
  plan.remaining_children.resize(plan.arcs.size());
  std::unordered_map<const Pin*, std::size_t> region_by_output;
  std::unordered_map<const Pin*, std::size_t> nearest_region;
  for (std::size_t index = 0U; index < plan.arcs.size(); ++index) {
    region_by_output.emplace(plan.arcs[index].output_pin, index);
    plan.region_output_pins.insert(plan.arcs[index].output_pin);
    if (const auto* out_net = plan.arcs[index].output_pin == nullptr ? nullptr : plan.arcs[index].output_pin->get_net()) {
      plan.region_output_nets.insert(out_net);
    }
  }
  for (const auto* pin : design.get_clock_dag().topologicalPins(&clock)) {
    const auto* arc = clock.findPropagationArc(pin);
    if (arc == nullptr || arc->output_pin != pin || arc->input_pin == nullptr)
      continue;
    const auto* input_net = arc->input_pin->get_net();
    const auto ancestor = nearest_region.find(input_net == nullptr ? nullptr : input_net->get_driver());
    const auto own_region = region_by_output.find(pin);
    if (own_region != region_by_output.end()) {
      const auto index = own_region->second;
      if (ancestor != nearest_region.end()) {
        plan.parent[index] = ancestor->second;
        ++plan.remaining_children[ancestor->second];
      }
      nearest_region.emplace(pin, index);
    } else if (ancestor != nearest_region.end()) {
      nearest_region.emplace(pin, ancestor->second);
    }
  }
  for (std::size_t index = 0; index < plan.remaining_children.size(); ++index) {
    if (plan.remaining_children[index] == 0U)
      plan.ready.push_back(index);
  }
  return plan;
}

auto collectBoundaryRegion(Clock& owner, Clock& region, const ClockPropagationArc& stage, std::string suffix,
                           const std::unordered_set<const Pin*>* region_output_pins) -> bool
{
  auto* source_net = stage.output_pin == nullptr ? nullptr : stage.output_pin->get_net();
  if (source_net == nullptr) {
    CTSLOG.warn(Loc::current(), "Synthesis: clock stage \"", stage.inst->get_name(), "\" has no output clock net.");
    return false;
  }
  region.set_synthesis_region_suffix(std::move(suffix));
  region.set_clock_period_ns(owner.get_clock_period_ns());
  region.set_clock_period_source(owner.get_clock_period_source());
  region.set_clock_source(stage.output_pin);
  region.set_clock_source_net(source_net);

  std::deque<Net*> pending_nets = {source_net};
  std::unordered_set<Net*> visited_nets;
  std::unordered_set<Pin*> visited_loads;
  std::vector<Pin*> region_loads;
  while (!pending_nets.empty()) {
    auto* net = pending_nets.front();
    pending_nets.pop_front();
    if (net == nullptr || !visited_nets.insert(net).second)
      continue;
    if (net != source_net)
      region.add_net(net);
    for (auto* load : net->get_loads()) {
      const auto* next = owner.findPropagationArc(load);
      if (next != nullptr && next->input_pin == load && next->origin == ClockPropagationOrigin::kSynthesized)
        continue;
      bool crosses_traced_tree_stage
          = next != nullptr && next->input_pin == load && isTreeStage(next->kind) && next->origin == ClockPropagationOrigin::kTracedInput
            && (region_output_pins == nullptr || !region_output_pins->contains(next->output_pin));
      if (crosses_traced_tree_stage && next->kind == ClockPropagationKind::kInverter) {
        const auto* branch = next->output_pin->get_net();
        if (branch != nullptr && branch->get_loads().size() == 1U && branch->get_ignore_loads().empty()) {
          const auto* boundary = owner.findPropagationArc(branch->get_loads().front());
          // Keep the dedicated inverter-to-mux connection. The upstream region
          // distributes to the inverter input along with the direct clock sinks.
          if (boundary != nullptr && boundary->input_pin == branch->get_loads().front() && boundary->mode_selected_mux
              && boundary->origin == ClockPropagationOrigin::kTracedInput)
            crosses_traced_tree_stage = false;
        }
      }
      if (!crosses_traced_tree_stage) {
        // A region distributes up to the next boundary stage; that stage's own region
        // continues from there. Walking through it would re-drive its input net and
        // detach the stage's own propagation arc from the clock's nets. A synthesized
        // stage is not crossed either: a previous build already distributed the sinks
        // behind it, so the region keeps its loads and defers to the built topology.
        if (load != nullptr && visited_loads.insert(load).second)
          region_loads.push_back(load);
        continue;
      }
      if (const auto status = region.addPropagationArc(*next); !status.ok()) {
        CTSLOG.warn(Loc::current(), "Synthesis: region topology is invalid for \"", stage.inst->get_name(), "\": ", status.message, ".");
        return false;
      }
      pending_nets.push_back(next->output_pin->get_net());
    }
  }
  region.set_loads(std::move(region_loads));
  return true;
}
}  // namespace icts
