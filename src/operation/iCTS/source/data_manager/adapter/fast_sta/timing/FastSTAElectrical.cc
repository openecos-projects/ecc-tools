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
/** @file FastSTAElectrical.cc
 *  @brief Resolve timing-path electrical limits for clock and logic pins.
 */
#include "FastSTAElectrical.hh"

#include <optional>
#include <string>
#include <string_view>

#include "FastSTAClockState.hh"
#include "io/Wrapper.hh"

namespace icts::fast_sta {
namespace {

auto electricalPort(const FastStaNode& node) -> std::string
{
  if (node.source_pin != nullptr && node.source_model != nullptr && !node.portName().empty()) {
    return node.portName();
  }
  const auto name = node.name();
  const auto& instance = node.instName();
  if (!instance.empty() && name.size() > instance.size() + 1U && name.starts_with(instance) && name[instance.size()] == '/') {
    return name.substr(instance.size() + 1U);
  }
  return node.portName().empty() ? node.pinName() : node.portName();
}

auto cachedLibertyElectricalPin(const FastStaContext& context, std::string_view master, const std::string& port, LibertyElectricalLookup* lookup)
    -> const LibertyElectricalPin&
{
  static const LibertyElectricalPin empty;
  if (context.wrapper == nullptr || master.empty()) {
    return empty;
  }
  return lookup == nullptr ? context.wrapper->queryLibertyElectricalPin(master, port) : lookup->get(*context.wrapper, master, port);
}

}  // namespace

auto LibertyElectricalLookup::get(const Wrapper& wrapper, std::string_view master, const std::string& port) -> const LibertyElectricalPin&
{
  auto& ports = _pins[master];
  const auto [entry, inserted] = ports.try_emplace(port);
  if (inserted) {
    entry->second = wrapper.readLibertyElectricalPin(master, port);
  }
  return entry->second;
}

auto ResolvePinSlewLimit(const FastStaContext& context, const FastStaNode& node, std::string_view clock, bool clock_path, std::size_t edge,
                         LibertyElectricalLookup* lookup) -> ResolvedElectricalLimit
{
  if (!context.electrical_limits) {
    return {.value = UsableElectricalLimit(node.maxSlewNs()), .from_liberty = node.slew_limit_from_master};
  }
  const auto port = electricalPort(node);
  const auto& base_liberty = cachedLibertyElectricalPin(context, node.cellMaster(), port, lookup);
  const auto node_slew = UsableElectricalLimit(node.maxSlewNs());
  const bool needs_override = node_slew.has_value() && (!base_liberty.max_slew_ns.has_value() || *node_slew < *base_liberty.max_slew_ns);
  const auto resolve_with = [&](const LibertyElectricalPin& liberty) -> ResolvedElectricalLimit {
    const auto configured = clock_path && !node.top_level ? UsableElectricalLimit(node.kind == FastStaNodeKind::kSink ? context.configured_sink_slew_ns
                                                                                                                      : context.configured_buffer_slew_ns)
                                                          : std::nullopt;
    return context.electrical_limits->resolve(
        SdcElectricalRule::kTransition,
        {context.electrical_limits->hasNamedPinLimits(node.top_level) ? node.name() : std::string{}, node.cellMaster(), port, node.top_level}, liberty, clock,
        clock_path, edge, configured, context.sdc_max_transition_ns);
  };
  if (!needs_override) {
    return resolve_with(base_liberty);
  }
  auto overridden = base_liberty;
  overridden.max_slew_ns = node_slew;
  return resolve_with(overridden);
}

auto ResolveNetCapLimit(const FastStaContext& context, const FastStaNet& net, std::string_view clock, bool clock_path, std::size_t edge,
                        LibertyElectricalLookup* lookup) -> NetCapLimit
{
  if (!context.electrical_limits) {
    const ResolvedElectricalLimit limit{.value = UsableElectricalLimit(net.clockState().max_cap_pf)};
    return {limit, limit};
  }
  const auto resolve = [&](const FastStaNode& node, std::optional<double> configured) -> ResolvedElectricalLimit {
    const auto port = electricalPort(node);
    const auto& base_liberty = cachedLibertyElectricalPin(context, node.cellMaster(), port, lookup);
    const auto model = context.liberty_cell_by_master.find(node.cellMaster());
    const auto model_cap = model != context.liberty_cell_by_master.end() && model->second.output_port == port
                               ? UsableElectricalLimit(model->second.output_cap_limit_pf)
                               : std::nullopt;
    const bool needs_override = model_cap.has_value() && (!base_liberty.max_cap_pf.has_value() || *model_cap < *base_liberty.max_cap_pf);
    if (!needs_override) {
      return context.electrical_limits->resolve(
          SdcElectricalRule::kCapacitance,
          {context.electrical_limits->hasNamedPinLimits(node.top_level) ? node.name() : std::string{}, node.cellMaster(), port, node.top_level}, base_liberty,
          clock, clock_path, edge, configured, context.sdc_max_cap_pf);
    }
    auto overridden = base_liberty;
    overridden.max_cap_pf = model_cap;
    return context.electrical_limits->resolve(
        SdcElectricalRule::kCapacitance,
        {context.electrical_limits->hasNamedPinLimits(node.top_level) ? node.name() : std::string{}, node.cellMaster(), port, node.top_level}, overridden,
        clock, clock_path, edge, configured, context.sdc_max_cap_pf);
  };
  const auto driver = resolve(context.nodes.at(net.driver_node_id), context.configured_max_cap_pf);
  auto limit = driver;
  const auto tighten = [&](const ResolvedElectricalLimit& other) -> void {
    if (other.value && (!limit.value || *other.value < *limit.value)) {
      limit = other;
    }
  };
  if (!driver.forced) {
    for (const auto id : context.netLoads(net)) {
      tighten(resolve(context.nodes.at(id), std::nullopt));
    }
    for (const auto& port : net.clockState().ignore_terminals) {
      tighten(context.electrical_limits->resolve(SdcElectricalRule::kCapacitance, {.name = port.name, .top_level = true}, {}, clock, clock_path, edge));
    }
  }
  return {driver, limit};
}

}  // namespace icts::fast_sta
