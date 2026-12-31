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
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include <omp.h>

#include <algorithm>
#include <array>
#include <functional>
#include <iostream>
#include <map>
#include <numeric>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include "DataManager.hpp"
#include "Logger.hpp"
#include "RoutingChecker.hpp"

namespace ilvs {

struct DataManagerTestAccess
{
  static void buildPhysicalGraph(DataManager& data_manager) { data_manager.buildPhysicalGraph(); }
};

}  // namespace ilvs

namespace {

ilvs::RoutingShape shape(int layer, int x1, int y1, int x2, int y2)
{
  ilvs::Shape rect;
  rect.set_layer_idx(layer);
  rect.set_ll_x(x1);
  rect.set_ll_y(y1);
  rect.set_ur_x(x2);
  rect.set_ur_y(y2);
  ilvs::RoutingShape result;
  result.set_shape(rect);
  result.set_layer_order(layer);
  return result;
}

ilvs::PhysicalGraph& graph()
{
  return LVSDM.getDatabase().get_def_data().get_physical_graph();
}

void pin(const std::string& net, const std::string& terminal, ilvs::RoutingShape rect)
{
  auto& routing = graph().getOrCreateNetRoutingGraph(net);
  int index = static_cast<int>(routing.get_routing_shape_list().size());
  routing.get_terminal_shape_idx_map()[terminal].push_back(index);
  routing.get_routing_shape_list().push_back(rect);
  routing.set_terminal_routing_shape_num(index + 1);
  auto& terminals = LVSDM.getDatabase().get_def_data().get_net_map()[net].get_terminal_name_list();
  if (std::find(terminals.begin(), terminals.end(), terminal) == terminals.end()) {
    terminals.push_back(terminal);
  }
  routing.set_driver_terminal_name(terminals.front());
}

void wire(const std::string& net, ilvs::RoutingShape rect)
{
  graph().getOrCreateNetRoutingGraph(net).get_routing_shape_list().push_back(rect);
}

void expect(bool condition, const std::string& message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void checkRouting(int expected_shorts, int expected_opens = 0)
{
  ilvs::RoutingChecker::initInst();
  LVSRC.check();
  ilvs::RoutingChecker::destroyInst();
  const auto& summary = LVSDM.getDatabase().get_summary().rc_summary;
  expect(summary.short_net_num == expected_shorts,
         "short components: expected " + std::to_string(expected_shorts) + ", got " + std::to_string(summary.short_net_num));
  expect(summary.open_net_num == expected_opens, "unexpected routing open count");
}

void check(int expected_shorts, int expected_opens = 0)
{
  ilvs::DataManagerTestAccess::buildPhysicalGraph(LVSDM);
  checkRouting(expected_shorts, expected_opens);
}

auto shapeKey(const ilvs::Shape& shape)
{
  return std::array{shape.get_layer_idx(), shape.get_ll_x(), shape.get_ll_y(), shape.get_ur_x(), shape.get_ur_y()};
}

std::vector<std::array<int32_t, 5>> shapeKeys(const std::vector<ilvs::Shape>& shapes)
{
  std::vector<std::array<int32_t, 5>> result;
  for (const auto& shape : shapes) {
    result.push_back(shapeKey(shape));
  }
  return result;
}

auto routingViolations()
{
  using Record = std::tuple<ilvs::ViolationType, std::string, std::string, std::vector<std::string>, std::vector<std::string>, std::vector<int32_t>,
                            std::vector<std::array<int32_t, 5>>>;
  std::vector<Record> result;
  for (const auto& violation : LVSDM.getDatabase().get_summary().rc_summary.violation_list) {
    result.emplace_back(violation.get_violation_type(), violation.get_net_name(), violation.get_driver_terminal_name(), violation.get_terminal_name_list(),
                        violation.get_related_net_name_list(), violation.get_component_id_list(), shapeKeys(violation.get_shape_list()));
  }
  return result;
}

// Checks the graph against every pair of shapes on dense random layers.
void checkRandomContacts(uint32_t seed, int max_width, int max_height)
{
  struct Node
  {
    int net = 0;
    ilvs::Shape rect;
  };
  struct Overlap
  {
    std::array<int, 4> key;  // layer, first net, second net, obstacle
    std::array<int, 4> rect;
  };
  constexpr int kNetNum = 60;
  std::mt19937 engine(seed);
  auto random = [&](int max) { return static_cast<int>(engine() % static_cast<uint32_t>(max + 1)); };
  auto random_shape = [&] {
    const int x = random(3000) - 1500, y = random(3000) - 1500;
    const int height = random(99) == 0 ? 3000 : random(max_height);
    return shape(random(1), x, y, x + random(max_width), y + height);
  };

  graph().get_power_net_name_set().insert("n0");
  graph().get_ground_net_name_set().insert("n1");
  std::vector<Node> nodes;
  std::vector<std::pair<int, int>> links;
  std::vector<int> offsets;
  for (int net = 0; net < kNetNum; ++net) {
    const std::string name = "n" + std::to_string(net);
    offsets.push_back(static_cast<int>(nodes.size()));
    const int terminal_num = random(20);
    for (int i = 0; i < terminal_num; ++i) {
      pin(name, "U" + std::to_string(net) + "_" + std::to_string(i) + "/A", random_shape());
    }
    for (int i = random(80); i >= 0; --i) {
      wire(name, random_shape());
    }
    auto& routing = graph().getOrCreateNetRoutingGraph(name);
    const auto& shapes = routing.get_routing_shape_list();
    for (int i = 0; i < static_cast<int>(shapes.size()); ++i) {
      nodes.push_back({net, shapes[i].get_shape()});
    }
    for (int i = random(3); i > 0; --i) {
      const int last = static_cast<int>(shapes.size()) - 1;
      const std::pair<int, int> via(random(last), random(last));
      routing.get_via_shape_idx_pair_list().push_back(via);
      links.emplace_back(offsets.back() + via.first, offsets.back() + via.second);
    }
  }
  offsets.push_back(static_cast<int>(nodes.size()));
  for (int i = 0; i < 300; ++i) {
    graph().addObstacleShape(random_shape().get_shape(), i % 7);
  }

  auto find = [](std::vector<int>& parents, int idx) {
    while (parents[idx] != idx) {
      idx = parents[idx] = parents[parents[idx]];
    }
    return idx;
  };
  // The root is always the first member, which is also how components are numbered.
  auto unite = [&](std::vector<int>& parents, int first, int second) {
    first = find(parents, first);
    second = find(parents, second);
    parents[std::max(first, second)] = std::min(first, second);
  };
  auto overlap = [](const ilvs::Shape& a, const ilvs::Shape& b) {
    return std::array{std::max(a.get_ll_x(), b.get_ll_x()), std::max(a.get_ll_y(), b.get_ll_y()), std::min(a.get_ur_x(), b.get_ur_x()),
                      std::min(a.get_ur_y(), b.get_ur_y())};
  };
  std::vector<int> all_parents(nodes.size());
  std::iota(all_parents.begin(), all_parents.end(), 0);
  std::vector<int> net_parents = all_parents;
  std::vector<Overlap> overlaps;
  auto connect = [&](int first, int second) {
    unite(all_parents, first, second);
    if (nodes[first].net == nodes[second].net) {
      unite(net_parents, first, second);
    }
  };
  for (int second = 0; second < static_cast<int>(nodes.size()); ++second) {
    const Node& b = nodes[second];
    for (int first = 0; first < second; ++first) {
      const Node& a = nodes[first];
      const auto rect = overlap(a.rect, b.rect);
      if (a.rect.get_layer_idx() != b.rect.get_layer_idx() || rect[0] > rect[2] || rect[1] > rect[3]) {
        continue;
      }
      connect(first, second);
      if (a.net != b.net) {
        overlaps.push_back({{b.rect.get_layer_idx(), a.net, b.net, -1}, rect});
      }
    }
    for (const auto& obstacle : graph().get_obstacle_shape_list()) {
      const auto rect = overlap(obstacle.shape, b.rect);
      if (obstacle.shape.get_layer_idx() == b.rect.get_layer_idx() && rect[0] < rect[2] && rect[1] < rect[3]) {
        overlaps.push_back({{b.rect.get_layer_idx(), b.net, -1, obstacle.obs_instance_id}, rect});
      }
    }
  }
  for (const auto& [first, second] : links) {
    connect(first, second);
  }

  // Overlaps of the same nets that touch each other share one marker.
  std::stable_sort(overlaps.begin(), overlaps.end(), [](const Overlap& a, const Overlap& b) { return a.key < b.key; });
  std::vector<int> marker_parents(overlaps.size());
  std::iota(marker_parents.begin(), marker_parents.end(), 0);
  for (size_t first = 0; first < overlaps.size(); ++first) {
    const auto& a = overlaps[first].rect;
    for (size_t second = first + 1; second < overlaps.size() && overlaps[second].key == overlaps[first].key; ++second) {
      const auto& b = overlaps[second].rect;
      if (a[0] <= b[2] && b[0] <= a[2] && a[1] <= b[3] && b[1] <= a[3]) {
        unite(marker_parents, static_cast<int>(first), static_cast<int>(second));
      }
    }
  }
  std::map<int, std::array<int, 4>> marker_bounds;
  for (int idx = 0; idx < static_cast<int>(overlaps.size()); ++idx) {
    const auto& rect = overlaps[idx].rect;
    auto& bounds = marker_bounds.try_emplace(find(marker_parents, idx), rect).first->second;
    bounds = {std::min(bounds[0], rect[0]), std::min(bounds[1], rect[1]), std::max(bounds[2], rect[2]), std::max(bounds[3], rect[3])};
  }
  std::multiset<std::pair<std::array<int, 4>, std::array<int, 4>>> expected_markers;
  for (const auto& [root, bounds] : marker_bounds) {
    expected_markers.emplace(overlaps[root].key, bounds);
  }

  ilvs::DataManagerTestAccess::buildPhysicalGraph(LVSDM);
  std::multiset<std::pair<std::array<int, 4>, std::array<int, 4>>> markers;
  for (const auto& marker : graph().get_short_marker_list()) {
    const auto& rect = marker.bounds;
    markers.emplace(std::array{rect.get_layer_idx(), marker.first_net_id, marker.second_net_id, marker.obs_instance_id},
                    std::array{rect.get_ll_x(), rect.get_ll_y(), rect.get_ur_x(), rect.get_ur_y()});
  }
  expect(!markers.empty() && markers == expected_markers, "short markers differ from the pairwise check");

  std::map<int, int> component_nodes;  // component id to its first node
  std::set<int> components;
  for (int net = 0; net < kNetNum; ++net) {
    const auto& ids = *graph().getNetRoutingShapeComponentIdList(net);
    const auto* pg_ids = graph().getPGNetRoutingShapeComponentIdList(net);
    expect((pg_ids != nullptr) == (net < 2), "wrong PG nets");
    std::map<int, int> pg_component_nodes;
    for (int idx = 0; idx < static_cast<int>(ids.size()); ++idx) {
      const int node = offsets[net] + idx;
      components.insert(find(all_parents, node));
      expect(component_nodes.try_emplace(ids[idx], node).first->second == find(all_parents, node), "components differ from the pairwise check");
      if (pg_ids != nullptr) {
        expect(pg_component_nodes.try_emplace((*pg_ids)[idx], node).first->second == find(net_parents, node),
               "PG components differ from the pairwise check");
      }
    }
  }
  expect(components.size() == component_nodes.size() && components.size() > 1, "wrong number of components");
}

using ShortNetSets = std::multiset<std::vector<std::string>>;

ShortNetSets shortNetSets()
{
  ShortNetSets result;
  for (const auto& violation : LVSDM.getDatabase().get_summary().rc_summary.violation_list) {
    if (violation.get_violation_type() == ilvs::ViolationType::kRoutingShort) {
      auto names = violation.get_related_net_name_list();
      std::sort(names.begin(), names.end());
      result.insert(names);
    }
  }
  return result;
}

void expectShortNets(const ShortNetSets& expected)
{
  expect(shortNetSets() == expected, "wrong short violation net ownership or count");
}

}  // namespace

int main()
{
  ilvs::Logger::initInst();
  ilvs::DataManager::initInst();
  const std::vector<std::pair<std::string, std::function<void()>>> tests = {
      {"weak_driver_uses_one_common_component",
       [] {
         pin("bus", "U1/Y", shape(0, 0, 0, 10, 10));
         pin("bus", "U1/Y", shape(0, 100, 0, 110, 10));
         pin("bus", "U2/A", shape(0, 110, 0, 120, 10));
         graph().getNetRoutingGraph("bus")->getOrCreateTerminalPorts("U1/Y").groups = {{0}, {1}};
         checkRouting(0);
         check(0);
         pin("bus", "U3/A", shape(0, 10, 0, 20, 10));
         check(0, 1);
         wire("foreign", shape(0, 20, 2, 100, 3));
         check(1, 1);
         wire("bus", shape(0, 20, 4, 100, 5));
         check(1);
       }},
      {"weak_sink_is_not_a_feedthrough",
       [] {
         pin("bus", "U1/Y", shape(0, 0, 0, 10, 10));
         pin("bus", "U2/A", shape(0, 100, 0, 110, 10));
         pin("bus", "U2/A", shape(0, 10, 0, 20, 10));
         auto& ports = graph().getNetRoutingGraph("bus")->getOrCreateTerminalPorts("U2/A");
         ports.groups = {{1}, {2}};
         check(0);
         ports.must_join_all_ports = true;
         check(0, 1);
         checkRouting(0, 1);
         ports.must_join_all_ports = false;
         pin("bus", "U3/A", shape(0, 110, 0, 120, 10));
         check(0, 1);
         const auto& opens = LVSDM.getDatabase().get_summary().rc_summary.violation_list;
         expect(opens.front().get_terminal_name_list() == std::vector<std::string>{"U3/A"}, "wrong weak sink open");
       }},
      {"owner_aware_obstacle_contacts",
       [] {
         int id = graph().getOrCreateObsInstanceId("path/U1");
         graph().addObstacleShape(shape(1, 0, 0, 100, 100).get_shape(), id);
         pin("own", "path/U1/A", shape(1, 10, 10, 20, 20));
         pin("flush", "U2/A", shape(1, 100, 0, 120, 10));
         check(0);
         pin("foreign", "U3/A", shape(1, 50, 50, 60, 60));
         wire("foreign", shape(1, 70, 70, 80, 80));
         check(1);
         expectShortNets({{"foreign"}});
         expect(graph().get_short_marker_list().size() == 2, "expected two obstacle sites");
       }},
      {"unconnected_pin_bridges_only_foreign_contacts",
       [] {
         const int owner = graph().getOrCreateObsInstanceId("U1");
         const int id = graph().addUnconnectedPin(owner);
         auto* floating = graph().getNetRoutingGraph(id);
         floating->get_routing_shape_list() = {shape(1, 10, 10, 20, 20), shape(1, 40, 10, 50, 20)};
         floating->get_terminal_shape_idx_map()["U1/NC"] = {0, 1};
         floating->set_terminal_routing_shape_num(2);
         pin("own", "U1/A", shape(1, 12, 20, 14, 30));
         pin("first", "U2/A", shape(1, 0, 0, 10, 10));
         wire("second", shape(1, 50, 10, 60, 20));
         check(1);
         expectShortNets({{"first", "second"}});
         const auto& markers = graph().get_short_marker_list();
         expect(markers.size() == 2, "missing edge or corner contact");
         for (const auto& marker : markers) {
           expect(marker.second_net_id < 0 && marker.obs_instance_id == owner, "unconnected pin leaked as a net");
         }
         floating->getOrCreateTerminalPorts("U1/NC").groups = {{0}, {1}};
         check(2);
         expectShortNets({{"first"}, {"second"}});
       }},
      {"dense_local_sweep_matches_physical_components",
       [] {
         std::mt19937 random(17);
         for (int iteration = 0; iteration < 5; ++iteration) {
           LVSDM.getDatabase().reset();
           // A distant outlier leaves all other rectangles in one strip.
           for (int i = 0; i < 1200; ++i) {
             int x = random() % 250, y = random() % 250;
             pin("dense", "U" + std::to_string(i) + "/A", shape(1, x, y, x + random() % 15, y + random() % 15));
           }
           pin("dense", "OUTLIER/A", shape(1, 100, 10000, 101, 10001));
           checkRouting(0, 1);
           const auto fallback = routingViolations();
           check(0, 1);
           expect(routingViolations() == fallback, "dense sweep and full graph disagree");
         }
       }},
      {"coincident_shapes_in_one_strip",
       [] {
         pin("dense", "U1/Y", shape(1, 0, 0, 10, 0));
         pin("dense", "U2/A", shape(1, 20, 0, 30, 0));
         for (int i = 0; i < 20000; ++i) {
           wire("dense", shape(1, 10, 0, 20, 0));
         }
         checkRouting(0);
       }},
      {"large_shorted_net_uses_local_strip_sweep",
       [] {
         pin("fanout", "U1/Y", shape(1, 0, -10000, 2, -9999));
         pin("fanout", "U2/A", shape(1, 100, 9999, 101, 10000));
         for (int y = -10000; y <= 10000; y += 4) {
           wire("fanout", shape(1, 2, y, 100, y + 1));
         }
         wire("foreign", shape(1, 10, -10000, 11, 10000));
         check(1, 1);
         wire("fanout", shape(1, 50, -10000, 51, 10000));
         check(1);
       }},
      {"random_contacts_match_the_pairwise_check",
       [] {
         for (uint32_t seed = 0; seed < 4; ++seed) {
           for (const auto& [max_width, max_height] : {std::pair{20, 20}, std::pair{150, 4}, std::pair{4, 150}}) {
             LVSDM.getDatabase().reset();
             checkRandomContacts(seed, max_width, max_height);
           }
         }
       }},
      {"wire_to_foreign_terminal_only_net",
       [] {
         pin("victim", "U/A", shape(0, 0, 0, 10, 10));
         wire("aggressor", shape(0, 9, 5, 20, 6));
         check(1);
       }},
      {"wire_before_foreign_signal_pin_still_shorts",
       [] {
         wire("aggressor", shape(0, 9, 5, 20, 6));
         pin("victim", "U/A", shape(0, 0, 0, 10, 10));
         check(1);
         expectShortNets({{"aggressor", "victim"}});
       }},
      {"signal_pin_area_overlap_without_wire_is_a_short",
       [] {
         pin("first", "U1/A", shape(0, 0, 0, 10, 10));
         pin("second", "U2/A", shape(0, 5, 5, 15, 15));
         check(1);
         expectShortNets({{"first", "second"}});
         expect(graph().get_component_shape_list(graph().get_short_component_id_list().front()).size() == 2, "pin-only short lost its geometry");
       }},
      {"signal_pin_shared_edge_without_wire_is_a_short",
       [] {
         pin("first", "U1/A", shape(0, 0, 0, 10, 10));
         pin("second", "U2/A", shape(0, 10, 0, 20, 10));
         check(1);
         expectShortNets({{"first", "second"}});
       }},
      {"signal_pin_shared_corner_without_wire_is_a_short",
       [] {
         pin("first", "U1/A", shape(0, 0, 0, 10, 10));
         pin("second", "U2/A", shape(0, 10, 10, 20, 20));
         check(1);
         expectShortNets({{"first", "second"}});
       }},
      {"signal_power_pin_contact_without_wire_is_a_short",
       [] {
         graph().get_power_net_name_set().insert("VDD");
         pin("VDD", "U1/VDD", shape(0, 0, 0, 10, 10));
         pin("signal", "U2/A", shape(0, 10, 0, 20, 10));
         check(1);
         expectShortNets({{"VDD", "signal"}});
       }},
      {"signal_ground_pin_contact_without_wire_is_a_short",
       [] {
         graph().get_ground_net_name_set().insert("VSS");
         pin("signal", "U1/A", shape(0, 0, 0, 10, 10));
         pin("VSS", "U2/VSS", shape(0, 10, 0, 20, 10));
         check(1);
         expectShortNets({{"VSS", "signal"}});
       }},
      {"power_ground_pin_contact_without_wire_is_a_short",
       [] {
         graph().get_power_net_name_set().insert("VDD");
         graph().get_ground_net_name_set().insert("VSS");
         pin("VDD", "U1/VDD", shape(0, 0, 0, 10, 10));
         pin("VSS", "U2/VSS", shape(0, 10, 0, 20, 10));
         check(1);
         expectShortNets({{"VDD", "VSS"}});
       }},
      {"pin_one_dbu_gap_is_not_a_short",
       [] {
         pin("first", "U1/A", shape(0, 0, 0, 10, 10));
         pin("second", "U2/A", shape(0, 11, 0, 20, 10));
         check(0);
       }},
      {"pins_on_different_layers_are_not_a_short",
       [] {
         pin("first", "U1/A", shape(0, 0, 0, 10, 10));
         pin("second", "U2/A", shape(1, 0, 0, 10, 10));
         check(0);
       }},
      {"pin_bounding_box_overlap_without_rect_contact_is_not_a_short",
       [] {
         pin("first", "U1/A", shape(0, 0, 0, 2, 2));
         pin("first", "U1/A", shape(0, 8, 0, 10, 2));
         pin("second", "U2/A", shape(0, 4, 0, 6, 2));
         check(0);
       }},
      {"multiple_rect_contacts_in_one_component_report_one_short",
       [] {
         pin("first", "U1/A", shape(0, 0, 0, 10, 10));
         pin("first", "U1/A", shape(0, 20, 0, 30, 10));
         pin("second", "U2/A", shape(0, 5, 5, 15, 15));
         pin("second", "U2/A", shape(0, 25, 5, 35, 15));
         check(1);
         expectShortNets({{"first", "second"}});
         expect(graph().get_component_shape_list(graph().get_short_component_id_list().front()).size() == 4, "multi-RECT short lost or duplicated geometry");
       }},
      {"separate_pin_contacts_between_same_nets_report_two_components",
       [] {
         pin("first", "U1/A", shape(0, 0, 0, 10, 10));
         pin("first", "U2/A", shape(0, 20, 0, 30, 10));
         pin("second", "U3/A", shape(0, 5, 5, 15, 15));
         pin("second", "U4/A", shape(0, 25, 5, 35, 15));
         check(2, 2);
         expectShortNets({{"first", "second"}, {"first", "second"}});
       }},
      {"three_net_pin_contact_chain_reports_all_nets",
       [] {
         pin("first", "U1/A", shape(0, 0, 0, 10, 10));
         pin("second", "U2/A", shape(0, 10, 0, 20, 10));
         pin("third", "U3/A", shape(0, 20, 0, 30, 10));
         check(1);
         expectShortNets({{"first", "second", "third"}});
       }},
      {"foreign_pin_bypass_does_not_hide_same_net_open",
       [] {
         pin("victim", "U1/A", shape(0, 0, 0, 10, 10));
         pin("victim", "U2/A", shape(0, 20, 0, 30, 10));
         pin("bridge", "U3/A", shape(0, 5, 5, 25, 6));
         checkRouting(0, 1);
         const auto fallback = routingViolations();
         check(1, 1);
         auto physical_graph_result = routingViolations();
         physical_graph_result.erase(std::remove_if(physical_graph_result.begin(), physical_graph_result.end(),
                                                    [](const auto& violation) { return std::get<0>(violation) != ilvs::ViolationType::kRoutingOpen; }),
                                     physical_graph_result.end());
         expect(physical_graph_result == fallback, "physical components changed the open under a foreign bridge");
         expectShortNets({{"bridge", "victim"}});
         const auto& violations = LVSDM.getDatabase().get_summary().rc_summary.violation_list;
         auto open = std::find_if(violations.begin(), violations.end(),
                                  [](const auto& violation) { return violation.get_violation_type() == ilvs::ViolationType::kRoutingOpen; });
         expect(open != violations.end() && open->get_net_name() == "victim" && open->get_terminal_name_list() == std::vector<std::string>{"U2/A"},
                "foreign pin bypass masked the disconnected terminal");
         expect(shapeKeys(open->get_shape_list()) == std::vector{std::array{0, 20, 0, 30, 10}}, "foreign bridge changed the disconnected shapes");
       }},
      {"pin_contacts_across_three_layers_join_through_one_terminal",
       [] {
         pin("victim", "U/A", shape(0, 0, 0, 10, 10));
         pin("victim", "U/A", shape(1, 100, 100, 110, 110));
         pin("victim", "U/A", shape(2, 200, 200, 210, 210));
         pin("first", "U1/A", shape(0, 10, 0, 20, 10));
         pin("second", "U2/A", shape(1, 110, 100, 120, 110));
         pin("third", "U3/A", shape(2, 210, 200, 220, 210));
         check(1);
         expectShortNets({{"first", "second", "third", "victim"}});
       }},
      {"three_disjoint_wire_to_pin_edge_contacts",
       [] {
         pin("net_a0", "U1/A", shape(0, 100, 100, 400, 190));
         wire("net_b0", shape(0, 375, 189, 400, 190));
         pin("net_a1", "U2/A", shape(0, 600, 100, 900, 190));
         wire("net_b1", shape(0, 875, 189, 900, 190));
         pin("net_a2", "U3/Y", shape(0, 1100, 300, 1475, 390));
         wire("net_b2", shape(0, 1100, 365, 1105, 390));
         check(3);
         std::set<std::vector<std::string>> pairs;
         for (auto id : graph().get_short_component_id_list()) {
           auto names = graph().get_component_net_name_list(id);
           std::sort(names.begin(), names.end());
           pairs.insert(names);
         }
         expect(pairs == std::set<std::vector<std::string>>{{"net_a0", "net_b0"}, {"net_a1", "net_b1"}, {"net_a2", "net_b2"}},
                "wrong short net ownership");
       }},
      {"same_net_wire_pin_is_connected",
       [] {
         pin("n", "U1/A", shape(0, 0, 0, 10, 10));
         pin("n", "U2/A", shape(0, 20, 0, 30, 10));
         wire("n", shape(0, 9, 5, 21, 6));
         check(0);
       }},
      {"separated_signal_pins_still_report_open",
       [] {
         pin("n", "U1/A", shape(0, 0, 0, 10, 10));
         pin("n", "U2/A", shape(0, 20, 0, 30, 10));
         check(0, 1);
       }},
      {"sparse_opens_across_multiple_scheduling_chunks",
       [] {
         // Span multiple guided scheduling chunks, with an open and a foreign bridge in different chunks.
         for (int i = 0; i < 512; ++i) {
           const auto net = "signal_" + std::to_string(1000 + i);
           const int y = i * 20;
           pin(net, net + "/Y", shape(0, 0, y, 10, y + 10));
           pin(net, net + "/A", shape(0, 20, y, 30, y + 10));
           if (i == 260) {
             wire("bridge", shape(0, 9, y, 21, y + 1));
           } else if (i % 100 != 0) {
             wire(net, shape(0, 9, y, 21, y + 1));
           }
         }
         check(1, 7);
         expectShortNets({{"bridge", "signal_1260"}});
         std::vector<std::string> opens;
         for (const auto& violation : LVSDM.getDatabase().get_summary().rc_summary.violation_list) {
           if (violation.get_violation_type() == ilvs::ViolationType::kRoutingOpen) {
             opens.push_back(violation.get_net_name());
           }
         }
         expect(opens == std::vector<std::string>{"signal_1000", "signal_1100", "signal_1200", "signal_1260", "signal_1300", "signal_1400", "signal_1500"},
                "parallel open collection lost net-name order");
       }},
      {"physical_graph_and_local_sweep_agree",
       [] {
         pin("clean", "C1/A", shape(0, 0, 0, 10, 10));
         pin("clean", "C2/A", shape(1, 20, 0, 30, 10));
         pin("clean", "C3/A", shape(1, 28, 0, 40, 10));
         wire("clean", shape(0, 9, 5, 21, 6));
         wire("clean", shape(1, 20, 5, 21, 6));
         graph().getNetRoutingGraph("clean")->get_via_shape_idx_pair_list().emplace_back(3, 4);
         pin("z_open", "Z1/A", shape(0, 0, 20, 10, 30));
         pin("z_open", "Z2/A", shape(0, 20, 20, 30, 30));
         wire("z_open", shape(0, 29, 25, 35, 26));
         pin("a_open", "A1/A", shape(0, 0, 40, 10, 50));
         pin("a_open", "A2/A", shape(0, 20, 40, 30, 50));

         // No physical graph has been built, even though the routing geometry is available.
         checkRouting(0, 2);
         auto fallback = routingViolations();
         check(0, 2);
         expect(routingViolations() == fallback, "physical component IDs changed routing results");
         const auto& violations = LVSDM.getDatabase().get_summary().rc_summary.violation_list;
         expect(violations[0].get_net_name() == "a_open" && violations[1].get_net_name() == "z_open", "routing opens are out of net-name order");
         expect(violations[1].get_violation_type() == ilvs::ViolationType::kRoutingOpen && violations[1].get_driver_terminal_name() == "Z1/A"
                    && violations[1].get_terminal_name_list() == std::vector<std::string>{"Z2/A"},
                "open net has incorrect terminal details");
         expect(shapeKeys(violations[1].get_shape_list()) == std::vector{std::array{0, 20, 20, 30, 30}, std::array{0, 29, 25, 35, 26}},
                "open net has incorrect disconnected shapes");
       }},
      {"lazy_terminal_components_match_shape_ids_and_allow_mutation",
       [] {
         graph().get_power_net_name_set().insert("VDD");
         pin("VDD", "U1/VDD", shape(0, 0, 0, 10, 10));
         pin("VDD", "U1/VDD", shape(1, 0, 0, 10, 10));
         pin("VDD", "U2/VDD", shape(1, 20, 0, 30, 10));
         auto& terminals = graph().getNetRoutingGraph("VDD")->get_terminal_shape_idx_map();
         terminals.at("U1/VDD").insert(terminals.at("U1/VDD").begin(), -1);
         terminals["INVALID/VDD"] = {-1, 100};
         check(0, 1);
         const ilvs::PhysicalGraph& physical_graph = graph();
         int32_t net_id = physical_graph.getNetId("VDD");
         const auto& ids = *physical_graph.getNetRoutingShapeComponentIdList(net_id);
         expect(ids[0] == ids[1] && ids[0] != ids[2], "same-terminal union or island separation failed");
         expect(physical_graph.findTerminalComponentId(net_id, "U1/VDD") == ids[0], "lazy lookup did not skip an invalid shape index");
         expect(physical_graph.findTerminalComponentId(net_id, "U2/VDD") == ids[2], "lazy lookup returned the wrong island");
         expect(physical_graph.findTerminalComponentId(net_id, "INVALID/VDD") == -1, "invalid shapes returned a component");
         const auto& materialized = physical_graph.get_terminal_component_map();
         expect(materialized.size() == 2 && materialized.at("U1/VDD") == ids[0] && materialized.at("U2/VDD") == ids[2],
                "materialized terminal components differ from shape components");
         graph().get_terminal_component_map()["U1/VDD"] = 123;
         expect(physical_graph.findTerminalComponentId(net_id, "U1/VDD") == 123, "direct map mutation was ignored");
         check(0, 1);
         expect(physical_graph.get_terminal_component_map().at("U1/VDD") == (*physical_graph.getNetRoutingShapeComponentIdList(net_id))[0],
                "graph rebuild retained a directly mutated component");
       }},
      {"one_dbu_gap_is_not_a_short",
       [] {
         pin("victim", "U/A", shape(0, 0, 0, 10, 10));
         wire("aggressor", shape(0, 11, 5, 20, 6));
         check(0);
       }},
      {"different_layers_are_not_a_short",
       [] {
         pin("victim", "U/A", shape(0, 0, 0, 10, 10));
         wire("aggressor", shape(1, 0, 0, 10, 10));
         check(0);
       }},
      {"via_enclosure_to_foreign_signal_pin",
       [] {
         pin("victim", "U/A", shape(0, 0, 0, 10, 10));
         auto& routing = graph().getOrCreateNetRoutingGraph("aggressor");
         routing.get_routing_shape_list() = {shape(0, 9, 5, 12, 8), shape(1, 9, 5, 12, 8)};
         routing.get_via_shape_idx_pair_list().emplace_back(0, 1);
         check(1);
       }},
      {"pad_overlap_without_wire_stays_connected",
       [] {
         pin("pad", "PIN/IN", shape(0, 0, 0, 10, 10));
         pin("pad", "PAD/PAD", shape(0, 5, 5, 15, 15));
         check(0);
         auto& components = graph().get_terminal_component_map();
         expect(components.at("PIN/IN") == components.at("PAD/PAD"), "same-net pad contact was lost");
       }},
      {"same_net_signal_pin_abutment_is_connected",
       [] {
         pin("n", "U1/A", shape(0, 0, 0, 10, 10));
         pin("n", "U2/A", shape(0, 10, 0, 20, 10));
         check(0);
         auto& components = graph().get_terminal_component_map();
         expect(components.at("U1/A") == components.at("U2/A"), "same-net signal pin abutment was lost");
       }},
      {"pg_pin_abutment_is_preserved",
       [] {
         graph().get_power_net_name_set().insert("VDD");
         pin("VDD", "U1/VDD", shape(0, 0, 0, 10, 10));
         pin("VDD", "U2/VDD", shape(0, 10, 0, 20, 10));
         check(0);
         auto& components = graph().get_terminal_component_map();
         expect(components.at("U1/VDD") == components.at("U2/VDD"), "PG abutment was lost");
       }},
      {"same_terminal_multilayer_shapes_join_after_layer_scan",
       [] {
         pin("victim", "U/A", shape(0, 0, 0, 10, 10));
         pin("victim", "U/A", shape(1, 100, 100, 110, 110));
         wire("first", shape(0, 9, 5, 20, 6));
         wire("second", shape(1, 109, 105, 120, 106));
         check(1);
         auto names = graph().get_component_net_name_list(graph().get_short_component_id_list().front());
         expect(std::set<std::string>(names.begin(), names.end()) == std::set<std::string>{"victim", "first", "second"}, "same terminal did not join layers");
       }},
  };
  int failed = 0;
  std::map<std::string, decltype(routingViolations())> single_thread_violations;
  omp_set_dynamic(0);
  for (int thread_number : {1, 4}) {
    omp_set_num_threads(thread_number);
    for (const auto& [name, run] : tests) {
      LVSDM.getDatabase().reset();
      LVSDM.getConfig().thread_number = thread_number;
      graph().reserveNetNum(20);
      try {
        run();
        if (thread_number == 1) {
          single_thread_violations[name] = routingViolations();
        } else {
          expect(routingViolations() == single_thread_violations.at(name), "ordered routing violations differ between one and four threads");
        }
        std::cout << "RESULT PASS " << name << " threads=" << thread_number << '\n';
      } catch (const std::exception& error) {
        ++failed;
        std::cout << "RESULT FAIL " << name << " threads=" << thread_number << ": " << error.what() << '\n';
      }
    }
  }
  ilvs::DataManager::destroyInst();
  ilvs::Logger::destroyInst();
  return failed == 0 ? 0 : 1;
}
