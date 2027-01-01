// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO, NON-INFRINGEMENT,
// FITNESS FOR A PARTICULAR PURPOSE, OR NONINFRINGEMENT.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "FastSTAConstraintHelpers.hh"

#include <omp.h>

#include <algorithm>
#include <cctype>
#include <exception>
#include <memory>
#include <numeric>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "FastSTAClockState.hh"
#include "FastSTAConstraints.hh"
#include "liberty_model/FastSTACondition.hh"

namespace icts {
namespace {

auto expandedGateFunction(const FastStaClockGateModel& gate) -> std::string
{
  std::string result;
  for (std::size_t position = 0U; position < gate.output_expression.size();) {
    const auto token = gate.output_expression[position];
    if (std::isspace(static_cast<unsigned char>(token)) != 0 || std::string_view("!~'&*|+^()").find(token) != std::string_view::npos) {
      result += token;
      ++position;
      continue;
    }
    const auto begin = position;
    while (position < gate.output_expression.size() && std::isspace(static_cast<unsigned char>(gate.output_expression[position])) == 0
           && std::string_view("!~'&*|+^()").find(gate.output_expression[position]) == std::string_view::npos) {
      ++position;
    }
    const auto name = gate.output_expression.substr(begin, position - begin);
    if (!gate.state.empty() && name == gate.state) {
      result += "(" + gate.data_expression + ")";
    } else if (!gate.inverted_state.empty() && name == gate.inverted_state) {
      result += "!(" + gate.data_expression + ")";
    } else {
      result += name;
    }
  }
  return result;
}
}  // namespace
auto FastStaConstraints::caseLookup(const FastStaContext& context, const std::string& inst_name) -> FastStaCondition::PinValueLookup
{
  if (context.case_values.empty()) {
    return [](const std::string&) -> std::optional<bool> { return std::nullopt; };
  }
  return [&context, inst_name](const std::string& port) -> std::optional<bool> {
    const auto name = inst_name.empty() ? port : inst_name + "/" + port;
    const auto found = context.case_values.find(name);
    return found == context.case_values.end() ? std::nullopt : std::optional<bool>{found->second};
  };
}
auto FastStaConstraints::gateActive(const FastStaContext& context, const std::string& inst_name, const FastStaClockGateModel& gate) -> FastStaLogicValue
{
  // A valid CK-to-ECK timing arc can be available even when Liberty omits the
  // Boolean/latch activity model. Keep timing propagation conservative instead
  // of rejecting a gate whose exact activity cannot be evaluated.
  if (gate.output_expression.empty() && !gate.clock_port.empty() && !gate.output_port.empty()) {
    return FastStaLogicValue::kUnknown;
  }
  if (gate.latch_based && (gate.state.empty() || gate.data_expression.empty() || gate.latch_enable_expression.empty())) {
    return FastStaLogicValue::kInvalid;
  }
  return FastStaCondition::isSensitized(expandedGateFunction(gate), gate.clock_port, caseLookup(context, inst_name));
}
auto FastStaConstraints::transitionMatches(SdcTransition selection, FastStaTransition transition) -> bool
{
  return selection == SdcTransition::kBoth || (selection == SdcTransition::kRise) == (transition == FastStaTransition::kRise);
}
auto FastStaConstraints::matches(const FastStaContext& context, const SdcObjectRef& object, FastStaNodeId node_id, const std::string& clock_name) -> bool
{
  if (object.kind == SdcObjectKind::kClock) {
    return !clock_name.empty() && (object.name == clock_name);
  }
  if (node_id >= context.nodes.size()) {
    return false;
  }
  const auto& node = context.nodes.at(node_id);
  if (object.kind == SdcObjectKind::kPort && !node.top_level) {
    return false;
  }
  if (object.kind == SdcObjectKind::kPin && node.top_level) {
    return false;
  }
  if (object.kind == SdcObjectKind::kNet) {
    if (node.incoming_net_id < context.nets.size() && (object.name == context.nets.at(node.incoming_net_id).name())) {
      return true;
    }
    return std::ranges::any_of(node.output_net_ids,
                               [&](auto net_id) -> bool { return net_id < context.nets.size() && (object.name == context.nets.at(net_id).name()); });
  }
  return node.name() == object.name;
}
auto FastStaConstraints::clock(const FastStaContext& context, const std::string& name) -> const SdcClockDecl*
{
  const auto found = std::ranges::find(context.constraints.clocks, name, &SdcClockDecl::clock_name);
  return found == context.constraints.clocks.end() ? nullptr : &*found;
}
auto FastStaConstraints::period(const FastStaContext& context, const std::string& name) -> double
{
  const auto* declaration = clock(context, name);
  return declaration == nullptr ? context.clock_period_ns : declaration->period_ns;
}
auto FastStaConstraints::isPropagated(const FastStaContext& context, const std::string& name) -> bool
{
  return context.propagate_all_clocks || context.constraints.clocks.empty()
         || std::ranges::any_of(context.constraints.propagated_clocks,
                                [&](const auto& object) -> bool { return matches(context, object, kInvalidFastStaNodeId, name); });
}
auto FastStaConstraints::phase(const FastStaContext& context, const std::string& name, FastStaTransition transition) -> double
{
  const auto* declaration = clock(context, name);
  if (declaration != nullptr && declaration->waveform_ns.size() >= 2U) {
    return declaration->waveform_ns.at(transition == FastStaTransition::kRise ? 0U : 1U);
  }
  return transition == FastStaTransition::kRise ? 0.0 : 0.5 * context.clock_period_ns;
}
namespace {

auto validateClockModel(const FastStaContext& context, const FastStaNode& node) -> std::optional<std::string>
{
  const auto model = context.liberty_cell_by_master.find(node.cellMaster());
  if (model == context.liberty_cell_by_master.end()) {
    return std::nullopt;
  }
  const auto lookup = FastStaConstraints::caseLookup(context, node.instName());
  for (const auto& arc : model->second.timing_arcs) {
    if (FastStaCondition::evaluate(arc.when, lookup) == FastStaLogicValue::kInvalid) {
      return "invalid_liberty_when:" + node.name();
    }
  }
  if (model->second.clock_gate && FastStaConstraints::gateActive(context, node.instName(), *model->second.clock_gate) == FastStaLogicValue::kInvalid) {
    return "invalid_liberty_clock_gate:" + node.name();
  }
  return std::nullopt;
}

auto collectClockModelNodes(const FastStaContext& context, int workers) -> std::vector<FastStaNodeId>
{
  std::vector<std::unordered_map<std::string_view, FastStaNodeId>> first_models(workers);
  std::vector<std::exception_ptr> errors(workers);
  std::exception_ptr parallel_error;
#pragma omp parallel for schedule(static) num_threads(workers)
  for (int shard = 0; shard < workers; ++shard) {
    try {
      const auto end = context.nodes.size() * (shard + 1U) / workers;
      for (FastStaNodeId id = context.nodes.size() * shard / workers; id < end; ++id) {
        first_models[shard].try_emplace(context.nodes[id].cellMaster(), id);
      }
    } catch (...) {
      errors[shard] = std::current_exception();
#pragma omp critical(icts_constraint_model_failure)
      if (!parallel_error) {
        parallel_error = errors[shard];
      }
    }
  }
  if (parallel_error) {
    std::rethrow_exception(parallel_error);
  }
  std::unordered_set<std::string_view> seen;
  std::vector<FastStaNodeId> first_nodes;
  for (int shard = 0; shard < workers; ++shard) {
    if (errors[shard]) {
      std::rethrow_exception(errors[shard]);
    }
    for (const auto& [master, id] : first_models[shard]) {
      if (seen.insert(master).second) {
        first_nodes.push_back(id);
      }
    }
  }
  std::ranges::sort(first_nodes);
  return first_nodes;
}

}  // namespace

auto validateClockModels(const FastStaContext& context) -> std::optional<std::string>
{
  const auto workers = omp_in_parallel() == 0 && context.nodes.size() >= 65536U ? static_cast<int>(context.worker_count) : 1;
  if (workers <= 1) {
    std::unordered_set<std::string_view> seen;
    for (const auto& node : context.nodes) {
      if (seen.insert(node.cellMaster()).second) {
        if (const auto error = validateClockModel(context, node); error.has_value()) {
          return error;
        }
      }
    }
    return std::nullopt;
  }
  const auto first_nodes = collectClockModelNodes(context, workers);
  for (const auto id : first_nodes) {
    if (const auto error = validateClockModel(context, context.nodes[id]); error.has_value()) {
      return error;
    }
  }
  return std::nullopt;
}

auto caseObjectNodes(const FastStaContext& context, const SdcObjectRef& object) -> std::vector<FastStaNodeId>
{
  // Pin and port case objects have stable graph indexes.  Resolve them
  // directly instead of rescanning every logic node for each assignment.
  // Net objects are similarly covered by their driver and loads.  Keep the
  // full scan only for an unknown object form so exact matching semantics
  // remain unchanged for standalone synthetic contexts.
  std::vector<FastStaNodeId> candidates;
  if (object.kind == SdcObjectKind::kPin || object.kind == SdcObjectKind::kPort) {
    const auto id = context.findNodeId(object.name);
    if (id < context.nodes.size()) {
      candidates.push_back(id);
    }
  } else if (object.kind == SdcObjectKind::kNet) {
    const auto net_id = context.findNetId(object.name);
    if (net_id < context.nets.size()) {
      const auto& net = context.nets.at(net_id);
      if (net.driver_node_id < context.nodes.size()) {
        candidates.push_back(net.driver_node_id);
      }
      for (const auto id : context.netLoads(net)) {
        if (id < context.nodes.size()) {
          candidates.push_back(id);
        }
      }
    }
  } else {
    candidates.resize(context.nodes.size());
    std::iota(candidates.begin(), candidates.end(), FastStaNodeId{0U});
  }
  return candidates;
}

auto caseFunctionPins(FastStaContext& context, const std::string& instance) -> std::span<const FastStaNodeId>
{
  if (!context.function_pin_index) {
    auto index = std::make_shared<FastStaFunctionPinIndex>();
    std::vector<std::pair<std::string_view, FastStaNodeId>> entries;
    const auto input_count = context.input_node_count == 0U ? context.nodes.size() : std::min(context.input_node_count, context.nodes.size());
    entries.reserve(input_count);
    for (FastStaNodeId id = 0U; id < input_count; ++id) {
      const auto& node = context.nodes[id];
      if (!node.logicFunction().empty() || !node.threeStateFunction().empty()) {
        entries.emplace_back(node.instName(), id);
      }
    }
    std::ranges::sort(entries,
                      [](const auto& lhs, const auto& rhs) -> bool { return lhs.first == rhs.first ? lhs.second < rhs.second : lhs.first < rhs.first; });
    index->pins.reserve(entries.size());
    for (std::size_t first = 0U; first < entries.size();) {
      const auto instance_name = entries[first].first;
      const auto begin = index->pins.size();
      while (first < entries.size() && entries[first].first == instance_name) {
        index->pins.push_back(entries[first].second);
        ++first;
      }
      index->ranges.emplace(instance_name, std::pair{begin, index->pins.size() - begin});
    }
    context.function_pin_index = std::move(index);
  }
  const auto found = context.function_pin_index->ranges.find(instance);
  if (found == context.function_pin_index->ranges.end()) {
    return std::span<const FastStaNodeId>{};
  }
  const auto [begin, count] = found->second;
  return std::span<const FastStaNodeId>(context.function_pin_index->pins).subspan(begin, count);
}
}  // namespace icts
