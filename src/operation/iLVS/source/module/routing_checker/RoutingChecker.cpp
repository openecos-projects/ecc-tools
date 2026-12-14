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
      continue;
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
  if (!routing_graph->has_unmodeled_routing() && !driver_terminal_name.empty() && shape_comp_ids != nullptr
      && shape_comp_ids->size() == routing_shape_list.size() && std::all_of(shape_comp_ids->begin(), shape_comp_ids->end(), [&](int32_t component_id) {
           return component_id >= 0 && (static_cast<size_t>(component_id) >= is_short_component.size() || !is_short_component[component_id]);
         })) {
    int32_t driver_idx = routing_graph->findTerminalShapeIdx(driver_terminal_name);
    if (driver_idx >= 0) {
      int32_t driver_component = (*shape_comp_ids)[driver_idx];
      if (std::all_of(terminal_name_list.begin(), terminal_name_list.end(), [&](const std::string& terminal_name) {
            int32_t shape_idx = routing_graph->findTerminalShapeIdx(terminal_name);
            return shape_idx >= 0 && (*shape_comp_ids)[shape_idx] == driver_component;
          })) {
        return {};
      }
    }
  }

  DisjointSet graph(static_cast<int32_t>(routing_shape_list.size()));
  std::map<int32_t, std::vector<int32_t>> layer_shape_idx_map;
  for (int32_t shape_idx = 0; shape_idx < static_cast<int32_t>(routing_shape_list.size()); shape_idx++) {
    layer_shape_idx_map[routing_shape_list[shape_idx].get_shape().get_layer_idx()].push_back(shape_idx);
  }
  for (auto& [layer_idx, shape_idx_list] : layer_shape_idx_map) {
    (void) layer_idx;
    std::sort(shape_idx_list.begin(), shape_idx_list.end(), [&routing_shape_list](const int32_t first_shape_idx, const int32_t second_shape_idx) {
      const Shape& first_shape = routing_shape_list[first_shape_idx].get_shape();
      const Shape& second_shape = routing_shape_list[second_shape_idx].get_shape();
      if (first_shape.get_ll_x() != second_shape.get_ll_x()) {
        return first_shape.get_ll_x() < second_shape.get_ll_x();
      }
      if (first_shape.get_ll_y() != second_shape.get_ll_y()) {
        return first_shape.get_ll_y() < second_shape.get_ll_y();
      }
      return first_shape_idx < second_shape_idx;
    });
    std::vector<int32_t> active_shape_idx_list;
    for (int32_t shape_idx : shape_idx_list) {
      const Shape& shape = routing_shape_list[shape_idx].get_shape();
      active_shape_idx_list.erase(std::remove_if(active_shape_idx_list.begin(), active_shape_idx_list.end(),
                                                 [&routing_shape_list, &shape](const int32_t active_shape_idx) {
                                                   return routing_shape_list[active_shape_idx].get_shape().get_ur_x() < shape.get_ll_x();
                                                 }),
                                  active_shape_idx_list.end());
      for (int32_t active_shape_idx : active_shape_idx_list) {
        if (isIntersected(routing_shape_list[active_shape_idx].get_shape(), shape)) {
          graph.unite(active_shape_idx, shape_idx);
        }
      }
      active_shape_idx_list.push_back(shape_idx);
    }
  }
  for (auto& [bottom_shape_idx, top_shape_idx] : routing_graph->get_via_shape_idx_pair_list()) {
    if (bottom_shape_idx >= 0 && top_shape_idx >= 0 && bottom_shape_idx < static_cast<int32_t>(routing_shape_list.size())
        && top_shape_idx < static_cast<int32_t>(routing_shape_list.size())) {
      graph.unite(bottom_shape_idx, top_shape_idx);
    }
  }
  for (auto& [terminal_name, shape_idx_list] : routing_graph->get_terminal_shape_idx_map()) {
    (void) terminal_name;
    int32_t first_shape_idx = -1;
    for (int32_t shape_idx : shape_idx_list) {
      if (shape_idx < 0 || shape_idx >= static_cast<int32_t>(routing_shape_list.size())) {
        continue;
      }
      if (first_shape_idx == -1) {
        first_shape_idx = shape_idx;
      } else {
        graph.unite(first_shape_idx, shape_idx);
      }
    }
  }

  int32_t driver_root = getTerminalRoot(*routing_graph, driver_terminal_name, graph);
  if (driver_terminal_name.empty() || driver_root == -1) {
    routing_check.net_name = net_name;
    routing_check.driver_terminal_name = driver_terminal_name;
    routing_check.disconnected_terminal_name_list = terminal_name_list;
    for (const RoutingShape& routing_shape : routing_shape_list) {
      routing_check.disconnected_shape_list.push_back(routing_shape.get_shape());
    }
    return routing_check;
  }

  std::unordered_set<int32_t> disconnected_root_set;
  for (const std::string& terminal_name : terminal_name_list) {
    if (terminal_name == driver_terminal_name) {
      continue;
    }
    int32_t terminal_root = getTerminalRoot(*routing_graph, terminal_name, graph);
    if (terminal_root == -1 || terminal_root != driver_root) {
      routing_check.disconnected_terminal_name_list.push_back(terminal_name);
      if (terminal_root != -1) {
        disconnected_root_set.insert(terminal_root);
      }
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
    if (LVSUTIL.exist(disconnected_root_set, graph.find(shape_idx))) {
      routing_check.disconnected_shape_list.push_back(routing_shape_list[shape_idx].get_shape());
    }
  }
  return routing_check;
}

bool RoutingChecker::isIntersected(const Shape& first_shape, const Shape& second_shape)
{
  return first_shape.get_ll_x() <= second_shape.get_ur_x() && second_shape.get_ll_x() <= first_shape.get_ur_x()
         && first_shape.get_ll_y() <= second_shape.get_ur_y() && second_shape.get_ll_y() <= first_shape.get_ur_y();
}

int32_t RoutingChecker::getTerminalRoot(const NetRoutingGraph& routing_graph, const std::string& terminal_name, DisjointSet& graph)
{
  int32_t shape_idx = routing_graph.findTerminalShapeIdx(terminal_name);
  return shape_idx >= 0 ? graph.find(shape_idx) : -1;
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
  for (int32_t component_id : rc_model.short_component_id_list) {
    std::vector<std::string> net_name_list = physical_graph.get_component_net_name_list(component_id);
    if (net_name_list.empty()) {
      continue;
    }
    Violation violation;
    violation.set_violation_type(ViolationType::kRoutingShort);
    violation.get_component_id_list().push_back(component_id);
    violation.set_related_net_name_list(LVSUTIL.getSortedUniqueList(std::move(net_name_list)));
    rc_summary.short_net_num++;
    rc_summary.violation_list.push_back(std::move(violation));
  }
}

// private

RoutingChecker* RoutingChecker::_rc_instance = nullptr;

}  // namespace ilvs
