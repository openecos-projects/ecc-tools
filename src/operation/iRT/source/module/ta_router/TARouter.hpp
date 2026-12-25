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
#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

#include "LayerCoord.hpp"
#include "Net.hpp"
#include "PlanarRect.hpp"
#include "RTHeader.hpp"
#include "Segment.hpp"
#include "TATrackTable.hpp"

namespace irt {

#define RTTR (irt::TARouter::getInst())

class RoutingLayer;

class TARouter
{
 public:
  static void initInst();
  static TARouter& getInst();
  static void destroyInst();
  // function
  void route();

 private:
  friend class TARefiner;
  friend struct TARouterTestAccess;
  struct TANode
  {
    PlanarCoord grid_coord;
    LayerCoord real_coord;                 // gcell center or via position or boundary coord
    std::vector<PlanarCoord> pin_ap_list;  // non-empty when this node hosts pin access points
    std::vector<int32_t> edge_idx_list;
  };

  struct TAEdge
  {
    int32_t first_node_idx = -1;
    int32_t second_node_idx = -1;
    int32_t layer_idx = -1;
    PlanarRect guide_rect;
    int32_t track_coord = 0;
    bool is_via = false;
  };

  struct EdgeTrackContext
  {
    int32_t edge_idx = -1;
    bool is_horizontal = false;
    int32_t desired_coord = 0;
    std::vector<std::tuple<int32_t, PlanarRect, PlanarRect>> fixed_rect_list;
  };

  struct StraightRun
  {
    std::vector<EdgeTrackContext> edges;
    std::vector<int32_t> candidate_track_list;
  };

  struct TrackReadSpan
  {
    int32_t layer_idx;
    uint32_t run_idx;
    int32_t begin_scale;
    int32_t end_scale;
  };

  struct TANet
  {
    Net* origin_net = nullptr;
    int32_t net_idx = -1;
    std::vector<TANode> node_list;
    std::vector<TAEdge> edge_list;
    std::optional<std::vector<StraightRun>> straight_runs;
  };

  struct DesiredTrack
  {
    int32_t coord = 0;
    bool from_pin = false;
  };

  // (gcell_x, gcell_y, layer) -> node_idx
  using NodeMap = std::map<std::tuple<int32_t, int32_t, int32_t>, int32_t>;

  // self
  static TARouter* ta_router_instance_;

  TARouter() = default;
  TARouter(const TARouter& other) = delete;
  TARouter(TARouter&& other) = delete;
  ~TARouter() = default;
  TARouter& operator=(const TARouter& other) = delete;
  TARouter& operator=(TARouter&& other) = delete;

  // model
  void initTANetList();
  TANet buildTANet(Net& net, const std::vector<Segment<LayerCoord>>& segments);
  void buildTANetFromSegments(TANet& ta_net, const std::vector<Segment<LayerCoord>>& segment_list, NodeMap& node_map);
  int32_t getOrCreateNode(TANet& ta_net, NodeMap& node_map, int32_t x, int32_t y, int32_t layer_idx);
  void addEdge(TANet& ta_net, int32_t first_node_idx, int32_t second_node_idx, int32_t layer_idx, const PlanarRect& guide_rect, bool is_via);
  void attachPins(TANet& ta_net, NodeMap& node_map);
  std::vector<int32_t> collectViaStackNodes(const TANet& ta_net, int32_t start_edge_idx, std::vector<bool>& via_edge_visited) const;
  std::vector<int32_t> getViaStackTracks(const TANet& net, const std::vector<int32_t>& nodes, bool is_x, int32_t lo, int32_t hi) const;
  int32_t resolveViaStackFreeCoord(const TANet& ta_net, const std::vector<int32_t>& stack_node_idx_list, const PlanarRect& gcell_rect,
                                   bool is_x) const;
  void updateNodeAndViaCoords(TANet& ta_net) const;
  int32_t getPinTerminalTarget(const TANet& ta_net, int32_t node_idx, int32_t other_node_idx, bool is_horizontal) const;
  int32_t getPinTrackTarget(const TANet& ta_net, const TAEdge& edge, bool is_horizontal) const;
  DesiredTrack getDesiredTrackInfo(const TANet& ta_net, const TAEdge& edge, bool is_horizontal) const;
  int32_t getDesiredTrack(const TANet& ta_net, const TAEdge& edge, bool is_horizontal) const;
  // assign
  void assignTracksForNets(const std::set<int32_t>* overflow_nets = nullptr);
  void prepareStraightRuns(TANet& ta_net) const;
  void assignTracks(TANet& ta_net, std::vector<TrackReadSpan>* read_spans = nullptr) const;
  void assignWireTrack(TANet& ta_net, const StraightRun& run, uint32_t run_idx = 0, std::vector<TrackReadSpan>* read_spans = nullptr) const;
  StraightRun buildStraightRun(const TANet& ta_net, const std::vector<int32_t>& run_edge_idx_list) const;
  std::vector<std::vector<int32_t>> buildStraightRunList(const TANet& ta_net) const;
  void commitNetUsage(const TANet& ta_net, TATrackTable::UsageOrder* order = nullptr, bool record_wave = false);
  void addViaUsage(const TANet& ta_net, const TAEdge& edge, TATrackTable::UsageOrder* order, bool record_wave = false);
  void rerouteOverflowNets();
  Direction getEdgeDirection(const TANet& ta_net, const TAEdge& edge) const;
  std::pair<int32_t, int32_t> getEdgeScaleRange(const TANet& ta_net, const TAEdge& edge, bool is_horizontal, bool use_pin_terminal) const;
  // output
  void outputNets(RoutingSearchWorkers& workers) const;
  std::vector<Segment<LayerCoord>> outputNet(const TANet& ta_net) const;
  void updateSummary(RoutingSearchWorkers& workers) const;
  void printSummary();
  void addWireSegment(std::vector<Segment<LayerCoord>>& segment_list, const LayerCoord& first_coord, const LayerCoord& second_coord) const;

  // resource
  TATrackTable track_table_;
  int32_t only_pitch_ = 0;
  std::vector<TANet> ta_net_list_;
};

}  // namespace irt
