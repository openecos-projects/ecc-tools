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
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "ResExtractor.hpp"

#include <algorithm>
#include <cmath>
#include <span>
#include <string>
#include <vector>

#include "DataManager.hpp"
#include "EdgeEtchInterval.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "NetResistanceContext.hpp"
#include "ProcessBinding.hpp"
#include "ProcessConductor.hpp"
#include "ProcessEffectType.hpp"
#include "ProcessEvaluator.hpp"
#include "ProcessSpatialEvaluator.hpp"
#include "ProcessVia.hpp"
#include "TopoEdge.hpp"
#include "Utility.hpp"
#include "WireResistanceGeometry.hpp"

namespace ircx {
namespace {

constexpr double kMinPinPadResOhm = 1e-3;
constexpr double kViaLandingSquares = 0.425;

// Native process inputs may provide a nominal scalar alongside a spacing table.
WireResistanceModel intervalResistanceModel(const ProcessConductor& conductor)
{
  if (!conductor.get_resistivity_by_width_thickness_table().get_is_empty()) {
    return WireResistanceModel::kResistivityByWidthThickness;
  }
  if (conductor.get_resistivity() > 0) {
    return WireResistanceModel::kResistivity;
  }
  if (!conductor.get_sheet_resistance_by_width_table().get_is_empty()) {
    return WireResistanceModel::kSheetByWidth;
  }
  if (conductor.get_sheet_resistance() > 0) {
    return WireResistanceModel::kSheet;
  }
  return conductor.get_resistance_model();
}

double temperatureFactor(double temperature, double nominal, double first, double second)
{
  const double delta = temperature - nominal;
  return 1.0 + first * delta + second * delta * delta;
}

ProcessResult<double> evaluateWireResistance(Database& database, CornerData& corner_data, const ProcessConductor& conductor,
                                             TopoEdge& edge, std::span<EdgeEtchInterval> edge_intervals,
                                             const WireEndpoints& endpoints, std::span<const GTLRectInt> stdcell_pins)
{
  const auto model = intervalResistanceModel(conductor);
  if (model == WireResistanceModel::kNone) {
    return 0.0;
  }

  const double micron_per_dbu = 1.0 / database.get_layout_data().get_dbu_per_micron();
  const double dbu_to_scaled_um = micron_per_dbu * corner_data.get_half_node_scale_factor();
  const ActiveWireSpans active = computeActiveWireSpans(database.get_topo_pool(), edge, endpoints, stdcell_pins, dbu_to_scaled_um);

  const bool apply_lo_via = !active.spans_um.empty() && active.lo_via_landing
                            && (active.spans_um.front().first <= active.segment_start_um + 1e-12);
  const bool apply_hi_via = !active.spans_um.empty() && active.hi_via_landing
                            && (active.spans_um.back().second >= active.segment_end_um - 1e-12);
  bool lo_via_applied = false;
  bool hi_via_applied = false;

  double resistance = 0.0;
  for (const EdgeEtchInterval& edge_interval : edge_intervals) {
    const double overlap_start = std::max(edge_interval.get_start_coord(), active.segment_start_um);
    const double overlap_end = std::min(edge_interval.get_end_coord(), active.segment_end_um);
    if (overlap_end <= overlap_start) {
      continue;
    }

    const auto& drawn = edge_interval.get_drawn_geometry();
    const auto& segment = edge_interval.get_resistance_segment();

    bool had_active_overlap = false;
    for (const auto& [act_lo, act_hi] : active.spans_um) {
      const double sub_lo = std::max(overlap_start, act_lo);
      const double sub_hi = std::min(overlap_end, act_hi);
      if (sub_hi <= sub_lo) {
        continue;
      }
      had_active_overlap = true;
      const auto value = conductor.get_thickness_polynomial()
                             ? integrateWireResistance(conductor, drawn, segment, sub_lo, sub_hi, corner_data.get_tmpr(),
                                                       corner_data.get_global_tmpr(), model)
                             : evaluateWireResistanceFromGeometry(conductor, drawn, segment.geometry, sub_hi - sub_lo,
                                                                  corner_data.get_tmpr(), corner_data.get_global_tmpr(), model);
      if (!value) {
        return value.error;
      }
      resistance += *value;
    }

    if (!had_active_overlap) {
      const auto check_val = conductor.get_thickness_polynomial()
                                 ? integrateWireResistance(conductor, drawn, segment, overlap_start, overlap_end,
                                                           corner_data.get_tmpr(), corner_data.get_global_tmpr(), model)
                                 : evaluateWireResistanceFromGeometry(conductor, drawn, segment.geometry, overlap_end - overlap_start,
                                                                      corner_data.get_tmpr(), corner_data.get_global_tmpr(), model);
      if (!check_val) {
        return check_val.error;
      }
      continue;
    }

    auto add_via_pad_spreading = [&](double endpoint_pos) -> ProcessResult<double> {
      EffectiveWireGeometry pad_geom = segment.geometry;
      if (conductor.get_thickness_polynomial()) {
        auto g = evaluateSegmentGeometry(conductor, drawn, segment, endpoint_pos, ProcessEffectType::kResistance);
        if (!g) {
          return g.error;
        }
        pad_geom = *g;
      }
      return evaluateWireResistanceFromGeometry(conductor, drawn, pad_geom, kViaLandingSquares * pad_geom.width,
                                                corner_data.get_tmpr(), corner_data.get_global_tmpr(), model);
    };

    if (apply_lo_via && !lo_via_applied && overlap_start <= active.segment_start_um + 1e-12) {
      const auto pad_val = add_via_pad_spreading(overlap_start);
      if (!pad_val) {
        return pad_val.error;
      }
      resistance += *pad_val;
      lo_via_applied = true;
    }
    if (apply_hi_via && !hi_via_applied && overlap_end >= active.segment_end_um - 1e-12) {
      const auto pad_val = add_via_pad_spreading(overlap_end);
      if (!pad_val) {
        return pad_val.error;
      }
      resistance += *pad_val;
      hi_via_applied = true;
    }
  }

  if (active.touched_stdcell_pin && active.seg_hi_dbu > active.seg_lo_dbu && resistance < kMinPinPadResOhm) {
    resistance = kMinPinPadResOhm;
  }
  return resistance;
}

ProcessResult<double> evaluateViaResistanceNative(Database& database, CornerData& corner_data, const ProcessVia& via, TopoEdge& edge)
{
  const double micron_per_dbu = 1.0 / database.get_layout_data().get_dbu_per_micron();
  GTLRectInt& via_shape = edge.get_shape();
  const double x_span = (RCXUTIL.maxX(via_shape) - RCXUTIL.minX(via_shape)) * micron_per_dbu;
  const double y_span = (RCXUTIL.maxY(via_shape) - RCXUTIL.minY(via_shape)) * micron_per_dbu;
  double length = std::max(x_span, y_span) * corner_data.get_half_node_scale_factor();
  double width = std::min(x_span, y_span) * corner_data.get_half_node_scale_factor();

  double length_etch = 0.0;
  double width_etch = 0.0;
  for (const auto& table : via.get_etch_table_list()) {
    if (table.get_effect_type() == ProcessEffectType::kCapacitance) {
      continue;
    }
    length_etch += table.get_length_table().query(width, length).value_or(0.0);
    width_etch += table.get_width_table().query(width, length).value_or(0.0);
  }
  length = std::max(0.0, length - 2.0 * length_etch);
  width = std::max(0.0, width - 2.0 * width_etch);

  const double area = length * width;
  if (!std::isfinite(area) || area <= 0.0) {
    return "invalid resistance cut area for via " + via.get_layer_name();
  }

  double base = 0.0;
  if (via.get_resistance() > 0.0) {
    if (!std::isfinite(via.get_area()) || via.get_area() <= 0.0) {
      return "RPV requires a positive finite AREA for via " + via.get_layer_name();
    }
    base = via.get_resistance() * (via.get_area() / area);
    if (!std::isfinite(base) || base <= 0.0) {
      return "invalid area-scaled resistance for via " + via.get_layer_name();
    }
  } else {
    base = via.get_resistance_by_area_table().query(area).value_or(0.0);
  }

  double first = 0.0;
  double second = 0.0;
  via.query_tmpr_coefficient(area, first, second);
  const double nominal = via.get_has_nominal_tmpr() ? via.get_nominal_tmpr() : corner_data.get_global_tmpr();
  return base * temperatureFactor(corner_data.get_tmpr(), nominal, first, second);
}

std::string extractNetResistance(Database& database, int32_t corner_idx, int32_t net_idx)
{
  CornerData& corner_data = database.get_corner_data_list()[corner_idx];
  LayerTable& layer_table = database.get_layer_table();
  std::span<TopoEdge> edge_list = database.get_topo_pool().get_net_edge_list(net_idx);
  std::vector<double>& resistance_list = database.get_rc_data().get_corner_net_resistance_list(CornerNetIdx(corner_idx, net_idx));
  NetEtchProfile& net_etch_profile = database.get_corner_net_etch_profile_pool().get_item(CornerNetIdx(corner_idx, net_idx));

  const NetResistanceContext context(database, net_idx, edge_list);
  for (int32_t edge_idx = 0; edge_idx < static_cast<int32_t>(edge_list.size()); ++edge_idx) {
    TopoEdge& edge = edge_list[edge_idx];
    if (edge.get_is_contact()) {
      resistance_list[edge_idx] = TopoEdge::kContactResistance;
      continue;
    }
    if (edge.get_is_via()) {
      const ProcessVia* via = findProcessVia(corner_data, layer_table, edge.get_layer_idx());
      if (!via) {
        return "missing via process binding for design layer " + std::to_string(edge.get_layer_idx());
      }
      const auto value = evaluateViaResistanceNative(database, corner_data, *via, edge);
      if (!value) {
        return value.error;
      }
      resistance_list[edge_idx] = *value;
      continue;
    }

    const ProcessConductor* conductor = findProcessConductor(corner_data, layer_table, edge.get_layer_idx());
    if (!conductor) {
      return "missing conductor process binding for design layer " + std::to_string(edge.get_layer_idx());
    }
    const auto value = evaluateWireResistance(database, corner_data, *conductor, edge,
                                              net_etch_profile.get_edge_interval_list(edge_idx),
                                              context.wireEndpoints(edge),
                                              context.stdcellPinsOnLayer(edge.get_layer_idx()));
    if (!value) {
      return value.error;
    }
    resistance_list[edge_idx] = *value;
  }
  return {};
}

void extractCornerResistance(Database& database, int32_t corner_idx)
{
  const double scale = database.get_corner_data_list()[corner_idx].get_half_node_scale_factor();
  if (!std::isfinite(scale) || scale <= 0.0) {
    RCXLOG.error(Loc::current(), "invalid resistance HALF_NODE_SCALE_FACTOR");
  }
  const int32_t net_num = database.get_layout_data().get_regular_net_num();
  const int32_t thread_num = RCXUTIL.getThreadNum(net_num, RCXDM.getConfig().thread_number);
  std::vector<std::string> errors(net_num);
#pragma omp parallel for schedule(dynamic) num_threads(thread_num)
  for (int32_t net_idx = 0; net_idx < net_num; ++net_idx) {
    errors[net_idx] = extractNetResistance(database, corner_idx, net_idx);
  }
  for (int32_t net_idx = 0; net_idx < net_num; ++net_idx) {
    if (!errors[net_idx].empty()) {
      RCXLOG.error(Loc::current(), "Resistance extraction failed for net ", net_idx, ": ", errors[net_idx]);
    }
  }
}

}  // namespace

// public

void ResExtractor::initInst()
{
  if (_re_instance == nullptr) {
    _re_instance = new ResExtractor();
  }
}

ResExtractor& ResExtractor::getInst()
{
  if (_re_instance == nullptr) {
    RCXLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_re_instance;
}

void ResExtractor::destroyInst()
{
  if (_re_instance != nullptr) {
    delete _re_instance;
    _re_instance = nullptr;
  }
}

void ResExtractor::extract()
{
  Monitor monitor;
  RCXLOG.info(Loc::current(), "Starting...");

  Database& database = RCXDM.getDatabase();
  const int32_t corner_num = static_cast<int32_t>(database.get_corner_data_list().size());
  const int32_t net_num = database.get_layout_data().get_regular_net_num();
  database.get_rc_data().initResistance(corner_num, net_num, database.get_topo_pool());

  for (int32_t corner_idx = 0; corner_idx < corner_num; ++corner_idx) {
    extractCornerResistance(database, corner_idx);
  }

  RCXLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

// private

ResExtractor* ResExtractor::_re_instance = nullptr;

void ResExtractor::extractResistance()
{
  Database& database = RCXDM.getDatabase();
  int32_t corner_num = static_cast<int32_t>(database.get_corner_data_list().size());
  int32_t net_num = database.get_layout_data().get_regular_net_num();
  database.get_rc_data().init(corner_num, net_num, database.get_topo_pool());

  for (int32_t corner_idx = 0; corner_idx < corner_num; ++corner_idx) {
    extractCornerResistance(corner_idx);
  }
}

void ResExtractor::extractCornerResistance(int32_t corner_idx)
{
  const double scale = RCXDM.getDatabase().get_corner_data_list()[corner_idx].get_half_node_scale_factor();
  if (!std::isfinite(scale) || scale <= 0.0) {
    RCXLOG.error(Loc::current(), "invalid resistance HALF_NODE_SCALE_FACTOR");
  }
  int32_t net_num = RCXDM.getDatabase().get_layout_data().get_regular_net_num();
  int32_t thread_num = RCXUTIL.getThreadNum(net_num, RCXDM.getConfig().thread_number);
  std::vector<std::string> errors(net_num);
#pragma omp parallel for schedule(dynamic) num_threads(thread_num)
  for (int32_t net_idx = 0; net_idx < net_num; ++net_idx) {
    errors[net_idx] = extractNetResistance(corner_idx, net_idx);
  }
  for (int32_t net_idx = 0; net_idx < net_num; ++net_idx) {
    if (!errors[net_idx].empty())
      RCXLOG.error(Loc::current(), "Resistance extraction failed for net ", net_idx, ": ", errors[net_idx]);
  }
}

std::string ResExtractor::extractNetResistance(int32_t corner_idx, int32_t net_idx)
{
  Database& database = RCXDM.getDatabase();
  CornerData& corner_data = database.get_corner_data_list()[corner_idx];
  std::span<TopoEdge> edge_list = database.get_topo_pool().get_net_edge_list(net_idx);
  std::vector<double>& resistance_list = database.get_rc_data().get_corner_net_resistance_list(CornerNetIdx(corner_idx, net_idx));
  NetEtchProfile& net_etch_profile = database.get_corner_net_etch_profile_pool().get_item(CornerNetIdx(corner_idx, net_idx));

  for (int32_t edge_idx = 0; edge_idx < static_cast<int32_t>(edge_list.size()); ++edge_idx) {
    TopoEdge& edge = edge_list[edge_idx];
    if (edge.get_is_contact()) {
      resistance_list[edge_idx] = TopoEdge::kContactResistance;
      continue;
    }
    if (edge.get_is_via()) {
      const ProcessVia* via = getProcessVia(corner_data, edge.get_layer_idx());
      if (!via)
        return "missing via process binding for design layer " + std::to_string(edge.get_layer_idx());
      auto value = extractViaResistance(corner_data, *via, edge);
      if (!value)
        return value.error;
      resistance_list[edge_idx] = *value;
      continue;
    }

    const ProcessConductor* conductor = getProcessConductor(corner_data, edge.get_layer_idx());
    if (!conductor)
      return "missing conductor process binding for design layer " + std::to_string(edge.get_layer_idx());

    std::span<EdgeEtchInterval> edge_interval_list = net_etch_profile.get_edge_interval_list(edge_idx);
    auto value = extractWireResistance(corner_data, *conductor, edge, edge_interval_list);
    if (!value)
      return value.error;
    resistance_list[edge_idx] = *value;
  }
  return {};
}

ProcessResult<double> ResExtractor::extractWireResistance(CornerData& corner_data, const ProcessConductor& conductor, TopoEdge& edge, std::span<EdgeEtchInterval> edge_interval_list)
{
  Database& database = RCXDM.getDatabase();
  TopoNode& start_node = database.get_topo_pool().get_node(edge.get_start_node_idx());
  TopoNode& end_node = database.get_topo_pool().get_node(edge.get_end_node_idx());
  double micron_per_dbu = 1 / 1.0 / database.get_layout_data().get_dbu_per_micron();
  double segment_start
      = edge.get_line_segment().get_is_horizontal() ? RCXUTIL.x(start_node.get_point()) * micron_per_dbu : RCXUTIL.y(start_node.get_point()) * micron_per_dbu;
  double segment_end
      = edge.get_line_segment().get_is_horizontal() ? RCXUTIL.x(end_node.get_point()) * micron_per_dbu : RCXUTIL.y(end_node.get_point()) * micron_per_dbu;
  if (segment_end < segment_start) {
    std::swap(segment_start, segment_end);
  }

  const double scale = corner_data.get_half_node_scale_factor();
  segment_start *= scale;
  segment_end *= scale;
  const auto model = intervalResistanceModel(conductor);
  if (model == WireResistanceModel::kNone) return 0.0;
  double resistance = 0.0;
  for (const EdgeEtchInterval& edge_interval : edge_interval_list) {
    double overlap_start = std::max(edge_interval.get_start_coord(), segment_start);
    double overlap_end = std::min(edge_interval.get_end_coord(), segment_end);
    if (overlap_end <= overlap_start) {
      continue;
    }

    const auto& drawn = edge_interval.get_drawn_geometry();
    const auto& segment = edge_interval.get_resistance_segment();
    const auto value = conductor.get_thickness_polynomial()
        ? integrateWireResistance(conductor, drawn, segment, overlap_start, overlap_end, corner_data.get_tmpr(), corner_data.get_global_tmpr(), model)
        : evaluateWireResistanceFromGeometry(conductor, drawn, segment.geometry, overlap_end - overlap_start, corner_data.get_tmpr(),
                                             corner_data.get_global_tmpr(), model);
    if (!value) return value.error;
    resistance += *value;
  }
  return resistance;
}

ProcessResult<double> ResExtractor::extractViaResistance(CornerData& corner_data, const ProcessVia& via, TopoEdge& edge)
{
  Database& database = RCXDM.getDatabase();
  double micron_per_dbu = 1 / 1.0 / database.get_layout_data().get_dbu_per_micron();
  GTLRectInt& via_shape = edge.get_shape();
  double x_span = (RCXUTIL.maxX(via_shape) - RCXUTIL.minX(via_shape)) * micron_per_dbu;
  double y_span = (RCXUTIL.maxY(via_shape) - RCXUTIL.minY(via_shape)) * micron_per_dbu;
  double length = std::max(x_span, y_span) * corner_data.get_half_node_scale_factor();
  double width = std::min(x_span, y_span) * corner_data.get_half_node_scale_factor();
  double length_etch = 0.0, width_etch = 0.0;
  for (const auto& table : via.get_etch_table_list()) {
    if (table.get_effect_type() == ProcessEffectType::kCapacitance) continue;
    length_etch += table.get_length_table().query(width, length).value_or(0.0);
    width_etch += table.get_width_table().query(width, length).value_or(0.0);
  }
  length = std::max(0.0, length - 2.0 * length_etch);
  width = std::max(0.0, width - 2.0 * width_etch);
  const double area = length * width;
  if (!std::isfinite(area) || area <= 0.0)
    return "invalid resistance cut area for via " + via.get_layer_name();
  double base = 0.0;
  if (via.get_resistance() > 0.0) {
    if (!std::isfinite(via.get_area()) || via.get_area() <= 0.0)
      return "RPV requires a positive finite AREA for via " + via.get_layer_name();
    base = via.get_resistance() * (via.get_area() / area);
    if (!std::isfinite(base) || base <= 0.0)
      return "invalid area-scaled resistance for via " + via.get_layer_name();
  } else {
    base = via.get_resistance_by_area_table().query(area).value_or(0.0);
  }
  double first = 0.0, second = 0.0;
  via.query_tmpr_coefficient(area, first, second);
  const double nominal = via.get_has_nominal_tmpr() ? via.get_nominal_tmpr() : corner_data.get_global_tmpr();
  return base * temperatureFactor(corner_data.get_tmpr(), nominal, first, second);
}

const ProcessVia* ResExtractor::getProcessVia(CornerData& corner_data, int32_t design_layer_idx)
{
  return findProcessVia(corner_data, RCXDM.getDatabase().get_layer_table(), design_layer_idx);
}

const ProcessConductor* ResExtractor::getProcessConductor(CornerData& corner_data, int32_t design_layer_idx)
{
  return findProcessConductor(corner_data, RCXDM.getDatabase().get_layer_table(), design_layer_idx);
}

}  // namespace ircx
