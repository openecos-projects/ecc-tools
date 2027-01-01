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
/**
 * @file FastStaTimingPolicy.cc
 * @brief Explicit policy identity for promotable FastSTA contexts.
 */

#include "FastStaTimingPolicy.hh"

#include <string_view>

#include "Logger.hh"
#include "adapter/fast_sta/state/FastSTAClockState.hh"
#include "adapter/fast_sta/state/FastSTATypes.hh"
#include "design/ClockLayout.hh"

namespace icts {

auto FastStaContext::timingClockIndex(const std::string& name) const -> std::uint16_t
{
  return name.empty() ? 0U : timing_clock_names->ids.at(name);
}

auto FastStaContext::indexedTimingClock(std::uint16_t id) const -> const std::string&
{
  static const std::string empty;
  return id == 0U ? empty : *timing_clock_names->names.at(id);
}

auto FastStaContext::timingClockName(const std::string& name) -> const std::string*
{
  if (name.empty()) {
    return nullptr;
  }
  if (!timing_clock_names) {
    timing_clock_names = std::make_shared<TimingClockNames>();
  }
  auto& index = *timing_clock_names;
  if (const auto found = index.ids.find(name); found != index.ids.end()) {
    return &found->first;
  }
  const auto [entry, inserted] = index.ids.try_emplace(name, index.names.size());
  index.names.push_back(&entry->first);
  return &entry->first;
}

auto FastStaContext::netLoads(const FastStaNet& net) const -> std::span<const FastStaNodeId>
{
  return net.loads(logicGraph().signal_net_loads);
}

auto FastStaContext::initialNodeState(FastStaNodeId id) const -> InitialNodeState
{
  if (const auto found = initial_clock_nodes.find(id); found != initial_clock_nodes.end()) {
    return found->second;
  }
  return {nodes[id].kind, nodes[id].domain};
}

auto RequestedTimingPolicy(const FastStaBuildInput& input) -> TimingContextPolicy
{
  return {.require_power = input.require_power, .optional_power = input.optional_power};
}

auto MakeFastStaContextWithPolicy(FastStaContext context, TimingContextPolicy policy) -> std::shared_ptr<FastStaContext>
{
  auto result = std::make_shared<FastStaContext>(std::move(context));
  result->built_timing_policy = policy;
  return result;
}

auto WarnFastStaCombinationalLoop(const FastStaContext& context) -> void
{
  if (context.logic_preparation != nullptr && context.logic_preparation->disabled_loop_edge_count > 0U) {
    CTSLOG.warn(Loc::current(), "FastSTA: clock \"", context.clock_name, "\" contains a combinational loop; disabled ",
                context.logic_preparation->disabled_loop_edge_count, " loop-closing edge(s); timing across the loop is undefined.");
  }
}

auto RecordSynchronizedTimingPolicy(FastStaContext& context, const FastStaBuildInput& input, FastStaBuildResult result) -> FastStaBuildResult
{
  if (result.ok()) {
    context.built_timing_policy = RequestedTimingPolicy(input);
  }
  return result;
}

auto CanPromoteTimingContext(TimingContextPolicy source, TimingContextPolicy candidate) -> bool
{
  return source == candidate;
}

auto OppositePowerPolicies(TimingContextPolicy lhs, TimingContextPolicy rhs) -> bool
{
  return lhs.require_power != rhs.require_power;
}

auto ClockLayoutDigest(const ClockLayout& layout) -> std::size_t
{
  constexpr std::size_t kFnvOffsetBasis = 1469598103934665603ULL;
  constexpr std::size_t kFnvPrime = 1099511628211ULL;
  std::size_t digest = kFnvOffsetBasis;
  const auto mix = [&digest](std::string_view value) -> void {
    for (const auto character : value) {
      digest ^= static_cast<unsigned char>(character);
      digest *= kFnvPrime;
    }
  };
  for (const auto& clock : layout.get_clocks()) {
    mix(clock.clock_name);
    mix(clock.clock_net_name);
    digest ^= clock.insts.size();
    digest *= kFnvPrime;
    digest ^= clock.nets.size();
    digest *= kFnvPrime;
  }
  return digest;
}

}  // namespace icts
