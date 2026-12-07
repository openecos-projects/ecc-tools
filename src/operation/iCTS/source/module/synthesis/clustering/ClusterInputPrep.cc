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
 * @file ClusterInputPrep.cc
 * @brief Adapt existing Wrapper design, Liberty and placement facts for clustering.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ClusterSynthesizer.hh"
#include "FastSTALiberty.hh"
#include "config/Config.hh"
#include "design/Design.hh"
#include "io/Wrapper.hh"

namespace icts::clustering {
namespace {

auto minimumRoutePitch(const ClockWireTechnology* technology) -> double
{
  double pitch = std::numeric_limits<double>::infinity();
  if (technology != nullptr) {
    const std::array layers{technology->horizontal_layer, technology->vertical_layer};
    for (const auto layer : layers) {
      for (const auto& track : technology->layers[layer].tracks) {
        if (track.pitch_dbu > 0) {
          pitch = std::min(pitch, static_cast<double>(track.pitch_dbu));
        }
      }
    }
  }
  // The obstruction router also supports designs with only a DBU grid.
  return std::isfinite(pitch) ? pitch : 1.0;
}

}  // namespace

auto ClusterSynthesizer::prepare(Wrapper& wrapper, const Config& config, Net& root_net, std::span<const ClockLoad> loads, const EdgeValues& source_slew_ns,
                                 const std::string& object_name_prefix, const ScopedElectricalLimits& limits, std::string_view clock_name, bool use_slew_target)
    -> std::optional<ClusterSynthInput>
{
  const auto* source = root_net.get_driver();
  auto placement = wrapper.queryClockPlacementEnvironment();
  const double cap = config.has_sdc_max_cap() ? config.get_sdc_max_cap_pf() : config.get_max_cap();
  double slew = config.has_sdc_max_transition() ? config.get_sdc_max_transition_ns() : config.get_max_buf_tran();
  if (use_slew_target) {
    if (const auto clock_tran = config.get_sdc_clock_transition_ns(clock_name); clock_tran.has_value() && std::isfinite(*clock_tran) && *clock_tran > 0.0) {
      slew = std::min(slew, *clock_tran);
    }
  }
  if (source == nullptr || !placement) {
    return std::nullopt;
  }
  const auto design_cap = config.has_sdc_max_cap() ? UsableElectricalLimit(config.get_sdc_max_cap_pf()) : std::nullopt;
  const auto design_slew = config.has_sdc_max_transition() ? UsableElectricalLimit(config.get_sdc_max_transition_ns()) : std::nullopt;
  const auto resolve = [&](const Pin& pin, std::optional<double> cap_fallback) -> ClockPinElectricalLimits {
    const auto* inst = pin.get_inst();
    const auto name = Design::getPinFullName(&pin);
    const auto master = inst == nullptr ? std::string{} : inst->get_cell_master();
    return limits.clockPin({name, master, pin.get_name(), pin.is_io()}, wrapper.queryLibertyElectricalPin(master, pin.get_name()), clock_name,
                           UsableElectricalLimit(config.get_max_buf_tran()), cap_fallback, design_slew, design_cap);
  };
  auto source_limits = resolve(*source, UsableElectricalLimit(config.get_max_cap()));
  double source_cap = source_limits.cap_pf.value_or(cap);
  if (!source_limits.cap_forced) {
    for (const auto* load : root_net.get_ignore_loads()) {
      source_cap = std::min(source_cap, resolve(*load, std::nullopt).cap_pf.value_or(source_cap));
    }
  }
  if (use_slew_target) {
    for (auto& edge : source_limits.slew_ns) {
      edge = std::min(edge.value_or(slew), slew);
    }
  }
  const auto width = config.get_wire_width() > 0.0 ? std::optional{config.get_wire_width()} : std::nullopt;
  const auto& layers = config.get_routing_layers();
  const auto technology = wrapper.queryClockWireTechnology(static_cast<int>(layers.front()), layers);
  const bool has_existing_branch = std::ranges::any_of(loads, [](const ClockLoad& load) -> bool { return load.kind == LoadKind::kExistingClockBranch; });
  // An unbuffered top-level clock input port has no Liberty driver model; close
  // fresh trees through a single root entry stage so block/macro clock ports
  // present a bounded single-buffer input load to parent-level integration.
  const std::optional<unsigned> root_max_fanout = source->is_io() && source->get_inst() == nullptr && !has_existing_branch ? std::optional{1U} : std::nullopt;
  ClusterSynthInput input{
      .root_net = &root_net,
      .loads = {loads.begin(), loads.end()},
      .source = {.point = source->get_location(), .cap_limit_pf = source_cap, .slew_ns = source_slew_ns, .electrical = std::move(source_limits)},
      .masters = {},
      .route_rc = wrapper.queryConfiguredClockRouteSegmentRcAffine(config, technology ? &*technology : nullptr),
      .occupancy = technology ? wrapper.queryClockWireOccupancy(*technology) : nullptr,
      .obstructions = wrapper.queryClockRouteObstructions(layers, width, ClockMacroBypassPolicy::kConfiguredLayersOnly),
      .pin_access_obstructions = technology ? wrapper.queryClockPinAccessObstructions(*technology, width) : ClockRouteObstructions{},
      .placement = std::move(*placement),
      .max_fanout = config.get_max_fanout(),
      .root_max_fanout = root_max_fanout,
      .root_ignore_fanout = root_net.get_ignore_loads().size(),
      .max_cap_pf = cap,
      .max_slew_ns = slew,
      .target_skew_ns = config.get_skew_bound(),
      .object_name_prefix = object_name_prefix,
      .minimum_route_pitch_dbu = minimumRoutePitch(technology ? &*technology : nullptr),
  };
  if (technology && !technology->vias.empty()) {
    input.source.pin_layers = wrapper.queryClockPinLayers(*source);
    for (auto& load : input.loads) {
      if (load.pin != nullptr) {
        load.access_geom.pin_layers = wrapper.queryClockPinLayers(*load.pin);
      }
    }
    input.technology = std::make_shared<const ClockWireTechnology>(*technology);
  }
  if (const auto* inst = source->get_inst(); !source->is_io() && inst != nullptr && (inst->is_buffer() || inst->is_inverter())) {
    input.source.liberty = FastStaLiberty::extractBufferCell(wrapper, inst->get_cell_master());
    if (!input.source.liberty || input.source.liberty->output_port != source->get_name()) {
      return std::nullopt;
    }
    if (const auto axis = wrapper.queryCellOutPinCapTableAxisMax(inst->get_cell_master())) {
      input.source.cap_limit_pf = std::min(input.source.cap_limit_pf, *axis);
    }
  }
  for (const auto& name : config.get_buffer_types()) {
    auto liberty = FastStaLiberty::extractBufferCell(wrapper, name);
    if (!liberty) {
      continue;
    }
    auto geometry = wrapper.queryClockBufferGeometry(name, liberty->input_port, liberty->output_port);
    if (geometry) {
      auto input_layers = wrapper.queryPinRoutingLayers(name, liberty->input_port);
      auto output_layers = wrapper.queryPinRoutingLayers(name, liberty->output_port);
      const auto pin_limits = [&](const std::string& port, std::optional<double> cap_fallback) -> ClockPinElectricalLimits {
        auto result = limits.clockPin({.master = name, .port = port}, wrapper.queryLibertyElectricalPin(name, port), clock_name,
                                      UsableElectricalLimit(config.get_max_buf_tran()), cap_fallback, design_slew, design_cap);
        if (use_slew_target) {
          for (auto& edge : result.slew_ns) {
            edge = std::min(edge.value_or(slew), slew);
          }
        }
        return result;
      };
      auto input_limits = pin_limits(liberty->input_port, std::nullopt);
      auto output_limits = pin_limits(liberty->output_port, UsableElectricalLimit(config.get_max_cap()));
      input.masters.push_back(
          {std::move(*liberty), std::move(*geometry), std::move(input_layers), std::move(output_layers), std::move(input_limits), std::move(output_limits)});
    }
  }
  return input.masters.empty() ? std::nullopt : std::optional{std::move(input)};
}

}  // namespace icts::clustering
