// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
// SPDX-License-Identifier: MulanPSL-2.0
#include "ClockGateResizeRestore.hh"

#include <algorithm>
#include <map>
#include <optional>
#include <ranges>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Logger.hh"
#include "config/Config.hh"
#include "design/Clock.hh"
#include "design/Design.hh"
#include "design/Inst.hh"
#include "design/InstEditAuthority.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "io/Wrapper.hh"
#include "routing/legalization/ClockCellPlacement.hh"
#include "synthesis/clustering/ClusterSynthesizer.hh"
#include "synthesis/model/RouteEstimator.hh"
#include "synthesis/model/StageTimingModel.hh"
#include "synthesis/realization/BufferInsertion.hh"
#include "synthesis/realization/ClockLayoutProjection.hh"
#include "synthesis/realization/ClockNetlistOps.hh"
namespace icts {
namespace detail {
auto CountRestoredGateNames(std::span<const ClockGateResizeReceipt> receipts, const std::unordered_set<std::string>& restore_targets) -> std::size_t
{
  std::unordered_set<std::string> restored_gates;
  for (const auto& receipt : receipts) {
    if (restore_targets.contains(receipt.gate)) {
      restored_gates.insert(receipt.gate);
    }
  }
  return restored_gates.size();
}

auto shouldRestoreBufferedBaseline(bool replaces_buffered, bool original_electrically_illegal, bool root_present, std::optional<double> max_cap_pf,
                                   double load_cap_pf) -> bool
{
  return !replaces_buffered || original_electrically_illegal || !root_present || !max_cap_pf || load_cap_pf > *max_cap_pf;
}
}  // namespace detail
auto ClockGateResize::detachSynthesizedSubtree(Design& draft, Clock& owner, Net& root) -> std::map<std::string, std::vector<std::string>>
{
  std::vector<Net*> pending_nets{&root};
  std::unordered_set<Net*> visited_nets;
  std::unordered_set<Net*> obsolete_net_set;
  std::unordered_set<Inst*> obsolete_inst_set;
  std::vector<Net*> obsolete_nets;
  std::vector<Inst*> obsolete_insts;
  while (!pending_nets.empty()) {
    auto* net = pending_nets.back();
    pending_nets.pop_back();
    if (net == nullptr || !visited_nets.insert(net).second)
      continue;
    for (const auto& arc : owner.get_propagation_arcs()) {
      if (arc.origin != ClockPropagationOrigin::kSynthesized || arc.input_pin == nullptr || arc.output_pin == nullptr || arc.input_pin->get_net() != net) {
        continue;
      }
      if (arc.inst != nullptr && obsolete_inst_set.insert(arc.inst).second)
        obsolete_insts.push_back(arc.inst);
      auto* output_net = arc.output_pin->get_net();
      if (output_net != nullptr && obsolete_net_set.insert(output_net).second) {
        obsolete_nets.push_back(output_net);
        pending_nets.push_back(output_net);
      }
    }
  }
  std::map<std::string, std::vector<std::string>> preserved_loads;
  for (auto* net : obsolete_nets) {
    auto& net_loads = preserved_loads[net->get_name()];
    std::vector<Pin*> obsolete_loads;
    for (auto* load : net->get_loads()) {
      if (load != nullptr && obsolete_inst_set.contains(load->get_inst())) {
        obsolete_loads.push_back(load);
      } else if (load != nullptr) {
        net_loads.push_back(Design::getPinFullName(load));
        load->set_net(nullptr);
      }
    }
    net->set_loads(std::move(obsolete_loads));
    std::vector<Pin*> obsolete_ignored_loads;
    for (auto* load : net->get_ignore_loads()) {
      if (load != nullptr && obsolete_inst_set.contains(load->get_inst())) {
        obsolete_ignored_loads.push_back(load);
      } else if (load != nullptr) {
        net_loads.push_back(Design::getPinFullName(load));
        load->set_net(nullptr);
      }
    }
    net->set_ignore_loads(std::move(obsolete_ignored_loads));
  }
  std::ranges::reverse(obsolete_nets);
  for (auto* net : obsolete_nets)
    draft.removeNet(net);
  for (auto* inst : obsolete_insts)
    draft.removeInst(inst);
  return preserved_loads;
}
namespace {
auto makeBaselineObject(ClockBuildResult& recovered, const ClockGateResizeBaseline::Branch& branch, const Point<int>& root_origin) -> Pin*
{
  const auto origin = root_origin + branch.origin;
  auto buffer = topology::CreateBufferInstance(recovered.output, branch.instance, branch.master, branch.input, branch.output, origin);
  buffer.inst->set_master_pin_geometry(branch.orientation);
  buffer.input_pin->set_location(origin + branch.input_offset);
  buffer.output_pin->set_location(origin + branch.output_offset);
  if (branch.inverted) {
    buffer.inst->set_type(InstType::kInverter);
    recovered.output.propagation_arcs.back().kind = ClockPropagationKind::kInverter;
  }
  return buffer.input_pin;
}
auto connectBaselinePins(const ClockGateResizeBaseline::Connection& plan, const std::map<std::string, Pin*>& inputs, Design& draft, Net* root,
                         ClockBuildResult& recovered) -> std::optional<std::string>
{
  const auto connect = [&](const auto& names) -> auto {
    std::vector<Pin*> pins;
    pins.reserve(names.size());
    for (const auto& name : names)
      pins.push_back(inputs.contains(name) ? inputs.at(name) : draft.findPin(name));
    return pins;
  };
  auto pins = connect(plan.roots);
  if (std::ranges::find(pins, nullptr) != pins.end())
    return "baseline roots: " + plan.net;
  topology::ReconnectExistingNet({root, root->get_driver(), pins});
  for (std::size_t i = 0; i < plan.branches.size(); ++i) {
    auto loads = connect(plan.branches[i].loads);
    if (std::ranges::find(loads, nullptr) != loads.end())
      return "baseline loads: " + plan.branches[i].net;
    topology::CreateNet(recovered.output, plan.branches[i].net, recovered.output.propagation_arcs[i].output_pin, loads);
  }
  return std::nullopt;
}
}  // namespace
auto ClockGateResize::restoreBaseline(Design& draft, ClockLayout& projection, const ClockGateResizeBaseline::Connection& plan) -> std::optional<std::string>
{
  auto* root = draft.findNet(plan.net);
  const auto clocks = draft.get_clocks();
  const auto owner = std::ranges::find_if(clocks, [&](const auto* clock) -> auto {
    return clock != nullptr && clock->get_clock_name() == plan.clock && clock->get_clock_net_name() == plan.source;
  });
  if (root == nullptr || root->get_driver() == nullptr || owner == clocks.end())
    return "baseline owner or driver: " + plan.net;
  const auto preserved_loads = detachSynthesizedSubtree(draft, **owner, *root);
  auto& layout_clock = projection.get_clocks().at(static_cast<std::size_t>(owner - clocks.begin()));
  std::erase_if(layout_clock.nets, [&](const auto& net) -> auto { return preserved_loads.contains(net.net_name); });
  ClockBuildResult recovered;
  auto& out = recovered.output;
  out.tree_output.root_net = root;
  std::map<std::string, Pin*> inputs;
  for (const auto& branch : plan.branches) {
    auto* input_pin = makeBaselineObject(recovered, branch, root->get_driver()->get_location());
    inputs.emplace(Design::getPinFullName(input_pin), input_pin);
  }
  if (const auto failure = connectBaselinePins(plan, inputs, draft, root, recovered); failure.has_value())
    return failure;
  ClockLayoutProjection::merge(
      projection, ClockLayoutProjection::makeMergeDomainLayout(**owner, static_cast<std::size_t>(owner - clocks.begin()), SinkDomainKind::kRegular, recovered));
  if (!out.inserted_insts.empty() || !out.inserted_pins.empty() || !out.inserted_nets.empty()) {
    std::vector<ClockPropagationArc> attach_arcs;
    for (const auto& arc : out.propagation_arcs) {
      if (std::ranges::any_of(out.inserted_insts, [&](const auto& inst) -> auto { return inst.get() == arc.inst; }))
        attach_arcs.push_back(arc);
    }
    if (!ClockNetlistOps::attachInsertedObjects({&draft, *owner, &out.inserted_insts, &out.inserted_pins, &out.inserted_nets, &attach_arcs}))
      return "baseline attach: " + plan.net;
  }
  return std::nullopt;
}
using ResizeMasterCache = std::map<std::tuple<std::string, std::string, std::string>, std::vector<std::string>>;
auto collectMember(const Design& design, const Wrapper& wrapper, const ClockPropagationArc& arc, bool gate, std::map<std::string_view, std::size_t>& rejections)
    -> std::optional<PreexistingInstEdit>
{
  const auto* inst = arc.inst;
  const auto action = gate ? InstEditAction::kResizeClockGate : InstEditAction::kResize;
  if (inst == nullptr || arc.input_pin == nullptr || arc.output_pin == nullptr || arc.origin != ClockPropagationOrigin::kTracedInput
      || design.preexisting_clock_edits().inst_edits.contains(inst->get_name()) || inst->get_placement_status() != PlacementStatus::kPlaced
      || inst->is_size_only()
      || !JudgeInstEdit(
              *inst, action,
              {.constraints_unresolved = !design.edit_constraints_resolved(),
               .locked_connection = wrapper.hasPreexistingRoutedInstConnection(inst->get_name()) || wrapper.hasNonPgSpecialNetConnection(inst->get_name())})
              .allowed) {
    ++rejections["edit_authority"];
    return std::nullopt;
  }
  const auto orientation = wrapper.queryInstOrientation(inst->get_name());
  if (!orientation || (inst->get_orientation() && inst->get_orientation() != orientation)) {
    ++rejections["orientation"];
    return std::nullopt;
  }
  PreexistingInstEdit edit{.inst_name = inst->get_name(),
                           .original_master = inst->get_cell_master(),
                           .new_master = inst->get_cell_master(),
                           .original_location = inst->get_location(),
                           .new_location = inst->get_location(),
                           .original_orientation = orientation,
                           .new_orientation = orientation,
                           .resize_input = arc.input_pin->get_name(),
                           .resize_output = arc.output_pin->get_name()};
  if (!wrapper.captureClockResizePinBindings(edit)) {
    ++rejections["pin_bindings"];
    return std::nullopt;
  }
  const auto active_pin = [&](const std::string& port) -> bool {
    const auto found = edit.resize_pin_bindings.find(port);
    return found != edit.resize_pin_bindings.end() && wrapper.countClockNetDrivers(found->second.net) == 1U;
  };
  if (!active_pin(edit.resize_input) || !active_pin(edit.resize_output)
      || std::ranges::any_of(edit.resize_pin_bindings, [&](const auto& entry) -> bool { return design.dont_touch_nets().contains(entry.second.net); })) {
    ++rejections["locked_or_ambiguous_net"];
    return std::nullopt;
  }
  return edit;
}
auto ClockGateResize::prepare(Design& design, Wrapper& wrapper, std::span<const ClockPropagationArc> arcs) -> std::map<std::string, Choices>
{
  std::map<std::string, Choices> choices;
  std::map<std::string_view, std::size_t> rejected;
  ResizeMasterCache cache;
  std::vector<PreexistingInstEdit> preload;
  for (const auto& arc : arcs) {
    if (arc.kind != ClockPropagationKind::kClockGate || (arc.inst == nullptr)) {
      continue;
    }
    auto edit = collectMember(design, wrapper, arc, true, rejected);
    if (!edit || !wrapper.queryIntegratedClockGateControls(edit->original_master, edit->resize_input, edit->resize_output)) {
      continue;
    }
    if (cache.try_emplace({edit->original_master, edit->resize_input, edit->resize_output}).second) {
      preload.push_back(*edit);
    }
    choices.emplace(arc.inst->get_name(), Choices{std::move(*edit), {}});
  }
  if (preload.empty()) {
    return {};
  }
  wrapper.preloadClockResizeMasters(preload);
  std::size_t count = 0;
  for (auto& [key, masters] : cache) {
    const auto& [master, input, output] = key;
    masters = wrapper.queryClockResizeMasters(master, input, output);
    count += masters.size();
  }
  for (auto& [name, choice] : choices) {
    const auto& edit = choice.edit;
    choice.masters = cache.at({edit.original_master, edit.resize_input, edit.resize_output});
  }
  CTSLOG.info(Loc::current(), "Clock gate construction: eligible=", choices.size(), ", families=", cache.size(), ", alternatives=", count);
  return choices;
}
using SourceScore = std::tuple<double, double, double, double>;
using SourceProposal = std::pair<PreexistingInstEdit, clustering::SourceTiming>;
struct SourceCandidateSearch
{
  std::optional<SourceScore> best;
  bool original_direct = false;
  std::optional<PreexistingInstEdit> winner;
  clustering::SourceTiming selected;
  std::vector<SourceProposal> buffered;
  std::map<int, std::optional<std::vector<PreexistingInstEdit>>> poses;
};
struct BufferedSourceEvaluation
{
  std::optional<ClockBuildResult> result;
  std::optional<PreexistingInstEdit> winner;
  clustering::SourceTiming selected;
  ClockGateResizeBaseline::Connection connection;
};
auto searchSourceCandidates(Design& design, Clock& clock, Wrapper& wrapper, ClockPlacementCache& placement, const Config& config, const FastSTA& sta,
                            FastStaContextId context, const ClockGateResize::Choices& choices, const ScopedElectricalLimits& limits,
                            clustering::ClusterSynthInput& input, const RouteEstimator& routing, const PreexistingInstEdit& edit,
                            const WrapperCellMasterGeometry& original, const clustering::SourceTiming& source, std::string_view output_name)
    -> SourceCandidateSearch
{
  SourceCandidateSearch result;
  const auto score = [&](const auto& metrics, double displacement) -> auto {
    const auto& cell = *input.source.liberty;
    const double reference = input.timing ? input.timing->referenceSlew().front() : 0.0;
    const auto excess = std::max(0.0, metrics.source_slew_ns - reference) / input.max_slew_ns;
    const auto cost = cell.area_um2 * (1.0 + excess * excess + metrics.source_cell_delay_max_ns / input.max_slew_ns);
    return SourceScore{cost, displacement, metrics.arrival_max_ns, cell.input_cap_pf};
  };
  if (const auto direct = clustering::ClusterSynthesizer::directClosure(input, routing)) {
    result.best = score(*direct, 0.0);
    result.original_direct = true;
  }
  const auto* drivers = input.timing ? &input.timing->masters() : nullptr;
  for (const auto& master : choices.masters) {
    const auto geometry = wrapper.queryCellMasterGeometry(master);
    const auto oriented = geometry ? geometry->oriented(*edit.original_orientation) : std::nullopt;
    const auto area = wrapper.queryCellAreaUm2(master);
    if (!oriented || !area || (result.best && *area > std::get<0>(*result.best))) {
      continue;
    }
    auto candidate = edit;
    candidate.new_master = master;
    const auto width = geometry->footprint.width_dbu;
    if (width > original.footprint.width_dbu) {
      auto [pose, inserted] = result.poses.try_emplace(width);
      if (inserted) {
        auto plan = PlanClockGateResizePlacement(design, wrapper, std::span(&candidate, 1U), false, placement);
        if (!plan)
          plan = PlanClockGateResizePlacement(design, wrapper, std::span(&candidate, 1U), true, placement);
        if (plan && !plan->empty() && plan->front().new_orientation == edit.original_orientation)
          pose->second = std::move(plan);
      }
      if (!pose->second)
        continue;
      candidate.new_location = pose->second->front().new_location;
    }
    FastStaLibertyCell cell;
    if (!sta.resolveClockArcCell(context, edit.inst_name, master, edit.resize_input, edit.resize_output, cell))
      continue;
    auto& trial = input.source;
    trial.liberty = std::move(cell);
    trial.point = candidate.new_location + oriented->signal_pin_offsets.at(edit.resize_output);
    trial.pin_layers = wrapper.queryPinRoutingLayers(master, edit.resize_output);
    trial.electrical = limits.clockPin({output_name, master, edit.resize_output, false}, wrapper.queryLibertyElectricalPin(master, edit.resize_output),
                                       clock.get_clock_name(), UsableElectricalLimit(config.get_max_buf_tran()), UsableElectricalLimit(config.get_max_cap()),
                                       UsableElectricalLimit(config.get_sdc_max_transition_ns()), UsableElectricalLimit(config.get_sdc_max_cap_pf()));
    trial.cap_limit_pf = trial.electrical.cap_pf.value_or(input.max_cap_pf);
    const auto direct = clustering::ClusterSynthesizer::directClosure(input, routing);
    if (!direct) {
      if (!result.best && input.defer_connections && (drivers != nullptr) && !drivers->empty())
        result.buffered.emplace_back(candidate, trial);
      continue;
    }
    const auto rank = score(*direct, ManhattanDbu(edit.original_location, candidate.new_location));
    if (!result.best || rank < *result.best) {
      result.best = rank;
      result.selected = trial;
      result.winner = std::move(candidate);
    }
  }
  if (!result.selected.liberty)
    result.selected = source;
  return result;
}
auto evaluateBufferedSource(Clock& clock, clustering::ClusterSynthInput& input, const RouteEstimator& routing, const SourceCandidateSearch& candidates,
                            const clustering::SourceTiming& source, clustering::ClusterSynthMetrics* delivered, clustering::DriverAnchorPullStats* pulls)
    -> BufferedSourceEvaluation
{
  BufferedSourceEvaluation evaluation{.winner = candidates.winner, .selected = candidates.selected};
  if (candidates.original_direct || (!evaluation.winner && candidates.buffered.empty()))
    return evaluation;
  if (!source.liberty)
    return evaluation;
  auto trial = input;
  Net preview(input.root_net->get_name());
  const auto* pin = input.root_net->get_driver();
  Pin output(pin->get_name(), pin->get_type(), source.point, pin->get_inst(), &preview);
  preview.set_driver(&output);
  trial.root_net = &preview;
  trial.report_failure = false;
  trial.concise = true;
  trial.source = source;
  clustering::ClusterSynthMetrics reference;
  clustering::DriverAnchorPullStats stats;
  auto initial = clustering::ClusterSynthesizer::build(trial, &reference, &stats);
  initial.output.tree_output.root_net = input.root_net;
  if (!initial.summary.success) {
    input.source = source;
    evaluation.winner.reset();
    evaluation.result = std::move(initial);
    return evaluation;
  }
  const auto capture_original = [&]() -> void {
    evaluation.connection.clock = clock.get_clock_name();
    evaluation.connection.source = clock.get_clock_net_name();
    evaluation.connection.net = input.root_net->get_name();
    for (auto* root_pin : initial.output.tree_output.root_input_pins)
      evaluation.connection.roots.push_back(Design::getPinFullName(root_pin));
    for (std::size_t i = 0; i < initial.output.propagation_arcs.size(); ++i) {
      const auto& arc = initial.output.propagation_arcs[i];
      const auto& net = *initial.output.inserted_nets.at(i);
      const auto origin = arc.inst->get_location();
      auto& branch = evaluation.connection.branches.emplace_back(ClockGateResizeBaseline::Branch{arc.inst->get_name(),
                                                                                                 arc.inst->get_cell_master(),
                                                                                                 arc.input_pin->get_name(),
                                                                                                 arc.output_pin->get_name(),
                                                                                                 net.get_name(),
                                                                                                 origin - source.point,
                                                                                                 arc.input_pin->get_location() - origin,
                                                                                                 arc.output_pin->get_location() - origin,
                                                                                                 arc.inst->get_orientation().value(),
                                                                                                 arc.kind == ClockPropagationKind::kInverter,
                                                                                                 {}});
      for (auto* load : net.get_loads())
        branch.loads.push_back(Design::getPinFullName(load));
    }
  };
  if (evaluation.winner)
    capture_original();
  if (evaluation.winner)
    return evaluation;
  evaluation.connection.replaces_buffered = true;
  capture_original();
  const auto price = [&](const SourceProposal& proposal) -> std::tuple<double, double, double> {
    const auto& drive = proposal.second;
    if (!drive.liberty)
      return std::tuple{std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity()};
    const auto& cell = *drive.liberty;
    const auto load = reference.source_load_pf + routing.extensionCapPf(ManhattanDbu(drive.point, source.point));
    const auto wave = StageTimingModel::evaluateDriver(cell, drive.slew_ns, load, FastStaAnalysisKind::kLate);
    const auto upstream = input.timing->masters().front().slope_ns_per_pf * (cell.input_cap_pf - source.liberty->input_cap_pf);
    const auto delay = wave && load <= drive.cap_limit_pf && wave->acceptsSlew(drive.electrical.slew_ns, input.max_slew_ns)
                           ? std::ranges::max(wave->delay_ns) + std::ranges::max(wave->slew_ns) + upstream
                           : std::numeric_limits<double>::infinity();
    return std::tuple{delay, cell.input_cap_pf, cell.area_um2};
  };
  const auto& challenger = *std::ranges::min_element(candidates.buffered, {}, price);
  const auto& drive = challenger.second;
  if (!drive.liberty)
    return evaluation;
  evaluation.result = std::move(initial);
  if (delivered != nullptr)
    *delivered = reference;
  if (pulls != nullptr)
    *pulls = stats;
  trial.source = drive;
  output.set_location(drive.point);
  clustering::ClusterSynthMetrics metrics;
  auto build = clustering::ClusterSynthesizer::build(trial, &metrics, &stats);
  build.output.tree_output.root_net = input.root_net;
  const auto rank = [](const auto& tree, const auto& tree_metrics, const auto& cell) -> auto {
    return std::tuple{tree_metrics.max_generated_depth, tree.output.inserted_insts.size(),
                      (tree_metrics.buffer_area_um2 + cell.area_um2) * (tree_metrics.arrival_max_ns + tree_metrics.source_slew_ns), cell.input_cap_pf};
  };
  if (build.summary.success && evaluation.result
      && rank(build, metrics, drive.liberty.value()) < rank(evaluation.result.value(), reference, source.liberty.value())) {
    evaluation.result = std::move(build);
    evaluation.winner = challenger.first;
    evaluation.selected = drive;
    const double slew_limit = std::min(input.max_slew_ns, UsableElectricalLimit(source.liberty->output_slew_limit_ns).value_or(input.max_slew_ns));
    const auto legal_at_input_slew = [&](const EdgeValues& input_slew) -> bool {
      const auto wave = StageTimingModel::evaluateDriver(*source.liberty, input_slew, metrics.source_load_pf, FastStaAnalysisKind::kLate);
      return wave && wave->acceptsSlew(source.electrical.slew_ns, slew_limit);
    };
    evaluation.connection.original_electrically_illegal
        = metrics.source_load_pf > source.cap_limit_pf || !legal_at_input_slew(source.slew_ns)
          || (source.input_limit_ns && *source.input_limit_ns != source.slew_ns && !legal_at_input_slew(*source.input_limit_ns));
    if (delivered != nullptr)
      *delivered = std::move(metrics);
    if (pulls != nullptr)
      *pulls = stats;
  }
  return evaluation;
}
auto ClockGateResize::sizeSource(Design& design, Clock& clock, Wrapper& wrapper, ClockPlacementCache& placement, const Config& config, const FastSTA& sta,
                                 FastStaContextId context, const Choices& choices, const ScopedElectricalLimits& limits, clustering::ClusterSynthInput& input,
                                 clustering::ClusterSynthMetrics* delivered, clustering::DriverAnchorPullStats* pulls, ClockGateResizeBaseline* baseline)
    -> std::optional<ClockBuildResult>
{
  if (!input.physical || !input.physical->routing || !input.root_net->get_ignore_loads().empty() || choices.masters.empty()) {
    return std::nullopt;
  }
  const auto& edit = choices.edit;
  const auto original = wrapper.queryCellMasterGeometry(edit.original_master);
  if (!original || !edit.original_orientation) {
    return std::nullopt;
  }
  const auto& routing = *input.physical->routing;
  const auto source = input.source;
  const auto output_name = Design::getPinFullName(input.root_net->get_driver());
  const auto candidates
      = searchSourceCandidates(design, clock, wrapper, placement, config, sta, context, choices, limits, input, routing, edit, *original, source, output_name);
  auto evaluation = evaluateBufferedSource(clock, input, routing, candidates, source, delivered, pulls);
  auto winner = std::move(evaluation.winner);
  auto selected = std::move(evaluation.selected);
  auto poses = candidates.poses;
  auto result = std::move(evaluation.result);
  auto connection = std::move(evaluation.connection);
  input.source = source;
  if (!winner) {
    return result;
  }
  const auto geometry = wrapper.queryCellMasterGeometry(winner->new_master);
  if (!geometry || !winner->new_orientation) {
    return result;
  }
  const auto oriented = geometry->oriented(winner->new_orientation.value());
  if (!oriented) {
    return result;
  }
  auto locations = oriented->signal_pin_offsets;
  for (auto& [port, location] : locations) {
    location = location + winner->new_location;
  }
  if (design.stageClockGateResize(clock, winner.value(), true, locations)) {
    auto& edits = design._preexisting_clock_edits;
    ClockGateResizeReceipt receipt{edit.inst_name, {edit.inst_name}, {}, {}};
    if (const auto pose = poses.find(geometry->footprint.width_dbu); pose != poses.end()) {
      if (pose->second) {
        for (const auto& neighbor : pose->second.value() | std::views::drop(1)) {
          if (edits.inst_edits.emplace(neighbor.inst_name, neighbor).second)
            receipt.moved_neighbors.push_back(neighbor.inst_name);
        }
      }
    }
    if ((baseline != nullptr) && !connection.branches.empty())
      baseline->originals.emplace(edit.inst_name, std::move(connection));
    edits.gate_resizes.push_back(std::move(receipt));
    input.source = std::move(selected);
    return result;
  }
  if (result) {
    result->summary.success = false;
    result->summary.failure_reason = "selected clock source placement changed";
  }
  return result;
}
namespace {
auto needsBufferedBaselineRestore(const Design& draft, const Wrapper& wrapper, const PreexistingInstEdit& edit, const ClockGateResizeBaseline::Connection& plan)
    -> bool
{
  if (!plan.replaces_buffered)
    return true;
  const auto* root = draft.findNet(plan.net);
  const auto limit = wrapper.queryLibertyElectricalPin(edit.original_master, edit.resize_output).max_cap_pf;
  double load_cap = 0.0;
  if (root != nullptr) {
    for (const auto* load : root->get_loads()) {
      if (load != nullptr)
        load_cap += wrapper.queryPinCapacitance(load).value_or(0.0);
    }
  }
  return detail::shouldRestoreBufferedBaseline(plan.replaces_buffered, plan.original_electrically_illegal, root != nullptr, limit, load_cap);
}
auto editFootprint(const Wrapper& wrapper, const PreexistingInstEdit& edit, bool original) -> std::optional<Rect<int>>
{
  const auto& master = original ? edit.original_master : edit.new_master;
  const auto orientation = original ? edit.original_orientation : edit.new_orientation;
  const auto location = original ? edit.original_location : edit.new_location;
  if (!orientation)
    return std::nullopt;
  const auto geometry = wrapper.queryCellMasterGeometry(master);
  const auto oriented = geometry ? geometry->oriented(*orientation) : std::nullopt;
  if (!oriented)
    return std::nullopt;
  return Rect<int>{location, location + Point<int>{oriented->footprint.width_dbu, oriented->footprint.height_dbu}};
}
auto overlaps(const Rect<int>& lhs, const Rect<int>& rhs) -> bool
{
  return lhs.get_min_x() < rhs.get_max_x() && rhs.get_min_x() < lhs.get_max_x() && lhs.get_min_y() < rhs.get_max_y() && rhs.get_min_y() < lhs.get_max_y();
}

auto collectReceiptOwners(const PreexistingClockEdits& edits) -> std::unordered_map<std::string, std::string>
{
  std::unordered_map<std::string, std::string> owners;
  for (const auto& receipt : edits.gate_resizes) {
    for (const auto& name : receipt.resized_instances) {
      owners.emplace(name, receipt.gate);
    }
    for (const auto& move : receipt.buffer_moves) {
      owners.emplace(move.inst_name, receipt.gate);
    }
  }
  return owners;
}

auto expandReceiptTargets(const PreexistingClockEdits& edits, const Wrapper& wrapper, const ClockGateResizeReceipt& receipt,
                          std::unordered_set<std::string>& targets, const std::unordered_map<std::string, std::string>& owners) -> bool
{
  bool expanded = false;
  for (const auto& name : receipt.resized_instances) {
    const auto edit = edits.inst_edits.find(name);
    if (edit == edits.inst_edits.end()) {
      continue;
    }
    const auto original_box = editFootprint(wrapper, edit->second, true);
    if (!original_box) {
      continue;
    }
    for (const auto& [other_name, other_edit] : edits.inst_edits) {
      const auto owner = owners.find(other_name);
      if (other_name == name || (owner != owners.end() && targets.contains(owner->second))) {
        continue;
      }
      const auto retained_box = editFootprint(wrapper, other_edit, false);
      if (retained_box && overlaps(*original_box, *retained_box) && owner != owners.end() && targets.insert(owner->second).second) {
        expanded = true;
      }
    }
  }
  return expanded;
}

auto expandRestoreTargets(const PreexistingClockEdits& edits, const Wrapper& wrapper, std::unordered_set<std::string>& targets,
                          const std::unordered_map<std::string, std::string>& owners) -> void
{
  bool expanded = true;
  while (expanded) {
    expanded = false;
    for (const auto& receipt : edits.gate_resizes) {
      if (targets.contains(receipt.gate)) {
        expanded |= expandReceiptTargets(edits, wrapper, receipt, targets, owners);
      }
    }
  }
}

auto collectRetainedInstances(const PreexistingClockEdits& edits, const std::unordered_set<std::string>& targets) -> std::unordered_set<std::string>
{
  std::unordered_set<std::string> retained;
  for (const auto& receipt : edits.gate_resizes) {
    if (targets.contains(receipt.gate)) {
      continue;
    }
    retained.insert(receipt.moved_neighbors.begin(), receipt.moved_neighbors.end());
    for (const auto& move : receipt.buffer_moves) {
      retained.insert(move.inst_name);
    }
  }
  return retained;
}

auto restoreReceiptInstances(Design& trial, const Design& original, PreexistingClockEdits& edits, const ClockGateResizeReceipt& receipt,
                             const std::unordered_set<std::string>& retained, const Wrapper& wrapper) -> std::optional<std::string>
{
  for (const auto& name : receipt.resized_instances) {
    auto* inst = trial.findInst(name);
    const auto* source = original.findInst(name);
    if ((inst == nullptr) || (source == nullptr) || !edits.inst_edits.contains(name)) {
      return "missing resize: " + name;
    }
    inst->set_location(source->get_location());
    inst->set_cell_master(source->get_cell_master());
    inst->set_orientation(source->get_orientation());
    inst->set_pin_geometry(source->get_pin_geometry());
    for (auto* pin : inst->get_pins()) {
      const auto* initial = original.findPin(Design::getPinFullName(pin));
      if (initial == nullptr) {
        return "missing pin: " + Design::getPinFullName(pin);
      }
      pin->set_location(initial->get_location());
    }
    edits.inst_edits.erase(name);
  }
  for (const auto& name : receipt.moved_neighbors) {
    const auto it = edits.inst_edits.find(name);
    if (retained.contains(name) || it == edits.inst_edits.end() || !it->second.resize_input.empty()) {
      continue;
    }
    const auto original_box = editFootprint(wrapper, it->second, true);
    const bool overlaps_retained = original_box && std::ranges::any_of(edits.inst_edits, [&](const auto& entry) -> bool {
                                     if (entry.first == name || !retained.contains(entry.first)) {
                                       return false;
                                     }
                                     const auto retained_box = editFootprint(wrapper, entry.second, false);
                                     return retained_box && overlaps(*original_box, *retained_box);
                                   });
    if (!overlaps_retained) {
      edits.inst_edits.erase(it);
    }
  }
  return std::nullopt;
}

auto restoreReceiptMoves(Design& trial, const ClockGateResizeReceipt& receipt, const std::unordered_set<std::string>& retained) -> std::optional<std::string>
{
  for (const auto& move : receipt.buffer_moves) {
    auto* buffer = trial.findInst(move.inst_name);
    if (retained.contains(move.inst_name) || ((buffer != nullptr) && buffer->get_location() == move.original_origin)) {
      continue;
    }
    if ((buffer == nullptr) || buffer->get_location() != move.new_origin) {
      return "buffer move: " + move.inst_name;
    }
    buffer->set_location(move.original_origin);
    for (auto* pin : buffer->get_pins()) {
      pin->set_location(pin->get_location() - move.new_origin + move.original_origin);
    }
  }
  return std::nullopt;
}
template <typename Edits>
struct RestoreReceiptContext
{
  Design* trial;
  ClockLayout* trial_projection;
  const Design* original;
  const Wrapper* wrapper;
  Edits* edits;
  const std::unordered_set<std::string>* restore_targets;
  const std::unordered_set<std::string>* retained;
  const ClockGateResizeBaseline* baseline;
};

template <typename Edits>
auto restoreGateReceipts(RestoreReceiptContext<Edits>& context) -> std::optional<std::string>
{
  auto& trial = *context.trial;
  auto& trial_projection = *context.trial_projection;
  const auto& original = *context.original;
  const auto& wrapper = *context.wrapper;
  auto& edits = *context.edits;
  const auto& restore_targets = *context.restore_targets;
  const auto& retained = *context.retained;
  for (const auto& receipt : edits.gate_resizes) {
    if (!restore_targets.contains(receipt.gate)) {
      continue;
    }
    const auto saved_edit = edits.inst_edits.contains(receipt.gate) ? std::optional{edits.inst_edits.at(receipt.gate)} : std::nullopt;
    if (const auto failure = restoreReceiptInstances(trial, original, edits, receipt, retained, wrapper); failure.has_value()) {
      return failure;
    }
    if (const auto failure = restoreReceiptMoves(trial, receipt, retained); failure.has_value()) {
      return failure;
    }
    if (context.baseline != nullptr && context.baseline->originals.contains(receipt.gate)) {
      const auto& plan = context.baseline->originals.at(receipt.gate);
      if (!saved_edit || needsBufferedBaselineRestore(trial, wrapper, *saved_edit, plan)) {
        if (const auto failure = ClockGateResize::restoreBaseline(trial, trial_projection, plan); failure.has_value()) {
          return failure;
        }
      }
    }
  }
  return std::nullopt;
}

}  // namespace
auto ClockGateResize::restoreSources(Design& draft, ClockLayout& projection, const Design& original, const Wrapper& wrapper,
                                     const std::unordered_set<std::string>& rejected, const ClockGateResizeBaseline* baseline) -> bool
{
  auto fail = [](std::string_view reason) -> bool {
    CTSLOG.info(Loc::current(), "Clock gate restore failed: ", reason);
    return false;
  };
  auto trial = draft.clone(Design::ClockGraphClone::kDeferRebuild);
  if (!trial) {
    return false;
  }
  auto trial_projection = projection;
  auto& edits = trial->_preexisting_clock_edits;
  std::unordered_set<std::string> restore_targets = rejected;
  const auto owners = collectReceiptOwners(edits);
  expandRestoreTargets(edits, wrapper, restore_targets, owners);
  const auto retained = collectRetainedInstances(edits, restore_targets);
  RestoreReceiptContext receipt_context{trial.get(), &trial_projection, &original, &wrapper, &edits, &restore_targets, &retained, baseline};
  if (const auto failure = restoreGateReceipts(receipt_context); failure.has_value()) {
    return fail(*failure);
  }
  if (detail::CountRestoredGateNames(edits.gate_resizes, restore_targets) != restore_targets.size()) {
    return fail("receipt count");
  }
  std::erase_if(edits.gate_resizes, [&](const auto& receipt) -> bool { return restore_targets.contains(receipt.gate); });
  if (!trial->rebuildClockDAG()) {
    return fail("clock DAG");
  }
  ClockPlacementCache cache;
  std::vector<ClockCellPlacementTarget> collisions;
  if (auto status = cache.checkOccupancy(*trial, wrapper, &collisions); !status.valid) {
    return fail(status.failure_reason);
  }
  if (!collisions.empty()) {
    std::ranges::sort(collisions, {}, &ClockCellPlacementTarget::inst_name);
    auto plan = PlanClockCellPlacements(*trial, wrapper, collisions, true);
    if (!plan.success) {
      return fail(plan.failure_reason);
    }
    if (auto status = ApplyClockCellPlacementPlan(*trial, plan); !status.valid) {
      return fail(status.failure_reason);
    }
    if (auto status = cache.checkOccupancy(*trial, wrapper); !status.valid) {
      return fail(status.failure_reason);
    }
  }
  if (!ClockLayoutProjection::refreshNetGeometry(trial_projection, *trial).ok()) {
    return fail("net geometry");
  }
  draft.swap(*trial);
  using std::swap;
  swap(projection, trial_projection);
  return true;
}
}  // namespace icts
