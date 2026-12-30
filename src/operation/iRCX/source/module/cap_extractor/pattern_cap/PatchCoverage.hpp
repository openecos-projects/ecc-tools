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
#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "LayoutData.hpp"
#include "TopoPool.hpp"

namespace ircx::pattern_cap {

struct PatchTopology
{
  TopoPool topology;
  // Capacitance geometry global edge index -> original electrical global edge index.
  std::vector<int32_t> owners;
};

inline PatchTopology buildCapTopology(LayoutData& layout, TopoPool& original, int32_t thread_num = 1)
{
  namespace gtl = boost::polygon;

  const int32_t net_count = layout.get_regular_net_num();
  const auto& routing_layers = layout.get_routing_layer_map();

  struct NetResult
  {
    std::vector<TopoEdge> edges;
    std::vector<int32_t> owners;
  };
  std::vector<NetResult> per_net(static_cast<std::size_t>(net_count));

#pragma omp parallel for schedule(dynamic, 64) num_threads(std::max<int32_t>(1, thread_num))
  for (int32_t net_idx = 0; net_idx < net_count; ++net_idx) {
    auto& nr = per_net[static_cast<std::size_t>(net_idx)];
    auto edges = original.get_net_edge_list(net_idx);
    const int32_t offset = original.get_net_edge_range(net_idx).get_offset();
    auto& net = layout.get_net_list()[static_cast<std::size_t>(net_idx)];

    std::map<int32_t, std::vector<GTLRectInt>> patches;
    for (auto& p : net.get_patch_list()) {
      const auto& r = p.get_shape();
      if (gtl::xh(r) <= gtl::xl(r) || gtl::yh(r) <= gtl::yl(r)) continue;
      if (!routing_layers.count(p.get_layer_idx())) continue;
      patches[p.get_layer_idx()].push_back(r);
    }
    for (auto& v : net.get_via_list()) {
      v.for_each_enclosure([&](const LayerShape& ls) {
        const int32_t lid = ls.get_layer_idx();
        const auto& r = ls.get_shape();
        if (lid > 0 && routing_layers.count(lid) && gtl::xh(r) > gtl::xl(r) && gtl::yh(r) > gtl::yl(r)) {
          patches[lid].push_back(r);
        }
      });
    }

    std::map<int32_t, std::vector<GTLRectInt>> pin_exclusions;
    const bool is_pin_only_net = net.get_segment_list().empty() && net.get_via_list().empty();
    if (!is_pin_only_net) {
      for (auto& pin : net.get_pin_list()) {
        if (pin.get_is_port()) continue;
        for (const auto& ls : pin.get_layer_shape_list()) {
          const int32_t lid = ls.get_layer_idx();
          const auto& r = ls.get_shape();
          if (lid > 0 && routing_layers.count(lid) && gtl::xh(r) > gtl::xl(r) && gtl::yh(r) > gtl::yl(r)) {
            pin_exclusions[lid].push_back(r);
          }
        }
      }
    }

    std::map<int32_t, std::vector<int32_t>> layer_wire_indices;
    for (int32_t i = 0; i < static_cast<int32_t>(edges.size()); ++i) {
      const auto& e = edges[static_cast<std::size_t>(i)];
      if (e.get_is_wire() && routing_layers.count(e.get_layer_idx())) {
        layer_wire_indices[e.get_layer_idx()].push_back(i);
      }
    }

    std::set<int32_t> candidate_layers;
    for (const auto& [lid, _] : patches) candidate_layers.insert(lid);
    for (const auto& [lid, idxs] : layer_wire_indices) {
      if (idxs.size() >= 2 || pin_exclusions.count(lid)) {
        candidate_layers.insert(lid);
      }
    }

    std::map<int32_t, std::vector<GTLRectInt>> replacements;
    for (int32_t layer : candidate_layers) {
      gtl::polygon_90_set_data<int32_t> metal;
      std::int64_t horizontal = 0;
      std::int64_t vertical = 0;
      std::int64_t raw_wire_area = 0;
      if (auto wit = layer_wire_indices.find(layer); wit != layer_wire_indices.end()) {
        for (int32_t wi : wit->second) {
          const auto& e = edges[static_cast<std::size_t>(wi)];
          const auto& r = e.get_shape();
          metal.insert(r);
          const std::int64_t area
              = static_cast<std::int64_t>(gtl::xh(r) - gtl::xl(r)) * static_cast<std::int64_t>(gtl::yh(r) - gtl::yl(r));
          raw_wire_area += area;
          if (e.get_line_segment().get_is_horizontal()) {
            horizontal += area;
          } else {
            vertical += area;
          }
        }
      }
      const auto union_wire_area = static_cast<std::int64_t>(gtl::area(metal));
      const bool had_wire_overlap = (union_wire_area < raw_wire_area);
      const bool has_patches = patches.count(layer) > 0;
      if (has_patches) {
        for (const auto& r : patches.at(layer)) {
          metal.insert(r);
        }
      }
      const auto after_patch = static_cast<std::int64_t>(gtl::area(metal));
      const bool patch_changed = (after_patch != union_wire_area);

      bool pin_changed = false;
      if (auto pit = pin_exclusions.find(layer); pit != pin_exclusions.end() && after_patch > 0) {
        gtl::polygon_90_set_data<int32_t> pin_set;
        for (const auto& pr : pit->second) {
          pin_set.insert(pr);
        }
        metal -= pin_set;
        const auto after_pin = static_cast<std::int64_t>(gtl::area(metal));
        pin_changed = (after_pin != after_patch);
      }

      if (!had_wire_overlap && !patch_changed && !pin_changed) {
        continue;
      }
      bool horizontal_slice = routing_layers.at(layer).get_is_prefer_horizontal();
      if (horizontal > 0 && vertical == 0) {
        horizontal_slice = true;
      } else if (vertical > 0 && horizontal == 0) {
        horizontal_slice = false;
      }
      auto& pieces = replacements[layer];
      metal.get_rectangles(pieces, horizontal_slice ? gtl::HORIZONTAL : gtl::VERTICAL);
      std::sort(pieces.begin(), pieces.end(), [](const GTLRectInt& a, const GTLRectInt& b) {
        return std::make_tuple(gtl::xl(a), gtl::yl(a), gtl::xh(a), gtl::yh(a))
               < std::make_tuple(gtl::xl(b), gtl::yl(b), gtl::xh(b), gtl::yh(b));
      });
    }

    std::vector<int32_t> valid_wires;
    std::map<int32_t, std::vector<int32_t>> wires_by_layer;
    for (int32_t i = 0; i < static_cast<int32_t>(edges.size()); ++i) {
      const auto& e = edges[static_cast<std::size_t>(i)];
      if (e.get_is_wire() && e.get_start_node_idx() >= 0 && e.get_end_node_idx() >= 0) {
        valid_wires.push_back(i);
        wires_by_layer[e.get_layer_idx()].push_back(i);
      }
    }

    const bool use_grid = valid_wires.size() > 64;
    constexpr int kCell = 2000;
    auto cellKey = [](int cx, int cy) -> std::int64_t {
      return (static_cast<std::int64_t>(cx) << 32) ^ static_cast<std::uint32_t>(cy);
    };
    std::unordered_map<std::int64_t, std::vector<int32_t>> grid_all;
    std::map<int32_t, std::unordered_map<std::int64_t, std::vector<int32_t>>> grid_layer;
    if (use_grid && !replacements.empty()) {
      for (int32_t i : valid_wires) {
        const auto& q = edges[static_cast<std::size_t>(i)].get_shape();
        const int x0 = gtl::xl(q) / kCell - 1;
        const int x1 = gtl::xh(q) / kCell + 1;
        const int y0 = gtl::yl(q) / kCell - 1;
        const int y1 = gtl::yh(q) / kCell + 1;
        auto& gl = grid_layer[edges[static_cast<std::size_t>(i)].get_layer_idx()];
        if (std::int64_t(x1 - x0 + 1) * (y1 - y0 + 1) <= 256) {
          for (int cx = x0; cx <= x1; ++cx) {
            for (int cy = y0; cy <= y1; ++cy) {
              const auto k = cellKey(cx, cy);
              gl[k].push_back(i);
              grid_all[k].push_back(i);
            }
          }
        } else {
          const int step_x = std::max(1, (x1 - x0) / 64);
          const int step_y = std::max(1, (y1 - y0) / 64);
          for (int cx = x0; cx <= x1; cx += step_x) {
            for (int cy = y0; cy <= y1; cy += step_y) {
              const auto k = cellKey(cx, cy);
              gl[k].push_back(i);
              grid_all[k].push_back(i);
            }
          }
        }
      }
    }

    auto score_candidates = [&](int32_t layer, const GTLRectInt& r, const std::vector<int32_t>& cands) -> int32_t {
      int32_t owner = -1;
      using Score = std::tuple<bool, std::int64_t, std::int64_t>;
      Score best{false, -1, std::numeric_limits<std::int64_t>::min()};
      for (int32_t i : cands) {
        const auto& e = edges[static_cast<std::size_t>(i)];
        const auto& q = e.get_shape();
        const std::int64_t ox
            = std::max<std::int64_t>(0, std::min(gtl::xh(r), gtl::xh(q)) - std::max(gtl::xl(r), gtl::xl(q)));
        const std::int64_t oy
            = std::max<std::int64_t>(0, std::min(gtl::yh(r), gtl::yh(q)) - std::max(gtl::yl(r), gtl::yl(q)));
        const std::int64_t dx
            = std::max({std::int64_t(0), std::int64_t(gtl::xl(r)) - gtl::xh(q), std::int64_t(gtl::xl(q)) - gtl::xh(r)});
        const std::int64_t dy
            = std::max({std::int64_t(0), std::int64_t(gtl::yl(r)) - gtl::yh(q), std::int64_t(gtl::yl(q)) - gtl::yh(r)});
        const Score sc{e.get_layer_idx() == layer, ox * oy, -dx - dy};
        if (owner < 0 || sc > best) {
          owner = i;
          best = sc;
        }
      }
      return owner;
    };

    auto append_piece = [&](int32_t layer, const GTLRectInt& r) {
      int32_t owner = -1;
      if (use_grid) {
        const int cx = ((gtl::xl(r) + gtl::xh(r)) / 2) / kCell;
        const int cy = ((gtl::yl(r) + gtl::yh(r)) / 2) / kCell;
        const auto k = cellKey(cx, cy);
        if (auto it_l = grid_layer.find(layer); it_l != grid_layer.end()) {
          if (auto it_c = it_l->second.find(k); it_c != it_l->second.end() && !it_c->second.empty()) {
            owner = score_candidates(layer, r, it_c->second);
          }
        }
        if (owner < 0) {
          if (auto it_a = grid_all.find(k); it_a != grid_all.end() && !it_a->second.empty()) {
            owner = score_candidates(layer, r, it_a->second);
          }
        }
      }
      if (owner < 0) {
        if (auto it_w = wires_by_layer.find(layer); it_w != wires_by_layer.end() && !it_w->second.empty()) {
          owner = score_candidates(layer, r, it_w->second);
        } else if (!valid_wires.empty()) {
          owner = score_candidates(layer, r, valid_wires);
        }
      }
      if (owner < 0) {
        for (int32_t i = 0; i < static_cast<int32_t>(edges.size()); ++i) {
          const auto& e = edges[static_cast<std::size_t>(i)];
          if (!e.get_is_contact() && e.get_start_node_idx() >= 0 && e.get_end_node_idx() >= 0) {
            owner = i;
            break;
          }
        }
      }
      if (owner < 0) return;
      TopoEdge e(net_idx);
      e.set_layer_idx(layer);
      e.set_shape(r);
      e.set_start_node_idx(edges[static_cast<std::size_t>(owner)].get_start_node_idx());
      e.set_end_node_idx(edges[static_cast<std::size_t>(owner)].get_end_node_idx());
      nr.edges.push_back(std::move(e));
      nr.owners.push_back(offset + owner);
    };

    nr.edges.reserve(edges.size());
    nr.owners.reserve(edges.size());
    for (int32_t i = 0; i < static_cast<int32_t>(edges.size()); ++i) {
      const auto& e = edges[static_cast<std::size_t>(i)];
      if (e.get_is_wire() && replacements.count(e.get_layer_idx())) continue;
      nr.edges.push_back(e);
      nr.owners.push_back(offset + i);
    }
    for (const auto& [layer, pieces] : replacements) {
      for (const auto& r : pieces) {
        append_piece(layer, r);
      }
    }
  }

  PatchTopology out;
  int32_t total_edges = 0;
  for (const auto& nr : per_net) {
    total_edges += static_cast<int32_t>(nr.edges.size());
  }
  out.topology.reserve(net_count, 0, total_edges);
  out.owners.reserve(static_cast<std::size_t>(total_edges));
  for (int32_t net_idx = 0; net_idx < net_count; ++net_idx) {
    auto& nr = per_net[static_cast<std::size_t>(net_idx)];
    out.topology.add_net({}, std::move(nr.edges));
    out.owners.insert(out.owners.end(), nr.owners.begin(), nr.owners.end());
  }

  std::vector<TopoEdge> special_edges = original.get_special_edge_pool();
  for (const auto& v : layout.get_special_net().get_via_list()) {
    v.for_each_enclosure([&](const LayerShape& ls) {
      const int32_t lid = ls.get_layer_idx();
      const auto& r = ls.get_shape();
      if (lid > 0 && routing_layers.count(lid) && gtl::xh(r) > gtl::xl(r) && gtl::yh(r) > gtl::yl(r)) {
        TopoEdge e;
        e.set_layer_idx(lid);
        e.set_shape(r);
        special_edges.push_back(std::move(e));
      }
    });
  }
  for (const auto& ls : layout.get_obs_context_shapes()) {
    const int32_t lid = ls.get_layer_idx();
    const auto& r = ls.get_shape();
    if (lid <= 0 || !routing_layers.count(lid)) continue;
    if (gtl::xh(r) <= gtl::xl(r) || gtl::yh(r) <= gtl::yl(r)) continue;
    TopoEdge e;
    e.set_layer_idx(lid);
    e.set_shape(r);
    special_edges.push_back(std::move(e));
  }
  out.topology.add_special_edge_list(std::move(special_edges));
  return out;
}

}  // namespace ircx::pattern_cap
