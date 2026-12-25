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
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <iostream>
#include <limits>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

#include "DataManager.hpp"
#include "Logger.hpp"
#include "RoutingLayer.hpp"
#include "ScaleGrid.hpp"
#include "TARouter.hpp"
#include "TATrackTable.hpp"
#include "ViaMaster.hpp"
#include "refinement/TARefinement.hpp"

using namespace irt;

namespace {
void require(bool ok, const char* message)
{
  if (!ok) {
    throw std::runtime_error(message);
  }
}

TAFlatTrackConflicts bruteTrackConflicts(const std::vector<TATrackInterval>& intervals)
{
  TAFlatTrackConflicts result;
  std::set<int32_t> nets;
  std::vector<std::pair<int32_t, int32_t>> overlaps;
  for (size_t i = 0; i < intervals.size(); ++i) {
    const auto& a = intervals[i];
    for (size_t j = 0; j < i; ++j) {
      const auto& b = intervals[j];
      const int32_t begin = std::max(a.begin, b.begin);
      const int32_t end = std::min(a.end, b.end);
      if (a.net_idx == b.net_idx || begin >= end) {
        continue;
      }
      nets.insert(a.net_idx);
      nets.insert(b.net_idx);
      overlaps.emplace_back(begin, end);
    }
  }
  result.nets.assign(nets.begin(), nets.end());
  std::sort(overlaps.begin(), overlaps.end());
  for (const auto& [begin, end] : overlaps) {
    if (!result.regions.empty() && begin <= result.regions.back().second) {
      result.regions.back().second = std::max(result.regions.back().second, end);
    } else {
      result.regions.emplace_back(begin, end);
    }
  }
  return result;
}

void testOverlapIndex()
{
  constexpr size_t kTracks = 24;
  const auto key = [](size_t pos) { return TATrackTable::Key{int32_t(pos % 4), int32_t(100 - pos)}; };
  Database database;
  database.get_die().get_real_rect() = {0, 0, 120, 120};
  database.get_net_list().resize(80);
  auto& layers = database.get_routing_layer_list();
  layers.resize(4);
  for (auto& layer : layers) {
    ScaleGrid grid;
    grid.set_step_length(2);
    grid.set_step_num(60);
    grid.set_end_line(120);
    layer.get_track_axis().set_y_grid_list({grid});
  }
  TATrackTable serial;
  TATrackTable parallel;
  serial.clear(4096, &database);
  parallel.clear(4096, &database);
  std::array<std::vector<TATrackInterval>, kTracks> reference;
  std::array<bool, kTracks> dirty{};
  using HistoryRound = std::pair<std::vector<std::pair<int32_t, int32_t>>, double>;
  std::array<std::vector<HistoryRound>, kTracks> history;
  auto& threads = RTDM.getConfig().thread_number;
  const int saved_threads = threads;
  const auto add = [&](size_t pos, int32_t begin, int32_t end, int32_t net) {
    serial.addUsage(key(pos), begin, end, net);
    parallel.addUsage(key(pos), begin, end, net);
    if (begin != end) {
      reference[pos].push_back({std::min(begin, end), std::max(begin, end), net});
      dirty[pos] = true;
    }
  };
  const auto ripup = [&](int32_t net) {
    serial.ripupNet(net);
    parallel.ripupNet(net);
    for (size_t pos = 0; pos < kTracks; ++pos) {
      if (std::erase_if(reference[pos], [net](const auto& interval) { return interval.net_idx == net; }) != 0) {
        dirty[pos] = true;
      }
    }
  };
  const auto check = [&](size_t pos, int32_t begin, int32_t end, int32_t net) {
    TATrackTable::Overlap expected;
    for (const auto& interval : reference[pos]) {
      const int64_t length = int64_t{std::min(end, interval.end)} - std::max(begin, interval.begin);
      if (interval.net_idx != net && length > 0) {
        ++expected.interval_num;
        expected.length += static_cast<double>(length);
      }
    }
    double expected_history = 0.0;
    for (const auto& [regions, penalty] : history[pos]) {
      if (std::any_of(regions.begin(), regions.end(), [&](const auto& r) { return std::max(begin, r.first) < std::min(end, r.second); })) {
        expected_history += penalty;
      }
    }
    for (const auto* table : {&serial, &parallel}) {
      const auto actual = table->getOverlap(key(pos), begin, end, net);
      require(actual.interval_num == expected.interval_num && std::bit_cast<uint64_t>(actual.length) == std::bit_cast<uint64_t>(expected.length),
              "Bucketed overlap differs from the original linear scan");
      const uint64_t expected_bits = std::bit_cast<uint64_t>(expected_history);
      require(std::bit_cast<uint64_t>(table->getLocalHistoryCost(key(pos), begin, end)) == expected_bits,
              "Single-span history differs from the brute-force history");
      require(std::bit_cast<uint64_t>(table->getLocalHistoryCost(key(pos), {{begin, end}})) == expected_bits,
              "Multi-span history differs from the brute-force history");
    }
  };
  const auto scan = [&](double penalty, bool local) {
    std::set<int32_t> expected;
    for (size_t pos = 0; pos < kTracks; ++pos) {
      if (!std::exchange(dirty[pos], false)) {
        continue;
      }
      const auto conflicts = bruteTrackConflicts(reference[pos]);
      const auto actual = findTAFlatTrackConflicts(reference[pos]);
      require(conflicts.nets == actual.nets && conflicts.regions == actual.regions, "Track conflict sweep differs from pairwise oracle");
      expected.insert(conflicts.nets.begin(), conflicts.nets.end());
      if (local && !conflicts.regions.empty()) {
        history[pos].emplace_back(conflicts.regions, penalty);
      }
    }
    threads = 1;
    auto first = local ? serial.scanLocalOverflow(penalty) : serial.scanOverflow(penalty);
    threads = 8;
    auto second = local ? parallel.scanLocalOverflow(penalty) : parallel.scanOverflow(penalty);
    require(first == expected && second == expected, "Overflow differs across thread counts or from the pairwise oracle");
  };

  const int32_t min = std::numeric_limits<int32_t>::min();
  const int32_t max = std::numeric_limits<int32_t>::max();
  std::mt19937 random(67351);
  for (size_t pos = 0; pos < kTracks; ++pos) {
    add(pos, min, max, 0);
    add(pos, 40000, -22000, 1);
    add(pos, -850000, 900000, 81);
    add(pos, -123, 456, min);
    for (int32_t i = -30; i < 32; ++i) {
      const int32_t begin = i * 4096 + int32_t(random() % 4096);
      add(pos, begin, begin + 1 + int32_t(random() % 16000), 2 + int32_t(random() % 80));
    }
  }
  check(0, min, max, -1);
  check(0, 899999, 900000, -1);
  check(1, 900000, 900001, -1);
  scan(0.1, true);
  ripup(min);
  for (int i = 0; i < 800; ++i) {
    const int32_t net = i % 82;
    ripup(net);
    const size_t pos = random() % kTracks;
    const int32_t begin = int32_t(random() % 250000) - 125000;
    check(pos, begin, begin + 20000, net);
    add(pos, begin, begin, net);
    add(pos, begin, begin + 5, net);
    add(pos, begin, begin - 22000, net);
    add((pos + 1) % kTracks, begin, begin + 8193, net);
    for (int32_t owner : {-1, net}) {
      check(pos, begin - 8192, begin, owner);
      check(pos, begin, begin + 1, owner);
      check(pos, begin + 8192, begin + 8192, owner);
      check(pos, max, min, owner);
      check(pos, min, max, owner);
    }
    if (i % 9 == 0) {
      scan(i % 2 == 0 ? 0.1 : 1e-6, true);
      check(pos, min, max, -1);
      check(pos, begin, begin + 16384, net);
      scan(1, true);
    }
    if (i % 29 == 0) {
      scan(1, false);
    }
  }
  for (int32_t net = 0; net < 82; ++net) {
    ripup(net);
  }
  scan(1, true);
  for (size_t pos = 0; pos < kTracks; ++pos) {
    check(pos, min, max, -1);
  }
  threads = saved_threads;
}

}

namespace irt {

struct TARouterTestAccess
{
  static void testViaStackIntersection()
  {
    auto& db = RTDM.getDatabase();
    auto saved_layers = std::exchange(db.get_routing_layer_list(), std::vector<RoutingLayer>(4));
    auto saved_axis = db.get_gcell_axis();
    std::vector<int32_t> cells{0, 100, 200};
    db.get_gcell_axis().set_x_grid_list(Utility::makeScaleGridList(cells));
    db.get_gcell_axis().set_y_grid_list(Utility::makeScaleGridList(cells));
    TARouter router;
    TARouter::TANet net;
    std::vector<std::vector<int32_t>> tracks{{10, 30, 50, 70}, {20, 40, 60, 80, 100}, {15, 45, 70}, {25, 55, 80, 100}};
    for (int z = 0; z < 4; ++z) {
      auto& layer = db.get_routing_layer_list()[z];
      layer.set_prefer_direction(z % 2 ? Direction::kVertical : Direction::kHorizontal);
      if (layer.isPreferH())
        layer.get_track_axis().set_y_grid_list(Utility::makeScaleGridList(tracks[z]));
      else
        layer.get_track_axis().set_x_grid_list(Utility::makeScaleGridList(tracks[z]));
      net.node_list.push_back({{0, 0}, {50, 50, z}, {}, {}});
      if (z)
        router.addEdge(net, z - 1, z, z - 1, {0, 0, 100, 100}, true);
    }
    // The pin is closer to the shared boundary at 100 than to the common interior track at 80.
    net.node_list[0].pin_ap_list.emplace_back(99, 50);
    router.updateNodeAndViaCoords(net);
    for (const auto& node : net.node_list)
      require(node.real_coord.get_planar_coord() == PlanarCoord(80, 70), "Free via stack must prefer common interior tracks");
    net.node_list[0].pin_ap_list.clear();
    require(router.resolveViaStackFreeCoord(net, {0, 1, 2, 3}, {0, 0, 50, 50}, true) == 25, "Use nearest available X when no common track fits");
    require(router.resolveViaStackFreeCoord(net, {0, 1, 2, 3}, {0, 0, 6, 6}, false) == 3, "Empty stack window must stay in bounds");

    net.node_list.push_back({{0, 1}, {40, 150, 1}, {}, {}});
    router.addEdge(net, 1, 4, 1, {0, 0, 100, 200}, false);
    auto& wire = net.edge_list.back();
    wire.track_coord = 40;  // Legal on layer 1, absent on layer 3.
    router.updateNodeAndViaCoords(net);
    for (const auto& node : net.node_list)
      require(node.real_coord.get_x() == wire.track_coord, "Via stack must stay on its assigned vertical wire");
    db.get_routing_layer_list() = std::move(saved_layers);
    db.get_gcell_axis() = saved_axis;
  }

  static void testBaseAssignmentWaves()
  {
    auto& config = RTDM.getConfig();
    auto& db = RTDM.getDatabase();
    const int32_t saved_threads = config.thread_number;
    const int32_t saved_detection = db.get_detection_distance();
    auto saved_layers = std::exchange(db.get_routing_layer_list(), std::vector<RoutingLayer>(2));
    auto saved_axis = db.get_gcell_axis();
    auto saved_die = db.get_die();
    db.set_detection_distance(1);
    db.get_die().get_real_rect() = {0, 0, 2000, 200};
    db.get_die().get_grid_rect() = {0, 0, 399, 39};
    const auto make_grid = [](int32_t start, int32_t step, int32_t count) {
      ScaleGrid grid;
      grid.set_start_line(start);
      grid.set_step_length(step);
      grid.set_step_num(count);
      grid.set_end_line(start + step * count);
      return grid;
    };
    db.get_gcell_axis().set_x_grid_list({make_grid(0, 5, 400)});
    db.get_gcell_axis().set_y_grid_list({make_grid(0, 5, 40)});
    auto& layer = db.get_routing_layer_list().front();
    layer.set_prefer_direction(Direction::kHorizontal);
    layer.set_min_width(2);
    layer.get_track_axis().set_y_grid_list({make_grid(100, 10, 1)});
    layer.get_prl_spacing_table().set_width_list({0});
    layer.get_prl_spacing_table().get_width_parallel_length_map().init(1, 1, 2);

    TARouter fixture;
    const auto add_wire = [&](int32_t x1, int32_t x2, int32_t lo, int32_t hi) -> TARouter::TANet& {
      auto& nets = fixture.ta_net_list_;
      const int32_t net_id = static_cast<int32_t>(nets.size());
      auto& net = nets.emplace_back();
      net.net_idx = net_id;
      net.node_list = {{{x1, 20}, {5 * x1 + 2, 102, 0}, {}, {}}, {{x2, 20}, {5 * x2 + 2, 102, 0}, {}, {}}};
      fixture.addEdge(net, 0, 1, 0, {5 * x1, lo, 5 * (x2 + 1), hi}, false);
      return net;
    };
    add_wire(20, 21, 95, 115);
    add_wire(20, 42, 95, 115);
    add_wire(40, 42, 100, 120);
    for (int32_t x = 100; x <= 350; x += 10) {
      add_wire(x, x + 1, 95, 115);
    }

    const auto initialize = [&](TARouter& router) {
      router.ta_net_list_ = fixture.ta_net_list_;
      router.track_table_.clear(5, &db);
      router.only_pitch_ = 10;
    };
    const auto compare = [](const TARouter& serial, const TARouter& parallel) {
      require(serial.ta_net_list_.size() == parallel.ta_net_list_.size(), "Base TA wave changed the net count");
      for (size_t i = 0; i < serial.ta_net_list_.size(); ++i) {
        const auto& a = serial.ta_net_list_[i];
        const auto& b = parallel.ta_net_list_[i];
        require(a.edge_list.size() == b.edge_list.size() && a.node_list.size() == b.node_list.size(), "Base TA wave changed the topology");
        for (size_t edge = 0; edge < a.edge_list.size(); ++edge) {
          require(a.edge_list[edge].track_coord == b.edge_list[edge].track_coord, "Base TA wave changed a track assignment");
        }
        for (size_t node = 0; node < a.node_list.size(); ++node) {
          require(a.node_list[node].real_coord == b.node_list[node].real_coord, "Base TA wave changed a node coordinate");
        }
        const auto sa = serial.outputNet(a);
        const auto sb = parallel.outputNet(b);
        require(sa.size() == sb.size(), "Base TA wave changed the number of output segments");
        for (size_t j = 0; j < sa.size(); ++j) {
          require(sa[j].get_first() == sb[j].get_first() && sa[j].get_second() == sb[j].get_second(), "Base TA wave changed ordered output geometry");
        }
      }
    };
    const std::set<int32_t> reroute{0, 1, 2, 3};
    for (int32_t threads : {2, 4, 8}) {
      TARouter serial;
      TARouter parallel;
      initialize(serial);
      initialize(parallel);
      config.thread_number = 1;
      serial.assignTracksForNets();
      config.thread_number = threads;
      parallel.assignTracksForNets();
      compare(serial, parallel);
      require(serial.ta_net_list_[0].edge_list.front().track_coord == 100 && serial.ta_net_list_[1].edge_list.front().track_coord == 110
                  && serial.ta_net_list_[2].edge_list.front().track_coord == 100,
              "Base TA fixture must exercise tie-breaking and a dependency through a retried net");

      // Rip-up outside net 1's guide must invalidate net 3's score even when their guides are disjoint.
      for (auto* router : {&serial, &parallel}) {
        router->track_table_.addUsage({0, 100}, 502, 507, 1);
      }
      config.thread_number = 1;
      serial.assignTracksForNets(&reroute);
      config.thread_number = threads;
      parallel.assignTracksForNets(&reroute);
      compare(serial, parallel);
      require(serial.ta_net_list_[3].edge_list.front().track_coord == 100, "Ripup must remove old usage before the dependent net scores");

      if (threads == 8) {
        for (auto* router : {&serial, &parallel}) {
          router->track_table_.addUsage({0, 100}, 502, 507, 1);
        }
        config.thread_number = 1;
        serial.rerouteOverflowNets();
        config.thread_number = threads;
        parallel.rerouteOverflowNets();
        compare(serial, parallel);
        for (const auto* router : {&serial, &parallel}) {
          require(router->track_table_.getOverlap({0, 100}, 502, 507, 3).interval_num == 0, "Reroute must resolve the isolated overflow");
          for (const auto& net : router->ta_net_list_) {
            require(!net.straight_runs, "Early reroute exit must clear all straight runs");
          }
        }
      }
    }

    layer.get_track_axis().set_x_grid_list({make_grid(100, 10, 1)});
    fixture.ta_net_list_.clear();
    add_wire(2, 5, 95, 115);
    auto& vertical = fixture.ta_net_list_.emplace_back();
    vertical.net_idx = 1;
    vertical.node_list = {{{20, 2}, {102, 12, 0}, {}, {}}, {{20, 5}, {102, 27, 0}, {}, {}}};
    fixture.addEdge(vertical, 0, 1, 0, {95, 10, 115, 30}, false);
    add_wire(29, 32, 95, 115);
    const std::set<int32_t> alias_reroute{0, 1, 2};
    for (bool wrong_way_first : {false, true}) {
      if (wrong_way_first) {
        std::swap(fixture.ta_net_list_[0], fixture.ta_net_list_[1]);
      }
      for (int32_t threads : {2, 4, 8, 50}) {
        TARouter serial;
        TARouter parallel;
        initialize(serial);
        initialize(parallel);
        config.thread_number = 1;
        serial.assignTracksForNets();
        config.thread_number = threads;
        parallel.assignTracksForNets();
        compare(serial, parallel);
        // The horizontal and vertical guides are disjoint but compete for the same track key and span.
        require(serial.ta_net_list_[0].edge_list.front().track_coord == 100 && serial.ta_net_list_[1].edge_list.front().track_coord == 110,
                "Base TA must honor aliased H/V usage in either net order");

        // Existing wrong-way usage beyond the guide shares a track key with the last horizontal net.
        for (auto* router : {&serial, &parallel}) {
          router->track_table_.addUsage({0, 100}, 147, 162, 1);
        }
        config.thread_number = 1;
        serial.assignTracksForNets(&alias_reroute);
        config.thread_number = threads;
        parallel.assignTracksForNets(&alias_reroute);
        compare(serial, parallel);
        require(serial.ta_net_list_[2].edge_list.front().track_coord == 100, "Ripup must remove the old aliased H/V usage");
      }
    }
    std::swap(fixture.ta_net_list_[0], fixture.ta_net_list_[1]);

    fixture.ta_net_list_.clear();
    layer.get_track_axis().set_x_grid_list({});
    auto& upper = db.get_routing_layer_list()[1];
    upper.set_prefer_direction(Direction::kVertical);
    upper.set_min_width(2);
    upper.get_track_axis().set_x_grid_list({make_grid(502, 10, 1)});
    upper.get_prl_spacing_table().set_width_list({0});
    upper.get_prl_spacing_table().get_width_parallel_length_map().init(1, 1, 2);
    auto& vias = db.get_layer_via_master_list();
    auto saved_vias = std::exchange(vias, std::vector<std::vector<ViaMaster>>(1));
    auto& via = vias.front().emplace_back();
    via.get_below_enclosure() = {-4, -3, 4, 3, 0};
    via.get_above_enclosure() = {-3, -4, 3, 4, 1};

    // The off-grid commit adds track 105 to the candidate union scored on both edges.
    const int32_t off_grid_writer = add_wire(64, 67, 104, 106).net_idx;
    auto& off_grid_reader = add_wire(60, 63, 104, 106);
    const int32_t off_grid_reader_idx = off_grid_reader.net_idx;
    off_grid_reader.node_list.push_back({{67, 20}, {337, 102, 0}, {}, {}});
    fixture.addEdge(off_grid_reader, 1, 2, 0, {315, 109, 340, 111}, false);

    auto& via_net = fixture.ta_net_list_.emplace_back();
    const auto via_writer = static_cast<int32_t>(fixture.ta_net_list_.size() - 1);
    via_net.net_idx = via_writer;
    via_net.node_list = {{{100, 20}, {502, 102, 0}, {}, {}}, {{100, 20}, {502, 102, 1}, {}, {}}, {{108, 20}, {542, 102, 0}, {}, {}}};
    fixture.addEdge(via_net, 0, 1, 0, {}, true);
    fixture.addEdge(via_net, 0, 2, 0, {500, 102, 545, 102}, false);
    const int32_t lower_reader = add_wire(98, 103, 95, 115).net_idx;
    auto& upper_net = fixture.ta_net_list_.emplace_back();
    const auto upper_reader = static_cast<int32_t>(fixture.ta_net_list_.size() - 1);
    upper_net.net_idx = upper_reader;
    upper_net.node_list = {{{100, 18}, {502, 92, 1}, {}, {}}, {{100, 23}, {502, 117, 1}, {}, {}}};
    fixture.addEdge(upper_net, 0, 1, 1, {497, 90, 517, 120}, false);

    // Restore the wire start to 402 before retrying so scoring sees the committed interval [402, 407).
    add_wire(80, 81, 99, 101);
    auto& rollback = add_wire(80, 86, 95, 115);
    const int32_t rollback_reader = rollback.net_idx;
    rollback.node_list.push_back({{80, 25}, {402, 127, 0}, {}, {}});
    fixture.addEdge(rollback, 0, 2, 0, {410, 100, 410, 130}, false);

    const size_t dense_first = fixture.ta_net_list_.size();
    constexpr size_t kDenseNets = 640;
    for (size_t i = 0; i < kDenseNets; ++i) {
      add_wire(200, 205, 95, 115);
    }
    std::set<int32_t> all_nets;
    for (const auto& net : fixture.ta_net_list_) {
      all_nets.insert(net.net_idx);
    }
    auto saved_nets = std::exchange(db.get_net_list(), std::vector<Net>(fixture.ta_net_list_.size()));
    TARouter serial;
    TARouter parallel;
    initialize(serial);
    initialize(parallel);
    const auto assign_and_compare = [&](const std::set<int32_t>* overflow = nullptr) {
      config.thread_number = 1;
      serial.assignTracksForNets(overflow);
      config.thread_number = 8;
      parallel.assignTracksForNets(overflow);
      compare(serial, parallel);
      const auto& nets = serial.ta_net_list_;
      require(nets[off_grid_writer].edge_list[0].track_coord == 105 && nets[off_grid_reader_idx].edge_list[0].track_coord == 110
                  && nets[off_grid_reader_idx].edge_list[1].track_coord == 110,
              "Off-grid usage must invalidate every query against the run's candidate list");
      require(nets[lower_reader].edge_list[0].track_coord == 110 && nets[upper_reader].edge_list[0].track_coord == 512,
              "Via-enclosure usage must invalidate scoring on both adjacent layers");
    };
    assign_and_compare();
    require(serial.ta_net_list_[rollback_reader].edge_list[0].track_coord == 110 && serial.ta_net_list_[rollback_reader].node_list[0].real_coord.get_x() == 410,
            "A retry must restore the pre-speculation score span before updating node coordinates again");
    for (size_t i = 0; i < kDenseNets; ++i) {
      require(serial.ta_net_list_[dense_first + i].edge_list[0].track_coord == (i % 2 == 0 ? 100 : 110),
              "Dense commits must balance tracks in original net order across wave boundaries");
    }
    for (const auto* router : {&serial, &parallel}) {
      for (const auto& net : router->ta_net_list_) {
        require(!net.straight_runs, "The initial pass must release straight runs");
      }
    }

    for (int32_t iteration = 0; iteration < 3; ++iteration) {
      for (auto* router : {&serial, &parallel}) {
        router->track_table_.ripupNet(off_grid_writer);
        router->track_table_.ripupNet(via_writer);
      }
      assign_and_compare(&all_nets);
      for (auto* router : {&serial, &parallel}) {
        auto& runs = router->ta_net_list_[dense_first].straight_runs;
        require(runs.has_value() && runs->size() == 1, "Reroute must retain prepared runs");
        constexpr size_t kMarkerCapacity = 8;
        if (iteration == 0) {
          runs->reserve(kMarkerCapacity);
        } else {
          require(runs->capacity() >= kMarkerCapacity, "Later reroutes must reuse the prepared runs");
        }
      }
    }

    config.thread_number = 1;
    serial.rerouteOverflowNets();
    config.thread_number = 8;
    parallel.rerouteOverflowNets();
    compare(serial, parallel);
    for (const auto* router : {&serial, &parallel}) {
      const TATrackTable::Key key{0, 100};
      const auto& table = router->track_table_;
      const double history = table.getLocalHistoryCost(key, 1002, 1027);
      require(history == 250.0, "Persistent dense overflow must exercise all five reroute iterations");
      for (const auto& net : router->ta_net_list_) {
        require(!net.straight_runs, "Reroute must clear all caches after the final iteration");
      }
    }

    db.get_net_list() = std::move(saved_nets);
    vias = std::move(saved_vias);
    config.thread_number = saved_threads;
    db.set_detection_distance(saved_detection);
    db.get_routing_layer_list() = std::move(saved_layers);
    db.get_gcell_axis() = std::move(saved_axis);
    db.get_die() = std::move(saved_die);
  }

  static void testOrderedOutputAndSummary()
  {
    constexpr int32_t kNetCount = 8195;
    auto& db = RTDM.getDatabase();
    auto& nets = db.get_net_list();
    auto saved_nets = std::exchange(nets, std::vector<Net>(kNetCount));
    auto& detailed = db.get_net_detailed_result_map();
    auto saved_detailed = std::move(detailed);
    detailed.clear();
    auto& vias = db.get_layer_via_master_list();
    auto saved_vias = std::exchange(vias, std::vector<std::vector<ViaMaster>>(2));
    auto& summary = db.get_summary().ta_summary;
    auto saved_summary = summary;
    const int32_t saved_microns = db.get_micron_dbu();
    db.set_micron_dbu(3);
    for (int32_t l = 0; l < 2; ++l) {
      vias[l].emplace_back().set_cut_layer_idx(l);
    }

    const auto span = [](int32_t net) { return net % 7 == 0 ? 10000003 : net % 11 + 1; };
    TARouter router;
    for (int32_t i = kNetCount - 1; i >= 0; --i) {
      if (i == 1) {
        continue;
      }
      auto& net = router.ta_net_list_.emplace_back();
      net.net_idx = i;
      net.origin_net = &nets[i];
      const int32_t layer = i % 2;
      net.node_list = {{{0, 0}, {0, 9, layer}, {}, {}}, {{1, 0}, {span(i), 9, layer}, {}, {}}, {{0, 0}, {0, 9, layer + 1}, {}, {}}};
      router.addEdge(net, 0, 1, layer, {}, false);
      router.addEdge(net, 0, 2, layer, {}, true);
      net.edge_list.front().track_coord = 9;
    }
    detailed[1].emplace_back(LayerCoord{0, 9, 1}, LayerCoord{span(1), 9, 1});
    detailed[3] = detailed[1];

    RoutingSearchWorkers workers(4);
    router.outputNets(workers);
    require(detailed.size() == kNetCount, "Parallel output lost a detailed net result");
    int32_t next_net = 0;
    double total = 0.0;
    std::map<int32_t, double> per_layer;
    std::map<int32_t, int32_t> cut_counts;
    for (const auto& [id, segments] : detailed) {
      require(id == next_net++ && segments.size() == 1, "Detailed results lost ascending net order or emitted vias");
      const int32_t layer = id % 2;
      require(segments.front().get_first() == LayerCoord{0, 9, layer} && segments.front().get_second() == LayerCoord{span(id), 9, layer},
              "Parallel output changed the expected wire segment");
      const double length = span(id) / 1.0 / 3;
      total += length;
      per_layer[layer] += length;
      if (id != 1) {
        ++cut_counts[layer];
      }
    }
    router.updateSummary(workers);
    require(std::bit_cast<uint64_t>(summary.total_wire_length) == std::bit_cast<uint64_t>(total), "Parallel summary changed total wirelength bits");
    for (const auto& [layer, length] : per_layer) {
      require(std::bit_cast<uint64_t>(summary.routing_wire_length_map.at(layer)) == std::bit_cast<uint64_t>(length),
              "Parallel summary changed layer wirelength bits");
    }
    require(summary.total_via_num == kNetCount - 1 && summary.cut_via_num_map == cut_counts, "Parallel summary changed planned via counts");

    nets = std::move(saved_nets);
    detailed = std::move(saved_detailed);
    vias = std::move(saved_vias);
    summary = std::move(saved_summary);
    db.set_micron_dbu(saved_microns);
  }

  static void testThreadCountInvariantWaves()
  {
    auto& config = RTDM.getConfig();
    struct ThreadNumberGuard
    {
      int32_t& thread_number;
      const int32_t previous;
      ~ThreadNumberGuard() { thread_number = previous; }
    };
    const ThreadNumberGuard thread_guard{config.thread_number, config.thread_number};
    auto& database = RTDM.getDatabase();
    auto& die = database.get_die().get_real_rect();
    const auto saved_die = std::exchange(die, PlanarRect(0, 0, 1023, 127));
    const int32_t saved_detection = database.get_detection_distance();
    database.set_detection_distance(4);
    auto& layers = database.get_routing_layer_list();
    auto saved_layers = std::exchange(layers, std::vector<RoutingLayer>(1));
    constexpr int32_t layer_idx = 0;
    auto& layer = layers[layer_idx];
    layer.set_prefer_direction(Direction::kHorizontal);
    layer.set_min_width(6);
    auto& spacing = layer.get_prl_spacing_table();
    spacing.set_width_list({0});
    spacing.get_width_parallel_length_map().init(1, 1, 6);
    std::vector<int32_t> tracks{52, 59, 68, 75};
    layer.get_track_axis().set_y_grid_list(Utility::makeScaleGridList(tracks));

    TARouter serial_router;
    TARouter parallel_router;
    auto add_wire = [&](int32_t first_x, int32_t last_x, int32_t track, const PlanarRect& guide) -> TARouter::TANet& {
      auto& nets = serial_router.ta_net_list_;
      const auto net_idx = static_cast<int32_t>(nets.size());
      auto& net = nets.emplace_back();
      net.net_idx = net_idx;
      net.node_list = {{{0, 0}, {first_x, track, layer_idx}, {}, {}}, {{1, 0}, {last_x, track, layer_idx}, {}, {}}};
      serial_router.addEdge(net, 0, 1, layer_idx, guide, false);
      net.edge_list.front().track_coord = track;
      return net;
    };
    // Packing places net 2 in the first wave, so it takes its preferred track before net 1 can compete.
    add_wire(16, 32, 52, {16, 51, 112, 53});
    add_wire(64, 96, 52, {64, 48, 96, 59}).node_list.front().pin_ap_list.emplace_back(64, 59);
    add_wire(64, 96, 75, {64, 68, 96, 79}).node_list.front().pin_ap_list.emplace_back(64, 68);
    parallel_router.ta_net_list_ = serial_router.ta_net_list_;

    config.thread_number = 1;
    runTARefinement(serial_router);
    config.thread_number = 50;
    runTARefinement(parallel_router);

    constexpr std::array<int32_t, 3> expected_tracks{52, 52, 68};
    for (size_t i = 0; i < expected_tracks.size(); ++i) {
      const auto& serial = serial_router.ta_net_list_[i];
      const auto& parallel = parallel_router.ta_net_list_[i];
      const int32_t track = serial.edge_list.front().track_coord;
      require(track == expected_tracks[i], "TA must commit the competing move in wave order");
      require(track == parallel.edge_list.front().track_coord, "TA threads must choose identical tracks");
      for (size_t node = 0; node < serial.node_list.size(); ++node) {
        require(serial.node_list[node].real_coord == parallel.node_list[node].real_coord, "TA threads must produce identical node coordinates");
      }
      const auto serial_wires = serial_router.outputNet(serial);
      const auto parallel_wires = parallel_router.outputNet(parallel);
      require(serial_wires.size() == parallel_wires.size(), "TA threads must produce the same segment count");
      for (size_t j = 0; j < serial_wires.size(); ++j) {
        require(serial_wires[j].get_first() == parallel_wires[j].get_first() && serial_wires[j].get_second() == parallel_wires[j].get_second(),
                "TA threads must produce identical ordered output");
      }
    }

    // In each joint move, the second wire clears the first wire's replacement halo.
    serial_router.ta_net_list_.clear();
    add_wire(16, 32, 52, {16, 52, 32, 59}).node_list.front().pin_ap_list.emplace_back(16, 59);
    for (int32_t x : {400, 700}) {
      add_wire(x, x + 32, 52, {x, 52, x + 32, 59}).node_list.front().pin_ap_list.emplace_back(x, 59);
      add_wire(x, x + 32, 59, {x, 59, x + 32, 75}).node_list.front().pin_ap_list.emplace_back(x, 75);
    }
    parallel_router.ta_net_list_ = serial_router.ta_net_list_;
    config.thread_number = 1;
    runTARefinement(serial_router);
    config.thread_number = 50;
    runTARefinement(parallel_router);
    constexpr std::array<int32_t, 5> joint_tracks{59, 59, 75, 59, 75};
    for (size_t i = 0; i < joint_tracks.size(); ++i) {
      const auto& serial = serial_router.ta_net_list_[i];
      const auto& parallel = parallel_router.ta_net_list_[i];
      require(serial.edge_list.front().track_coord == joint_tracks[i] && parallel.edge_list.front().track_coord == joint_tracks[i],
              "Worker-built single and joint moves must match the expected serial tracks");
      const auto serial_wires = serial_router.outputNet(serial);
      const auto parallel_wires = parallel_router.outputNet(parallel);
      require(serial_wires.size() == parallel_wires.size(), "Worker-built geometry changed the segment count");
      for (size_t j = 0; j < serial_wires.size(); ++j) {
        require(serial_wires[j].get_first() == parallel_wires[j].get_first() && serial_wires[j].get_second() == parallel_wires[j].get_second(),
                "Worker-built geometry changed ordered joint output");
      }
    }

    layers = std::move(saved_layers);
    database.set_detection_distance(saved_detection);
    die = saved_die;
  }
};

}

int main()
{
  Logger::initInst();
  DataManager::initInst();
  testOverlapIndex();
  TARouterTestAccess::testThreadCountInvariantWaves();
  TARouterTestAccess::testViaStackIntersection();
  TARouterTestAccess::testBaseAssignmentWaves();
  TARouterTestAccess::testOrderedOutputAndSummary();
  DataManager::destroyInst();
  Logger::destroyInst();
  return 0;
}
