// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the License at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "DrawnRoutingShortChecker.hpp"

#include "Logger.hpp"
#include "Utility.hpp"

namespace ircx {

void reportDrawnRoutingShorts(LayoutData& layout)
{
  using Shape = std::pair<BGRectInt, std::size_t>;
  using SpatialIndex = bgi::rtree<Shape, bgi::quadratic<16>>;

  auto& nets = layout.get_net_list();
  auto& routing_layers = layout.get_routing_layer_map();
  std::map<int32_t, std::vector<Shape>> shapes_by_layer;
  for (std::size_t net = 0; net < nets.size(); ++net) {
    for (auto& segment : nets[net].get_segment_list()) {
      if (!routing_layers.contains(segment.get_layer_idx())) {
        continue;
      }
      const auto& shape = segment.get_shape();
      const BGPointInt lo(gtl::xl(shape), gtl::yl(shape));
      const BGPointInt hi(gtl::xh(shape), gtl::yh(shape));
      shapes_by_layer[segment.get_layer_idx()].emplace_back(BGRectInt(lo, hi), net);
    }
  }

  for (const auto& [layer, shapes] : shapes_by_layer) {
    const SpatialIndex index(shapes.begin(), shapes.end());
    const auto& layer_name = routing_layers.at(layer).get_layer_name();
    std::set<std::pair<std::size_t, std::size_t>> reported;
    for (const auto& entry : shapes) {
      const auto& shape = entry.first;
      const std::size_t net = entry.second;
      const auto candidates = bgi::intersects(shape) && bgi::satisfies([net](const Shape& other) { return other.second < net; });
      for (auto it = index.qbegin(candidates); it != index.qend(); ++it) {
        const auto& [other, other_net] = *it;
        const auto x_lo = std::max(RCXUTIL.minX(shape), RCXUTIL.minX(other));
        const auto y_lo = std::max(RCXUTIL.minY(shape), RCXUTIL.minY(other));
        const auto x_hi = std::min(RCXUTIL.maxX(shape), RCXUTIL.maxX(other));
        const auto y_hi = std::min(RCXUTIL.maxY(shape), RCXUTIL.maxY(other));
        // A single corner has no common conductor edge.
        if (x_lo == x_hi && y_lo == y_hi) {
          continue;
        }
        if (!reported.emplace(other_net, net).second) {
          continue;
        }
        RCXLOG.warn(Loc::current(), "Drawn routing short between net ", nets[other_net].get_net_name(), " and net ", nets[net].get_net_name(),
                    " on layer ", layer_name, " at (", x_lo, ", ", y_lo, ") to (", x_hi, ", ", y_hi, ") DBU");
      }
    }
  }
}

}  // namespace ircx
