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
#include "RoutingChecker.hpp"

#include <iterator>

#include "DisjointSet.hpp"
#include "LVSHeader.hpp"
#include "Logger.hpp"
#include "Summary.hpp"
#include "Utility.hpp"

namespace ilvs {

struct RoutingChecker::RoutingCheck
{
  std::string net_name;
  std::string driver_terminal_name;
  std::vector<std::string> disconnected_terminal_name_list;
  std::vector<Shape> disconnected_shape_list;
};

namespace {

struct RoutingCheckTask
{
  const std::string* net_name = nullptr;
  const Net* net = nullptr;
  const NetRoutingGraph* routing_graph = nullptr;
  int32_t net_id = -1;
};

// A dense strip may still contain thousands of overlapping rectangles.
// Sweep in X and index the Y endpoints. Each tree node keeps the longest
// active reach among full covers, and among all entries in its subtree.
void sweepDenseStrip(const std::vector<RoutingShape>& shapes, const std::vector<int32_t>& sorted, DisjointSet& graph)
{
  auto rect = [&](int32_t idx) -> const Shape& { return shapes[idx].get_shape(); };
  std::vector<int32_t> endpoints;
  endpoints.reserve(2 * sorted.size());
  for (int32_t idx : sorted) {
    endpoints.push_back(rect(idx).get_ll_y());
    endpoints.push_back(rect(idx).get_ur_y());
  }
  endpoints = Utility::getSortedUniqueList(std::move(endpoints));
  struct Interval
  {
    int32_t cover = -1;
    int32_t farthest = -1;
    bool joined = true;
  };
  std::vector<Interval> tree(4 * endpoints.size());
  auto extend = [&](int32_t& previous, int32_t idx) {
    if (previous < 0 || rect(previous).get_ur_x() < rect(idx).get_ur_x()) {
      previous = idx;
    }
  };
  // After a full cover all active entries in the subtree are connected.
  // Only partial insertions invalidate that fact, at most twice per level.
  auto join = [&](auto&& self, size_t node, int32_t idx) -> void {
    auto& interval = tree[node];
    const auto active = [&](int32_t prev) { return prev >= 0 && rect(prev).get_ur_x() >= rect(idx).get_ll_x(); };
    if (!active(interval.farthest)) {
      return;
    }
    graph.unite(interval.farthest, idx);
    if (!interval.joined) {
      if (active(interval.cover)) {
        graph.unite(interval.cover, idx);
      }
      self(self, 2 * node, idx);
      self(self, 2 * node + 1, idx);
      interval.joined = true;
    }
  };
  auto insert = [&](auto&& self, size_t node, size_t lo, size_t hi, int32_t idx) -> void {
    auto& interval = tree[node];
    const auto& box = rect(idx);
    if (box.get_ll_y() <= endpoints[lo] && endpoints[hi] <= box.get_ur_y()) {
      join(join, node, idx);
      extend(interval.cover, idx);
      interval.joined = true;
    } else {
      if (interval.cover >= 0 && rect(interval.cover).get_ur_x() >= box.get_ll_x()) {
        graph.unite(interval.cover, idx);
      }
      interval.joined = false;
      const size_t mid = (lo + hi) / 2;
      if (box.get_ll_y() <= endpoints[mid]) {
        self(self, node * 2, lo, mid, idx);
      }
      if (box.get_ur_y() >= endpoints[mid + 1]) {
        self(self, node * 2 + 1, mid + 1, hi, idx);
      }
    }
    extend(interval.farthest, idx);
  };
  for (int32_t idx : sorted) {
    insert(insert, 1, 0, endpoints.size() - 1, idx);
  }
}

void connectLayer(const std::vector<RoutingShape>& shapes, std::vector<int32_t>& indices, DisjointSet& graph)
{
  auto rect = [&](int32_t idx) -> const Shape& { return shapes[idx].get_shape(); };
  constexpr size_t kStripSize = 512;
  auto sweep = [&](std::vector<int32_t>& entries) {
    std::sort(entries.begin(), entries.end(), [&](auto a, auto b) { return rect(a).get_ll_x() < rect(b).get_ll_x(); });
    if (entries.size() > kStripSize) {
      sweepDenseStrip(shapes, entries, graph);
      return;
    }
    for (size_t i = 0; i < entries.size(); ++i) {
      const auto& first = rect(entries[i]);
      for (size_t j = i + 1; j < entries.size() && rect(entries[j]).get_ll_x() <= first.get_ur_x(); ++j) {
        const auto& second = rect(entries[j]);
        if (first.get_ll_y() <= second.get_ur_y() && second.get_ll_y() <= first.get_ur_y()) {
          graph.unite(entries[i], entries[j]);
        }
      }
    }
  };
  if (indices.size() <= kStripSize) {
    sweep(indices);
    return;
  }
  int32_t lower = INT32_MAX, upper = INT32_MIN;
  int64_t height_sum = 0;
  for (auto idx : indices) {
    const auto& box = rect(idx);
    lower = std::min(lower, box.get_ll_y());
    upper = std::max(upper, box.get_ur_y());
    height_sum += static_cast<int64_t>(box.get_ur_y()) - box.get_ll_y();
  }
  const int64_t height = static_cast<int64_t>(upper) - lower + 1;
  const int64_t avg = std::max<int64_t>(1, height_sum / static_cast<int64_t>(indices.size()));
  const int64_t count = std::max<int64_t>(1, std::min<int64_t>((indices.size() + kStripSize - 1) / kStripSize, height / avg));
  if (count == 1) {
    sweep(indices);
    return;
  }
  const int64_t step = (height + count - 1) / count;
  auto strip = [&](int64_t y) { return (y - lower) / step; };
  std::vector<std::vector<int32_t>> strips(count);
  for (auto idx : indices) {
    for (auto bin = strip(rect(idx).get_ll_y()); bin <= strip(rect(idx).get_ur_y()); ++bin) {
      strips[bin].push_back(idx);
    }
  }
  for (auto& entries : strips) {
    sweep(entries);
  }
}

}  // namespace

struct RoutingChecker::RCModel
{
  std::vector<RoutingCheckTask> routing_check_task_list;
  std::vector<RoutingCheck> routing_check_list;
  std::vector<int32_t> short_component_id_list;
  std::vector<uint8_t> is_short_component;
};

// public

void RoutingChecker::initInst()
{
  if (_rc_instance == nullptr) {
    _rc_instance = new RoutingChecker();
  }
}

RoutingChecker& RoutingChecker::getInst()
{
  if (_rc_instance == nullptr) {
    LVSLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_rc_instance;
}

void RoutingChecker::destroyInst()
{
  if (_rc_instance != nullptr) {
    delete _rc_instance;
    _rc_instance = nullptr;
  }
}

// function

void RoutingChecker::check()
{
  Monitor monitor;
  LVSLOG.info(Loc::current(), "Starting...");

  Monitor stage_monitor;
  RCModel rc_model = initRCModel();
  LVSLOG.info(Loc::current(), "Initialized routing check model", stage_monitor.getStatsInfo());
  checkRouting(rc_model);
  LVSLOG.info(Loc::current(), "Checked net routing connectivity", stage_monitor.getStatsInfo());
  checkShort(rc_model);
  LVSLOG.info(Loc::current(), "Checked physical shorts", stage_monitor.getStatsInfo());
  updateSummary(rc_model);
  LVSLOG.info(Loc::current(), "Summarized routing checks", stage_monitor.getStatsInfo());

  LVSLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

RoutingChecker::RCModel RoutingChecker::initRCModel()
{
  DefData& def_data = LVSDM.getDatabase().get_def_data();
  std::unordered_map<std::string, Net>& net_map = def_data.get_net_map();
  PhysicalGraph& physical_graph = def_data.get_physical_graph();

  RCModel rc_model;
  std::vector<RoutingCheckTask>& task_list = rc_model.routing_check_task_list;
  task_list.reserve(net_map.size());
  // The database maps are immutable for the lifetime of this model, so these pointers remain stable.
  for (auto& [net_name, net] : net_map) {
    int32_t net_id = physical_graph.getNetId(net_name);
    const NetRoutingGraph* routing_graph = physical_graph.getNetRoutingGraph(net_id);
    if (net.get_terminal_name_list().size() <= 1 && (routing_graph == nullptr || !routing_graph->has_unmodeled_routing())) {
      if (net.get_terminal_name_list().empty() || routing_graph == nullptr) {
        continue;
      }
      const auto* ports = routing_graph->findTerminalPorts(net.get_terminal_name_list().front());
      if (!ports || !ports->must_join_all_ports) {
        continue;
      }
    }
    task_list.push_back({&net_name, &net, routing_graph, net_id});
  }
  std::sort(task_list.begin(), task_list.end(),
            [](const RoutingCheckTask& first, const RoutingCheckTask& second) { return *first.net_name < *second.net_name; });
  const auto& short_component_ids = physical_graph.get_short_component_id_list();
  if (!short_component_ids.empty()) {
    int32_t max_short_comp_id = *std::max_element(short_component_ids.begin(), short_component_ids.end());
    if (max_short_comp_id >= 0) {
      rc_model.is_short_component.resize(static_cast<size_t>(max_short_comp_id) + 1);
      for (int32_t component_id : short_component_ids) {
        if (component_id >= 0) {
          rc_model.is_short_component[component_id] = 1;
        }
      }
    }
  }
  return rc_model;
}

void RoutingChecker::checkRouting(RCModel& rc_model)
{
  const std::vector<RoutingCheckTask>& task_list = rc_model.routing_check_task_list;
  const PhysicalGraph& physical_graph = LVSDM.getDatabase().get_def_data().get_physical_graph();
  std::vector<std::pair<int32_t, RoutingCheck>> opens;

  int32_t thread_num = std::max(LVSDM.getConfig().thread_number, 1);
#pragma omp parallel num_threads(thread_num)
  {
    std::vector<std::pair<int32_t, RoutingCheck>> local_opens;
#pragma omp for schedule(guided, 64) nowait
    for (int32_t task_idx = 0; task_idx < static_cast<int32_t>(task_list.size()); task_idx++) {
      const RoutingCheckTask& task = task_list[task_idx];
      RoutingCheck check = checkNetRoutingConnectivity(*task.net_name, *task.net, task.routing_graph,
                                                       physical_graph.getNetRoutingShapeComponentIdList(task.net_id), rc_model.is_short_component);
      if (!check.disconnected_terminal_name_list.empty()) {
        local_opens.emplace_back(task_idx, std::move(check));
      }
    }
    if (!local_opens.empty()) {
#pragma omp critical(ilvs_routing_open_merge)
      opens.insert(opens.end(), std::make_move_iterator(local_opens.begin()), std::make_move_iterator(local_opens.end()));
    }
  }
  std::sort(opens.begin(), opens.end(), [](const auto& first, const auto& second) { return first.first < second.first; });
  rc_model.routing_check_list.reserve(opens.size());
  for (auto& entry : opens) {
    rc_model.routing_check_list.push_back(std::move(entry.second));
  }
}

RoutingChecker::RoutingCheck RoutingChecker::checkNetRoutingConnectivity(const std::string& net_name, const Net& net, const NetRoutingGraph* routing_graph,
                                                                         const std::vector<int32_t>* shape_comp_ids,
                                                                         const std::vector<uint8_t>& is_short_component)
{
  RoutingCheck routing_check;
  const std::vector<std::string>& terminal_name_list = net.get_terminal_name_list();
  if (routing_graph == nullptr) {
    routing_check.net_name = net_name;
    routing_check.disconnected_terminal_name_list = terminal_name_list;
    return routing_check;
  }

  const std::string& driver_terminal_name = routing_graph->get_driver_terminal_name();
  if (routing_graph->has_unmodeled_routing() && terminal_name_list.size() <= 1) {
    routing_check.net_name = net_name;
    routing_check.driver_terminal_name = driver_terminal_name;
    routing_check.disconnected_terminal_name_list = terminal_name_list.empty() ? std::vector<std::string>{"UNMODELED_DEF_ROUTING"} : terminal_name_list;
    return routing_check;
  }
  const std::vector<RoutingShape>& routing_shape_list = routing_graph->get_routing_shape_list();
  // Global components can prove connectivity only when no foreign net can bridge a local open.
  const bool use_global
      = shape_comp_ids != nullptr && shape_comp_ids->size() == routing_shape_list.size()
        && std::all_of(shape_comp_ids->begin(), shape_comp_ids->end(), [&](int32_t component_id) {
             return component_id >= 0 && (static_cast<size_t>(component_id) >= is_short_component.size() || !is_short_component[component_id]);
           });
  const int32_t size = static_cast<int32_t>(routing_shape_list.size());
  DisjointSet graph(use_global ? 0 : size);
  if (!use_global) {
    std::map<int32_t, std::vector<int32_t>> layers;
    for (int32_t idx = 0; idx < size; ++idx) {
      layers[routing_shape_list[idx].get_shape().get_layer_idx()].push_back(idx);
    }
    for (auto& [layer, indices] : layers) {
      connectLayer(routing_shape_list, indices, graph);
    }
    for (const auto& [bottom, top] : routing_graph->get_via_shape_idx_pair_list()) {
      if (bottom >= 0 && top >= 0 && bottom < size && top < size) {
        graph.unite(bottom, top);
      }
    }
    for (const auto& [name, indices] : routing_graph->get_terminal_shape_idx_map()) {
      routing_graph->visitPorts(name, indices, [&](const auto& group) {
        const auto first = NetRoutingGraph::getFirstValidShapeIdx(group, size);
        for (int32_t idx : group) {
          if (idx >= 0 && idx < size && idx != first) {
            graph.unite(first, idx);
          }
        }
      });
    }
  }
  auto root = [&](int32_t idx) { return use_global ? (*shape_comp_ids)[idx] : graph.find(idx); };
  auto visit_roots = [&](const std::string& name, const auto& visit) {
    const auto& terminals = routing_graph->get_terminal_shape_idx_map();
    if (auto it = terminals.find(name); it != terminals.end()) {
      routing_graph->visitPorts(name, it->second, [&](const auto& group) {
        const auto idx = NetRoutingGraph::getFirstValidShapeIdx(group, size);
        visit(idx < 0 ? -1 : root(idx));
      });
    }
  };
  // Select a single driver component. Count a weak terminal once per
  // candidate, even if several ports reach the same component.
  int32_t driver_root = -1;
  std::vector<int32_t> candidates;
  if (!driver_terminal_name.empty()) {
    visit_roots(driver_terminal_name, [&](int32_t id) {
      if (id >= 0) {
        if (driver_root < 0) {
          driver_root = id;
        } else if (id != driver_root) {
          candidates.push_back(id);
        }
      }
    });
  }
  if (driver_root < 0) {
    routing_check.net_name = net_name;
    routing_check.driver_terminal_name = driver_terminal_name;
    routing_check.disconnected_terminal_name_list = terminal_name_list;
    for (const RoutingShape& routing_shape : routing_shape_list) {
      routing_check.disconnected_shape_list.push_back(routing_shape.get_shape());
    }
    return routing_check;
  }

  if (!candidates.empty()) {
    std::unordered_map<int32_t, size_t> coverage;
    for (const auto& name : terminal_name_list) {
      std::set<int32_t> roots;
      visit_roots(name, [&](int32_t id) { roots.insert(id); });
      auto* ports = routing_graph->findTerminalPorts(name);
      if (!ports || !ports->must_join_all_ports || roots.size() == 1) {
        for (int32_t id : roots) {
          ++coverage[id];
        }
      }
    }
    for (int32_t id : candidates) {
      if (coverage[id] > coverage[driver_root]) {
        driver_root = id;
      }
    }
  }

  std::unordered_set<int32_t> disconnected_root_set;
  for (const auto& name : terminal_name_list) {
    const auto* ports = routing_graph->findTerminalPorts(name);
    bool matched = false, missed = false;
    visit_roots(name, [&](int32_t id) {
      matched |= id == driver_root;
      missed |= id != driver_root;
    });
    if (!matched || (ports && ports->must_join_all_ports && missed)) {
      routing_check.disconnected_terminal_name_list.push_back(name);
      visit_roots(name, [&](int32_t id) {
        if (id >= 0 && id != driver_root) {
          disconnected_root_set.insert(id);
        }
      });
    }
  }
  if (routing_check.disconnected_terminal_name_list.empty()) {
    if (routing_graph->has_unmodeled_routing()) {
      routing_check.net_name = net_name;
      routing_check.driver_terminal_name = driver_terminal_name;
      std::copy_if(terminal_name_list.begin(), terminal_name_list.end(), std::back_inserter(routing_check.disconnected_terminal_name_list),
                   [&](const std::string& terminal) { return terminal != driver_terminal_name; });
    }
    return routing_check;
  }
  routing_check.net_name = net_name;
  routing_check.driver_terminal_name = driver_terminal_name;
  for (int32_t shape_idx = 0; shape_idx < static_cast<int32_t>(routing_shape_list.size()); shape_idx++) {
    if (disconnected_root_set.contains(root(shape_idx))) {
      routing_check.disconnected_shape_list.push_back(routing_shape_list[shape_idx].get_shape());
    }
  }
  return routing_check;
}

void RoutingChecker::checkShort(RCModel& rc_model)
{
  PhysicalGraph& physical_graph = LVSDM.getDatabase().get_def_data().get_physical_graph();
  rc_model.short_component_id_list = physical_graph.get_short_component_id_list();
}

void RoutingChecker::updateSummary(RCModel& rc_model)
{
  RCSummary& rc_summary = LVSDM.getDatabase().get_summary().rc_summary;
  rc_summary.reset();
  PhysicalGraph& physical_graph = LVSDM.getDatabase().get_def_data().get_physical_graph();
  std::vector<RoutingCheck>& routing_check_list = rc_model.routing_check_list;

  for (RoutingCheck& routing_check : routing_check_list) {
    if (routing_check.disconnected_terminal_name_list.empty()) {
      continue;
    }
    rc_summary.open_net_num++;
    Violation violation;
    violation.set_violation_type(ViolationType::kRoutingOpen);
    violation.set_net_name(std::move(routing_check.net_name));
    violation.set_driver_terminal_name(std::move(routing_check.driver_terminal_name));
    violation.set_terminal_name_list(std::move(routing_check.disconnected_terminal_name_list));
    violation.set_shape_list(std::move(routing_check.disconnected_shape_list));
    rc_summary.violation_list.push_back(std::move(violation));
  }
  std::unordered_set<int32_t> shorted_nets;
  for (int32_t component_id : rc_model.short_component_id_list) {
    std::vector<std::string> net_name_list = physical_graph.get_component_net_name_list(component_id);
    if (net_name_list.empty()) {
      continue;
    }
    Violation violation;
    violation.set_violation_type(ViolationType::kRoutingShort);
    violation.get_component_id_list().push_back(component_id);
    for (const auto& name : net_name_list) {
      shorted_nets.insert(physical_graph.getNetId(name));
    }
    violation.set_related_net_name_list(LVSUTIL.getSortedUniqueList(std::move(net_name_list)));
    rc_summary.short_net_num++;
    rc_summary.violation_list.push_back(std::move(violation));
  }
  for (const auto& marker : physical_graph.get_short_marker_list()) {
    if (marker.second_net_id < 0 && shorted_nets.insert(marker.first_net_id).second) {
      Violation violation;
      violation.set_violation_type(ViolationType::kRoutingShort);
      violation.set_related_net_name_list({physical_graph.get_net_name(marker.first_net_id)});
      violation.get_shape_list().push_back(marker.bounds);
      rc_summary.short_net_num++;
      rc_summary.violation_list.push_back(std::move(violation));
    }
  }
}

// private

RoutingChecker* RoutingChecker::_rc_instance = nullptr;

}  // namespace ilvs
