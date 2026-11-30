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
 * @file WrapperRC.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-29
 * @brief Wrapper-backed wire RC queries for iCTS.
 */
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "Logger.hh"
#include "Wrapper.hh"
#include "CtsDesignSource.hh"
#include "config/Config.hh"
#include "wire/ClockRouteSegmentRC.hh"
#include "wire/ClockWireGeometry.hh"

namespace icts {
namespace {

constexpr double kOppositeSwitchingCouplingFactor = 2.0;


auto requireWireRcQuery(const char* metric, int routing_layer, double length_um) -> void
{
  if (routing_layer <= 0) {
    CTSLOG.error(Loc::current(), "Wrapper: required wire ", metric, " query needs a positive routing layer.");
  }
  if (!std::isfinite(length_um) || length_um < 0.0) {
    CTSLOG.error(Loc::current(), "Wrapper: required wire ", metric, " query needs a finite non-negative length, got ", length_um, " um.");
  }
}

// An unrelated uncharacterized routing plane can prevent construction
// of the full spatial technology. Use the declared default vias up to
// the selected layer for the pin-access sizing scenario only. On each
// lower plane charge a single enclosed metal rectangle, never both
// overlapping landings. The destination wire already owns its metal.
auto accessStack(idb::IdbLayout* layout, int layer, int dbu) -> std::optional<double>
{
  if (layer <= 1 || dbu <= 0 || !layout->get_via_list())
    return std::nullopt;
  const auto& layers = layout->get_layers()->get_routing_layers();
  if (static_cast<std::size_t>(layer) > layers.size())
    return std::nullopt;
  double sum = 0.0;
  for (int i = 1; i < layer; ++i) {
    auto* low = dynamic_cast<idb::IdbLayerRouting*>(layers[i - 1]);
    if (!low)
      return std::nullopt;
    const auto area = wrapper_io::LefLayerCapacitanceOrZero(low->get_capacitance());
    const auto edge = wrapper_io::LefLayerCapacitanceOrZero(low->get_edge_capacitance());
    if (!area || !edge)
      return std::nullopt;
    std::optional<double> best;
    for (auto* via : layout->get_via_list()->get_via_list()) {
      auto* master = via ? via->get_instance() : nullptr;
      if (!master || !master->is_default())
        continue;
      auto* bottom = master->get_bottom_layer_shape();
      auto* top = master->get_top_layer_shape();
      if (!bottom || !top || bottom->get_layer() != low || top->get_layer() != layers[i])
        continue;
      double landing = 0.0;
      for (const auto* rect : bottom->get_rect_list()) {
        if (!rect)
          continue;
        const double w = (static_cast<double>(rect->get_high_x()) - rect->get_low_x()) / dbu;
        const double h = (static_cast<double>(rect->get_high_y()) - rect->get_low_y()) / dbu;
        if (w > 0.0 && h > 0.0)
          landing = std::max(landing, w * h * *area + 2.0 * (w + h) * *edge);
      }
      if (landing > 0.0 && (!best || landing < *best))
        best = landing;
    }
    if (!best)
      return std::nullopt;
    sum += *best;
  }
  return sum;
}

auto requireRoutingLayer(const Config& config) -> int
{
  const auto& routing_layers = config.get_routing_layers();
  if (routing_layers.empty() || routing_layers.front() == 0U) {
    CTSLOG.error(Loc::current(), "Wrapper: routing layer is not configured for clock route segment RC.");
  }
  return static_cast<int>(routing_layers.front());
}

auto resolveWireWidth(const Config& config) -> std::optional<double>
{
  const double wire_width_um = config.get_wire_width();
  return wire_width_um > 0.0 ? std::optional<double>{wire_width_um} : std::nullopt;
}





// iDB keeps the LEF "attribute not specified" sentinel (-1) for routing layers
// whose LEF omits CAPACITANCE/EDGECAPACITANCE. Treat that sentinel as "not
// modelled" (0) instead of feeding a negative capacitance into the RC model.


auto requireFiniteNonNegative(double value, const char* metric) -> double
{
  if (!std::isfinite(value) || value < 0.0) {
    CTSLOG.error(Loc::current(), "Wrapper: required wire ", metric, " query produced an invalid value: ", value, ".");
  }
  return value;
}

auto requireCapacitanceProfile(const Wrapper::WireCapacitanceProfile& profile) -> Wrapper::WireCapacitanceProfile
{
  (void) requireFiniteNonNegative(profile.area_cap_pf, "area capacitance");
  (void) requireFiniteNonNegative(profile.edge_cap_pf, "edge capacitance");
  (void) requireFiniteNonNegative(profile.ground_cap_pf, "ground capacitance");
  (void) requireFiniteNonNegative(profile.coupling_cap_pf, "coupling capacitance");
  (void) requireFiniteNonNegative(profile.total_cap_pf, "total capacitance");
  (void) requireFiniteNonNegative(profile.timing_effective_cap_pf, "timing effective capacitance");
  return profile;
}


}  // namespace

auto Wrapper::queryWireResistance(int routing_layer, double length_um, std::optional<double> wire_width_um) const -> std::optional<double>
{
  if (_design_source != nullptr) {
    return _design_source->queryWireResistance(routing_layer, length_um, wire_width_um);
  }
  return std::nullopt;
}

auto Wrapper::queryWireCapacitance(int routing_layer, double length_um, std::optional<double> wire_width_um) const -> std::optional<double>
{
  if (_design_source != nullptr) {
    const auto profile = _design_source->queryWireCapacitanceProfile(routing_layer, length_um, wire_width_um);
    return profile.has_value() ? std::optional<double>{profile->total_cap_pf} : std::nullopt;
  }
  return std::nullopt;
}

auto Wrapper::queryRequiredWireResistance(int routing_layer, double length_um, std::optional<double> wire_width_um) const -> double
{
  requireWireRcQuery("resistance", routing_layer, length_um);
  if (_design_source != nullptr) {
    const auto resistance = _design_source->queryWireResistance(routing_layer, length_um, wire_width_um);
    if (!resistance.has_value()) {
      CTSLOG.error(Loc::current(), "Wrapper: external source wire resistance is unavailable.");
    }
    return requireFiniteNonNegative(resistance.value_or(0.0), "resistance");
  }
  throw std::logic_error("CTS requires an EccDB design source");
}

auto Wrapper::queryRequiredWireCapacitance(int routing_layer, double length_um, std::optional<double> wire_width_um) const -> double
{
  requireWireRcQuery("capacitance", routing_layer, length_um);
  if (_design_source != nullptr) {
    const auto profile = _design_source->queryWireCapacitanceProfile(routing_layer, length_um, wire_width_um);
    if (!profile.has_value()) {
      CTSLOG.error(Loc::current(), "Wrapper: external source wire capacitance is unavailable.");
    }
    return requireFiniteNonNegative(profile.has_value() ? profile->total_cap_pf : 0.0, "capacitance");
  }
  throw std::logic_error("CTS requires an EccDB design source");
}

auto Wrapper::queryRequiredWireCapacitanceProfile(int routing_layer, double length_um, std::optional<double> wire_width_um) const -> WireCapacitanceProfile
{
  requireWireRcQuery("capacitance", routing_layer, length_um);
  if (_design_source != nullptr) {
    const auto profile = _design_source->queryWireCapacitanceProfile(routing_layer, length_um, wire_width_um);
    if (!profile.has_value()) {
      CTSLOG.error(Loc::current(), "Wrapper: external source wire capacitance profile is unavailable.");
    }
    return requireCapacitanceProfile(profile.value_or(WireCapacitanceProfile{
        .timing_coupling_factor = kOppositeSwitchingCouplingFactor}));
  }
  throw std::logic_error("CTS requires an EccDB design source");
}

auto Wrapper::queryRequiredClockTimingWireCapacitanceProfile(int routing_layer, double length_um, std::optional<double> wire_width_um) const
    -> WireCapacitanceProfile
{
  return queryRequiredWireCapacitanceProfile(routing_layer, length_um, wire_width_um);
}

auto Wrapper::queryConfiguredClockRouteSegmentRc(const Config& config) const -> ClockRouteSegmentRc
{
  const auto dbu_per_um = queryDbUnit();
  if (!dbu_per_um.has_value()) {
    CTSLOG.error(Loc::current(), "Wrapper: DBU-per-micron is unavailable for configured clock route segment RC.");
  }
  const auto routing_layer = requireRoutingLayer(config);
  const auto wire_width_um = resolveWireWidth(config);
  return ClockRouteSegmentRc{
      .dbu_per_um = *dbu_per_um,
      .resistance_per_um_ohm = queryRequiredWireResistance(routing_layer, 1.0, wire_width_um),
      .capacitance_per_um_pf = queryRequiredWireCapacitance(routing_layer, 1.0, wire_width_um),
      .timing_capacitance_per_um_pf = queryRequiredClockTimingWireCapacitanceProfile(routing_layer, 1.0, wire_width_um).timing_effective_cap_pf,
  };
}

auto Wrapper::queryConfiguredClockRouteSegmentRcAffine(const Config& config, const ClockWireTechnology* technology) const -> ClockRouteSegmentRc
{
  auto rc = queryConfiguredClockRouteSegmentRc(config);
  const auto routing_layer = requireRoutingLayer(config);
  auto* layer = queryRoutingLayer(_idb_layout, routing_layer, "capacitance");
  const double width_um = resolveWidthUm(_idb_layout, layer, resolveWireWidth(config));
  // LEF perimeter capacitance is 2 * edge_cap * (length + width).
  // Only its length term scales with a branch; its width term occurs once.
  const double edge_capacitance = requireDefinedLayerCapacitance(layer->get_edge_capacitance(), layer, "EDGECAPACITANCE", _lef_capacitance_warning_log);
  rc.capacitance_end_pf = 2.0 * edge_capacitance * width_um;
  rc.capacitance_per_um_pf -= rc.capacitance_end_pf;
  // The driver load is the coupled (late) corner that FastSTA balances against:
  // the lateral (edge) share switches against an opposing neighbor and counts
  // twice. Legality and distributed wire delay keep the grounded LEF value.
  rc.timing_capacitance_end_pf = 2.0 * rc.capacitance_end_pf;
  rc.timing_capacitance_per_um_pf = rc.capacitance_per_um_pf + 2.0 * edge_capacitance;
  const auto index = static_cast<std::size_t>(routing_layer - 1);
  if (!technology)
    rc.access_stack_pf = accessStack(_idb_layout, routing_layer, rc.dbu_per_um);
  if (technology != nullptr && index < technology->layers.size()) {
    rc.configured_width_um = resolveWireWidth(config);
    rc.coupling_layer = DescribeClockWireCoupling(*technology, index);
    rc.metal_width_um = static_cast<double>(std::llround(ClockWireWidthDbu(*technology, index, rc.configured_width_um))) / technology->dbu_per_um;
  }
  return rc;
}

}  // namespace icts
