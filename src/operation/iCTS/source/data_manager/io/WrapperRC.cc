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

#include "IdbLayer.h"
#include "IdbLayerShape.h"
#include "IdbLayout.h"
#include "IdbUnits.h"
#include "IdbViaMaster.h"
#include "IdbVias.h"
#include "Logger.hh"
#include "Wrapper.hh"
#include "CtsDesignSource.hh"
#include "config/Config.hh"
#include "wire/ClockRouteSegmentRC.hh"
#include "wire/ClockWireGeometry.hh"

namespace icts {
namespace {

auto requireLayout(idb::IdbLayout* layout, const char* metric) -> idb::IdbLayout*
{
  if (layout == nullptr) {
    CTSLOG.error(Loc::current(), "Wrapper: iDB layout is unavailable for required wire ", metric, " query.");
  }
  if (layout->get_units() == nullptr) {
    CTSLOG.error(Loc::current(), "Wrapper: iDB units are unavailable for required wire ", metric, " query.");
  }
  if (layout->get_layers() == nullptr) {
    CTSLOG.error(Loc::current(), "Wrapper: iDB layers are unavailable for required wire ", metric, " query.");
  }
  return layout;
}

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

auto queryRoutingLayer(idb::IdbLayout* layout, int routing_layer, const char* metric) -> idb::IdbLayerRouting*
{
  layout = requireLayout(layout, metric);
  auto& routing_layers = layout->get_layers()->get_routing_layers();
  const int routing_layer_id = routing_layer - 1;
  if (routing_layer_id < 0) {
    CTSLOG.error(Loc::current(), "Wrapper: routing layer ", routing_layer, " is out of range for required wire ", metric, " query.");
  }
  const auto layer_index = static_cast<std::size_t>(routing_layer_id);
  if (layer_index >= routing_layers.size()) {
    CTSLOG.error(Loc::current(), "Wrapper: routing layer ", routing_layer, " is out of range for required wire ", metric, " query.");
  }
  auto* layer = dynamic_cast<idb::IdbLayerRouting*>(routing_layers.at(layer_index));
  if (layer == nullptr) {
    CTSLOG.error(Loc::current(), "Wrapper: routing layer ", routing_layer, " is not a routing layer.");
  }
  return layer;
}

auto queryWidthUm(idb::IdbLayout* layout, idb::IdbLayerRouting* layer, std::optional<double> wire_width_um) -> std::optional<double>
{
  if (wire_width_um.has_value()) {
    return std::isfinite(*wire_width_um) && *wire_width_um > 0.0 ? wire_width_um : std::nullopt;
  }
  if (layout == nullptr || layer == nullptr || layout->get_units() == nullptr) {
    return std::nullopt;
  }
  const auto dbu_per_um = layout->get_units()->get_micron_dbu();
  if (dbu_per_um <= 0 || layer->get_width() <= 0) {
    return std::nullopt;
  }
  return static_cast<double>(layer->get_width()) / static_cast<double>(dbu_per_um);
}

auto resolveWidthUm(idb::IdbLayout* layout, idb::IdbLayerRouting* layer, std::optional<double> wire_width_um) -> double
{
  const auto width_um = queryWidthUm(layout, layer, wire_width_um);
  if (!width_um.has_value()) {
    CTSLOG.error(Loc::current(), "Wrapper: routing-layer width is unavailable or invalid.");
  }
  return *width_um;
}

auto resolveLefLayerCapacitanceOrZero(double value, idb::IdbLayerRouting* layer, const char* attribute, Wrapper::LefCapacitanceWarningLog& warning_log)
    -> std::optional<double>
{
  const auto resolved = wrapper_io::LefLayerCapacitanceOrZero(value);
  if (!resolved.has_value()) {
    return std::nullopt;
  }
  if (value == -1.0) {
    const std::string name = layer != nullptr ? layer->get_name() : std::string{"<unknown>"};
    bool should_warn = false;
    {
      std::scoped_lock lock(warning_log.mutex);
      should_warn = warning_log.reported.insert(name + "/" + attribute).second;
    }
    if (should_warn) {
      CTSLOG.warn(Loc::current(), "Wrapper: routing layer '", name, "' has no LEF ", attribute, "; using 0 instead of the -1 sentinel.");
    }
  }
  return resolved;
}

auto requireDefinedLayerCapacitance(double value, idb::IdbLayerRouting* layer, const char* attribute, Wrapper::LefCapacitanceWarningLog& warning_log) -> double
{
  const auto resolved = resolveLefLayerCapacitanceOrZero(value, layer, attribute, warning_log);
  if (!resolved.has_value()) {
    const std::string name = layer != nullptr ? layer->get_name() : std::string{"<unknown>"};
    CTSLOG.error(Loc::current(), "Wrapper: routing layer '", name, "' has invalid LEF ", attribute, " capacitance=", value, ".");
  }
  return *resolved;
}

auto buildWireCapacitanceProfile(idb::IdbLayerRouting* layer, double length_um, double width_um, Wrapper::LefCapacitanceWarningLog& warning_log)
    -> Wrapper::WireCapacitanceProfile
{
  const double area_cap_pf = requireDefinedLayerCapacitance(layer->get_capacitance(), layer, "CAPACITANCE", warning_log) * length_um * width_um;
  const double edge_cap_pf
      = requireDefinedLayerCapacitance(layer->get_edge_capacitance(), layer, "EDGECAPACITANCE", warning_log) * 2.0 * (length_um + width_um);
  // LEF/DEF 5.8 defines EDGECAPACITANCE as scalar peripheral capacitance,
  // not an explicit aggressor coupling. This nominal profile stays grounded
  // and is what capacitance limits are checked against. The coupled corner
  // (peripheral share counted twice) is applied by its consumers: FastSTA's
  // late analysis and the affine clock segment timing model.
  const double ground_cap_pf = area_cap_pf + edge_cap_pf;
  const double coupling_cap_pf = 0.0;
  return Wrapper::WireCapacitanceProfile{
      .area_cap_pf = area_cap_pf,
      .edge_cap_pf = edge_cap_pf,
      .ground_cap_pf = ground_cap_pf,
      .coupling_cap_pf = coupling_cap_pf,
      .timing_coupling_factor = 0.0,
      .total_cap_pf = ground_cap_pf + coupling_cap_pf,
      .timing_effective_cap_pf = ground_cap_pf,
  };
}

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
  if (routing_layer <= 0 || !std::isfinite(length_um) || length_um < 0.0) {
    return std::nullopt;
  }
  if (length_um == 0.0) {
    return 0.0;
  }
  if (!is_layout_ready()) {
    return std::nullopt;
  }
  auto* layer = findRoutingLayer(_idb_layout, routing_layer);
  const auto width_um = queryWidthUm(_idb_layout, layer, wire_width_um);
  if (layer == nullptr || !width_um.has_value()) {
    return std::nullopt;
  }
  const double resistance_ohm = layer->get_resistance() * length_um / *width_um;
  return std::isfinite(resistance_ohm) && resistance_ohm >= 0.0 ? std::optional<double>{resistance_ohm} : std::nullopt;
}

auto Wrapper::queryWireCapacitance(int routing_layer, double length_um, std::optional<double> wire_width_um) const -> std::optional<double>
{
  if (_design_source != nullptr) {
    const auto profile = _design_source->queryWireCapacitanceProfile(routing_layer, length_um, wire_width_um);
    return profile.has_value() ? std::optional<double>{profile->total_cap_pf} : std::nullopt;
  }
  if (routing_layer <= 0 || !std::isfinite(length_um) || length_um < 0.0) {
    return std::nullopt;
  }
  if (length_um == 0.0) {
    return 0.0;
  }
  if (!is_layout_ready()) {
    return std::nullopt;
  }
  auto* layer = findRoutingLayer(_idb_layout, routing_layer);
  const auto width_um = queryWidthUm(_idb_layout, layer, wire_width_um);
  if (layer == nullptr || !width_um.has_value()) {
    return std::nullopt;
  }
  const auto profile = buildWireCapacitanceProfile(layer, length_um, *width_um);
  return isValidCapacitanceProfile(profile) ? std::optional<double>{profile.total_cap_pf} : std::nullopt;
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
  if (length_um == 0.0) {
    return 0.0;
  }
  auto* layer = queryRoutingLayer(_idb_layout, routing_layer, "resistance");
  const double width_um = resolveWidthUm(_idb_layout, layer, wire_width_um);
  return requireFiniteNonNegative(layer->get_resistance() * length_um / width_um, "resistance");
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
  if (length_um == 0.0) {
    return 0.0;
  }
  auto* layer = queryRoutingLayer(_idb_layout, routing_layer, "capacitance");
  const double width_um = resolveWidthUm(_idb_layout, layer, wire_width_um);
  return requireCapacitanceProfile(buildWireCapacitanceProfile(layer, length_um, width_um, _lef_capacitance_warning_log)).total_cap_pf;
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
  if (length_um == 0.0) {
    return {};
  }
  auto* layer = queryRoutingLayer(_idb_layout, routing_layer, "capacitance");
  const double width_um = resolveWidthUm(_idb_layout, layer, wire_width_um);
  return requireCapacitanceProfile(buildWireCapacitanceProfile(layer, length_um, width_um, _lef_capacitance_warning_log));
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
