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
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "EXTLayerRect.hpp"
#include "GRCost.hpp"
#include "GRGridGraph.hpp"
#include "GRMaze.hpp"
#include "GRNet.hpp"
#include "GRParams.hpp"
#include "GRSupplyTrial.hpp"
#include "GRTreeBuilder.hpp"
#include "LayerRect.hpp"
#include "json.hpp"

namespace irt {

class GRCommittedUsage;

#define RTGR (irt::GlobalRouter::getInst())

class GlobalRouter
{
 public:
  static void initInst();
  static bool hasInst() { return gr_instance_ != nullptr; }
  static GlobalRouter& getInst();
  static void destroyInst();
  bool route(const std::filesystem::path& checkpoint_dir = {}, bool resume_refinement = false, bool stop_after_basegr = false, bool fast_probe = false);
  bool routeWithPreservedGuides(const std::unordered_map<std::string, GRTree>& preserved_trees);
  nlohmann::json regionOverflow(const std::array<int32_t, 4>& bbox) const;
  void exportOverflowMaps(const std::filesystem::path& output_dir) const;

  // Incremental ECO accessors & single-net reroute hooks (used by iECO/irt_inc)
  const GRGridGraph& gridGraph() const { return grid_graph_; }
  GRGridGraph& gridGraph() { return grid_graph_; }
  const GRParams& params() const { return params_; }
  GRParams& params() { return params_; }
  const std::vector<GRNet>& netList() const { return net_list_; }
  std::vector<GRNet>& netList() { return net_list_; }
  bool incrementalRerouteNet(GRNet& net);
  void incrementalRerouteNets(const std::vector<size_t>& gr_indices);
  void uploadGRResultPublic();

 private:
  friend class RTInterface;
  friend struct GlobalRouterTestAccess;
  static GlobalRouter* gr_instance_;

  GlobalRouter() = default;
  GlobalRouter(const GlobalRouter& other) = delete;
  GlobalRouter(GlobalRouter&& other) = delete;
  ~GlobalRouter() = default;
  GlobalRouter& operator=(const GlobalRouter& other) = delete;
  GlobalRouter& operator=(GlobalRouter&& other) = delete;

  // model
  void initGridGraph();
  void analyzeSupply();
  EXTLayerRect getSearchRect(const LayerCoord& first_coord, const LayerCoord& second_coord);
  std::vector<LayerRect> getCrossingWireList(const EXTLayerRect& search_rect);
  void initNetList();

  // route
  void trialRouteReserveSupply();
  void applyUniformReserve();
  void clearTrialRoute();
  void refreshNetExemptEdgeSet();
  void patternRoute(const std::string& stage);
  void detourRoute();
  std::vector<double> getNetOverflowList() const;
  std::vector<size_t> getOverflowNetIndexList() const;
  void mazeRouteFailedNets();
  void mazeRerouteOverflowNets();
  double getTotalRoutingCost() const;
  struct MazeCandidate
  {
    GRTree tree;
    std::optional<GRTree> reweighted;
    bool built = false;
  };
  bool routeNetByMaze(GRNet& net);
  MazeCandidate buildMazeCandidate(const GRNet& net, const GRParams& params, GRMazeWorkspace& workspace, const GRSearchBounds* bounds = nullptr) const;
  void finishMazeCandidate(const GRNet& net, const GRParams& params, MazeCandidate& candidate, GRDemandOverride* demand, GRReadRecorder* recorder,
                           GRCommittedUsage& usage);
  size_t routeMazeCandidates(const std::vector<size_t>& indices, const GRParams& search_params, bool cleanup, double accept_length_ratio,
                             const std::string& label, int32_t bounds_margin = 0);
  void fallbackRoute();
  void cleanupDetourNets();

  // output
  void captureReplay(std::string_view phase, nlohmann::json metrics = nullptr) const;
  void uploadGRResult();
  void reportDetourStat(const std::string& stage);
  void reportSupplyReserve(const std::string& stage) const;
  bool reportAndCheckRoutingOverflow() const;
  bool isLayerInRange(int32_t layer_idx) const;
  void debugPlot(const std::string& flag) const;
  void debugExport(const std::string& flag) const;

  GRParams params_;
  GRGridGraph grid_graph_;
  GRSupplyTrial supply_trial_;
  std::vector<GRNet> net_list_;
  GRMazeCostContext maze_cost_context_;
  GRMazeWorkspace maze_workspace_;
  std::vector<size_t> pattern_failed_net_idx_list_;
  std::vector<size_t> unrouted_net_idx_list_;
  std::vector<std::pair<size_t, GRTree>> trial_ghost_tree_list_;
};

}  // namespace irt
