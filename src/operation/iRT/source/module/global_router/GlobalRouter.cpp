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
#include "GlobalRouter.hpp"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <exception>
#include <map>
#include <set>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "DataManager.hpp"
#include "DetourStat.hpp"
#include "GDSPlotter.hpp"
#include "GRCost.hpp"
#include "GRSnapshotWriter.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "Net.hpp"
#include "RTInterface.hpp"
#include "ReplayCapture.h"
#include "RoutingLayer.hpp"
#include "Segment.hpp"
#include "Utility.hpp"
#include "refinement/GRRefinement.hpp"

namespace irt {

namespace {

int routingThreadCount()
{
  return std::max(1, RTDM.getConfig().thread_number);
}

bool isEmpty(const GRTree& tree)
{
  return tree.wire_list.empty() && tree.via_list.empty();
}

void updateRerouteUsage(GRGridGraph& grid, const GRNet& net, const GRParams& params, const GRTree& tree, GRDemandOverride* demand, GRReadRecorder* recorder,
                        bool commit)
{
  if (commit) {
    if (demand) {
      demand->applyCommit(grid, net, params, tree, recorder);
    } else {
      net.commitUsage(grid, params, tree);
    }
  } else if (demand) {
    demand->applyRipup(grid, net, params, tree, recorder);
  } else {
    net.ripupUsage(grid, params, tree);
  }
}

class EdgeEpoch
{
 public:
  explicit EdgeEpoch(const GRGridGraph& grid) : epochs_(grDemandEdgeCount(grid)) {}

  void next(size_t evaluated)
  {
    ++waves_;
    evaluated_ += evaluated;
    if (++epoch_ == 0) {
      std::fill(epochs_.begin(), epochs_.end(), 0);
      epoch_ = 1;
    }
  }

  bool conflictsNoStat(const std::vector<uint32_t>& edges) const
  {
    return std::any_of(edges.begin(), edges.end(), [&](uint32_t edge) { return epochs_[edge] == epoch_; });
  }

  bool conflicts(const std::vector<uint32_t>& edges)
  {
    const bool conflict = conflictsNoStat(edges);
    clean_ += !conflict;
    return conflict;
  }

  void recordRetry() { ++retries_; }

  void recordCarry(bool valid)
  {
    carried_ += valid;
    invalidated_ += !valid;
  }

  void publish(GRGridGraph& grid, const GRDemandOverride& demand, GRBasePlanarPrices* prices = nullptr) { demand.publish(grid, epochs_, epoch_, prices); }

  void commit(GRGridGraph& grid, const GRNet& net, const GRParams& params, const GRTree& tree) { net.commitUsage(grid, params, tree, epochs_, epoch_); }

  void markUsage(const GRGridGraph& grid, const GRNet& net, const GRTree& tree) { net.markUsageEpochs(grid, tree, epochs_, epoch_); }

  // Track rounding and clamping when live demand falls outside the exact update lattice.
  void updateTrialUsage(GRGridGraph& grid, const GRNet& net, const GRParams& params, const GRTree& tree, double sign)
  {
    auto update = [&](const GRWireEdgeId& id, double delta, const char* type) {
      auto& demand = grid.getWireEdge(id).routing_demand;
      const double next = GRGridGraph::updatedDemand(demand, delta, type);
      if (std::bit_cast<uint64_t>(next - delta) != std::bit_cast<uint64_t>(demand)) {
        epochs_[grDemandEdgeIndex(grid, id)] = epoch_;
      }
      demand = next;
    };
    net.visitUsage(
        grid, tree, [&](const auto& edge) { update(edge, sign, "wire edge"); },
        [&](const auto& edge) { update(edge, sign * params.via_demand, "via projection"); });
  }

  void report(const std::string& label) const
  {
    if (waves_ != 0) {
      RTLOG.info(Loc::current(), label, " speculation: ", waves_, " waves, ", evaluated_, " evaluations, ", clean_, " clean commits, ", retries_,
                 " serial retries, ", carried_, " carried, ", invalidated_, " invalidated");
    }
  }

 private:
  uint16_t epoch_ = 0;
  std::vector<uint16_t> epochs_;
  size_t waves_ = 0;
  size_t evaluated_ = 0;
  size_t clean_ = 0;
  size_t retries_ = 0;
  size_t carried_ = 0;
  size_t invalidated_ = 0;
};

struct SpeculativeSlot
{
  bool valid = false;
  std::vector<uint32_t> read_edges;
};

struct RoutingWindow
{
  size_t max, min, initial;
};

RoutingWindow mazeRoutingWindow(size_t threads)
{
  return {2 * threads, 1, std::min<size_t>(threads, 8)};
}

GRReadRecorder& workerReadRecorder()
{
  thread_local GRReadRecorder recorder;
  return recorder;
}

template <class Work, class Evaluate, class Commit, class Retry, class Estimate = std::nullptr_t>
void runSpeculativeRouting(const GRGridGraph& grid, size_t total, size_t num_threads, RoutingWindow window, const std::string& label, Evaluate evaluate,
                           Commit commit, Retry retry, bool pattern_retry_budget = false, Estimate estimate = nullptr)
{
  if (num_threads <= 1 || total <= 1) {
    Work job;
    for (size_t i = 0; i < total; ++i) {
      evaluate(i, job, nullptr);
      commit(i, job, nullptr);
    }
    return;
  }

  std::vector<Work> jobs(std::min(std::max(window.max, 4 * num_threads), total));
  EdgeEpoch writes(grid);
  std::vector<size_t> to_eval;
  to_eval.reserve(jobs.size());
  size_t pos = 0;
  size_t head = 0;
  size_t carried_over = 0;
  size_t width = window.initial;
  auto slotAt = [&](size_t k) -> Work& {
    const size_t index = head + k;
    return jobs[index < jobs.size() ? index : index - jobs.size()];
  };
  while (pos < total) {
    const size_t active = std::min(total - pos, width);
    const size_t extent = std::max(carried_over, active);
    to_eval.clear();
    for (size_t k = 0; k < active; ++k) {
      if (k >= carried_over || !slotAt(k).valid)
        to_eval.push_back(k);
    }
    if constexpr (!std::is_same_v<Estimate, std::nullptr_t>) {
      std::sort(to_eval.begin(), to_eval.end(), [&](size_t a, size_t b) { return estimate(pos + a) > estimate(pos + b); });
    }
    auto evaluateSlot = [&](size_t k) {
      auto& slot = slotAt(k);
      auto& recorder = workerReadRecorder();
      recorder.begin(grid, slot.read_edges);
      evaluate(pos + k, slot, &recorder);
      slot.valid = true;
    };
    if (to_eval.size() == 1) {
      evaluateSlot(to_eval.front());
    } else if (!to_eval.empty()) {
#pragma omp parallel for schedule(dynamic, 1) num_threads(std::min(num_threads, to_eval.size()))
      for (size_t j = 0; j < to_eval.size(); ++j) {
        evaluateSlot(to_eval[j]);
      }
    }

    writes.next(to_eval.size());
    size_t committed = 0;
    size_t serial_retries = 0;
    const size_t retry_budget = pattern_retry_budget ? std::min<size_t>(8, std::max<size_t>(2, active / 16)) : std::clamp(active / 8, size_t{2}, size_t{4});
    for (; committed < active; ++committed) {
      auto& slot = slotAt(committed);
      if (!writes.conflicts(slot.read_edges)) {
        commit(pos + committed, slot, &writes);
      } else {
        slot.valid = false;
        if (committed >= num_threads || serial_retries >= retry_budget)
          break;
        retry(pos + committed, slot, writes);
        ++serial_retries;
        writes.recordRetry();
      }
      slot.valid = false;
    }
    assert(committed > 0);
    if (committed == active) {
      width = std::min(window.max, width * 2);
    } else if (committed == 1) {
      width = width <= 2 ? window.min : std::max(window.min, width / 2);
    } else {
      const size_t target = std::clamp(committed * 2, window.min, window.max);
      width = std::clamp((width + target) / 2, window.min, window.max);
    }

    const size_t next_carried = extent - committed;
    // Carried results need validation only against writes from the current wave.
    for (size_t k = committed; k < committed + next_carried; ++k) {
      auto& slot = slotAt(k);
      slot.valid = slot.valid && !writes.conflictsNoStat(slot.read_edges);
      writes.recordCarry(slot.valid);
    }
    carried_over = next_carried;
    head += committed;
    if (head >= jobs.size()) {
      head -= jobs.size();
    }
    pos += committed;
  }
  writes.report(label);
}

GRMazeWorkspace& workerMazeWorkspace(const GRGridGraph& grid)
{
  thread_local GRMazeWorkspace workspace;
  workspace.init(grid.getXSize(), grid.getYSize(), false);
  return workspace;
}

struct CleanupCandidate
{
  size_t net_idx = 0;
  bool is_clock = false;
  double detour_ratio = 0.0;
};

struct CmpCleanupCandidate
{
  bool operator()(const CleanupCandidate& first, const CleanupCandidate& second) const
  {
    if (first.is_clock != second.is_clock) {
      return first.is_clock;
    }
    if (first.detour_ratio != second.detour_ratio) {
      return first.detour_ratio > second.detour_ratio;
    }
    return first.net_idx < second.net_idx;
  }
};

void logRouteProgress(const std::string& label, size_t done_num, size_t total_num, size_t& next_percent)
{
  size_t percent = (done_num * 100) / total_num;
  if (percent >= next_percent || done_num == total_num) {
    RTLOG.info(Loc::current(), label, " ", done_num, "/", total_num, "(", percent, "%)");
    next_percent += 10;
  }
}

double getRoutedLength(const GRNet& net, const GridMap<PlanarRect>& gcell_map, int32_t micron_dbu)
{
  double routed_length = 0.0;
  for (const GRWireSegment& wire_segment : net.get_tree().wire_list) {
    if (wire_segment.first.get_layer_idx() != wire_segment.second.get_layer_idx()) {
      continue;
    }
    const PlanarRect& first_rect = gcell_map[wire_segment.first.get_x()][wire_segment.first.get_y()];
    const PlanarRect& second_rect = gcell_map[wire_segment.second.get_x()][wire_segment.second.get_y()];
    routed_length += static_cast<double>(RTUTIL.getManhattanDistance(first_rect.getMidPoint(), second_rect.getMidPoint())) / static_cast<double>(micron_dbu);
  }
  return routed_length;
}

}  // namespace

GlobalRouter* GlobalRouter::gr_instance_ = nullptr;

void GlobalRouter::initInst()
{
  if (gr_instance_ == nullptr) {
    gr_instance_ = new GlobalRouter();
  }
}

GlobalRouter& GlobalRouter::getInst()
{
  if (gr_instance_ == nullptr) {
    RTLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *gr_instance_;
}

void GlobalRouter::destroyInst()
{
  if (gr_instance_ != nullptr) {
    delete gr_instance_;
    gr_instance_ = nullptr;
  }
}

bool GlobalRouter::route(const std::filesystem::path& checkpoint_dir, bool resume_refinement, bool stop_after_basegr, bool fast_probe)
{
  params_.enable_layer_balance = false;
  params_.trial_usage_prior = nullptr;
  params_.trial_prior_remaining_ratio = 0.0;
  supply_trial_.clear();

  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  initGridGraph();

  analyzeSupply();
  initNetList();
  if (!resume_refinement) {
    trialRouteReserveSupply();
  }

  params_.enable_layer_balance = true;
  params_.layer_balance_weight = GRParams::kDefaultLayerBalanceWeight;
  params_.layer_balance_start_util = GRParams::kDefaultLayerBalanceStartUtil;
  params_.layer_balance_full_util = GRParams::kDefaultLayerBalanceFullUtil;
  if (resume_refinement) {
    RTInterface::loadBaseGRCheckpoint(checkpoint_dir, *this);
    grid_graph_.buildStaticConnectivity();
    refreshNetExemptEdgeSet();
    params_.cost_weight = params_.initial_cost_weight;
  } else {
    params_.trial_usage_prior = params_.enable_supply_trial ? &supply_trial_ : nullptr;
    patternRoute("");
    params_.trial_usage_prior = nullptr;
    params_.trial_prior_remaining_ratio = 0.0;
    reportDetourStat("GR pattern");
    if (ecc::replay::enabled()) {
      captureReplay("patternRoute");
    }
    detourRoute();
    reportDetourStat("GR detour");
    mazeRouteFailedNets();
    reportDetourStat("GR maze failed");
    if (!fast_probe) {
      mazeRerouteOverflowNets();
      reportDetourStat("GR maze overflow");
    }
    fallbackRoute();
    reportDetourStat("GR fallback");
    if (!fast_probe) {
      cleanupDetourNets();
      reportDetourStat("GR cleanup");
    }
    if (!checkpoint_dir.empty() && !fast_probe) {
      RTInterface::saveBaseGRCheckpoint(checkpoint_dir, *this);
    }
  }
  if (stop_after_basegr) {
    return true;
  }
  params_.enable_layer_balance = false;
  refineGR(grid_graph_, net_list_, params_, maze_cost_context_, maze_workspace_);
  params_.trial_usage_prior = nullptr;
  supply_trial_.clear();
  // debugPlot("after_route");
  // debugExport("after_route");

  reportAndCheckRoutingOverflow();
  RTDM.getDatabase().get_net_global_result_map().clear();
  uploadGRResult();
  RTDM.rebuildGlobalResultRTree();
  if (ecc::replay::enabled()) {
    captureReplay("global_route_complete");
  }

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
  return true;
}

namespace {

std::optional<GRSearchBounds> grPinSearchBounds(const GRGridGraph& grid, const GRNet& net, int32_t margin)
{
  if (margin <= 0 || net.get_pin_list().empty()) {
    return std::nullopt;
  }
  GRSearchBounds box;
  for (const auto& pin : net.get_pin_list()) {
    box.include(pin.grid_coord.get_x(), pin.grid_coord.get_y());
  }
  GRSearchBounds expanded{
      std::max<int32_t>(0, box.min_x - margin),
      std::min<int32_t>(grid.getXSize() - 1, box.max_x + margin),
      std::max<int32_t>(0, box.min_y - margin),
      std::min<int32_t>(grid.getYSize() - 1, box.max_y + margin)};
  if (expanded.min_x > 0 || expanded.max_x < grid.getXSize() - 1 || expanded.min_y > 0 || expanded.max_y < grid.getYSize() - 1) {
    return expanded;
  }
  return std::nullopt;
}

}  // namespace

bool GlobalRouter::incrementalRerouteNet(GRNet& net)
{
  GRTree old_tree = net.release_tree();
  if (!isEmpty(old_tree)) {
    net.ripupUsage(grid_graph_, params_, old_tree);
  }
  const auto& pins = net.get_pin_list();
  if (pins.size() < 2) {
    return true;
  }

  // 1. Fast pattern route if it yields zero overflow
  GRTree candidate_tree;
  if (buildPatternTree(net, grid_graph_, params_, candidate_tree) && !isEmpty(candidate_tree)
      && net.getOverflow(grid_graph_, candidate_tree) <= GRParams::kEpsilon) {
    net.commitUsage(grid_graph_, params_, candidate_tree);
    net.set_tree(std::move(candidate_tree));
    return true;
  }

  // 2. Real iRT 3D maze route (congestion + history + detour aware).
  // Try bounded search boxes around the pin bbox first to avoid full-chip A* expansion on
  // large grids. On clean/low-overflow grids, fall back wider if a bounded path still
  // overflows so macro-bank detours stay overflow-free; on congested grids, fall back only
  // when disconnected.
  const size_t grid_cells = static_cast<size_t>(grid_graph_.getXSize()) * static_cast<size_t>(grid_graph_.getYSize());
  const bool large_grid = grid_cells > 65536;
  const bool congested_grid = grid_graph_.getTotalOverflow() > 500.0;
  MazeCandidate candidate;
  const int32_t tight_margin = large_grid ? (congested_grid ? 24 : 64) : 32;
  const auto tight_bounds = grPinSearchBounds(grid_graph_, net, tight_margin);
  candidate = buildMazeCandidate(net, params_, maze_workspace_, tight_bounds ? &*tight_bounds : nullptr);
  if (!candidate.built && tight_bounds) {
    const auto wide_bounds = (large_grid && congested_grid) ? grPinSearchBounds(grid_graph_, net, 64) : std::nullopt;
    if (wide_bounds) {
      candidate = buildMazeCandidate(net, params_, maze_workspace_, &*wide_bounds);
    }
    if (!candidate.built) {
      candidate = buildMazeCandidate(net, params_, maze_workspace_, nullptr);
    }
  } else if (candidate.built && tight_bounds && !congested_grid && !isEmpty(candidate.tree)
             && net.getOverflow(grid_graph_, candidate.tree) > GRParams::kEpsilon) {
    const double bounded_ovf = net.getOverflow(grid_graph_, candidate.tree);
    MazeCandidate full_cand = buildMazeCandidate(net, params_, maze_workspace_, nullptr);
    if (full_cand.built && !isEmpty(full_cand.tree)
        && net.getOverflow(grid_graph_, full_cand.tree) + GRParams::kEpsilon < bounded_ovf) {
      candidate = std::move(full_cand);
    }
  }
  if (candidate.built && !isEmpty(candidate.tree)) {
    GRCommittedUsage usage;
    finishMazeCandidate(net, params_, candidate, nullptr, nullptr, usage);
    usage.apply(grid_graph_, params_.via_demand, 1.0);
    net.set_tree(std::move(candidate.tree));
    return true;
  }

  // 3. Fallback: commit pattern tree if built, otherwise direct rectilinear tree
  if (!isEmpty(candidate_tree)) {
    net.commitUsage(grid_graph_, params_, candidate_tree);
    net.set_tree(std::move(candidate_tree));
    return true;
  }
  GRTree direct_tree;
  buildDirectTree(net, grid_graph_, direct_tree);
  net.commitUsage(grid_graph_, params_, direct_tree);
  net.set_tree(std::move(direct_tree));
  return true;
}

void GlobalRouter::incrementalRerouteNets(const std::vector<size_t>& gr_indices)
{
  if (gr_indices.empty()) {
    return;
  }
  const size_t num_threads = routingThreadCount();
  if (gr_indices.size() < 16 || num_threads <= 1) {
    for (size_t idx : gr_indices) {
      if (idx < net_list_.size()) {
        incrementalRerouteNet(net_list_[idx]);
      }
    }
    return;
  }

  // 1. Rip up old trees and fast-commit zero-overflow pattern routes immediately.
  std::vector<size_t> maze_indices;
  maze_indices.reserve(gr_indices.size());
  for (size_t idx : gr_indices) {
    if (idx >= net_list_.size()) {
      continue;
    }
    GRNet& net = net_list_[idx];
    GRTree old_tree = net.release_tree();
    if (!isEmpty(old_tree)) {
      net.ripupUsage(grid_graph_, params_, old_tree);
    }
    if (net.get_pin_list().size() < 2) {
      continue;
    }
    GRTree candidate_tree;
    if (buildPatternTree(net, grid_graph_, params_, candidate_tree) && !isEmpty(candidate_tree)
        && net.getOverflow(grid_graph_, candidate_tree) <= GRParams::kEpsilon) {
      net.commitUsage(grid_graph_, params_, candidate_tree);
      net.set_tree(std::move(candidate_tree));
      continue;
    }
    maze_indices.push_back(idx);
  }
  if (maze_indices.empty()) {
    return;
  }

  // 2. Parallel speculative 3D maze routing with shared planar prices and bounded search boxes.
  struct IncMazeWork : SpeculativeSlot
  {
    MazeCandidate candidate;
    GRDemandOverride demand;
    GRCommittedUsage usage;
  };
  const size_t grid_cells = static_cast<size_t>(grid_graph_.getXSize()) * static_cast<size_t>(grid_graph_.getYSize());
  const bool large_grid = grid_cells > 65536;
  const bool congested_grid = grid_graph_.getTotalOverflow() > 500.0;
  const int32_t tight_margin = large_grid ? (congested_grid ? 24 : 64) : 32;
  GRBasePlanarPrices prices(grid_graph_, params_, num_threads);
  auto netAt = [&](size_t i) -> GRNet& { return net_list_[maze_indices[i]]; };

  auto evaluate = [&](size_t i, IncMazeWork& job, GRReadRecorder* recorder) {
    auto& net = netAt(i);
    auto& workspace = recorder ? workerMazeWorkspace(grid_graph_) : maze_workspace_;
    job.demand.reset();
    GRParams local_params = params_;
    local_params.read_recorder = recorder;
    local_params.demand_override = &job.demand;
    local_params.base_planar_prices = &prices;
    const auto tight_bounds = grPinSearchBounds(grid_graph_, net, tight_margin);
    job.candidate = buildMazeCandidate(net, local_params, workspace, tight_bounds ? &*tight_bounds : nullptr);
    if (!job.candidate.built && tight_bounds) {
      const auto wide_bounds = (large_grid && congested_grid) ? grPinSearchBounds(grid_graph_, net, 64) : std::nullopt;
      if (wide_bounds) {
        job.candidate = buildMazeCandidate(net, local_params, workspace, &*wide_bounds);
      }
      if (!job.candidate.built) {
        job.candidate = buildMazeCandidate(net, local_params, workspace, nullptr);
      }
    } else if (job.candidate.built && tight_bounds && !congested_grid && !isEmpty(job.candidate.tree)) {
      const double bounded_ovf = net.getOverflow(grid_graph_, job.candidate.tree, &job.demand, recorder);
      if (bounded_ovf > GRParams::kEpsilon) {
        MazeCandidate full_cand = buildMazeCandidate(net, local_params, workspace, nullptr);
        if (full_cand.built && !isEmpty(full_cand.tree)
            && net.getOverflow(grid_graph_, full_cand.tree, &job.demand, recorder) + GRParams::kEpsilon < bounded_ovf) {
          job.candidate = std::move(full_cand);
        }
      }
    }
    if (job.candidate.built && !isEmpty(job.candidate.tree)) {
      finishMazeCandidate(net, local_params, job.candidate, &job.demand, recorder, job.usage);
      job.demand.applyUsage(grid_graph_, job.usage, params_.via_demand, 1.0, recorder);
    }
    workspace.trimPages();
  };

  auto commit = [&](size_t i, IncMazeWork& job, EdgeEpoch* writes) {
    auto& net = netAt(i);
    if (job.candidate.built && !isEmpty(job.candidate.tree)) {
      if (writes) {
        writes->publish(grid_graph_, job.demand, &prices);
      } else {
        job.demand.publish(grid_graph_, {}, 0, &prices);
      }
      net.set_tree(std::move(job.candidate.tree));
      return;
    }
    GRTree fallback_tree;
    if (!buildPatternTree(net, grid_graph_, params_, fallback_tree) || isEmpty(fallback_tree)) {
      buildDirectTree(net, grid_graph_, fallback_tree);
    }
    GRCommittedUsage fb_usage;
    fb_usage.assign(net, grid_graph_, fallback_tree);
    GRDemandOverride fb_demand;
    fb_demand.applyUsage(grid_graph_, fb_usage, params_.via_demand, 1.0, nullptr);
    if (writes) {
      writes->publish(grid_graph_, fb_demand, &prices);
    } else {
      fb_demand.publish(grid_graph_, {}, 0, &prices);
    }
    net.set_tree(std::move(fallback_tree));
  };

  auto retry = [&](size_t i, IncMazeWork& job, EdgeEpoch& writes) {
    evaluate(i, job, nullptr);
    commit(i, job, &writes);
  };

  runSpeculativeRouting<IncMazeWork>(grid_graph_, maze_indices.size(), num_threads, mazeRoutingWindow(num_threads), "Incremental maze reroute", evaluate,
                                     commit, retry, false, [&](size_t i) { return grMazeEstimatedWork(netAt(i)); });
}

void GlobalRouter::uploadGRResultPublic()
{
  RTDM.getDatabase().get_net_global_result_map().clear();
  uploadGRResult();
  RTDM.rebuildGlobalResultRTree();
}

bool GlobalRouter::routeWithPreservedGuides(const std::unordered_map<std::string, GRTree>& preserved_trees)
{
  params_.enable_layer_balance = false;
  params_.trial_usage_prior = nullptr;
  params_.trial_prior_remaining_ratio = 0.0;
  supply_trial_.clear();

  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting incremental Post-ECO GR handoff (preserved=", preserved_trees.size(), ")...");

  initGridGraph();
  analyzeSupply();
  initNetList();
  grid_graph_.buildStaticConnectivity();
  refreshNetExemptEdgeSet();
  params_.cost_weight = params_.initial_cost_weight;

  auto isPreservedTreeValidForNet = [&](const GRNet& net, const GRTree& tree) -> bool {
    const auto& pins = net.get_pin_list();
    if (pins.size() < 2) {
      return true;
    }
    const bool all_same_gcell = std::all_of(
        pins.begin() + 1, pins.end(), [&](const GRPin& p) { return p.grid_coord == pins.front().grid_coord; });
    if (all_same_gcell) {
      return false;  // Let direct/pattern tree handle 1-gcell local nets cleanly
    }
    if (isEmpty(tree)) {
      return false;
    }
    const int32_t nx = grid_graph_.getXSize();
    const int32_t ny = grid_graph_.getYSize();
    const int32_t bl = grid_graph_.getBottomLayerIdx();
    const int32_t tl = grid_graph_.getTopLayerIdx();

    std::unordered_map<uint64_t, std::vector<uint64_t>> adj;
    auto addEdge = [&](uint64_t a, uint64_t b) {
      adj[a].push_back(b);
      adj[b].push_back(a);
    };

    for (const GRWireSegment& w : tree.wire_list) {
      const int32_t l = w.first.get_layer_idx();
      if (l != w.second.get_layer_idx() || l < bl || l > tl) {
        return false;
      }
      int32_t x1 = w.first.get_x(), y1 = w.first.get_y();
      int32_t x2 = w.second.get_x(), y2 = w.second.get_y();
      if (x1 < 0 || x1 >= nx || x2 < 0 || x2 >= nx || y1 < 0 || y1 >= ny || y2 < 0 || y2 >= ny) {
        return false;
      }
      if (x1 == x2 && y1 == y2) {
        continue;
      }
      const bool horiz = grid_graph_.isHorizontalLayer(l);
      if (horiz) {
        if (y1 != y2) {
          return false;
        }
        if (x1 > x2) {
          std::swap(x1, x2);
        }
        for (int32_t x = x1; x < x2; ++x) {
          addEdge(grPackCoord(x, y1, l), grPackCoord(x + 1, y1, l));
        }
      } else {
        if (x1 != x2) {
          return false;
        }
        if (y1 > y2) {
          std::swap(y1, y2);
        }
        for (int32_t y = y1; y < y2; ++y) {
          addEdge(grPackCoord(x1, y, l), grPackCoord(x1, y + 1, l));
        }
      }
    }
    for (const GRViaStack& v : tree.via_list) {
      const int32_t x = v.coord.get_x();
      const int32_t y = v.coord.get_y();
      if (x < 0 || x >= nx || y < 0 || y >= ny || v.bottom_layer_idx < bl || v.top_layer_idx > tl
          || v.bottom_layer_idx >= v.top_layer_idx) {
        return false;
      }
      for (int32_t l = v.bottom_layer_idx; l < v.top_layer_idx; ++l) {
        addEdge(grPackCoord(x, y, l), grPackCoord(x, y, l + 1));
      }
    }

    // Verify all pins exist in tree AND form a single connected component
    std::vector<uint64_t> pin_keys;
    pin_keys.reserve(pins.size());
    for (const GRPin& p : pins) {
      const uint64_t k = grPackCoord(p.grid_coord.get_x(), p.grid_coord.get_y(), p.layer_idx);
      if (adj.find(k) == adj.end()) {
        return false;
      }
      pin_keys.push_back(k);
    }
    std::unordered_set<uint64_t> vis;
    std::vector<uint64_t> stk = {pin_keys.front()};
    vis.insert(pin_keys.front());
    while (!stk.empty()) {
      const uint64_t cur = stk.back();
      stk.pop_back();
      auto it = adj.find(cur);
      if (it == adj.end()) {
        continue;
      }
      for (uint64_t nxt : it->second) {
        if (vis.insert(nxt).second) {
          stk.push_back(nxt);
        }
      }
    }
    for (uint64_t pk : pin_keys) {
      if (!vis.contains(pk)) {
        return false;
      }
    }
    return true;
  };

  size_t reused_cnt = 0;
  std::vector<size_t> dirty_indices;
  dirty_indices.reserve(net_list_.size() / 10 + 16);

  for (size_t i = 0; i < net_list_.size(); ++i) {
    GRNet& net = net_list_[i];
    if (net.get_origin_net() != nullptr) {
      auto it = preserved_trees.find(net.get_origin_net()->get_net_name());
      if (it != preserved_trees.end() && isPreservedTreeValidForNet(net, it->second)) {
        net.set_tree(it->second);
        net.commitUsage(grid_graph_, params_, net.get_tree());
        ++reused_cnt;
        continue;
      }
    }
    dirty_indices.push_back(i);
  }

  const double preserved_ovf = grid_graph_.getTotalOverflow();
  incrementalRerouteNets(dirty_indices);
  const double after_dirty_ovf = grid_graph_.getTotalOverflow();
  const bool high_baseline_warm_start = preserved_ovf > 500.0 && reused_cnt * 2 >= net_list_.size();
  if (high_baseline_warm_start) {
    // Preserved warm-start already converged on a structurally congested grid:
    // confine overflow cleanup to dirty nets instead of discarding preserved routes.
    if (!dirty_indices.empty() && after_dirty_ovf > preserved_ovf + GRParams::kEpsilon) {
      GRParams local_params = params_;
      local_params.cost_weight = params_.initial_cost_weight;
      double prev_ovf = after_dirty_ovf;
      for (int32_t iter = 0; iter < 3; ++iter) {
        std::vector<size_t> dirty_ovf;
        dirty_ovf.reserve(dirty_indices.size());
        for (size_t idx : dirty_indices) {
          if (net_list_[idx].hasOverflow(grid_graph_)) {
            dirty_ovf.push_back(idx);
          }
        }
        if (dirty_ovf.empty()) {
          break;
        }
        grid_graph_.updateHistoryCost(grMazeHistoryStep(iter));
        const int32_t margin = 32 + 8 * iter;
        routeMazeCandidates(dirty_ovf, local_params, false, 0.0, "Preserved handoff dirty maze", margin);
        const double cur_ovf = grid_graph_.getTotalOverflow();
        if (cur_ovf <= preserved_ovf + GRParams::kEpsilon || prev_ovf - cur_ovf <= GRParams::kEpsilon) {
          break;
        }
        prev_ovf = cur_ovf;
      }
      grid_graph_.clearHistoryCost();
    }
    const double residual_ovf = grid_graph_.getTotalOverflow();
    const double added_ovf = std::max(0.0, residual_ovf - preserved_ovf);
    if (added_ovf > std::max(20.0, preserved_ovf * 0.05)) {
      RTLOG.info(Loc::current(), "Incremental Post-ECO GR handoff added overflow=", added_ovf,
                 " above preserved baseline=", preserved_ovf, "; running refineGR() on preserved warm-start...");
      refineGR(grid_graph_, net_list_, params_, maze_cost_context_, maze_workspace_);
    }
  } else {
    if (after_dirty_ovf > GRParams::kEpsilon) {
      mazeRerouteOverflowNets();
    }
    const double residual_ovf = grid_graph_.getTotalOverflow();
    if (residual_ovf > 500.0) {
      RTLOG.info(Loc::current(), "Incremental Post-ECO GR handoff residual overflow=", residual_ovf,
                 " exceeds 500; falling back to full GlobalRouter::route() for congestion convergence.");
      return route();
    }
    if (residual_ovf > 20.0) {
      RTLOG.info(Loc::current(), "Incremental Post-ECO GR handoff residual overflow=", residual_ovf,
                 "; running refineGR() on preserved warm-start...");
      refineGR(grid_graph_, net_list_, params_, maze_cost_context_, maze_workspace_);
    }
  }

  reportAndCheckRoutingOverflow();
  uploadGRResultPublic();
  RTLOG.info(Loc::current(), "Incremental Post-ECO GR handoff completed: reused ", reused_cnt, "/", net_list_.size(),
             " preserved trees, rerouted ", dirty_indices.size(), " nets, overflow=", grid_graph_.getTotalOverflow(), monitor.getStatsInfo());
  return true;
}

void GlobalRouter::initGridGraph()
{
  Database& database = RTDM.getDatabase();

  GRGridShape shape;
  shape.x_size = database.get_gcell_map().get_x_size();
  shape.y_size = database.get_gcell_map().get_y_size();
  shape.layer_num = static_cast<int32_t>(database.get_routing_layer_list().size());
  shape.bottom_layer_idx = RTDM.getConfig().bottom_routing_layer_idx;
  shape.top_layer_idx = RTDM.getConfig().top_routing_layer_idx;
  shape.is_horizontal_layer.assign(shape.layer_num, false);
  for (int32_t layer_idx = 0; layer_idx < shape.layer_num; layer_idx++) {
    shape.is_horizontal_layer[layer_idx] = database.get_routing_layer_list()[layer_idx].isPreferH();
  }
  grid_graph_.init(shape);
  maze_workspace_.init(grid_graph_.getXSize(), grid_graph_.getYSize());
}

void GlobalRouter::analyzeSupply()
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  for (int32_t layer_idx = grid_graph_.getBottomLayerIdx(); layer_idx <= grid_graph_.getTopLayerIdx(); layer_idx++) {
    RoutingLayer& routing_layer = RTDM.getDatabase().get_routing_layer_list()[layer_idx];
    bool is_horizontal = routing_layer.isPreferH();
    int32_t x_size = is_horizontal ? std::max(0, grid_graph_.getXSize() - 1) : grid_graph_.getXSize();
    int32_t y_size = is_horizontal ? grid_graph_.getYSize() : std::max(0, grid_graph_.getYSize() - 1);

#pragma omp parallel for collapse(2)
    for (int32_t x = 0; x < x_size; x++) {
      for (int32_t y = 0; y < y_size; y++) {
        LayerCoord first_coord(x, y, layer_idx);
        LayerCoord second_coord = is_horizontal ? LayerCoord(x + 1, y, layer_idx) : LayerCoord(x, y + 1, layer_idx);
        EXTLayerRect search_rect = getSearchRect(first_coord, second_coord);
        std::vector<LayerRect> wire_list = getCrossingWireList(search_rect);
        std::vector<PlanarRect> enlarged_obs_rect_list;
        RTDM.forEachFixedRect(true, LayerRect(search_rect.get_real_rect(), layer_idx), [&](int32_t, const EXTLayerRect* fixed_rect) {
          const PlanarRect& fixed_shape = fixed_rect->get_real_rect();
          enlarged_obs_rect_list.push_back(RTUTIL.getEnlargedRect(fixed_shape, routing_layer.getPRLSpacing(fixed_shape)));
        });
        int32_t blocked_wire_num = 0;
        for (const LayerRect& wire : wire_list) {
          for (const PlanarRect& enlarged_obs_rect : enlarged_obs_rect_list) {
            if (RTUTIL.isOpenOverlap(enlarged_obs_rect, wire)) {
              blocked_wire_num++;
              break;
            }
          }
        }

        int32_t supply_num = static_cast<int32_t>(wire_list.size());
        int32_t accessible_num = supply_num - blocked_wire_num;
        int32_t blocked_num = supply_num - accessible_num;
        grid_graph_.setSupply(GRWireEdgeId{x, y, layer_idx}, supply_num, blocked_num);
        // Reserve more for high pin density
        const int32_t pa_layer = grid_graph_.getBottomLayerIdx();
        if (layer_idx == pa_layer && std::max(0, accessible_num - 1) < supply_num * 0.4) {
          grid_graph_.addReserved(GRWireEdgeId{x, y, layer_idx}, 1.0);
        }
      }
    }
  }

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

EXTLayerRect GlobalRouter::getSearchRect(const LayerCoord& first_coord, const LayerCoord& second_coord)
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();

  PlanarRect first_real_rect = RTUTIL.getRealRectByGCell(first_coord, gcell_axis);
  PlanarRect second_real_rect = RTUTIL.getRealRectByGCell(second_coord, gcell_axis);
  PlanarCoord first_mid_coord = first_real_rect.getMidPoint();
  PlanarCoord second_mid_coord = second_real_rect.getMidPoint();

  PlanarRect search_real_rect;
  if (RTUTIL.isHorizontal(first_coord, second_coord)) {
    search_real_rect.set_ll(std::min(first_mid_coord.get_x(), second_mid_coord.get_x()), std::min(first_real_rect.get_ll_y(), second_real_rect.get_ll_y()));
    search_real_rect.set_ur(std::max(first_mid_coord.get_x(), second_mid_coord.get_x()), std::max(first_real_rect.get_ur_y(), second_real_rect.get_ur_y()));
  } else if (RTUTIL.isVertical(first_coord, second_coord)) {
    search_real_rect.set_ll(std::min(first_real_rect.get_ll_x(), second_real_rect.get_ll_x()), std::min(first_mid_coord.get_y(), second_mid_coord.get_y()));
    search_real_rect.set_ur(std::max(first_real_rect.get_ur_x(), second_real_rect.get_ur_x()), std::max(first_mid_coord.get_y(), second_mid_coord.get_y()));
  } else {
    RTLOG.error(Loc::current(), "The grid_pair is not horizontal or vertical!");
  }

  EXTLayerRect search_rect;
  search_rect.set_real_rect(search_real_rect);
  search_rect.set_grid_rect(RTUTIL.getClosedGCellGridRect(search_rect.get_real_rect(), gcell_axis));
  search_rect.set_layer_idx(first_coord.get_layer_idx());
  return search_rect;
}

std::vector<LayerRect> GlobalRouter::getCrossingWireList(const EXTLayerRect& search_rect)
{
  return RTDM.getCrossingWireList(search_rect);
}

void GlobalRouter::initNetList()
{
  net_list_.clear();
  std::vector<Net>& net_list = RTDM.getDatabase().get_net_list();
  RegionRoute& region_route = RTDM.getDatabase().get_region_route();

  const int num_threads = routingThreadCount();
  {
    std::vector<Net*> active_nets;
    for (Net& net : net_list) {
      if (net.get_pin_list().size() >= 2 && region_route.isActiveNet(net.get_net_idx())) {
        active_nets.push_back(&net);
      }
    }
    net_list_.resize(active_nets.size());
#pragma omp parallel for schedule(dynamic, 256) num_threads(num_threads) if (num_threads > 1)
    for (size_t i = 0; i < active_nets.size(); ++i) {
      net_list_[i].init(*active_nets[i], grid_graph_);
    }
  }

  std::sort(net_list_.begin(), net_list_.end(), CmpGRNet());
  maze_cost_context_.init(RTDM.getDatabase().get_gcell_map(), RTDM.getDatabase().get_micron_dbu(), net_list_, RTDM.getDatabase().get_net_steiner_length_map());

  size_t local_net_num = 0;
#pragma omp parallel for schedule(static) reduction(+ : local_net_num) num_threads(num_threads) if (num_threads > 1)
  for (size_t i = 0; i < net_list_.size(); ++i) {
    const auto& pins = net_list_[i].get_pin_list();
    if (!pins.empty() && std::all_of(pins.begin() + 1, pins.end(), [&](const GRPin& pin) { return pin.grid_coord == pins.front().grid_coord; })) {
      ++local_net_num;
    }
  }
  RTLOG.info(Loc::current(), "Global router net num: ", net_list_.size(), ", local net num: ", local_net_num);
}

void GlobalRouter::trialRouteReserveSupply()
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  if (!params_.enable_supply_trial) {
    supply_trial_.clear();
    applyUniformReserve();
    grid_graph_.buildStaticConnectivity();
    refreshNetExemptEdgeSet();
    reportSupplyReserve("Uniform supply reserve");
    RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
    return;
  }

  patternRoute("Trial ");
  trial_ghost_tree_list_.clear();
  if (params_.trial_ghost_failed_net) {
    for (size_t net_idx : pattern_failed_net_idx_list_) {
      GRNet& net = net_list_[net_idx];
      GRTree ghost_tree;
      buildDirectTree(net, grid_graph_, ghost_tree);
      net.commitUsage(grid_graph_, params_, ghost_tree);
      trial_ghost_tree_list_.emplace_back(net_idx, std::move(ghost_tree));
    }
    RTLOG.info(Loc::current(), "Trial ghost demand net num: ", trial_ghost_tree_list_.size());
  }

  supply_trial_.capture(grid_graph_);
  supply_trial_.smooth(params_);

  clearTrialRoute();
  supply_trial_.applyReserve(grid_graph_, params_);
  grid_graph_.buildStaticConnectivity();
  refreshNetExemptEdgeSet();
  reportSupplyReserve("Trial supply reserve");

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void GlobalRouter::applyUniformReserve()
{
  for (int32_t layer_idx = grid_graph_.getBottomLayerIdx(); layer_idx <= grid_graph_.getTopLayerIdx(); layer_idx++) {
    const GridMap<GRWireEdge>& edge_map = grid_graph_.getEdgeMap(layer_idx);
    for (int32_t x = 0; x < edge_map.get_x_size(); x++) {
      for (int32_t y = 0; y < edge_map.get_y_size(); y++) {
        if (edge_map[x][y].getBaseSupply() <= GRParams::kEpsilon) {
          continue;
        }
        grid_graph_.addReserved(GRWireEdgeId{x, y, layer_idx}, 1.0);
      }
    }
  }
}

void GlobalRouter::clearTrialRoute()
{
  if (params_.via_demand == 0.5 || params_.via_demand == 0.0) {
    // Starting from zero, half-track and whole-track updates are reversible at the supported net count.
    const int threads = routingThreadCount();
    grid_graph_.clearRoutingDemand(threads);
#pragma omp parallel for schedule(static) num_threads(threads) if (threads > 1)
    for (size_t i = 0; i < trial_ghost_tree_list_.size(); ++i)
      trial_ghost_tree_list_[i].second = {};
    trial_ghost_tree_list_.clear();
#pragma omp parallel for schedule(static) num_threads(threads) if (threads > 1)
    for (size_t i = 0; i < net_list_.size(); ++i)
      net_list_[i].release_tree();
  } else {
    // Preserve residual bits for non-dyadic via demand.
    for (auto& [net_idx, ghost_tree] : trial_ghost_tree_list_)
      net_list_[net_idx].ripupUsage(grid_graph_, params_, ghost_tree);
    trial_ghost_tree_list_.clear();
    for (GRNet& net : net_list_)
      net.ripupUsage(grid_graph_, params_, net.release_tree());
    const double total_demand = grid_graph_.getTotalDemand();
    if (total_demand > GRParams::kEpsilon)
      RTLOG.error(Loc::current(), "The trial routing demand is not cleared, left ", total_demand, "!");
  }
  pattern_failed_net_idx_list_.clear();
  unrouted_net_idx_list_.clear();
}

void GlobalRouter::refreshNetExemptEdgeSet()
{
  const int num_threads = routingThreadCount();
#pragma omp parallel for schedule(dynamic, 256) num_threads(num_threads) if (num_threads > 1)
  for (size_t i = 0; i < net_list_.size(); ++i) {
    net_list_[i].refreshExemptEdgeSet(grid_graph_);
  }
}

void GlobalRouter::patternRoute(const std::string& stage)
{
  pattern_failed_net_idx_list_.clear();
  unrouted_net_idx_list_.clear();
  if (net_list_.empty()) {
    return;
  }
  size_t next_percent = 10;
  const std::string routed_label = RTUTIL.getString(stage, "Routed");
  const bool use_trial_prior = params_.enable_layer_balance && params_.trial_usage_prior != nullptr;
  struct PatternWork : SpeculativeSlot
  {
    GRTree tree;
    bool built = false;
  };
  const size_t num_threads = routingThreadCount();
  // Route retries in place when an existing tree can affect edges outside its replacement.
  const bool speculate = num_threads > 1 && std::all_of(net_list_.begin(), net_list_.end(), [](const GRNet& net) { return isEmpty(net.get_tree()); });
  auto paramsForNet = [&](size_t i) {
    GRParams local = params_;
    local.trial_prior_remaining_ratio = use_trial_prior ? double(net_list_.size() - i) / double(net_list_.size()) : 0.0;
    return local;
  };
  auto evaluate = [&](size_t i, PatternWork& job, GRReadRecorder* recorder) {
    auto& net = net_list_[i];
    GRParams local = paramsForNet(i);
    local.read_recorder = recorder;
    if (recorder || isEmpty(net.get_tree())) {
      job.built = buildPatternTree(net, grid_graph_, local, job.tree);
    } else {
      GRTree old_tree = net.release_tree();
      net.ripupUsage(grid_graph_, local, old_tree);
      job.built = buildPatternTree(net, grid_graph_, local, job.tree);
      if (!job.built) {
        net.commitUsage(grid_graph_, local, old_tree);
        net.set_tree(std::move(old_tree));
      }
    }
  };
  auto commit = [&](size_t i, PatternWork& job, EdgeEpoch* writes) {
    if (job.built) {
      auto& net = net_list_[i];
      if (writes) {
        writes->commit(grid_graph_, net, params_, job.tree);
      } else {
        net.commitUsage(grid_graph_, params_, job.tree);
      }
      net.set_tree(std::move(job.tree));
    } else {
      pattern_failed_net_idx_list_.push_back(i);
    }
    logRouteProgress(routed_label, i + 1, net_list_.size(), next_percent);
  };
  auto retry = [&](size_t i, PatternWork& job, EdgeEpoch& writes) {
    evaluate(i, job, nullptr);
    commit(i, job, &writes);
  };
  const RoutingWindow window{num_threads * 8, std::min<size_t>(num_threads, 8), std::min<size_t>(num_threads * 8, std::max<size_t>(num_threads * 2, 16))};
  runSpeculativeRouting<PatternWork>(grid_graph_, net_list_.size(), speculate ? num_threads : 1, window, routed_label, evaluate, commit, retry, true);
  if (use_trial_prior) {
    params_.trial_prior_remaining_ratio = 0.0;
  }
  RTLOG.info(Loc::current(), stage, "Pattern route failed net num: ", pattern_failed_net_idx_list_.size(), ", left to maze route.");
}

void GlobalRouter::detourRoute()
{
  std::vector<std::pair<double, size_t>> overflow_net_list;
  {
    const auto overflows = getNetOverflowList();
    for (size_t i = 0; i < overflows.size(); ++i) {
      if (overflows[i] > GRParams::kEpsilon) {
        overflow_net_list.emplace_back(overflows[i], i);
      }
    }
  }
  if (overflow_net_list.empty()) {
    RTLOG.info(Loc::current(), "Pattern detour: no overflow net");
    return;
  }
  GRDetourGrid detour_grid = GRDetourGrid::build(grid_graph_);
  std::sort(overflow_net_list.begin(), overflow_net_list.end(), [](const std::pair<double, size_t>& first, const std::pair<double, size_t>& second) {
    if (first.first == second.first) {
      return first.second < second.second;
    }
    return first.first > second.first;
  });
  double before_overflow = grid_graph_.getTotalOverflow();
  int32_t accepted_num = 0;
  int32_t rolled_back_num = 0;
  int32_t scaffold_num = 0;
  size_t next_percent = 10;
  struct DetourWork : SpeculativeSlot
  {
    GRTree tree;
    GRDemandOverride demand;
    bool eligible = false, accepted = false, shifted = false;
  };
  const size_t num_threads = routingThreadCount();
  int via_exponent = 0;
  const bool exact_dyadic = params_.via_demand == 0.0 || std::frexp(params_.via_demand, &via_exponent) == 0.5;
  auto netAt = [&](size_t i) -> GRNet& { return net_list_[overflow_net_list[i].second]; };

  auto evaluate = [&](const GRNet& net, DetourWork& job, GRDemandOverride* demand, GRReadRecorder* recorder, EdgeEpoch* writes) {
    const GRTree& old_tree = net.get_tree();
    job.eligible = job.accepted = job.shifted = false;
    GRParams local_params = params_;
    local_params.read_recorder = recorder;
    local_params.demand_override = nullptr;
    auto update = [&](const GRTree& tree, bool commit, bool trial = false) {
      if (writes && trial) {
        writes->updateTrialUsage(grid_graph_, net, local_params, tree, commit ? 1.0 : -1.0);
      } else {
        updateRerouteUsage(grid_graph_, net, local_params, tree, demand, recorder, commit);
      }
    };

    double old_overflow = treeOverflow(grid_graph_, net, old_tree, nullptr, recorder);
    if (old_overflow <= GRParams::kEpsilon) {
      if (demand) {
        demand->reset();
      }
      return;
    }
    if (demand) {
      demand->initRipup(grid_graph_, net, local_params, old_tree, recorder);
    } else {
      update(old_tree, false, true);
    }
    local_params.demand_override = demand;
    old_overflow -= treeOverflow(grid_graph_, net, old_tree, demand, recorder);
    if (old_overflow <= GRParams::kEpsilon) {
      update(old_tree, true);
      return;
    }
    const double old_cost = treeCost(grid_graph_, net, local_params, old_tree);

    job.eligible = true;
    bool shifted = false;
    if (buildDetourTree(net, grid_graph_, local_params, detour_grid, job.tree, shifted)) {
      job.shifted = shifted;
      const double without_overflow = treeOverflow(grid_graph_, net, job.tree, demand, recorder);
      const double cost = treeCost(grid_graph_, net, local_params, job.tree);
      update(job.tree, true, true);
      const double overflow = treeOverflow(grid_graph_, net, job.tree, demand, recorder) - without_overflow;
      if (isBetterResult(old_overflow, old_cost, overflow, cost)) {
        job.accepted = true;
        if (writes) {
          writes->markUsage(grid_graph_, net, old_tree);
          writes->markUsage(grid_graph_, net, job.tree);
        }
        return;
      }
      update(job.tree, false);
    }
    update(old_tree, true);
  };

  auto evaluateSlot
      = [&](size_t i, DetourWork& job, GRReadRecorder* recorder) { evaluate(netAt(i), job, recorder ? &job.demand : nullptr, recorder, nullptr); };
  auto commit = [&](size_t i, DetourWork& job, EdgeEpoch* writes) {
    if (writes) {
      writes->publish(grid_graph_, job.demand);
    }
    if (job.accepted) {
      netAt(i).set_tree(std::move(job.tree));
    }
    accepted_num += job.accepted;
    rolled_back_num += job.eligible && !job.accepted;
    scaffold_num += job.shifted;
    if (job.eligible) {
      logRouteProgress("Pattern detoured", i + 1, overflow_net_list.size(), next_percent);
    }
  };
  auto retry = [&](size_t i, DetourWork& job, EdgeEpoch& writes) {
    if (exact_dyadic) {
      evaluate(netAt(i), job, nullptr, nullptr, &writes);
      commit(i, job, nullptr);
    } else {
      evaluate(netAt(i), job, &job.demand, nullptr, nullptr);
      commit(i, job, &writes);
    }
  };
  const RoutingWindow window{num_threads * 4, 1, std::min<size_t>(num_threads * 4, std::max<size_t>(num_threads, 8))};
  runSpeculativeRouting<DetourWork>(grid_graph_, overflow_net_list.size(), num_threads, window, "Pattern detour", evaluateSlot, commit, retry);
  double after_overflow = grid_graph_.getTotalOverflow();
  RTLOG.info(Loc::current(), "Pattern detour: nets ", overflow_net_list.size(), ", overflow ", before_overflow, " -> ", after_overflow, ", overflow_net ",
             getOverflowNetIndexList().size(), ", accepted ", accepted_num, ", rolled back ", rolled_back_num, ", scaffold ", scaffold_num);
}

std::vector<double> GlobalRouter::getNetOverflowList() const
{
  const int num_threads = routingThreadCount();
  std::vector<double> overflows(net_list_.size());
#pragma omp parallel for schedule(dynamic, 256) num_threads(num_threads) if (num_threads > 1)
  for (size_t i = 0; i < net_list_.size(); ++i) {
    const GRNet& net = net_list_[i];
    overflows[i] = treeOverflow(grid_graph_, net, net.get_tree());
  }
  return overflows;
}

std::vector<size_t> GlobalRouter::getOverflowNetIndexList() const
{
  const auto overflows = getNetOverflowList();
  std::vector<size_t> net_idx_list;
  for (size_t i = 0; i < overflows.size(); ++i) {
    if (overflows[i] > GRParams::kEpsilon) {
      net_idx_list.push_back(i);
    }
  }
  return net_idx_list;
}

void GlobalRouter::mazeRouteFailedNets()
{
  if (pattern_failed_net_idx_list_.empty()) {
    return;
  }
  std::vector<size_t> failed_net_idx_list = std::move(pattern_failed_net_idx_list_);
  pattern_failed_net_idx_list_.clear();
  RTLOG.info(Loc::current(), "Maze routing pattern-failed nets: ", failed_net_idx_list.size());
  size_t next_percent = 10;
  struct FailedMazeWork : SpeculativeSlot
  {
    MazeCandidate candidate;
    GRDemandOverride demand;
    GRCommittedUsage usage;
  };
  const size_t num_threads = routingThreadCount();
  auto netAt = [&](size_t i) -> GRNet& { return net_list_[failed_net_idx_list[i]]; };
  const bool empty_trees = std::all_of(failed_net_idx_list.begin(), failed_net_idx_list.end(), [&](size_t i) { return isEmpty(net_list_[i].get_tree()); });
  std::optional<GRBasePlanarPrices> prices;
  if (empty_trees)
    prices.emplace(grid_graph_, params_, num_threads);
  const size_t grid_cells = static_cast<size_t>(grid_graph_.getXSize()) * static_cast<size_t>(grid_graph_.getYSize());
  const bool large_grid = grid_cells > 65536;
  auto evaluate = [&](size_t i, FailedMazeWork& job, GRReadRecorder* recorder) {
    auto& net = netAt(i);
    if (!empty_trees) {
      job.candidate.built = routeNetByMaze(net);
      return;
    }
    auto& workspace = recorder ? workerMazeWorkspace(grid_graph_) : maze_workspace_;
    job.demand.reset();
    GRParams local_params = params_;
    local_params.read_recorder = recorder;
    local_params.demand_override = &job.demand;
    local_params.base_planar_prices = &*prices;
    const auto tight_bounds = large_grid ? grPinSearchBounds(grid_graph_, net, 48) : std::nullopt;
    job.candidate = buildMazeCandidate(net, local_params, workspace, tight_bounds ? &*tight_bounds : nullptr);
    if (!job.candidate.built && tight_bounds) {
      const auto wide_bounds = grPinSearchBounds(grid_graph_, net, 112);
      if (wide_bounds) {
        job.candidate = buildMazeCandidate(net, local_params, workspace, &*wide_bounds);
      }
      if (!job.candidate.built) {
        job.candidate = buildMazeCandidate(net, local_params, workspace, nullptr);
      }
    }
    if (job.candidate.built) {
      finishMazeCandidate(net, local_params, job.candidate, &job.demand, recorder, job.usage);
      job.demand.applyUsage(grid_graph_, job.usage, params_.via_demand, 1.0, recorder);
    }
    workspace.trimPages();
  };
  auto commit = [&](size_t i, FailedMazeWork& job, EdgeEpoch* writes) {
    auto& net = netAt(i);
    if (job.candidate.built) {
      if (empty_trees) {
        if (writes)
          writes->publish(grid_graph_, job.demand, &*prices);
        else
          job.demand.publish(grid_graph_, {}, 0, &*prices);
        net.set_tree(std::move(job.candidate.tree));
      }
    } else {
      if (empty_trees) {
        RTLOG.warn(Loc::current(), "Failed to maze-route net ", net.get_origin_net()->get_net_name());
      }
      unrouted_net_idx_list_.push_back(failed_net_idx_list[i]);
    }
    logRouteProgress("Maze routed pattern-failed nets", i + 1, failed_net_idx_list.size(), next_percent);
  };
  auto retry = [&](size_t i, FailedMazeWork& job, EdgeEpoch& writes) {
    evaluate(i, job, nullptr);
    commit(i, job, &writes);
  };
  runSpeculativeRouting<FailedMazeWork>(grid_graph_, failed_net_idx_list.size(), empty_trees ? num_threads : 1, mazeRoutingWindow(num_threads),
                                        "Maze routing pattern-failed nets", evaluate, commit, retry, false,
                                        [&](size_t i) { return grMazeEstimatedWork(netAt(i)); });
  RTLOG.info(Loc::current(), "Unrouted net num: ", unrouted_net_idx_list_.size(), ", left to blocked fallback.");
}

void GlobalRouter::mazeRerouteOverflowNets()
{
  constexpr int32_t max_iteration = 24;
  params_.cost_weight = params_.initial_cost_weight;
  int32_t stall_rounds = 0;
  constexpr double early_stop_max_overflow = 0.5;
  for (int32_t iteration = 0; iteration < max_iteration; iteration++) {
    bool is_layer_overflow_below_threshold = true;
    double max_overflow = 0.0;
    for (int32_t layer_idx = grid_graph_.getBottomLayerIdx(); layer_idx <= grid_graph_.getTopLayerIdx(); layer_idx++) {
      GRLayerUsage layer_usage = grid_graph_.getLayerUsage(layer_idx);
      max_overflow = std::max(max_overflow, layer_usage.max_overflow);
      if (layer_usage.supply <= GRParams::kEpsilon || layer_usage.supply * 0.0001 <= layer_usage.overflow) {
        is_layer_overflow_below_threshold = false;
        break;
      }
    }
    if (max_overflow <= early_stop_max_overflow && is_layer_overflow_below_threshold) {
      break;
    }
    std::vector<std::pair<double, size_t>> overflow_net_list;
    {
      const auto overflows = getNetOverflowList();
      for (size_t i = 0; i < overflows.size(); ++i) {
        if (overflows[i] > GRParams::kEpsilon) {
          overflow_net_list.emplace_back(overflows[i], i);
        }
      }
    }
    if (overflow_net_list.empty()) {
      break;
    }
    std::sort(overflow_net_list.begin(), overflow_net_list.end(), [](const auto& first, const auto& second) {
      if (first.first != second.first) {
        return first.first > second.first;
      }
      return first.second < second.second;
    });

    params_.cost_weight = grMazeIterationCostWeight(iteration, params_.initial_cost_weight, params_.max_cost_weight);
    const double before_overflow = grid_graph_.getTotalOverflow();
    std::vector<size_t> indices;
    indices.reserve(overflow_net_list.size());
    for (const auto& entry : overflow_net_list) {
      indices.push_back(entry.second);
    }
    const size_t grid_cells = static_cast<size_t>(grid_graph_.getXSize()) * static_cast<size_t>(grid_graph_.getYSize());
    int32_t bounds_margin = 0;
    if (grid_cells > 65536) {
      // Progressive expanding window: stay tight on early passes to prevent cross-chip detour
      // cascades, expand around large macro banks, and lift the cap once the remaining
      // overflowing set is modest (<= 4000 nets) so routable macro designs converge fully.
      if (iteration == 0) {
        bounds_margin = 32;
      } else if (iteration == 1) {
        bounds_margin = 48;
      } else if (iteration == 2) {
        bounds_margin = 80;
      } else if (overflow_net_list.size() <= 4000) {
        bounds_margin = 0;
      } else {
        bounds_margin = std::min<int32_t>(128, 80 + 16 * (iteration - 2));
      }
    }
    const size_t accepted_num = routeMazeCandidates(indices, params_, false, 0.0, "Maze routed", bounds_margin);
    const double after_overflow = grid_graph_.getTotalOverflow();
    RTLOG.info(Loc::current(), "Maze reroute iteration ", iteration, ": nets ", overflow_net_list.size(), ", accepted ", accepted_num, ", overflow ",
               before_overflow, " -> ", after_overflow, ", cost_weight ", params_.cost_weight);
    if (iteration == 0 && accepted_num > 0) {
      ecc::replay::guarded([&] {
        captureReplay("global_reroute_accepted", {{"iteration", iteration + 1},
                                                  {"affected_nets", indices.size()},
                                                  {"accepted_nets", accepted_num},
                                                  {"before_overflow", before_overflow},
                                                  {"candidate_overflow", after_overflow},
                                                  {"accepted", true}});
      });
    }

    const double reduction = before_overflow - after_overflow;
    if (after_overflow <= GRParams::kEpsilon) {
      break;
    }
    const double stall_ratio = before_overflow >= 5000.0 ? 0.01 : 0.005;
    if (iteration >= 3 && reduction < std::max(5.0, before_overflow * stall_ratio)) {
      stall_rounds++;
    } else {
      stall_rounds = 0;
    }
    if (stall_rounds >= 2) {
      break;
    }
    grid_graph_.updateHistoryCost(grMazeHistoryStep(iteration));
  }

  grid_graph_.clearHistoryCost();
  params_.cost_weight = params_.initial_cost_weight;
}

double GlobalRouter::getTotalRoutingCost() const
{
  double total_cost = 0.0;
  for (const GRNet& net : net_list_) {
    double net_cost = maze_cost_context_.getTreeCost(grid_graph_, net, params_, net.get_tree());
    if (net_cost >= GRParams::kInf) {
      return GRParams::kInf;
    }
    total_cost += net_cost;
  }
  return total_cost;
}

bool GlobalRouter::routeNetByMaze(GRNet& net)
{
  GRTree old_tree = net.release_tree();
  net.ripupUsage(grid_graph_, params_, old_tree);

  MazeCandidate candidate = buildMazeCandidate(net, params_, maze_workspace_);
  if (!candidate.built) {
    net.commitUsage(grid_graph_, params_, old_tree);
    net.set_tree(std::move(old_tree));
    RTLOG.warn(Loc::current(), "Failed to maze-route net ", net.get_origin_net()->get_net_name());
    return false;
  }
  GRCommittedUsage usage;
  finishMazeCandidate(net, params_, candidate, nullptr, nullptr, usage);
  usage.apply(grid_graph_, params_.via_demand, 1.0);
  net.set_tree(std::move(candidate.tree));
  return true;
}

GlobalRouter::MazeCandidate GlobalRouter::buildMazeCandidate(const GRNet& net, const GRParams& params, GRMazeWorkspace& workspace,
                                                               const GRSearchBounds* bounds) const
{
  MazeCandidate candidate;
  const double length_weight = maze_cost_context_.getLengthWeight(params);
  std::vector<std::vector<PlanarCoord>> paths;
  candidate.built = buildMazePathList(net, grid_graph_, params, maze_cost_context_, length_weight, workspace, paths, nullptr, bounds)
                    && buildTreeFromPaths(net, grid_graph_, params, paths, candidate.tree);
  if (!candidate.built) {
    return candidate;
  }
  const double reweight = maze_cost_context_.getReweightedLengthWeight(net, params, candidate.tree);
  if (reweight > length_weight) {
    GRTree reweighted_tree;
    if (buildLimitedMazePathList(net, grid_graph_, params, maze_cost_context_, reweight, workspace, paths, nullptr, /*reuse_edge_costs=*/true, nullptr,
                                 bounds)
        && buildTreeFromPaths(net, grid_graph_, params, paths, reweighted_tree)) {
      candidate.reweighted = std::move(reweighted_tree);
    }
  }
  return candidate;
}

namespace {
double mazeOverflow(const GRGridGraph& grid, const GRCommittedUsage& usage, const GRDemandOverride* demand, GRReadRecorder* recorder)
{
  double overflow = 0.0;
  for (const auto& id : usage.edges()) {
    if (!grid.hasWireEdge(id))
      continue;
    const auto& edge = grid.getWireEdge(id);
    overflow += std::max(0.0, getEffectiveDemand(grid, id, edge.getDemand(), demand, recorder) - edge.getUsableSupply());
  }
  return overflow;
}

void applyMazeUsage(GRGridGraph& grid, const GRParams& params, const GRCommittedUsage& usage, GRDemandOverride* demand, GRReadRecorder* recorder, double sign)
{
  if (demand)
    demand->applyUsage(grid, usage, params.via_demand, sign, recorder);
  else
    usage.apply(grid, params.via_demand, sign);
}
}  // namespace

void GlobalRouter::finishMazeCandidate(const GRNet& net, const GRParams& params, MazeCandidate& candidate, GRDemandOverride* demand, GRReadRecorder* recorder,
                                       GRCommittedUsage& usage)
{
  usage.assign(net, grid_graph_, candidate.tree);
  if (!candidate.reweighted) {
    return;
  }
  GRTree& tree = candidate.tree;
  GRTree& reweighted_tree = *candidate.reweighted;
  GRCommittedUsage reweighted_usage;
  reweighted_usage.assign(net, grid_graph_, reweighted_tree);
  // Measure each candidate's overflow delta around its temporary commit.
  double base_overflow = mazeOverflow(grid_graph_, usage, demand, recorder);
  double first_cost = maze_cost_context_.getTreeCost(grid_graph_, net, params, tree);
  applyMazeUsage(grid_graph_, params, usage, demand, recorder, +1.0);
  double first_overflow = mazeOverflow(grid_graph_, usage, demand, recorder) - base_overflow;
  applyMazeUsage(grid_graph_, params, usage, demand, recorder, -1.0);

  base_overflow = mazeOverflow(grid_graph_, reweighted_usage, demand, recorder);
  double reweighted_cost = maze_cost_context_.getTreeCost(grid_graph_, net, params, reweighted_tree);
  applyMazeUsage(grid_graph_, params, reweighted_usage, demand, recorder, +1.0);
  double reweighted_overflow = mazeOverflow(grid_graph_, reweighted_usage, demand, recorder) - base_overflow;
  applyMazeUsage(grid_graph_, params, reweighted_usage, demand, recorder, -1.0);

  if (isBetterResult(first_overflow, first_cost, reweighted_overflow, reweighted_cost)) {
    tree = std::move(reweighted_tree);
    usage = std::move(reweighted_usage);
  }
}

size_t GlobalRouter::routeMazeCandidates(const std::vector<size_t>& indices, const GRParams& search_params, bool cleanup, double accept_length_ratio,
                                         const std::string& label, int32_t bounds_margin)
{
  struct MazeWork : SpeculativeSlot
  {
    GRDemandOverride demand;
    MazeCandidate candidate;
    GRCommittedUsage old_usage, usage;
    bool accepted = false;
  };
  const size_t num_threads = routingThreadCount();
  auto netAt = [&](size_t i) -> GRNet& { return net_list_[indices[i]]; };
  if (indices.empty())
    return 0;
  GRBasePlanarPrices prices(grid_graph_, search_params, num_threads);
  size_t accepted = 0;
  size_t next_percent = 10;

  auto evaluate = [&](size_t i, MazeWork& job, GRReadRecorder* recorder) {
    const GRNet& net = netAt(i);
    auto* demand = &job.demand;
    demand->reset();
    const GRTree& old_tree = net.get_tree();
    job.candidate = {};
    job.accepted = false;
    GRParams local_params = search_params;
    local_params.read_recorder = recorder;
    local_params.demand_override = nullptr;
    local_params.base_planar_prices = &prices;
    job.old_usage.assign(net, grid_graph_, old_tree);
    double old_overflow = mazeOverflow(grid_graph_, job.old_usage, nullptr, recorder);
    if (!cleanup && old_overflow <= GRParams::kEpsilon) {
      return;
    }
    const double old_length = cleanup ? maze_cost_context_.getTreeLength(old_tree) : 0.0;
    applyMazeUsage(grid_graph_, params_, job.old_usage, demand, recorder, -1.0);
    local_params.demand_override = demand;
    old_overflow -= mazeOverflow(grid_graph_, job.old_usage, demand, recorder);
    if (!cleanup && old_overflow <= GRParams::kEpsilon) {
      applyMazeUsage(grid_graph_, params_, job.old_usage, demand, recorder, +1.0);
      return;
    }
    const double old_cost = maze_cost_context_.getTreeCost(grid_graph_, net, local_params, old_tree);

    auto& workspace = recorder ? workerMazeWorkspace(grid_graph_) : maze_workspace_;
    const std::optional<GRSearchBounds> local_bounds =
        (!cleanup && bounds_margin > 0) ? grPinSearchBounds(grid_graph_, net, bounds_margin) : std::nullopt;
    job.candidate = buildMazeCandidate(net, local_params, workspace, local_bounds ? &*local_bounds : nullptr);
    if (!job.candidate.built && local_bounds) {
      job.candidate = buildMazeCandidate(net, local_params, workspace, nullptr);
    }
    if (job.candidate.built) {
      finishMazeCandidate(net, local_params, job.candidate, demand, recorder, job.usage);
      GRTree& tree = job.candidate.tree;
      const double without_overflow = mazeOverflow(grid_graph_, job.usage, demand, recorder);
      const double cost = maze_cost_context_.getTreeCost(grid_graph_, net, local_params, tree);
      const double length = cleanup ? maze_cost_context_.getTreeLength(tree) : 0.0;
      applyMazeUsage(grid_graph_, params_, job.usage, demand, recorder, +1.0);
      const double overflow = mazeOverflow(grid_graph_, job.usage, demand, recorder) - without_overflow;
      const bool improved = cleanup ? length <= old_length * accept_length_ratio + GRParams::kEpsilon && cost < old_cost - GRParams::kEpsilon
                                    : cost + GRParams::kEpsilon < old_cost;
      job.accepted = overflow <= old_overflow + GRParams::kEpsilon && improved;
      if (!job.accepted) {
        applyMazeUsage(grid_graph_, params_, job.usage, demand, recorder, -1.0);
      }
    }
    if (!job.accepted) {
      applyMazeUsage(grid_graph_, params_, job.old_usage, demand, recorder, +1.0);
    }
    if (recorder) {
      workspace.trimPages();
    }
  };

  auto commit = [&](size_t i, MazeWork& job, EdgeEpoch* writes) {
    if (writes) {
      writes->publish(grid_graph_, job.demand, &prices);
    } else {
      job.demand.publish(grid_graph_, {}, 0, &prices);
    }
    if (job.accepted) {
      netAt(i).set_tree(std::move(job.candidate.tree));
    }
    accepted += job.accepted;
    logRouteProgress(label, i + 1, indices.size(), next_percent);
  };
  auto retry = [&](size_t i, MazeWork& job, EdgeEpoch& writes) {
    evaluate(i, job, nullptr);
    commit(i, job, &writes);
  };
  runSpeculativeRouting<MazeWork>(grid_graph_, indices.size(), num_threads, mazeRoutingWindow(num_threads), label, evaluate, commit, retry, false,
                                  [&](size_t i) { return grMazeEstimatedWork(netAt(i)); });
  return accepted;
}

void GlobalRouter::fallbackRoute()
{
  if (unrouted_net_idx_list_.empty()) {
    return;
  }
  RTLOG.info(Loc::current(), "Fallback routing ", unrouted_net_idx_list_.size(), " nets that have no maze path.");
  for (size_t net_idx : unrouted_net_idx_list_) {
    GRNet& net = net_list_[net_idx];
    GRTree old_tree = net.release_tree();
    net.ripupUsage(grid_graph_, params_, old_tree);
    GRTree new_tree;
    buildDirectTree(net, grid_graph_, new_tree);
    net.commitUsage(grid_graph_, params_, new_tree);
    net.set_tree(std::move(new_tree));
    RTLOG.warn(Loc::current(), "Net ", net.get_origin_net()->get_net_name(), " has no maze path, connected by straight lines ignoring supply.");
  }
  unrouted_net_idx_list_.clear();
}

void GlobalRouter::cleanupDetourNets()
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  const auto& steiner_map = RTDM.getDatabase().get_net_steiner_length_map();
  std::vector<double> steiner_lengths(steiner_map.empty() ? 0 : size_t(std::max(0, steiner_map.rbegin()->first)) + 1);
  for (const auto& [index, length] : steiner_map)
    if (index >= 0)
      steiner_lengths[index] = length;
  const auto& gcell_map = RTDM.getDatabase().get_gcell_map();
  int32_t micron_dbu = RTDM.getDatabase().get_micron_dbu();
  constexpr double detour_ratio_thresh = 1.20;
  constexpr double accept_length_ratio = 0.98;
  const int32_t only_pitch = RTDM.getOnlyPitch();
  constexpr int32_t min_excess_pitches = std::min<int32_t>(kCleanupMinExcessPitches, 20);
  const double min_excess_length = (only_pitch > 0 && micron_dbu > 0)
                                       ? (static_cast<double>(min_excess_pitches) * static_cast<double>(only_pitch) / static_cast<double>(micron_dbu))
                                       : params_.cleanup_min_excess_length;
  const int num_threads = routingThreadCount();
  constexpr double ineligible = -1.0;
  std::vector<double> detour_ratios(net_list_.size(), ineligible);
#pragma omp parallel for schedule(dynamic, 256) num_threads(num_threads) if (num_threads > 1)
  for (size_t net_idx = 0; net_idx < net_list_.size(); net_idx++) {
    GRNet& net = net_list_[net_idx];
    if (net.hasOverflow(grid_graph_)) {
      continue;
    }
    const int32_t index = net.get_origin_net()->get_net_idx();
    double steiner_length = 0.0;
    if (index >= 0 && size_t(index) < steiner_lengths.size())
      steiner_length = steiner_lengths[index];
    else if (index < 0) {
      const auto it = steiner_map.find(index);
      if (it != steiner_map.end())
        steiner_length = it->second;
    }
    if (steiner_length <= GRParams::kEpsilon) {
      continue;
    }
    double routed_length = getRoutedLength(net, gcell_map, micron_dbu);
    if (routed_length <= GRParams::kEpsilon) {
      continue;
    }
    double detour_ratio = routed_length / steiner_length;
    if (detour_ratio <= detour_ratio_thresh || routed_length - steiner_length <= min_excess_length) {
      continue;
    }
    detour_ratios[net_idx] = detour_ratio;
  }

  std::vector<CleanupCandidate> candidate_list;
  for (size_t i = 0; i < detour_ratios.size(); ++i) {
    if (detour_ratios[i] != ineligible) {
      candidate_list.push_back(CleanupCandidate{i, net_list_[i].isClock(), detour_ratios[i]});
    }
  }

  if (params_.cleanup_max_net_num <= 0 || candidate_list.empty()) {
    RTLOG.info(Loc::current(), "Completed, cleanup candidate net num: 0", monitor.getStatsInfo());
    return;
  }
  const size_t max_cleanup_nets = grScaledCleanupMaxNetNum(net_list_.size(), params_.cleanup_max_net_num);
  const size_t candidate_num = std::min(candidate_list.size(), max_cleanup_nets);
  std::partial_sort(candidate_list.begin(), candidate_list.begin() + candidate_num, candidate_list.end(), CmpCleanupCandidate());
  candidate_list.resize(candidate_num);

  GRParams cleanup_params = params_;
  cleanup_params.cost_weight = params_.initial_cost_weight;
  std::vector<size_t> indices;
  indices.reserve(candidate_list.size());
  for (const auto& candidate : candidate_list) {
    indices.push_back(candidate.net_idx);
  }
  const size_t accepted_num = routeMazeCandidates(indices, cleanup_params, true, accept_length_ratio, "Cleanup routed");
  const size_t rejected_num = indices.size() - accepted_num;

  RTLOG.info(Loc::current(), "Completed, candidate net num: ", candidate_list.size(), ", accepted: ", accepted_num, ", rejected: ", rejected_num,
             monitor.getStatsInfo());
}

void GlobalRouter::uploadGRResult()
{
  const size_t count = net_list_.size();
  std::vector<std::pair<int32_t, size_t>> order(count, {0, count});
  bool dense = true;
  for (size_t i = 0; i < count; ++i) {
    const int32_t net_idx = net_list_[i].get_origin_net()->get_net_idx();
    if (net_idx < 0 || size_t(net_idx) >= count || order[net_idx].second != count) {
      dense = false;
      break;
    }
    order[net_idx] = {net_idx, i};
  }
  if (!dense) {
    for (size_t i = 0; i < count; ++i)
      order[i] = {net_list_[i].get_origin_net()->get_net_idx(), i};
    std::sort(order.begin(), order.end());
  }

  std::vector<std::vector<Segment<LayerCoord>>> results(count);
  const int num_threads = routingThreadCount();
#pragma omp parallel for schedule(dynamic, 256) num_threads(num_threads) if (num_threads > 1)
  for (size_t slot = 0; slot < count; ++slot) {
    const auto& tree = net_list_[order[slot].second].get_tree();
    auto& result = results[slot];
    result.reserve(tree.wire_list.size() + tree.via_list.size());
    for (const auto& wire : tree.wire_list) {
      if (wire.first != wire.second)
        result.emplace_back(wire.first, wire.second);
    }
    for (const auto& via : tree.via_list) {
      if (via.bottom_layer_idx < via.top_layer_idx)
        result.emplace_back(LayerCoord(via.coord, via.bottom_layer_idx), LayerCoord(via.coord, via.top_layer_idx));
    }
  }

  auto& map = RTDM.getDatabase().get_net_global_result_map();
  auto next = map.begin();
  auto last = map.end();
  for (size_t slot = 0; slot < count; ++slot) {
    const int32_t net_idx = order[slot].first;
    while (next != map.end() && next->first < net_idx)
      ++next;
    if (next != map.end() && next->first == net_idx) {
      last = next;
    } else if (last == map.end() || last->first != net_idx) {
      last = map.emplace_hint(next, net_idx, std::move(results[slot]));
      continue;
    }
    auto& result = last->second;
    result.reserve(result.size() + results[slot].size());
    for (auto& segment : results[slot])
      result.push_back(std::move(segment));
  }
}

void GlobalRouter::reportDetourStat(const std::string& stage)
{
  const GridMap<PlanarRect>& gcell_map = RTDM.getDatabase().get_gcell_map();
  int32_t micron_dbu = RTDM.getDatabase().get_micron_dbu();
  const int num_threads = routingThreadCount();
  std::vector<std::pair<int32_t, double>> lengths(net_list_.size());
#pragma omp parallel for schedule(dynamic, 256) num_threads(num_threads) if (num_threads > 1)
  for (size_t i = 0; i < net_list_.size(); ++i) {
    const auto& net = net_list_[i];
    lengths[i] = {net.get_origin_net()->get_net_idx(), getRoutedLength(net, gcell_map, micron_dbu)};
  }
  std::erase_if(lengths, [](const auto& entry) { return entry.second <= 0.0; });
  const auto less = [](const auto& a, const auto& b) { return a.first < b.first; };
  if (!std::is_sorted(lengths.begin(), lengths.end(), less))
    std::stable_sort(lengths.begin(), lengths.end(), less);
  // For duplicate net indices, retain the last positive length.
  const auto unique_end = std::unique(lengths.rbegin(), lengths.rend(), [](const auto& a, const auto& b) { return a.first == b.first; });
  const auto ordered = std::span<const std::pair<int32_t, double>>(lengths).last(unique_end - lengths.rbegin());
  DetourStat::reportLengths(ordered, RTDM.getDatabase().get_net_steiner_length_map(), RTDM.getDatabase().get_net_list(), stage);
}

bool GlobalRouter::reportAndCheckRoutingOverflow() const
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();

  double total_supply = 0.0;
  double total_demand = 0.0;
  double total_overflow = 0.0;
  double max_overflow = 0.0;
  int32_t overflow_edge_num = 0;

  fort::char_table summary_table;
  summary_table.set_cell_text_align(fort::text_align::right);
  summary_table << fort::header << "routing"
                << "supply"
                << "demand"
                << "overflow"
                << "max_overflow"
                << "overflow_edge" << fort::endr;

  for (int32_t layer_idx = grid_graph_.getBottomLayerIdx(); layer_idx <= grid_graph_.getTopLayerIdx(); layer_idx++) {
    GRLayerUsage layer_usage = grid_graph_.getLayerUsage(layer_idx);
    summary_table << routing_layer_list[layer_idx].get_layer_name() << layer_usage.supply << layer_usage.demand << layer_usage.overflow
                  << layer_usage.max_overflow << layer_usage.overflow_edge_num << fort::endr;
    total_supply += layer_usage.supply;
    total_demand += layer_usage.demand;
    total_overflow += layer_usage.overflow;
    max_overflow = std::max(max_overflow, layer_usage.max_overflow);
    overflow_edge_num += layer_usage.overflow_edge_num;
  }
  summary_table << fort::header << "Total" << total_supply << total_demand << total_overflow << max_overflow << overflow_edge_num << fort::endr;

  RTUTIL.printTableList({summary_table});
  return true;
}

void GlobalRouter::reportSupplyReserve(const std::string& stage) const
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();

  double total_raw_supply = 0.0;
  double total_blocked_demand = 0.0;
  double total_reserved_supply = 0.0;
  double total_usable_supply = 0.0;
  int32_t total_reserved_edge_num = 0;

  fort::char_table reserve_table;
  reserve_table.set_cell_text_align(fort::text_align::right);
  reserve_table << fort::header << "routing"
                << "raw_supply"
                << "blocked"
                << "reserved"
                << "usable"
                << "reserved_edge" << fort::endr;

  for (int32_t layer_idx = grid_graph_.getBottomLayerIdx(); layer_idx <= grid_graph_.getTopLayerIdx(); layer_idx++) {
    GRLayerUsage layer_usage = grid_graph_.getLayerUsage(layer_idx);
    reserve_table << routing_layer_list[layer_idx].get_layer_name() << layer_usage.raw_supply << layer_usage.blocked_demand << layer_usage.reserved_supply
                  << layer_usage.supply << layer_usage.reserved_edge_num << fort::endr;
    total_raw_supply += layer_usage.raw_supply;
    total_blocked_demand += layer_usage.blocked_demand;
    total_reserved_supply += layer_usage.reserved_supply;
    total_usable_supply += layer_usage.supply;
    total_reserved_edge_num += layer_usage.reserved_edge_num;
  }
  reserve_table << fort::header << "Total" << total_raw_supply << total_blocked_demand << total_reserved_supply << total_usable_supply
                << total_reserved_edge_num << fort::endr;

  RTUTIL.printTableList({reserve_table});
  RTLOG.info(Loc::current(), stage, ": raw supply ", total_raw_supply, ", blocked ", total_blocked_demand, ", reserved ", total_reserved_supply, ", usable ",
             total_usable_supply, ", reserved edge num ", total_reserved_edge_num);
}

bool GlobalRouter::isLayerInRange(int32_t layer_idx) const
{
  return layer_idx >= grid_graph_.getBottomLayerIdx() && layer_idx <= grid_graph_.getTopLayerIdx();
}

void GlobalRouter::debugPlot(const std::string& flag) const
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  Die& die = RTDM.getDatabase().get_die();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();

  int32_t point_size = 5;

  GPGDS gp_gds;

  // base_region
  {
    GPStruct base_region_struct("base_region");
    GPBoundary gp_boundary;
    gp_boundary.set_layer_idx(0);
    gp_boundary.set_data_type(0);
    gp_boundary.set_rect(die.get_real_rect());
    base_region_struct.push(gp_boundary);
    gp_gds.addStruct(base_region_struct);
  }

  // gcell_axis
  {
    GPStruct gcell_axis_struct("gcell_axis");
    std::vector<int32_t> gcell_x_list = RTUTIL.getScaleList(die.get_real_ll_x(), die.get_real_ur_x(), gcell_axis.get_x_grid_list());
    std::vector<int32_t> gcell_y_list = RTUTIL.getScaleList(die.get_real_ll_y(), die.get_real_ur_y(), gcell_axis.get_y_grid_list());
    for (int32_t x : gcell_x_list) {
      GPPath gp_path;
      gp_path.set_layer_idx(0);
      gp_path.set_data_type(1);
      gp_path.set_segment(x, die.get_real_ll_y(), x, die.get_real_ur_y());
      gcell_axis_struct.push(gp_path);
    }
    for (int32_t y : gcell_y_list) {
      GPPath gp_path;
      gp_path.set_layer_idx(0);
      gp_path.set_data_type(1);
      gp_path.set_segment(die.get_real_ll_x(), y, die.get_real_ur_x(), y);
      gcell_axis_struct.push(gp_path);
    }
    gp_gds.addStruct(gcell_axis_struct);
  }

  // track_axis
  {
    GPStruct track_axis_struct("track_axis_struct");
    for (RoutingLayer& routing_layer : routing_layer_list) {
      if (!isLayerInRange(routing_layer.get_layer_idx())) {
        continue;
      }
      std::vector<int32_t> x_list = RTUTIL.getScaleList(die.get_real_ll_x(), die.get_real_ur_x(), routing_layer.getXTrackGridList());
      std::vector<int32_t> y_list = RTUTIL.getScaleList(die.get_real_ll_y(), die.get_real_ur_y(), routing_layer.getYTrackGridList());
      for (int32_t x : x_list) {
        GPPath gp_path;
        gp_path.set_data_type(static_cast<int32_t>(GPDataType::kAxis));
        gp_path.set_segment(x, die.get_real_ll_y(), x, die.get_real_ur_y());
        gp_path.set_layer_idx(RTGP.getGDSIdxByRouting(routing_layer.get_layer_idx()));
        track_axis_struct.push(gp_path);
      }
      for (int32_t y : y_list) {
        GPPath gp_path;
        gp_path.set_data_type(static_cast<int32_t>(GPDataType::kAxis));
        gp_path.set_segment(die.get_real_ll_x(), y, die.get_real_ur_x(), y);
        gp_path.set_layer_idx(RTGP.getGDSIdxByRouting(routing_layer.get_layer_idx()));
        track_axis_struct.push(gp_path);
      }
    }
    gp_gds.addStruct(track_axis_struct);
  }

  // fixed_rect
  auto& type_layer_fixed_rect_rtree_map = RTDM.getDatabase().get_type_layer_fixed_rect_rtree_map();
  for (bool is_routing : {false, true}) {
    for (auto& [layer_idx, fixed_rect_rtree] : type_layer_fixed_rect_rtree_map[is_routing]) {
      if (!isLayerInRange(layer_idx)) {
        continue;
      }
      std::map<int32_t, GPStruct> net_fixed_rect_struct_map;
      for (const auto& [rect, net_fixed_rect] : fixed_rect_rtree) {
        auto [net_idx, fixed_rect] = net_fixed_rect;
        auto struct_iter = net_fixed_rect_struct_map.try_emplace(net_idx, RTUTIL.getString("fixed_rect(net_", net_idx, ")")).first;
        GPBoundary gp_boundary;
        gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kShape));
        gp_boundary.set_rect(fixed_rect->get_real_rect());
        gp_boundary.set_layer_idx(is_routing ? RTGP.getGDSIdxByRouting(layer_idx) : RTGP.getGDSIdxByCut(layer_idx));
        struct_iter->second.push(gp_boundary);
      }
      for (auto& [net_idx, fixed_rect_struct] : net_fixed_rect_struct_map) {
        gp_gds.addStruct(fixed_rect_struct);
      }
    }
  }

  // access_point
  for (auto& [net_idx, access_point_set] : RTDM.getNetAccessPointMap(die)) {
    GPStruct access_point_struct(RTUTIL.getString("access_point(net_", net_idx, ")"));
    for (AccessPoint* access_point : access_point_set) {
      if (!isLayerInRange(access_point->get_layer_idx())) {
        continue;
      }
      int32_t x = access_point->get_real_x();
      int32_t y = access_point->get_real_y();

      GPBoundary access_point_boundary;
      access_point_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(access_point->get_layer_idx()));
      access_point_boundary.set_data_type(static_cast<int32_t>(GPDataType::kAccessPoint));
      access_point_boundary.set_rect(x - point_size, y - point_size, x + point_size, y + point_size);
      access_point_struct.push(access_point_boundary);
    }
    gp_gds.addStruct(access_point_struct);
  }

  // global_result
  for (auto& [net_idx, segment_set] : RTDM.getNetGlobalResultMap(die)) {
    GPStruct global_result_struct(RTUTIL.getString("global_result(net_", net_idx, ")"));
    for (Segment<LayerCoord>& segment_value : segment_set) {
      Segment<LayerCoord>* segment = &segment_value;
      for (NetShape& net_shape : RTDM.getNetGlobalShapeList(net_idx, *segment)) {
        if (!isLayerInRange(net_shape.get_layer_idx())) {
          continue;
        }
        GPBoundary gp_boundary;
        gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kGlobalPath));
        gp_boundary.set_rect(net_shape.get_rect());
        if (net_shape.get_is_routing()) {
          gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(net_shape.get_layer_idx()));
        } else {
          gp_boundary.set_layer_idx(RTGP.getGDSIdxByCut(net_shape.get_layer_idx()));
        }
        global_result_struct.push(gp_boundary);
      }
    }
    gp_gds.addStruct(global_result_struct);
  }

  // edge_info
  {
    GPStruct edge_info_struct("edge_info");
    for (int32_t layer_idx = grid_graph_.getBottomLayerIdx(); layer_idx <= grid_graph_.getTopLayerIdx(); layer_idx++) {
      const GridMap<GRWireEdge>& edge_map = grid_graph_.getEdgeMap(layer_idx);
      bool is_horizontal = grid_graph_.isHorizontalLayer(layer_idx);
      int32_t info_data_type = static_cast<int32_t>(is_horizontal ? GPDataType::kHEdgeInfo : GPDataType::kVEdgeInfo);
      for (int32_t x = 0; x < edge_map.get_x_size(); x++) {
        for (int32_t y = 0; y < edge_map.get_y_size(); y++) {
          const GRWireEdge& edge = edge_map[x][y];
          PlanarCoord first_grid_coord(x, y);
          PlanarCoord second_grid_coord = is_horizontal ? PlanarCoord(x + 1, y) : PlanarCoord(x, y + 1);
          PlanarRect first_gcell_rect = RTUTIL.getRealRectByGCell(first_grid_coord, gcell_axis);
          PlanarRect second_gcell_rect = RTUTIL.getRealRectByGCell(second_grid_coord, gcell_axis);
          PlanarCoord first_coord = first_gcell_rect.getMidPoint();
          PlanarCoord second_coord = second_gcell_rect.getMidPoint();
          PlanarRect edge_rect = is_horizontal
                                     ? PlanarRect(first_coord.get_x(), first_gcell_rect.get_ll_y(), second_coord.get_x(), first_gcell_rect.get_ur_y())
                                     : PlanarRect(first_gcell_rect.get_ll_x(), first_coord.get_y(), first_gcell_rect.get_ur_x(), second_coord.get_y());

          GPBoundary gp_boundary;
          gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(layer_idx));
          gp_boundary.set_data_type(info_data_type);
          gp_boundary.set_rect(edge_rect);
          edge_info_struct.push(gp_boundary);

          std::vector<std::string> info_line_list;
          info_line_list.push_back(
              RTUTIL.getString(is_horizontal ? "H" : "V", " (", x, ",", y, ")-(", second_grid_coord.get_x(), ",", second_grid_coord.get_y(), ")"));
          info_line_list.push_back(RTUTIL.getString("overflow: ", edge.getOverflow(), ", supply: ", edge.getUsableSupply(), ", demand: ", edge.getDemand()));
          info_line_list.push_back(RTUTIL.getString("fixed_demand: ", edge.getFixedDemand()));
          info_line_list.push_back(RTUTIL.getString("blocked: ", edge.blocked_demand, ", reserved: ", edge.reserved_supply));
          int32_t line_spacing = std::max(1, edge_rect.getYSpan() / 8);
          int32_t text_y = edge_rect.get_ur_y();
          for (const std::string& info_line : info_line_list) {
            text_y -= line_spacing;
            GPText gp_text;
            gp_text.set_coord(edge_rect.get_ll_x(), text_y);
            gp_text.set_text_type(info_data_type);
            gp_text.set_message(info_line);
            gp_text.set_layer_idx(RTGP.getGDSIdxByRouting(layer_idx));
            gp_text.set_presentation(GPTextPresentation::kLeftMiddle);
            edge_info_struct.push(gp_text);
          }
        }
      }
    }
    gp_gds.addStruct(edge_info_struct);
  }

  // overflow
  {
    GPStruct overflow_struct("overflow");
    for (int32_t layer_idx = grid_graph_.getBottomLayerIdx(); layer_idx <= grid_graph_.getTopLayerIdx(); layer_idx++) {
      const GridMap<GRWireEdge>& edge_map = grid_graph_.getEdgeMap(layer_idx);
      bool is_horizontal = grid_graph_.isHorizontalLayer(layer_idx);
      for (int32_t x = 0; x < edge_map.get_x_size(); x++) {
        for (int32_t y = 0; y < edge_map.get_y_size(); y++) {
          const GRWireEdge& edge = edge_map[x][y];
          if (edge.getOverflow() <= GRParams::kEpsilon) {
            continue;
          }
          PlanarRect first_gcell_rect = RTUTIL.getRealRectByGCell(PlanarCoord(x, y), gcell_axis);
          PlanarCoord first_coord = first_gcell_rect.getMidPoint();
          PlanarCoord second_grid_coord = is_horizontal ? PlanarCoord(x + 1, y) : PlanarCoord(x, y + 1);
          PlanarCoord second_coord = RTUTIL.getRealRectByGCell(second_grid_coord, gcell_axis).getMidPoint();

          GPPath gp_path;
          gp_path.set_data_type(static_cast<int32_t>(GPDataType::kOverflow));
          gp_path.set_layer_idx(RTGP.getGDSIdxByRouting(layer_idx));
          gp_path.set_width(point_size);
          gp_path.set_segment(first_coord, second_coord);
          overflow_struct.push(gp_path);
        }
      }
    }
    gp_gds.addStruct(overflow_struct);
  }

  std::string gr_temp_directory_path = RTUTIL.getString(RTDM.getConfig().temp_directory_path, "global_router/");
  RTUTIL.createDir(gr_temp_directory_path);
  std::string gds_file_path = RTUTIL.getString(gr_temp_directory_path, flag, "_gr_model.gds");
  RTGP.plot(gp_gds, gds_file_path);
  RTLOG.info(Loc::current(), "GR debug GDS: ", gds_file_path);
}

void GlobalRouter::debugExport(const std::string& flag) const
{
  std::string gr_temp_directory_path = RTUTIL.getString(RTDM.getConfig().temp_directory_path, "global_router/");
  RTUTIL.createDir(gr_temp_directory_path);
  std::string snapshot_path = RTUTIL.getString(gr_temp_directory_path, flag, "_gr_snapshot");
  try {
    GRSnapshotWriter writer(grid_graph_, net_list_, params_);
    writer.write(snapshot_path, flag);
  } catch (const std::exception& error) {
    RTLOG.error(Loc::current(), "Failed to export GR snapshot: ", error.what());
  }
  RTLOG.info(Loc::current(), "GR debug snapshot: ", snapshot_path);
}

}  // namespace irt
