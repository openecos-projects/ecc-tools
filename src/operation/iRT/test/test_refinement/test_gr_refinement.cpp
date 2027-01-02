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
#include <omp.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "DataManager.hpp"
#include "GRCost.hpp"
#include "GRTreeBuilder.hpp"
#include "GlobalRouter.hpp"
#include "Logger.hpp"
#include "Net.hpp"
#include "RTInterface.hpp"
#include "ScaleGrid.hpp"
#include "flute3/flute.h"
#include "idm.h"
#include "refinement/GRRefinement.hpp"

namespace irt {

struct GlobalRouterTestAccess
{
  static void upload(std::vector<GRNet> nets)
  {
    GlobalRouter router;
    router.net_list_ = std::move(nets);
    router.uploadGRResult();
  }

  static void checkOverflowRerouteCheckpoint(const std::filesystem::path& directory)
  {
    GlobalRouter without_maze;
    GlobalRouter probe;
    GlobalRouter routed;
    GlobalRouter restored;
    for (auto* router : {&without_maze, &probe, &routed, &restored}) {
      router->params_.enable_supply_trial = false;
      router->params_.max_detour_offset = 0;
    }
    without_maze.initGridGraph();
    without_maze.analyzeSupply();
    without_maze.initNetList();
    without_maze.trialRouteReserveSupply();
    without_maze.patternRoute("");
    without_maze.detourRoute();
    assert(without_maze.grid_graph_.getTotalOverflow() > GRParams::kEpsilon);
    assert(without_maze.pattern_failed_net_idx_list_.empty());
    without_maze.fallbackRoute();
    without_maze.cleanupDetourNets();
    const double skipped_overflow = without_maze.grid_graph_.getTotalOverflow();
    assert(skipped_overflow > GRParams::kEpsilon);
    assert(probe.route({}, false, true, true));
    assert(probe.grid_graph_.getTotalOverflow() == skipped_overflow);

    if (!routed.route(directory, false, true) || !restored.route(directory, true, true)) {
      throw std::runtime_error("Base GR checkpoint round trip failed");
    }
    const double saved_overflow = restored.grid_graph_.getTotalOverflow();
    if (saved_overflow >= skipped_overflow - GRParams::kEpsilon || saved_overflow != routed.grid_graph_.getTotalOverflow()) {
      throw std::runtime_error("Base GR checkpoint did not preserve the maze overflow reduction");
    }
  }

  template <class Capture>
  static void run(GRGridGraph grid, double via_demand, Capture capture)
  {
    GlobalRouter router;
    router.grid_graph_ = std::move(grid);
    router.maze_workspace_.init(router.grid_graph_.getXSize(), router.grid_graph_.getYSize());
    router.params_.via_demand = via_demand;
    router.params_.maze_detour_ratio_free = 1.0;
    router.params_.maze_detour_ratio_reweight_start = 1.0;
    router.params_.cleanup_min_excess_length = 0.0;
    router.params_.trial_smooth_radius = 1;
    router.initNetList();

    auto snapshot = [&] { capture(router.grid_graph_, router.net_list_, router.pattern_failed_net_idx_list_, router.unrouted_net_idx_list_); };
    router.trialRouteReserveSupply();
    snapshot();
    router.params_.enable_layer_balance = true;
    router.params_.trial_usage_prior = &router.supply_trial_;
    router.patternRoute("");
    assert(router.pattern_failed_net_idx_list_.size() >= 2);
    assert(router.grid_graph_.getTotalOverflow() > 0.0);
    snapshot();
    router.params_.trial_usage_prior = nullptr;
    const auto detour_grid = GRDetourGrid::build(router.grid_graph_);
    assert(std::any_of(router.net_list_.begin(), router.net_list_.end(), [&](const GRNet& net) {
      if (!net.hasOverflow(router.grid_graph_)) {
        return false;
      }
      GRDemandOverride demand;
      demand.initRipup(router.grid_graph_, net, router.params_, net.get_tree());
      GRParams local_params = router.params_;
      local_params.demand_override = &demand;
      GRTree tree;
      bool shifted = false;
      return buildDetourTree(net, router.grid_graph_, local_params, detour_grid, tree, shifted) && shifted;
    }));
    router.detourRoute();
    snapshot();
    assert(std::any_of(router.pattern_failed_net_idx_list_.begin(), router.pattern_failed_net_idx_list_.end(), [&](size_t i) {
      return router.buildMazeCandidate(router.net_list_[i], router.params_, router.maze_workspace_).reweighted.has_value();
    }));
    router.mazeRouteFailedNets();
    assert(router.unrouted_net_idx_list_.empty());
    snapshot();
    router.mazeRerouteOverflowNets();
    snapshot();
    // Seed cleanup during overflow, including a short route made eligible by its low reference length.
    std::vector<std::pair<size_t, double>> cleanup_lengths;
    for (size_t i = 0; i < router.net_list_.size(); ++i) {
      auto& net = router.net_list_[i];
      if (net.get_origin_net()->get_net_idx() < 80) {
        continue;
      }
      const PlanarCoord first = net.get_pin_list().front().grid_coord;
      const PlanarCoord last = net.get_pin_list().back().grid_coord;
      const bool force_escape = net.get_origin_net()->get_net_idx() == 80;
      const bool keep_short = net.get_origin_net()->get_net_idx() == 84;
      const int detour_y = first.get_y() + (keep_short ? 0 : force_escape ? 26 : 6);
      GRTree tree;
      const std::vector<std::vector<PlanarCoord>> paths
          = keep_short ? std::vector<std::vector<PlanarCoord>>{{first, last}}
                       : std::vector<std::vector<PlanarCoord>>{{first, {first.get_x(), detour_y}, {last.get_x(), detour_y}, last}};
      assert(buildTreeFromPaths(net, router.grid_graph_, router.params_, paths, tree));
      net.ripupUsage(router.grid_graph_, router.params_, net.get_tree());
      net.commitUsage(router.grid_graph_, router.params_, tree);
      net.set_tree(std::move(tree));
      assert(!net.hasOverflow(router.grid_graph_));
      cleanup_lengths.emplace_back(i, router.maze_cost_context_.getTreeLength(net.get_tree()));
    }
    assert(cleanup_lengths.size() == 5);
    snapshot();
    router.cleanupDetourNets();
    for (const auto& [i, old_length] : cleanup_lengths) {
      const auto& net = router.net_list_[i];
      if (net.get_origin_net()->get_net_idx() == 84) {
        assert(router.maze_cost_context_.getTreeLength(net.get_tree()) == old_length);
        continue;
      }
      assert(router.maze_cost_context_.getTreeLength(net.get_tree()) < old_length);
      if (net.get_origin_net()->get_net_idx() == 80) {
        assert(std::any_of(net.get_tree().wire_list.begin(), net.get_tree().wire_list.end(),
                           [](const GRWireSegment& wire) { return std::min(wire.first.get_y(), wire.second.get_y()) < 14; }));
      }
    }
    snapshot();
  }

  template <class Capture>
  static void runFailedMaze(GRGridGraph grid, Capture capture)
  {
    GlobalRouter router;
    router.grid_graph_ = std::move(grid);
    router.maze_workspace_.init(router.grid_graph_.getXSize(), router.grid_graph_.getYSize());
    router.initNetList();
    router.pattern_failed_net_idx_list_.resize(router.net_list_.size());
    std::iota(router.pattern_failed_net_idx_list_.begin(), router.pattern_failed_net_idx_list_.end(), size_t{0});
    router.mazeRouteFailedNets();
    assert(router.unrouted_net_idx_list_.empty());
    capture(router.grid_graph_, router.net_list_);
  }

  static bool runPreservedGuides(const std::unordered_map<std::string, GRTree>& preserved, double& out_overflow)
  {
    GlobalRouter router;
    router.params_.enable_supply_trial = false;
    const bool ok = router.routeWithPreservedGuides(preserved);
    out_overflow = router.grid_graph_.getTotalOverflow();
    return ok;
  }
};

}  // namespace irt

namespace {

using namespace irt;

void assertSameTree(const GRTree& serial, const GRTree& parallel)
{
  assert(serial.wire_list.size() == parallel.wire_list.size());
  assert(serial.via_list.size() == parallel.via_list.size());
  for (size_t i = 0; i < serial.wire_list.size(); ++i) {
    assert(serial.wire_list[i].first == parallel.wire_list[i].first);
    assert(serial.wire_list[i].second == parallel.wire_list[i].second);
  }
  for (size_t i = 0; i < serial.via_list.size(); ++i) {
    assert(serial.via_list[i].coord == parallel.via_list[i].coord);
    assert(serial.via_list[i].bottom_layer_idx == parallel.via_list[i].bottom_layer_idx);
    assert(serial.via_list[i].top_layer_idx == parallel.via_list[i].top_layer_idx);
  }
}

void testBaseGlobalRouterThreadParity()
{
  Logger::initInst();
  DataManager::initInst();
  Flute::readLUT();
  auto& db = RTDM.getDatabase();
  constexpr int x_size = 182;
  constexpr int y_size = 182;
  auto scale = [](int size) {
    ScaleGrid grid;
    grid.set_step_length(1000);
    grid.set_step_num(size);
    grid.set_end_line(size * 1000);
    return grid;
  };
  db.set_micron_dbu(1000);
  db.get_gcell_axis().set_x_grid_list({scale(x_size)});
  db.get_gcell_axis().set_y_grid_list({scale(y_size)});
  db.get_routing_layer_list().resize(3);
  for (auto& layer : db.get_routing_layer_list()) {
    auto pitch = scale(10);
    pitch.set_step_length(1);
    pitch.set_end_line(10);
    layer.get_track_axis().set_x_grid_list({pitch});
  }
  db.get_gcell_map().init(x_size, y_size);
  GRGridGraph grid;
  grid.init({x_size, y_size, 3, 0, 2, {true, false, true}});
  for (int x = 0; x < x_size; ++x) {
    for (int y = 0; y < y_size; ++y) {
      db.get_gcell_map()[x][y] = PlanarRect(1000 * x, 1000 * y, 1000 * (x + 1), 1000 * (y + 1));
      for (int layer = 0; layer < 3; ++layer) {
        const GRWireEdgeId edge{x, y, layer};
        if (grid.hasWireEdge(edge)) {
          const bool blocked = layer != 1 && (((x == 12 || x == 76) && (y == 16 || y == 72)) || (x == 42 && y >= 14 && y < 56));
          grid.setSupply(edge, blocked ? 0 : 2, 0);
        }
      }
    }
  }
  auto& nets = db.get_net_list();
  for (int repeat = 0; repeat < 20; ++repeat) {
    for (int group = 0; group < 4; ++group) {
      const int x = 8 + (group % 2) * 64;
      const int y = 16 + (group / 2) * 56 + (repeat >= 12 ? 6 : 0);
      const int idx = static_cast<int>(nets.size());
      Net& net = nets.emplace_back();
      net.set_net_idx(idx);
      net.set_net_name("parity_" + std::to_string(idx));
      std::vector<PlanarCoord> coords{{x, y}, {x + 10, y + (repeat < 2 || repeat >= 12 ? 0 : 2)}};
      if (repeat >= 12) {
        coords.emplace_back(x + 3, y + 4);
      }
      BoundingBox bbox;
      bbox.set_grid_rect(PlanarRect(x, y, x + 10, coords.back().get_y()));
      bbox.set_real_rect(PlanarRect(1000 * x, 1000 * y, 1000 * (x + 10), 1000 * coords.back().get_y()));
      net.set_bounding_box(bbox);
      for (size_t i = 0; i < coords.size(); ++i) {
        auto& ap = net.get_pin_list().emplace_back().get_access_point();
        ap.set_grid_coord(coords[i]);
        ap.set_real_coord(1000 * coords[i].get_x() + 500, 1000 * coords[i].get_y() + 500);
        ap.set_layer_idx(static_cast<int32_t>(i));
      }
      db.get_net_steiner_length_map().emplace(idx, repeat < 2 ? 10.0 : 11.0);
    }
  }

  for (int group : {0, 1, 2, 3, 1}) {
    const int x = 38 + 64 * (group % 2);
    const int y = 30 + 56 * (group / 2);
    const int idx = static_cast<int>(nets.size());
    auto& net = nets.emplace_back();
    net.set_net_idx(idx);
    net.set_net_name("cleanup_" + std::to_string(group));
    BoundingBox bbox;
    bbox.set_grid_rect(PlanarRect(x, y, x + 9, y));
    bbox.set_real_rect(PlanarRect(1000 * x, 1000 * y, 1000 * (x + 9), 1000 * y));
    net.set_bounding_box(bbox);
    for (int pin_x : {x, x + 9}) {
      auto& ap = net.get_pin_list().emplace_back().get_access_point();
      ap.set_grid_coord(pin_x, y);
      ap.set_real_coord(1000 * pin_x + 500, 1000 * y + 500);
      ap.set_layer_idx(0);
    }
    db.get_net_steiner_length_map().emplace(idx, idx == 84 ? 4.5 : 9.0);
  }

  struct Snapshot
  {
    std::vector<int32_t> net_order;
    std::vector<GRTree> trees;
    std::vector<size_t> failed;
    std::vector<size_t> unrouted;
    std::vector<uint64_t> edge_bits;
  };
  const int previous_threads = omp_get_max_threads();
  for (double via_demand : {0.17, 0.5}) {
    auto run = [&](int threads) {
      RTDM.getConfig().thread_number = threads;
      omp_set_num_threads(threads);
      std::vector<Snapshot> stages;
      GlobalRouterTestAccess::run(
          grid, via_demand,
          [&](const GRGridGraph& live, const std::vector<GRNet>& routed, const std::vector<size_t>& failed, const std::vector<size_t>& unrouted) {
            auto& stage = stages.emplace_back();
            stage.failed = failed;
            stage.unrouted = unrouted;
            for (const auto& net : routed) {
              stage.net_order.push_back(net.get_origin_net()->get_net_idx());
              stage.trees.push_back(net.get_tree());
            }
            for (int layer = 0; layer < live.getLayerNum(); ++layer) {
              const auto& edges = live.getEdgeMap(layer);
              for (int x = 0; x < edges.get_x_size(); ++x) {
                for (int y = 0; y < edges.get_y_size(); ++y) {
                  const auto& edge = edges[x][y];
                  for (double value : {edge.routing_demand, edge.getOverflow(), edge.reserved_supply, edge.history_cost}) {
                    stage.edge_bits.push_back(std::bit_cast<uint64_t>(value));
                  }
                }
              }
            }
          });
      return stages;
    };
    const auto serial = run(1);
    const auto parallel = run(8);
    assert(serial.size() == parallel.size());
    for (size_t i = 0; i < serial.size(); ++i) {
      assert(serial[i].edge_bits == parallel[i].edge_bits);
      assert(serial[i].net_order == parallel[i].net_order);
      assert(serial[i].failed == parallel[i].failed && serial[i].unrouted == parallel[i].unrouted);
      for (size_t j = 0; j < serial[i].trees.size(); ++j) {
        assertSameTree(serial[i].trees[j], parallel[i].trees[j]);
      }
    }
  }

  // Empty entries exercise large-design live batches with only two nets searching a saturated route.
  RTDM.getConfig().thread_number = 1;
  grid.setSupply({12, 16, 0}, 2, 0);
  GRParams params;
  std::vector<GRNet> mega_nets(2);
  for (size_t i = 0; i < mega_nets.size(); ++i) {
    auto& net = mega_nets[i];
    net.init(nets[i * 4], grid);
    GRTree tree;
    buildDirectTree(net, grid, tree);
    net.commitUsage(grid, params, tree);
    net.set_tree(std::move(tree));
  }
  {
    const GRGlobalRisk risk(grid, params, mega_nets);
    assert(risk.priority(0, true) > GRParams::kEpsilon && risk.priority(1, true) > GRParams::kEpsilon);
  }
  GRMazeCostContext cost_context;
  cost_context.init(db.get_gcell_map(), db.get_micron_dbu(), mega_nets, db.get_net_steiner_length_map());
  GRMazeWorkspace maze;
  maze.init(grid.getXSize(), grid.getYSize());
  mega_nets.resize(kGRMegaNetThreshold + 1);
  assert(grIsMegaScale(mega_nets.size(), grid));
  assert(!grIsMegaScale(2, grid));
  {
    GRGridGraph large_grid;
    large_grid.init(GRGridShape{501, 500, 2, 0, 1, {true, false}});
    assert(grIsMegaScale(2, large_grid));
  }
  refineGR(grid, mega_nets, params, cost_context, maze);
  for (size_t i = 0; i < 2; ++i) {
    assert(grTreeConnected(mega_nets[i].get_pin_list(), mega_nets[i].get_tree()));
  }

  omp_set_num_threads(previous_threads);
  Flute::deleteLUT();
  DataManager::destroyInst();
  Logger::destroyInst();
  std::cout << "PASS: Base global routing is bit-identical with 1 and 8 threads\n";
}

void writeRoutingFixtureLef(const std::filesystem::path& lef)
{
  std::ofstream(lef) << R"(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
UNITS DATABASE MICRONS 1000 ; END UNITS
MANUFACTURINGGRID 0.001 ;
LAYER M1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 2 ; OFFSET 0 ; WIDTH 1 ; SPACING 1 ; END M1
LAYER V1 TYPE CUT ; SPACING 0.1 ; END V1
LAYER M2 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 2 ; OFFSET 0 ; WIDTH 1 ; SPACING 1 ; END M2
VIA V12 DEFAULT
  LAYER M1 ; RECT -0.5 -0.5 0.5 0.5 ;
  LAYER V1 ; RECT -0.1 -0.1 0.1 0.1 ;
  LAYER M2 ; RECT -0.5 -0.5 0.5 0.5 ;
END V12
SITE CORE CLASS CORE ; SIZE 1 BY 1 ; SYMMETRY X Y ; END CORE
END LIBRARY
)";
}

void testDirtyNetStaleRouting(const std::filesystem::path& work)
{
  const auto lef = work / "eco.lef";
  const auto def = work / "eco.def";
  const auto dirty_nets_file = work / "dirty_nets.txt";
  writeRoutingFixtureLef(lef);
  std::ofstream(dirty_nets_file) << "dirty\n";
  std::ofstream(def) << R"(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN dirty_net_eco ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 500000 500000 ) ;
ROW ROW0 CORE 0 0 N DO 500 BY 1 STEP 1000 0 ;
TRACKS X 2000 DO 249 STEP 2000 LAYER M1 M2 ;
TRACKS Y 2000 DO 249 STEP 2000 LAYER M1 M2 ;
COMPONENTS 0 ; END COMPONENTS
PINS 3 ;
- A + NET dirty + DIRECTION INPUT + USE SIGNAL + LAYER M1 ( -500 -500 ) ( 500 500 ) + PLACED ( 76000 256000 ) N ;
- B + NET clean + DIRECTION INPUT + USE SIGNAL + LAYER M1 ( -500 -500 ) ( 500 500 ) + PLACED ( 76000 128000 ) N ;
- C + NET clean + DIRECTION OUTPUT + USE SIGNAL + LAYER M1 ( -500 -500 ) ( 500 500 ) + PLACED ( 406000 128000 ) N ;
END PINS
NETS 2 ;
- dirty ( PIN A ) + USE SIGNAL + ROUTED M1 ( 76000 256000 ) ( 406000 * ) ;
- clean ( PIN B ) ( PIN C ) + USE SIGNAL + ROUTED M1 ( 76000 128000 ) ( 406000 * ) ;
END NETS
END DESIGN
)";
  if (!dmInst->readLef({lef.string()}, true) || !dmInst->readDef(def.string())) {
    throw std::runtime_error("Cannot load dirty-net ECO fixture");
  }
  auto* nets = dmInst->get_idb_def_service()->get_design()->get_net_list();
  const auto& dirty_wires = nets->find_net("dirty")->get_wire_list()->get_wire_list();
  const auto& clean_wires = nets->find_net("clean")->get_wire_list()->get_wire_list();
  assert(dirty_wires.size() == 1 && dirty_wires.front()->get_wire_statement() == idb::IdbWiringStatement::kRouted);
  assert(clean_wires.size() == 1 && clean_wires.front()->get_wire_statement() == idb::IdbWiringStatement::kRouted);

  const auto probe = [] { RTI.checkGlobalRouteRegions({{190000, 170000, 310000, 320000}}); };
  try {
    probe();
    throw std::runtime_error("Regional check accepted an uninitialized RT session");
  } catch (const std::invalid_argument&) {
    throw;
  } catch (const std::logic_error&) {
  }

  unsetenv("ECC_RT_CHECKPOINT_DIR");
  unsetenv("ECC_RT_RESUME_FROM");
  unsetenv("ECC_RT_STOP_AFTER");
  if (setenv("ECC_RT_DIRTY_NETS_FILE", dirty_nets_file.c_str(), 1) != 0) {
    throw std::runtime_error("Cannot set ECC_RT_DIRTY_NETS_FILE");
  }
  try {
    const auto init = [&] { RTI.initRT({{"-temp_directory_path", work.string()}, {"-thread_number", 1}}); };
    const auto original_dirty = dirty_wires;
    const auto original_clean = clean_wires;
    init();
    try {
      probe();
      throw std::runtime_error("Regional check accepted dirty-net ECO mode");
    } catch (const std::invalid_argument&) {
    }
    assert(dirty_wires == original_dirty && dirty_wires.front()->get_wire_statement() == idb::IdbWiringStatement::kRouted);
    try {
      RTI.runRT();
      throw std::runtime_error("Routing accepted a session closed by a rejected regional check");
    } catch (const std::logic_error&) {
    }

    const auto& grids = dmInst->get_idb_lef_service()->get_layout()->get_gcell_grid_list()->get_gcell_grid_list();
    const auto original_grids = grids;
    std::ofstream(dirty_nets_file, std::ios::trunc).close();
    init();
    assert(RTDM.getDatabase().get_net_list().empty());
    const bool empty_routed = RTI.runRT();
    RTI.destroyRT();
    assert(empty_routed && dirty_wires == original_dirty && clean_wires == original_clean);
    assert(grids == original_grids);

    // Include a two-pin net so routing reaches checkpoint validation instead of returning early.
    std::ofstream(dirty_nets_file) << "dirty\nclean\n";
    setenv("ECC_RT_STOP_AFTER", "basegr", 1);
    init();
    try {
      RTI.runRT();
      throw std::runtime_error("Dirty-net ECO accepted basegr without a checkpoint directory");
    } catch (const std::invalid_argument&) {
      RTI.destroyRT();
    }
    unsetenv("ECC_RT_STOP_AFTER");
    assert(dirty_wires == original_dirty && dirty_wires.front()->get_wire_statement() == idb::IdbWiringStatement::kRouted);
    assert(clean_wires == original_clean && clean_wires.front()->get_wire_statement() == idb::IdbWiringStatement::kRouted);

    std::ofstream(dirty_nets_file) << "dirty\n";
    init();
    const bool routed = RTI.runRT();
    assert(dirty_wires == original_dirty);
    RTI.destroyRT();
    if (!routed) {
      throw std::runtime_error("Dirty-net ECO routing failed");
    }
  } catch (...) {
    unsetenv("ECC_RT_STOP_AFTER");
    unsetenv("ECC_RT_DIRTY_NETS_FILE");
    throw;
  }
  unsetenv("ECC_RT_DIRTY_NETS_FILE");

  if (!dirty_wires.empty()) {
    throw std::runtime_error("One-pin dirty net retained stale ROUTED wire");
  }
  assert(clean_wires.size() == 1 && clean_wires.front()->get_wire_statement() == idb::IdbWiringStatement::kRouted);
  const auto& segments = clean_wires.front()->get_segment_list();
  assert(segments.size() == 1 && segments.front()->get_layer()->get_name() == "M1");
  const auto& points = segments.front()->get_point_list();
  assert(points.size() == 2);
  assert(points[0]->get_x() == 76000 && points[0]->get_y() == 128000);
  assert(points[1]->get_x() == 406000 && points[1]->get_y() == 128000);
  std::cout << "PASS: Dirty-net ECO removes stale ROUTED wire and preserves the clean route\n";
}

void testFastGRProbe(const std::filesystem::path& work)
{
  const auto lef = work / "probe.lef";
  const auto def = work / "probe.def";
  writeRoutingFixtureLef(lef);
  std::ofstream(def) << R"(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN fast_probe ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 500000 500000 ) ;
ROW ROW0 CORE 0 0 N DO 500 BY 1 STEP 1000 0 ;
TRACKS X 2000 DO 249 STEP 2000 LAYER M1 M2 ;
TRACKS Y 2000 DO 249 STEP 2000 LAYER M1 M2 ;
COMPONENTS 0 ; END COMPONENTS
PINS 2 ;
- A + NET n0 + DIRECTION INPUT + USE SIGNAL + LAYER M1 ( -500 -500 ) ( 500 500 ) + PLACED ( 76000 256000 ) N ;
- B + NET n0 + DIRECTION OUTPUT + USE SIGNAL + LAYER M1 ( -500 -500 ) ( 500 500 ) + PLACED ( 406000 256000 ) N ;
END PINS
BLOCKAGES 1 ;
- LAYER M1 RECT ( 190000 170000 ) ( 310000 320000 ) ;
END BLOCKAGES
NETS 1 ;
- n0 ( PIN A ) ( PIN B ) + USE SIGNAL ;
END NETS
END DESIGN
)";
  unsetenv("ECC_RT_CHECKPOINT_DIR");
  unsetenv("ECC_RT_RESUME_FROM");
  unsetenv("ECC_RT_DIRTY_NETS_FILE");
  setenv("ECC_RT_STOP_AFTER", "basegr", 1);
  if (!dmInst->readLef({lef.string()}, true) || !dmInst->readDef(def.string())) {
    throw std::runtime_error("Cannot load fast GR probe fixture");
  }
  RTI.initRT({{"-temp_directory_path", work.string()}, {"-thread_number", 1}});
  try {
    RTI.runRT();
    throw std::runtime_error("Normal base GR accepted a missing checkpoint directory");
  } catch (const std::invalid_argument&) {
  }
  const auto reports = nlohmann::json::parse(RTI.checkGlobalRouteRegions({{190000, 170000, 310000, 320000}}));
  assert(reports.at(0).at("global_route_gate_passed") == true);
  assert(reports.at(0).at("region_overflow_edges") == 0);
  std::ifstream log(work / "rt.log");
  const std::string stages{std::istreambuf_iterator<char>(log), std::istreambuf_iterator<char>()};
  assert(stages.find("Maze routing pattern-failed nets: 1") != std::string::npos);
  assert(stages.find("GR maze failed signal detour: valid_net=1") != std::string::npos);
  assert(stages.find("GR maze overflow") == std::string::npos);
  assert(stages.find("GR cleanup") == std::string::npos);
  std::cout << "PASS: Fast regional GR routes around blockages without a checkpoint\n";
}

void testBaseGR()
{
  struct CheckpointDirectory
  {
    std::string path = (std::filesystem::temp_directory_path() / "irt-basegr-overflow-XXXXXX").string();
    CheckpointDirectory()
    {
      if (!mkdtemp(path.data())) {
        throw std::runtime_error("Cannot create a base GR checkpoint directory");
      }
    }
    ~CheckpointDirectory()
    {
      std::error_code error;
      std::filesystem::remove_all(path, error);
    }
  } directory;

  Logger::initInst();
  DataManager::initInst();
  const int previous_threads = omp_get_max_threads();
  omp_set_num_threads(1);
  auto& config = RTDM.getConfig();
  config.thread_number = 1;
  config.bottom_routing_layer_idx = 0;
  config.top_routing_layer_idx = 1;
  auto& db = RTDM.getDatabase();
  constexpr int cell_size = 1000;
  constexpr int x_size = 10;
  constexpr int y_size = 3;
  auto scale = [](int step, int count, int start = 0) {
    ScaleGrid axis;
    axis.set_start_line(start);
    axis.set_step_length(step);
    axis.set_step_num(count);
    axis.set_end_line(start + step * count);
    return axis;
  };
  db.set_micron_dbu(cell_size);
  db.get_die().set_real_rect({0, 0, x_size * cell_size, y_size * cell_size});
  db.get_gcell_axis().set_x_grid_list({scale(cell_size, x_size)});
  db.get_gcell_axis().set_y_grid_list({scale(cell_size, y_size)});
  auto& gcells = db.get_gcell_map();
  gcells.init(x_size, y_size);
  for (int x = 0; x < x_size; ++x) {
    for (int y = 0; y < y_size; ++y) {
      gcells[x][y] = {x * cell_size, y * cell_size, (x + 1) * cell_size, (y + 1) * cell_size};
    }
  }
  auto& layers = db.get_routing_layer_list();
  layers.resize(2);
  layers[0].set_prefer_direction(Direction::kHorizontal);
  layers[0].get_track_axis().set_y_grid_list({scale(333, 3 * y_size - 1, 167)});
  layers[1].set_prefer_direction(Direction::kVertical);
  layers[1].get_track_axis().set_x_grid_list({scale(333, 3 * x_size - 1, 167)});
  for (auto& layer : layers) {
    layer.set_min_width(40);
  }
  for (int idx = 0; idx < 3; ++idx) {
    auto& net = db.get_net_list().emplace_back();
    net.set_net_idx(idx);
    net.set_net_name("basegr_overflow_" + std::to_string(idx));
    BoundingBox bbox;
    bbox.set_grid_rect({1, 1, 8, 1});
    bbox.set_real_rect({1500, 1500, 8500, 1500});
    net.set_bounding_box(bbox);
    for (int x : {1, 8}) {
      auto& ap = net.get_pin_list().emplace_back().get_access_point();
      ap.set_grid_coord(x, 1);
      ap.set_real_coord(x * cell_size + cell_size / 2, 1500);
      ap.set_layer_idx(0);
    }
    db.get_net_steiner_length_map().emplace(idx, 7);
  }
  GlobalRouterTestAccess::checkOverflowRerouteCheckpoint(directory.path);
  omp_set_num_threads(previous_threads);
  DataManager::destroyInst();
  Logger::destroyInst();
  std::cout << "PASS: Base GR checkpoint preserves maze overflow reduction\n";
  testDirtyNetStaleRouting(directory.path);
  testFastGRProbe(directory.path);
}

void testMazeSpeculationThreadParity()
{
  Logger::initInst();
  DataManager::initInst();
  auto& db = RTDM.getDatabase();
  constexpr int x_size = 6;
  constexpr int independent_nets = 16;
  constexpr int shared_nets = 11;
  constexpr int y_size = independent_nets + 1;
  constexpr int cell_size = 1000;
  auto scale = [](int size) {
    ScaleGrid axis;
    axis.set_step_length(cell_size);
    axis.set_step_num(size);
    axis.set_end_line(size * cell_size);
    return axis;
  };
  db.set_micron_dbu(cell_size);
  db.get_gcell_axis().set_x_grid_list({scale(x_size)});
  db.get_gcell_axis().set_y_grid_list({scale(y_size)});
  db.get_gcell_map().init(x_size, y_size);
  GRGridGraph grid;
  grid.init({x_size, y_size, 1, 0, 0, {true}});
  for (int x = 0; x < x_size; ++x) {
    for (int y = 0; y < y_size; ++y) {
      db.get_gcell_map()[x][y] = PlanarRect(cell_size * x, cell_size * y, cell_size * (x + 1), cell_size * (y + 1));
      if (x + 1 < x_size) {
        grid.setSupply({x, y, 0}, 2, 0);
      }
    }
  }

  for (int i = 0; i < shared_nets + independent_nets; ++i) {
    const int y = i < shared_nets ? 0 : i - shared_nets + 1;
    const int last_x = y == 0 ? x_size - 2 : x_size - 1;
    auto& net = db.get_net_list().emplace_back();
    net.set_net_idx(i);
    net.set_net_name("maze_backoff_" + std::to_string(i));
    BoundingBox bbox;
    bbox.set_grid_rect(PlanarRect(0, y, last_x, y));
    bbox.set_real_rect(PlanarRect(0, cell_size * y, cell_size * last_x, cell_size * y));
    net.set_bounding_box(bbox);
    for (int x : {0, last_x}) {
      auto& ap = net.get_pin_list().emplace_back().get_access_point();
      ap.set_grid_coord(x, y);
      ap.set_real_coord(cell_size * x + cell_size / 2, cell_size * y + cell_size / 2);
      ap.set_layer_idx(0);
    }
    db.get_net_steiner_length_map().emplace(i, last_x);
  }

  auto run = [&](int threads) {
    RTDM.getConfig().thread_number = threads;
    std::vector<GRTree> trees(shared_nets + independent_nets);
    std::vector<uint64_t> demand_bits;
    GlobalRouterTestAccess::runFailedMaze(grid, [&](const GRGridGraph& live, const std::vector<GRNet>& routed) {
      assert(routed.size() == trees.size());
      for (const auto& net : routed) {
        assert(!net.get_tree().wire_list.empty());
        trees[net.get_origin_net()->get_net_idx()] = net.get_tree();
      }
      for (int y = 0; y < y_size; ++y) {
        for (int x = 0; x + 1 < x_size; ++x) {
          demand_bits.push_back(std::bit_cast<uint64_t>(live.getWireEdge({x, y, 0}).routing_demand));
        }
      }
    });
    return std::pair{std::move(trees), std::move(demand_bits)};
  };
  const auto [serial_trees, serial_demand] = run(1);
  std::ostringstream log;
  auto* previous_buffer = std::cout.rdbuf(log.rdbuf());
  const auto [parallel_trees, parallel_demand] = run(8);
  std::cout.rdbuf(previous_buffer);
  const auto report = log.str();
  assert(report.find("Maze routing pattern-failed nets speculation: ") != std::string::npos);
  assert(report.find(" invalidated") != std::string::npos && report.find(", 0 invalidated") == std::string::npos);
  assert(report.find(" carried, ") != std::string::npos && report.find(", 0 carried, ") == std::string::npos);
  assert(serial_demand == parallel_demand);
  for (size_t i = 0; i < serial_trees.size(); ++i) {
    assertSameTree(serial_trees[i], parallel_trees[i]);
  }
  DataManager::destroyInst();
  Logger::destroyInst();
  std::cout << "PASS: Maze speculation preserves bit-exact 1- and 8-thread routing under dense conflicts\n";
}

static ScaleGrid scales(int start, int step, int count)
{
  ScaleGrid grid;
  grid.set_start_line(start);
  grid.set_step_length(step);
  grid.set_step_num(count);
  grid.set_end_line(start + step * count);
  return grid;
}

static GRGridGraph openGrid(int side)
{
  GRGridGraph grid;
  grid.init({side, side, 2, 0, 1, {true, false}});
  for (int layer = 0; layer < 2; ++layer) {
    for (int x = 0; x < side; ++x) {
      for (int y = 0; y < side; ++y) {
        GRWireEdgeId edge{x, y, layer};
        if (grid.hasWireEdge(edge)) {
          grid.setSupply(edge, 4, 0);
        }
      }
    }
  }
  return grid;
}

void testPagedMaze()
{
  constexpr int side = 53;
  auto grid = openGrid(side);
  GridMap<PlanarRect> cells(side, side);
  auto x = [](int i) { return 8 * i + i / 3; };
  auto y = [](int i) { return 13 * i + i / 5; };
  for (int i = 0; i < side; ++i) {
    for (int j = 0; j < side; ++j) {
      cells[i][j] = PlanarRect(x(i), y(j), x(i + 1), y(j + 1));
    }
  }
  GRMazeCostContext context;
  context.init(cells, 1000, {}, {});
  const GRParams params;
  GRMazeWorkspace flat;
  GRMazeWorkspace paged;
  flat.init(side, side);
  paged.init(side, side, true);
  const auto two_pin = GRNet{}.localTerminals({{nullptr, {1, 1}, 0}, {nullptr, {49, 47}, 1}});
  const auto multi_pin
      = two_pin.localTerminals({{nullptr, {16, 16}, 0}, {nullptr, {50, 1}, 0}, {nullptr, {1, 50}, 1}, {nullptr, {49, 49}, 0}, {nullptr, {16, 16}, 1}});
  using Paths = std::vector<std::vector<PlanarCoord>>;
  Paths expected;
  Paths actual;
  const GRSearchBounds bounds{1, 50, 1, 50};
  for (unsigned round = 0; round < 3; ++round) {
    for (const auto* net : {&two_pin, &multi_pin}) {
      assert(buildMazePathList(*net, grid, params, context, 0.0, flat, expected));
      assert(buildMazePathList(*net, grid, params, context, 0.0, paged, actual));
      assert(actual == expected);
      assert(buildLimitedMazePathList(*net, grid, params, context, 0.25, flat, expected, nullptr, true, nullptr, &bounds));
      assert(buildLimitedMazePathList(*net, grid, params, context, 0.25, paged, actual, nullptr, true, nullptr, &bounds));
      assert(actual == expected);
      for (const auto& path : actual) {
        for (const auto& point : path) {
          assert(point.get_x() >= 1 && point.get_x() <= 50 && point.get_y() >= 1 && point.get_y() <= 50);
        }
      }
    }
    for (int j = 0; j < side; ++j) {
      grid.addDemand({16, j, 0}, 4.0, "test maze cache reset");
    }
  }
  // Both endpoint orders force wire steps across an x and a y tile boundary.
  assert(directionCost(params) > 0.0);
  for (const auto& [start, target] : {std::pair{PlanarCoord(15, 31), PlanarCoord(18, 34)}, std::pair{PlanarCoord(18, 34), PlanarCoord(15, 31)}}) {
    const auto net = GRNet{}.localTerminals({{nullptr, start, 0}, {nullptr, target, 1}});
    assert(buildMazePathList(net, grid, params, context, 0.37, flat, expected));
    assert(buildMazePathList(net, grid, params, context, 0.37, paged, actual));
    assert(expected == actual && actual.size() == 1);
    assert(actual.front().front() == start && actual.front().back() == target);
    const int32_t goal = 2 * (side * target.get_y() + target.get_x());
    for (int dir = 0; dir < 2; ++dir) {
      const auto& a = flat.stateAt(goal + dir);
      const auto& b = paged.stateAt(goal + dir);
      assert(std::bit_cast<uint64_t>(a.g) == std::bit_cast<uint64_t>(b.g));
      assert(a.parent == b.parent && a.closed == b.closed);
    }
  }
  GRTree flat_tree;
  GRTree paged_tree;
  assert(buildMazePathList(multi_pin, grid, params, context, 0.37, flat, expected));
  assert(buildMazePathList(multi_pin, grid, params, context, 0.37, paged, actual));
  assert(buildTreeFromPaths(multi_pin, grid, params, expected, flat_tree));
  assert(buildTreeFromPaths(multi_pin, grid, params, actual, paged_tree));
  assertSameTree(flat_tree, paged_tree);
  const GRSearchBounds excludes_target{0, 48, 0, 50};
  assert(!buildMazePathList(two_pin, grid, params, context, 0.0, paged, actual, nullptr, &excludes_target));

  constexpr int large_side = 257;
  paged.init(large_side, large_side);
  paged.beginNet();
  paged.clearSearch();
  for (int j = 0; j < large_side; j += 16) {
    for (int i = 0; i < large_side; i += 16) {
      const int state = 2 * (j * large_side + i);
      paged.setCost(state, 42, 0);
      paged.setClosed(state);
      paged.edgeCost(state) = 13;
      paged.treeSeen({i, j}) = paged.tree_epoch;
    }
  }
  paged.beginNet();
  paged.clearSearch();
  for (int j = 0; j < large_side; j += 16) {
    for (int i = 0; i < large_side; i += 16) {
      const int state = 2 * (j * large_side + i);
      const auto& entry = paged.stateAt(state);
      assert(entry.g == GRParams::kInf && entry.parent == -1 && !entry.closed);
      assert(paged.edgeCost(state) == GRMazeWorkspace::kNoEdgeCost);
      assert(paged.treeSeen({i, j}) != paged.tree_epoch);
    }
  }
}

void testUploadGRResult()
{
  DataManager::initInst();
  RTDM.getConfig().thread_number = 4;
  const auto grid = openGrid(4);
  auto& results = RTDM.getDatabase().get_net_global_result_map();
  std::array<Net, 4> origins;
  std::vector<GRNet> nets(origins.size());
  const std::array ids{40, -2, 40, 7};
  for (size_t i = 0; i < nets.size(); ++i) {
    origins[i].set_net_idx(ids[i]);
    nets[i].init(origins[i], grid);
  }
  nets[0].set_tree({{{{0, 0, 0}, {1, 0, 0}}, {{0, 0, 0}, {0, 0, 0}}}, {{{1, 0}, 0, 1}, {{1, 0}, 1, 0}}});
  nets[2].set_tree({{{{2, 0, 0}, {3, 0, 0}}}, {}});
  results[40].emplace_back(LayerCoord(0, 1, 0), LayerCoord(1, 1, 0));
  results[10];
  GlobalRouterTestAccess::upload(std::move(nets));
  std::vector<int32_t> keys;
  for (const auto& [idx, segments] : results) {
    keys.push_back(idx);
  }
  assert(keys == std::vector<int32_t>({-2, 7, 10, 40}));
  assert(results.at(-2).empty() && results.at(7).empty() && results.at(10).empty());
  const auto& segments = results.at(40);
  assert(segments.size() == 4);
  const std::array<LayerCoord, 4> starts{{{0, 1, 0}, {0, 0, 0}, {1, 0, 0}, {2, 0, 0}}};
  const std::array<LayerCoord, 4> ends{{{1, 1, 0}, {1, 0, 0}, {1, 0, 1}, {3, 0, 0}}};
  for (size_t i = 0; i < segments.size(); ++i) {
    assert(segments[i].get_first() == starts[i] && segments[i].get_second() == ends[i]);
  }
  DataManager::destroyInst();
}

void testRefinementThreadParity()
{
  Logger::initInst();
  DataManager::initInst();
  Flute::readLUT();
  auto& db = RTDM.getDatabase();
  constexpr int side = 26;
  constexpr int dbu = 1000;
  db.set_micron_dbu(dbu);
  db.get_gcell_axis().set_x_grid_list({scales(0, dbu, side)});
  db.get_gcell_axis().set_y_grid_list({scales(0, dbu, side)});
  db.get_routing_layer_list().resize(2);
  for (auto& layer : db.get_routing_layer_list()) {
    layer.get_track_axis().set_x_grid_list({scales(0, 10, 10)});
  }
  auto& cells = db.get_gcell_map();
  cells.init(side, side);
  for (int x = 0; x < side; ++x) {
    for (int y = 0; y < side; ++y) {
      cells[x][y] = PlanarRect(dbu * x, dbu * y, dbu * (x + 1), dbu * (y + 1));
    }
  }

  const GRParams params;
  auto check = [&](GRGridGraph grid, const std::vector<GRNet>& nets, std::string_view expected_acceptance) {
    GRMazeCostContext context;
    context.init(cells, dbu, nets, db.get_net_steiner_length_map());
    struct Snapshot
    {
      std::vector<GRTree> trees;
      std::vector<uint64_t> demand;
    };
    auto run = [&](int threads) {
      RTDM.getConfig().thread_number = threads;
      auto live_grid = grid;
      auto live_nets = nets;
      GRMazeWorkspace maze;
      maze.init(side, side);
      std::ostringstream log;
      auto* previous_buffer = std::cout.rdbuf(log.rdbuf());
      refineGR(live_grid, live_nets, params, context, maze);
      std::cout.rdbuf(previous_buffer);
      if (log.str().find(expected_acceptance) == std::string::npos) {
        std::cerr << log.str();
      }
      assert(log.str().find(expected_acceptance) != std::string::npos);

      Snapshot snapshot;
      for (const auto& net : live_nets) {
        assert(grTreeConnected(net.get_pin_list(), net.get_tree()));
        snapshot.trees.push_back(net.get_tree());
      }
      for (int layer = 0; layer < 2; ++layer) {
        const auto& map = live_grid.getEdgeMap(layer);
        for (int x = 0; x < map.get_x_size(); ++x) {
          for (int y = 0; y < map.get_y_size(); ++y) {
            snapshot.demand.push_back(std::bit_cast<uint64_t>(map[x][y].routing_demand));
          }
        }
      }
      return snapshot;
    };
    const auto serial = run(1);
    const auto parallel = run(8);
    assert(serial.demand == parallel.demand);
    for (size_t net = 0; net < nets.size(); ++net) {
      assertSameTree(serial.trees[net], parallel.trees[net]);
    }
  };

  auto fixture = [&](bool congested) {
    const size_t count = congested ? 100 : 4;
    const int supply = congested ? 64 : 4096;
    auto grid = openGrid(side);
    for (int layer = 0; layer < 2; ++layer) {
      const auto& map = grid.getEdgeMap(layer);
      for (int x = 0; x < map.get_x_size(); ++x) {
        for (int y = 0; y < map.get_y_size(); ++y) {
          grid.setSupply({x, y, layer}, supply, 0);
        }
      }
    }

    std::vector<Net> origins(count);
    std::vector<GRNet> nets(count);
    for (size_t i = 0; i < count; ++i) {
      const int y = congested ? 1 : 1 + 6 * int(i);
      const bool movable = congested && i == 0;
      const LayerCoord first(1, y, 0);
      const LayerCoord last(9, movable ? 8 : y, movable ? 1 : 0);
      auto& origin = origins[i];
      origin.set_net_idx(int32_t(i));
      origin.set_net_name("refinement_parity_" + std::to_string(i));
      BoundingBox bbox;
      bbox.set_grid_rect(PlanarRect(first, last));
      bbox.set_real_rect(PlanarRect(cells[first.get_x()][first.get_y()].getMidPoint(), cells[last.get_x()][last.get_y()].getMidPoint()));
      origin.set_bounding_box(bbox);
      for (const auto& pin : {first, last}) {
        auto& ap = origin.get_pin_list().emplace_back().get_access_point();
        ap.set_grid_coord(pin);
        ap.set_real_coord(cells[pin.get_x()][pin.get_y()].getMidPoint());
        ap.set_layer_idx(pin.get_layer_idx());
      }
      db.get_net_steiner_length_map()[i] = last.get_x() - first.get_x() + last.get_y() - first.get_y();
      auto& net = nets[i];
      net.init(origin, grid);
      GRTree tree;
      if (movable) {
        tree = {{{first, {9, y, 0}}, {{9, y, 1}, last}}, {{{9, y}, 0, 1}}};
      } else if (congested) {
        tree = {{{first, last}}, {}};
      } else {
        const int detour = y + 5;
        tree = {{{{1, y, 1}, {1, detour, 1}}, {{1, detour, 0}, {9, detour, 0}}, {{9, detour, 1}, {9, y, 1}}},
                {{{1, y}, 0, 1}, {{1, detour}, 0, 1}, {{9, detour}, 0, 1}, {{9, y}, 0, 1}}};
      }
      net.commitUsage(grid, params, tree);
      net.set_tree(std::move(tree));
    }

    // Invalidate 99 length-limited pending routes in phase 1 and shorten low-pressure detours in phase 3.
    check(std::move(grid), nets, congested ? "pending=99, initial=100, accepted=1" : "worst-net repair): attempted=4, accepted=4");
  };
  fixture(true);
  fixture(false);
  Flute::deleteLUT();
  DataManager::destroyInst();
  Logger::destroyInst();
}

void testParallelDependencies()
{
  // Snapshot adoption distinguishes bit 63, a partial boundary tile, and the same bit on another layer.
  GRSearchDependencies boundary(17, 9, 3, 1);
  GRSearchDependencies worker(&boundary);
  worker.begin();
  worker.read(7, 7, 2);
  worker.read(16, 8, 1);
  auto footprint = worker.takeWitness();
  boundary.changed(7, 6, 2);
  boundary.changed(7, 7, 1);
  assert(boundary.unchanged(footprint));
  assert(footprint.snapshot == 2);
  assert(boundary.adopt(std::move(footprint)));
  boundary.read(8, 8, 1);
  boundary.rememberFailure(0);
  assert(boundary.reusable(0, 1));
  boundary.changed(7, 7, 2);
  assert(!boundary.reusable(0, 1));
  GRSearchDependencies live(12, 10, 4, 8);
  std::vector<GRSearchDependencies::Witness> results(8);
  std::vector<std::thread> workers;
  for (int i = 0; i < 8; ++i) {
    workers.emplace_back([&, i] {
      GRSearchDependencies reads(&live);
      reads.begin();
      reads.read(i, 3, 1);
      reads.read(i, 3, 1);
      reads.read(11, 9, 2);  // Record a shared alternate corridor outside the committed tree.
      results[i] = reads.takeWitness();
    });
  }
  for (auto& worker : workers) {
    worker.join();
  }
  for (const auto& result : results) {
    assert(result.tiles.size() == 2);
    assert(live.unchanged(result));
  }
  // A demand change invalidates any witness that read the edge, including reads from rejected alternatives.
  live.changed(2, 3, 1);
  for (int i = 0; i < 8; ++i) {
    assert(live.unchanged(results[i]) == (i != 2));
  }
  live.adopt(results[2]);
  live.read(7, 2, 0);
  live.rememberFailure(2);
  assert(!live.reusable(2, 100));  // Reject a failure witness when an edge changed before adoption.

  GRSearchDependencies retry(&live);
  retry.begin();
  retry.read(2, 3, 1);
  retry.read(11, 9, 2);
  live.adopt(retry.takeWitness());
  live.read(7, 2, 0);
  live.rejectedByTotalBudget(90);
  live.rememberFailure(2);
  assert(live.reusable(2, 100));
  assert(!live.reusable(2, 90));  // Evaluate the cached failure against the current total wire budget.
  live.changed(7, 2, 0);
  assert(!live.reusable(2, 100));
  live.changed(11, 9, 2);
  for (const auto& result : results) {
    assert(!live.unchanged(result));
  }

  GRGridGraph grid;
  grid.init({3, 3, 6, 1, 5, {false, true, false, true, false, true}});
  const GRWireEdgeId self{1, 1, 3};
  const GRWireEdgeId upper{1, 1, 5};
  grid.setSupply(self, 100, 0);
  grid.addDemand(self, 99.0, "test");
  grid.setSupply(upper, 200, 0);
  grid.addDemand(upper, 160.0, "test");
  for (const GRWireEdgeId below : {GRWireEdgeId{1, 0, 2}, GRWireEdgeId{1, 1, 2}}) {
    grid.setSupply(below, 100, 65);
  }
  const GRWireEdgeId lower_sibling{1, 1, 1};
  grid.setSupply(lower_sibling, 100, 0);
  grid.addDemand(lower_sibling, 79.0, "test");

  GRSearchDependencies layers(grid.getXSize(), grid.getYSize(), grid.getLayerNum(), 1);
  GRSearchDemand overlay(grid);
  overlay.subtract(upper, grid.getWireEdge(upper).getDemand(), 20.0, "test");
  GRRefinementCosts costs{.search_dependencies = &layers};
  GRParams native;
  native.refinement = &costs;
  auto balanced = native;
  balanced.enable_layer_balance = true;
  const GRNet net;
  const auto measure = [&](const GRParams& params) {
    layers.begin();
    const double cost = segmentCost(grid, net, params, self.layer_idx, {1, 1}, {2, 1});
    return std::pair{cost, layers.takeWitness()};
  };
  const double live_cost = measure(balanced).first;
  costs.search_demand = &overlay;
  const auto [native_cost, native_reads] = measure(native);
  const auto [balanced_cost, balanced_reads] = measure(balanced);
  assert(native_cost < live_cost && live_cost < balanced_cost && balanced_cost < GRParams::kInf);
  // Static blockage controls escape pressure, so demand changes on perpendicular layers or lower siblings leave the witness valid.
  for (const GRWireEdgeId unrelated : {GRWireEdgeId{1, 0, 2}, GRWireEdgeId{1, 1, 2}, GRWireEdgeId{1, 1, 4}, lower_sibling}) {
    layers.changed(unrelated.x, unrelated.y, unrelated.layer_idx);
    assert(layers.unchanged(balanced_reads));
  }
  layers.changed(upper.x, upper.y, upper.layer_idx);
  assert(layers.unchanged(native_reads) && !layers.unchanged(balanced_reads));
}

void testCongestedRefinementEarlyStop()
{
  // 1. Unit check on GRRefinementTermination:
  //    - Active relative overflow reduction (>= tolerance) and zeroing overflow keep running.
  //    - Tiny sub-tolerance overflow drops and negligible AP slivers on high-overflow grids
  //      must trigger relative_stagnation instead of resetting the stagnation counter forever.
  {
    GRRefinementTermination low_ovf(0.01);
    assert(low_ovf.observe({1000.0, 10.0}, {999.0, 10.0}, 49.5, 1, 50.0).empty());
    assert(low_ovf.observe({999.0, 10.0}, {998.0, 10.0}, 49.0, 1, 49.5).empty());
    assert(low_ovf.observe({998.0, 10.0}, {997.0, 10.0}, 0.0, 1, 1.0).empty());

    GRRefinementTermination active_clean(0.01);
    assert(active_clean.observe({1000.0, 0.0}, {950.0, 0.0}, 0.0, 10, 0.0).empty());
    assert(active_clean.observe({950.0, 0.0}, {920.0, 0.0}, 0.0, 10, 0.0).empty());

    GRRefinementTermination stagnant_congested(0.01);
    // Tiny overflow drop (6 / 148000 = 0.004%) + tiny negligible AP drop (50 -> 47 out of 1.8e6)
    assert(stagnant_congested.observe({1840000.0, 50.0}, {1839000.0, 47.0}, 147994.0, 100, 148000.0).empty());
    const auto stop = stagnant_congested.observe({1839000.0, 47.0}, {1838500.0, 44.0}, 147990.0, 50, 147994.0);
    assert(stop == "relative_stagnation");
  }

  // 2. End-to-end refineGR on a structurally congested grid with minor trickle progress:
  //    must terminate promptly in <= 3 Phase 1 sweeps while preserving connectivity and
  //    1-vs-8 thread bit-exact parity.
  {
    Logger::initInst();
    DataManager::initInst();
    Flute::readLUT();
    auto& db = RTDM.getDatabase();
    constexpr int side = 20;
    constexpr int dbu = 1000;
    db.set_micron_dbu(dbu);
    db.get_gcell_axis().set_x_grid_list({scales(0, dbu, side)});
    db.get_gcell_axis().set_y_grid_list({scales(0, dbu, side)});
    db.get_routing_layer_list().resize(2);
    for (auto& layer : db.get_routing_layer_list()) {
      layer.get_track_axis().set_x_grid_list({scales(0, 10, 10)});
    }
    auto& cells = db.get_gcell_map();
    cells.init(side, side);
    for (int x = 0; x < side; ++x) {
      for (int y = 0; y < side; ++y) {
        cells[x][y] = PlanarRect(dbu * x, dbu * y, dbu * (x + 1), dbu * (y + 1));
      }
    }

    auto grid = openGrid(side);
    for (int layer = 0; layer < 2; ++layer) {
      const auto& map = grid.getEdgeMap(layer);
      for (int x = 0; x < map.get_x_size(); ++x) {
        for (int y = 0; y < map.get_y_size(); ++y) {
          grid.setSupply({x, y, layer}, 2, 0);
        }
      }
    }

    const GRParams params;
    constexpr size_t kFixedOverflowNets = 40;
    std::vector<Net> origins(kFixedOverflowNets + 2);
    std::vector<GRNet> nets(kFixedOverflowNets + 2);
    for (size_t i = 0; i < origins.size(); ++i) {
      const bool movable = i >= kFixedOverflowNets;
      const LayerCoord first(1, movable ? 1 + int(i - kFixedOverflowNets) : 1, 0);
      const LayerCoord last(15, movable ? 6 + int(i - kFixedOverflowNets) : 1, movable ? 1 : 0);
      auto& origin = origins[i];
      origin.set_net_idx(int32_t(i));
      origin.set_net_name("congested_stop_" + std::to_string(i));
      BoundingBox bbox;
      bbox.set_grid_rect(PlanarRect(first, last));
      bbox.set_real_rect(PlanarRect(cells[first.get_x()][first.get_y()].getMidPoint(), cells[last.get_x()][last.get_y()].getMidPoint()));
      origin.set_bounding_box(bbox);
      for (const auto& pin : {first, last}) {
        auto& ap = origin.get_pin_list().emplace_back().get_access_point();
        ap.set_grid_coord(pin);
        ap.set_real_coord(cells[pin.get_x()][pin.get_y()].getMidPoint());
        ap.set_layer_idx(pin.get_layer_idx());
      }
      db.get_net_steiner_length_map()[int32_t(i)] = last.get_x() - first.get_x() + last.get_y() - first.get_y();
      auto& net = nets[i];
      net.init(origin, grid);
      GRTree tree = movable ? GRTree{{{first, {last.get_x(), first.get_y(), 0}}, {{last.get_x(), first.get_y(), 1}, last}},
                                     {{{last.get_x(), first.get_y()}, 0, 1}}}
                            : GRTree{{{first, last}}, {}};
      net.commitUsage(grid, params, tree);
      net.set_tree(std::move(tree));
    }
    const double initial_ovf = grid.getTotalOverflow();
    assert(initial_ovf > 400.0);

    GRMazeCostContext context;
    context.init(cells, dbu, nets, db.get_net_steiner_length_map());
    auto runOnce = [&](int threads, std::string& log_out) {
      RTDM.getConfig().thread_number = threads;
      auto live_grid = grid;
      auto live_nets = nets;
      GRMazeWorkspace maze;
      maze.init(side, side);
      std::ostringstream log;
      auto* prev = std::cout.rdbuf(log.rdbuf());
      refineGR(live_grid, live_nets, params, context, maze);
      std::cout.rdbuf(prev);
      log_out = log.str();
      assert(live_grid.getTotalOverflow() <= initial_ovf + GRParams::kEpsilon);
      for (const auto& net : live_nets) {
        assert(grTreeConnected(net.get_pin_list(), net.get_tree()));
      }
      return live_grid.getTotalOverflow();
    };
    std::string log1, log4;
    const double ovf1 = runOnce(1, log1);
    const double ovf4 = runOnce(4, log4);
    assert(ovf1 == ovf4);
    const size_t pos = log1.find("GR refinement phase 1 (congestion): rounds=");
    assert(pos != std::string::npos);
    const int rounds = std::stoi(log1.substr(pos + std::string("GR refinement phase 1 (congestion): rounds=").size()));
    assert(rounds <= 3);
    Flute::deleteLUT();
    DataManager::destroyInst();
    Logger::destroyInst();
  }

  // 3. High-overflow warm-start handoff in routeWithPreservedGuides must NOT fall back to
  //    a full GlobalRouter::route() when >50% of trees are reused and baseline overflow > 500.
  {
    Logger::initInst();
    DataManager::initInst();
    const int previous_threads = omp_get_max_threads();
    omp_set_num_threads(1);
    auto& config = RTDM.getConfig();
    config.thread_number = 1;
    config.bottom_routing_layer_idx = 0;
    config.top_routing_layer_idx = 1;
    auto& db = RTDM.getDatabase();
    constexpr int cell_size = 1000;
    constexpr int x_size = 12;
    constexpr int y_size = 3;
    db.set_micron_dbu(cell_size);
    db.get_die().set_real_rect({0, 0, x_size * cell_size, y_size * cell_size});
    db.get_gcell_axis().set_x_grid_list({scales(0, cell_size, x_size)});
    db.get_gcell_axis().set_y_grid_list({scales(0, cell_size, y_size)});
    auto& gcells = db.get_gcell_map();
    gcells.init(x_size, y_size);
    for (int x = 0; x < x_size; ++x) {
      for (int y = 0; y < y_size; ++y) {
        gcells[x][y] = {x * cell_size, y * cell_size, (x + 1) * cell_size, (y + 1) * cell_size};
      }
    }
    auto& layers = db.get_routing_layer_list();
    layers.resize(2);
    layers[0].set_prefer_direction(Direction::kHorizontal);
    layers[0].get_track_axis().set_y_grid_list({scales(500, cell_size, y_size - 1)});
    layers[1].set_prefer_direction(Direction::kVertical);
    layers[1].get_track_axis().set_x_grid_list({scales(500, cell_size, x_size - 1)});
    for (auto& layer : layers) {
      layer.set_min_width(40);
    }

    // 90 parallel horizontal nets across 7 non-exempt edges with supply 1 -> preserved overflow > 500.
    std::unordered_map<std::string, GRTree> preserved;
    for (int idx = 0; idx < 90; ++idx) {
      auto& net = db.get_net_list().emplace_back();
      net.set_net_idx(idx);
      const std::string name = "preserved_ovf_" + std::to_string(idx);
      net.set_net_name(name);
      BoundingBox bbox;
      bbox.set_grid_rect({1, 1, 10, 1});
      bbox.set_real_rect({1500, 1500, 10500, 1500});
      net.set_bounding_box(bbox);
      for (int x : {1, 10}) {
        auto& ap = net.get_pin_list().emplace_back().get_access_point();
        ap.set_grid_coord(x, 1);
        ap.set_real_coord(x * cell_size + cell_size / 2, 1500);
        ap.set_layer_idx(0);
      }
      db.get_net_steiner_length_map().emplace(idx, 9.0);
      if (idx < 89) {
        preserved.emplace(name, GRTree{{{{1, 1, 0}, {10, 1, 0}}}, {}});
      }
    }

    std::ostringstream log;
    auto* prev = std::cout.rdbuf(log.rdbuf());
    double final_ovf = 0.0;
    const bool ok = GlobalRouterTestAccess::runPreservedGuides(preserved, final_ovf);
    std::cout.rdbuf(prev);
    assert(ok && final_ovf > 500.0);
    assert(log.str().find("falling back to full GlobalRouter::route()") == std::string::npos);
    omp_set_num_threads(previous_threads);
    DataManager::destroyInst();
    Logger::destroyInst();
  }
  std::cout << "PASS: Congested GR refinement early-stop and preserved-guide handoff\n";
}

}  // namespace

int main()
{
  testBaseGlobalRouterThreadParity();
  testMazeSpeculationThreadParity();
  testPagedMaze();
  testUploadGRResult();
  testRefinementThreadParity();
  testParallelDependencies();
  testCongestedRefinementEarlyStop();
  testBaseGR();
}
