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
#include "EnvironmentIndex.hpp"

#include "EnvOverlapMerger.hpp"
#include "Utility.hpp"

namespace ircx {
namespace {

EnvAxis getCoveredAxis(int32_t origin, int32_t count, int32_t step, int32_t lower_coord, int32_t upper_coord)
{
  if (step <= 0) {
    return EnvAxis{origin, count, step};
  }

  int32_t axis_origin = origin;
  int32_t axis_count = count;
  if (axis_origin > lower_coord) {
    const int32_t shift = (axis_origin - lower_coord + step - 1) / step;
    axis_origin -= shift * step;
    axis_count += shift;
  }

  const int32_t covered_upper = axis_origin + step * axis_count;
  if (covered_upper <= upper_coord) {
    axis_count += (upper_coord - covered_upper) / step + 1;
  }
  return EnvAxis{axis_origin, axis_count, step};
}

bool initTrackIndex(EnvTrackIdx& track_idx, TrackInfo& track_info, const GTLRectInt& die_shape, int32_t bucket_step,
                    bool is_horizontal)
{
  const int32_t die_x_min = RCXUTIL.minX(die_shape);
  const int32_t die_y_min = RCXUTIL.minY(die_shape);
  const int32_t die_x_max = RCXUTIL.maxX(die_shape);
  const int32_t die_y_max = RCXUTIL.maxY(die_shape);

  const int32_t track_origin = is_horizontal ? track_info.get_y_origin() : track_info.get_x_origin();
  const int32_t track_count = is_horizontal ? track_info.get_y_count() : track_info.get_x_count();
  const int32_t track_step = is_horizontal ? track_info.get_y_step() : track_info.get_x_step();
  const EnvAxis track_axis = getCoveredAxis(track_origin, track_count, track_step,
                                            is_horizontal ? die_y_min : die_x_min,
                                            is_horizontal ? die_y_max : die_x_max);
  const EnvAxis bucket_axis{
      is_horizontal ? die_x_min : die_y_min,
      RCXUTIL.ceilDivPositive(is_horizontal ? RCXUTIL.deltaX(die_shape) : RCXUTIL.deltaY(die_shape), bucket_step),
      bucket_step,
  };
  return track_idx.init(track_axis, bucket_axis);
}

}  // namespace

bool EnvironmentIndex::build(LayoutData& layout_data, TopoPool& topo_pool, double bucket_size_um, int32_t cross_layer_num)
{
  _cross_layer_num = cross_layer_num;
  _layers.clear();

  const GTLRectInt& die_shape = layout_data.get_die_shape();
  const int32_t die_x_min = RCXUTIL.minX(die_shape);
  const int32_t die_y_min = RCXUTIL.minY(die_shape);
  const int32_t die_x_max = RCXUTIL.maxX(die_shape);
  const int32_t die_y_max = RCXUTIL.maxY(die_shape);
  const int32_t bucket_step = static_cast<int32_t>(bucket_size_um * layout_data.get_dbu_per_micron());

  for (auto& [layer_idx, layer] : layout_data.get_routing_layer_map()) {
    TrackInfo& track_info = layer.get_track_info();
    LayerIndex entry;
    entry.is_prefer_horizontal = layer.get_is_prefer_horizontal();
    entry.search_track_num = 10;

    if (!initTrackIndex(entry.prefer_track, track_info, die_shape, bucket_step, entry.is_prefer_horizontal)
        || !initTrackIndex(entry.nonprefer_track, track_info, die_shape, bucket_step, !entry.is_prefer_horizontal)) {
      return false;
    }

    const EnvAxis x_axis = getCoveredAxis(track_info.get_x_origin(), track_info.get_x_count(), track_info.get_x_step(), die_x_min, die_x_max);
    const EnvAxis y_axis = getCoveredAxis(track_info.get_y_origin(), track_info.get_y_count(), track_info.get_y_step(), die_y_min, die_y_max);
    if (!entry.prefer_pixel.init(x_axis, y_axis) || !entry.nonprefer_pixel.init(x_axis, y_axis)) {
      return false;
    }

    _layers.emplace(layer_idx, std::move(entry));
  }

  for (TopoEdge& edge : topo_pool.get_edge_pool()) {
    if (!addEdge(edge)) {
      return false;
    }
  }
  for (TopoEdge& edge : topo_pool.get_special_edge_pool()) {
    if (!addEdge(edge)) {
      return false;
    }
  }
  return true;
}

bool EnvironmentIndex::addEdge(TopoEdge& edge)
{
  if (!edge.get_is_wire()) {
    return true;
  }
  const auto it = _layers.find(edge.get_layer_idx());
  if (it == _layers.end()) {
    return false;
  }
  LayerIndex& layer = it->second;
  const bool is_prefer = edge.get_line_segment().get_is_horizontal() == layer.is_prefer_horizontal;
  (is_prefer ? layer.prefer_track : layer.nonprefer_track).addTopoEdge(edge);
  (is_prefer ? layer.prefer_pixel : layer.nonprefer_pixel).addTopoEdge(edge);
  return true;
}

std::vector<EdgeEnvInterval> EnvironmentIndex::querySameLayerEnv(TopoEdge& edge) const
{
  const auto it = _layers.find(edge.get_layer_idx());
  if (it == _layers.end()) {
    return {};
  }
  const LayerIndex& layer = it->second;
  const EnvTrackIdx& track = (edge.get_line_segment().get_is_horizontal() == layer.is_prefer_horizontal)
                                 ? layer.prefer_track
                                 : layer.nonprefer_track;
  const auto upper = track.getOverlapList(edge.get_line_segment(), layer.search_track_num);
  const auto lower = track.getOverlapList(edge.get_line_segment(), -layer.search_track_num);
  return mergeTrackOverlaps(edge.get_line_segment().get_lower(), edge.get_line_segment().get_upper(), lower, upper);
}

std::vector<EnvLayerPixelOverlapList> EnvironmentIndex::queryCrossLayerPixels(const LineSegment& line_segment, int32_t base_layer_idx,
                                                                              bool is_upper_layer) const
{
  if (_layers.empty()) {
    return {};
  }
  const int32_t min_layer_idx = _layers.begin()->first;
  const int32_t max_layer_idx = _layers.rbegin()->first;

  std::vector<EnvLayerPixelOverlapList> result;
  for (int32_t delta = 1; delta <= _cross_layer_num; ++delta) {
    int32_t candidate_layer_idx = 0;
    if (is_upper_layer) {
      if (base_layer_idx > max_layer_idx || max_layer_idx - base_layer_idx < delta) {
        break;
      }
      candidate_layer_idx = base_layer_idx + delta;
    } else {
      if (base_layer_idx < min_layer_idx || base_layer_idx - min_layer_idx < delta) {
        break;
      }
      candidate_layer_idx = base_layer_idx - delta;
    }

    const auto it = _layers.find(candidate_layer_idx);
    if (it == _layers.end()) {
      continue;
    }
    const LayerIndex& layer = it->second;
    const EnvPixelGrid& pixel_grid = (layer.is_prefer_horizontal != line_segment.get_is_horizontal())
                                         ? layer.prefer_pixel
                                         : layer.nonprefer_pixel;
    auto overlaps = pixel_grid.getOverlapList(line_segment);
    if (!overlaps.empty()) {
      result.push_back(EnvLayerPixelOverlapList{candidate_layer_idx, std::move(overlaps)});
    }
  }
  return result;
}

}  // namespace ircx
