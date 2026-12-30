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
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
/**
 * @file WrapperLogicTiming.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-09-01
 * @brief iDB-backed signal-layer RC authority queries.
 */

#include <omp.h>

#include <algorithm>
#include <array>
#include <boost/container/small_vector.hpp>
#include <boost/unordered/unordered_flat_set.hpp>
#include <chrono>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "IdbCellMaster.h"
#include "IdbDesign.h"
#include "IdbEnum.h"
#include "IdbGeometry.h"
#include "IdbInstance.h"
#include "IdbLayer.h"
#include "IdbLayout.h"
#include "IdbNet.h"
#include "IdbPins.h"
#include "IdbTerm.h"
#include "IdbUnits.h"
#include "Logger.hh"
#include "Monitor.hh"
#include "RootedFlute.hh"
#include "Type.hh"
#include "Wrapper.hh"
#include "WrapperLayerCap.hh"
#include "WrapperLogicTimingHelpers.hh"
#include "dm_config.h"
#include "idm.h"
#include "liberty/Lib.hh"
namespace icts {
namespace {
template <typename Item, typename Less>
void sortTimingInput(std::vector<Item>& items, int workers, Less less)
{
  if (workers <= 1 || items.size() < 65536U) {
    std::stable_sort(items.begin(), items.end(), less);
    return;
  }
  const auto begin = [&](int shard) { return items.begin() + items.size() * shard / workers; };
  std::vector<std::exception_ptr> errors(workers);
  const auto rethrow_error = [&] {
    for (const auto& error : errors) {
      if (error) {
        std::rethrow_exception(error);
      }
    }
  };
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel())
  for (int shard = 0; shard < workers; ++shard) {
    try {
      std::stable_sort(begin(shard), begin(shard + 1), less);
    } catch (...) {
      errors[shard] = std::current_exception();
    }
  }
  rethrow_error();
  for (int width = 1; width < workers; width *= 2) {
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel())
    for (int shard = 0; shard < workers - width; shard += 2 * width) {
      try {
        std::inplace_merge(begin(shard), begin(shard + width), begin(std::min(shard + 2 * width, workers)), less);
      } catch (...) {
        errors[shard] = std::current_exception();
      }
    }
    rethrow_error();
  }
}

auto canonicalPinName(idb::IdbPin* pin) -> std::string
{
  if (pin == nullptr) {
    return {};
  }
  if (pin->is_io_pin()) {
    return pin->get_pin_name_ref();
  }
  auto* instance = pin->get_instance();
  if (instance == nullptr || instance->get_name().empty() || pin->get_pin_name_ref().empty()) {
    return {};
  }
  std::string name;
  name.reserve(instance->get_name().size() + 1U + pin->get_pin_name_ref().size());
  name.append(instance->get_name());
  name.push_back('/');
  name.append(pin->get_pin_name_ref());
  return name;
}

auto isCombinationalArc(idb::LibArc* arc) -> bool
{
  if (arc == nullptr || arc->isDisableArc() != 0U || arc->isDelayArc() == 0U) {
    return false;
  }
  const auto timing_type = arc->get_timing_type();
  return timing_type == idb::LibArc::TimingType::kDefault || timing_type == idb::LibArc::TimingType::kComb || timing_type == idb::LibArc::TimingType::kCombRise
         || timing_type == idb::LibArc::TimingType::kCombFall;
}

auto firstEnabledArc(idb::LibArcSet* arc_set) -> idb::LibArc*
{
  if (arc_set == nullptr) {
    return nullptr;
  }
  idb::LibArc* first = nullptr;
  for (const auto& arc_holder : arc_set->get_arcs()) {
    auto* arc = arc_holder.get();
    if (arc == nullptr || arc->isDisableArc() != 0U) {
      continue;
    }
    if (first == nullptr) {
      first = arc;
    }
    if (arc->get_when().empty()) {
      return arc;
    }
  }
  return first;
}

auto toWrapperTransition(idb::LibArc* arc) -> WrapperTimingTransition
{
  return arc != nullptr && (arc->isFallingTriggerArc() != 0U || arc->isFallingEdgeCheck() != 0U) ? WrapperTimingTransition::kFall
                                                                                                 : WrapperTimingTransition::kRise;
}

constexpr std::size_t kUnsupportedArcSamples = 8U;

auto noteUnsupportedArc(WrapperTimingGraph& graph, const std::string& inst_name, const std::string& master_name, const std::string& source_port,
                        const std::string& sink_port, const std::string& source_name, const std::string& sink_name, bool source_live, bool sink_live) -> void
{
  ++graph.unsupported_arc_count;
  if (graph.unsupported_arc_samples.size() >= kUnsupportedArcSamples) {
    return;
  }
  graph.unsupported_arc_samples.push_back(inst_name + "(" + master_name + ") " + source_port + "->" + sink_port + " [src=" + source_name
                                          + (source_live ? " live" : " dead") + ", snk=" + sink_name + (sink_live ? " live" : " dead") + "]");
}

auto readTimingNode(idb::IdbPin* pin, idb::LibCell* lib_cell, std::string_view pin_name, WrapperTimingNode& node, WrapperTimingGraphStatus& status,
                    std::string& diagnostic, bool borrow_pin) -> bool
{
  auto* instance = pin->get_instance();
  auto* coordinate = pin->get_average_coordinate();
  if (coordinate == nullptr) {
    return false;
  }
  node.pin_name = pin_name;
  if (!borrow_pin && instance != nullptr) {
    node.inst_name = instance->get_name();
  }
  node.cell_master = instance == nullptr || instance->get_cell_master() == nullptr ? std::string{} : instance->get_cell_master()->get_name();
  node.top_level = pin->is_io_pin();
  node.x_dbu = coordinate->get_x();
  node.y_dbu = coordinate->get_y();
  const auto& local_pin = pin->get_pin_name_ref();
  node.port_name = local_pin;
  if (node.top_level) {
    // Top-level ports have no Liberty cell. Their direction belongs to the
    // actual iDB terminal, not to the driver's position in a net traversal.
    const auto* term = pin->get_term();
    if (term == nullptr) {
      return false;
    }
    const auto direction = term->get_direction();
    node.input = direction == idb::IdbConnectDirection::kInput || direction == idb::IdbConnectDirection::kInOut;
    node.output = direction == idb::IdbConnectDirection::kOutput || direction == idb::IdbConnectDirection::kOutputTriState
                  || direction == idb::IdbConnectDirection::kInOut;
    node.inout = direction == idb::IdbConnectDirection::kInOut;
    if (!node.input && !node.output) {
      return false;
    }
  }
  auto* lib_port = lib_cell == nullptr ? nullptr : lib_cell->get_cell_port_or_port_bus(local_pin.c_str());
  if (!node.top_level && lib_port == nullptr) {
    status = WrapperTimingGraphStatus::kUnsupported;
    diagnostic = "signal_pin_liberty_model_unavailable:" + node.pin_name + ":" + node.cell_master;
    return false;
  }
  if (lib_port != nullptr) {
    const auto* library = lib_cell->get_owner_lib();
    if (library == nullptr || !library->has_time_unit() || !library->has_cap_unit()) {
      status = WrapperTimingGraphStatus::kUnsupported;
      diagnostic = "signal_pin_liberty_units_unavailable:" + node.pin_name + ":" + node.cell_master;
      return false;
    }
    node.logic_function = lib_port->get_func_expr_str();
    node.three_state_function = lib_port->get_three_state_expr_str();
    node.clock_pin = lib_port->isClock() || lib_port->get_clock_gate_clock_pin();
    node.input = lib_port->isInput() != 0U;
    node.output = lib_port->isOutput() != 0U;
    node.inout = lib_port->isInout() != 0U;
    if (node.input) {
      auto* owner_lib = lib_cell->get_owner_lib();
      for (const auto& [analysis_index, analysis] : {std::pair{0U, idb::AnalysisMode::kMin}, std::pair{1U, idb::AnalysisMode::kMax}}) {
        for (const auto& [transition_index, transition] : {std::pair{0U, idb::TransType::kRise}, std::pair{1U, idb::TransType::kFall}}) {
          auto cap = lib_port->get_port_cap(analysis, transition);
          if (!cap.has_value() && lib_port->has_port_cap()) {
            cap = lib_port->get_port_cap();
          }
          if (!cap.has_value() || !std::isfinite(*cap) || *cap < 0.0 || owner_lib == nullptr) {
            status = WrapperTimingGraphStatus::kUnsupported;
            diagnostic = "signal_pin_capacitance_unavailable:" + node.pin_name + ":" + std::to_string(analysis_index) + ":" + std::to_string(transition_index);
            return false;
          }
          node.input_cap_pf_by_timing.at(analysis_index).at(transition_index) = *cap;
        }
      }
      node.input_cap_pf = node.input_cap_pf_by_timing.at(1U).at(0U);
      node.input_cap_profile_available = true;
    }
    auto slew = lib_port->get_port_slew_limit(idb::AnalysisMode::kMax);
    if ((!slew.has_value() || !std::isfinite(*slew) || *slew <= 0.0) && lib_cell->get_owner_lib() != nullptr) {
      slew = lib_cell->get_owner_lib()->get_default_max_transition();
    }
    if (slew.has_value() && std::isfinite(*slew) && *slew > 0.0) {
      node.max_slew_ns = *slew;
    }
    node.slew_limit_from_master = true;
  }
  return true;
}

auto buildNetWireModel(const WrapperSignalRoutingAuthority& routing_authority, int32_t dbu_per_um, std::span<std::pair<int32_t, int32_t>> locations,
                       WrapperTimingNet& result) -> bool
{
  if (!routing_authority.complete() || !routing_authority.horizontal || !routing_authority.vertical || dbu_per_um <= 0 || locations.size() < 2U) {
    return false;
  }
  const auto& horizontal_layer = *routing_authority.horizontal;
  const auto& vertical_layer = *routing_authority.vertical;
  const auto driver_location = locations.front();
  std::ranges::sort(locations);
  locations = locations.first(static_cast<std::size_t>(std::ranges::unique(locations).begin() - locations.begin()));
  const auto driver_location_iter = std::ranges::find(locations, driver_location);
  if (driver_location_iter == locations.end()) {
    return false;
  }
  std::ranges::rotate(locations, driver_location_iter);

  int64_t horizontal_dbu = 0;
  int64_t vertical_dbu = 0;
  bool valid_wirelength = true;
  auto append_segment = [&](int32_t source_x, int32_t source_y, int32_t target_x, int32_t target_y) -> void {
    const auto horizontal_delta = std::abs(static_cast<int64_t>(source_x) - static_cast<int64_t>(target_x));
    const auto vertical_delta = std::abs(static_cast<int64_t>(source_y) - static_cast<int64_t>(target_y));
    if (horizontal_delta < 0 || vertical_delta < 0 || horizontal_dbu > std::numeric_limits<int64_t>::max() - horizontal_delta
        || vertical_dbu > std::numeric_limits<int64_t>::max() - vertical_delta) {
      valid_wirelength = false;
      return;
    }
    // Emit one RC element per FLUTE tree edge, keeping the tree topology intact.
    // The wire is not split into an L-shaped horizontal and vertical piece:
    // two different tree edges could then decompose onto the same node pair
    // (a shared bend point), which turns the RC graph into one with parallel
    // edges or cycles and violates the tree invariant the parasitics builder
    // validates. The electrical effect of the L-shape is preserved by costing
    // the horizontal and vertical extents on their own layers.
    const auto horizontal_um = static_cast<double>(horizontal_delta) / static_cast<double>(dbu_per_um);
    const auto vertical_um = static_cast<double>(vertical_delta) / static_cast<double>(dbu_per_um);
    const auto edge_resistance_ohm = horizontal_um * horizontal_layer.resistance_ohm_per_um + vertical_um * vertical_layer.resistance_ohm_per_um;
    const auto edge_capacitance_pf = horizontal_um * horizontal_layer.capacitance_pf_per_um + vertical_um * vertical_layer.capacitance_pf_per_um;
    if (edge_resistance_ohm > 0.0 || edge_capacitance_pf > 0.0) {
      result.rc_segments.push_back(WrapperTimingRcSegment{.begin_x_dbu = source_x,
                                                          .begin_y_dbu = source_y,
                                                          .end_x_dbu = target_x,
                                                          .end_y_dbu = target_y,
                                                          .resistance_ohm = edge_resistance_ohm,
                                                          .capacitance_pf = edge_capacitance_pf});
    }
    horizontal_dbu += horizontal_delta;
    vertical_dbu += vertical_delta;
  };
  if (locations.size() == 2U) {
    append_segment(locations.front().first, locations.front().second, locations.back().first, locations.back().second);
  } else if (locations.size() > 2U) {
    const auto flute_locations = MakeFluteCoordinates(locations);
    if (!VisitRootedFluteEdges(flute_locations, append_segment) || !valid_wirelength) {
      return false;
    }
  }
  if (!valid_wirelength || horizontal_dbu > std::numeric_limits<int64_t>::max() - vertical_dbu) {
    return false;
  }
  const auto horizontal_um = static_cast<double>(horizontal_dbu) / static_cast<double>(dbu_per_um);
  const auto vertical_um = static_cast<double>(vertical_dbu) / static_cast<double>(dbu_per_um);
  result.total_wirelength_dbu = horizontal_dbu + vertical_dbu;
  result.wire_resistance_ohm = horizontal_um * horizontal_layer.resistance_ohm_per_um + vertical_um * vertical_layer.resistance_ohm_per_um;
  result.wire_cap_pf = horizontal_um * horizontal_layer.capacitance_pf_per_um + vertical_um * vertical_layer.capacitance_pf_per_um;
  result.physically_zero_length = result.total_wirelength_dbu == 0;
  return result.total_wirelength_dbu >= 0 && std::isfinite(result.wire_resistance_ohm) && result.wire_resistance_ohm >= 0.0 && std::isfinite(result.wire_cap_pf)
         && result.wire_cap_pf >= 0.0 && std::ranges::all_of(result.rc_segments, [](const auto& segment) -> bool {
              return std::isfinite(segment.resistance_ohm) && segment.resistance_ohm > 0.0 && std::isfinite(segment.capacitance_pf)
                     && segment.capacitance_pf > 0.0;
            });
}

auto makeSignalLayer(idb::IdbLayerRouting& layer, int32_t dbu_per_um) -> std::optional<WrapperSignalRoutingLayer>
{
  const auto area_capacitance = wrapper_io::LefLayerCapacitanceOrZero(layer.get_capacitance());
  const auto edge_capacitance = wrapper_io::LefLayerCapacitanceOrZero(layer.get_edge_capacitance());
  if ((!layer.is_horizontal() && !layer.is_vertical()) || dbu_per_um <= 0 || layer.get_width() <= 0 || !std::isfinite(layer.get_resistance())
      || layer.get_resistance() <= 0.0 || !area_capacitance.has_value() || !edge_capacitance.has_value()) {
    return std::nullopt;
  }
  const double width_um = static_cast<double>(layer.get_width()) / static_cast<double>(dbu_per_um);
  const double resistance_per_um = layer.get_resistance() / width_um;
  const double capacitance_per_um = *area_capacitance * width_um + 2.0 * *edge_capacitance;
  if (!std::isfinite(width_um) || width_um <= 0.0 || !std::isfinite(resistance_per_um) || resistance_per_um <= 0.0 || !std::isfinite(capacitance_per_um)
      || capacitance_per_um <= 0.0) {
    return std::nullopt;
  }
  return WrapperSignalRoutingLayer{
      .name = layer.get_name(),
      .id = static_cast<int32_t>(static_cast<unsigned char>(layer.get_id())),
      .order = static_cast<uint32_t>(layer.get_order()),
      .direction = layer.is_horizontal() ? WrapperRoutingDirection::kHorizontal : WrapperRoutingDirection::kVertical,
      .width_dbu = layer.get_width(),
      .width_um = width_um,
      .sheet_resistance_ohm_per_square = layer.get_resistance(),
      .area_capacitance_pf_per_um2 = *area_capacitance,
      .edge_capacitance_pf_per_um = *edge_capacitance,
      .resistance_ohm_per_um = resistance_per_um,
      .capacitance_pf_per_um = capacitance_per_um,
  };
}

}  // namespace

auto Wrapper::deriveSignalRoutingLayer(idb::IdbLayerRouting& layer, int32_t dbu_per_um) -> std::optional<WrapperSignalRoutingLayer>
{
  return makeSignalLayer(layer, dbu_per_um);
}

auto Wrapper::queryConfiguredSignalRoutingAuthority() const -> WrapperSignalRoutingAuthority
{
  return querySignalRoutingAuthority(dmInst->get_config().get_routing_layer_1st());
}

auto Wrapper::querySignalRoutingAuthority(std::string_view anchor_name) const -> WrapperSignalRoutingAuthority
{
  WrapperSignalRoutingAuthority result;
  result.anchor_name = std::string(anchor_name);
  if (_idb_layout == nullptr || _idb_layout->get_layers() == nullptr || _idb_layout->get_units() == nullptr) {
    result.status = WrapperSignalRoutingStatus::kLayoutUnavailable;
    result.diagnostic = "live iDB layout, layers, or units are unavailable";
    return result;
  }
  const int32_t dbu_per_um = _idb_layout->get_units()->get_micron_dbu();
  if (dbu_per_um <= 0) {
    result.status = WrapperSignalRoutingStatus::kInvalidDbu;
    result.diagnostic = "live iDB DBU-per-micron is not positive";
    return result;
  }
  if (anchor_name.empty()) {
    result.status = WrapperSignalRoutingStatus::kAnchorUnavailable;
    result.diagnostic = "platform LayerSettings.routing_layer_1st is empty";
    return result;
  }
  auto* anchor = _idb_layout->get_layers()->find_layer(std::string(anchor_name));
  if (anchor == nullptr) {
    result.status = WrapperSignalRoutingStatus::kAnchorUnavailable;
    result.diagnostic = "platform signal-routing anchor is absent from the live iDB layer table";
    return result;
  }
  if (!anchor->is_routing()) {
    result.status = WrapperSignalRoutingStatus::kAnchorNotRouting;
    result.diagnostic = "platform signal-routing anchor is not a routing layer";
    return result;
  }
  result.anchor_name = anchor->get_name();
  result.anchor_id = static_cast<int32_t>(static_cast<unsigned char>(anchor->get_id()));
  result.anchor_order = static_cast<uint32_t>(anchor->get_order());

  std::vector<idb::IdbLayerRouting*> candidates;
  for (auto* raw_layer : _idb_layout->get_layers()->get_routing_layers()) {
    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(raw_layer);
    if (layer != nullptr && layer->get_order() >= anchor->get_order()) {
      candidates.push_back(layer);
    }
  }
  std::ranges::sort(candidates,
                    [](auto* lhs, auto* rhs) -> bool { return std::pair(lhs->get_order(), lhs->get_name()) < std::pair(rhs->get_order(), rhs->get_name()); });
  for (auto* layer : candidates) {
    const auto candidate = deriveSignalRoutingLayer(*layer, dbu_per_um);
    if (!candidate.has_value()) {
      continue;
    }
    if (candidate->direction == WrapperRoutingDirection::kHorizontal && !result.horizontal.has_value()) {
      result.horizontal = candidate;
    }
    if (candidate->direction == WrapperRoutingDirection::kVertical && !result.vertical.has_value()) {
      result.vertical = candidate;
    }
    if (result.horizontal.has_value() && result.vertical.has_value()) {
      result.status = WrapperSignalRoutingStatus::kComplete;
      return result;
    }
  }
  result.status = WrapperSignalRoutingStatus::kDirectionalLayerUnavailable;
  result.diagnostic = "no electrically valid horizontal/vertical routing-layer pair exists at or above the signal anchor";
  return result;
}

auto Wrapper::rebuildSignalNetRc(const std::vector<Point<int>>& terminal_locations, WrapperTimingNet& net) const -> bool
{
  std::vector<std::pair<int32_t, int32_t>> locations;
  locations.reserve(terminal_locations.size());
  for (const auto& location : terminal_locations) {
    locations.emplace_back(location.get_x(), location.get_y());
  }
  net.rc_segments.clear();
  return buildNetWireModel(queryConfiguredSignalRoutingAuthority(), queryDbUnit().value_or(0), locations, net);
}

auto Wrapper::timingPinName(const idb::IdbPin* pin) -> std::string
{
  return canonicalPinName(const_cast<idb::IdbPin*>(pin));
}

auto Wrapper::timingPinInstance(const idb::IdbPin* pin) -> const std::string&
{
  static const std::string empty;
  const auto* instance = const_cast<idb::IdbPin*>(pin)->get_instance();
  return instance == nullptr ? empty : const_cast<idb::IdbInstance*>(instance)->get_name();
}

auto Wrapper::timingNetName(const idb::IdbNet* net) -> const std::string&
{
  return net->get_net_name();
}

auto Wrapper::findTimingNet(const std::string& name) const -> const idb::IdbNet*
{
  return _idb_design == nullptr || _idb_design->get_net_list() == nullptr ? nullptr : _idb_design->get_net_list()->find_net(name);
}

auto Wrapper::findTimingPin(const std::string& name) const -> const idb::IdbPin*
{
  if (_idb_design == nullptr) {
    return nullptr;
  }
  // Top-level pins can themselves contain a slash.
  if (auto* top = _idb_design->get_io_pin_list()->find_pin(name)) {
    return top;
  }
  const auto separator = name.rfind('/');
  if (separator == std::string::npos) {
    return nullptr;
  }
  auto* instance = _idb_design->get_instance_list()->find_instance(name.substr(0U, separator));
  return instance == nullptr ? nullptr : instance->get_pin(name.substr(separator + 1U));
}

auto Wrapper::collectTimingGraph(const std::function<bool(const WrapperTimingGraph&)>& consume, std::vector<ClockWireRect>* ordered_signal_bounds) const
    -> WrapperTimingGraph
{
  const auto graph_start = std::chrono::steady_clock::now();
  WrapperTimingGraph result;
  if (_idb_design == nullptr || _idb_design->get_net_list() == nullptr || _idb_design->get_instance_list() == nullptr) {
    result.status = WrapperTimingGraphStatus::kDesignUnavailable;
    result.diagnostic = "live iDB design, net list, or instance list is unavailable";
    return result;
  }

  loadLibertyIfNeeded();
  const auto& library = _lib_cell_by_master;
  const auto liberty_cell = [&](const std::string& name) -> idb::LibCell* {
    const auto found = library.find(name);
    return found == library.end() ? nullptr : found->second;
  };
  boost::unordered_flat_set<idb::IdbPin*> node_index;
  if (consume) {
    // Most signal nets have several terminals. Reserve the expected number of
    // pins so the canonical roster can be built without repeated rehashing.
    node_index.reserve(4U * _idb_design->get_net_list()->get_net_list().size());
  }
  std::unordered_map<std::string, idb::IdbPin*> snapshot_index;
  const auto add_pin = [&](const std::string& name, idb::IdbPin* pin) -> idb::IdbPin* {
    if (consume) {
      node_index.insert(pin);
      return pin;
    }
    return snapshot_index.try_emplace(name, pin).first->second;
  };
  const auto dbu_per_um = queryDbUnit();
  const auto routing_authority = dbu_per_um.has_value() ? queryConfiguredSignalRoutingAuthority() : WrapperSignalRoutingAuthority{};
  result.signal_routing_authority = routing_authority;
  const auto publish = [&] {
    result.status = WrapperTimingGraphStatus::kComplete;
    if (!consume || consume(result)) {
      return true;
    }
    result.status = WrapperTimingGraphStatus::kUnsupported;
    result.diagnostic = "timing_graph_consumer_rejected";
    return false;
  };
  std::vector<std::pair<int32_t, int32_t>> net_locations;
  const auto& input_nets = _idb_design->get_net_list()->get_net_list();
  net_locations.reserve(input_nets.size() * 4U);
  std::vector<std::size_t> location_offsets{0U};
  location_offsets.reserve(input_nets.size() + 1U);
  std::vector<std::size_t> net_ordinals;
  net_ordinals.reserve(input_nets.size());
  result.nets.reserve(input_nets.size());
  const auto workers = static_cast<int>(queryParallelWorkerCount());
  struct NetRoster
  {
    WrapperTimingNet net;
    boost::container::small_vector<idb::IdbPin*, 8U> pins;
    boost::container::small_vector<std::pair<int32_t, int32_t>, 8U> locations;
    std::string diagnostic;
    WrapperTimingGraphStatus status = WrapperTimingGraphStatus::kComplete;
    std::exception_ptr error;
  };
  const auto is_pg_instance_pin = [](idb::IdbPin* pin) -> bool {
    if (pin == nullptr || pin->is_io_pin()) {
      return false;
    }
    auto* term = pin->get_term();
    return term != nullptr && (term->is_power() || term->is_ground() || term->is_pdn());
  };
  const auto read_net = [&](std::size_t ordinal, NetRoster& roster) {
    auto* net = input_nets[ordinal];
    if (net == nullptr || (!net->is_clock() && !net->is_signal() && net->get_connect_type() != idb::IdbConnectType::kNone)) {
      return;
    }
    if (net->get_pin_number() == 0) {
      return;
    }
    bool has_pg_inst_pin = false;
    bool has_signal_inst_pin = false;
    if (auto* inst_pins = net->get_instance_pin_list(); inst_pins != nullptr) {
      for (auto* pin : inst_pins->get_pin_list()) {
        if (pin == nullptr) {
          continue;
        }
        if (is_pg_instance_pin(pin)) {
          has_pg_inst_pin = true;
        } else {
          has_signal_inst_pin = true;
        }
      }
    }
    // Skip supply nets tagged + USE SIGNAL whose instance endpoints are all
    // LEF POWER/GROUND terms (e.g., analog macro/pad supplies with pg_pin-only
    // Liberty definitions).
    if (has_pg_inst_pin && !has_signal_inst_pin) {
      return;
    }
    auto* driver = net->get_driving_pin();
    if (is_pg_instance_pin(driver)) {
      driver = nullptr;
      for (auto* io_pin : net->io_pins()) {
        if (io_pin != nullptr && io_pin->get_term() != nullptr) {
          const auto dir = io_pin->get_term()->get_direction();
          if (dir == idb::IdbConnectDirection::kInput || dir == idb::IdbConnectDirection::kInOut) {
            driver = io_pin;
            break;
          }
        }
      }
      if (driver == nullptr && net->get_instance_pin_list() != nullptr) {
        for (auto* inst_pin : net->get_instance_pin_list()->get_pin_list()) {
          if (inst_pin == nullptr || is_pg_instance_pin(inst_pin) || inst_pin->get_term() == nullptr) {
            continue;
          }
          const auto dir = inst_pin->get_term()->get_direction();
          if (dir == idb::IdbConnectDirection::kOutput || dir == idb::IdbConnectDirection::kOutputTriState || dir == idb::IdbConnectDirection::kInOut) {
            driver = inst_pin;
            break;
          }
        }
      }
      if (driver == nullptr) {
        return;
      }
    }
    auto driver_name = canonicalPinName(driver);
    if (driver == nullptr || driver_name.empty()) {
      roster.status = WrapperTimingGraphStatus::kConnectivityInvalid;
      roster.diagnostic = "signal net has no canonical driver pin: " + net->get_net_name();
      return;
    }
    auto& timing_net = roster.net;
    timing_net.net_name = net->get_net_name();
    timing_net.source_net = consume ? net : nullptr;
    timing_net.source_driver = consume ? driver : nullptr;
    const auto append_location = [&](const std::string& name, idb::IdbPin* pin) -> bool {
      if (consume) {
        roster.pins.push_back(pin);
      }
      auto* position = (consume ? pin : add_pin(name, pin))->get_average_coordinate();
      if (position == nullptr) {
        roster.status = WrapperTimingGraphStatus::kConnectivityInvalid;
        roster.diagnostic = "signal pin location unavailable:" + name + ":" + net->get_net_name();
        return false;
      }
      roster.locations.emplace_back(position->get_x(), position->get_y());
      return true;
    };
    if (!append_location(driver_name, driver)) {
      return;
    }
    timing_net.driver_pin = std::move(driver_name);
    struct OrderedLoad
    {
      std::string name;
      idb::IdbPin* pin;
      std::size_t ordinal;
    };
    boost::container::small_vector<OrderedLoad, 8U> ordered_loads;
    // The iDB load list concatenates IO pins and instance pins in this order.
    // Reuse the driver already resolved above and keep the first equal name.
    using Pins = std::span<idb::IdbPin* const>;
    for (const auto pins : {Pins(net->io_pins()), Pins(net->get_instance_pin_list()->get_pin_list())}) {
      for (auto* load : pins) {
        if (load == driver || is_pg_instance_pin(load)) {
          continue;
        }
        auto load_name = canonicalPinName(load);
        if (load_name.empty()) {
          continue;
        }
        if (!append_location(load_name, load)) {
          return;
        }
        ordered_loads.push_back({std::move(load_name), load, ordered_loads.size()});
      }
    }
    std::ranges::sort(ordered_loads, [](const auto& a, const auto& b) { return std::tie(a.name, a.ordinal) < std::tie(b.name, b.ordinal); });
    timing_net.load_pins.reserve(ordered_loads.size());
    if (consume) {
      timing_net.source_loads.reserve(ordered_loads.size());
    }
    for (auto& [name, pin, order] : ordered_loads) {
      (void) order;
      if (timing_net.load_pins.empty() || timing_net.load_pins.back() != name) {
        timing_net.load_pins.push_back(std::move(name));
        if (consume) {
          timing_net.source_loads.push_back(pin);
        }
      }
    }
    if (!timing_net.load_pins.empty() && !routing_authority.complete()) {
      roster.status = WrapperTimingGraphStatus::kUnsupported;
      roster.diagnostic = "signal routing authority unavailable:" + routing_authority.diagnostic + ":" + timing_net.net_name;
    }
  };
  // Bound the temporary roster and publish in physical net order. The
  // canonical ID sort and the occupancy addition order are both unchanged.
  const std::size_t roster_batch_size = consume ? 16384U : 1U;
  for (std::size_t first = 0U; first < input_nets.size(); first += roster_batch_size) {
    std::vector<NetRoster> rosters(std::min(roster_batch_size, input_nets.size() - first));
#pragma omp parallel for schedule(guided, 64) num_threads(workers) if (consume && !omp_in_parallel() && workers > 1 && rosters.size() >= 1024U)
    for (std::ptrdiff_t slot = 0; slot < std::ssize(rosters); ++slot) {
      auto& roster = rosters[slot];
      try {
        read_net(first + slot, roster);
      } catch (...) {
        roster.error = std::current_exception();
      }
    }
    for (std::size_t slot = 0U; slot < rosters.size(); ++slot) {
      auto& roster = rosters[slot];
      if (roster.error) {
        std::rethrow_exception(roster.error);
      }
      if (roster.status != WrapperTimingGraphStatus::kComplete) {
        result.status = roster.status;
        result.diagnostic = std::move(roster.diagnostic);
        return result;
      }
      for (auto* pin : roster.pins) {
        node_index.insert(pin);
      }
      if (!roster.net.load_pins.empty()) {
        net_locations.insert(net_locations.end(), roster.locations.begin(), roster.locations.end());
        location_offsets.push_back(net_locations.size());
        net_ordinals.push_back(first + slot);
        result.nets.push_back(std::move(roster.net));
      }
    }
  }

  const auto net_input_done = std::chrono::steady_clock::now();
  struct InputPin
  {
    std::string_view name;
    idb::IdbPin* pin;
  };
  std::vector<InputPin> pins;
  std::vector<char> live_names;
  constexpr std::size_t live_batch_size = 16384U;
  pins.reserve(consume ? node_index.size() : snapshot_index.size());
  if (consume) {
    for (auto* pin : node_index) {
      pins.push_back({{}, pin});
    }
    const auto shard_count = static_cast<std::size_t>(workers);
    const auto count = pins.size();
    std::vector<std::size_t> offsets(shard_count + 1U);
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && count > live_batch_size)
    for (std::ptrdiff_t shard = 0; shard < workers; ++shard) {
      for (auto i = count * shard / shard_count; i < count * (shard + 1U) / shard_count; ++i) {
        auto* pin = pins[i].pin;
        if (!pin->is_io_pin()) {
          offsets[shard + 1U] += pin->get_instance()->get_name().size() + 1U + pin->get_pin_name_ref().size();
        }
      }
    }
    std::partial_sum(offsets.begin(), offsets.end(), offsets.begin());
    live_names.resize(offsets.back());
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && count > live_batch_size)
    for (std::ptrdiff_t shard = 0; shard < workers; ++shard) {
      auto destination = live_names.begin() + offsets[shard];
      for (auto i = count * shard / shard_count; i < count * (shard + 1U) / shard_count; ++i) {
        auto* pin = pins[i].pin;
        if (pin->is_io_pin()) {
          pins[i] = {pin->get_pin_name_ref(), pin};
        } else {
          const auto begin = destination;
          destination = std::ranges::copy(pin->get_instance()->get_name(), destination).out;
          *destination++ = '/';
          destination = std::ranges::copy(pin->get_pin_name_ref(), destination).out;
          pins[i] = {std::string_view(&*begin, destination - begin), pin};
        }
      }
    }
  } else {
    for (const auto& [name, pin] : snapshot_index) {
      pins.push_back({name, pin});
    }
  }
  sortTimingInput(pins, workers, [](const InputPin& first, const InputPin& second) { return first.name < second.name; });
  if (consume && std::ranges::adjacent_find(pins, {}, &InputPin::name) != pins.end()) {
    result.status = WrapperTimingGraphStatus::kConnectivityInvalid;
    result.diagnostic = "signal pins have duplicate canonical names";
    return result;
  }
  auto nets = std::move(result.nets);
  result.node_capacity_hint = pins.size();
  const auto batch_size = consume ? live_batch_size : std::max(pins.size(), std::size_t{1});
  struct NodeFailure
  {
    WrapperTimingGraphStatus status = WrapperTimingGraphStatus::kComplete;
    std::string diagnostic;
    std::exception_ptr exception;
  };
  std::vector<NodeFailure> failures(std::min(batch_size, pins.size()));
  for (std::size_t first = 0U; first < pins.size(); first += batch_size) {
    const auto count = static_cast<std::ptrdiff_t>(std::min(batch_size, pins.size() - first));
    result.nodes.resize(count);
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && count > 1024)
    for (std::ptrdiff_t index = 0; index < count; ++index) {
      auto& failure = failures[index];
      try {
        const auto& source = pins[first + index];
        auto* owner = source.pin->get_instance();
        auto* master = owner == nullptr ? nullptr : owner->get_cell_master();
        auto* cell = master == nullptr ? nullptr : liberty_cell(master->get_name());
        if (!readTimingNode(source.pin, cell, source.name, result.nodes[index], failure.status, failure.diagnostic, static_cast<bool>(consume))
            && failure.diagnostic.empty()) {
          failure.status = WrapperTimingGraphStatus::kConnectivityInvalid;
          failure.diagnostic = "signal pin cannot be represented:";
          failure.diagnostic.append(source.name);
        }
        result.nodes[index].source_pin = consume ? source.pin : nullptr;
      } catch (...) {
        failure.exception = std::current_exception();
      }
    }
    for (std::ptrdiff_t index = 0; index < count; ++index) {
      auto& failure = failures[index];
      if (failure.exception) {
        std::rethrow_exception(failure.exception);
      }
      if (failure.status != WrapperTimingGraphStatus::kComplete) {
        result.status = failure.status;
        result.diagnostic = std::move(failure.diagnostic);
        return result;
      }
    }
    if (consume) {
      if (!publish()) {
        return result;
      }
      result.nodes.clear();
    }
  }
  result.node_capacity_hint = 0U;
  decltype(pins){}.swap(pins);
  decltype(live_names){}.swap(live_names);
  decltype(failures){}.swap(failures);
  if (consume) {
    decltype(result.nodes){}.swap(result.nodes);
  }
  const auto pin_input_done = std::chrono::steady_clock::now();
  std::vector<std::size_t> net_order(nets.size());
  std::iota(net_order.begin(), net_order.end(), 0U);
  sortTimingInput(net_order, workers, [&](auto first, auto second) { return nets[first].net_name < nets[second].net_name; });
  std::vector<std::exception_ptr> errors(nets.size());
  std::vector<unsigned char> valid_rc(nets.size());
  std::vector<std::size_t> route_order;
  route_order.reserve(nets.size());
  const auto degree = [&](std::size_t index) { return location_offsets[index + 1U] - location_offsets[index]; };
  // Long routes must enter the work queue first so small nets can fill the
  // remaining lanes. Publication keeps the original canonical net order.
  for (const auto index : net_order) {
    if (degree(index) >= 32U) {
      route_order.push_back(index);
    }
  }
  std::ranges::stable_sort(route_order, std::ranges::greater{}, degree);
  const auto large_routes = route_order.size();
  for (const auto index : net_order) {
    if (degree(index) < 32U) {
      route_order.push_back(index);
    }
  }
  Monitor routing_monitor;
#pragma omp parallel for schedule(dynamic, 16) num_threads(workers) if (!omp_in_parallel() && workers > 1 && route_order.size() > 1024U)
  for (std::ptrdiff_t i = 0; i < std::ssize(route_order); ++i) {
    const auto index = route_order[i];
    try {
      const auto start = location_offsets[index];
      auto positions = std::span(net_locations).subspan(start, degree(index));
      valid_rc[index] = buildNetWireModel(routing_authority, dbu_per_um.value_or(0), positions, nets[index]);
    } catch (...) {
      errors[index] = std::current_exception();
    }
  }
  const double logic_rc_runtime_s = routing_monitor.getElapsedSeconds();
  CTSLOG.info(Loc::current(), "CTS signal net routing: wall_s=", logic_rc_runtime_s, ", cpu_s=", routing_monitor.getCPUSeconds(), ", net_count=", nets.size(),
              ", nets_of_degree_32_or_more=", large_routes);
  Monitor net_import_monitor;
  std::vector<std::vector<ClockWireRect>> signal_bounds(workers);
  struct BoundRange
  {
    std::size_t first = 0U;
    std::size_t count = 0U;
    std::size_t shard = 0U;
    bool imported = false;
  };
  std::vector<BoundRange> ranges(ordered_signal_bounds == nullptr ? 0U : input_nets.size());
  const auto net_batch_size = consume ? live_batch_size : std::max(nets.size(), std::size_t{1});
  result.net_capacity_hint = nets.size();
  for (std::size_t first = 0U; first < net_order.size(); first += net_batch_size) {
    const auto count = std::min(net_batch_size, net_order.size() - first);
    result.nets.clear();
    result.nets.resize(count);
    for (std::size_t index = 0U; index < count; ++index) {
      const auto original = net_order[first + index];
      if (errors[original]) {
        std::rethrow_exception(errors[original]);
      }
      if (!valid_rc[original]) {
        result.status = WrapperTimingGraphStatus::kUnsupported;
        result.diagnostic = "signal net FLUTE RC construction failed: " + nets[original].net_name;
        return result;
      }
    }
    std::vector<std::exception_ptr> import_errors(workers);
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && workers > 1 && count > static_cast<std::size_t>(workers))
    for (std::ptrdiff_t shard = 0; shard < workers; ++shard) {
      try {
        auto& bounds = signal_bounds[shard];
        for (auto index = count * shard / workers; index < count * (shard + 1U) / workers; ++index) {
          const auto original = net_order[first + index];
          result.nets[index] = std::move(nets[original]);
          if (ordered_signal_bounds != nullptr) {
            const auto ordinal = net_ordinals[original];
            const auto start = bounds.size();
            appendSignalNetBounds(input_nets[ordinal], &result.nets[index], bounds);
            ranges[ordinal] = {.first = start, .count = bounds.size() - start, .shard = static_cast<std::size_t>(shard), .imported = true};
          }
        }
      } catch (...) {
        import_errors[shard] = std::current_exception();
      }
    }
    for (const auto& error : import_errors) {
      if (error) {
        std::rethrow_exception(error);
      }
    }
    if (consume && !publish()) {
      return result;
    }
  }
  if (consume) {
    decltype(result.nets){}.swap(result.nets);
  }
  CTSLOG.info(Loc::current(), "CTS signal net import: wall_s=", net_import_monitor.getElapsedSeconds(), ", cpu_s=", net_import_monitor.getCPUSeconds());
  decltype(route_order){}.swap(route_order);
  decltype(valid_rc){}.swap(valid_rc);
  decltype(errors){}.swap(errors);
  result.net_capacity_hint = 0U;
  decltype(nets){}.swap(nets);
  decltype(net_locations){}.swap(net_locations);
  decltype(net_ordinals){}.swap(net_ordinals);
  decltype(net_order){}.swap(net_order);
  const auto net_publication_done = std::chrono::steady_clock::now();
  if (ordered_signal_bounds != nullptr) {
    // Occupancy accumulation is floating-point and uses physical iDB net
    // order. FastSTA assigns IDs using canonical name order.
    const auto bound_count
        = std::accumulate(signal_bounds.begin(), signal_bounds.end(), std::size_t{0}, [](auto sum, const auto& bounds) { return sum + bounds.size(); });
    ordered_signal_bounds->reserve(bound_count);
    for (std::size_t ordinal = 0; ordinal < ranges.size(); ++ordinal) {
      const auto& range = ranges[ordinal];
      if (range.imported) {
        const auto begin = signal_bounds[range.shard].begin() + range.first;
        ordered_signal_bounds->insert(ordered_signal_bounds->end(), begin, begin + range.count);
      } else {
        appendSignalNetBounds(input_nets[ordinal], nullptr, *ordered_signal_bounds);
      }
    }
  }
  decltype(signal_bounds){}.swap(signal_bounds);
  decltype(ranges){}.swap(ranges);

  struct TimingArcSet
  {
    idb::LibArc* first;
    std::string source_port;
    std::string sink_port;
    bool combinational;
    bool positive;
    bool negative;
    bool gate_clock_port;
    std::vector<idb::LibArc*> checks;
  };
  std::unordered_map<const idb::LibCell*, std::vector<TimingArcSet>> indexed_arcs;
  for (const auto& [master, cell] : library) {
    if (cell == nullptr || indexed_arcs.contains(cell)) {
      continue;
    }
    auto& entries = indexed_arcs[cell];
    for (const auto& holder : cell->get_cell_arcs()) {
      auto* arc = firstEnabledArc(holder.get());
      if (arc == nullptr) {
        continue;
      }
      TimingArcSet item{.first = arc,
                        .source_port = std::string(arc->get_src_port()),
                        .sink_port = std::string(arc->get_snk_port()),
                        .combinational = isCombinationalArc(arc),
                        .positive = false,
                        .negative = false,
                        .gate_clock_port = false,
                        .checks = {}};
      auto* port = cell->isICG() ? cell->get_cell_port_or_port_bus(item.source_port.c_str()) : nullptr;
      item.gate_clock_port = port != nullptr && (port->isClock() || port->get_clock_gate_clock_pin());
      for (const auto& candidate : holder->get_arcs()) {
        if (candidate == nullptr || candidate->isDisableArc() != 0U) {
          continue;
        }
        item.positive |= candidate->isPositiveArc() != 0U;
        item.negative |= candidate->isNegativeArc() != 0U;
        if (candidate->isSetupArc() || candidate->isHoldArc() || candidate->isRecoveryArc() || candidate->isRemovalArc()) {
          item.checks.push_back(candidate.get());
        }
      }
      entries.push_back(std::move(item));
    }
  }
  const auto& arc_index = std::as_const(indexed_arcs);
  const auto& instances = _idb_design->get_instance_list()->get_instance_list();
  const auto append_instance = [&](idb::IdbInstance* instance, WrapperTimingGraph& local) -> void {
    if (instance == nullptr || instance->get_cell_master() == nullptr) {
      return;
    }
    const auto master_name = instance->get_cell_master()->get_name();
    auto* lib_cell = liberty_cell(master_name);
    if (lib_cell == nullptr) {
      return;
    }
    for (const auto& entry : arc_index.at(lib_cell)) {
      const auto& source_port = entry.source_port;
      const auto& sink_port = entry.sink_port;
      auto* arc = entry.first;
      auto* source_pin = instance->get_pin(source_port);
      if (source_pin == nullptr) {
        source_pin = instance->get_pin_by_term(source_port);
      }
      auto* sink_pin = instance->get_pin(sink_port);
      if (sink_pin == nullptr) {
        sink_pin = instance->get_pin_by_term(sink_port);
      }
      const auto source_name = consume ? std::string{} : canonicalPinName(source_pin);
      const auto sink_name = consume ? std::string{} : canonicalPinName(sink_pin);
      const bool source_live = consume ? node_index.contains(source_pin) : snapshot_index.contains(source_name);
      const bool sink_live = consume ? node_index.contains(sink_pin) : snapshot_index.contains(sink_name);
      const auto valid_name = [&](const idb::IdbPin* pin, const std::string& name) {
        return consume ? pin != nullptr && !instance->get_name().empty() && !pin->get_pin_name_ref().empty() : !name.empty();
      };
      const auto note_unsupported = [&] {
        noteUnsupportedArc(local, instance->get_name(), master_name, source_port, sink_port, consume ? canonicalPinName(source_pin) : source_name,
                           consume ? canonicalPinName(sink_pin) : sink_name, source_live, sink_live);
      };
      const auto timing_type = arc->get_timing_type();
      if (entry.combinational) {
        if (!source_live && !sink_live) {
          continue;
        }
        if (sink_pin != nullptr && sink_pin->get_net() == nullptr) {
          continue;
        }
        // A combinational arc is only live when both endpoints sit on a signal
        // net. ASAP7's SIMPLE Liberty declares CON -> SN arcs inside FAx1, where
        // CON is an output pin that a half-adder use leaves unconnected; the arc
        // then carries nothing and must not invalidate the whole graph.
        if (source_pin != nullptr && source_pin->get_net() == nullptr) {
          continue;
        }
        if (source_pin == nullptr || sink_pin == nullptr || !valid_name(source_pin, source_name) || !valid_name(sink_pin, sink_name) || !source_live
            || !sink_live) {
          note_unsupported();
          continue;
        }
        local.arcs.push_back(WrapperTimingArc{.inst_name = consume ? std::string{} : instance->get_name(),
                                              .cell_master = master_name,
                                              .input_port = source_port,
                                              .output_port = sink_port,
                                              .input_pin = source_name,
                                              .output_pin = sink_name,
                                              .positive_unate = entry.positive,
                                              .negative_unate = entry.negative,
                                              .clock_gate_boundary = entry.gate_clock_port && source_pin->get_term() != nullptr,
                                              .source_input = consume ? source_pin : nullptr,
                                              .source_output = consume ? sink_pin : nullptr});
        continue;
      }

      if ((timing_type == idb::LibArc::TimingType::kRisingEdge || timing_type == idb::LibArc::TimingType::kFallingEdge) && sink_live
          && (source_pin == nullptr || source_pin->get_net() != nullptr)) {
        if (source_pin == nullptr || sink_pin == nullptr || !valid_name(source_pin, source_name) || !valid_name(sink_pin, sink_name)) {
          note_unsupported();
          continue;
        }
        local.launches.push_back(WrapperTimingLaunch{.inst_name = instance->get_name(),
                                                     .cell_master = master_name,
                                                     .clock_port = source_port,
                                                     .output_port = sink_port,
                                                     .clock_pin = consume ? canonicalPinName(source_pin) : source_name,
                                                     .output_pin = consume ? canonicalPinName(sink_pin) : sink_name,
                                                     .clock_transition = toWrapperTransition(arc),
                                                     .source_clock = consume ? source_pin : nullptr,
                                                     .source_output = consume ? sink_pin : nullptr});
        continue;
      }

      for (auto* check : entry.checks) {
        if (!sink_live || (source_pin != nullptr && source_pin->get_net() == nullptr)) {
          continue;
        }
        if (source_pin == nullptr || sink_pin == nullptr || !valid_name(source_pin, source_name) || !valid_name(sink_pin, sink_name)) {
          note_unsupported();
          continue;
        }
        const bool setup = check->isSetupArc() || check->isRecoveryArc();
        local.checks.push_back(WrapperTimingCheck{.inst_name = instance->get_name(),
                                                  .cell_master = master_name,
                                                  .clock_port = source_port,
                                                  .data_port = sink_port,
                                                  .clock_pin = consume ? canonicalPinName(source_pin) : source_name,
                                                  .data_pin = consume ? canonicalPinName(sink_pin) : sink_name,
                                                  .kind = setup ? WrapperTimingCheckKind::kSetup : WrapperTimingCheckKind::kHold,
                                                  .clock_transition = toWrapperTransition(check),
                                                  .clock_gating = lib_cell->isICG(),
                                                  .asynchronous = check->isRecoveryArc() || check->isRemovalArc(),
                                                  .source_clock = consume ? source_pin : nullptr,
                                                  .source_data = consume ? sink_pin : nullptr});
      }
    }
  };

  const auto collect_instances = [&](std::span<idb::IdbInstance* const> inputs, WrapperTimingGraph& output) {
    const auto shard_count = std::min(inputs.size(), static_cast<std::size_t>(workers));
    std::vector<WrapperTimingGraph> shards(shard_count);
    errors.assign(shard_count, {});
#pragma omp parallel for schedule(static) num_threads(workers) if (!omp_in_parallel() && shard_count > 1)
    for (std::ptrdiff_t shard = 0; shard < std::ssize(shards); ++shard) {
      try {
        const auto start = inputs.size() * shard / shard_count;
        const auto end = inputs.size() * (shard + 1U) / shard_count;
        for (auto index = start; index < end; ++index) {
          append_instance(inputs[index], shards[shard]);
        }
      } catch (...) {
        errors[shard] = std::current_exception();
      }
    }
    for (const auto& error : errors) {
      if (error) {
        std::rethrow_exception(error);
      }
    }
    for (auto& shard : shards) {
      output.unsupported_arc_count += shard.unsupported_arc_count;
      for (auto& sample : shard.unsupported_arc_samples) {
        if (output.unsupported_arc_samples.size() < kUnsupportedArcSamples) {
          output.unsupported_arc_samples.push_back(std::move(sample));
        }
      }
    }
    const auto merge = [&](auto member) {
      auto& target = output.*member;
      std::size_t count = 0U;
      for (const auto& shard : shards) {
        count += (shard.*member).size();
      }
      target.reserve(count);
      for (auto& shard : shards) {
        std::ranges::move(shard.*member, std::back_inserter(target));
      }
    };
    merge(&WrapperTimingGraph::arcs);
    merge(&WrapperTimingGraph::launches);
    merge(&WrapperTimingGraph::checks);
  };

  const auto sort_arcs = [](std::vector<WrapperTimingArc>& arcs) {
    const auto identity = [](const WrapperTimingArc& arc) {
      // Instance names are compared before pin names, so the common instance
      // prefix need not be materialized on the live path.
      const auto& instance = arc.source_input ? arc.source_input->get_instance()->get_name() : arc.inst_name;
      const auto& input = arc.source_input ? arc.source_input->get_pin_name_ref() : arc.input_pin;
      const auto& output = arc.source_output ? arc.source_output->get_pin_name_ref() : arc.output_pin;
      return std::tuple<std::string_view, std::string_view, std::string_view, std::string_view, std::string_view, std::string_view>{
          instance, arc.input_port, arc.output_port, input, output, arc.cell_master};
    };
    std::ranges::sort(arcs, [&](const auto& lhs, const auto& rhs) {
      return std::tuple{identity(lhs), lhs.positive_unate, lhs.negative_unate, lhs.clock_gate_boundary}
             < std::tuple{identity(rhs), rhs.positive_unate, rhs.negative_unate, rhs.clock_gate_boundary};
    });
    auto merged = arcs.begin();
    for (auto arc = arcs.begin(); arc != arcs.end(); ++arc) {
      const bool same_edge = merged != arcs.begin() && identity(*std::prev(merged)) == identity(*arc);
      if (!same_edge) {
        if (merged != arc) {
          *merged = std::move(*arc);
        }
        ++merged;
        continue;
      }
      auto& retained = *std::prev(merged);
      retained.positive_unate |= arc->positive_unate;
      retained.negative_unate |= arc->negative_unate;
      retained.clock_gate_boundary |= arc->clock_gate_boundary;
    }
    arcs.erase(merged, arcs.end());
  };

  if (consume) {
    // Combinational arcs are ordered by instance name first. Equal-name
    // instances stay together so a duplicate edge cannot cross a batch.
    std::vector<idb::IdbInstance*> ordered_instances;
    ordered_instances.reserve(instances.size());
    std::unordered_map<const idb::IdbCellMaster*, std::size_t> arc_counts;
    for (auto* instance : instances) {
      if (instance == nullptr || instance->get_cell_master() == nullptr) {
        continue;
      }
      ordered_instances.push_back(instance);
      auto* master = instance->get_cell_master();
      auto [count, first_master] = arc_counts.try_emplace(master, 0U);
      if (first_master) {
        if (auto* cell = liberty_cell(master->get_name()); cell != nullptr) {
          count->second = std::ranges::count_if(cell->get_cell_arcs(), [](const auto& arcs) {
            auto* arc = firstEnabledArc(arcs.get());
            return arc != nullptr && isCombinationalArc(arc);
          });
        }
      }
      result.arc_capacity_hint += count->second;
    }
    sortTimingInput(ordered_instances, workers, [](auto* first, auto* second) { return first->get_name() < second->get_name(); });
    std::vector<WrapperTimingLaunch> launches;
    std::vector<WrapperTimingCheck> checks;
    for (std::size_t first = 0U; first < ordered_instances.size();) {
      auto end = std::min(first + live_batch_size, ordered_instances.size());
      while (end < ordered_instances.size() && ordered_instances[end - 1U]->get_name() == ordered_instances[end]->get_name()) {
        ++end;
      }
      collect_instances(std::span(ordered_instances).subspan(first, end - first), result);
      std::ranges::move(result.launches, std::back_inserter(launches));
      std::ranges::move(result.checks, std::back_inserter(checks));
      result.launches.clear();
      result.checks.clear();
      sort_arcs(result.arcs);
      if (result.unsupported_arc_count == 0U && !publish()) {
        return result;
      }
      result.arcs.clear();
      first = end;
    }
    result.arc_capacity_hint = 0U;
    result.launches = std::move(launches);
    result.checks = std::move(checks);
  } else {
    collect_instances(instances, result);
    sort_arcs(result.arcs);
  }
  decltype(node_index){}.swap(node_index);
  decltype(snapshot_index){}.swap(snapshot_index);
  std::ranges::sort(result.launches, [](const auto& lhs, const auto& rhs) -> bool {
    return std::tie(lhs.clock_pin, lhs.output_pin, lhs.cell_master, lhs.clock_port, lhs.output_port, lhs.clock_transition)
           < std::tie(rhs.clock_pin, rhs.output_pin, rhs.cell_master, rhs.clock_port, rhs.output_port, rhs.clock_transition);
  });
  result.launches.erase(std::ranges::unique(result.launches, {},
                                            [](const auto& launch) -> auto { return std::tie(launch.clock_pin, launch.output_pin, launch.clock_transition); })
                            .begin(),
                        result.launches.end());
  std::ranges::sort(result.checks, [](const auto& lhs, const auto& rhs) -> bool {
    return std::tie(lhs.clock_pin, lhs.data_pin, lhs.kind, lhs.clock_transition, lhs.asynchronous, lhs.cell_master, lhs.clock_port, lhs.data_port)
           < std::tie(rhs.clock_pin, rhs.data_pin, rhs.kind, rhs.clock_transition, rhs.asynchronous, rhs.cell_master, rhs.clock_port, rhs.data_port);
  });
  result.checks.erase(std::ranges::unique(result.checks, {},
                                          [](const auto& check) -> auto {
                                            return std::tie(check.clock_pin, check.data_pin, check.kind, check.clock_transition, check.asynchronous);
                                          })
                          .begin(),
                      result.checks.end());
  if (result.unsupported_arc_count > 0U) {
    result.status = WrapperTimingGraphStatus::kUnsupported;
    result.diagnostic = "one or more combinational Liberty arcs cannot be joined to live instance pins";
    for (const auto& sample : result.unsupported_arc_samples) {
      result.diagnostic += " | " + sample;
    }
    return result;
  }
  if (!publish()) {
    return result;
  }
  if (consume) {
    decltype(result.arcs){}.swap(result.arcs);
    decltype(result.launches){}.swap(result.launches);
    decltype(result.checks){}.swap(result.checks);
  }
  const auto total_runtime_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - graph_start).count();
  result.logic_rc_construction_runtime_s = logic_rc_runtime_s;
  result.graph_construction_runtime_s = std::max(0.0, total_runtime_s - logic_rc_runtime_s);
  if (consume) {
    CTSLOG.info(Loc::current(), "CTS timing input stages: net_roster_s=", std::chrono::duration<double>(net_input_done - graph_start).count(),
                ", pin_roster_and_import_s=", std::chrono::duration<double>(pin_input_done - net_input_done).count(),
                ", net_routing_and_import_s=", std::chrono::duration<double>(net_publication_done - pin_input_done).count(),
                ", arc_check_and_occupancy_s=", total_runtime_s - std::chrono::duration<double>(net_publication_done - graph_start).count());
  }
  return result;
}

}  // namespace icts
