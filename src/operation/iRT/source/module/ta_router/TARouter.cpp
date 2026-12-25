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
#include "TARouter.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <queue>
#include <set>
#include <span>
#include <tuple>
#include <utility>

#include "DataManager.hpp"
#include "Database.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "ReplayCapture.h"
#include "ReplayRouting.hpp"
#include "RoutingLayer.hpp"
#include "Utility.hpp"
#include "ViaMaster.hpp"
#include "refinement/TARefinement.hpp"

namespace irt {

TARouter* TARouter::ta_router_instance_ = nullptr;

void TARouter::initInst()
{
  if (ta_router_instance_ == nullptr) {
    ta_router_instance_ = new TARouter();
  }
}

TARouter& TARouter::getInst()
{
  if (ta_router_instance_ == nullptr) {
    RTLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *ta_router_instance_;
}

void TARouter::destroyInst()
{
  if (ta_router_instance_ != nullptr) {
    delete ta_router_instance_;
    ta_router_instance_ = nullptr;
  }
}

void TARouter::route()
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");
  const auto& axis = RTDM.getDatabase().get_gcell_axis();
  int32_t bucket_width = 0;
  for (const auto* grids : {&axis.get_x_grid_list(), &axis.get_y_grid_list()})
    for (const auto& grid : *grids)
      bucket_width = std::max(bucket_width, grid.get_step_length());
  track_table_.clear(bucket_width, &RTDM.getDatabase());
  only_pitch_ = RTDM.getOnlyPitch();

  initTANetList();

  assignTracksForNets();

  rerouteOverflowNets();
  track_table_.releaseUsageForRefinement();
  runTARefinement(*this);

  RoutingSearchWorkers workers(std::max(1, RTDM.getConfig().thread_number));
  outputNets(workers);
  if (ecc::replay::enabled()) {
    auto& database = RTDM.getDatabase();
    captureReplayRouting("track_assignment_complete", database.get_net_detailed_result_map(), database.get_net_detailed_patch_map());
  }
  updateSummary(workers);
  printSummary();

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void TARouter::initTANetList()
{
  Database& database = RTDM.getDatabase();
  std::vector<Net>& net_list = database.get_net_list();
  const std::map<int32_t, std::vector<Segment<LayerCoord>>>& global_result_map = database.get_net_global_result_map();

  constexpr char kSkipNet = 0;
  constexpr char kLocalNet = 1;
  constexpr char kTANet = 2;
  std::vector<char> net_status_list(net_list.size(), kSkipNet);
  std::vector<TANet> ta_net_list(net_list.size());

#pragma omp parallel for schedule(dynamic, 256)
  for (int32_t net_idx = 0; net_idx < static_cast<int32_t>(net_list.size()); net_idx++) {
    Net& net = net_list[net_idx];
    if (net.get_pin_list().size() < 2) {
      continue;
    }
    auto global_iter = global_result_map.find(net.get_net_idx());
    if (global_iter == global_result_map.end() || global_iter->second.empty()) {
      continue;
    }
    TANet ta_net = buildTANet(net, global_iter->second);
    if (ta_net.edge_list.empty()) {
      continue;
    }
    bool has_wire_edge = false;
    for (const TAEdge& edge : ta_net.edge_list) {
      if (!edge.is_via) {
        has_wire_edge = true;
        break;
      }
    }
    // A local net (all pins inside one gcell) needs no wire, so TA has nothing to do
    if (!has_wire_edge) {
      net_status_list[net_idx] = kLocalNet;
      continue;
    }
    ta_net_list[net_idx] = std::move(ta_net);
    net_status_list[net_idx] = kTANet;
  }

  ta_net_list_.clear();
  ta_net_list_.reserve(net_list.size());
  int32_t local_net_num = 0;
  for (int32_t net_idx = 0; net_idx < static_cast<int32_t>(net_list.size()); net_idx++) {
    if (net_status_list[net_idx] == kLocalNet) {
      local_net_num++;
    } else if (net_status_list[net_idx] == kTANet) {
      ta_net_list_.push_back(std::move(ta_net_list[net_idx]));
    }
  }
  auto clock_end = std::stable_partition(ta_net_list_.begin(), ta_net_list_.end(),
                                         [](const TANet& net) { return net.origin_net->get_connect_type() == ConnectType::kClock; });
  RTLOG.info(Loc::current(), "TA clock-first net num: ", clock_end - ta_net_list_.begin());
  RTLOG.info(Loc::current(), "TA net num: ", ta_net_list_.size(), ", local net num: ", local_net_num, " (routed by DR)");
}

TARouter::TANet TARouter::buildTANet(Net& net, const std::vector<Segment<LayerCoord>>& global_result_list)
{
  TANet ta_net;
  ta_net.origin_net = &net;
  ta_net.net_idx = net.get_net_idx();
  if (global_result_list.empty()) {
    return ta_net;
  }

  std::vector<Segment<LayerCoord>> segment_list = global_result_list;
  std::map<LayerCoord, std::set<int32_t>, CmpLayerCoordByXASC> key_coord_pin_map;
  std::vector<LayerCoord> candidate_root_coord_list;
  std::set<LayerCoord, CmpLayerCoordByXASC> root_key_set;
  int32_t bottom_layer_idx = RTDM.getConfig().bottom_routing_layer_idx;
  int32_t top_layer_idx = RTDM.getConfig().top_routing_layer_idx;
  for (Pin& pin : net.get_pin_list()) {
    AccessPoint& access_point = pin.get_access_point();
    LayerCoord key(access_point.get_grid_coord(), std::clamp(access_point.get_layer_idx(), bottom_layer_idx, top_layer_idx));
    key_coord_pin_map[key].insert(pin.get_pin_idx());
    if (root_key_set.insert(key).second) {
      candidate_root_coord_list.push_back(key);
    }
  }

  MTree<LayerCoord> coord_tree = RTUTIL.getTreeByFullFlow(candidate_root_coord_list, segment_list, key_coord_pin_map);
  std::vector<Segment<TNode<LayerCoord>*>> tree_segment_list = RTUTIL.getSegListByTree(coord_tree);
  std::vector<Segment<LayerCoord>> normalized_segment_list;
  normalized_segment_list.reserve(tree_segment_list.size());
  for (Segment<TNode<LayerCoord>*>& tree_segment : tree_segment_list) {
    normalized_segment_list.emplace_back(tree_segment.get_first()->value(), tree_segment.get_second()->value());
  }

  NodeMap node_map;
  buildTANetFromSegments(ta_net, normalized_segment_list, node_map);
  attachPins(ta_net, node_map);
  return ta_net;
}

void TARouter::buildTANetFromSegments(TANet& ta_net, const std::vector<Segment<LayerCoord>>& segment_list, NodeMap& node_map)
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  for (const Segment<LayerCoord>& segment : segment_list) {
    const LayerCoord& first_coord = segment.get_first();
    const LayerCoord& second_coord = segment.get_second();
    if (first_coord.get_layer_idx() == second_coord.get_layer_idx()) {
      if (first_coord.get_planar_coord() == second_coord.get_planar_coord()) {
        continue;
      }
      int32_t first_node_idx = getOrCreateNode(ta_net, node_map, first_coord.get_x(), first_coord.get_y(), first_coord.get_layer_idx());
      int32_t second_node_idx = getOrCreateNode(ta_net, node_map, second_coord.get_x(), second_coord.get_y(), second_coord.get_layer_idx());
      PlanarRect guide_rect = RTUTIL.getRealRectByGCell(first_coord, second_coord, gcell_axis);
      addEdge(ta_net, first_node_idx, second_node_idx, first_coord.get_layer_idx(), guide_rect, false);
      continue;
    }

    int32_t first_layer_idx = first_coord.get_layer_idx();
    int32_t second_layer_idx = second_coord.get_layer_idx();
    RTUTIL.swapByASC(first_layer_idx, second_layer_idx);
    PlanarRect guide_rect = RTUTIL.getRealRectByGCell(first_coord.get_planar_coord(), second_coord.get_planar_coord(), gcell_axis);
    if (first_coord.get_planar_coord() != second_coord.get_planar_coord()) {
      // A valid via stack must be vertical at one planar coordinate.
      guide_rect = RTUTIL.getRealRectByGCell(first_coord.get_planar_coord(), gcell_axis);
    }
    int32_t previous_node_idx = -1;
    for (int32_t layer_idx = first_layer_idx; layer_idx <= second_layer_idx; layer_idx++) {
      int32_t node_idx = getOrCreateNode(ta_net, node_map, first_coord.get_x(), first_coord.get_y(), layer_idx);
      if (previous_node_idx != -1) {
        addEdge(ta_net, previous_node_idx, node_idx, layer_idx - 1, guide_rect, true);
      }
      previous_node_idx = node_idx;
    }
  }
}

int32_t TARouter::getOrCreateNode(TANet& ta_net, NodeMap& node_map, int32_t x, int32_t y, int32_t layer_idx)
{
  std::tuple<int32_t, int32_t, int32_t> key(x, y, layer_idx);
  auto iter = node_map.find(key);
  if (iter != node_map.end()) {
    return iter->second;
  }

  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  PlanarRect gcell_rect = RTUTIL.getRealRectByGCell(PlanarCoord(x, y), gcell_axis);

  TANode ta_node;
  ta_node.grid_coord = PlanarCoord(x, y);
  ta_node.real_coord = LayerCoord(gcell_rect.getMidPoint(), layer_idx);

  int32_t node_idx = static_cast<int32_t>(ta_net.node_list.size());
  ta_net.node_list.push_back(ta_node);
  node_map[key] = node_idx;
  return node_idx;
}

void TARouter::addEdge(TANet& ta_net, int32_t first_node_idx, int32_t second_node_idx, int32_t layer_idx, const PlanarRect& guide_rect, bool is_via)
{
  TAEdge edge;
  edge.first_node_idx = first_node_idx;
  edge.second_node_idx = second_node_idx;
  edge.layer_idx = layer_idx;
  edge.guide_rect = guide_rect;
  edge.is_via = is_via;
  int32_t edge_idx = static_cast<int32_t>(ta_net.edge_list.size());
  ta_net.edge_list.push_back(edge);
  ta_net.node_list[first_node_idx].edge_idx_list.push_back(edge_idx);
  ta_net.node_list[second_node_idx].edge_idx_list.push_back(edge_idx);
}

void TARouter::attachPins(TANet& ta_net, NodeMap& node_map)
{
  int32_t bottom_layer_idx = RTDM.getConfig().bottom_routing_layer_idx;
  int32_t top_layer_idx = RTDM.getConfig().top_routing_layer_idx;
  for (Pin& pin : ta_net.origin_net->get_pin_list()) {
    AccessPoint& access_point = pin.get_access_point();
    PlanarCoord ap_grid_coord = access_point.get_grid_coord();
    int32_t ap_layer_idx = std::clamp(access_point.get_layer_idx(), bottom_layer_idx, top_layer_idx);
    std::tuple<int32_t, int32_t, int32_t> key(ap_grid_coord.get_x(), ap_grid_coord.get_y(), ap_layer_idx);
    int32_t node_idx = node_map.at(key);
    // Pin is a gcell terminal. TA stops just inside the gcell boundary; DR connects the AP.
    ta_net.node_list[node_idx].pin_ap_list.push_back(access_point.get_real_coord());
  }

  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  std::vector<bool> via_edge_visited(ta_net.edge_list.size(), false);
  for (int32_t edge_idx = 0; edge_idx < static_cast<int32_t>(ta_net.edge_list.size()); ++edge_idx) {
    if (via_edge_visited[edge_idx] || !ta_net.edge_list[edge_idx].is_via) {
      continue;
    }
    const auto stack_node_idx_list = collectViaStackNodes(ta_net, edge_idx, via_edge_visited);
    if (std::ranges::none_of(stack_node_idx_list, [&](int32_t node_idx) { return !ta_net.node_list[node_idx].pin_ap_list.empty(); })) {
      continue;
    }
    const PlanarRect gcell_rect = RTUTIL.getRealRectByGCell(ta_net.node_list[stack_node_idx_list.front()].grid_coord, gcell_axis);
    const int32_t init_x = resolveViaStackFreeCoord(ta_net, stack_node_idx_list, gcell_rect, true);
    const int32_t init_y = resolveViaStackFreeCoord(ta_net, stack_node_idx_list, gcell_rect, false);
    for (int32_t node_idx : stack_node_idx_list) {
      TANode& ta_node = ta_net.node_list[node_idx];
      ta_node.real_coord = LayerCoord(init_x, init_y, ta_node.real_coord.get_layer_idx());
    }
  }
}

std::vector<int32_t> TARouter::collectViaStackNodes(const TANet& ta_net, int32_t start_edge_idx, std::vector<bool>& via_edge_visited) const
{
  std::vector<int32_t> stack_node_idx_list;
  std::vector<bool> node_in_stack(ta_net.node_list.size(), false);
  std::vector<int32_t> edge_stack;
  edge_stack.push_back(start_edge_idx);
  via_edge_visited[start_edge_idx] = true;
  while (!edge_stack.empty()) {
    int32_t edge_idx = edge_stack.back();
    edge_stack.pop_back();
    const TAEdge& via_edge = ta_net.edge_list[edge_idx];
    for (int32_t node_idx : {via_edge.first_node_idx, via_edge.second_node_idx}) {
      if (!node_in_stack[node_idx]) {
        node_in_stack[node_idx] = true;
        stack_node_idx_list.push_back(node_idx);
      }
      for (int32_t next_edge_idx : ta_net.node_list[node_idx].edge_idx_list) {
        if (!ta_net.edge_list[next_edge_idx].is_via || via_edge_visited[next_edge_idx]) {
          continue;
        }
        via_edge_visited[next_edge_idx] = true;
        edge_stack.push_back(next_edge_idx);
      }
    }
  }
  return stack_node_idx_list;
}

std::vector<int32_t> TARouter::getViaStackTracks(const TANet& net, const std::vector<int32_t>& nodes, bool is_x, int32_t lo, int32_t hi) const
{
  const auto& layers = RTDM.getDatabase().get_routing_layer_list();
  std::set<int32_t> participating;
  for (int32_t node : nodes) {
    const auto z = net.node_list[node].real_coord.get_layer_idx();
    if (size_t(z) < layers.size() && layers[z].isPreferH() != is_x)
      participating.insert(z);
  }
  if (participating.empty()) {
    for (int32_t node : nodes) {
      const auto z = net.node_list[node].real_coord.get_layer_idx();
      if (size_t(z) < layers.size())
        participating.insert(z);
    }
  }
  std::vector<int32_t> common;
  std::vector<int32_t> available;
  for (int32_t z : participating) {
    const auto& layer = layers[z];
    auto tracks = RTUTIL.getScaleList(lo, hi, is_x ? layer.getXTrackGridList() : layer.getYTrackGridList());
    if (participating.size() == 1)
      return tracks;
    available.insert(available.end(), tracks.begin(), tracks.end());
    if (z == *participating.begin()) {
      common = std::move(tracks);
    } else {
      std::vector<int32_t> intersection;
      std::set_intersection(common.begin(), common.end(), tracks.begin(), tracks.end(), std::back_inserter(intersection));
      common = std::move(intersection);
    }
  }
  if (!common.empty())
    return common;
  std::ranges::sort(available);
  available.erase(std::unique(available.begin(), available.end()), available.end());
  return available;
}

int32_t TARouter::resolveViaStackFreeCoord(const TANet& ta_net, const std::vector<int32_t>& stack_node_idx_list, const PlanarRect& gcell_rect, bool is_x) const
{
  int64_t sum = 0;
  int32_t count = 0;
  for (int32_t node_idx : stack_node_idx_list) {
    for (const PlanarCoord& ap : ta_net.node_list[node_idx].pin_ap_list) {
      sum += is_x ? ap.get_x() : ap.get_y();
      ++count;
    }
  }
  const int32_t lo = is_x ? gcell_rect.get_ll_x() : gcell_rect.get_ll_y();
  const int32_t hi = is_x ? gcell_rect.get_ur_x() : gcell_rect.get_ur_y();
  const int32_t center = count ? sum / count : (int64_t{lo} + hi) / 2;
  const auto tracks = getViaStackTracks(ta_net, stack_node_idx_list, is_x, lo, hi);
  const auto best
      = std::ranges::min_element(tracks, {}, [&](int32_t track) { return std::tuple{track <= lo || track >= hi, std::abs(int64_t{track} - center), track}; });
  if (best != tracks.end())
    return *best;
  return (int64_t{hi} - lo >= 2) ? std::clamp(center, lo + 1, hi - 1) : static_cast<int32_t>((int64_t{lo} + hi) / 2);
}

void TARouter::assignTracksForNets(const std::set<int32_t>* overflow_nets)
{
  if (ta_net_list_.empty() || (overflow_nets && overflow_nets->empty()))
    return;
  auto& database = RTDM.getDatabase();
  std::vector<uint8_t> overflow_flags;
  if (overflow_nets) {
    overflow_flags.resize(database.get_net_list().size());
    for (int32_t net_idx : *overflow_nets)
      if (net_idx >= 0 && static_cast<size_t>(net_idx) < overflow_flags.size())
        overflow_flags[net_idx] = 1;
  }
  const auto needs_assignment = [&](const TANet& net) {
    if (!overflow_nets)
      return true;
    if (net.net_idx >= 0 && static_cast<size_t>(net.net_idx) < overflow_flags.size())
      return overflow_flags[net.net_idx] != 0;
    return overflow_nets->contains(net.net_idx);
  };

  std::vector<uint32_t> work;
  work.reserve(overflow_nets ? overflow_nets->size() : ta_net_list_.size());
  for (uint32_t pos = 0; pos < ta_net_list_.size(); ++pos)
    if (needs_assignment(ta_net_list_[pos]))
      work.push_back(pos);

  const uint64_t sequence_base = track_table_.reserveUsageOrder(ta_net_list_.size());
  const auto commit = [&](uint32_t pos, bool record_wave) {
    auto& net = ta_net_list_[pos];
    TATrackTable::UsageOrder order{sequence_base + pos};
    if (overflow_nets)
      track_table_.ripupNet(net.net_idx, record_wave);
    commitNetUsage(net, &order, record_wave);
    if (!overflow_nets)
      net.straight_runs.reset();
  };

  const int threads = std::max(1, RTDM.getConfig().thread_number);
  if (threads <= 1 || work.size() <= 1) {
    for (uint32_t pos : work) {
      assignTracks(ta_net_list_[pos]);
      commit(pos, false);
    }
    return;
  }

  constexpr size_t kMaxBatch = 4096;
  const size_t min_batch = std::clamp<size_t>(size_t(threads) * 4, 64, kMaxBatch);
  size_t batch_size = std::clamp<size_t>(size_t(threads) * 16, 256, 2048);
  std::vector<std::vector<LayerCoord>> saved_nodes(kMaxBatch);
  std::vector<std::vector<int32_t>> saved_tracks(kMaxBatch);
  std::vector<std::vector<TrackReadSpan>> read_spans(kMaxBatch);

  for (size_t first = 0; first < work.size();) {
    const size_t count = std::min(batch_size, work.size() - first);
    const int chunk = static_cast<int>(std::clamp<size_t>(count / (size_t(threads) * 2), 1, 16));
    const int wave_threads = std::min(threads, static_cast<int>((count + chunk - 1) / chunk));
    // Workers share one usage snapshot and score each net with its own usage excluded.
#pragma omp parallel for num_threads(wave_threads) schedule(dynamic, chunk)
    for (size_t slot = 0; slot < count; ++slot) {
      auto& net = ta_net_list_[work[first + slot]];
      if (slot == 0) {
        assignTracks(net);
        continue;
      }
      auto& nodes = saved_nodes[slot];
      nodes.resize(net.node_list.size());
      for (size_t i = 0; i < nodes.size(); ++i)
        nodes[i] = net.node_list[i].real_coord;
      auto& tracks = saved_tracks[slot];
      tracks.resize(net.edge_list.size());
      for (size_t i = 0; i < tracks.size(); ++i)
        tracks[i] = net.edge_list[i].track_coord;
      auto& spans = read_spans[slot];
      spans.clear();
      assignTracks(net, &spans);
    }

    // Revalidate scoring queries against earlier commits and retire in net order.
    track_table_.beginWave();
    size_t conflicts = 0;
    for (size_t slot = 0; slot < count; ++slot) {
      const uint32_t pos = work[first + slot];
      auto& net = ta_net_list_[pos];
      const bool conflict = slot > 0 && std::ranges::any_of(read_spans[slot], [&](const TrackReadSpan& span) {
        const auto& candidates = (*net.straight_runs)[span.run_idx].candidate_track_list;
        return std::ranges::any_of(candidates, [&](int32_t track) {
          return track_table_.hasWaveConflict({span.layer_idx, track}, span.begin_scale, span.end_scale);
        });
      });
      if (conflict) {
        ++conflicts;
        for (size_t i = 0; i < net.node_list.size(); ++i)
          net.node_list[i].real_coord = saved_nodes[slot][i];
        for (size_t i = 0; i < net.edge_list.size(); ++i)
          net.edge_list[i].track_coord = saved_tracks[slot][i];
        assignTracks(net);
      }
      commit(pos, true);
    }

    first += count;
    if (count == batch_size) {
      if (conflicts * 16 > count)
        batch_size = std::max(min_batch, batch_size / 2);
      else if (conflicts * 64 < count)
        batch_size = std::min(kMaxBatch, batch_size * 2);
    }
  }
}

void TARouter::prepareStraightRuns(TANet& ta_net) const
{
  // Straight runs remain valid across reroutes because topology, pins, guides, and fixed geometry stay fixed.
  const auto run_edge_idx_lists = buildStraightRunList(ta_net);
  auto& runs = ta_net.straight_runs.emplace();
  runs.reserve(run_edge_idx_lists.size());
  for (const auto& edge_idx_list : run_edge_idx_lists) {
    runs.push_back(buildStraightRun(ta_net, edge_idx_list));
  }
}

void TARouter::assignTracks(TANet& ta_net, std::vector<TrackReadSpan>* read_spans) const
{
  if (!ta_net.straight_runs) {
    prepareStraightRuns(ta_net);
  }
  const auto& runs = *ta_net.straight_runs;
  for (uint32_t run_idx = 0; run_idx < runs.size(); ++run_idx) {
    assignWireTrack(ta_net, runs[run_idx], run_idx, read_spans);
  }
  updateNodeAndViaCoords(ta_net);
}

TARouter::StraightRun TARouter::buildStraightRun(const TANet& ta_net, const std::vector<int32_t>& run_edge_idx_list) const
{
  const auto& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  const TAEdge& first_edge = ta_net.edge_list[run_edge_idx_list.front()];
  const RoutingLayer& routing_layer = routing_layer_list[first_edge.layer_idx];

  StraightRun run;
  run.edges.reserve(run_edge_idx_list.size());
  std::vector<std::vector<int32_t>> edge_tracks;
  edge_tracks.reserve(run_edge_idx_list.size());
  for (int32_t edge_idx : run_edge_idx_list) {
    const TAEdge& edge = ta_net.edge_list[edge_idx];
    EdgeTrackContext context;
    context.edge_idx = edge_idx;
    context.is_horizontal = (getEdgeDirection(ta_net, edge) == Direction::kHorizontal);
    // A pin edge should aim at the AP track; a normal edge stays near the guide center.
    context.desired_coord = getDesiredTrack(ta_net, edge, context.is_horizontal);
    auto tracks = context.is_horizontal
                      ? RTUTIL.getScaleList(edge.guide_rect.get_ll_y(), edge.guide_rect.get_ur_y(), routing_layer.getYTrackGridList())
                      : RTUTIL.getScaleList(edge.guide_rect.get_ll_x(), edge.guide_rect.get_ur_x(), routing_layer.getXTrackGridList());
    if (tracks.empty()) {
      tracks.push_back(context.desired_coord);
    }
    edge_tracks.push_back(std::move(tracks));

    run.edges.push_back(std::move(context));
  }

  auto& candidate_track_list = run.candidate_track_list;
  candidate_track_list = edge_tracks.front();
  for (size_t i = 1; i < edge_tracks.size(); i++) {
    std::vector<int32_t> intersection;
    std::set_intersection(candidate_track_list.begin(), candidate_track_list.end(), edge_tracks[i].begin(), edge_tracks[i].end(),
                          std::back_inserter(intersection));
    candidate_track_list.swap(intersection);
  }
  if (candidate_track_list.empty()) {
    std::set<int32_t> candidate_track_set;
    for (const auto& tracks : edge_tracks) {
      candidate_track_set.insert(tracks.begin(), tracks.end());
    }
    candidate_track_list.assign(candidate_track_set.begin(), candidate_track_set.end());
  }
  auto& database = RTDM.getDatabase();
  const auto& trees = database.get_type_layer_fixed_rect_rtree_map()[true];
  const auto tree = trees.find(first_edge.layer_idx);
  if (tree == trees.end())
    return run;

  const int32_t half_width = routing_layer.get_min_width() / 2;
  const int64_t min_cross = int64_t{candidate_track_list.front()} - half_width;
  const int64_t max_cross = int64_t{candidate_track_list.back()} + half_width;
  using FixedHit = std::pair<int32_t, const EXTLayerRect*>;
  thread_local std::vector<FixedHit> hits;
  for (auto& context : run.edges) {
    const auto& guide = ta_net.edge_list[context.edge_idx].guide_rect;
    const auto region = RTUTIL.convertToBGRectInt(RTUTIL.getEnlargedRect(guide, database.get_detection_distance()));
    hits.clear();
    for (auto it = tree->second.qbegin(bgi::intersects(region)); it != tree->second.qend(); ++it)
      hits.push_back(it->second);
    // Deduplicate fixed shapes by owner and pointer, and accumulate their costs in that order.
    std::sort(hits.begin(), hits.end(), [](const FixedHit& a, const FixedHit& b) {
      return a.first == b.first ? std::less<const EXTLayerRect*>{}(a.second, b.second) : a.first < b.first;
    });
    const auto end = std::unique(hits.begin(), hits.end());
    for (auto it = hits.begin(); it != end; ++it) {
      const auto& [net_idx, rect] = *it;
      const auto& shape = rect->get_real_rect();
      const auto enlarged = RTUTIL.getEnlargedRect(shape, routing_layer.getPRLSpacing(shape));
      const int32_t cross_lo = context.is_horizontal ? enlarged.get_ll_y() : enlarged.get_ll_x();
      const int32_t cross_hi = context.is_horizontal ? enlarged.get_ur_y() : enlarged.get_ur_x();
      if (cross_lo < max_cross && cross_hi > min_cross)
        context.fixed_rect_list.emplace_back(net_idx, shape, enlarged);
    }
  }
  return run;
}

void TARouter::assignWireTrack(TANet& ta_net, const StraightRun& run, uint32_t run_idx, std::vector<TrackReadSpan>* read_spans) const
{
  const TAEdge& first_edge = ta_net.edge_list[run.edges.front().edge_idx];
  const auto& routing_layer = RTDM.getDatabase().get_routing_layer_list()[first_edge.layer_idx];
  const auto& candidates = run.candidate_track_list;
  const int32_t half_width = routing_layer.get_min_width() / 2;
  constexpr double kOverlapFixedCost = 1000.0;
  constexpr double kOverlapLengthCost = 20.0;
  const double overlap_fixed_cost = only_pitch_ > 0 ? 5.0 * static_cast<double>(only_pitch_) : kOverlapFixedCost;

  struct CandidateCost
  {
    double group_cost = 0.0;
    double group_obstacle_length = 0.0;
    double fixed_cost = 0.0;
    double obstacle_length = 0.0;
  };
  thread_local std::vector<CandidateCost> costs;
  costs.assign(candidates.size(), {});
  int32_t history_begin = std::numeric_limits<int32_t>::max();
  int32_t history_end = std::numeric_limits<int32_t>::min();
  for (const auto& context : run.edges) {
    const TAEdge& edge = ta_net.edge_list[context.edge_idx];
    const auto [begin_scale, end_scale] = getEdgeScaleRange(ta_net, edge, context.is_horizontal, true);
    history_begin = std::min(history_begin, begin_scale);
    history_end = std::max(history_end, end_scale);
    const int32_t guide_lo = context.is_horizontal ? edge.guide_rect.get_ll_x() : edge.guide_rect.get_ll_y();
    const int32_t guide_hi = context.is_horizontal ? edge.guide_rect.get_ur_x() : edge.guide_rect.get_ur_y();
    const bool clip_to_span = begin_scale < end_scale;
    const int32_t check_lo = clip_to_span ? std::clamp(begin_scale, guide_lo, guide_hi) : guide_lo;
    const int32_t check_hi = clip_to_span ? std::clamp(end_scale, guide_lo, guide_hi) : guide_hi;

    // Accumulate each candidate's fixed costs in per-edge shape order to preserve rounding.
    for (const auto& [fixed_net_idx, fixed_rect, enlarged] : context.fixed_rect_list) {
      const int32_t rect_lo = context.is_horizontal ? enlarged.get_ll_x() : enlarged.get_ll_y();
      const int32_t rect_hi = context.is_horizontal ? enlarged.get_ur_x() : enlarged.get_ur_y();
      if (rect_lo >= check_hi || rect_hi <= check_lo)
        continue;
      const int32_t cross_lo = context.is_horizontal ? enlarged.get_ll_y() : enlarged.get_ll_x();
      const int32_t cross_hi = context.is_horizontal ? enlarged.get_ur_y() : enlarged.get_ur_x();
      const int32_t blocked_length = std::min(check_hi, rect_hi) - std::max(check_lo, rect_lo);
      const auto first = std::upper_bound(candidates.begin(), candidates.end(), int64_t{cross_lo} - half_width);
      const auto end = std::lower_bound(first, candidates.end(), int64_t{cross_hi} + half_width);
      for (auto it = first; it != end; ++it) {
        if (fixed_net_idx == ta_net.net_idx) {
          const int32_t track = *it;
          const PlanarRect check_rect = context.is_horizontal ? PlanarRect(check_lo, track - half_width, check_hi, track + half_width)
                                                              : PlanarRect(track - half_width, check_lo, track + half_width, check_hi);
          if (RTUTIL.isOpenOverlap(check_rect, fixed_rect))
            continue;
        }
        auto& cost = costs[it - candidates.begin()];
        if (fixed_net_idx < 0)
          cost.obstacle_length += blocked_length;
        else
          cost.fixed_cost += overlap_fixed_cost + kOverlapLengthCost * blocked_length;
      }
    }
    if (read_spans && begin_scale < end_scale)
      read_spans->push_back({edge.layer_idx, run_idx, begin_scale, end_scale});
    for (size_t i = 0; i < candidates.size(); ++i) {
      const int32_t track = candidates[i];
      const auto overlap = track_table_.getOverlap({edge.layer_idx, track}, begin_scale, end_scale, ta_net.net_idx);
      const double overlap_cost = overlap.interval_num * overlap_fixed_cost + overlap.length * kOverlapLengthCost;
      auto& cost = costs[i];
      cost.group_cost += std::abs(track - context.desired_coord) + overlap_cost + cost.fixed_cost * 2;
      cost.group_obstacle_length += cost.obstacle_length;
      cost.fixed_cost = 0.0;
      cost.obstacle_length = 0.0;
    }
  }

  const int32_t spacing = routing_layer.getPRLSpacing(routing_layer.get_min_width());
  int32_t best_track_coord = candidates.front();
  int32_t best_valid_track_coord = -1;
  double best_cost = std::numeric_limits<double>::max();
  double best_valid_cost = std::numeric_limits<double>::max();
  for (size_t i = 0; i < candidates.size(); ++i) {
    const int32_t track_coord = candidates[i];
    double group_cost = costs[i].group_cost;
    const double group_obstacle_length = costs[i].group_obstacle_length;
    const TATrackTable::Key track_key{first_edge.layer_idx, track_coord};
    group_cost += track_table_.getLocalHistoryCost(track_key, history_begin - spacing, history_end + spacing);
    if (group_obstacle_length <= 0.0) {
      if (group_cost < best_valid_cost) {
        best_valid_cost = group_cost;
        best_valid_track_coord = track_coord;
      }
    }
    // If every track is blocked, keep the least-bad one instead of dropping the net.
    group_cost += group_obstacle_length * 1.0e9;
    if (group_cost < best_cost) {
      best_cost = group_cost;
      best_track_coord = track_coord;
    }
  }
  if (best_valid_track_coord != -1) {
    best_track_coord = best_valid_track_coord;
  }
  for (const auto& context : run.edges) {
    ta_net.edge_list[context.edge_idx].track_coord = best_track_coord;
  }
}

std::vector<std::vector<int32_t>> TARouter::buildStraightRunList(const TANet& ta_net) const
{
  const std::vector<TAEdge>& edge_list = ta_net.edge_list;
  std::vector<bool> visited(edge_list.size(), false);
  std::vector<std::vector<int32_t>> run_list;
  for (int32_t start_edge_idx = 0; start_edge_idx < static_cast<int32_t>(edge_list.size()); start_edge_idx++) {
    const TAEdge& start_edge = edge_list[start_edge_idx];
    if (visited[start_edge_idx] || start_edge.is_via) {
      continue;
    }
    Direction start_direction = getEdgeDirection(ta_net, start_edge);
    if (start_direction != Direction::kHorizontal && start_direction != Direction::kVertical) {
      continue;
    }
    int32_t start_layer_idx = start_edge.layer_idx;
    std::vector<int32_t> run_edge_idx_list;
    std::queue<int32_t> edge_queue;
    edge_queue.push(start_edge_idx);
    visited[start_edge_idx] = true;
    while (!edge_queue.empty()) {
      int32_t edge_idx = edge_queue.front();
      edge_queue.pop();
      run_edge_idx_list.push_back(edge_idx);
      const TAEdge& edge = edge_list[edge_idx];
      for (int32_t node_idx : {edge.first_node_idx, edge.second_node_idx}) {
        for (int32_t next_edge_idx : ta_net.node_list[node_idx].edge_idx_list) {
          if (visited[next_edge_idx]) {
            continue;
          }
          const TAEdge& next_edge = edge_list[next_edge_idx];
          if (next_edge.is_via || next_edge.layer_idx != start_layer_idx) {
            continue;
          }
          if (getEdgeDirection(ta_net, next_edge) != start_direction) {
            continue;
          }
          visited[next_edge_idx] = true;
          edge_queue.push(next_edge_idx);
        }
      }
    }
    run_list.push_back(std::move(run_edge_idx_list));
  }
  return run_list;
}

int32_t TARouter::getDesiredTrack(const TANet& ta_net, const TAEdge& edge, bool is_horizontal) const
{
  return getDesiredTrackInfo(ta_net, edge, is_horizontal).coord;
}

TARouter::DesiredTrack TARouter::getDesiredTrackInfo(const TANet& ta_net, const TAEdge& edge, bool is_horizontal) const
{
  int64_t scale_sum = 0;
  int32_t ap_num = 0;
  const auto collect_pin_tracks = [&](const TANode& ta_node) {
    for (const PlanarCoord& ap_coord : ta_node.pin_ap_list) {
      scale_sum += is_horizontal ? ap_coord.get_y() : ap_coord.get_x();
      ap_num++;
    }
  };

  // Search both endpoint columns with one queue and visited set.
  std::vector<int32_t> visited;
  visited.reserve(12);
  visited.push_back(edge.first_node_idx);
  if (edge.second_node_idx != edge.first_node_idx) {
    visited.push_back(edge.second_node_idx);
  }
  for (size_t i = 0; i < visited.size(); ++i) {
    const int32_t node_idx = visited[i];
    const TANode& node = ta_net.node_list[node_idx];
    collect_pin_tracks(node);
    for (int32_t edge_idx : node.edge_idx_list) {
      const TAEdge& incident = ta_net.edge_list[edge_idx];
      if (!incident.is_via) {
        continue;
      }
      const int32_t other_idx = incident.first_node_idx == node_idx ? incident.second_node_idx : incident.first_node_idx;
      if (ta_net.node_list[other_idx].grid_coord == node.grid_coord
          && std::find(visited.begin(), visited.end(), other_idx) == visited.end()) {
        visited.push_back(other_idx);
      }
    }
  }
  if (ap_num > 0) {
    const int32_t pin_track = static_cast<int32_t>(scale_sum / ap_num);
    const int32_t guide_lo = is_horizontal ? edge.guide_rect.get_ll_y() : edge.guide_rect.get_ll_x();
    const int32_t guide_hi = is_horizontal ? edge.guide_rect.get_ur_y() : edge.guide_rect.get_ur_x();
    return {std::clamp(pin_track, guide_lo, guide_hi), true};
  }

  const PlanarCoord midpoint = edge.guide_rect.getMidPoint();
  return {is_horizontal ? midpoint.get_y() : midpoint.get_x(), false};
}

int32_t TARouter::getPinTrackTarget(const TANet& ta_net, const TAEdge& edge, bool is_horizontal) const
{
  int64_t scale_sum = 0;
  int32_t ap_num = 0;
  for (int32_t node_idx : {edge.first_node_idx, edge.second_node_idx}) {
    const TANode& ta_node = ta_net.node_list[node_idx];
    if (ta_node.pin_ap_list.empty()) {
      continue;
    }
    for (const PlanarCoord& ap_coord : ta_node.pin_ap_list) {
      scale_sum += is_horizontal ? ap_coord.get_y() : ap_coord.get_x();
      ap_num++;
    }
  }
  if (ap_num == 0) {
    return -1;
  }
  return static_cast<int32_t>(scale_sum / ap_num);
}

int32_t TARouter::getPinTerminalTarget(const TANet& ta_net, int32_t node_idx, int32_t other_node_idx, bool is_horizontal) const
{
  const TANode& ta_node = ta_net.node_list[node_idx];
  const TANode& other_node = ta_net.node_list[other_node_idx];
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  int32_t node_layer_idx = ta_node.real_coord.get_layer_idx();
  if (node_layer_idx < 0 || node_layer_idx >= static_cast<int32_t>(routing_layer_list.size())) {
    return 0;
  }
  RoutingLayer& routing_layer = routing_layer_list[node_layer_idx];
  PlanarRect gcell_rect = RTUTIL.getRealRectByGCell(ta_node.grid_coord, RTDM.getDatabase().get_gcell_axis());
  int32_t margin = std::max(1, routing_layer.get_min_width());
  int32_t low = 0;
  int32_t high = 0;
  bool toward_high = false;
  if (is_horizontal) {
    low = gcell_rect.get_ll_x();
    high = gcell_rect.get_ur_x();
    toward_high = other_node.grid_coord.get_x() > ta_node.grid_coord.get_x();
  } else {
    low = gcell_rect.get_ll_y();
    high = gcell_rect.get_ur_y();
    toward_high = other_node.grid_coord.get_y() > ta_node.grid_coord.get_y();
  }
  if (high - low <= 2 * margin) {
    return (low + high) / 2;
  }
  return toward_high ? high - margin : low + margin;
}

void TARouter::updateNodeAndViaCoords(TANet& ta_net) const
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();

  // Pin node is a gcell terminal: keep it on the selected track, just inside
  // the gcell boundary facing its neighbor. DR connects the AP to this point.
  for (int32_t node_idx = 0; node_idx < static_cast<int32_t>(ta_net.node_list.size()); node_idx++) {
    TANode& ta_node = ta_net.node_list[node_idx];
    if (ta_node.pin_ap_list.empty()) {
      continue;
    }
    int32_t node_layer_idx = ta_node.real_coord.get_layer_idx();
    for (int32_t edge_idx : ta_node.edge_idx_list) {
      const TAEdge& edge = ta_net.edge_list[edge_idx];
      if (edge.is_via) {
        continue;
      }
      int32_t other_node_idx = (edge.first_node_idx == node_idx) ? edge.second_node_idx : edge.first_node_idx;
      Direction direction = getEdgeDirection(ta_net, edge);
      if (direction == Direction::kHorizontal) {
        ta_node.real_coord = LayerCoord(getPinTerminalTarget(ta_net, node_idx, other_node_idx, true), edge.track_coord, node_layer_idx);
        break;
      }
      if (direction == Direction::kVertical) {
        ta_node.real_coord = LayerCoord(edge.track_coord, getPinTerminalTarget(ta_net, node_idx, other_node_idx, false), node_layer_idx);
        break;
      }
    }
  }

  // Non-pin node coordinate comes from its incident H/V tracks. The along-track
  // coordinate stays at the gcell center, which is also the GR segment endpoint.
  for (int32_t node_idx = 0; node_idx < static_cast<int32_t>(ta_net.node_list.size()); node_idx++) {
    TANode& ta_node = ta_net.node_list[node_idx];
    if (!ta_node.pin_ap_list.empty()) {
      continue;
    }
    int32_t h_track = -1;
    int32_t v_track = -1;
    for (int32_t edge_idx : ta_node.edge_idx_list) {
      const TAEdge& edge = ta_net.edge_list[edge_idx];
      if (edge.is_via) {
        continue;
      }
      Direction direction = getEdgeDirection(ta_net, edge);
      if (direction == Direction::kHorizontal) {
        h_track = edge.track_coord;
      } else if (direction == Direction::kVertical) {
        v_track = edge.track_coord;
      }
    }
    if (h_track == -1 && v_track == -1) {
      continue;
    }
    PlanarRect gcell_rect = RTUTIL.getRealRectByGCell(ta_node.grid_coord, gcell_axis);
    int32_t x = (v_track != -1) ? v_track : gcell_rect.getMidPoint().get_x();
    int32_t y = (h_track != -1) ? h_track : gcell_rect.getMidPoint().get_y();
    ta_node.real_coord = LayerCoord(x, y, ta_node.real_coord.get_layer_idx());
  }

  // Resolve one planar point per via stack, not per via edge. A via stack may
  // contain several adjacent-layer edges; resolving them independently lets a
  // lower edge overwrite the coordinate chosen by an upper edge.
  std::vector<bool> via_edge_visited(ta_net.edge_list.size(), false);
  for (int32_t start_edge_idx = 0; start_edge_idx < static_cast<int32_t>(ta_net.edge_list.size()); start_edge_idx++) {
    if (via_edge_visited[start_edge_idx] || !ta_net.edge_list[start_edge_idx].is_via) {
      continue;
    }
    const auto stack_node_idx_list = collectViaStackNodes(ta_net, start_edge_idx, via_edge_visited);

    int32_t h_track = -1;
    int32_t v_track = -1;
    for (int32_t node_idx : stack_node_idx_list) {
      for (int32_t edge_idx : ta_net.node_list[node_idx].edge_idx_list) {
        const TAEdge& wire_edge = ta_net.edge_list[edge_idx];
        if (wire_edge.is_via) {
          continue;
        }
        Direction direction = getEdgeDirection(ta_net, wire_edge);
        if (direction == Direction::kHorizontal) {
          if (h_track == -1) {
            h_track = wire_edge.track_coord;
          }
        } else if (direction == Direction::kVertical) {
          if (v_track == -1) {
            v_track = wire_edge.track_coord;
          }
        }
      }
    }

    PlanarRect gcell_rect = RTUTIL.getRealRectByGCell(ta_net.node_list[stack_node_idx_list.front()].grid_coord, gcell_axis);
    const int32_t x = v_track != -1 ? v_track : resolveViaStackFreeCoord(ta_net, stack_node_idx_list, gcell_rect, true);
    const int32_t y = h_track != -1 ? h_track : resolveViaStackFreeCoord(ta_net, stack_node_idx_list, gcell_rect, false);
    for (int32_t node_idx : stack_node_idx_list) {
      TANode& ta_node = ta_net.node_list[node_idx];
      ta_node.real_coord = LayerCoord(x, y, ta_node.real_coord.get_layer_idx());
    }
  }
}

void TARouter::commitNetUsage(const TANet& ta_net, TATrackTable::UsageOrder* order, bool record_wave)
{
  for (const TAEdge& edge : ta_net.edge_list) {
    if (edge.is_via) {
      continue;
    }
    Direction direction = getEdgeDirection(ta_net, edge);
    if (direction != Direction::kHorizontal && direction != Direction::kVertical) {
      continue;
    }
    bool is_horizontal = (direction == Direction::kHorizontal);

    auto [begin_scale, end_scale] = getEdgeScaleRange(ta_net, edge, is_horizontal, false);
    track_table_.addUsage(TATrackTable::Key{edge.layer_idx, edge.track_coord}, begin_scale, end_scale, ta_net.net_idx, order, record_wave);
  }
  for (const TAEdge& edge : ta_net.edge_list) {
    if (!edge.is_via) {
      continue;
    }
    addViaUsage(ta_net, edge, order, record_wave);
  }
}

void TARouter::addViaUsage(const TANet& ta_net, const TAEdge& edge, TATrackTable::UsageOrder* order, bool record_wave)
{
  auto& database = RTDM.getDatabase();
  const auto& via = database.get_layer_via_master_list()[edge.layer_idx].front();
  const auto& point = ta_net.node_list[edge.first_node_idx].real_coord;
  for (const auto* enclosure : {&via.get_below_enclosure(), &via.get_above_enclosure()}) {
    const int32_t layer_idx = enclosure->get_layer_idx();
    const auto& layer = database.get_routing_layer_list()[layer_idx];
    const PlanarRect rect = RTUTIL.getOffsetRect(*enclosure, point.get_planar_coord());
    const bool horizontal = layer.isPreferH();
    const auto& grids = horizontal ? layer.getYTrackGridList() : layer.getXTrackGridList();
    const int32_t begin = horizontal ? rect.get_ll_x() : rect.get_ll_y();
    const int32_t end = horizontal ? rect.get_ur_x() : rect.get_ur_y();
    int32_t lo = horizontal ? rect.get_ll_y() : rect.get_ll_x();
    int32_t hi = horizontal ? rect.get_ur_y() : rect.get_ur_x();
    if (lo > hi)
      std::swap(lo, hi);

    // Include boundary tracks and emit shared grid coordinates only once.
    const auto emit = [&](int32_t track) { track_table_.addUsage({layer_idx, track}, begin, end, ta_net.net_idx, order, record_wave); };
    const auto first_line = [&](const ScaleGrid& grid, int64_t from) {
      const int64_t start = grid.get_start_line(), step = grid.get_step_length();
      const int64_t lower = std::max(start, from);
      return step == 0 ? start : start + ((lower - start + step - 1) / step) * step;
    };
    const auto last_line = [&](const ScaleGrid& grid) -> int64_t {
      return std::min(hi, grid.get_step_length() == 0 ? grid.get_start_line() : grid.get_end_line());
    };
    if (grids.size() == 1) {
      const auto& grid = grids.front();
      const int64_t first = first_line(grid, lo), last = last_line(grid);
      const int64_t step = grid.get_step_length();
      if (step == 0) {
        if (lo <= first && first <= last)
          emit(static_cast<int32_t>(first));
      } else {
        for (int64_t track = first; track <= last; track += step)
          emit(static_cast<int32_t>(track));
      }
    } else {
      for (int64_t from = lo; from <= hi;) {
        int64_t next = int64_t{hi} + 1;
        for (const auto& grid : grids) {
          const int64_t first = first_line(grid, from);
          if (from <= first && first <= last_line(grid))
            next = std::min(next, first);
        }
        if (next > hi)
          break;
        emit(static_cast<int32_t>(next));
        from = next + 1;
      }
    }
  }
}

void TARouter::rerouteOverflowNets()
{
  constexpr int32_t kMaxIteration = 5;
  const double history_penalty = only_pitch_ > 0 ? std::max(50.0, 1.5 * static_cast<double>(only_pitch_)) : 50.0;
  for (int32_t iteration = 0; iteration < kMaxIteration; iteration++) {
    std::set<int32_t> overflow_net_set = track_table_.scanLocalOverflow(history_penalty);
    if (overflow_net_set.empty()) {
      RTLOG.info(Loc::current(), "No track overflow after TA iteration ", iteration);
      break;
    }
    if (iteration > 0)
      for (auto& net : ta_net_list_)
        if (net.straight_runs && !overflow_net_set.contains(net.net_idx))
          net.straight_runs.reset();
    RTLOG.info(Loc::current(), "TA reroute iteration ", iteration, ": ", overflow_net_set.size(), " overflow nets");
    assignTracksForNets(&overflow_net_set);
  }
  for (auto& net : ta_net_list_)
    net.straight_runs.reset();
}

Direction TARouter::getEdgeDirection(const TANet& ta_net, const TAEdge& edge) const
{
  const TANode& first_node = ta_net.node_list[edge.first_node_idx];
  const TANode& second_node = ta_net.node_list[edge.second_node_idx];
  return RTUTIL.getDirection(first_node.grid_coord, second_node.grid_coord);
}

std::pair<int32_t, int32_t> TARouter::getEdgeScaleRange(const TANet& ta_net, const TAEdge& edge, bool is_horizontal, bool use_pin_terminal) const
{
  const TANode& first_node = ta_net.node_list[edge.first_node_idx];
  const TANode& second_node = ta_net.node_list[edge.second_node_idx];
  int32_t first_scale = is_horizontal ? first_node.real_coord.get_x() : first_node.real_coord.get_y();
  int32_t second_scale = is_horizontal ? second_node.real_coord.get_x() : second_node.real_coord.get_y();
  if (use_pin_terminal) {
    const auto needs_terminal_target = [&](const TANode& node) {
      // A pin on a via stack already has an anchor, even when it also hosts the wire.
      return !node.pin_ap_list.empty()
             && std::ranges::none_of(node.edge_idx_list, [&](int32_t ei) { return ta_net.edge_list[ei].is_via; });
    };
    if (needs_terminal_target(first_node)) {
      first_scale = getPinTerminalTarget(ta_net, edge.first_node_idx, edge.second_node_idx, is_horizontal);
    }
    if (needs_terminal_target(second_node)) {
      second_scale = getPinTerminalTarget(ta_net, edge.second_node_idx, edge.first_node_idx, is_horizontal);
    }
  }
  auto [begin_scale, end_scale] = std::minmax(first_scale, second_scale);
  return {begin_scale, end_scale};
}

void TARouter::outputNets(RoutingSearchWorkers& workers) const
{
  auto& database = RTDM.getDatabase();
  std::vector<std::vector<Segment<LayerCoord>>> segments(database.get_net_list().size());
  constexpr size_t kBlockSize = 256;
  runDynamicWorkers(workers, (ta_net_list_.size() + kBlockSize - 1) / kBlockSize, [&](size_t block) {
    const size_t end = std::min(ta_net_list_.size(), (block + 1) * kBlockSize);
    for (size_t pos = block * kBlockSize; pos < end; ++pos) {
      const auto& net = ta_net_list_[pos];
      segments[net.net_idx] = outputNet(net);
    }
  });

  auto& detailed = database.get_net_detailed_result_map();
  auto hint = detailed.begin();
  for (size_t net = 0; net < segments.size(); ++net) {
    if (segments[net].empty())
      continue;
    const auto net_idx = static_cast<int32_t>(net);
    while (hint != detailed.end() && hint->first < net_idx)
      ++hint;
    if (hint != detailed.end() && hint->first == net_idx) {
      hint->second = std::move(segments[net]);
    } else {
      detailed.emplace_hint(hint, net_idx, std::move(segments[net]));
    }
  }
}

std::vector<Segment<LayerCoord>> TARouter::outputNet(const TANet& ta_net) const
{
  std::vector<Segment<LayerCoord>> segment_list;
  int32_t wire_edge_num = 0;
  int32_t via_edge_num = 0;
  int32_t skipped_wire_num = 0;
  int32_t invalid_direction_num = 0;

  for (const TAEdge& edge : ta_net.edge_list) {
    if (edge.is_via) {
      via_edge_num++;
      continue;
    }

    wire_edge_num++;
    const TANode& first_node = ta_net.node_list[edge.first_node_idx];
    const TANode& second_node = ta_net.node_list[edge.second_node_idx];
    LayerCoord first_coord = first_node.real_coord;
    LayerCoord second_coord = second_node.real_coord;
    Direction direction = getEdgeDirection(ta_net, edge);
    if (direction != Direction::kHorizontal && direction != Direction::kVertical) {
      invalid_direction_num++;
      continue;
    }
    bool is_horizontal = (direction == Direction::kHorizontal);
    int32_t layer_idx = edge.layer_idx;

    LayerCoord main_first;
    LayerCoord main_second;
    if (is_horizontal) {
      main_first = LayerCoord(first_coord.get_x(), edge.track_coord, layer_idx);
      main_second = LayerCoord(second_coord.get_x(), edge.track_coord, layer_idx);
    } else {
      main_first = LayerCoord(edge.track_coord, first_coord.get_y(), layer_idx);
      main_second = LayerCoord(edge.track_coord, second_coord.get_y(), layer_idx);
    }
    size_t segment_num = segment_list.size();
    addWireSegment(segment_list, main_first, main_second);
    if (segment_list.size() == segment_num) {
      skipped_wire_num++;
    }
  }

  if (segment_list.empty()) {
    RTLOG.error(Loc::current(), "TA net ", ta_net.origin_net->get_net_name(), " produced no wire segment: edges=",
                ta_net.edge_list.size(), ", wire_edges=", wire_edge_num, ", via_edges=", via_edge_num,
                ", skipped_wire=", skipped_wire_num, ", invalid_direction=", invalid_direction_num, ".");
  }
  return segment_list;
}

void TARouter::updateSummary(RoutingSearchWorkers& workers) const
{
  int32_t micron_dbu = RTDM.getDatabase().get_micron_dbu();
  Summary& summary = RTDM.getDatabase().get_summary();

  std::map<int32_t, double>& routing_wire_length_map = summary.ta_summary.routing_wire_length_map;
  double& total_wire_length = summary.ta_summary.total_wire_length;
  std::map<int32_t, int32_t>& cut_via_num_map = summary.ta_summary.cut_via_num_map;
  int32_t& total_via_num = summary.ta_summary.total_via_num;

  routing_wire_length_map.clear();
  total_wire_length = 0;
  cut_via_num_map.clear();
  total_via_num = 0;

  const auto& detailed = RTDM.getDatabase().get_net_detailed_result_map();
  constexpr size_t kChunkSize = 4096;
  struct WireLengths
  {
    std::vector<double> all;
    std::map<int32_t, std::vector<double>> by_layer;
  };
  using Iterator = decltype(detailed.begin());
  std::vector<std::pair<Iterator, Iterator>> ranges;
  std::vector<WireLengths> wire_chunks(2 * workers.size());
  ranges.reserve(wire_chunks.size());
  for (auto iter = detailed.begin(); iter != detailed.end();) {
    ranges.clear();
    while (iter != detailed.end() && ranges.size() < wire_chunks.size()) {
      const auto first = iter;
      for (size_t i = 0; i < kChunkSize && iter != detailed.end(); ++i)
        ++iter;
      ranges.emplace_back(first, iter);
    }
    runDynamicWorkers(workers, ranges.size(), [&](size_t chunk) {
      auto& lengths = wire_chunks[chunk];
      lengths.all.clear();
      for (auto& [layer, values] : lengths.by_layer)
        values.clear();
      const auto [first, last] = ranges[chunk];
      for (auto net = first; net != last; ++net)
        for (const auto& segment : net->second) {
          const auto& coord = segment.get_first();
          const double length = RTUTIL.getManhattanDistance(coord, segment.get_second()) / 1.0 / micron_dbu;
          lengths.all.push_back(length);
          lengths.by_layer[coord.get_layer_idx()].push_back(length);
        }
    });
    // Replay segment additions in traversal order for the total and each layer.
    struct Reduction
    {
      double* sum;
      std::vector<std::span<const double>> chunks;
    };
    std::vector<Reduction> reductions{{&total_wire_length, {}}};
    std::map<int32_t, size_t> reduction_by_layer;
    for (size_t chunk = 0; chunk < ranges.size(); ++chunk) {
      const auto& lengths = wire_chunks[chunk];
      reductions.front().chunks.emplace_back(lengths.all);
      for (const auto& [layer, values] : lengths.by_layer) {
        if (values.empty())
          continue;
        const auto [pos, added] = reduction_by_layer.try_emplace(layer, reductions.size());
        if (added)
          reductions.push_back({&routing_wire_length_map[layer], {}});
        reductions[pos->second].chunks.emplace_back(values);
      }
    }
    runDynamicWorkers(workers, reductions.size(), [&](size_t job) {
      const auto& [sum, chunks] = reductions[job];
      double length_sum = *sum;
      for (const auto& chunk : chunks)
        for (double length : chunk)
          length_sum += length;
      *sum = length_sum;
    });
  }

  // TA output is wire-only. Count the planned unit vias from TA edges for reference.
  const auto& layer_via_master_list = RTDM.getDatabase().get_layer_via_master_list();
  std::vector<std::map<int32_t, int32_t>> via_chunks((ta_net_list_.size() + kChunkSize - 1) / kChunkSize);
  runDynamicWorkers(workers, via_chunks.size(), [&](size_t chunk) {
    auto& counts = via_chunks[chunk];
    const size_t end = std::min(ta_net_list_.size(), (chunk + 1) * kChunkSize);
    for (size_t pos = chunk * kChunkSize; pos < end; ++pos) {
      const auto& ta_net = ta_net_list_[pos];
      for (const TAEdge& edge : ta_net.edge_list) {
        if (!edge.is_via)
          continue;
        const int32_t below_layer_idx = edge.layer_idx;
        if (below_layer_idx < 0 || below_layer_idx >= static_cast<int32_t>(layer_via_master_list.size())
            || layer_via_master_list[below_layer_idx].empty()) {
          RTLOG.error(Loc::current(), "TA via edge has an invalid below layer! net_idx: ", ta_net.net_idx,
                      ", below_layer_idx: ", below_layer_idx, ".");
        }
        ++counts[layer_via_master_list[below_layer_idx].front().get_cut_layer_idx()];
      }
    }
  });
  for (const auto& counts : via_chunks)
    for (const auto& [layer, count] : counts) {
      cut_via_num_map[layer] += count;
      total_via_num += count;
    }
}

void TARouter::printSummary()
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  std::vector<CutLayer>& cut_layer_list = RTDM.getDatabase().get_cut_layer_list();
  Summary& summary = RTDM.getDatabase().get_summary();

  std::map<int32_t, double>& routing_wire_length_map = summary.ta_summary.routing_wire_length_map;
  double total_wire_length = summary.ta_summary.total_wire_length;
  std::map<int32_t, int32_t>& cut_via_num_map = summary.ta_summary.cut_via_num_map;
  int32_t total_via_num = summary.ta_summary.total_via_num;

  fort::char_table wire_length_table;
  wire_length_table.set_cell_text_align(fort::text_align::right);
  wire_length_table << fort::header << "routing"
                    << "wire_length"
                    << "prop" << fort::endr;
  for (RoutingLayer& routing_layer : routing_layer_list) {
    wire_length_table << routing_layer.get_layer_name() << routing_wire_length_map[routing_layer.get_layer_idx()]
                      << RTUTIL.getPercentage(routing_wire_length_map[routing_layer.get_layer_idx()], total_wire_length) << fort::endr;
  }
  wire_length_table << fort::header << "Total" << total_wire_length << RTUTIL.getPercentage(total_wire_length, total_wire_length) << fort::endr;

  fort::char_table via_num_table;
  via_num_table.set_cell_text_align(fort::text_align::right);
  via_num_table << fort::header << "cut"
                << "#via(ref)"
                << "prop" << fort::endr;
  for (CutLayer& cut_layer : cut_layer_list) {
    via_num_table << cut_layer.get_layer_name() << cut_via_num_map[cut_layer.get_layer_idx()]
                  << RTUTIL.getPercentage(cut_via_num_map[cut_layer.get_layer_idx()], total_via_num) << fort::endr;
  }
  via_num_table << fort::header << "Total" << total_via_num << RTUTIL.getPercentage(total_via_num, total_via_num) << fort::endr;

  RTUTIL.printTableList({wire_length_table, via_num_table});
}

void TARouter::addWireSegment(std::vector<Segment<LayerCoord>>& segment_list, const LayerCoord& first_coord, const LayerCoord& second_coord) const
{
  if (first_coord == second_coord) {
    return;
  }
  if (first_coord.get_layer_idx() != second_coord.get_layer_idx()) {
    return;
  }
  if (RTUTIL.getDirection(first_coord.get_planar_coord(), second_coord.get_planar_coord()) == Direction::kOblique) {
    return;
  }
  segment_list.emplace_back(first_coord, second_coord);
}

}  // namespace irt
