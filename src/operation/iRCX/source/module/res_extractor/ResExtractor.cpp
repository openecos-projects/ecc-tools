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
#include "ResExtractor.hpp"

#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <utility>
#include <vector>

#include "EdgeEtchInterval.hpp"
#include "Pin.hpp"
#include "ProcessBinding.hpp"
#include "ProcessConductor.hpp"
#include "ProcessEffectType.hpp"
#include "ProcessEvaluator.hpp"
#include "ProcessSpatialEvaluator.hpp"
#include "ProcessVia.hpp"
#include "TopoEdge.hpp"
#include "Utility.hpp"

namespace ircx {
namespace {
constexpr double kMinPinPadResOhm = 1e-3;

// Native process inputs may provide a nominal scalar alongside a spacing table.
WireResistanceModel intervalResistanceModel(const ProcessConductor& conductor)
{
  if (!conductor.get_resistivity_by_width_thickness_table().get_is_empty()) return WireResistanceModel::kResistivityByWidthThickness;
  if (conductor.get_resistivity() > 0) return WireResistanceModel::kResistivity;
  if (!conductor.get_sheet_resistance_by_width_table().get_is_empty()) return WireResistanceModel::kSheetByWidth;
  if (conductor.get_sheet_resistance() > 0) return WireResistanceModel::kSheet;
  return conductor.get_resistance_model();
}

double temperatureFactor(double temperature, double nominal, double first, double second)
{
  const double delta = temperature - nominal;
  return 1.0 + first * delta + second * delta * delta;
}

std::vector<std::pair<int32_t, int32_t>> mergeIntervals(std::vector<std::pair<int32_t, int32_t>> intervals)
{
  if (intervals.empty()) {
    return {};
  }
  std::sort(intervals.begin(), intervals.end());
  std::vector<std::pair<int32_t, int32_t>> merged;
  merged.reserve(intervals.size());
  for (const auto& [lo, hi] : intervals) {
    if (hi <= lo) {
      continue;
    }
    if (merged.empty() || lo > merged.back().second) {
      merged.emplace_back(lo, hi);
    } else {
      merged.back().second = std::max(merged.back().second, hi);
    }
  }
  return merged;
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

// function

void ResExtractor::extract()
{
  Monitor monitor;
  RCXLOG.info(Loc::current(), "Starting...");

  extractResistance();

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

  std::unordered_map<int32_t, std::vector<GTLRectInt>> stdcell_pins_by_layer;
  std::vector<Via>* net_vias_ptr = nullptr;
  auto& net_list = database.get_layout_data().get_net_list();
  if (net_idx >= 0 && net_idx < static_cast<int32_t>(net_list.size())) {
    net_vias_ptr = &net_list[net_idx].get_via_list();
    for (Pin& pin : net_list[net_idx].get_pin_list()) {
      if (pin.get_is_port()) {
        continue;
      }
      for (LayerShape& ls : pin.get_layer_shape_list()) {
        stdcell_pins_by_layer[ls.get_layer_idx()].push_back(ls.get_shape());
      }
    }
  }
  auto has_longitudinal_via_pad = [&](int32_t node_idx, int32_t layer_idx, bool horiz, int32_t w_dbu) -> bool {
    if (net_vias_ptr == nullptr || net_vias_ptr->empty()) {
      return true;
    }
    GTLPointInt& pt = database.get_topo_pool().get_node(node_idx).get_point();
    const int32_t px = RCXUTIL.x(pt);
    const int32_t py = RCXUTIL.y(pt);
    bool matched_any_via = false;
    for (Via& v : *net_vias_ptr) {
      if (RCXUTIL.x(v.get_point()) != px || RCXUTIL.y(v.get_point()) != py) {
        continue;
      }
      for (LayerShape* enc_ptr : {&v.get_bottom_layer_shape(), &v.get_top_layer_shape()}) {
        if (enc_ptr->get_layer_idx() != layer_idx) {
          continue;
        }
        matched_any_via = true;
        GTLRectInt& r = enc_ptr->get_shape();
        const int32_t span = horiz ? (RCXUTIL.maxX(r) - RCXUTIL.minX(r))
                                   : (RCXUTIL.maxY(r) - RCXUTIL.minY(r));
        if (span > w_dbu + 4) {
          return true;
        }
      }
    }
    return !matched_any_via;
  };

  // Per-(node_idx, layer_idx) packed orientation counts (low 8 bits: horizontal wire count, high 8 bits: vertical wire count),
  // routed via touch flags, and total topological degree per node_idx.
  std::unordered_map<uint64_t, uint16_t> node_layer_orient_counts;
  std::unordered_map<int32_t, uint8_t> node_has_via;
  std::unordered_map<int32_t, int32_t> node_total_degree;
  auto make_node_layer_key = [](int32_t node_idx, int32_t layer_idx) -> uint64_t {
    return (static_cast<uint64_t>(static_cast<uint32_t>(node_idx)) << 32)
           | static_cast<uint64_t>(static_cast<uint32_t>(layer_idx));
  };
  auto add_orient_count = [&](int32_t node_idx, int32_t layer_idx, bool is_horiz) {
    uint16_t& packed = node_layer_orient_counts[make_node_layer_key(node_idx, layer_idx)];
    if (is_horiz) {
      if ((packed & 0xFFu) < 255u) ++packed;
    } else {
      if (((packed >> 8u) & 0xFFu) < 255u) packed = static_cast<uint16_t>(packed + 0x100u);
    }
  };
  if (edge_list.size() > 1 || !stdcell_pins_by_layer.empty()) {
    node_layer_orient_counts.reserve(edge_list.size() * 2);
    node_has_via.reserve(edge_list.size());
    node_total_degree.reserve(edge_list.size() * 2);
    for (TopoEdge& e : edge_list) {
      ++node_total_degree[e.get_start_node_idx()];
      ++node_total_degree[e.get_end_node_idx()];
      if (e.get_is_contact()) {
        continue;
      }
      if (e.get_is_via()) {
        node_has_via[e.get_start_node_idx()] = 1u;
        node_has_via[e.get_end_node_idx()] = 1u;
        continue;
      }
      const bool horiz = e.get_line_segment().get_is_horizontal();
      add_orient_count(e.get_start_node_idx(), e.get_layer_idx(), horiz);
      add_orient_count(e.get_end_node_idx(), e.get_layer_idx(), horiz);
    }
  }

  const std::span<const GTLRectInt> empty_pins{};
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

    const bool horiz = edge.get_line_segment().get_is_horizontal();
    bool start_via_landing = false;
    bool end_via_landing = false;
    if (!node_has_via.empty()) {
      const uint16_t start_packed =
          node_layer_orient_counts[make_node_layer_key(edge.get_start_node_idx(), edge.get_layer_idx())];
      const uint16_t end_packed =
          node_layer_orient_counts[make_node_layer_key(edge.get_end_node_idx(), edge.get_layer_idx())];
      const uint8_t start_same_cnt = horiz ? static_cast<uint8_t>(start_packed & 0xFFu)
                                           : static_cast<uint8_t>((start_packed >> 8u) & 0xFFu);
      const uint8_t end_same_cnt = horiz ? static_cast<uint8_t>(end_packed & 0xFFu)
                                         : static_cast<uint8_t>((end_packed >> 8u) & 0xFFu);
      start_via_landing =
          (node_has_via.find(edge.get_start_node_idx()) != node_has_via.end()) &&
          (start_same_cnt <= 1u) &&
          has_longitudinal_via_pad(edge.get_start_node_idx(), edge.get_layer_idx(), horiz, edge.get_width());
      end_via_landing =
          (node_has_via.find(edge.get_end_node_idx()) != node_has_via.end()) &&
          (end_same_cnt <= 1u) &&
          has_longitudinal_via_pad(edge.get_end_node_idx(), edge.get_layer_idx(), horiz, edge.get_width());
    }

    std::span<const GTLRectInt> layer_pins = empty_pins;
    bool start_has_perp = false;
    bool end_has_perp = false;
    bool start_is_terminal = false;
    bool end_is_terminal = false;
    if (!stdcell_pins_by_layer.empty()) {
      auto it = stdcell_pins_by_layer.find(edge.get_layer_idx());
      if (it != stdcell_pins_by_layer.end()) {
        layer_pins = it->second;
        const uint16_t start_packed =
            node_layer_orient_counts[make_node_layer_key(edge.get_start_node_idx(), edge.get_layer_idx())];
        const uint16_t end_packed =
            node_layer_orient_counts[make_node_layer_key(edge.get_end_node_idx(), edge.get_layer_idx())];
        start_has_perp = horiz ? (((start_packed >> 8u) & 0xFFu) > 0u) : ((start_packed & 0xFFu) > 0u);
        end_has_perp = horiz ? (((end_packed >> 8u) & 0xFFu) > 0u) : ((end_packed & 0xFFu) > 0u);
        start_is_terminal = (node_total_degree[edge.get_start_node_idx()] <= 1);
        end_is_terminal = (node_total_degree[edge.get_end_node_idx()] <= 1);
      }
    }

    std::span<EdgeEtchInterval> edge_interval_list = net_etch_profile.get_edge_interval_list(edge_idx);
    auto value = extractWireResistance(
        corner_data, *conductor, edge, edge_interval_list, layer_pins,
        start_has_perp, end_has_perp, start_is_terminal, end_is_terminal,
        start_via_landing, end_via_landing);
    if (!value)
      return value.error;
    resistance_list[edge_idx] = *value;
  }
  return {};
}

ProcessResult<double> ResExtractor::extractWireResistance(CornerData& corner_data, const ProcessConductor& conductor, TopoEdge& edge,
                                                          std::span<EdgeEtchInterval> edge_interval_list,
                                                          std::span<const GTLRectInt> same_layer_stdcell_pins,
                                                          bool start_has_perp_wire, bool end_has_perp_wire,
                                                          bool start_is_terminal, bool end_is_terminal,
                                                          bool start_via_landing, bool end_via_landing)
{
  Database& database = RCXDM.getDatabase();
  TopoNode& start_node = database.get_topo_pool().get_node(edge.get_start_node_idx());
  TopoNode& end_node = database.get_topo_pool().get_node(edge.get_end_node_idx());
  const double micron_per_dbu = 1.0 / database.get_layout_data().get_dbu_per_micron();
  const bool is_horiz = edge.get_line_segment().get_is_horizontal();
  const int32_t c_start_dbu = is_horiz ? RCXUTIL.x(start_node.get_point()) : RCXUTIL.y(start_node.get_point());
  const int32_t c_end_dbu = is_horiz ? RCXUTIL.x(end_node.get_point()) : RCXUTIL.y(end_node.get_point());
  const bool lo_has_perp_wire = (c_start_dbu <= c_end_dbu) ? start_has_perp_wire : end_has_perp_wire;
  const bool hi_has_perp_wire = (c_start_dbu <= c_end_dbu) ? end_has_perp_wire : start_has_perp_wire;
  const bool lo_is_terminal = (c_start_dbu <= c_end_dbu) ? start_is_terminal : end_is_terminal;
  const bool hi_is_terminal = (c_start_dbu <= c_end_dbu) ? end_is_terminal : start_is_terminal;
  const bool lo_via_landing = (c_start_dbu <= c_end_dbu) ? start_via_landing : end_via_landing;
  const bool hi_via_landing = (c_start_dbu <= c_end_dbu) ? end_via_landing : start_via_landing;
  const int32_t seg_lo_dbu = std::min(c_start_dbu, c_end_dbu);
  const int32_t seg_hi_dbu = std::max(c_start_dbu, c_end_dbu);

  const double scale = corner_data.get_half_node_scale_factor();
  const double dbu_to_scaled_um = micron_per_dbu * scale;
  const double segment_start = seg_lo_dbu * dbu_to_scaled_um;
  const double segment_end = seg_hi_dbu * dbu_to_scaled_um;

  const auto model = intervalResistanceModel(conductor);
  if (model == WireResistanceModel::kNone) return 0.0;

  // Build active resistive spans in scaled microns after clipping standard-cell LEF PIN pads.
  std::vector<std::pair<double, double>> active_spans_um;
  bool touched_stdcell_pin = false;
  const int32_t w_dbu = edge.get_width();
  if (!same_layer_stdcell_pins.empty() && seg_hi_dbu > seg_lo_dbu && w_dbu > 0) {
    const GTLRectInt& edge_rect = edge.get_shape();
    const int32_t trans_lo = is_horiz ? RCXUTIL.minY(edge_rect) : RCXUTIL.minX(edge_rect);
    const int32_t trans_hi = is_horiz ? RCXUTIL.maxY(edge_rect) : RCXUTIL.maxX(edge_rect);

    std::vector<std::pair<int32_t, int32_t>> pin_long_spans;
    for (const GTLRectInt& pin_rect : same_layer_stdcell_pins) {
      const int32_t p_trans_lo = is_horiz ? RCXUTIL.minY(pin_rect) : RCXUTIL.minX(pin_rect);
      const int32_t p_trans_hi = is_horiz ? RCXUTIL.maxY(pin_rect) : RCXUTIL.maxX(pin_rect);
      if (std::min(trans_hi, p_trans_hi) <= std::max(trans_lo, p_trans_lo)) {
        continue;
      }
      const int32_t p_lo = is_horiz ? RCXUTIL.minX(pin_rect) : RCXUTIL.minY(pin_rect);
      const int32_t p_hi = is_horiz ? RCXUTIL.maxX(pin_rect) : RCXUTIL.maxY(pin_rect);
      if (std::min(seg_hi_dbu, p_hi) > std::max(seg_lo_dbu, p_lo)) {
        pin_long_spans.emplace_back(p_lo, p_hi);
      }
    }

    const auto merged_pin_spans = mergeIntervals(std::move(pin_long_spans));
    if (!merged_pin_spans.empty()) {
      // 1a. Check if the entire wire lies 100% inside standard-cell pin pad metal (e.g. an internal pin jog).
      int32_t all_pin_masked_len = 0;
      for (const auto& [p_lo, p_hi] : merged_pin_spans) {
        all_pin_masked_len += (std::min(seg_hi_dbu, p_hi) - std::max(seg_lo_dbu, p_lo));
      }
      const bool fully_inside_pin_pad = (all_pin_masked_len >= (seg_hi_dbu - seg_lo_dbu));

      // 1b. Measure clear exposed gap for short perpendicular adjacent-track pin bridges / terminal stubs.
      //     Feedthrough (degree >= 2) collinear pin bars along a multi-sink trunk carry real trunk current
      //     and are NOT treated as 0-ohm holes unless the entire segment lies inside the pin pad.
      std::vector<std::pair<int32_t, int32_t>> bridge_masks;
      bridge_masks.reserve(merged_pin_spans.size() + 2);
      bool has_eligible_pin_mask = fully_inside_pin_pad;
      bool has_perp_pin_overlap = false;
      for (const auto& [p_lo, p_hi] : merged_pin_spans) {
        const int32_t ov_lo = std::max(seg_lo_dbu, p_lo);
        const int32_t ov_hi = std::min(seg_hi_dbu, p_hi);
        const int32_t p_span = p_hi - p_lo;
        const bool is_collinear = (2 * p_span > 3 * w_dbu);
        if (!is_collinear) {
          has_perp_pin_overlap = true;
        }
        const bool touches_terminal_end =
            (ov_lo == seg_lo_dbu && lo_is_terminal) || (ov_hi == seg_hi_dbu && hi_is_terminal);
        if (!is_collinear || touches_terminal_end) {
          bridge_masks.emplace_back(ov_lo, ov_hi);
          has_eligible_pin_mask = true;
        }
      }

      if (has_eligible_pin_mask) {
        touched_stdcell_pin = true;
        if (!fully_inside_pin_pad) {
          const int32_t half_w_dbu = w_dbu / 2;
          if (lo_has_perp_wire && half_w_dbu > 0) {
            bridge_masks.emplace_back(seg_lo_dbu, std::min(seg_hi_dbu, seg_lo_dbu + half_w_dbu));
          }
          if (hi_has_perp_wire && half_w_dbu > 0) {
            bridge_masks.emplace_back(std::max(seg_lo_dbu, seg_hi_dbu - half_w_dbu), seg_hi_dbu);
          }
          int32_t bridge_masked_len = 0;
          for (const auto& [m_lo, m_hi] : mergeIntervals(std::move(bridge_masks))) {
            bridge_masked_len += (m_hi - m_lo);
          }
          const int32_t raw_clear_dbu = (seg_hi_dbu - seg_lo_dbu) - bridge_masked_len;

          // Only collapse short <= 1W bridges when touching a perpendicular pin pad;
          // a short collinear exit neck outside a terminal pin bar remains real resistive wire.
          if (!has_perp_pin_overlap || raw_clear_dbu > w_dbu) {
            std::vector<std::pair<int32_t, int32_t>> sub_masks;
            sub_masks.reserve(merged_pin_spans.size());
            for (const auto& [p_lo, p_hi] : merged_pin_spans) {
              const int32_t ov_lo = std::max(seg_lo_dbu, p_lo);
              const int32_t ov_hi = std::min(seg_hi_dbu, p_hi);
              if (ov_hi <= ov_lo) {
                continue;
              }
              const int32_t p_span = p_hi - p_lo;
              if (2 * p_span > 3 * w_dbu) {
                // Collinear entry/exit: only clip dangling tail at a degree-1 terminal pin endpoint.
                if ((ov_lo == seg_lo_dbu && lo_is_terminal) || (ov_hi == seg_hi_dbu && hi_is_terminal)) {
                  sub_masks.emplace_back(ov_lo, ov_hi);
                }
              } else {
                // Perpendicular T-entry into a narrow pin bar at an endpoint: trim 0.1 * W.
                const int32_t trim = std::min<int32_t>(ov_hi - ov_lo, std::max<int32_t>(1, w_dbu / 10));
                if (ov_lo == seg_lo_dbu && ov_hi < seg_hi_dbu && lo_is_terminal) {
                  sub_masks.emplace_back(ov_lo, ov_lo + trim);
                } else if (ov_hi == seg_hi_dbu && ov_lo > seg_lo_dbu && hi_is_terminal) {
                  sub_masks.emplace_back(ov_hi - trim, ov_hi);
                }
              }
            }
            int32_t cursor = seg_lo_dbu;
            for (const auto& [m_lo, m_hi] : mergeIntervals(std::move(sub_masks))) {
              if (m_lo > cursor) {
                active_spans_um.emplace_back(cursor * dbu_to_scaled_um, m_lo * dbu_to_scaled_um);
              }
              cursor = std::max(cursor, m_hi);
            }
            if (cursor < seg_hi_dbu) {
              active_spans_um.emplace_back(cursor * dbu_to_scaled_um, seg_hi_dbu * dbu_to_scaled_um);
            }
          }
        }
      }
    }
  }
  if (!touched_stdcell_pin && segment_end > segment_start) {
    active_spans_um.emplace_back(segment_start, segment_end);
  }

  const bool apply_lo_via = !active_spans_um.empty() && lo_via_landing &&
                            (active_spans_um.front().first <= segment_start + 1e-12);
  const bool apply_hi_via = !active_spans_um.empty() && hi_via_landing &&
                            (active_spans_um.back().second >= segment_end - 1e-12);
  bool lo_via_applied = false;
  bool hi_via_applied = false;
  constexpr double kViaLandingSquares = 0.425;

  double resistance = 0.0;
  for (const EdgeEtchInterval& edge_interval : edge_interval_list) {
    double overlap_start = std::max(edge_interval.get_start_coord(), segment_start);
    double overlap_end = std::min(edge_interval.get_end_coord(), segment_end);
    if (overlap_end <= overlap_start) {
      continue;
    }

    const auto& drawn = edge_interval.get_drawn_geometry();
    const auto& segment = edge_interval.get_resistance_segment();

    bool had_active_overlap = false;
    for (const auto& [act_lo, act_hi] : active_spans_um) {
      const double sub_lo = std::max(overlap_start, act_lo);
      const double sub_hi = std::min(overlap_end, act_hi);
      if (sub_hi <= sub_lo) {
        continue;
      }
      had_active_overlap = true;
      const auto value = conductor.get_thickness_polynomial()
          ? integrateWireResistance(conductor, drawn, segment, sub_lo, sub_hi, corner_data.get_tmpr(), corner_data.get_global_tmpr(), model)
          : evaluateWireResistanceFromGeometry(conductor, drawn, segment.geometry, sub_hi - sub_lo, corner_data.get_tmpr(),
                                               corner_data.get_global_tmpr(), model);
      if (!value) return value.error;
      resistance += *value;
    }

    if (!had_active_overlap) {
      const auto check_val = conductor.get_thickness_polynomial()
          ? integrateWireResistance(conductor, drawn, segment, overlap_start, overlap_end, corner_data.get_tmpr(), corner_data.get_global_tmpr(), model)
          : evaluateWireResistanceFromGeometry(conductor, drawn, segment.geometry, overlap_end - overlap_start, corner_data.get_tmpr(),
                                               corner_data.get_global_tmpr(), model);
      if (!check_val) return check_val.error;
      continue;
    }

    auto add_via_pad_spreading = [&](double endpoint_pos) -> ProcessResult<double> {
      EffectiveWireGeometry pad_geom = segment.geometry;
      if (conductor.get_thickness_polynomial()) {
        auto g = evaluateSegmentGeometry(conductor, drawn, segment, endpoint_pos, ProcessEffectType::kResistance);
        if (!g) return g.error;
        pad_geom = *g;
      }
      return evaluateWireResistanceFromGeometry(conductor, drawn, pad_geom, kViaLandingSquares * pad_geom.width,
                                                corner_data.get_tmpr(), corner_data.get_global_tmpr(), model);
    };

    if (apply_lo_via && !lo_via_applied && overlap_start <= segment_start + 1e-12) {
      const auto pad_val = add_via_pad_spreading(overlap_start);
      if (!pad_val) return pad_val.error;
      resistance += *pad_val;
      lo_via_applied = true;
    }
    if (apply_hi_via && !hi_via_applied && overlap_end >= segment_end - 1e-12) {
      const auto pad_val = add_via_pad_spreading(overlap_end);
      if (!pad_val) return pad_val.error;
      resistance += *pad_val;
      hi_via_applied = true;
    }
  }
  if (touched_stdcell_pin && seg_hi_dbu > seg_lo_dbu && resistance < kMinPinPadResOhm) {
    resistance = kMinPinPadResOhm;
  }
  return resistance;
}

ProcessResult<double> ResExtractor::extractViaResistance(CornerData& corner_data, const ProcessVia& via, TopoEdge& edge)
{
  Database& database = RCXDM.getDatabase();
  const double micron_per_dbu = 1.0 / database.get_layout_data().get_dbu_per_micron();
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
