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
#include "WireResistanceGeometry.hpp"

#include <algorithm>

#include "Utility.hpp"

namespace ircx {
namespace {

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

ActiveWireSpans computeActiveWireSpans(TopoPool& topo_pool, TopoEdge& edge, const WireEndpoints& endpoints,
                                       std::span<const GTLRectInt> same_layer_stdcell_pins, double dbu_to_scaled_um)
{
  TopoNode& start_node = topo_pool.get_node(edge.get_start_node_idx());
  TopoNode& end_node = topo_pool.get_node(edge.get_end_node_idx());
  const bool is_horiz = edge.get_line_segment().get_is_horizontal();
  const int32_t c_start_dbu = is_horiz ? RCXUTIL.x(start_node.get_point()) : RCXUTIL.y(start_node.get_point());
  const int32_t c_end_dbu = is_horiz ? RCXUTIL.x(end_node.get_point()) : RCXUTIL.y(end_node.get_point());
  const bool ascending = c_start_dbu <= c_end_dbu;
  const WireEndpointFlags lo_ep = ascending ? endpoints.start : endpoints.end;
  const WireEndpointFlags hi_ep = ascending ? endpoints.end : endpoints.start;

  ActiveWireSpans out;
  out.seg_lo_dbu = std::min(c_start_dbu, c_end_dbu);
  out.seg_hi_dbu = std::max(c_start_dbu, c_end_dbu);
  out.segment_start_um = out.seg_lo_dbu * dbu_to_scaled_um;
  out.segment_end_um = out.seg_hi_dbu * dbu_to_scaled_um;
  out.lo_via_landing = lo_ep.has_via_landing;
  out.hi_via_landing = hi_ep.has_via_landing;

  const int32_t w_dbu = edge.get_width();
  if (!same_layer_stdcell_pins.empty() && out.seg_hi_dbu > out.seg_lo_dbu && w_dbu > 0) {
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
      if (std::min(out.seg_hi_dbu, p_hi) > std::max(out.seg_lo_dbu, p_lo)) {
        pin_long_spans.emplace_back(p_lo, p_hi);
      }
    }

    const auto merged_pin_spans = mergeIntervals(std::move(pin_long_spans));
    if (!merged_pin_spans.empty()) {
      int32_t all_pin_masked_len = 0;
      for (const auto& [p_lo, p_hi] : merged_pin_spans) {
        all_pin_masked_len += (std::min(out.seg_hi_dbu, p_hi) - std::max(out.seg_lo_dbu, p_lo));
      }
      const bool fully_inside_pin_pad = (all_pin_masked_len >= (out.seg_hi_dbu - out.seg_lo_dbu));

      std::vector<std::pair<int32_t, int32_t>> bridge_masks;
      bridge_masks.reserve(merged_pin_spans.size() + 2);
      bool has_eligible_pin_mask = fully_inside_pin_pad;
      bool has_perp_pin_overlap = false;
      for (const auto& [p_lo, p_hi] : merged_pin_spans) {
        const int32_t ov_lo = std::max(out.seg_lo_dbu, p_lo);
        const int32_t ov_hi = std::min(out.seg_hi_dbu, p_hi);
        const bool is_collinear = (2 * (p_hi - p_lo) > 3 * w_dbu);
        if (!is_collinear) {
          has_perp_pin_overlap = true;
        }
        const bool touches_terminal_end =
            (ov_lo == out.seg_lo_dbu && lo_ep.is_terminal) || (ov_hi == out.seg_hi_dbu && hi_ep.is_terminal);
        if (!is_collinear || touches_terminal_end) {
          bridge_masks.emplace_back(ov_lo, ov_hi);
          has_eligible_pin_mask = true;
        }
      }

      if (has_eligible_pin_mask) {
        out.touched_stdcell_pin = true;
        if (!fully_inside_pin_pad) {
          const int32_t half_w_dbu = w_dbu / 2;
          if (lo_ep.has_perp_wire && half_w_dbu > 0) {
            bridge_masks.emplace_back(out.seg_lo_dbu, std::min(out.seg_hi_dbu, out.seg_lo_dbu + half_w_dbu));
          }
          if (hi_ep.has_perp_wire && half_w_dbu > 0) {
            bridge_masks.emplace_back(std::max(out.seg_lo_dbu, out.seg_hi_dbu - half_w_dbu), out.seg_hi_dbu);
          }
          int32_t bridge_masked_len = 0;
          for (const auto& [m_lo, m_hi] : mergeIntervals(std::move(bridge_masks))) {
            bridge_masked_len += (m_hi - m_lo);
          }
          const int32_t raw_clear_dbu = (out.seg_hi_dbu - out.seg_lo_dbu) - bridge_masked_len;

          if (!has_perp_pin_overlap || raw_clear_dbu > w_dbu) {
            std::vector<std::pair<int32_t, int32_t>> sub_masks;
            sub_masks.reserve(merged_pin_spans.size());
            for (const auto& [p_lo, p_hi] : merged_pin_spans) {
              const int32_t ov_lo = std::max(out.seg_lo_dbu, p_lo);
              const int32_t ov_hi = std::min(out.seg_hi_dbu, p_hi);
              if (ov_hi <= ov_lo) {
                continue;
              }
              if (2 * (p_hi - p_lo) > 3 * w_dbu) {
                if ((ov_lo == out.seg_lo_dbu && lo_ep.is_terminal) || (ov_hi == out.seg_hi_dbu && hi_ep.is_terminal)) {
                  sub_masks.emplace_back(ov_lo, ov_hi);
                }
              } else {
                const int32_t trim = std::min<int32_t>(ov_hi - ov_lo, std::max<int32_t>(1, w_dbu / 10));
                if (ov_lo == out.seg_lo_dbu && ov_hi < out.seg_hi_dbu && lo_ep.is_terminal) {
                  sub_masks.emplace_back(ov_lo, ov_lo + trim);
                } else if (ov_hi == out.seg_hi_dbu && ov_lo > out.seg_lo_dbu && hi_ep.is_terminal) {
                  sub_masks.emplace_back(ov_hi - trim, ov_hi);
                }
              }
            }
            int32_t cursor = out.seg_lo_dbu;
            for (const auto& [m_lo, m_hi] : mergeIntervals(std::move(sub_masks))) {
              if (m_lo > cursor) {
                out.spans_um.emplace_back(cursor * dbu_to_scaled_um, m_lo * dbu_to_scaled_um);
              }
              cursor = std::max(cursor, m_hi);
            }
            if (cursor < out.seg_hi_dbu) {
              out.spans_um.emplace_back(cursor * dbu_to_scaled_um, out.seg_hi_dbu * dbu_to_scaled_um);
            }
          }
        }
      }
    }
  }

  if (!out.touched_stdcell_pin && out.segment_end_um > out.segment_start_um) {
    out.spans_um.emplace_back(out.segment_start_um, out.segment_end_um);
  }
  return out;
}

}  // namespace ircx
