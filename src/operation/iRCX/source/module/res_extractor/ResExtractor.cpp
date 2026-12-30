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
#include "ircx/itf/Conductor.hpp"
#include "ircx/itf/Table.hpp"
#include "ircx/process/Evaluator.hpp"
#include "ircx/process/SpatialEvaluator.hpp"
#include "ircx/itf/Via.hpp"
#include "TopoEdge.hpp"
#include "Utility.hpp"
#include "WireResistanceGeometry.hpp"

namespace ircx {
namespace {

constexpr double kMinPinPadResOhm = 1e-3;
constexpr double kViaLandingSquares = 0.425;

process::Result<double> evaluateWireResistance(Database& database, CornerData& corner_data, const itf::Conductor& conductor,
                                             TopoEdge& edge, std::span<EdgeEtchInterval> edge_intervals,
                                             const WireEndpoints& endpoints, std::span<const GTLRectInt> stdcell_pins)
{
  const auto model = conductor.resistance_model;
  if (model == itf::WireResistanceModel::kNone) {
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
      const auto value = conductor.thickness_polynomial
                             ? process::integrateWireResistance(conductor, drawn, segment, sub_lo, sub_hi, corner_data.get_tmpr(),
                                                       corner_data.get_global_tmpr(), model)
                             : process::evaluateWireResistanceFromGeometry(conductor, drawn, segment.geometry, sub_hi - sub_lo,
                                                                  corner_data.get_tmpr(), corner_data.get_global_tmpr(), model);
      if (!value) {
        return value.error;
      }
      resistance += *value;
    }

    if (!had_active_overlap) {
      const auto check_val = conductor.thickness_polynomial
                                 ? process::integrateWireResistance(conductor, drawn, segment, overlap_start, overlap_end,
                                                           corner_data.get_tmpr(), corner_data.get_global_tmpr(), model)
                                 : process::evaluateWireResistanceFromGeometry(conductor, drawn, segment.geometry, overlap_end - overlap_start,
                                                                      corner_data.get_tmpr(), corner_data.get_global_tmpr(), model);
      if (!check_val) {
        return check_val.error;
      }
      continue;
    }

    auto add_via_pad_spreading = [&](double endpoint_pos) -> process::Result<double> {
      process::EffectiveWireGeometry pad_geom = segment.geometry;
      if (conductor.thickness_polynomial) {
        auto g = process::evaluateSegmentGeometry(conductor, drawn, segment, endpoint_pos, itf::EffectDomain::kResistance);
        if (!g) {
          return g.error;
        }
        pad_geom = *g;
      }
      return process::evaluateWireResistanceFromGeometry(conductor, drawn, pad_geom, kViaLandingSquares * pad_geom.width,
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

process::Result<double> evaluateViaResistanceNative(Database& database, CornerData& corner_data, const itf::Via& via, TopoEdge& edge)
{
  const double micron_per_dbu = 1.0 / database.get_layout_data().get_dbu_per_micron();
  GTLRectInt& via_shape = edge.get_shape();
  const double x_span = (RCXUTIL.maxX(via_shape) - RCXUTIL.minX(via_shape)) * micron_per_dbu;
  const double y_span = (RCXUTIL.maxY(via_shape) - RCXUTIL.minY(via_shape)) * micron_per_dbu;
  const double length = std::max(x_span, y_span) * corner_data.get_half_node_scale_factor();
  const double width = std::min(x_span, y_span) * corner_data.get_half_node_scale_factor();
  return process::evaluateViaResistance(via, width, length, corner_data.get_tmpr(), corner_data.get_global_tmpr());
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
      const itf::Via* via = findProcessVia(corner_data, layer_table, edge.get_layer_idx());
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

    const itf::Conductor* conductor = findProcessConductor(corner_data, layer_table, edge.get_layer_idx());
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
  const auto& corner = database.get_corner_data_list()[corner_idx];
  const auto& stack = corner.get_process_technology()->stack;
  if (stack) {
    if (const auto* issue = process::findEvaluationIssue(stack->evaluation_issues, itf::EffectDomain::kResistance))
      RCXLOG.error(Loc::current(), "Resistance extraction failed: ", issue->field, ": ", issue->message);
  }
  const double scale = corner.get_half_node_scale_factor();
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

}  // namespace ircx
