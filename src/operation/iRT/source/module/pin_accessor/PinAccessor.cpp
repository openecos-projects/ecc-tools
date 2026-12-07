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
#include "PinAccessor.hpp"

#include <array>
#include <functional>
#include <numeric>
#include <optional>

#include "DRCEngine.hpp"
#include "GDSPlotter.hpp"
#include "Monitor.hpp"
#include "PatchGeometry.hpp"
#include "PABox.hpp"
#include "PABoxId.hpp"
#include "PAComParam.hpp"
#include "PAIterParam.hpp"
#include "PANet.hpp"
#include "PANode.hpp"
#include "PlanarCoord.hpp"
#include "RTHeader.hpp"
#include "RTInterface.hpp"
#include "Utility.hpp"

namespace irt {

// public

void PinAccessor::initInst()
{
  if (_pa_instance == nullptr) {
    _pa_instance = new PinAccessor();
  }
}

PinAccessor& PinAccessor::getInst()
{
  if (_pa_instance == nullptr) {
    RTLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_pa_instance;
}

void PinAccessor::destroyInst()
{
  if (_pa_instance != nullptr) {
    delete _pa_instance;
    _pa_instance = nullptr;
  }
}

// function

void PinAccessor::access()
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");
  PAModel pa_model = initPAModel();
  setPAComParam(pa_model);
  initAccessPointList(pa_model, false);
  buildAccessPointRTree(pa_model);
  // debugPlotPAModel(pa_model, "init");
  routePAModel(pa_model);
  uploadAccessPoint(pa_model);
  // uploadAccessResult(pa_model);
  // uploadAccessPatch(pa_model);
  // uploadViolation(pa_model);
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

// private

PinAccessor* PinAccessor::_pa_instance = nullptr;

// Model, stage, box and task flow.

void PinAccessor::routePAModel(PAModel& pa_model)
{
  int32_t cost_unit = RTDM.getOnlyPitch();
  double prefer_wire_unit = 1;
  double non_prefer_wire_unit = 2.5 * prefer_wire_unit;
  double via_unit = 2 * non_prefer_wire_unit * cost_unit;
  double fixed_rect_unit = 4 * non_prefer_wire_unit * cost_unit;
  double routed_rect_unit = 2 * non_prefer_wire_unit * cost_unit;
  double violation_unit = 4 * non_prefer_wire_unit * cost_unit;
  std::vector<PAIterParam> pa_iter_param_list;
  pa_iter_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, via_unit, 3, 0, 3, fixed_rect_unit, routed_rect_unit, violation_unit, 20, 20);
  pa_iter_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, via_unit, 3, 1, 3, fixed_rect_unit, routed_rect_unit, violation_unit, 80, 20);
  pa_iter_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, via_unit, 3, 2, 3, fixed_rect_unit, routed_rect_unit, violation_unit, 80, 20);
  pa_iter_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, via_unit, 3, 0, 3, 2 * fixed_rect_unit, 2 * routed_rect_unit, 2 * violation_unit, 100,
                                  20);
  pa_iter_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, via_unit, 3, 1, 3, 2 * fixed_rect_unit, 2 * routed_rect_unit, 2 * violation_unit, 100,
                                  20);
  pa_iter_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, via_unit, 3, 2, 3, 2 * fixed_rect_unit, 2 * routed_rect_unit, 2 * violation_unit, 100,
                                  20);

  pa_model.set_initial_routing(true);

  for (int32_t i = 0, iter = 1; i < static_cast<int32_t>(pa_iter_param_list.size()); i++, iter++) {
    Monitor iter_monitor;
    RTLOG.info(Loc::current(), "***** Begin iteration ", iter, "/", pa_iter_param_list.size(), "(", RTUTIL.getPercentage(iter, pa_iter_param_list.size()),
               ") *****");
    // debugPlotPAModel(pa_model, "before");
    setPAIterParam(pa_model, iter, pa_iter_param_list[i]);
    initPABoxMap(pa_model);
    buildPinOwner(pa_model);
    // Boxes capture the initial-routing flag before subsequent iterations clear it.
    pa_model.set_initial_routing(false);
    buildBoxSchedule(pa_model);
    splitPAResult(pa_model);
    // debugPlotPAModel(pa_model, "middle");
    routePABoxMap(pa_model);
    updateViolation(pa_model);
    updatePAModel(pa_model);
    freePABoxMap(pa_model);
    updateBestResult(pa_model);
    // debugPlotPAModel(pa_model, "after");
    updateSummary(pa_model);
    printSummary(pa_model);
    outputNetCSV(pa_model);
    outputViolationCSV(pa_model);
    RTLOG.info(Loc::current(), "***** End Iteration ", iter, "/", pa_iter_param_list.size(), "(", RTUTIL.getPercentage(iter, pa_iter_param_list.size()), ")",
               iter_monitor.getStatsInfo(), "*****");
    if (stopIteration(pa_model, pa_iter_param_list)) {
      break;
    }
    // enable non-front viamaster after first iteration
    if (iter == 1 && i + 1 < static_cast<int32_t>(pa_iter_param_list.size())) {
      initAccessPointList(pa_model, true);
      buildAccessPointRTree(pa_model);
    }
  }
  selectBestResult(pa_model);
}

void PinAccessor::routePABoxMap(PAModel& pa_model)
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  size_t total_box_num = 0;
  for (const std::vector<PABoxId>& pa_box_id_list : pa_model.get_pa_box_id_list_list()) {
    total_box_num += pa_box_id_list.size();
  }

  size_t routed_box_num = 0;
  for (const std::vector<PABoxId>& pa_box_id_list : pa_model.get_pa_box_id_list_list()) {
    Monitor stage_monitor;
    routePABoxList(pa_model, pa_box_id_list);
    routed_box_num += pa_box_id_list.size();
    RTLOG.info(Loc::current(), "Routed ", routed_box_num, "/", total_box_num, "(", RTUTIL.getPercentage(routed_box_num, total_box_num), ") boxes with ",
               getRouteViolationNum(pa_model), " violations", stage_monitor.getStatsInfo());
  }

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void PinAccessor::routePABoxList(PAModel& pa_model, const std::vector<PABoxId>& pa_box_id_list)
{
  GridMap<PABox>& pa_box_map = pa_model.get_pa_box_map();

  buildPAEnvironment(pa_model, pa_box_id_list, false);
  buildRouteViolation(pa_model, pa_box_id_list);

#pragma omp parallel for schedule(dynamic, 16)
  for (size_t box_idx = 0; box_idx < pa_box_id_list.size(); box_idx++) {
    const PABoxId& pa_box_id = pa_box_id_list[box_idx];
    PABox& pa_box = pa_box_map[pa_box_id.get_x()][pa_box_id.get_y()];
    buildAccessPoint(pa_model, pa_box);
    initPATaskList(pa_model, pa_box);
    initPATaskResult(pa_box);
  }

#pragma omp parallel for schedule(dynamic, 1)
  for (size_t box_idx = 0; box_idx < pa_box_id_list.size(); box_idx++) {
    const PABoxId& pa_box_id = pa_box_id_list[box_idx];
    PABox& pa_box = pa_box_map[pa_box_id.get_x()][pa_box_id.get_y()];
    routePABox(pa_model, pa_box);
  }

  updatePAEnvironmentIndex(pa_model, pa_box_id_list);
  updateRouteViolation(pa_model, pa_box_id_list);
}

void PinAccessor::routePABox(PAModel& pa_model, PABox& pa_box)
{
  bool need_route = needRouting(pa_box);
  if (need_route || !pa_box.get_curr_result().get_route_violation_list().empty()) {
    pa_box.set_dirty(true);
  }
  if (need_route) {
    buildFixedRect(pa_box);
    buildBoxTrackAxis(pa_box);
    buildLayerNodeMap(pa_box);
    buildLayerShadowMap(pa_box);
    buildPANodeNeighbor(pa_box);
    buildBoxEnvironment(pa_box);
    exemptPinShape(pa_model, pa_box);
    // debugPlotPABox(pa_box, "before");
    routePABox(pa_box);
    // debugPlotPABox(pa_box, "after");
  }
  uploadPABoxResult(pa_box);
  freePABox(pa_box);
}

void PinAccessor::routePABox(PABox& pa_box)
{
  std::vector<int32_t> routing_task_list = initTaskSchedule(pa_box);
  int32_t routing_rounds = 0;
  while (!routing_task_list.empty()) {
    for (int32_t task_idx : routing_task_list) {
      PATask* routing_task = &pa_box.get_pa_task_list()[task_idx];
      removeTaskResult(pa_box, routing_task);
      routePATask(pa_box, routing_task);
      patchPATask(pa_box, routing_task);
      routing_task->addRoutedTimes();
    }
    updateRouteViolationList(pa_box);
    updateAccessPoint(pa_box);
    updateBestResult(pa_box);
    updateTaskSchedule(pa_box, routing_task_list, routing_rounds);
    routing_rounds++;
  }
  if (routing_rounds > 0) {
    selectBestResult(pa_box);
  }
}

void PinAccessor::routePATask(PABox& pa_box, PATask* pa_task)
{
  initSingleRouteTask(pa_box, pa_task);
  if (!routeSinglePath(pa_box)) {
    RTLOG.error(Loc::current(), "No PA path in box (", pa_box.get_pa_box_id().get_x(), ",", pa_box.get_pa_box_id().get_y(), "), net ", pa_task->get_net_idx(),
                ", pin ", pa_task->get_pa_pin()->get_pin_idx(), ", task ", pa_task->get_task_idx(), "!");
  }
  pa_box.get_route_state().get_routing_segment_list() = getRoutingSegmentListByNode(pa_box.get_route_state().get_path_head_node());
  selectAccessPoint(pa_box);
  pa_box.get_route_state().resetPath();
  updateTaskResult(pa_box);
  pa_box.get_route_state().resetTask();
}

void PinAccessor::patchPATask(PABox& pa_box, PATask* pa_task)
{
  initSinglePatchTask(pa_box, pa_task);
  GTLPolyInt patch_poly;
  while (searchViolation(pa_box, patch_poly)) {
    patchSingleViolation(pa_box, patch_poly);
    resetSingleViolation(pa_box);
  }
  updateTaskPatch(pa_box);
  pa_box.get_patch_state().resetTask();
}

// Model and candidate preparation.

PAModel PinAccessor::initPAModel()
{
  std::vector<Net>& net_list = RTDM.getDatabase().get_net_list();

  PAModel pa_model;
  pa_model.set_pa_net_list(convertToPANetList(net_list));
  return pa_model;
}

std::vector<PANet> PinAccessor::convertToPANetList(std::vector<Net>& net_list)
{
  std::vector<PANet> pa_net_list;
  pa_net_list.reserve(net_list.size());
  for (Net& net : net_list) {
    convertToPANet(net, pa_net_list.emplace_back());
  }
  return pa_net_list;
}

void PinAccessor::convertToPANet(Net& net, PANet& pa_net)
{
  pa_net.set_origin_net(&net);
  pa_net.set_net_idx(net.get_net_idx());
  pa_net.set_connect_type(net.get_connect_type());
  auto& pa_pin_list = pa_net.get_pa_pin_list();
  pa_pin_list.reserve(net.get_pin_list().size());
  for (Pin& pin : net.get_pin_list()) {
    pa_pin_list.emplace_back(&pin);
  }
  pa_net.set_bounding_box(net.get_bounding_box());
}

void PinAccessor::setPAComParam(PAModel& pa_model)
{
  // Keep the front via master plus two deterministic alternatives.
  PAComParam pa_com_param(20, 2, 8);
  RTLOG.info(Loc::current(), "max_candidate_point_num: ", pa_com_param.get_max_candidate_point_num());
  RTLOG.info(Loc::current(), "extra_via_master_num: ", pa_com_param.get_extra_via_master_num());
  RTLOG.info(Loc::current(), "ap_per_via_master: ", pa_com_param.get_ap_per_via_master());
  pa_model.set_pa_com_param(pa_com_param);
}

void PinAccessor::initAccessPointList(PAModel& pa_model, bool enable_via_candidates)
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  std::vector<PANet>& pa_net_list = pa_model.get_pa_net_list();
  std::map<int32_t, std::vector<ViaMaster*>> selected_via_master_list_map;
  if (enable_via_candidates) {
    for (RoutingLayer& routing_layer : routing_layer_list) {
      std::vector<ViaMaster*>& selected_via_master_list = selected_via_master_list_map[routing_layer.get_layer_idx()];
      selected_via_master_list = getSelectedViaMasterList(pa_model, routing_layer.get_layer_idx());
      std::string via_master_name_string;
      for (ViaMaster* via_master : selected_via_master_list) {
        via_master_name_string += (via_master->get_via_name() + " ");
      }
      RTLOG.info(Loc::current(), "routing_layer: ", routing_layer.get_layer_name(), " selected_via_master: ", via_master_name_string);
    }
  }
  std::map<int32_t, std::vector<ViaMaster*>> empty_via_master_list_map;
  size_t pin_count = 0;
  for (PANet& pa_net : pa_net_list) {
    pin_count += pa_net.get_pa_pin_list().size();
  }
  std::vector<std::pair<int32_t, PAPin*>> net_pin_pair_list;
  net_pin_pair_list.reserve(pin_count);
  for (PANet& pa_net : pa_net_list) {
    for (PAPin& pa_pin : pa_net.get_pa_pin_list()) {
      net_pin_pair_list.emplace_back(pa_net.get_net_idx(), &pa_pin);
    }
  }
#pragma omp parallel for schedule(dynamic, 256)
  for (std::pair<int32_t, PAPin*>& net_pin_pair : net_pin_pair_list) {
    PAPin* pa_pin = net_pin_pair.second;
    AccessPoint selected_access_point = pa_pin->get_access_point();
    std::vector<AccessPoint>& access_point_list = pa_pin->get_access_point_list();
    access_point_list.clear();
    if (pa_pin->get_is_core() && enable_via_candidates) {
      std::vector<PALegalShape> legal_shape_list = getLegalShapeList(net_pin_pair.first, *pa_pin, selected_via_master_list_map);
      access_point_list = getAccessPointList(pa_model, pa_pin->get_pin_idx(), legal_shape_list);
    }
    if (access_point_list.empty()) {
      std::vector<PALegalShape> legal_shape_list = getLegalShapeList(net_pin_pair.first, *pa_pin, empty_via_master_list_map);
      access_point_list = getAccessPointList(pa_model, pa_pin->get_pin_idx(), legal_shape_list);
    }
    if (access_point_list.empty()) {
      RTLOG.error(Loc::current(), "No access point was generated!");
    }
    if (enable_via_candidates && selected_access_point.get_real_coord() != PlanarCoord(-1, -1)) {
      bool selected_coord_exists = false;
      for (const AccessPoint& access_point : access_point_list) {
        if (access_point.get_real_coord() == selected_access_point.get_real_coord() && access_point.get_layer_idx() == selected_access_point.get_layer_idx()) {
          selected_coord_exists = true;
          break;
        }
      }
      if (!selected_coord_exists) {
        access_point_list.push_back(selected_access_point);
      }
    }
    std::sort(access_point_list.begin(), access_point_list.end(),
              [](AccessPoint& a, AccessPoint& b) { return CmpLayerCoordByXASC()(a.getRealLayerCoord(), b.getRealLayerCoord()); });
  }
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

std::vector<PALegalShape> PinAccessor::getLegalShapeList(int32_t net_idx, PAPin& pa_pin,
                                                         const std::map<int32_t, std::vector<ViaMaster*>>& selected_via_master_list_map)
{
  std::vector<std::pair<int32_t, std::vector<EXTLayerRect>>> routing_pin_shape_list;
  {
    for (const EXTLayerRect& routing_shape : pa_pin.get_routing_shape_list()) {
      int32_t layer_idx = routing_shape.get_layer_idx();
      auto layer = std::ranges::find(routing_pin_shape_list, layer_idx, &decltype(routing_pin_shape_list)::value_type::first);
      if (layer == routing_pin_shape_list.end()) {
        routing_pin_shape_list.emplace_back(layer_idx, std::vector<EXTLayerRect>{routing_shape});
      } else {
        layer->second.push_back(routing_shape);
      }
    }
    if (pa_pin.get_is_core()) {
      std::ranges::sort(routing_pin_shape_list, [](const std::pair<int32_t, std::vector<EXTLayerRect>>& a,
                                                   const std::pair<int32_t, std::vector<EXTLayerRect>>& b) { return a.first > b.first; });
    } else {
      // macro/pad pin 优先使用开口方向对应的连接层, 使 AP 的 prefer 方向与 pin 的开口方向一致
      int32_t preferred_conn_layer_idx = pa_pin.get_preferred_conn_layer_idx();
      if (preferred_conn_layer_idx != -1) {
        std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
        if (routing_layer_list[preferred_conn_layer_idx].get_prefer_direction() != pa_pin.get_preferred_escape_direction()) {
          preferred_conn_layer_idx = -1;
        }
      }
      std::ranges::sort(routing_pin_shape_list,
                        [preferred_conn_layer_idx](const std::pair<int32_t, std::vector<EXTLayerRect>>& a,
                                                   const std::pair<int32_t, std::vector<EXTLayerRect>>& b) {
                          bool a_is_preferred = (a.first == preferred_conn_layer_idx);
                          bool b_is_preferred = (b.first == preferred_conn_layer_idx);
                          if (a_is_preferred != b_is_preferred) {
                            return a_is_preferred;
                          }
                          return (a.first % 2 != 0 && b.first % 2 == 0) || (a.first % 2 == b.first % 2 && a.first > b.first);
                        });
    }
  }
  std::vector<PALegalShape> legal_shape_list;
  for (auto& [routing_layer_idx, pin_shape_list] : routing_pin_shape_list) {
    if (selected_via_master_list_map.empty()) {
      legal_shape_list = getPlanarLegalShapeList(net_idx, pin_shape_list, nullptr);
    } else {
      auto iter = selected_via_master_list_map.find(routing_layer_idx);
      if (iter == selected_via_master_list_map.end()) {
        continue;
      }
      for (ViaMaster* via_master : iter->second) {
        for (PALegalShape& legal_shape : getPlanarLegalShapeList(net_idx, pin_shape_list, via_master)) {
          legal_shape_list.push_back(legal_shape);
        }
      }
    }
    if (!legal_shape_list.empty()) {
      break;
    }
  }
  if (!legal_shape_list.empty() || !selected_via_master_list_map.empty()) {
    return legal_shape_list;
  }
  // Only the default AP pass falls back to the original pin shapes.
  for (const EXTLayerRect& routing_shape : pa_pin.get_routing_shape_list()) {
    legal_shape_list.push_back({LayerRect(routing_shape.get_real_rect(), routing_shape.get_layer_idx()), ViaMasterIdx()});
  }
  return legal_shape_list;
}

std::vector<PALegalShape> PinAccessor::getPlanarLegalShapeList(int32_t curr_net_idx, const std::vector<EXTLayerRect>& pin_shape_list, ViaMaster* via_master)
{
  if (pin_shape_list.empty()) {
    RTLOG.error(Loc::current(), "The pin_shape_list is empty!");
    return {};
  }
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();

  int32_t curr_layer_idx = pin_shape_list.front().get_layer_idx();
  if (curr_layer_idx < 0 || curr_layer_idx >= static_cast<int32_t>(routing_layer_list.size())) {
    RTLOG.error(Loc::current(), "The pin layer index is out of range: ", curr_layer_idx);
    return {};
  }
  std::vector<PlanarRect> origin_pin_shape_list;
  origin_pin_shape_list.reserve(pin_shape_list.size());
  for (const EXTLayerRect& pin_shape : pin_shape_list) {
    if (curr_layer_idx != pin_shape.get_layer_idx()) {
      RTLOG.error(Loc::current(), "The pin_shape_list is not on the same layer!");
    }
    origin_pin_shape_list.push_back(pin_shape.get_real_rect());
  }
  // Shrink by the larger of the wire half-width and the selected enclosure.
  std::vector<PlanarRect> shrinked_rect_list;
  {
    PlanarRect enclosure = (via_master == nullptr ? getDefaultAccessEnclosure(curr_layer_idx, curr_layer_idx)
                                                  : getViaEnclosure(*via_master, curr_layer_idx));
    int32_t enclosure_half_x_span = enclosure.getXSpan() / 2;
    int32_t enclosure_half_y_span = enclosure.getYSpan() / 2;
    int32_t half_min_width = routing_layer_list[curr_layer_idx].get_min_width() / 2;
    int32_t shrinked_x_size = std::max(half_min_width, enclosure_half_x_span);
    int32_t shrinked_y_size = std::max(half_min_width, enclosure_half_y_span);
    shrinked_rect_list = RTUTIL.getClosedShrinkedRectListByBoost(origin_pin_shape_list, shrinked_x_size, shrinked_y_size, shrinked_x_size, shrinked_y_size);
    for (const PlanarRect& real_rect : shrinked_rect_list) {
      // Keep the existing axis/border validation; obstacle queries only consume real coordinates.
      RTUTIL.getClosedGCellGridRect(real_rect, gcell_axis);
    }
  }
  std::array<int32_t, 2> obs_layer_idx_list = getAccessObstacleLayerList(curr_layer_idx, via_master);
  std::vector<PlanarRect> legal_rect_list = shrinked_rect_list;
  for (int32_t obs_layer_idx : obs_layer_idx_list) {
    std::vector<PlanarRect> obs_shape_list = getAccessObstacleList(curr_net_idx, curr_layer_idx, obs_layer_idx, shrinked_rect_list, via_master);
    if (obs_shape_list.empty()) {
      continue;
    }
    std::vector<PlanarRect> cut_rect_list = RTUTIL.getClosedCuttingRectListByBoost(legal_rect_list, obs_shape_list);
    if (cut_rect_list.empty()) {
      // Preserve the last nonempty candidates; obstacle clipping is not a DRC certificate.
      break;
    }
    legal_rect_list = std::move(cut_rect_list);
  }
  ViaMasterIdx via_master_idx = (via_master == nullptr ? ViaMasterIdx() : via_master->get_via_master_idx());
  std::vector<PALegalShape> legal_shape_list;
  for (PlanarRect& legal_rect : RTUTIL.mergeRectListByBoost(legal_rect_list, Direction::kVertical)) {
    legal_shape_list.push_back({LayerRect(legal_rect, curr_layer_idx), via_master_idx});
  }
  for (PlanarRect& legal_rect : RTUTIL.mergeRectListByBoost(legal_rect_list, Direction::kHorizontal)) {
    legal_shape_list.push_back({LayerRect(legal_rect, curr_layer_idx), via_master_idx});
  }
  return legal_shape_list;
}

PlanarRect PinAccessor::getDefaultAccessEnclosure(int32_t curr_layer_idx, int32_t target_layer_idx)
{
  auto& database = RTDM.getDatabase();
  const auto& layer_enclosure_map = database.get_layer_enclosure_map();
  const auto& config = RTDM.getConfig();
  const int32_t layer_num = static_cast<int32_t>(database.get_routing_layer_list().size());
  const int32_t escape_target = selectDefaultEscapeTargetLayer(curr_layer_idx, config.top_routing_layer_idx, layer_num);
  const int32_t escape_below = std::min(curr_layer_idx, escape_target);
  const auto& layer_via_master_list = database.get_layer_via_master_list();
  if (escape_below >= 0 && static_cast<size_t>(escape_below) < layer_via_master_list.size()) {
    const auto& via_masters = layer_via_master_list[static_cast<size_t>(escape_below)];
    if (!via_masters.empty()) {
      const ViaMaster& escape_via = via_masters.front();
      if (escape_via.get_below_enclosure().get_layer_idx() == target_layer_idx) {
        return escape_via.get_below_enclosure();
      }
      if (escape_via.get_above_enclosure().get_layer_idx() == target_layer_idx) {
        return escape_via.get_above_enclosure();
      }
    }
  }
  return layer_enclosure_map.at(target_layer_idx);
}

std::array<int32_t, 2> PinAccessor::getAccessObstacleLayerList(int32_t curr_layer_idx, ViaMaster* via_master)
{
  int32_t layer_num = static_cast<int32_t>(RTDM.getDatabase().get_routing_layer_list().size());
  std::array<int32_t, 2> obs_layer_idx_list;
  if (via_master != nullptr) {
    int32_t below_layer_idx = via_master->get_below_enclosure().get_layer_idx();
    int32_t above_layer_idx = via_master->get_above_enclosure().get_layer_idx();
    if (curr_layer_idx == below_layer_idx) {
      obs_layer_idx_list = {curr_layer_idx, above_layer_idx};
    } else if (curr_layer_idx == above_layer_idx) {
      obs_layer_idx_list = {below_layer_idx, curr_layer_idx};
    } else {
      RTLOG.error(Loc::current(), "The via master is not adjacent to the pin layer!");
      return {};
    }
  } else {
    obs_layer_idx_list = {curr_layer_idx, selectDefaultEscapeTargetLayer(curr_layer_idx, RTDM.getConfig().top_routing_layer_idx, layer_num)};
  }
  for (int32_t obs_layer_idx : obs_layer_idx_list) {
    if (obs_layer_idx < 0 || obs_layer_idx >= layer_num) {
      RTLOG.error(Loc::current(), "The obstacle layer index is out of range: ", obs_layer_idx);
      return {};
    }
  }
  return obs_layer_idx_list;
}

std::vector<PlanarRect> PinAccessor::getAccessObstacleList(int32_t curr_net_idx, int32_t curr_layer_idx, int32_t obs_layer_idx,
                                                           const std::vector<PlanarRect>& shrinked_rect_list, ViaMaster* via_master)
{
  const RoutingLayer& routing_layer = RTDM.getDatabase().get_routing_layer_list()[obs_layer_idx];
  const PlanarRect enclosure = (via_master == nullptr ? getDefaultAccessEnclosure(curr_layer_idx, obs_layer_idx)
                                                      : getViaEnclosure(*via_master, obs_layer_idx));
  int32_t enclosure_half_x_span = enclosure.getXSpan() / 2;
  int32_t enclosure_half_y_span = enclosure.getYSpan() / 2;
  std::pair<int32_t, int32_t> eol_spacing(routing_layer.get_eol_spacing(), routing_layer.get_eol_within());
  if (!routing_layer.isPreferH()) {
    std::swap(eol_spacing.first, eol_spacing.second);
  }
  std::vector<PlanarRect> obs_shape_list;
  std::vector<std::pair<int32_t, const EXTLayerRect*>> fixed_rects;
  for (const PlanarRect& shrinked_rect : shrinked_rect_list) {
    fixed_rects.clear();
    RTDM.forEachFixedRect(true, LayerRect(shrinked_rect, obs_layer_idx), [&](int32_t net_idx, const EXTLayerRect* fixed_rect) {
      if (net_idx != curr_net_idx) {
        fixed_rects.emplace_back(net_idx, fixed_rect);
      }
    });
    // Clip in net order, breaking ties by shape address to keep sequential polygon intersections reproducible.
    std::sort(fixed_rects.begin(), fixed_rects.end(), [](const auto& a, const auto& b) {
      return a.first == b.first ? std::less<const EXTLayerRect*>()(a.second, b.second) : a.first < b.first;
    });
    for (const auto& hit : fixed_rects) {
      const EXTLayerRect* fixed_rect = hit.second;
      int32_t prl_spacing = routing_layer.getPRLSpacing(fixed_rect->get_real_rect());
      std::array<std::pair<int32_t, int32_t>, 2> spacing_pair_list = {{{prl_spacing, prl_spacing}, eol_spacing}};
      size_t spacing_num = obs_layer_idx == curr_layer_idx ? 1 : 2;
      for (size_t i = 0; i < spacing_num; i++) {
        int32_t enlarged_x_size = spacing_pair_list[i].first + enclosure_half_x_span;
        int32_t enlarged_y_size = spacing_pair_list[i].second + enclosure_half_y_span;
        PlanarRect enlarged_rect
            = RTUTIL.getEnlargedRect(fixed_rect->get_real_rect(), enlarged_x_size, enlarged_y_size, enlarged_x_size, enlarged_y_size);
        if (RTUTIL.isOpenOverlap(shrinked_rect, enlarged_rect)) {
          obs_shape_list.push_back(enlarged_rect);
        }
      }
    }
  }
  return obs_shape_list;
}

std::vector<AccessPoint> PinAccessor::getAccessPointList(PAModel& pa_model, int32_t pin_idx, std::vector<PALegalShape>& legal_shape_list)
{
  Die& die = RTDM.getDatabase().get_die();
  int32_t manufacture_grid = RTDM.getDatabase().get_manufacture_grid();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  if (manufacture_grid <= 0) {
    RTLOG.error(Loc::current(), "The manufacture grid is invalid: ", manufacture_grid);
    return {};
  }
  int32_t ap_per_via_master = std::max(1, pa_model.get_pa_com_param().get_ap_per_via_master());
  int32_t cost_unit = RTDM.getOnlyPitch();
  double violation_unit = 4 * 2.5 * cost_unit;

  PlanarRect die_valid_rect = die.get_real_rect();
  int32_t shrinked_size = INT32_MAX;
  for (PALegalShape& legal_shape : legal_shape_list) {
    int32_t layer_idx = legal_shape.shape.get_layer_idx();
    if (layer_idx < 0 || layer_idx >= static_cast<int32_t>(routing_layer_list.size())) {
      RTLOG.error(Loc::current(), "The legal shape layer index is out of range: ", layer_idx);
      return {};
    }
    shrinked_size = std::min(shrinked_size, routing_layer_list[layer_idx].get_min_width() / 2);
  }
  if (shrinked_size != INT32_MAX && RTUTIL.hasShrinkedRect(die_valid_rect, shrinked_size)) {
    die_valid_rect = RTUTIL.getShrinkedRect(die_valid_rect, shrinked_size);
  }

  bool use_via_candidate = false;
  std::map<LayerCoord, int32_t, CmpLayerCoordByXASC> coord_track_num_map;
  std::map<std::pair<int32_t, int32_t>, std::map<LayerCoord, int32_t, CmpLayerCoordByXASC>> via_coord_track_num_map;
  for (PALegalShape& legal_shape : legal_shape_list) {
    LayerRect& shape = legal_shape.shape;
    int32_t ll_x = shape.get_ll_x();
    int32_t ll_y = shape.get_ll_y();
    int32_t ur_x = shape.get_ur_x();
    int32_t ur_y = shape.get_ur_y();
    int32_t curr_layer_idx = shape.get_layer_idx();
    while (ll_x % manufacture_grid != 0) {
      ll_x++;
    }
    while (ll_y % manufacture_grid != 0) {
      ll_y++;
    }
    while (ur_x % manufacture_grid != 0) {
      ur_x--;
    }
    while (ur_y % manufacture_grid != 0) {
      ur_y--;
    }
    if (ll_x > ur_x || ll_y > ur_y) {
      continue;
    }
    RoutingLayer& curr_routing_layer = routing_layer_list[curr_layer_idx];
    std::vector<int32_t> x_track_list = RTUTIL.getScaleList(ll_x, ur_x, curr_routing_layer.getXTrackGridList());
    std::vector<int32_t> y_track_list = RTUTIL.getScaleList(ll_y, ur_y, curr_routing_layer.getYTrackGridList());
    std::vector<int32_t> x_candidate_list = getCandidateAxisCoordList(ll_x, ur_x, manufacture_grid, x_track_list);
    std::vector<int32_t> y_candidate_list = getCandidateAxisCoordList(ll_y, ur_y, manufacture_grid, y_track_list);

    bool has_selected_via_master = legal_shape.via_master_idx.isValid();
    std::map<LayerCoord, int32_t, CmpLayerCoordByXASC>* via_coord_track_map = nullptr;
    if (has_selected_via_master) {
      std::pair<int32_t, int32_t> via_key(legal_shape.via_master_idx.get_below_layer_idx(), legal_shape.via_master_idx.get_via_idx());
      if (via_key.first < 0 || via_key.first >= static_cast<int32_t>(RTDM.getDatabase().get_layer_via_master_list().size()) || via_key.second < 0
          || via_key.second >= static_cast<int32_t>(RTDM.getDatabase().get_layer_via_master_list()[via_key.first].size())) {
        RTLOG.error(Loc::current(), "The legal shape via master index is out of range!");
        return {};
      }
      use_via_candidate = true;
      via_coord_track_map = &via_coord_track_num_map[via_key];
    }
    for (int32_t x : x_candidate_list) {
      for (int32_t y : y_candidate_list) {
        LayerCoord layer_coord(x, y, curr_layer_idx);
        if (!RTUTIL.isInside(die_valid_rect, layer_coord)) {
          continue;
        }
        if (x % manufacture_grid != 0 || y % manufacture_grid != 0) {
          RTLOG.error(Loc::current(), "The coord is off_grid!");
        }
        int32_t track_num = std::binary_search(x_track_list.begin(), x_track_list.end(), x) + std::binary_search(y_track_list.begin(), y_track_list.end(), y);
        if (has_selected_via_master) {
          via_coord_track_map->try_emplace(layer_coord, track_num);
        } else {
          auto [iter, inserted] = coord_track_num_map.emplace(layer_coord, track_num);
          if (!inserted) {
            iter->second = std::max(iter->second, track_num);
          }
        }
      }
    }
  }

  if (use_via_candidate) {
    return selectViaAccessPointList(pin_idx, ap_per_via_master, violation_unit, via_coord_track_num_map);
  }
  return selectPlanarAccessPointList(pin_idx, pa_model.get_pa_com_param().get_max_candidate_point_num(), violation_unit, coord_track_num_map);
}

std::vector<int32_t> PinAccessor::getCandidateAxisCoordList(int32_t ll, int32_t ur, int32_t manufacture_grid, const std::vector<int32_t>& track_list)
{
  std::vector<int32_t> coord_list;
  coord_list.reserve(track_list.size() + 4);
  coord_list.insert(coord_list.end(), track_list.begin(), track_list.end());
  coord_list.push_back(ll);
  if ((ur - ll) / manufacture_grid % 2 == 0) {
    coord_list.push_back((ll + ur) / 2);
  } else {
    coord_list.push_back((ll + ur - manufacture_grid) / 2);
    coord_list.push_back((ll + ur + manufacture_grid) / 2);
  }
  coord_list.push_back(ur);
  std::ranges::sort(coord_list);
  coord_list.erase(std::unique(coord_list.begin(), coord_list.end()), coord_list.end());
  return coord_list;
}

std::vector<PACandidateAccessPoint> PinAccessor::getRankedAccessPointList(const std::map<LayerCoord, int32_t, CmpLayerCoordByXASC>& coord_track_num_map)
{
  std::vector<PACandidateAccessPoint> candidate_list;
  candidate_list.reserve(coord_track_num_map.size());
  for (const auto& [coord, track_num] : coord_track_num_map) {
    candidate_list.push_back({coord, track_num});
  }
  std::ranges::sort(candidate_list, CmpPACandidateAccessPoint());
  return candidate_list;
}

std::vector<AccessPoint> PinAccessor::selectViaAccessPointList(
    int32_t pin_idx, int32_t ap_per_via_master, double violation_unit,
    const std::map<std::pair<int32_t, int32_t>, std::map<LayerCoord, int32_t, CmpLayerCoordByXASC>>& via_coord_track_num_map)
{
  std::vector<AccessPoint> access_point_list;
  access_point_list.reserve(via_coord_track_num_map.size() * ap_per_via_master);
  std::map<LayerCoord, size_t, CmpLayerCoordByXASC> coord_access_point_map;
  for (const auto& [via_key, coord_track_num_map] : via_coord_track_num_map) {
    ViaMasterIdx via_master_idx(via_key.first, via_key.second);
    std::vector<PACandidateAccessPoint> candidate_list = getRankedAccessPointList(coord_track_num_map);
    size_t selected_num = std::min(static_cast<size_t>(ap_per_via_master), candidate_list.size());
    for (size_t i = 0; i < selected_num; i++) {
      const PACandidateAccessPoint& candidate = candidate_list[i];
      auto [iter, inserted] = coord_access_point_map.emplace(candidate.coord, access_point_list.size());
      double init_cost = getAccessPointInitCost(candidate.track_num, violation_unit);
      if (inserted) {
        access_point_list.emplace_back(pin_idx, candidate.coord);
        access_point_list.back().set_init_cost(init_cost);
      } else if (init_cost < access_point_list[iter->second].get_init_cost()) {
        access_point_list[iter->second].set_init_cost(init_cost);
      }
      AccessPoint& access_point = access_point_list[iter->second];
      access_point.get_candidate_via_list().push_back(via_master_idx);
    }
  }
  return access_point_list;
}

std::vector<AccessPoint> PinAccessor::selectPlanarAccessPointList(int32_t pin_idx, int32_t max_candidate_point_num, double violation_unit,
                                                                  const std::map<LayerCoord, int32_t, CmpLayerCoordByXASC>& coord_track_num_map)
{
  std::vector<StratifiedPlanarCoord> ranked_coords;
  ranked_coords.reserve(coord_track_num_map.size());
  for (const auto& [coord, track_num] : coord_track_num_map) {
    ranked_coords.push_back({coord, track_num});
  }
  auto layer_coord_list = sampleStratifiedPlanarCoords(ranked_coords, max_candidate_point_num);
  std::vector<AccessPoint> access_point_list;
  access_point_list.reserve(layer_coord_list.size());
  for (LayerCoord& layer_coord : layer_coord_list) {
    access_point_list.emplace_back(pin_idx, layer_coord);
    access_point_list.back().set_init_cost(getAccessPointInitCost(coord_track_num_map.at(layer_coord), violation_unit));
  }
  return access_point_list;
}

double PinAccessor::getAccessPointInitCost(int32_t track_num, double violation_unit)
{
  return track_num == 2 ? 0 : (track_num == 1 ? violation_unit / 4.0 : violation_unit / 2.0);
}

int32_t PinAccessor::getTargetLayerIdx(bool is_core, int32_t curr_layer_idx)
{
  int32_t bottom_layer_idx = RTDM.getConfig().bottom_routing_layer_idx;
  int32_t top_layer_idx = RTDM.getConfig().top_routing_layer_idx;
  if (!is_core) {
    return std::clamp(curr_layer_idx, bottom_layer_idx, top_layer_idx);
  }
  if (curr_layer_idx < bottom_layer_idx) {
    return bottom_layer_idx + 1;
  }
  if (curr_layer_idx > top_layer_idx) {
    return top_layer_idx - 1;
  }
  return curr_layer_idx < top_layer_idx ? curr_layer_idx + 1 : curr_layer_idx - 1;
}

void PinAccessor::buildPinTargetCoordList(const PAPin& pa_pin, const PlanarRect& box_rect, std::vector<LayerCoord>& target_coord_list)
{
  int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
  auto& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  std::map<int32_t, std::vector<PlanarRect>> layer_region_map;
  // Include every candidate AP, even when its center lies outside this box.
  for (const AccessPoint& access_point : pa_pin.get_access_point_list()) {
    int32_t curr_layer_idx = access_point.get_layer_idx();
    if (curr_layer_idx < 0 || curr_layer_idx >= static_cast<int32_t>(routing_layer_list.size())) {
      RTLOG.error(Loc::current(), "Invalid PA source layer ", curr_layer_idx, " for pin ", pa_pin.get_pin_idx());
    }
    PlanarRect region = RTUTIL.getEnlargedRect(access_point.get_real_coord(), detection_distance);
    // Normalize the bounds because clamping to zero can invert a range.
    if (region.isIncorrect()) {
      region = PlanarRect(std::min(region.get_ll_x(), region.get_ur_x()), std::min(region.get_ll_y(), region.get_ur_y()),
                          std::max(region.get_ll_x(), region.get_ur_x()), std::max(region.get_ll_y(), region.get_ur_y()));
    }
    if (RTUTIL.hasRegularRect(region, box_rect)) {
      layer_region_map[curr_layer_idx].push_back(RTUTIL.getRegularRect(region, box_rect));
    }
  }
  for (const auto& [source_layer_idx, region_list] : layer_region_map) {
    int32_t target_layer_idx = getTargetLayerIdx(pa_pin.get_is_core(), source_layer_idx);
    if (target_layer_idx < 0 || target_layer_idx >= static_cast<int32_t>(routing_layer_list.size())) {
      RTLOG.error(Loc::current(), "Invalid PA target layer ", target_layer_idx, " for pin ", pa_pin.get_pin_idx());
    }
    buildLayerTargetCoordList(routing_layer_list[source_layer_idx], target_layer_idx, region_list, target_coord_list);
  }
  // Each source layer is ordered and unique; different source layers may share a target layer.
  if (layer_region_map.size() > 1) {
    std::ranges::sort(target_coord_list, CmpLayerCoordByXASC());
    target_coord_list.erase(std::unique(target_coord_list.begin(), target_coord_list.end()), target_coord_list.end());
  }
}

void PinAccessor::buildLayerTargetCoordList(RoutingLayer& source_layer, int32_t target_layer_idx, const std::vector<PlanarRect>& region_list,
                                            std::vector<LayerCoord>& target_coord_list)
{
  // Union overlapping AP windows before expanding their Cartesian products.
  std::map<int32_t, std::vector<std::pair<int32_t, int32_t>>> x_y_range_map;
  for (const PlanarRect& region : region_list) {
    int32_t ll_y = region.get_ll_y();
    int32_t ur_y = region.get_ur_y();
    RTUTIL.swapByASC(ll_y, ur_y);
    for (int32_t x : RTUTIL.getScaleList(region.get_ll_x(), region.get_ur_x(), source_layer.getXTrackGridList())) {
      x_y_range_map[x].emplace_back(ll_y, ur_y);
    }
  }
  for (auto& [x, y_range_list] : x_y_range_map) {
    std::ranges::sort(y_range_list);
    for (size_t i = 0; i < y_range_list.size();) {
      auto [ll_y, ur_y] = y_range_list[i++];
      while (i < y_range_list.size() && y_range_list[i].first <= ur_y) {
        ur_y = std::max(ur_y, y_range_list[i++].second);
      }
      for (int32_t y : RTUTIL.getScaleList(ll_y, ur_y, source_layer.getYTrackGridList())) {
        target_coord_list.emplace_back(x, y, target_layer_idx);
      }
    }
  }
}

std::vector<ViaMaster*> PinAccessor::getSelectedViaMasterList(PAModel& pa_model, int32_t routing_layer_idx)
{
  struct CmpViaMasterByPA
  {
    int64_t getSymmetry(const LayerRect& rect) const
    {
      return std::abs(static_cast<int64_t>(rect.get_ll_x()) + rect.get_ur_x()) + std::abs(static_cast<int64_t>(rect.get_ll_y()) + rect.get_ur_y());
    }
    int64_t getArea(const LayerRect& rect) const { return static_cast<int64_t>(rect.getXSpan()) * rect.getYSpan(); }
    bool operator()(ViaMaster* a, ViaMaster* b) const
    {
      int64_t a_symmetry = getSymmetry(a->get_below_enclosure()) + getSymmetry(a->get_above_enclosure());
      int64_t b_symmetry = getSymmetry(b->get_below_enclosure()) + getSymmetry(b->get_above_enclosure());
      if (a_symmetry != b_symmetry) {
        return a_symmetry < b_symmetry;
      }
      int64_t a_below_area = getArea(a->get_below_enclosure());
      int64_t b_below_area = getArea(b->get_below_enclosure());
      if (a_below_area != b_below_area) {
        return a_below_area < b_below_area;
      }
      int64_t a_above_area = getArea(a->get_above_enclosure());
      int64_t b_above_area = getArea(b->get_above_enclosure());
      if (a_above_area != b_above_area) {
        return a_above_area < b_above_area;
      }
      return a->get_via_master_idx().get_via_idx() < b->get_via_master_idx().get_via_idx();
    }
  };

  int32_t extra_via_master_num = pa_model.get_pa_com_param().get_extra_via_master_num();
  std::vector<std::vector<ViaMaster>>& layer_via_master_list = RTDM.getDatabase().get_layer_via_master_list();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  std::vector<ViaMaster*> selected_via_master_list;
  if (routing_layer_idx < 0 || routing_layer_idx >= static_cast<int32_t>(routing_layer_list.size())) {
    RTLOG.error(Loc::current(), "The routing layer index is out of range: ", routing_layer_idx);
    return selected_via_master_list;
  }
  for (std::vector<ViaMaster>& via_master_list : layer_via_master_list) {
    if (via_master_list.empty()) {
      continue;
    }
    ViaMaster& front_via_master = via_master_list.front();
    if (front_via_master.get_below_enclosure().get_layer_idx() != routing_layer_idx
        && front_via_master.get_above_enclosure().get_layer_idx() != routing_layer_idx) {
      continue;
    }
    selected_via_master_list.push_back(&front_via_master);
    if (extra_via_master_num <= 0) {
      continue;
    }
    std::vector<ViaMaster*> extra_via_master_list;
    for (ViaMaster& via_master : via_master_list) {
      if (&via_master != &front_via_master) {
        extra_via_master_list.push_back(&via_master);
      }
    }
    std::sort(extra_via_master_list.begin(), extra_via_master_list.end(), CmpViaMasterByPA());
    int32_t extra_num = std::min(extra_via_master_num, static_cast<int32_t>(extra_via_master_list.size()));
    selected_via_master_list.insert(selected_via_master_list.end(), extra_via_master_list.begin(), extra_via_master_list.begin() + extra_num);
  }
  return selected_via_master_list;
}

PlanarRect PinAccessor::getViaEnclosure(ViaMaster& via_master, int32_t routing_layer_idx)
{
  if (via_master.get_below_enclosure().get_layer_idx() == routing_layer_idx) {
    return via_master.get_below_enclosure();
  }
  if (via_master.get_above_enclosure().get_layer_idx() == routing_layer_idx) {
    return via_master.get_above_enclosure();
  }
  RTLOG.error(Loc::current(), "The routing layer does not belong to the via master!");
  return PlanarRect();
}

void PinAccessor::uniformSampleCoordList(std::vector<LayerCoord>& layer_coord_list, int32_t max_candidate_point_num)
{
  if (layer_coord_list.empty() || max_candidate_point_num <= 0 || static_cast<int32_t>(layer_coord_list.size()) <= max_candidate_point_num) {
    return;
  }

  PlanarRect bounding_box = RTUTIL.getBoundingBox(layer_coord_list);
  auto grid_num = static_cast<int32_t>(std::sqrt(max_candidate_point_num));
  if (grid_num <= 0) {
    grid_num = 1;
  }
  double grid_x_span = static_cast<double>(bounding_box.getXSpan()) / grid_num;
  double grid_y_span = static_cast<double>(bounding_box.getYSpan()) / grid_num;
  if (grid_x_span <= 0) {
    grid_x_span = 1;
  }
  if (grid_y_span <= 0) {
    grid_y_span = 1;
  }

  std::set<PlanarCoord, CmpPlanarCoordByXASC> visited_set;
  std::vector<LayerCoord> new_layer_coord_list;
  for (LayerCoord& layer_coord : layer_coord_list) {
    PlanarCoord grid_coord(static_cast<int32_t>((layer_coord.get_x() - bounding_box.get_ll_x()) / grid_x_span),
                           static_cast<int32_t>((layer_coord.get_y() - bounding_box.get_ll_y()) / grid_y_span));
    if (!RTUTIL.exist(visited_set, grid_coord)) {
      new_layer_coord_list.push_back(layer_coord);
      visited_set.insert(grid_coord);
      if (static_cast<int32_t>(new_layer_coord_list.size()) >= max_candidate_point_num) {
        break;
      }
    }
  }
  layer_coord_list = new_layer_coord_list;
}

void PinAccessor::buildAccessPointRTree(PAModel& pa_model)
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  auto& rtree = pa_model.get_access_point_rtree();
  rtree.clear();

  auto& pa_net_list = pa_model.get_pa_net_list();
  std::vector<size_t> offsets(pa_net_list.size() + 1, 0);
#pragma omp parallel for schedule(dynamic, 256)
  for (size_t net_idx = 0; net_idx < pa_net_list.size(); net_idx++) {
    size_t count = 0;
    for (PAPin& pa_pin : pa_net_list[net_idx].get_pa_pin_list()) {
      count += pa_pin.get_access_point_list().size();
    }
    offsets[net_idx + 1] = count;
  }
  std::partial_sum(offsets.begin(), offsets.end(), offsets.begin());
  {
    std::vector<PAModel::AccessPointRTree::value_type> value_list(offsets.back());
#pragma omp parallel
    {
      std::vector<PlanarCoord> coord_list;
      std::vector<PlanarCoord> owner_grid_list;
      const CmpPlanarCoordByXASC by_x;
#pragma omp for schedule(dynamic, 256)
      for (size_t net_idx = 0; net_idx < pa_net_list.size(); net_idx++) {
        PANet& pa_net = pa_net_list[net_idx];
        coord_list.clear();
        for (PAPin& pa_pin : pa_net.get_pa_pin_list()) {
          for (AccessPoint& access_point : pa_pin.get_access_point_list()) {
            coord_list.push_back(access_point.get_real_coord());
          }
        }
        BoundingBox& bounding_box = pa_net.get_bounding_box();
        bounding_box.set_real_rect(RTUTIL.getBoundingBox(coord_list));
        bounding_box.set_grid_rect(RTUTIL.getOpenGCellGridRect(bounding_box.get_real_rect(), gcell_axis));
        size_t value_idx = offsets[net_idx];
        for (PAPin& pa_pin : pa_net.get_pa_pin_list()) {
          owner_grid_list.clear();
          for (AccessPoint& access_point : pa_pin.get_access_point_list()) {
            access_point.set_grid_coord(RTUTIL.getGCellGridCoordByBBox(access_point.get_real_coord(), gcell_axis, bounding_box));
            owner_grid_list.emplace_back(RTUTIL.getGCellGridLB(access_point.get_real_x(), gcell_axis.get_x_grid_list()),
                                         RTUTIL.getGCellGridLB(access_point.get_real_y(), gcell_axis.get_y_grid_list()));
            const PlanarCoord& real_coord = access_point.get_real_coord();
            value_list[value_idx++] = {RTUTIL.convertToBGRectInt(PlanarRect(real_coord, real_coord)), {pa_net.get_net_idx(), &access_point}};
          }
          if (owner_grid_list.empty()) {
            RTLOG.error(Loc::current(), "The pin has no access point when assigning the owner box!");
          }
          AccessPoint& selected_access_point = pa_pin.get_access_point();
          if (selected_access_point.get_real_coord() != PlanarCoord(-1, -1)) {
            PlanarCoord selected_grid_coord(RTUTIL.getGCellGridLB(selected_access_point.get_real_x(), gcell_axis.get_x_grid_list()),
                                            RTUTIL.getGCellGridLB(selected_access_point.get_real_y(), gcell_axis.get_y_grid_list()));
            if (std::ranges::find(owner_grid_list, selected_grid_coord) == owner_grid_list.end()) {
              RTLOG.error(Loc::current(), "The selected access point is outside the candidate owner grids!");
            }
            pa_pin.set_key_grid_coord(selected_grid_coord);
          } else {
            std::sort(owner_grid_list.begin(), owner_grid_list.end(), by_x);
            size_t max_count = 0;
            for (size_t begin = 0; begin < owner_grid_list.size();) {
              size_t end = begin + 1;
              while (end < owner_grid_list.size() && owner_grid_list[end] == owner_grid_list[begin]) {
                end++;
              }
              if (end - begin > max_count) {
                max_count = end - begin;
                pa_pin.set_key_grid_coord(owner_grid_list[begin]);
              }
              begin = end;
            }
          }
        }
      }
    }
    rtree = PAModel::AccessPointRTree(value_list.begin(), value_list.end());
  }
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void PinAccessor::setPAIterParam(PAModel& pa_model, int32_t iter, PAIterParam& pa_iter_param)
{
  pa_model.set_iter(iter);
  RTLOG.info(Loc::current(), "prefer_wire_unit: ", pa_iter_param.get_prefer_wire_unit());
  RTLOG.info(Loc::current(), "non_prefer_wire_unit: ", pa_iter_param.get_non_prefer_wire_unit());
  RTLOG.info(Loc::current(), "via_unit: ", pa_iter_param.get_via_unit());
  RTLOG.info(Loc::current(), "size: ", pa_iter_param.get_size());
  RTLOG.info(Loc::current(), "offset: ", pa_iter_param.get_offset());
  RTLOG.info(Loc::current(), "schedule_interval: ", pa_iter_param.get_schedule_interval());
  RTLOG.info(Loc::current(), "fixed_rect_unit: ", pa_iter_param.get_fixed_rect_unit());
  RTLOG.info(Loc::current(), "routed_rect_unit: ", pa_iter_param.get_routed_rect_unit());
  RTLOG.info(Loc::current(), "violation_unit: ", pa_iter_param.get_violation_unit());
  RTLOG.info(Loc::current(), "max_routed_times: ", pa_iter_param.get_max_routed_times());
  RTLOG.info(Loc::current(), "max_candidate_patch_num: ", pa_iter_param.get_max_candidate_patch_num());
  pa_model.set_pa_iter_param(pa_iter_param);
}

void PinAccessor::initPABoxMap(PAModel& pa_model)
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  PAIterParam& pa_iter_param = pa_model.get_pa_iter_param();

  int32_t size = pa_iter_param.get_size();
  int32_t offset = pa_iter_param.get_offset();
  while (offset >= size) {
    offset -= size;
  }
  std::vector<int32_t> x_scale_list;
  {
    int32_t x_gcell_num = 0;
    for (ScaleGrid& x_grid : gcell_axis.get_x_grid_list()) {
      x_gcell_num += x_grid.get_step_num();
    }
    x_scale_list.push_back(0);
    for (int32_t x_scale = offset; x_scale <= x_gcell_num; x_scale += size) {
      x_scale_list.push_back(x_scale);
    }
    x_scale_list.push_back(x_gcell_num);
    std::ranges::sort(x_scale_list);
    x_scale_list.erase(std::ranges::unique(x_scale_list).begin(), x_scale_list.end());
  }
  std::vector<int32_t> y_scale_list;
  {
    int32_t y_gcell_num = 0;
    for (ScaleGrid& y_grid : gcell_axis.get_y_grid_list()) {
      y_gcell_num += y_grid.get_step_num();
    }
    y_scale_list.push_back(0);
    for (int32_t y_scale = offset; y_scale <= y_gcell_num; y_scale += size) {
      y_scale_list.push_back(y_scale);
    }
    y_scale_list.push_back(y_gcell_num);
    std::ranges::sort(y_scale_list);
    y_scale_list.erase(std::ranges::unique(y_scale_list).begin(), y_scale_list.end());
  }
  GridMap<PABox>& pa_box_map = pa_model.get_pa_box_map();
  {
    int32_t x_box_num = static_cast<int32_t>(x_scale_list.size()) - 1;
    int32_t y_box_num = static_cast<int32_t>(y_scale_list.size()) - 1;
    pa_box_map.init(x_box_num, y_box_num);
  }
#pragma omp parallel for collapse(2) schedule(static)
  for (int32_t x = 0; x < pa_box_map.get_x_size(); x++) {
    for (int32_t y = 0; y < pa_box_map.get_y_size(); y++) {
      int32_t grid_ll_x = x_scale_list[x];
      int32_t grid_ll_y = y_scale_list[y];
      int32_t grid_ur_x = x_scale_list[x + 1] - 1;
      int32_t grid_ur_y = y_scale_list[y + 1] - 1;

      PlanarRect ll_gcell_rect = RTUTIL.getRealRectByGCell(PlanarCoord(grid_ll_x, grid_ll_y), gcell_axis);
      PlanarRect ur_gcell_rect = RTUTIL.getRealRectByGCell(PlanarCoord(grid_ur_x, grid_ur_y), gcell_axis);
      PlanarRect box_real_rect(ll_gcell_rect.get_ll(), ur_gcell_rect.get_ur());

      PABox& pa_box = pa_box_map[x][y];

      EXTPlanarRect pa_box_rect;
      pa_box_rect.set_real_rect(box_real_rect);
      pa_box_rect.set_grid_rect(RTUTIL.getOpenGCellGridRect(box_real_rect, gcell_axis));
      pa_box.set_box_rect(pa_box_rect);
      PABoxId pa_box_id;
      pa_box_id.set_x(x);
      pa_box_id.set_y(y);
      pa_box.set_pa_box_id(pa_box_id);
      pa_box.set_pa_iter_param(&pa_iter_param);
      pa_box.set_initial_routing(pa_model.get_initial_routing());
      pa_box.set_dirty(false);
    }
  }

  GridMap<PlanarRect>& gcell_map = RTDM.getDatabase().get_gcell_map();
  std::vector<int32_t> gcell_x_box_idx_list(gcell_map.get_x_size(), -1);
  std::vector<int32_t> gcell_y_box_idx_list(gcell_map.get_y_size(), -1);
  for (int32_t x = 0; x < pa_box_map.get_x_size(); x++) {
    for (int32_t grid_x = pa_box_map[x][0].get_box_rect().get_grid_ll_x(); grid_x <= pa_box_map[x][0].get_box_rect().get_grid_ur_x(); grid_x++) {
      gcell_x_box_idx_list[grid_x] = x;
    }
  }
  for (int32_t y = 0; y < pa_box_map.get_y_size(); y++) {
    for (int32_t grid_y = pa_box_map[0][y].get_box_rect().get_grid_ll_y(); grid_y <= pa_box_map[0][y].get_box_rect().get_grid_ur_y(); grid_y++) {
      gcell_y_box_idx_list[grid_y] = y;
    }
  }
  pa_model.set_gcell_x_box_idx_list(gcell_x_box_idx_list);
  pa_model.set_gcell_y_box_idx_list(gcell_y_box_idx_list);
}

void PinAccessor::buildPinOwner(PAModel& pa_model)
{
  // no AP selected before iter1.
  auto& pa_net_list = pa_model.get_pa_net_list();
#pragma omp parallel for schedule(dynamic, 256)
  for (PANet& pa_net : pa_net_list) {
    for (PAPin& pa_pin : pa_net.get_pa_pin_list()) {
      PABoxId owner_pa_box_id;
      if (pa_pin.get_access_point().get_real_coord() != PlanarCoord(-1, -1)) {
        owner_pa_box_id = getPABoxId(pa_model, pa_pin.get_access_point().get_real_coord());
      } else {
        PlanarCoord& key_grid_coord = pa_pin.get_key_grid_coord();
        owner_pa_box_id.set_x(pa_model.get_gcell_x_box_idx_list()[key_grid_coord.get_x()]);
        owner_pa_box_id.set_y(pa_model.get_gcell_y_box_idx_list()[key_grid_coord.get_y()]);
      }
      pa_pin.set_owner_pa_box_id(owner_pa_box_id);
    }
  }
}

PABoxId PinAccessor::getPABoxId(PAModel& pa_model, const PlanarCoord& coord)
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  int32_t grid_x = RTUTIL.getGCellGridLB(coord.get_x(), gcell_axis.get_x_grid_list());
  int32_t grid_y = RTUTIL.getGCellGridLB(coord.get_y(), gcell_axis.get_y_grid_list());
  return {pa_model.get_gcell_x_box_idx_list()[grid_x], pa_model.get_gcell_y_box_idx_list()[grid_y]};
}

std::set<PABoxId, CmpPABoxId> PinAccessor::getPABoxIdSet(PAModel& pa_model, PlanarRect real_rect)
{
  Die& die = RTDM.getDatabase().get_die();
  if (!RTUTIL.hasRegularRect(real_rect, die.get_real_rect())) {
    return {};
  }
  real_rect = RTUTIL.getRegularRect(real_rect, die.get_real_rect());
  PlanarRect grid_rect = RTUTIL.getClosedGCellGridRect(real_rect, RTDM.getDatabase().get_gcell_axis());
  std::vector<int32_t>& x_box_idx_list = pa_model.get_gcell_x_box_idx_list();
  std::vector<int32_t>& y_box_idx_list = pa_model.get_gcell_y_box_idx_list();
  int32_t ll_x = x_box_idx_list[grid_rect.get_ll_x()];
  int32_t ll_y = y_box_idx_list[grid_rect.get_ll_y()];
  int32_t ur_x = x_box_idx_list[grid_rect.get_ur_x()];
  int32_t ur_y = y_box_idx_list[grid_rect.get_ur_y()];

  std::set<PABoxId, CmpPABoxId> pa_box_id_set;
  for (int32_t x = ll_x; x <= ur_x; x++) {
    for (int32_t y = ll_y; y <= ur_y; y++) {
      pa_box_id_set.emplace(x, y);
    }
  }
  return pa_box_id_set;
}

std::optional<PlanarRect> PinAccessor::getPABoxIndexRect(PAModel& pa_model, const PlanarRect& real_rect)
{
  Die& die = RTDM.getDatabase().get_die();
  if (!RTUTIL.hasRegularRect(real_rect, die.get_real_rect())) {
    return std::nullopt;
  }
  PlanarRect clipped_rect = RTUTIL.getRegularRect(real_rect, die.get_real_rect());
  PlanarRect grid_rect = RTUTIL.getClosedGCellGridRect(clipped_rect, RTDM.getDatabase().get_gcell_axis());
  const auto& x_box_idx_list = pa_model.get_gcell_x_box_idx_list();
  const auto& y_box_idx_list = pa_model.get_gcell_y_box_idx_list();
  return PlanarRect(x_box_idx_list[grid_rect.get_ll_x()], y_box_idx_list[grid_rect.get_ll_y()],
                    x_box_idx_list[grid_rect.get_ur_x()], y_box_idx_list[grid_rect.get_ur_y()]);
}

void PinAccessor::buildBoxSchedule(PAModel& pa_model)
{
  GridMap<PABox>& pa_box_map = pa_model.get_pa_box_map();
  int32_t schedule_interval = pa_model.get_pa_iter_param().get_schedule_interval();

  std::vector<std::vector<PABoxId>> pa_box_id_list_list;
  for (int32_t start_x = 0; start_x < schedule_interval; start_x++) {
    for (int32_t start_y = 0; start_y < schedule_interval; start_y++) {
      std::vector<PABoxId> pa_box_id_list;
      for (int32_t x = start_x; x < pa_box_map.get_x_size(); x += schedule_interval) {
        for (int32_t y = start_y; y < pa_box_map.get_y_size(); y += schedule_interval) {
          pa_box_id_list.emplace_back(x, y);
        }
      }
      if (!pa_box_id_list.empty()) {
        pa_box_id_list_list.push_back(pa_box_id_list);
      }
    }
  }
  pa_model.set_pa_box_id_list_list(pa_box_id_list_list);
}

void PinAccessor::splitPAResult(PAModel& pa_model)
{
  GridMap<PABox>& pa_box_map = pa_model.get_pa_box_map();
  std::vector<PANet>& pa_net_list = pa_model.get_pa_net_list();
  auto& access_results = pa_model.get_net_pin_access_results();
  for (size_t net_idx = 0; net_idx < access_results.size(); net_idx++) {
    auto& pin_list = pa_net_list[net_idx].get_pa_pin_list();
    for (size_t pin_idx = 0; pin_idx < pin_list.size(); pin_idx++) {
      auto& segment_list = access_results[net_idx][pin_idx];
      PAPin& pa_pin = pin_list[pin_idx];
      if (segment_list.empty() && !pa_pin.has_empty_access_result()) {
        continue;
      }
      PABoxId& owner_box_id = pa_pin.get_owner_pa_box_id();
      auto& owner_results = pa_box_map[owner_box_id.get_x()][owner_box_id.get_y()].get_net_pin_own_result_map();
      owner_results[static_cast<int32_t>(net_idx)][static_cast<int32_t>(pin_idx)] = std::move(segment_list);
      segment_list.clear();
      pa_pin.set_has_empty_access_result(false);
    }
  }
  for (auto& [net_idx, pin_access_patch_map] : pa_model.get_net_pin_access_patch_map()) {
    for (auto& [pin_idx, patch_list] : pin_access_patch_map) {
      PABoxId& owner_box_id = pa_net_list[net_idx].get_pa_pin_list()[pin_idx].get_owner_pa_box_id();
      pa_box_map[owner_box_id.get_x()][owner_box_id.get_y()].get_net_pin_own_patch_map()[net_idx][pin_idx] = std::move(patch_list);
    }
  }
  pa_model.get_net_pin_access_patch_map().clear();
  buildPAEnvironmentIndex(pa_model);
}

std::optional<PlanarRect> PinAccessor::getPAEnvironmentIndexRect(PAModel& pa_model, PABox& owner_box)
{
  std::optional<PlanarRect> bounds;
  const auto extend = [&](const PlanarRect& rect) {
    if (!bounds) {
      bounds = rect;
      return;
    }
    bounds->set_ll(std::min(bounds->get_ll_x(), rect.get_ll_x()), std::min(bounds->get_ll_y(), rect.get_ll_y()));
    bounds->set_ur(std::max(bounds->get_ur_x(), rect.get_ur_x()), std::max(bounds->get_ur_y(), rect.get_ur_y()));
  };
  std::vector<NetShape> shapes;
  for (const auto& [net_idx, pin_result_map] : owner_box.get_net_pin_own_result_map()) {
    for (const auto& [pin_idx, segments] : pin_result_map) {
      for (const auto& segment : segments) {
        RTDM.getNetDetailedShapeList(net_idx, segment, shapes);
        for (const NetShape& shape : shapes) {
          extend(shape.get_rect());
        }
      }
    }
  }
  for (const auto& [net_idx, pin_patch_map] : owner_box.get_net_pin_own_patch_map()) {
    for (const auto& [pin_idx, patches] : pin_patch_map) {
      for (const auto& patch : patches) {
        extend(patch.get_real_rect());
      }
    }
  }
  if (!bounds) {
    return std::nullopt;
  }
  // Repartitioned boxes can overlap shapes owned by neighboring boxes.
  return getPABoxIndexRect(pa_model, RTUTIL.getEnlargedRect(*bounds, RTDM.getDatabase().get_detection_distance()));
}

void PinAccessor::buildPAEnvironmentIndex(PAModel& pa_model)
{
  auto& pa_box_map = pa_model.get_pa_box_map();
#pragma omp parallel for collapse(2) schedule(dynamic, 16)
  for (int32_t x = 0; x < pa_box_map.get_x_size(); ++x) {
    for (int32_t y = 0; y < pa_box_map.get_y_size(); ++y) {
      PABox& box = pa_box_map[x][y];
      box.get_environment_index_rect() = getPAEnvironmentIndexRect(pa_model, box);
    }
  }
  std::vector<PAModel::EnvironmentRTree::value_type> values;
  for (int32_t x = 0; x < pa_box_map.get_x_size(); ++x) {
    for (int32_t y = 0; y < pa_box_map.get_y_size(); ++y) {
      PABox& box = pa_box_map[x][y];
      if (const auto& bounds = box.get_environment_index_rect()) {
        values.emplace_back(RTUTIL.convertToBGRectInt(*bounds), &box);
      }
    }
  }
  pa_model.get_environment_rtree() = PAModel::EnvironmentRTree(values.begin(), values.end());
}

void PinAccessor::updatePAEnvironmentIndex(PAModel& pa_model, const std::vector<PABoxId>& pa_box_id_list)
{
  auto& pa_box_map = pa_model.get_pa_box_map();
  std::vector<std::optional<PlanarRect>> bounds_list(pa_box_id_list.size());
#pragma omp parallel for schedule(dynamic, 16)
  for (size_t i = 0; i < pa_box_id_list.size(); ++i) {
    const PABoxId& id = pa_box_id_list[i];
    PABox& box = pa_box_map[id.get_x()][id.get_y()];
    if (box.get_dirty()) {
      bounds_list[i] = getPAEnvironmentIndexRect(pa_model, box);
    }
  }
  auto& rtree = pa_model.get_environment_rtree();
  for (size_t i = 0; i < pa_box_id_list.size(); ++i) {
    const PABoxId& id = pa_box_id_list[i];
    PABox& box = pa_box_map[id.get_x()][id.get_y()];
    auto& previous = box.get_environment_index_rect();
    if (!box.get_dirty() || previous == bounds_list[i]) {
      continue;
    }
    if (previous) {
      rtree.remove({RTUTIL.convertToBGRectInt(*previous), &box});
    }
    previous = bounds_list[i];
    if (previous) {
      rtree.insert({RTUTIL.convertToBGRectInt(*previous), &box});
    }
  }
}

void PinAccessor::buildPAEnvironment(PAModel& pa_model, const std::vector<PABoxId>& pa_box_id_list, bool include_active_box)
{
  auto& pa_box_map = pa_model.get_pa_box_map();
  if (!include_active_box) {
    for (const PABoxId& id : pa_box_id_list) {
      pa_box_map[id.get_x()][id.get_y()].set_stage_active(true);
    }
  }
  const auto& rtree = pa_model.get_environment_rtree();
  const int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
#pragma omp parallel for schedule(dynamic, 16)
  for (size_t i = 0; i < pa_box_id_list.size(); ++i) {
    const PABoxId& id = pa_box_id_list[i];
    PABox& box = pa_box_map[id.get_x()][id.get_y()];
    box.get_net_pin_env_result_map().clear();
    box.get_net_pin_env_patch_map().clear();
    const PlanarCoord box_index(id.get_x(), id.get_y());
    const auto query = RTUTIL.convertToBGRectInt(PlanarRect(box_index, box_index));
    const auto reaches_box = [&](const PlanarRect& rect) {
      const auto indices = getPABoxIndexRect(pa_model, RTUTIL.getEnlargedRect(rect, detection_distance));
      return indices && RTUTIL.isInside(*indices, box_index);
    };
    std::vector<NetShape> shapes;
    for (auto iter = rtree.qbegin(bgi::intersects(query)); iter != rtree.qend(); ++iter) {
      PABox& owner_box = *iter->second;
      if (!include_active_box && owner_box.get_stage_active()) {
        continue;
      }
      for (auto& [net_idx, pin_result_map] : owner_box.get_net_pin_own_result_map()) {
        for (auto& [pin_idx, segments] : pin_result_map) {
          for (auto& segment : segments) {
            RTDM.getNetDetailedShapeList(net_idx, segment, shapes);
            if (std::ranges::any_of(shapes, [&](const NetShape& shape) { return reaches_box(shape.get_rect()); })) {
              box.get_net_pin_env_result_map()[net_idx][pin_idx].insert(&segment);
            }
          }
        }
      }
      for (auto& [net_idx, pin_patch_map] : owner_box.get_net_pin_own_patch_map()) {
        for (auto& [pin_idx, patches] : pin_patch_map) {
          for (auto& patch : patches) {
            if (reaches_box(patch.get_real_rect())) {
              box.get_net_pin_env_patch_map()[net_idx][pin_idx].insert(&patch);
            }
          }
        }
      }
    }
  }
  if (!include_active_box) {
    for (const PABoxId& id : pa_box_id_list) {
      pa_box_map[id.get_x()][id.get_y()].set_stage_active(false);
    }
  }
}

void PinAccessor::addPAResultToEnvironment(PAModel& pa_model, GridMap<bool>& active_box_map, GridMap<omp_lock_t>& environment_lock_map, int32_t net_idx,
                                           int32_t pin_idx, Segment<LayerCoord>& segment)
{
  int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
  std::set<PABoxId, CmpPABoxId> pa_box_id_set;
  for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, segment)) {
    std::set<PABoxId, CmpPABoxId> shape_box_id_set = getPABoxIdSet(pa_model, RTUTIL.getEnlargedRect(net_shape, detection_distance));
    pa_box_id_set.insert(shape_box_id_set.begin(), shape_box_id_set.end());
  }
  GridMap<PABox>& pa_box_map = pa_model.get_pa_box_map();
  for (const PABoxId& pa_box_id : pa_box_id_set) {
    if (!active_box_map[pa_box_id.get_x()][pa_box_id.get_y()]) {
      continue;
    }
    omp_set_lock(&environment_lock_map[pa_box_id.get_x()][pa_box_id.get_y()]);
    pa_box_map[pa_box_id.get_x()][pa_box_id.get_y()].get_net_pin_env_result_map()[net_idx][pin_idx].insert(&segment);
    omp_unset_lock(&environment_lock_map[pa_box_id.get_x()][pa_box_id.get_y()]);
  }
}

void PinAccessor::addPAPatchToEnvironment(PAModel& pa_model, GridMap<bool>& active_box_map, GridMap<omp_lock_t>& environment_lock_map, int32_t net_idx,
                                          int32_t pin_idx, EXTLayerRect& patch)
{
  int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
  GridMap<PABox>& pa_box_map = pa_model.get_pa_box_map();
  for (const PABoxId& pa_box_id : getPABoxIdSet(pa_model, RTUTIL.getEnlargedRect(patch.get_real_rect(), detection_distance))) {
    if (!active_box_map[pa_box_id.get_x()][pa_box_id.get_y()]) {
      continue;
    }
    omp_set_lock(&environment_lock_map[pa_box_id.get_x()][pa_box_id.get_y()]);
    pa_box_map[pa_box_id.get_x()][pa_box_id.get_y()].get_net_pin_env_patch_map()[net_idx][pin_idx].insert(&patch);
    omp_unset_lock(&environment_lock_map[pa_box_id.get_x()][pa_box_id.get_y()]);
  }
}

void PinAccessor::freePABoxMap(PAModel& pa_model)
{
  pa_model.get_environment_rtree().clear();
  pa_model.get_pa_box_map().free();
  std::vector<std::vector<PABoxId>>().swap(pa_model.get_pa_box_id_list_list());
}

void PinAccessor::buildFixedRect(PABox& pa_box)
{
  pa_box.get_fixed_geometry().build(RTDM.getTypeLayerNetFixedRectMap(pa_box.get_box_rect()));
}

void PAFixedGeometry::build(const std::map<bool, std::map<int32_t, std::map<int32_t, std::set<EXTLayerRect*>>>>& fixed_rect_map)
{
  if (_built) {
    RTLOG.error(Loc::current(), "The fixed PA geometry has already been built!");
  }
  size_t shape_num = 0;
  for (const auto& [is_routing, layer_net_rect_map] : fixed_rect_map) {
    for (const auto& [layer_idx, net_rect_map] : layer_net_rect_map) {
      for (const auto& [net_idx, rect_set] : net_rect_map) {
        shape_num += rect_set.size();
        if (net_idx != -1) {
          _net_idx_list.push_back(net_idx);
        }
      }
    }
  }
  std::ranges::sort(_net_idx_list);
  _net_idx_list.erase(std::unique(_net_idx_list.begin(), _net_idx_list.end()), _net_idx_list.end());
  _shape_list.reserve(shape_num);
  std::map<int32_t, std::vector<RectRTree::value_type>> layer_value_map;
  for (const auto& [is_routing, layer_net_rect_map] : fixed_rect_map) {
    for (const auto& [layer_idx, net_rect_map] : layer_net_rect_map) {
      auto& value_list = layer_value_map[layer_idx];
      for (const auto& [net_idx, rect_set] : net_rect_map) {
        for (EXTLayerRect* rect : rect_set) {
          if (rect == nullptr || rect->get_layer_idx() != layer_idx || rect->get_real_rect().isIncorrect()) {
            RTLOG.error(Loc::current(), "Invalid fixed PA geometry on layer ", layer_idx);
          }
          value_list.emplace_back(Utility::convertToBGRectInt(rect->get_real_rect()), _shape_list.size());
          _shape_list.push_back({net_idx, rect, is_routing});
        }
      }
    }
  }
  for (const auto& [layer_idx, value_list] : layer_value_map) {
    _layer_rect_rtree_map.emplace(layer_idx, RectRTree(value_list.begin(), value_list.end()));
  }
  _built = true;
}

std::vector<size_t> PAFixedGeometry::query(const std::vector<LayerRect>& region_list) const
{
  if (!_built) {
    RTLOG.error(Loc::current(), "The fixed PA geometry has not been built!");
  }
  std::vector<size_t> shape_idx_list;
  if (region_list.empty()) {
    shape_idx_list.resize(_shape_list.size());
    std::iota(shape_idx_list.begin(), shape_idx_list.end(), size_t{0});
    return shape_idx_list;
  }
  for (const LayerRect& region : region_list) {
    if (region.isIncorrect()) {
      RTLOG.error(Loc::current(), "Invalid fixed PA geometry query region!");
    }
    auto layer_iter = _layer_rect_rtree_map.find(region.get_layer_idx());
    if (layer_iter == _layer_rect_rtree_map.end()) {
      continue;
    }
    const RectRTree& rtree = layer_iter->second;
    for (auto iter = rtree.qbegin(bgi::intersects(Utility::convertToBGRectInt(region))); iter != rtree.qend(); ++iter) {
      shape_idx_list.push_back(iter->second);
    }
  }
  // A region union must not duplicate shapes or expose R-tree traversal order to DRC.
  std::ranges::sort(shape_idx_list);
  shape_idx_list.erase(std::unique(shape_idx_list.begin(), shape_idx_list.end()), shape_idx_list.end());
  return shape_idx_list;
}

void PinAccessor::buildAccessPoint(PAModel& pa_model, PABox& pa_box)
{
  PlanarRect query_rect = RTUTIL.getEnlargedRect(pa_box.get_box_rect().get_real_rect(), RTDM.getDatabase().get_detection_distance());
  std::vector<PAModel::AccessPointRTree::value_type> value_list;
  pa_model.get_access_point_rtree().query(bgi::intersects(RTUTIL.convertToBGRectInt(query_rect)), std::back_inserter(value_list));
  for (auto& [rect, net_access_point] : value_list) {
    pa_box.get_net_access_point_map()[net_access_point.first].insert(net_access_point.second);
  }
}

void PinAccessor::initPATaskList(PAModel& pa_model, PABox& pa_box)
{
  std::vector<PANet>& pa_net_list = pa_model.get_pa_net_list();
  std::vector<PATask>& pa_task_list = pa_box.get_pa_task_list();
  std::vector<int32_t>& task_order_list = pa_box.get_task_order_list();
  std::vector<PATaskResult>& task_result_list = pa_box.get_curr_result().get_task_result_list();
  if (!pa_task_list.empty() || !task_order_list.empty() || !task_result_list.empty()) {
    RTLOG.error(Loc::current(), "The PA task table must be empty before initialization!");
  }

  EXTPlanarRect& box_rect = pa_box.get_box_rect();
  PlanarRect& box_real_rect = box_rect.get_real_rect();
  std::map<int32_t, std::map<int32_t, std::set<AccessPoint*>>> net_pin_access_point_map;
  {
    for (auto& [net_idx, access_point_set] : pa_box.get_net_access_point_map()) {
      for (AccessPoint* access_point : access_point_set) {
        if (!RTUTIL.isInside(box_real_rect, access_point->get_real_coord())) {
          continue;
        }
        PABoxId& owner_box_id = pa_net_list[net_idx].get_pa_pin_list()[access_point->get_pin_idx()].get_owner_pa_box_id();
        if (owner_box_id != pa_box.get_pa_box_id()) {
          continue;
        }
        net_pin_access_point_map[net_idx][access_point->get_pin_idx()].insert(access_point);
      }
    }
  }
  size_t task_num = 0;
  for (const auto& [net_idx, pin_access_point_map] : net_pin_access_point_map) {
    task_num += pin_access_point_map.size();
  }
  pa_task_list.reserve(task_num);
  task_order_list.reserve(task_num);
  // Canonical task order is net/pin order; only task_order_list is reordered by the scheduler.
  for (auto& [net_idx, pin_access_point_map] : net_pin_access_point_map) {
    PANet& pa_net = pa_net_list[net_idx];
    for (auto& [pin_idx, access_point_set] : pin_access_point_map) {
      PAPin* pa_pin = &pa_net.get_pa_pin_list()[pin_idx];
      std::vector<PAGroup> pa_group_list(2);
      {
        pa_group_list.front().set_is_target(false);
        for (AccessPoint* access_point : access_point_set) {
          pa_group_list.front().get_coord_list().push_back(access_point->getRealLayerCoord());
        }
        pa_group_list.back().set_is_target(true);
        buildPinTargetCoordList(*pa_pin, box_real_rect, pa_group_list.back().get_coord_list());
      }
      if (pa_group_list.front().get_coord_list().empty() || pa_group_list.back().get_coord_list().empty()) {
        continue;
      }
      int32_t task_idx = static_cast<int32_t>(pa_task_list.size());
      PATask* pa_task = &pa_task_list.emplace_back();
      pa_task->set_net_idx(net_idx);
      pa_task->set_task_idx(task_idx);
      pa_task->set_pa_pin(pa_pin);
      if (pa_pin->get_access_point().get_real_coord() != PlanarCoord(-1, -1)) {
        pa_task->set_selected_access_point(&pa_pin->get_access_point());
      }
      pa_task->set_connect_type(pa_net.get_connect_type());
      pa_task->set_pa_group_list(std::move(pa_group_list));
      {
        std::vector<PlanarCoord> coord_list;
        for (const PAGroup& pa_group : pa_task->get_pa_group_list()) {
          for (const LayerCoord& coord : pa_group.get_coord_list()) {
            coord_list.push_back(coord);
          }
        }
        pa_task->set_bounding_box(RTUTIL.getBoundingBox(coord_list));
      }
      pa_task->set_routed_times(0);
      task_order_list.push_back(task_idx);
    }
  }
  std::ranges::sort(task_order_list, [&pa_task_list](int32_t a, int32_t b) { return CmpPATask()(&pa_task_list[a], &pa_task_list[b]); });
}

void PinAccessor::initPATaskResult(PABox& pa_box)
{
  auto& pa_task_list = pa_box.get_pa_task_list();
  auto& task_result_list = pa_box.get_curr_result().get_task_result_list();
  auto& net_pin_own_result_map = pa_box.get_net_pin_own_result_map();
  auto& net_pin_own_patch_map = pa_box.get_net_pin_own_patch_map();
  if (!task_result_list.empty()) {
    RTLOG.error(Loc::current(), "The PA task results must be empty before import!");
  }
  task_result_list.resize(pa_task_list.size());
  {
    // Transfer only tasked pins. Untasked owner results remain available as fixed environment.
    for (PATask& pa_task : pa_task_list) {
      int32_t net_idx = pa_task.get_net_idx();
      int32_t pin_idx = pa_task.get_pa_pin()->get_pin_idx();
      PATaskResult& task_result = task_result_list[pa_task.get_task_idx()];
      task_result.set_access_point(pa_task.get_pa_pin()->get_access_point());

      if (auto net_iter = net_pin_own_result_map.find(net_idx); net_iter != net_pin_own_result_map.end()) {
        auto& pin_access_result_map = net_iter->second;
        if (auto result_node = pin_access_result_map.extract(pin_idx); !result_node.empty()) {
          task_result.get_segment_list() = std::move(result_node.mapped());
        }
        if (pin_access_result_map.empty()) {
          net_pin_own_result_map.erase(net_iter);
        }
      }

      if (auto net_iter = net_pin_own_patch_map.find(net_idx); net_iter != net_pin_own_patch_map.end()) {
        auto& pin_access_patch_map = net_iter->second;
        if (auto patch_node = pin_access_patch_map.extract(pin_idx); !patch_node.empty()) {
          task_result.get_patch_list() = std::move(patch_node.mapped());
        }
        if (pin_access_patch_map.empty()) {
          net_pin_own_patch_map.erase(net_iter);
        }
      }
    }
  }
  for (auto& [net_idx, pin_access_result_map] : net_pin_own_result_map) {
    for (auto& [pin_idx, segment_list] : pin_access_result_map) {
      for (Segment<LayerCoord>& segment : segment_list) {
        pa_box.get_net_pin_env_result_map()[net_idx][pin_idx].insert(&segment);
      }
    }
  }
  for (auto& [net_idx, pin_access_patch_map] : net_pin_own_patch_map) {
    for (auto& [pin_idx, patch_list] : pin_access_patch_map) {
      for (EXTLayerRect& patch : patch_list) {
        pa_box.get_net_pin_env_patch_map()[net_idx][pin_idx].insert(&patch);
      }
    }
  }
}

void PinAccessor::buildRouteViolation(PAModel& pa_model, const std::vector<PABoxId>& pa_box_id_list)
{
  if (pa_model.get_route_violation_list().empty()) {
    return;
  }
  GridMap<PABox>& pa_box_map = pa_model.get_pa_box_map();
  std::set<PABoxId, CmpPABoxId> active_box_id_set(pa_box_id_list.begin(), pa_box_id_list.end());

  std::vector<Violation>& route_violation_list = pa_model.get_route_violation_list();
  std::vector<Violation> remaining_violation_list;
  remaining_violation_list.reserve(route_violation_list.size());
  for (Violation& violation : route_violation_list) {
    PABoxId owner_box_id = getPABoxId(pa_model, violation.get_violation_shape().get_real_rect().getMidPoint());
    if (!RTUTIL.exist(active_box_id_set, owner_box_id)) {
      remaining_violation_list.push_back(std::move(violation));
      continue;
    }
    pa_box_map[owner_box_id.get_x()][owner_box_id.get_y()].get_curr_result().get_route_violation_list().push_back(std::move(violation));
  }
  route_violation_list = std::move(remaining_violation_list);
}

void PinAccessor::updateRouteViolation(PAModel& pa_model, const std::vector<PABoxId>& pa_box_id_list)
{
  GridMap<PABox>& pa_box_map = pa_model.get_pa_box_map();
  std::set<Violation, CmpViolation> route_violation_set(pa_model.get_route_violation_list().begin(), pa_model.get_route_violation_list().end());
  for (const PABoxId& pa_box_id : pa_box_id_list) {
    std::vector<Violation>& violation_list = pa_box_map[pa_box_id.get_x()][pa_box_id.get_y()].get_route_violation_list();
    route_violation_set.insert(violation_list.begin(), violation_list.end());
    std::vector<Violation>().swap(violation_list);
  }
  pa_model.get_route_violation_list().assign(route_violation_set.begin(), route_violation_set.end());
}

bool PinAccessor::needRouting(PABox& pa_box)
{
  if (pa_box.get_pa_task_list().empty()) {
    return false;
  }
  if (!pa_box.get_initial_routing() && pa_box.get_curr_result().get_route_violation_list().empty()) {
    return false;
  }
  return true;
}

void PinAccessor::buildBoxTrackAxis(PABox& pa_box)
{
  int32_t manufacture_grid = RTDM.getDatabase().get_manufacture_grid();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();

  std::vector<int32_t> x_scale_list;
  std::vector<int32_t> y_scale_list;

  PlanarRect& box_real_rect = pa_box.get_box_rect().get_real_rect();
  int32_t ll_x = box_real_rect.get_ll_x();
  int32_t ll_y = box_real_rect.get_ll_y();
  int32_t ur_x = box_real_rect.get_ur_x();
  int32_t ur_y = box_real_rect.get_ur_y();
  // 避免 off_grid
  while (ll_x % manufacture_grid != 0) {
    ll_x++;
  }
  while (ll_y % manufacture_grid != 0) {
    ll_y++;
  }
  while (ur_x % manufacture_grid != 0) {
    ur_x--;
  }
  while (ur_y % manufacture_grid != 0) {
    ur_y--;
  }
  std::map<int32_t, std::pair<std::set<int32_t>, std::set<int32_t>>>& layer_axis_map = pa_box.get_layer_axis_map();
  layer_axis_map.clear();
  for (RoutingLayer& routing_layer : routing_layer_list) {
    for (int32_t x_scale : RTUTIL.getScaleList(ll_x, ur_x, routing_layer.getXTrackGridList())) {
      x_scale_list.push_back(x_scale);
      if (routing_layer.isPreferH()) {
        layer_axis_map[routing_layer.get_layer_idx()].first.insert(x_scale);
      }
    }
    for (int32_t y_scale : RTUTIL.getScaleList(ll_y, ur_y, routing_layer.getYTrackGridList())) {
      y_scale_list.push_back(y_scale);
      if (!routing_layer.isPreferH()) {
        layer_axis_map[routing_layer.get_layer_idx()].second.insert(y_scale);
      }
    }
  }
  for (int32_t task_idx : pa_box.get_task_order_list()) {
    PATask* pa_task = &pa_box.get_pa_task_list()[task_idx];
    for (const PAGroup& pa_group : pa_task->get_pa_group_list()) {
      for (const LayerCoord& coord : pa_group.get_coord_list()) {
        int32_t layer_idx = coord.get_layer_idx();
        layer_axis_map[layer_idx].first.insert(coord.get_x());
        layer_axis_map[layer_idx].second.insert(coord.get_y());
        x_scale_list.push_back(coord.get_x());
        y_scale_list.push_back(coord.get_y());
      }
    }
  }

  ScaleAxis& box_track_axis = pa_box.get_box_track_axis();
  std::ranges::sort(x_scale_list);
  x_scale_list.erase(std::ranges::unique(x_scale_list).begin(), x_scale_list.end());
  box_track_axis.set_x_grid_list(RTUTIL.makeScaleGridList(x_scale_list));
  std::ranges::sort(y_scale_list);
  y_scale_list.erase(std::ranges::unique(y_scale_list).begin(), y_scale_list.end());
  box_track_axis.set_y_grid_list(RTUTIL.makeScaleGridList(y_scale_list));
}

void PinAccessor::buildLayerNodeMap(PABox& pa_box)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();

  PlanarCoord& real_ll = pa_box.get_box_rect().get_real_ll();
  PlanarCoord& real_ur = pa_box.get_box_rect().get_real_ur();
  ScaleAxis& box_track_axis = pa_box.get_box_track_axis();
  std::vector<int32_t> x_list = RTUTIL.getScaleList(real_ll.get_x(), real_ur.get_x(), box_track_axis.get_x_grid_list());
  std::vector<int32_t> y_list = RTUTIL.getScaleList(real_ll.get_y(), real_ur.get_y(), box_track_axis.get_y_grid_list());

  std::vector<GridMap<PANode>>& layer_node_map = pa_box.get_layer_node_map();
  layer_node_map.resize(routing_layer_list.size());
  for (int32_t layer_idx = 0; layer_idx < static_cast<int32_t>(layer_node_map.size()); layer_idx++) {
    GridMap<PANode>& pa_node_map = layer_node_map[layer_idx];
    pa_node_map.init(x_list.size(), y_list.size());
    for (size_t x = 0; x < x_list.size(); x++) {
      for (size_t y = 0; y < y_list.size(); y++) {
        PANode& pa_node = pa_node_map[x][y];
        pa_node.set_x(x_list[x]);
        pa_node.set_y(y_list[y]);
        pa_node.set_layer_idx(layer_idx);
      }
    }
  }
}

void PinAccessor::buildLayerShadowMap(PABox& pa_box)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();

  pa_box.get_layer_shadow_map().resize(routing_layer_list.size());
}

void PinAccessor::buildPANodeNeighbor(PABox& pa_box)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  int32_t bottom_routing_layer_idx = RTDM.getConfig().bottom_routing_layer_idx;
  int32_t top_routing_layer_idx = RTDM.getConfig().top_routing_layer_idx;

  std::vector<GridMap<PANode>>& layer_node_map = pa_box.get_layer_node_map();
  std::map<int32_t, std::pair<std::set<int32_t>, std::set<int32_t>>>& layer_axis_map = pa_box.get_layer_axis_map();
  for (int32_t layer_idx = 0; layer_idx < static_cast<int32_t>(layer_node_map.size()); layer_idx++) {
    bool routing_hv = true;
    if (layer_idx < bottom_routing_layer_idx || top_routing_layer_idx < layer_idx) {
      routing_hv = false;
    }
    GridMap<PANode>& pa_node_map = layer_node_map[layer_idx];
    if (pa_node_map.get_x_size() == 0 || pa_node_map.get_y_size() == 0) {
      continue;
    }
    std::set<int32_t> neighbor_layer_x_axis_set;
    std::set<int32_t> neighbor_layer_y_axis_set;
    if (layer_idx != 0) {
      neighbor_layer_x_axis_set.insert(layer_axis_map[layer_idx - 1].first.begin(), layer_axis_map[layer_idx - 1].first.end());
      neighbor_layer_y_axis_set.insert(layer_axis_map[layer_idx - 1].second.begin(), layer_axis_map[layer_idx - 1].second.end());
    }
    if (layer_idx != static_cast<int32_t>(layer_node_map.size()) - 1) {
      neighbor_layer_x_axis_set.insert(layer_axis_map[layer_idx + 1].first.begin(), layer_axis_map[layer_idx + 1].first.end());
      neighbor_layer_y_axis_set.insert(layer_axis_map[layer_idx + 1].second.begin(), layer_axis_map[layer_idx + 1].second.end());
    }
    const bool prefer_h = routing_layer_list[layer_idx].isPreferH();
    const auto& [curr_x_axis, curr_y_axis] = layer_axis_map[layer_idx];
    std::vector<uint8_t> vertical_at_x(pa_node_map.get_x_size());
    std::vector<uint8_t> horizontal_at_y(pa_node_map.get_y_size());
    if (routing_hv) {
      for (int32_t x = 0; x < pa_node_map.get_x_size(); x++) {
        const int32_t real_x = pa_node_map[x][0].get_x();
        vertical_at_x[x] = neighbor_layer_x_axis_set.contains(real_x) || (prefer_h && curr_x_axis.contains(real_x));
      }
      for (int32_t y = 0; y < pa_node_map.get_y_size(); y++) {
        const int32_t real_y = pa_node_map[0][y].get_y();
        horizontal_at_y[y] = neighbor_layer_y_axis_set.contains(real_y) || (!prefer_h && curr_y_axis.contains(real_y));
      }
    }
    for (int32_t x = 0; x < pa_node_map.get_x_size(); x++) {
      for (int32_t y = 0; y < pa_node_map.get_y_size(); y++) {
        PANode& pa_node = pa_node_map[x][y];
        if (horizontal_at_y[y]) {
          if (x != 0) {
            pa_node.setNeighborNode(Orientation::kWest, &pa_node_map[x - 1][y]);
          }
          if (x != pa_node_map.get_x_size() - 1) {
            pa_node.setNeighborNode(Orientation::kEast, &pa_node_map[x + 1][y]);
          }
        }
        if (vertical_at_x[x]) {
          if (y != 0) {
            pa_node.setNeighborNode(Orientation::kSouth, &pa_node_map[x][y - 1]);
          }
          if (y != pa_node_map.get_y_size() - 1) {
            pa_node.setNeighborNode(Orientation::kNorth, &pa_node_map[x][y + 1]);
          }
        }
        if (layer_idx != 0) {
          pa_node.setNeighborNode(Orientation::kBelow, &layer_node_map[layer_idx - 1][x][y]);
        }
        if (layer_idx != static_cast<int32_t>(layer_node_map.size()) - 1) {
          pa_node.setNeighborNode(Orientation::kAbove, &layer_node_map[layer_idx + 1][x][y]);
        }
      }
    }
  }
}

void PinAccessor::buildBoxEnvironment(PABox& pa_box)
{
  for (const PAFixedShape& shape : pa_box.get_fixed_geometry().get_shape_list()) {
    updateFixedRectToEnvironment(pa_box, ChangeType::kAdd, shape.net_idx, shape.rect, shape.is_routing);
  }
  for (auto& [net_idx, pin_access_result_map] : pa_box.get_net_pin_env_result_map()) {
    for (auto& [pin_idx, segment_set] : pin_access_result_map) {
      for (Segment<LayerCoord>* segment : segment_set) {
        updateFixedRectToEnvironment(pa_box, ChangeType::kAdd, net_idx, segment);
      }
    }
  }
  for (PATask& pa_task : pa_box.get_pa_task_list()) {
    for (Segment<LayerCoord>& segment : pa_box.get_curr_result().get_task_result_list()[pa_task.get_task_idx()].get_segment_list()) {
      updateRoutedRectToEnvironment(pa_box, ChangeType::kAdd, pa_task.get_net_idx(), segment);
    }
  }
  for (auto& [net_idx, pin_access_patch_map] : pa_box.get_net_pin_env_patch_map()) {
    for (auto& [pin_idx, patch_set] : pin_access_patch_map) {
      for (EXTLayerRect* patch : patch_set) {
        updateFixedRectToEnvironment(pa_box, ChangeType::kAdd, net_idx, patch, true);
      }
    }
  }
  for (PATask& pa_task : pa_box.get_pa_task_list()) {
    for (EXTLayerRect& patch : pa_box.get_curr_result().get_task_result_list()[pa_task.get_task_idx()].get_patch_list()) {
      updateRoutedRectToEnvironment(pa_box, ChangeType::kAdd, pa_task.get_net_idx(), patch, true);
    }
  }
  for (Violation& violation : pa_box.get_curr_result().get_route_violation_list()) {
    addRouteViolationToGraph(pa_box, violation);
  }
  for (PAShadow& pa_shadow : pa_box.get_layer_shadow_map()) {
    pa_shadow.buildFixedRectRTree();
  }
}

void PinAccessor::exemptPinShape(PAModel& pa_model, PABox& pa_box)
{
  int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  std::vector<PANet>& pa_net_list = pa_model.get_pa_net_list();
  ScaleAxis& box_track_axis = pa_box.get_box_track_axis();
  std::vector<GridMap<PANode>>& layer_node_map = pa_box.get_layer_node_map();
  auto& routing_fixed_rect_rtree_map = RTDM.getDatabase().get_type_layer_fixed_rect_rtree_map()[true];

  for (auto& [pa_net_idx, access_point_set] : pa_box.get_net_access_point_map()) {
    std::vector<PAPin>& pa_pin_list = pa_net_list[pa_net_idx].get_pa_pin_list();
    for (AccessPoint* access_point : access_point_set) {
      PAPin& pa_pin = pa_pin_list[access_point->get_pin_idx()];
      if (pa_pin.get_is_core()) {
        if (!RTUTIL.existTrackGrid(access_point->get_real_coord(), box_track_axis)) {
          continue;
        }
        PlanarCoord grid_coord = RTUTIL.getTrackGrid(access_point->get_real_coord(), box_track_axis);
        PANode& pa_node = layer_node_map[access_point->get_layer_idx()][grid_coord.get_x()][grid_coord.get_y()];
        for (Orientation orient : {Orientation::kAbove, Orientation::kBelow}) {
          if (pa_node.hasFixedRectOrient(orient)) {
            pa_node.delFixedRectNet(orient, -1);
            PANode* neighbor_node = pa_node.getNeighborNode(orient);
            if (neighbor_node == nullptr) {
              continue;
            }
            Orientation oppo_orientation = RTUTIL.getOppositeOrientation(orient);
            neighbor_node->delFixedRectNet(oppo_orientation, -1);
          }
        }
      } else {
        std::vector<Orientation> exempt_orientation_list = getExemptOrientationList(pa_pin, routing_layer_list[access_point->get_layer_idx()].isPreferH());
        auto rtree_iter = routing_fixed_rect_rtree_map.find(access_point->get_layer_idx());
        PlanarRect real_rect = RTUTIL.getEnlargedRect(access_point->get_real_coord(), detection_distance);
        if (!RTUTIL.existTrackGrid(real_rect, box_track_axis)) {
          continue;
        }
        PlanarRect grid_rect = RTUTIL.getTrackGrid(real_rect, box_track_axis);
        for (int32_t x = grid_rect.get_ll_x(); x <= grid_rect.get_ur_x(); x++) {
          for (int32_t y = grid_rect.get_ll_y(); y <= grid_rect.get_ur_y(); y++) {
            PANode& pa_node = layer_node_map[access_point->get_layer_idx()][x][y];

            bool within_shape = false;
            if (rtree_iter != routing_fixed_rect_rtree_map.end()) {
              PlanarRect query_rect(pa_node.get_planar_coord(), pa_node.get_planar_coord());
              for (auto query_iter = rtree_iter->second.qbegin(bgi::intersects(RTUTIL.convertToBGRectInt(query_rect))); query_iter != rtree_iter->second.qend();
                   query_iter++) {
                if (query_iter->second.first == pa_net_idx) {
                  continue;
                }
                within_shape = true;
                break;
              }
            }
            if (within_shape) {
              continue;
            }
            for (Orientation orientation : exempt_orientation_list) {
              pa_node.delFixedRectNet(orientation, -1);
              if (PANode* neighbor_node = pa_node.getNeighborNode(orientation)) {
                neighbor_node->delFixedRectNet(RTUTIL.getOppositeOrientation(orientation), -1);
              }
            }
          }
        }
      }
    }
  }
}

std::vector<Orientation> PinAccessor::getExemptOrientationList(PAPin& pa_pin, bool prefer_horizontal)
{
  if (pa_pin.get_is_macro()) {
    switch (pa_pin.get_macro_pin_edge()) {
      case MacroPinEdge::kNorth:
        return {Orientation::kNorth};
      case MacroPinEdge::kSouth:
        return {Orientation::kSouth};
      case MacroPinEdge::kEast:
        return {Orientation::kEast};
      case MacroPinEdge::kWest:
        return {Orientation::kWest};
      default:
        break;
    }
  }
  if (prefer_horizontal) {
    return {Orientation::kEast, Orientation::kWest};
  }
  return {Orientation::kSouth, Orientation::kNorth};
}

std::vector<int32_t> PinAccessor::initTaskSchedule(PABox& pa_box)
{
  bool initial_routing = pa_box.get_initial_routing();

  std::vector<int32_t> routing_task_list;
  if (initial_routing) {
    routing_task_list = pa_box.get_task_order_list();
  } else {
    updateTaskSchedule(pa_box, routing_task_list, 0);
  }
  return routing_task_list;
}

void PinAccessor::removeTaskResult(PABox& pa_box, PATask* pa_task)
{
  int32_t curr_net_idx = pa_task->get_net_idx();
  int32_t curr_task_idx = pa_task->get_task_idx();
  std::vector<Segment<LayerCoord>>& routing_segment_list = pa_box.get_curr_result().get_task_result_list()[curr_task_idx].get_segment_list();
  std::vector<EXTLayerRect>& routing_patch_list = pa_box.get_curr_result().get_task_result_list()[curr_task_idx].get_patch_list();

  for (Segment<LayerCoord>& routing_segment : routing_segment_list) {
    updateRoutedRectToEnvironment(pa_box, ChangeType::kDel, curr_net_idx, routing_segment);
  }
  for (EXTLayerRect& routing_patch : routing_patch_list) {
    updateRoutedRectToEnvironment(pa_box, ChangeType::kDel, curr_net_idx, routing_patch, true);
  }
}

void PinAccessor::initSingleRouteTask(PABox& pa_box, PATask* pa_task)
{
  const std::vector<PAGroup>& pa_group_list = pa_task->get_pa_group_list();
  if (pa_group_list.size() != 2 || pa_group_list.front().get_is_target() || !pa_group_list.back().get_is_target()
      || pa_group_list.front().get_coord_list().empty() || pa_group_list.back().get_coord_list().empty()) {
    RTLOG.error(Loc::current(), "The PA task must contain one nonempty source group and one nonempty target group!");
  }
  ScaleAxis& box_track_axis = pa_box.get_box_track_axis();
  std::vector<GridMap<PANode>>& layer_node_map = pa_box.get_layer_node_map();
  std::map<LayerCoord, AccessPoint*, CmpLayerCoordByXASC> source_access_point_map;
  for (AccessPoint* access_point : pa_box.get_net_access_point_map()[pa_task->get_net_idx()]) {
    if (access_point->get_pin_idx() == pa_task->get_pa_pin()->get_pin_idx()) {
      source_access_point_map.emplace(access_point->getRealLayerCoord(), access_point);
    }
  }

  // single task
  PARouteState& route_state = pa_box.get_route_state();
  route_state.set_curr_route_task(pa_task);
  pa_task->set_selected_access_point(nullptr);
  route_state.get_source_node_access_point_map().clear();
  for (const PAGroup& pa_group : pa_group_list) {
    auto& node_list = pa_group.get_is_target() ? route_state.get_target_node_list() : route_state.get_source_node_list();
    node_list.clear();
    node_list.reserve(pa_group.get_coord_list().size());
    for (const LayerCoord& coord : pa_group.get_coord_list()) {
      if (!RTUTIL.existTrackGrid(coord, box_track_axis)) {
        RTLOG.error(Loc::current(), "The coord can not find grid!");
      }
      PlanarCoord grid_coord = RTUTIL.getTrackGrid(coord, box_track_axis);
      PANode& pa_node = layer_node_map[coord.get_layer_idx()][grid_coord.get_x()][grid_coord.get_y()];
      node_list.push_back(&pa_node);
      if (pa_group.get_is_target()) {
        pa_node.set_is_target(true);
      } else {
        auto access_iter = source_access_point_map.find(coord);
        if (access_iter != source_access_point_map.end()) {
          route_state.get_source_node_access_point_map().emplace(&pa_node, access_iter->second);
        }
      }
    }
  }
  route_state.get_routing_segment_list().clear();
}

bool PinAccessor::routeSinglePath(PABox& pa_box)
{
  initPathHead(pa_box);
  while (pa_box.get_route_state().get_path_head_node() != nullptr) {
    if (reachEnd(pa_box)) {
      return true;
    }
    expandSearching(pa_box);
    resetPathHead(pa_box);
  }
  return false;
}

void PinAccessor::initPathHead(PABox& pa_box)
{
  const auto& source_access_point_map = pa_box.get_route_state().get_source_node_access_point_map();
  for (PANode* source_node : pa_box.get_route_state().get_source_node_list()) {
    auto access_point_iter = source_access_point_map.find(source_node);
    source_node->set_known_cost(access_point_iter == source_access_point_map.end() ? 0 : access_point_iter->second->get_init_cost());
    source_node->set_estimated_cost(getEstimateCostToEnd(pa_box, source_node));
    pushToOpenList(pa_box, source_node);
  }
  resetPathHead(pa_box);
}

bool PinAccessor::reachEnd(PABox& pa_box)
{
  return pa_box.get_route_state().get_path_head_node()->get_is_target();
}

void PinAccessor::expandSearching(PABox& pa_box)
{
  OpenQueue<PANode>& open_queue = pa_box.get_route_state().get_open_queue();
  PANode* path_head_node = pa_box.get_route_state().get_path_head_node();
  AccessPoint* source_access_point = nullptr;
  auto source_iter = pa_box.get_route_state().get_source_node_access_point_map().find(path_head_node);
  if (source_iter != pa_box.get_route_state().get_source_node_access_point_map().end()) {
    source_access_point = source_iter->second;
  }

  for (Orientation orientation : PANode::kOrientationList) {
    PANode* neighbor_node = path_head_node->getNeighborNode(orientation);
    if (neighbor_node == nullptr) {
      continue;
    }
    if (neighbor_node->isClose()) {
      continue;
    }
    ViaMasterIdx parent_via_master_idx;
    if (path_head_node->get_layer_idx() != neighbor_node->get_layer_idx()) {
      int32_t below_layer_idx = std::min(path_head_node->get_layer_idx(), neighbor_node->get_layer_idx());
      if (source_access_point == nullptr || source_access_point->get_candidate_via_list().empty()) {
        std::vector<std::vector<ViaMaster>>& layer_via_master_list = RTDM.getDatabase().get_layer_via_master_list();
        if (below_layer_idx < 0 || below_layer_idx >= static_cast<int32_t>(layer_via_master_list.size()) || layer_via_master_list[below_layer_idx].empty()) {
          RTLOG.error(Loc::current(), "No via master is available for layer ", below_layer_idx);
          return;
        }
        parent_via_master_idx = layer_via_master_list[below_layer_idx].front().get_via_master_idx();
      } else {
        LayerCoord via_coord = path_head_node->get_layer_idx() < neighbor_node->get_layer_idx() ? *path_head_node : *neighbor_node;
        parent_via_master_idx = getSelectedViaMasterIdx(pa_box, *source_access_point, via_coord);
        if (!parent_via_master_idx.isValid()) {
          continue;
        }
      }
    }
    double known_cost = getKnownCost(pa_box, path_head_node, neighbor_node);
    if (neighbor_node->isOpen() && known_cost < neighbor_node->get_known_cost()) {
      neighbor_node->set_known_cost(known_cost);
      neighbor_node->set_parent_node(path_head_node);
      neighbor_node->set_parent_via_master_idx(parent_via_master_idx);
      open_queue.push(neighbor_node);
    } else if (neighbor_node->isNone()) {
      neighbor_node->set_known_cost(known_cost);
      neighbor_node->set_parent_node(path_head_node);
      neighbor_node->set_parent_via_master_idx(parent_via_master_idx);
      neighbor_node->set_estimated_cost(getEstimateCostToEnd(pa_box, neighbor_node));
      pushToOpenList(pa_box, neighbor_node);
    }
  }
}

void PinAccessor::resetPathHead(PABox& pa_box)
{
  pa_box.get_route_state().set_path_head_node(popFromOpenList(pa_box));
}

std::vector<Segment<LayerCoord>> PinAccessor::getRoutingSegmentListByNode(PANode* node)
{
  std::vector<Segment<LayerCoord>> routing_segment_list;

  PANode* curr_node = node;
  PANode* pre_node = curr_node->get_parent_node();

  if (pre_node == nullptr) {
    // 起点和终点重合
    return routing_segment_list;
  }
  PANode* planar_first_node = nullptr;
  PANode* planar_second_node = nullptr;
  Orientation planar_orientation = Orientation::kNone;
  while (pre_node != nullptr) {
    Orientation orientation = RTUTIL.getOrientation(*curr_node, *pre_node);
    if (curr_node->get_layer_idx() != pre_node->get_layer_idx()) {
      if (planar_first_node != nullptr) {
        Segment<LayerCoord> planar_segment(*planar_first_node, *planar_second_node);
        updateSegmentViaMaster(planar_segment);
        routing_segment_list.push_back(planar_segment);
        planar_first_node = nullptr;
      }
      Segment<LayerCoord> via_segment(*curr_node, *pre_node, curr_node->get_parent_via_master_idx());
      updateSegmentViaMaster(via_segment);
      routing_segment_list.push_back(via_segment);
    } else if (planar_first_node != nullptr && orientation == planar_orientation) {
      planar_second_node = pre_node;
    } else {
      if (planar_first_node != nullptr) {
        Segment<LayerCoord> planar_segment(*planar_first_node, *planar_second_node);
        updateSegmentViaMaster(planar_segment);
        routing_segment_list.push_back(planar_segment);
      }
      planar_first_node = curr_node;
      planar_second_node = pre_node;
      planar_orientation = orientation;
    }
    curr_node = pre_node;
    pre_node = pre_node->get_parent_node();
  }
  if (planar_first_node != nullptr) {
    Segment<LayerCoord> planar_segment(*planar_first_node, *planar_second_node);
    updateSegmentViaMaster(planar_segment);
    routing_segment_list.push_back(planar_segment);
  }
  return routing_segment_list;
}

void PinAccessor::updateSegmentViaMaster(Segment<LayerCoord>& segment)
{
  if (segment.hasValidViaMaster()) {
    const ViaMasterIdx& via_master_idx = segment.get_via_master_idx();
    const std::vector<std::vector<ViaMaster>>& layer_via_master_list = RTDM.getDatabase().get_layer_via_master_list();
    int32_t below_layer_idx = via_master_idx.get_below_layer_idx();
    int32_t via_idx = via_master_idx.get_via_idx();
    if (below_layer_idx < 0 || below_layer_idx >= static_cast<int32_t>(layer_via_master_list.size()) || via_idx < 0
        || via_idx >= static_cast<int32_t>(layer_via_master_list[below_layer_idx].size())) {
      RTLOG.error(Loc::current(), "The segment contains an out-of-range via master index!");
      return;
    }
    const ViaMaster& via_master = layer_via_master_list[below_layer_idx][via_idx];
    int32_t first_layer_idx = std::min(segment.get_first().get_layer_idx(), segment.get_second().get_layer_idx());
    int32_t second_layer_idx = std::max(segment.get_first().get_layer_idx(), segment.get_second().get_layer_idx());
    if (via_master.get_below_enclosure().get_layer_idx() != first_layer_idx || via_master.get_above_enclosure().get_layer_idx() != second_layer_idx) {
      RTLOG.error(Loc::current(), "The segment via master does not match its layer transition!");
    }
    return;
  }
  LayerCoord& first_coord = segment.get_first();
  LayerCoord& second_coord = segment.get_second();
  if (first_coord.get_layer_idx() == second_coord.get_layer_idx()) {
    return;
  }
  if (first_coord.get_planar_coord() != second_coord.get_planar_coord() || std::abs(first_coord.get_layer_idx() - second_coord.get_layer_idx()) != 1) {
    RTLOG.error(Loc::current(), "The segment is not a unit via segment!");
    return;
  }
  RTLOG.error(Loc::current(), "The via segment has no via master index!");
}

void PinAccessor::selectAccessPoint(PABox& pa_box)
{
  PARouteState& route_state = pa_box.get_route_state();
  PANode* source_node = route_state.get_path_head_node();
  while (source_node->get_parent_node() != nullptr) {
    source_node = source_node->get_parent_node();
  }
  auto access_point_iter = route_state.get_source_node_access_point_map().find(source_node);
  if (access_point_iter == route_state.get_source_node_access_point_map().end()) {
    RTLOG.error(Loc::current(), "The PA path does not start from an access point!");
    return;
  }
  route_state.get_curr_route_task()->set_selected_access_point(access_point_iter->second);
}

void PinAccessor::updateTaskResult(PABox& pa_box)
{
  int32_t curr_net_idx = pa_box.get_route_state().get_curr_route_task()->get_net_idx();
  int32_t curr_task_idx = pa_box.get_route_state().get_curr_route_task()->get_task_idx();
  std::vector<Segment<LayerCoord>>& routing_segment_list = pa_box.get_curr_result().get_task_result_list()[curr_task_idx].get_segment_list();
  routing_segment_list = getRoutingSegmentList(pa_box);
  // 新结果添加到graph
  for (Segment<LayerCoord>& routing_segment : routing_segment_list) {
    updateRoutedRectToEnvironment(pa_box, ChangeType::kAdd, curr_net_idx, routing_segment);
  }
}

std::vector<Segment<LayerCoord>> PinAccessor::getRoutingSegmentList(PABox& pa_box)
{
  PATask* curr_route_task = pa_box.get_route_state().get_curr_route_task();

  // getTreeByFullFlow rewrites the segment list without preserving via master indexes.
  std::map<LayerCoord, ViaMasterIdx, CmpLayerCoordByXASC> via_master_idx_map;
  for (const Segment<LayerCoord>& routing_segment : pa_box.get_route_state().get_routing_segment_list()) {
    const LayerCoord& first_coord = routing_segment.get_first();
    const LayerCoord& second_coord = routing_segment.get_second();
    if (first_coord.get_layer_idx() == second_coord.get_layer_idx()) {
      continue;
    }
    if (first_coord.get_planar_coord() != second_coord.get_planar_coord() || std::abs(first_coord.get_layer_idx() - second_coord.get_layer_idx()) != 1) {
      RTLOG.error(Loc::current(), "The routed segment is not a unit via segment!");
    }
    if (!routing_segment.hasValidViaMaster()) {
      RTLOG.error(Loc::current(), "The routed via segment has no via master index!");
    }
    int32_t below_layer_idx = std::min(first_coord.get_layer_idx(), second_coord.get_layer_idx());
    LayerCoord via_below_coord(first_coord.get_planar_coord(), below_layer_idx);
    auto [via_iter, inserted] = via_master_idx_map.emplace(via_below_coord, routing_segment.get_via_master_idx());
    if (!inserted && via_iter->second != routing_segment.get_via_master_idx()) {
      RTLOG.error(Loc::current(), "Conflicting via masters on the same routed via segment!");
    }
  }

  std::vector<LayerCoord> candidate_root_coord_list;
  std::map<LayerCoord, std::set<int32_t>, CmpLayerCoordByXASC> key_coord_pin_map;
  const std::vector<PAGroup>& pa_group_list = curr_route_task->get_pa_group_list();
  for (size_t i = 0; i < pa_group_list.size(); i++) {
    for (const LayerCoord& coord : pa_group_list[i].get_coord_list()) {
      candidate_root_coord_list.push_back(coord);
      key_coord_pin_map[coord].insert(static_cast<int32_t>(i));
    }
  }
  MTree<LayerCoord> coord_tree = RTUTIL.getTreeByFullFlow(candidate_root_coord_list, pa_box.get_route_state().get_routing_segment_list(), key_coord_pin_map);

  std::vector<Segment<LayerCoord>> routing_segment_list;
  for (Segment<TNode<LayerCoord>*>& coord_segment : RTUTIL.getSegListByTree(coord_tree)) {
    Segment<LayerCoord> segment(coord_segment.get_first()->value(), coord_segment.get_second()->value());
    if (segment.get_first().get_layer_idx() == segment.get_second().get_layer_idx()) {
      updateSegmentViaMaster(segment);
      routing_segment_list.push_back(segment);
      continue;
    }
    if (segment.get_first().get_planar_coord() != segment.get_second().get_planar_coord()) {
      RTLOG.error(Loc::current(), "The reconstructed segment has an oblique layer transition!");
    }
    int32_t below_layer_idx = std::min(segment.get_first().get_layer_idx(), segment.get_second().get_layer_idx());
    int32_t above_layer_idx = std::max(segment.get_first().get_layer_idx(), segment.get_second().get_layer_idx());
    for (int32_t layer_idx = below_layer_idx; layer_idx < above_layer_idx; layer_idx++) {
      LayerCoord first_coord(segment.get_first().get_planar_coord(), layer_idx);
      LayerCoord second_coord(segment.get_first().get_planar_coord(), layer_idx + 1);
      LayerCoord via_below_coord(first_coord.get_planar_coord(), layer_idx);
      auto via_iter = via_master_idx_map.find(via_below_coord);
      if (via_iter == via_master_idx_map.end()) {
        RTLOG.error(Loc::current(), "The reconstructed via segment has no routed via master index!");
      }
      Segment<LayerCoord> unit_segment(first_coord, second_coord, via_iter->second);
      updateSegmentViaMaster(unit_segment);
      routing_segment_list.push_back(unit_segment);
    }
  }
  return routing_segment_list;
}

// manager open list

void PinAccessor::pushToOpenList(PABox& pa_box, PANode* curr_node)
{
  OpenQueue<PANode>& open_queue = pa_box.get_route_state().get_open_queue();
  std::vector<PANode*>& single_path_visited_node_list = pa_box.get_route_state().get_single_path_visited_node_list();

  open_queue.push(curr_node);
  curr_node->set_state(PANodeState::kOpen);
  single_path_visited_node_list.push_back(curr_node);
}

PANode* PinAccessor::popFromOpenList(PABox& pa_box)
{
  PANode* node = pa_box.get_route_state().get_open_queue().pop();
  if (node != nullptr) {
    node->set_state(PANodeState::kClose);
  }
  return node;
}

// calculate known

double PinAccessor::getKnownCost(PABox& pa_box, PANode* start_node, PANode* end_node)
{
  if (start_node->getNeighborNode(RTUTIL.getOrientation(*start_node, *end_node)) != end_node) {
    RTLOG.error(Loc::current(), "The neighbor not exist!");
  }

  double cost = 0;
  cost += start_node->get_known_cost();
  cost += getNodeCost(pa_box, start_node, RTUTIL.getOrientation(*start_node, *end_node));
  cost += getNodeCost(pa_box, end_node, RTUTIL.getOrientation(*end_node, *start_node));
  cost += getKnownWireCost(pa_box, start_node, end_node);
  cost += getKnownViaCost(pa_box, start_node, end_node);
  cost += getKnownSelfCost(pa_box, start_node, end_node);
  return cost;
}

double PinAccessor::getNodeCost(PABox& pa_box, PANode* curr_node, Orientation orientation)
{
  double fixed_rect_unit = pa_box.get_pa_iter_param()->get_fixed_rect_unit();
  double routed_rect_unit = pa_box.get_pa_iter_param()->get_routed_rect_unit();
  double violation_unit = pa_box.get_pa_iter_param()->get_violation_unit();

  int32_t net_idx = pa_box.get_route_state().get_curr_route_task()->get_net_idx();

  double cost = 0;
  cost += curr_node->getFixedRectCost(net_idx, orientation, fixed_rect_unit);
  cost += curr_node->getRoutedRectCost(net_idx, orientation, routed_rect_unit);
  cost += curr_node->getViolationCost(orientation, violation_unit);
  return cost;
}

double PinAccessor::getKnownWireCost(PABox& pa_box, PANode* start_node, PANode* end_node)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  double prefer_wire_unit = pa_box.get_pa_iter_param()->get_prefer_wire_unit();
  double non_prefer_wire_unit = pa_box.get_pa_iter_param()->get_non_prefer_wire_unit();

  double wire_cost = 0;
  if (start_node->get_layer_idx() == end_node->get_layer_idx()) {
    wire_cost += RTUTIL.getManhattanDistance(start_node->get_planar_coord(), end_node->get_planar_coord());

    RoutingLayer& routing_layer = routing_layer_list[start_node->get_layer_idx()];
    if (routing_layer.get_prefer_direction() == RTUTIL.getDirection(*start_node, *end_node)) {
      wire_cost *= prefer_wire_unit;
    } else {
      wire_cost *= non_prefer_wire_unit;
    }
  }
  return wire_cost;
}

double PinAccessor::getKnownViaCost(PABox& pa_box, PANode* start_node, PANode* end_node)
{
  double via_unit = pa_box.get_pa_iter_param()->get_via_unit();
  double via_cost = (via_unit * std::abs(start_node->get_layer_idx() - end_node->get_layer_idx()));
  return via_cost;
}

double PinAccessor::getKnownSelfCost(PABox& pa_box, PANode* start_node, PANode* end_node)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  double routed_rect_unit = pa_box.get_pa_iter_param()->get_routed_rect_unit();

  bool nonprefer_and_segment_end = false;
  if (start_node->get_layer_idx() == end_node->get_layer_idx()) {
    RoutingLayer& routing_layer = routing_layer_list[start_node->get_layer_idx()];
    if (routing_layer.get_prefer_direction() != RTUTIL.getDirection(*start_node, *end_node)) {
      nonprefer_and_segment_end = end_node->get_is_target();
      if (!nonprefer_and_segment_end) {
        return 0;
      }
    }
  }
  RoutingLayer& routing_layer = routing_layer_list[start_node->get_layer_idx()];
  int32_t wire_width = routing_layer.get_min_width();
  int32_t target_wire_length = std::max(routing_layer.getPRLSpacing(wire_width), routing_layer.get_notch_spacing()) + wire_width;

  int32_t non_prefer_wire_length = 0;
  {
    PANode* curr_node = start_node;
    PANode* pre_node = curr_node->get_parent_node();
    while (pre_node != nullptr) {
      if (pre_node->get_layer_idx() != curr_node->get_layer_idx()) {
        break;
      }
      if (routing_layer.get_prefer_direction() == RTUTIL.getDirection(*pre_node, *curr_node)) {
        break;
      }
      non_prefer_wire_length += RTUTIL.getManhattanDistance(pre_node->get_planar_coord(), curr_node->get_planar_coord());
      curr_node = pre_node;
      pre_node = curr_node->get_parent_node();
    }
    if (nonprefer_and_segment_end) {
      non_prefer_wire_length += RTUTIL.getManhattanDistance(start_node->get_planar_coord(), end_node->get_planar_coord());
    }
  }
  double self_cost = 0;
  if (0 < non_prefer_wire_length && non_prefer_wire_length < target_wire_length) {
    self_cost += routed_rect_unit;
  }
  return self_cost;
}

ViaMasterIdx PinAccessor::getSelectedViaMasterIdx(PABox& pa_box, AccessPoint& access_point, const LayerCoord& via_coord)
{
  if (access_point.get_candidate_via_list().empty()) {
    return ViaMasterIdx();
  }
  std::vector<ViaMasterIdx> candidate_via_list;
  for (ViaMasterIdx& via_master_idx : access_point.get_candidate_via_list()) {
    if (!via_master_idx.isValid()) {
      RTLOG.error(Loc::current(), "The access point contains an invalid via master index!");
      continue;
    }
    if (via_master_idx.get_below_layer_idx() != via_coord.get_layer_idx()) {
      continue;
    }
    std::vector<std::vector<ViaMaster>>& layer_via_master_list = RTDM.getDatabase().get_layer_via_master_list();
    if (via_master_idx.get_below_layer_idx() < 0 || via_master_idx.get_below_layer_idx() >= static_cast<int32_t>(layer_via_master_list.size())
        || via_master_idx.get_via_idx() < 0
        || via_master_idx.get_via_idx() >= static_cast<int32_t>(layer_via_master_list[via_master_idx.get_below_layer_idx()].size())) {
      RTLOG.error(Loc::current(), "The access point contains an out-of-range via master index!");
      continue;
    }
    const ViaMaster& via_master = layer_via_master_list[via_master_idx.get_below_layer_idx()][via_master_idx.get_via_idx()];
    if (via_master.get_below_enclosure().get_layer_idx() != via_coord.get_layer_idx()
        || via_master.get_above_enclosure().get_layer_idx() != via_coord.get_layer_idx() + 1) {
      RTLOG.error(Loc::current(), "The access point via master does not match the AP transition layer!");
      continue;
    }
    if (!RTUTIL.exist(candidate_via_list, via_master_idx)) {
      candidate_via_list.push_back(via_master_idx);
    }
  }
  if (candidate_via_list.empty()) {
    return ViaMasterIdx();
  }
  if (candidate_via_list.size() == 1) {
    return candidate_via_list.front();
  }

  const size_t start_idx = static_cast<size_t>(pa_box.get_route_state().get_curr_route_task()->get_routed_times()) % candidate_via_list.size();
  ViaMasterIdx best_via_master_idx = candidate_via_list[start_idx];
  double best_cost = DBL_MAX;
  LayerCoord above_coord(via_coord.get_planar_coord(), via_coord.get_layer_idx() + 1);
  for (size_t i = 0; i < candidate_via_list.size(); i++) {
    ViaMasterIdx& via_master_idx = candidate_via_list[(start_idx + i) % candidate_via_list.size()];
    Segment<LayerCoord> via_segment(via_coord, above_coord, via_master_idx);
    double cost = getViaMasterCost(pa_box, pa_box.get_route_state().get_curr_route_task()->get_net_idx(), via_segment);
    if (cost < best_cost) {
      best_cost = cost;
      best_via_master_idx = via_master_idx;
    }
  }
  return best_via_master_idx;
}

double PinAccessor::getViaMasterCost(PABox& pa_box, int32_t net_idx, const Segment<LayerCoord>& via_segment)
{
  std::vector<NetShape> query_shape_list;
  RTDM.getNetDetailedShapeList(net_idx, via_segment, query_shape_list);
  std::erase_if(query_shape_list, [](const NetShape& shape) { return !shape.get_is_routing(); });
  std::vector<LayerRect> query_region_list(query_shape_list.begin(), query_shape_list.end());
  double cost = 0;
  const PAFixedGeometry& fixed_geometry = pa_box.get_fixed_geometry();
  const auto& fixed_shape_list = fixed_geometry.get_shape_list();
  // Accumulate in source index order to keep floating-point costs reproducible.
  for (size_t shape_idx : fixed_geometry.query(query_region_list)) {
    const PAFixedShape& shape = fixed_shape_list[shape_idx];
    if (!shape.is_routing || shape.net_idx == net_idx) {
      continue;
    }
    cost += getViaShapeCost(query_shape_list, shape.is_routing, shape.rect->get_layer_idx(), shape.rect->get_real_rect());
  }
  for (auto& [other_net_idx, pin_result_map] : pa_box.get_net_pin_env_result_map()) {
    if (other_net_idx == net_idx) {
      continue;
    }
    for (auto& [pin_idx, segment_set] : pin_result_map) {
      (void) pin_idx;
      for (Segment<LayerCoord>* segment : segment_set) {
        cost += getViaResultCost(query_shape_list, other_net_idx, *segment);
      }
    }
  }
  for (PATask& pa_task : pa_box.get_pa_task_list()) {
    int32_t other_net_idx = pa_task.get_net_idx();
    if (other_net_idx == net_idx) {
      continue;
    }
    for (Segment<LayerCoord>& segment : pa_box.get_curr_result().get_task_result_list()[pa_task.get_task_idx()].get_segment_list()) {
      cost += getViaResultCost(query_shape_list, other_net_idx, segment);
    }
  }
  for (auto& [other_net_idx, pin_patch_map] : pa_box.get_net_pin_env_patch_map()) {
    if (other_net_idx == net_idx) {
      continue;
    }
    for (auto& [pin_idx, patch_set] : pin_patch_map) {
      (void) pin_idx;
      for (EXTLayerRect* patch : patch_set) {
        cost += getViaShapeCost(query_shape_list, true, patch->get_layer_idx(), patch->get_real_rect());
      }
    }
  }
  for (PATask& pa_task : pa_box.get_pa_task_list()) {
    int32_t other_net_idx = pa_task.get_net_idx();
    if (other_net_idx == net_idx) {
      continue;
    }
    for (EXTLayerRect& patch : pa_box.get_curr_result().get_task_result_list()[pa_task.get_task_idx()].get_patch_list()) {
      cost += getViaShapeCost(query_shape_list, true, patch.get_layer_idx(), patch.get_real_rect());
    }
  }
  return cost;
}

double PinAccessor::getViaShapeCost(std::vector<NetShape>& query_shape_list, bool is_routing, int32_t layer_idx, const PlanarRect& rect)
{
  double cost = 0;
  for (NetShape& query_shape : query_shape_list) {
    if (query_shape.get_is_routing() == is_routing && query_shape.get_layer_idx() == layer_idx && RTUTIL.isOpenOverlap(query_shape.get_rect(), rect)) {
      cost += RTUTIL.getOverlap(query_shape.get_rect(), rect).getArea() + 1;
    }
  }
  return cost;
}

double PinAccessor::getViaResultCost(std::vector<NetShape>& query_shape_list, int32_t net_idx, Segment<LayerCoord>& segment)
{
  double cost = 0;
  for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, segment)) {
    cost += getViaShapeCost(query_shape_list, net_shape.get_is_routing(), net_shape.get_layer_idx(), net_shape.get_rect());
  }
  return cost;
}

// calculate estimate

double PinAccessor::getEstimateCostToEnd(PABox& pa_box, PANode* curr_node)
{
  double estimate_cost = DBL_MAX;
  for (PANode* target_node : pa_box.get_route_state().get_target_node_list()) {
    if (target_node->isClose()) {
      continue;
    }
    estimate_cost = std::min(estimate_cost, getEstimateCost(pa_box, curr_node, target_node));
  }
  return estimate_cost;
}

double PinAccessor::getEstimateCost(PABox& pa_box, PANode* start_node, PANode* end_node)
{
  double estimate_cost = 0;
  estimate_cost += getEstimateWireCost(pa_box, start_node, end_node);
  estimate_cost += getKnownViaCost(pa_box, start_node, end_node);
  return estimate_cost;
}

double PinAccessor::getEstimateWireCost(PABox& pa_box, PANode* start_node, PANode* end_node)
{
  double prefer_wire_unit = pa_box.get_pa_iter_param()->get_prefer_wire_unit();
  double non_prefer_wire_unit = pa_box.get_pa_iter_param()->get_non_prefer_wire_unit();

  double wire_cost = 0;
  wire_cost += RTUTIL.getManhattanDistance(start_node->get_planar_coord(), end_node->get_planar_coord());
  wire_cost *= std::min(prefer_wire_unit, non_prefer_wire_unit);
  return wire_cost;
}

void PinAccessor::initSinglePatchTask(PABox& pa_box, PATask* pa_task)
{
  // single task only checks relevant shapes
  pa_box.get_patch_state().set_curr_patch_task(pa_task);
  pa_box.get_patch_state().get_routing_patch_list().clear();
  std::vector<LayerRect> check_region_list;
  int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
  int32_t curr_net_idx = pa_task->get_net_idx();
  int32_t curr_task_idx = pa_task->get_task_idx();
  for (Segment<LayerCoord>& segment : pa_box.get_curr_result().get_task_result_list()[curr_task_idx].get_segment_list()) {
    for (NetShape& net_shape : RTDM.getNetDetailedShapeList(curr_net_idx, segment)) {
      if (net_shape.get_is_routing()) {
        check_region_list.emplace_back(RTUTIL.getEnlargedRect(net_shape.get_rect(), detection_distance), net_shape.get_layer_idx());
      }
    }
  }
  for (EXTLayerRect& patch : pa_box.get_curr_result().get_task_result_list()[curr_task_idx].get_patch_list()) {
    check_region_list.emplace_back(RTUTIL.getEnlargedRect(patch.get_real_rect(), detection_distance), patch.get_layer_idx());
  }
  pa_box.get_patch_state().set_patch_violation_list(getPatchViolationList(pa_box, {ViolationType::kMinimumArea}, check_region_list));
  pa_box.get_patch_state().get_tried_fix_violation_set().clear();
}

bool PinAccessor::searchViolation(PABox& pa_box, GTLPolyInt& patch_poly)
{
  for (Violation& violation : pa_box.get_patch_state().get_patch_violation_list()) {
    if (!isBoxMinAreaViolation(pa_box, violation)) {
      continue;
    }
    if (RTUTIL.exist(pa_box.get_patch_state().get_tried_fix_violation_set(), violation)) {
      continue;
    }
    int32_t net_idx = *violation.get_violation_net_set().begin();
    if (pa_box.get_patch_state().get_curr_patch_task()->get_net_idx() != net_idx) {
      continue;
    }
    patch_poly = getViolationOverlapPoly(pa_box, violation);
    if (patch_poly.size() == 0) {
      continue;
    }
    pa_box.get_patch_state().set_curr_patch_violation(violation);
    return true;
  }
  return false;
}

bool PinAccessor::isBoxMinAreaViolation(PABox& pa_box, const Violation& violation)
{
  // Geometry eligibility only; searchViolation separately selects the current task net.
  return violation.get_violation_type() == ViolationType::kMinimumArea
         && RTUTIL.isOpenOverlap(pa_box.get_box_rect().get_real_rect(), violation.get_violation_shape().get_real_rect());
}

GTLPolyInt PinAccessor::getViolationOverlapPoly(PABox& pa_box, Violation& violation)
{
  int32_t curr_net_idx = pa_box.get_patch_state().get_curr_patch_task()->get_net_idx();
  int32_t curr_pin_idx = pa_box.get_patch_state().get_curr_patch_task()->get_pa_pin()->get_pin_idx();
  int32_t curr_task_idx = pa_box.get_patch_state().get_curr_patch_task()->get_task_idx();
  EXTLayerRect& violation_shape = violation.get_violation_shape();
  PlanarRect violation_real_rect = violation_shape.get_real_rect();
  int32_t violation_layer_idx = violation_shape.get_layer_idx();

  GTLPolySetInt gtl_poly_set;
  {
    const PAFixedGeometry& fixed_geometry = pa_box.get_fixed_geometry();
    for (size_t shape_idx : fixed_geometry.query({violation_shape.getRealLayerRect()})) {
      const PAFixedShape& shape = fixed_geometry.get_shape_list()[shape_idx];
      if (shape.is_routing && shape.net_idx == curr_net_idx) {
        gtl_poly_set += RTUTIL.convertToGTLRectInt(shape.rect->get_real_rect());
      }
    }
    const auto& env_result_map = pa_box.get_net_pin_env_result_map();
    auto result_net_iter = env_result_map.find(curr_net_idx);
    if (result_net_iter != env_result_map.end()) {
      auto pin_iter = result_net_iter->second.find(curr_pin_idx);
      if (pin_iter != result_net_iter->second.end()) {
        for (Segment<LayerCoord>* segment : pin_iter->second) {
          for (NetShape& net_shape : RTDM.getNetDetailedShapeList(curr_net_idx, *segment)) {
            if (net_shape.get_is_routing() && violation_layer_idx == net_shape.get_layer_idx()
                && RTUTIL.isClosedOverlap(violation_real_rect, net_shape.get_rect())) {
              gtl_poly_set += RTUTIL.convertToGTLRectInt(net_shape.get_rect());
            }
          }
        }
      }
    }
    for (Segment<LayerCoord>& segment : pa_box.get_curr_result().get_task_result_list()[curr_task_idx].get_segment_list()) {
      for (NetShape& net_shape : RTDM.getNetDetailedShapeList(curr_net_idx, segment)) {
        if (!net_shape.get_is_routing()) {
          continue;
        }
        if (violation_layer_idx == net_shape.get_layer_idx() && RTUTIL.isClosedOverlap(violation_real_rect, net_shape.get_rect())) {
          gtl_poly_set += RTUTIL.convertToGTLRectInt(net_shape.get_rect());
        }
      }
    }
    const auto& env_patch_map = pa_box.get_net_pin_env_patch_map();
    auto patch_net_iter = env_patch_map.find(curr_net_idx);
    if (patch_net_iter != env_patch_map.end()) {
      auto pin_iter = patch_net_iter->second.find(curr_pin_idx);
      if (pin_iter != patch_net_iter->second.end()) {
        for (EXTLayerRect* patch : pin_iter->second) {
          if (violation_layer_idx == patch->get_layer_idx() && RTUTIL.isClosedOverlap(violation_real_rect, patch->get_real_rect())) {
            gtl_poly_set += RTUTIL.convertToGTLRectInt(patch->get_real_rect());
          }
        }
      }
    }
  }
  std::vector<GTLPolyInt> gtl_poly_list;
  gtl_poly_set.get_polygons(gtl_poly_list);
  if (gtl_poly_list.empty()) {
    return {};
  }
  GTLPolyInt best_gtl_poly = gtl_poly_list.front();
  {
    int32_t max_overlap_area = INT32_MIN;
    for (GTLPolyInt& gtl_poly : gtl_poly_list) {
      int32_t overlap_area = static_cast<int32_t>(gtl::area(gtl_poly & RTUTIL.convertToGTLRectInt(violation_real_rect)));
      if (max_overlap_area < overlap_area) {
        max_overlap_area = overlap_area;
        best_gtl_poly = gtl_poly;
      }
    }
  }
  return best_gtl_poly;
}

void PinAccessor::patchSingleViolation(PABox& pa_box, const GTLPolyInt& patch_poly)
{
  std::vector<PAPatch> candidate_patch_list = getCandidatePatchList(pa_box, patch_poly);
  PAPatchSelection selection = selectPatch(pa_box, patch_poly, candidate_patch_list);
  if (selection.type != PAPatchSelectionType::kNone) {
    pa_box.get_patch_state().get_routing_patch_list().push_back(candidate_patch_list[selection.candidate_idx].get_patch());
  }
  pa_box.get_patch_state().get_tried_fix_violation_set().insert(pa_box.get_patch_state().get_curr_patch_violation());
}

PAPatchSelection PinAccessor::selectPatch(PABox& pa_box, const GTLPolyInt& patch_poly, std::vector<PAPatch>& candidate_patch_list)
{
  int32_t layer_idx = pa_box.get_patch_state().get_curr_patch_violation().get_violation_shape().get_layer_idx();
  RoutingLayer& routing_layer = RTDM.getDatabase().get_routing_layer_list()[layer_idx];
  if (routing_layer.get_min_area() <= static_cast<int64_t>(gtl::area(patch_poly))) {
    return {};
  }
  std::optional<DETask> de_task;
  std::vector<Violation> origin_patch_violation_list;
  for (bool is_compact : {false, true}) {
    size_t patch_begin_idx = 0;
    if (is_compact) {
      patch_begin_idx = candidate_patch_list.size();
      std::vector<PAPatch> compact_patch_list = getCompactPatchList(pa_box, patch_poly, candidate_patch_list);
      candidate_patch_list.insert(candidate_patch_list.end(), compact_patch_list.begin(), compact_patch_list.end());
    }
    if (patch_begin_idx == candidate_patch_list.size()) {
      continue;
    }
    if (!de_task) {
      LayerRect violation_rect = pa_box.get_patch_state().get_curr_patch_violation().get_violation_shape().getRealLayerRect();
      int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
      LayerRect check_region(RTUTIL.getEnlargedRect(violation_rect.get_rect(), detection_distance), layer_idx);
      de_task = buildPatchDETask(pa_box, {}, {check_region});
      origin_patch_violation_list = RTDE.getViolationList(*de_task);
    }
    int32_t curr_net_idx = pa_box.get_patch_state().get_curr_patch_task()->get_net_idx();
    std::vector<EXTLayerRect*>& check_patch_list = de_task->get_net_patch_map()[curr_net_idx];
    for (size_t patch_idx = patch_begin_idx; patch_idx < candidate_patch_list.size(); patch_idx++) {
      EXTLayerRect& patch = candidate_patch_list[patch_idx].get_patch();
      bool check_patch = overlapCheckRegion(patch.get_layer_idx(), patch.get_real_rect(), de_task->get_check_region_list());
      if (check_patch) {
        check_patch_list.push_back(&patch);
      }
      std::vector<Violation> curr_patch_violation_list = RTDE.getViolationList(*de_task);
      if (check_patch) {
        check_patch_list.pop_back();
      }
      if (isPatchImprovement(pa_box, origin_patch_violation_list, curr_patch_violation_list)) {
        return {PAPatchSelectionType::kImproved, static_cast<int32_t>(patch_idx)};
      }
    }
  }
  if (candidate_patch_list.empty()) {
    RTLOG.error(Loc::current(), "No ordinary or compact patch candidate for net ", pa_box.get_patch_state().get_curr_patch_task()->get_net_idx(), " on layer ",
                layer_idx, "!");
  }
  // Keep the violation for rerouting when no candidate passes the DRC improvement check.
  return {};
}

std::vector<PAPatch> PinAccessor::getCandidatePatchList(PABox& pa_box, const GTLPolyInt& patch_poly)
{
  int32_t manufacture_grid = RTDM.getDatabase().get_manufacture_grid();
  Die& die = RTDM.getDatabase().get_die();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  int32_t max_candidate_patch_num = pa_box.get_pa_iter_param()->get_max_candidate_patch_num();
  if (max_candidate_patch_num <= 0) {
    RTLOG.error(Loc::current(), "The max_candidate_patch_num must be positive!");
  }

  Violation& curr_patch_violation = pa_box.get_patch_state().get_curr_patch_violation();
  int32_t violation_layer_idx = curr_patch_violation.get_violation_shape().get_layer_idx();

  RoutingLayer& routing_layer = routing_layer_list[violation_layer_idx];
  int32_t min_area = routing_layer.get_min_area();
  int32_t wire_width = routing_layer.get_min_width();

  if (manufacture_grid <= 0 || wire_width <= 0) {
    RTLOG.error(Loc::current(), "Invalid patch manufacture grid or wire width!");
  }
  if (min_area <= static_cast<int64_t>(gtl::area(patch_poly))) {
    return {};
  }
  std::vector<GTLRectInt> h_gtl_rect_list;
  std::vector<GTLRectInt> v_gtl_rect_list;
  gtl::get_rectangles(h_gtl_rect_list, patch_poly, gtl::HORIZONTAL);
  gtl::get_rectangles(v_gtl_rect_list, patch_poly, gtl::VERTICAL);
  PlanarRect h_cutting_rect = PatchGeometry::getCuttingRect(h_gtl_rect_list, Direction::kHorizontal);
  PlanarRect v_cutting_rect = PatchGeometry::getCuttingRect(v_gtl_rect_list, Direction::kVertical);
  std::vector<PAPatch> pa_patch_list;
  std::set<PlanarRect, CmpPlanarRectByXASC> patch_rect_set;
  {
    auto h_wire_length = static_cast<int32_t>(std::ceil((min_area - v_cutting_rect.getArea()) / wire_width) + v_cutting_rect.getXSpan());
    while (h_wire_length % manufacture_grid != 0) {
      h_wire_length++;
    }
    auto v_wire_length = static_cast<int32_t>(std::ceil((min_area - h_cutting_rect.getArea()) / wire_width) + h_cutting_rect.getYSpan());
    while (v_wire_length % manufacture_grid != 0) {
      v_wire_length++;
    }
    int32_t h_start_x = v_cutting_rect.get_ur_x() - h_wire_length;
    int32_t v_start_y = h_cutting_rect.get_ur_y() - v_wire_length;
    int32_t h_position_num = ((v_cutting_rect.get_ll_x() - h_start_x) / manufacture_grid) + 1;
    int32_t v_position_num = ((h_cutting_rect.get_ll_y() - v_start_y) / manufacture_grid) + 1;

    int32_t initial_sample_step = 1;
    int32_t patch_position_num = 3 * (h_position_num + v_position_num);
    int32_t initial_patch_num = std::max(1, 4 * max_candidate_patch_num);
    while ((patch_position_num + initial_sample_step - 1) / initial_sample_step > initial_patch_num) {
      initial_sample_step *= 2;
    }
    pa_patch_list.reserve(initial_patch_num + 6);

    int32_t zero_cost_patch_num = 0;
    for (int32_t sample_step = initial_sample_step; sample_step >= 1; sample_step /= 2) {
      bool is_initial_sample = (sample_step == initial_sample_step);
      size_t patch_begin_idx = pa_patch_list.size();
      std::vector<int32_t> h_x_list = PatchGeometry::getSampleCoordList(h_start_x, v_cutting_rect.get_ll_x(), manufacture_grid, sample_step, is_initial_sample);
      for (int32_t patch_y : {h_cutting_rect.get_ll_y(), v_cutting_rect.get_ll_y(), v_cutting_rect.get_ur_y() - wire_width}) {
        for (int32_t patch_x : h_x_list) {
          PlanarRect h_real_rect = RTUTIL.getEnlargedRect(PlanarCoord(patch_x, patch_y), 0, 0, h_wire_length, wire_width);
          if (RTUTIL.isInside(die.get_real_rect(), h_real_rect) && patch_rect_set.insert(h_real_rect).second) {
            pa_patch_list.emplace_back(h_real_rect, violation_layer_idx);
          }
        }
      }
      std::vector<int32_t> v_y_list = PatchGeometry::getSampleCoordList(v_start_y, h_cutting_rect.get_ll_y(), manufacture_grid, sample_step, is_initial_sample);
      for (int32_t patch_x : {v_cutting_rect.get_ll_x(), h_cutting_rect.get_ll_x(), h_cutting_rect.get_ur_x() - wire_width}) {
        for (int32_t patch_y : v_y_list) {
          PlanarRect v_real_rect = RTUTIL.getEnlargedRect(PlanarCoord(patch_x, patch_y), 0, 0, wire_width, v_wire_length);
          if (RTUTIL.isInside(die.get_real_rect(), v_real_rect) && patch_rect_set.insert(v_real_rect).second) {
            pa_patch_list.emplace_back(v_real_rect, violation_layer_idx);
          }
        }
      }
      for (size_t patch_idx = patch_begin_idx; patch_idx < pa_patch_list.size(); patch_idx++) {
        PAPatch& pa_patch = pa_patch_list[patch_idx];
        updatePatchCost(pa_box, pa_patch, h_gtl_rect_list);
        if (pa_patch.getTotalCost() == 0) {
          zero_cost_patch_num++;
        }
      }
      if (zero_cost_patch_num >= max_candidate_patch_num || sample_step == 1) {
        break;
      }
    }
  }
  return selectCandidatePatchList(pa_box, pa_patch_list);
}

std::vector<PAPatch> PinAccessor::getCompactPatchList(PABox& pa_box, const GTLPolyInt& patch_poly, const std::vector<PAPatch>& candidate_patch_list)
{
  int32_t manufacture_grid = RTDM.getDatabase().get_manufacture_grid();
  PlanarRect& die_rect = RTDM.getDatabase().get_die().get_real_rect();
  int32_t layer_idx = pa_box.get_patch_state().get_curr_patch_violation().get_violation_shape().get_layer_idx();
  RoutingLayer& routing_layer = RTDM.getDatabase().get_routing_layer_list()[layer_idx];
  int32_t min_area = routing_layer.get_min_area();
  int32_t wire_width = routing_layer.get_min_width();
  int32_t max_candidate_patch_num = pa_box.get_pa_iter_param()->get_max_candidate_patch_num();
  if (manufacture_grid <= 0 || wire_width <= 0 || max_candidate_patch_num <= 0) {
    RTLOG.error(Loc::current(), "Invalid compact patch grid, wire width or candidate limit!");
  }
  if (min_area <= static_cast<int64_t>(gtl::area(patch_poly))) {
    return {};
  }
  std::vector<GTLRectInt> h_gtl_rect_list;
  std::vector<GTLRectInt> v_gtl_rect_list;
  gtl::get_rectangles(h_gtl_rect_list, patch_poly, gtl::HORIZONTAL);
  gtl::get_rectangles(v_gtl_rect_list, patch_poly, gtl::VERTICAL);
  PlanarRect h_cutting_rect = PatchGeometry::getCuttingRect(h_gtl_rect_list, Direction::kHorizontal);
  PlanarRect v_cutting_rect = PatchGeometry::getCuttingRect(v_gtl_rect_list, Direction::kVertical);
  int32_t compact_span = 2 * wire_width;
  int32_t h_start_x = h_cutting_rect.get_ll_x() - compact_span + manufacture_grid;
  int32_t h_end_x = h_cutting_rect.get_ur_x() - manufacture_grid;
  int32_t v_start_y = v_cutting_rect.get_ll_y() - compact_span + manufacture_grid;
  int32_t v_end_y = v_cutting_rect.get_ur_y() - manufacture_grid;
  int32_t h_position_num = std::max(0, (h_end_x - h_start_x) / manufacture_grid + 1);
  int32_t v_position_num = std::max(0, (v_end_y - v_start_y) / manufacture_grid + 1);
  int32_t patch_position_num = 2 * (h_position_num + v_position_num);
  int32_t initial_patch_num = 4 * max_candidate_patch_num;
  int32_t initial_sample_step = 1;
  while ((patch_position_num + initial_sample_step - 1) / initial_sample_step > initial_patch_num) {
    initial_sample_step *= 2;
  }
  std::vector<PAPatch> pa_patch_list;
  std::set<PlanarRect, CmpPlanarRectByXASC> patch_rect_set;
  for (const PAPatch& pa_patch : candidate_patch_list) {
    patch_rect_set.insert(pa_patch.get_patch().get_real_rect());
  }
  int32_t zero_cost_patch_num = 0;
  for (int32_t sample_step = initial_sample_step; sample_step >= 1; sample_step /= 2) {
    bool is_initial_sample = sample_step == initial_sample_step;
    size_t patch_begin_idx = pa_patch_list.size();
    for (int32_t patch_x : PatchGeometry::getSampleCoordList(h_start_x, h_end_x, manufacture_grid, sample_step, is_initial_sample)) {
      PlanarRect north_rect(patch_x, h_cutting_rect.get_ur_y() - wire_width, patch_x + compact_span, h_cutting_rect.get_ur_y());
      if (PatchGeometry::enlargeToMinArea(patch_poly, min_area, manufacture_grid, die_rect, Orientation::kNorth, north_rect)
          && patch_rect_set.insert(north_rect).second) {
        pa_patch_list.emplace_back(north_rect, layer_idx);
      }
      PlanarRect south_rect(patch_x, h_cutting_rect.get_ll_y(), patch_x + compact_span, h_cutting_rect.get_ll_y() + wire_width);
      if (PatchGeometry::enlargeToMinArea(patch_poly, min_area, manufacture_grid, die_rect, Orientation::kSouth, south_rect)
          && patch_rect_set.insert(south_rect).second) {
        pa_patch_list.emplace_back(south_rect, layer_idx);
      }
    }
    for (int32_t patch_y : PatchGeometry::getSampleCoordList(v_start_y, v_end_y, manufacture_grid, sample_step, is_initial_sample)) {
      PlanarRect east_rect(v_cutting_rect.get_ur_x() - wire_width, patch_y, v_cutting_rect.get_ur_x(), patch_y + compact_span);
      if (PatchGeometry::enlargeToMinArea(patch_poly, min_area, manufacture_grid, die_rect, Orientation::kEast, east_rect)
          && patch_rect_set.insert(east_rect).second) {
        pa_patch_list.emplace_back(east_rect, layer_idx);
      }
      PlanarRect west_rect(v_cutting_rect.get_ll_x(), patch_y, v_cutting_rect.get_ll_x() + wire_width, patch_y + compact_span);
      if (PatchGeometry::enlargeToMinArea(patch_poly, min_area, manufacture_grid, die_rect, Orientation::kWest, west_rect)
          && patch_rect_set.insert(west_rect).second) {
        pa_patch_list.emplace_back(west_rect, layer_idx);
      }
    }
    for (size_t patch_idx = patch_begin_idx; patch_idx < pa_patch_list.size(); patch_idx++) {
      PAPatch& pa_patch = pa_patch_list[patch_idx];
      updatePatchCost(pa_box, pa_patch, h_gtl_rect_list);
      if (pa_patch.getTotalCost() == 0) {
        zero_cost_patch_num++;
      }
    }
    if (zero_cost_patch_num >= max_candidate_patch_num || sample_step == 1) {
      break;
    }
  }
  return selectCandidatePatchList(pa_box, pa_patch_list);
}

void PinAccessor::updatePatchCost(PABox& pa_box, PAPatch& pa_patch, const std::vector<GTLRectInt>& poly_rect_list)
{
  int32_t curr_net_idx = pa_box.get_patch_state().get_curr_patch_task()->get_net_idx();
  EXTLayerRect& patch = pa_patch.get_patch();
  PlanarRect& patch_rect = patch.get_real_rect();
  Direction layer_direction = RTDM.getDatabase().get_routing_layer_list()[patch.get_layer_idx()].get_prefer_direction();
  patch.set_grid_rect(RTUTIL.getClosedGCellGridRect(patch_rect, RTDM.getDatabase().get_gcell_axis()));
  pa_patch.set_fixed_rect_cost(getFixedRectCost(pa_box, curr_net_idx, patch));
  pa_patch.set_routed_rect_cost(getRoutedRectCost(pa_box, curr_net_idx, patch));
  pa_patch.set_direction(patch_rect.getRectDirection(layer_direction));
  int64_t overlap_area = 0;
  for (const GTLRectInt& gtl_rect : poly_rect_list) {
    int32_t x_span = std::min(gtl::xh(gtl_rect), patch_rect.get_ur_x()) - std::max(gtl::xl(gtl_rect), patch_rect.get_ll_x());
    int32_t y_span = std::min(gtl::yh(gtl_rect), patch_rect.get_ur_y()) - std::max(gtl::yl(gtl_rect), patch_rect.get_ll_y());
    if (x_span > 0 && y_span > 0) {
      overlap_area += static_cast<int64_t>(x_span) * y_span;
    }
  }
  pa_patch.set_overlap_area(static_cast<int32_t>(overlap_area));
}

std::vector<PAPatch> PinAccessor::selectCandidatePatchList(PABox& pa_box, std::vector<PAPatch>& pa_patch_list)
{
  if (pa_patch_list.empty()) {
    return {};
  }
  int32_t layer_idx = pa_box.get_patch_state().get_curr_patch_violation().get_violation_shape().get_layer_idx();
  Direction layer_direction = RTDM.getDatabase().get_routing_layer_list()[layer_idx].get_prefer_direction();
  int32_t max_candidate_patch_num = pa_box.get_pa_iter_param()->get_max_candidate_patch_num();
  std::vector<PAPatch> zero_cost_patch_list;
  zero_cost_patch_list.reserve(pa_patch_list.size());
  for (PAPatch& pa_patch : pa_patch_list) {
    if (pa_patch.getTotalCost() == 0) {
      zero_cost_patch_list.push_back(pa_patch);
    }
  }
  auto cmp_pa_patch = [&layer_direction](const PAPatch& first_patch, const PAPatch& second_patch) {
    return CmpPAPatch()(first_patch, second_patch, layer_direction);
  };
  if (zero_cost_patch_list.empty()) {
    return {*std::ranges::min_element(pa_patch_list, cmp_pa_patch)};
  }
  std::ranges::sort(zero_cost_patch_list, cmp_pa_patch);
  int32_t patch_size = static_cast<int32_t>(zero_cost_patch_list.size());
  if (patch_size <= max_candidate_patch_num) {
    return zero_cost_patch_list;
  }
  if (max_candidate_patch_num == 1) {
    return {zero_cost_patch_list.front()};
  }
  std::vector<PAPatch> candidate_patch_list;
  candidate_patch_list.reserve(max_candidate_patch_num);
  for (int32_t sample_idx = 0; sample_idx < max_candidate_patch_num; sample_idx++) {
    int32_t candidate_idx = static_cast<int32_t>(static_cast<int64_t>(sample_idx) * (patch_size - 1) / (max_candidate_patch_num - 1));
    candidate_patch_list.push_back(zero_cost_patch_list[candidate_idx]);
  }
  return candidate_patch_list;
}

bool PinAccessor::isPatchImprovement(PABox& pa_box, const std::vector<Violation>& origin_patch_violation_list,
                                     const std::vector<Violation>& curr_patch_violation_list)
{
  struct ViolationCount
  {
    int32_t origin_num = 0;
    int32_t curr_num = 0;
  };
  ViolationCount min_area_count;
  std::map<ViolationType, ViolationCount> env_type_count_map;
  std::map<ViolationType, ViolationCount> inter_net_type_count_map;
  for (const Violation& origin_violation : origin_patch_violation_list) {
    if (isBoxMinAreaViolation(pa_box, origin_violation)) {
      min_area_count.origin_num++;
    } else {
      env_type_count_map[origin_violation.get_violation_type()].origin_num++;
    }
    if (origin_violation.get_violation_net_set().size() > 1) {
      inter_net_type_count_map[origin_violation.get_violation_type()].origin_num++;
    }
  }
  for (const Violation& curr_violation : curr_patch_violation_list) {
    if (isBoxMinAreaViolation(pa_box, curr_violation)) {
      min_area_count.curr_num++;
    } else {
      env_type_count_map[curr_violation.get_violation_type()].curr_num++;
    }
    if (curr_violation.get_violation_net_set().size() > 1) {
      inter_net_type_count_map[curr_violation.get_violation_type()].curr_num++;
    }
  }
  for (const auto& [violation_type, count] : env_type_count_map) {
    if (count.curr_num > count.origin_num) {
      return false;
    }
  }
  // With no eligible minimum-area violations on either side, only non-regression is required.
  if ((min_area_count.origin_num > 0 || min_area_count.curr_num > 0) && min_area_count.curr_num >= min_area_count.origin_num) {
    return false;
  }
  for (const auto& [violation_type, count] : inter_net_type_count_map) {
    if (count.curr_num > count.origin_num) {
      return false;
    }
  }
  return true;
}

void PinAccessor::resetSingleViolation(PABox& pa_box)
{
  pa_box.get_patch_state().set_curr_patch_violation(Violation());
}

void PinAccessor::updateTaskPatch(PABox& pa_box)
{
  int32_t curr_net_idx = pa_box.get_patch_state().get_curr_patch_task()->get_net_idx();
  int32_t curr_task_idx = pa_box.get_patch_state().get_curr_patch_task()->get_task_idx();
  std::vector<EXTLayerRect>& routing_patch_list = pa_box.get_curr_result().get_task_result_list()[curr_task_idx].get_patch_list();
  routing_patch_list = pa_box.get_patch_state().get_routing_patch_list();
  // 新结果添加到graph
  for (EXTLayerRect& routing_patch : routing_patch_list) {
    updateRoutedRectToEnvironment(pa_box, ChangeType::kAdd, curr_net_idx, routing_patch, true);
  }
}

void PinAccessor::updateRouteViolationList(PABox& pa_box)
{
  std::vector<Violation>& violation_list = pa_box.get_curr_result().get_route_violation_list();
  violation_list.clear();
  std::set<Violation, CmpViolation> violation_set;
  for (Violation new_violation : getRouteViolationList(pa_box)) {
    if (RTUTIL.isClosedOverlap(pa_box.get_box_rect().get_real_rect(),
                               RTUTIL.getEnlargedRect(new_violation.get_violation_shape().get_real_rect(), RTDM.getOnlyPitch()))
        && violation_set.insert(new_violation).second) {
      violation_list.push_back(std::move(new_violation));
    }
  }
  for (Violation& violation : violation_list) {
    addRouteViolationToGraph(pa_box, violation);
  }
}

bool PinAccessor::isAPViaSegment(const Segment<LayerCoord>& segment, const LayerCoord& access_coord)
{
  bool touch_access_point = (segment.get_first() == access_coord || segment.get_second() == access_coord);
  bool via_segment = (segment.get_first().get_planar_coord() == segment.get_second().get_planar_coord()
                      && std::abs(segment.get_first().get_layer_idx() - segment.get_second().get_layer_idx()) == 1);
  return touch_access_point && via_segment;
}

int32_t PinAccessor::getViolationWeight(ViolationType violation_type)
{
  if (violation_type == ViolationType::kCutEOLSpacing) {
    return 10;
  }
  return 1;
}

int32_t PinAccessor::getViolationScore(const std::vector<Violation>& violation_list)
{
  int32_t violation_score = 0;
  for (const Violation& violation : violation_list) {
    violation_score += getViolationWeight(violation.get_violation_type());
  }
  return violation_score;
}

LayerCoord PinAccessor::getAccessCoord(PATask* pa_task)
{
  if (pa_task == nullptr || pa_task->get_selected_access_point() == nullptr) {
    RTLOG.error(Loc::current(), "The PA task has no selected access point!");
    return LayerCoord();
  }
  return pa_task->get_selected_access_point()->getRealLayerCoord();
}

void PinAccessor::updateAccessPoint(PABox& pa_box)
{
  for (int32_t task_idx : pa_box.get_task_order_list()) {
    PATask* pa_task = &pa_box.get_pa_task_list()[task_idx];
    AccessPoint* selected_access_point = pa_task->get_selected_access_point();
    if (selected_access_point == nullptr) {
      RTLOG.error(Loc::current(), "The PA task has no selected access point when updating the result!");
      continue;
    }
    LayerCoord access_coord = selected_access_point->getRealLayerCoord();
    AccessPoint access_point(pa_task->get_pa_pin()->get_pin_idx(), access_coord);
    access_point.set_init_cost(selected_access_point->get_init_cost());
    if (selected_access_point->get_candidate_via_list().size() == 1) {
      access_point.set_candidate_via_list(selected_access_point->get_candidate_via_list());
    }

    PATaskResult& task_result = pa_box.get_curr_result().get_task_result_list()[task_idx];
    for (const Segment<LayerCoord>& segment : task_result.get_segment_list()) {
      if (isAPViaSegment(segment, access_coord) && segment.hasValidViaMaster()) {
        access_point.set_candidate_via_list({segment.get_via_master_idx()});
        break;
      }
    }
    task_result.set_access_point(access_point);
  }
}

void PinAccessor::updateBestResult(PABox& pa_box)
{
  PABoxResult& curr_result = pa_box.get_curr_result();
  PABoxResult& best_result = pa_box.get_best_result();
  if (best_result.get_valid() && getViolationScore(best_result.get_route_violation_list()) < getViolationScore(curr_result.get_route_violation_list())) {
    return;
  }
  best_result = curr_result;
  best_result.set_valid(true);
}

void PinAccessor::updateTaskSchedule(PABox& pa_box, std::vector<int32_t>& routing_task_list, int32_t routing_rounds)
{
  int32_t max_routed_times = pa_box.get_pa_iter_param()->get_max_routed_times();

  std::vector<bool> visited_task_list(pa_box.get_pa_task_list().size(), false);
  std::vector<int32_t> new_routing_task_list;
  for (Violation& violation : pa_box.get_curr_result().get_route_violation_list()) {
    EXTLayerRect& violation_shape = violation.get_violation_shape();
    PlanarRect enlarged_rect = RTUTIL.getEnlargedRect(violation_shape.get_real_rect(), RTDM.getOnlyPitch());
    if (!RTUTIL.isClosedOverlap(pa_box.get_box_rect().get_real_rect(), enlarged_rect)) {
      continue;
    }
    for (int32_t task_idx : pa_box.get_task_order_list()) {
      PATask* pa_task = &pa_box.get_pa_task_list()[task_idx];
      if (visited_task_list[task_idx] || pa_task->get_routed_times() >= max_routed_times
          || !RTUTIL.exist(violation.get_violation_net_set(), pa_task->get_net_idx())) {
        continue;
      }
      bool result_overlap = false;
      for (Segment<LayerCoord>& segment : pa_box.get_curr_result().get_task_result_list()[pa_task->get_task_idx()].get_segment_list()) {
        for (NetShape& net_shape : RTDM.getNetDetailedShapeList(pa_task->get_net_idx(), segment)) {
          if (violation_shape.get_layer_idx() == net_shape.get_layer_idx() && RTUTIL.isClosedOverlap(enlarged_rect, net_shape.get_rect())) {
            result_overlap = true;
            break;
          }
        }
        if (result_overlap) {
          break;
        }
      }
      bool patch_overlap = false;
      for (EXTLayerRect& patch : pa_box.get_curr_result().get_task_result_list()[pa_task->get_task_idx()].get_patch_list()) {
        if (violation_shape.get_layer_idx() == patch.get_layer_idx() && RTUTIL.isClosedOverlap(enlarged_rect, patch.get_real_rect())) {
          patch_overlap = true;
          break;
        }
      }
      if (!result_overlap && !patch_overlap) {
        continue;
      }
      visited_task_list[task_idx] = true;
      new_routing_task_list.push_back(task_idx);
    }
  }
  routing_task_list = new_routing_task_list;

  std::vector<int32_t> new_task_order_list;
  for (int32_t task_idx : pa_box.get_task_order_list()) {
    if (!visited_task_list[task_idx]) {
      new_task_order_list.push_back(task_idx);
    }
  }
  new_task_order_list.insert(new_task_order_list.end(), routing_task_list.begin(), routing_task_list.end());
  if (routing_rounds % 2 == 1) {
    std::reverse(new_task_order_list.begin(), new_task_order_list.end());
  }
  pa_box.get_task_order_list() = std::move(new_task_order_list);
}

void PinAccessor::selectBestResult(PABox& pa_box)
{
  if (!pa_box.get_best_result().get_valid()) {
    RTLOG.error(Loc::current(), "The PA box has no best result!");
  }
  pa_box.get_curr_result() = std::move(pa_box.get_best_result());
  pa_box.get_best_result().set_valid(false);
}

void PinAccessor::uploadPABoxResult(PABox& pa_box)
{
  for (int32_t task_idx : pa_box.get_task_order_list()) {
    PATask* pa_task = &pa_box.get_pa_task_list()[task_idx];
    int32_t net_idx = pa_task->get_net_idx();
    int32_t pin_idx = pa_task->get_pa_pin()->get_pin_idx();
    PATaskResult& task_result = pa_box.get_curr_result().get_task_result_list()[task_idx];
    pa_box.get_net_pin_own_result_map()[net_idx][pin_idx] = std::move(task_result.get_segment_list());
    pa_box.get_net_pin_own_patch_map()[net_idx][pin_idx] = std::move(task_result.get_patch_list());
    pa_task->get_pa_pin()->set_access_point(task_result.get_access_point());
  }
  pa_box.get_route_violation_list() = std::move(pa_box.get_curr_result().get_route_violation_list());
}

void PinAccessor::freePABox(PABox& pa_box)
{
  pa_box.get_route_state().release();
  std::vector<PATask>().swap(pa_box.get_pa_task_list());
  std::vector<int32_t>().swap(pa_box.get_task_order_list());

  pa_box.get_fixed_geometry() = PAFixedGeometry();
  pa_box.get_net_access_point_map().clear();
  pa_box.get_net_pin_env_result_map().clear();
  pa_box.get_net_pin_env_patch_map().clear();
  std::vector<ScaleGrid>().swap(pa_box.get_box_track_axis().get_x_grid_list());
  std::vector<ScaleGrid>().swap(pa_box.get_box_track_axis().get_y_grid_list());
  pa_box.get_layer_node_map().clear();
  pa_box.get_layer_shadow_map().clear();
  pa_box.get_layer_axis_map().clear();
  pa_box.get_curr_result() = PABoxResult();
  pa_box.get_best_result() = PABoxResult();
  pa_box.get_patch_state().release();
}

void PinAccessor::updatePAModel(PAModel& pa_model)
{
  GridMap<PABox>& pa_box_map = pa_model.get_pa_box_map();
  for (int32_t x = 0; x < pa_box_map.get_x_size(); x++) {
    for (int32_t y = 0; y < pa_box_map.get_y_size(); y++) {
      PABox& pa_box = pa_box_map[x][y];
      for (auto& [net_idx, pin_access_result_map] : pa_box.get_net_pin_own_result_map()) {
        for (auto& [pin_idx, segment_list] : pin_access_result_map) {
          auto& result = pa_model.get_net_pin_access_results()[net_idx][pin_idx];
          PAPin& pa_pin = pa_model.get_pa_net_list()[net_idx].get_pa_pin_list()[pin_idx];
          if (!result.empty() || pa_pin.has_empty_access_result()) {
            RTLOG.error(Loc::current(), "The PA result has multiple owner boxes! net_idx: ", net_idx, " pin_idx: ", pin_idx);
          }
          pa_pin.set_has_empty_access_result(segment_list.empty());
          result = std::move(segment_list);
        }
      }
      for (auto& [net_idx, pin_access_patch_map] : pa_box.get_net_pin_own_patch_map()) {
        for (auto& [pin_idx, patch_list] : pin_access_patch_map) {
          if (RTUTIL.exist(pa_model.get_net_pin_access_patch_map()[net_idx], pin_idx)) {
            RTLOG.error(Loc::current(), "The PA patch has multiple owner boxes! net_idx: ", net_idx, " pin_idx: ", pin_idx);
          }
          pa_model.get_net_pin_access_patch_map()[net_idx][pin_idx] = std::move(patch_list);
        }
      }
      pa_box.get_net_pin_own_result_map().clear();
      pa_box.get_net_pin_own_patch_map().clear();
    }
  }
}

int32_t PinAccessor::getRouteViolationNum(PAModel& pa_model)
{
  return static_cast<int32_t>(pa_model.get_route_violation_list().size());
}

void PinAccessor::updateViolation(PAModel& pa_model)
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  GridMap<PABox>& pa_box_map = pa_model.get_pa_box_map();
  GridMap<bool> dirty_box_map(pa_box_map.get_x_size(), pa_box_map.get_y_size(), false);
  int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
  size_t routed_box_num = 0;
  for (int32_t x = 0; x < pa_box_map.get_x_size(); x++) {
    for (int32_t y = 0; y < pa_box_map.get_y_size(); y++) {
      PABox& pa_box = pa_box_map[x][y];
      if (!pa_box.get_dirty()) {
        continue;
      }
      routed_box_num++;
      auto box_rect = getPABoxIndexRect(pa_model, RTUTIL.getEnlargedRect(pa_box.get_box_rect().get_real_rect(), detection_distance));
      if (box_rect) {
        for (int32_t box_x = box_rect->get_ll_x(); box_x <= box_rect->get_ur_x(); box_x++) {
          for (int32_t box_y = box_rect->get_ll_y(); box_y <= box_rect->get_ur_y(); box_y++) {
            dirty_box_map[box_x][box_y] = true;
          }
        }
      }
    }
  }
  std::vector<PABoxId> dirty_box_id_list;
  for (int32_t x = 0; x < pa_box_map.get_x_size(); x++) {
    for (int32_t y = 0; y < pa_box_map.get_y_size(); y++) {
      if (dirty_box_map[x][y]) {
        dirty_box_id_list.emplace_back(x, y);
      }
    }
  }
  RTLOG.info(Loc::current(), "Checking ", dirty_box_id_list.size(), " dirty boxes from ", routed_box_num, " routed boxes");

  size_t total_box_num = static_cast<size_t>(pa_box_map.get_x_size()) * pa_box_map.get_y_size();
  if (dirty_box_id_list.size() * 4 >= total_box_num) {
    RTLOG.info(Loc::current(), "Dirty box ratio reached 25%, using full DRC");
    std::set<Violation, CmpViolation> violation_set;
    std::vector<Violation> violation_list = getFullRouteViolationList(pa_model);
    violation_set.insert(violation_list.begin(), violation_list.end());
    pa_model.get_route_violation_list().assign(violation_set.begin(), violation_set.end());
    RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
    return;
  }

  buildPAEnvironment(pa_model, dirty_box_id_list, true);
  std::vector<std::vector<Violation>> violation_list_list(dirty_box_id_list.size());
#pragma omp parallel for schedule(dynamic, 1)
  for (size_t i = 0; i < dirty_box_id_list.size(); i++) {
    PABoxId& pa_box_id = dirty_box_id_list[i];
    PABox& pa_box = pa_box_map[pa_box_id.get_x()][pa_box_id.get_y()];
    violation_list_list[i] = getDirtyRouteViolationList(pa_model, pa_box);
  }
  std::set<Violation, CmpViolation> violation_set;
  for (std::vector<Violation>& violation_list : violation_list_list) {
    violation_set.insert(violation_list.begin(), violation_list.end());
  }
  pa_model.get_route_violation_list().assign(violation_set.begin(), violation_set.end());
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void PinAccessor::updateBestResult(PAModel& pa_model)
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  auto& best_access_results = pa_model.get_best_net_pin_access_results();
  const auto& access_results = pa_model.get_net_pin_access_results();
  std::map<int32_t, std::map<int32_t, std::vector<EXTLayerRect>>>& best_net_pin_access_patch_map = pa_model.get_best_net_pin_access_patch_map();
  std::vector<Violation>& best_route_violation_list = pa_model.get_best_route_violation_list();

  int32_t curr_violation_score = getViolationScore(pa_model.get_route_violation_list());
  if (pa_model.get_best_result_valid() && getViolationScore(best_route_violation_list) < curr_violation_score) {
    return;
  }
  best_net_pin_access_patch_map = pa_model.get_net_pin_access_patch_map();
  auto& pa_net_list = pa_model.get_pa_net_list();
#pragma omp parallel for schedule(dynamic, 256)
  for (size_t net_idx = 0; net_idx < pa_net_list.size(); net_idx++) {
    best_access_results[net_idx] = access_results[net_idx];
    for (PAPin& pa_pin : pa_net_list[net_idx].get_pa_pin_list()) {
      pa_pin.set_has_best_empty_access_result(pa_pin.has_empty_access_result());
      pa_pin.set_best_access_point(pa_pin.get_access_point());
    }
  }
  best_route_violation_list = pa_model.get_route_violation_list();
  pa_model.set_best_result_valid(true);

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

bool PinAccessor::stopIteration(PAModel& pa_model, std::vector<PAIterParam>& pa_iter_param_list)
{
  if (pa_model.get_iter() != static_cast<int32_t>(pa_iter_param_list.size()) && getRouteViolationNum(pa_model) == 0) {
    RTLOG.info(Loc::current(), "***** Iteration stopped early *****");
    return true;
  }
  return false;
}

void PinAccessor::selectBestResult(PAModel& pa_model)
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  if (!pa_model.get_best_result_valid()) {
    RTLOG.error(Loc::current(), "The PA model has no best result!");
  }
  pa_model.set_best_result_valid(false);
  pa_model.set_iter(pa_model.get_iter() + 1);
  pa_model.get_net_pin_access_results() = std::move(pa_model.get_best_net_pin_access_results());
  pa_model.get_net_pin_access_patch_map() = std::move(pa_model.get_best_net_pin_access_patch_map());
  pa_model.get_route_violation_list() = std::move(pa_model.get_best_route_violation_list());
  auto& pa_net_list = pa_model.get_pa_net_list();
#pragma omp parallel for schedule(dynamic, 256)
  for (PANet& pa_net : pa_net_list) {
    for (PAPin& pa_pin : pa_net.get_pa_pin_list()) {
      pa_pin.set_has_empty_access_result(pa_pin.has_best_empty_access_result());
      pa_pin.set_access_point(pa_pin.get_best_access_point());
    }
  }
  updateSummary(pa_model);
  printSummary(pa_model);
  outputNetCSV(pa_model);
  outputViolationCSV(pa_model);

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

namespace {

BGRectInt getMacroSearchBounds(const PlanarRect& rect, int32_t x_margin, int32_t y_margin)
{
  const auto clamp_coord = [](int64_t coord) {
    return static_cast<int32_t>(std::clamp<int64_t>(coord, INT32_MIN, INT32_MAX));
  };
  return RTUTIL.convertToBGRectInt(
      PlanarRect(clamp_coord(int64_t{rect.get_ll_x()} - x_margin), clamp_coord(int64_t{rect.get_ll_y()} - y_margin),
                 clamp_coord(int64_t{rect.get_ur_x()} + x_margin), clamp_coord(int64_t{rect.get_ur_y()} + y_margin)));
}

}

std::vector<PinAccessor::MacroObsRTree> PinAccessor::buildMacroObsRTreeList()
{
  const auto& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  std::vector<MacroObsRTree> trees(routing_layer_list.size());
  const auto& macro_obs_list = RTDM.getDatabase().get_macro_obs_list();
  if (macro_obs_list.empty()) {
    return trees;
  }
  std::vector<int32_t> layer_max_spacing(routing_layer_list.size());
  for (size_t i = 0; i < routing_layer_list.size(); ++i) {
    const RoutingLayer& layer = routing_layer_list[i];
    const auto& table = layer.get_prl_spacing_table();
    const auto& spacing_map = table.get_width_parallel_length_map();
    int32_t max_spacing = std::max(layer.get_eol_spacing(), layer.get_eol_within());
    for (size_t row = 0; row < table.get_width_list().size(); ++row) {
      max_spacing = std::max(max_spacing, spacing_map[row].back());
    }
    layer_max_spacing[i] = max_spacing;
  }
  std::vector<std::vector<MacroObsRTree::value_type>> layer_values(routing_layer_list.size());
  for (const auto& macro : macro_obs_list) {
    for (const auto& layer : macro.obs_layer_list) {
      if (layer.is_routing) {
        const int32_t spacing = std::max(layer.min_spacing, layer_max_spacing[layer.layer_idx]);
        const int32_t margin = std::max(0, spacing);
        auto bounds = getMacroSearchBounds(layer.bounding_box, margin, margin);
        layer_values[layer.layer_idx].emplace_back(bounds, std::make_pair(&layer, spacing));
      }
    }
  }
  for (size_t i = 0; i < trees.size(); ++i) {
    const auto& values = layer_values[i];
    trees[i] = MacroObsRTree(values.begin(), values.end());
  }
  return trees;
}

void PinAccessor::uploadAccessPoint(PAModel& pa_model)
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  const Config& config = RTDM.getConfig();
  size_t early_multi_ap_pin_count = 0;
  size_t early_alternate_ap_count = 0;
  size_t multi_ap_pin_count = 0;
  size_t alternate_ap_count = 0;
  struct MultiAPWorkItem
  {
    int32_t net_idx;
    const BoundingBox* bounding_box;
    const PAPin* pa_pin;
    Pin* origin_pin;
    AccessPoint primary_ap;
  };
  std::vector<MultiAPWorkItem> work_items;
  const ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  for (PANet& pa_net : pa_model.get_pa_net_list()) {
    Net* origin_net = pa_net.get_origin_net();
    if (origin_net->get_net_idx() != pa_net.get_net_idx()) {
      RTLOG.error(Loc::current(), "The net idx is not equal!");
    }
    std::vector<PlanarCoord> coord_list;
    for (PAPin& pa_pin : pa_net.get_pa_pin_list()) {
      PlanarCoord real_coord = pa_pin.get_access_point().get_real_coord();
      if (real_coord == PlanarCoord(-1, -1)) {
        RTLOG.error(Loc::current(), "The access_point is invalid! net_idx: ", pa_net.get_net_idx(), " pin_idx: ", pa_pin.get_pin_idx());
      }
      coord_list.push_back(real_coord);
    }
    BoundingBox& bounding_box = pa_net.get_bounding_box();
    bounding_box.set_real_rect(RTUTIL.getBoundingBox(coord_list));
    bounding_box.set_grid_rect(RTUTIL.getOpenGCellGridRect(bounding_box.get_real_rect(), gcell_axis));
    origin_net->set_bounding_box(bounding_box);
    for (PAPin& pa_pin : pa_net.get_pa_pin_list()) {
      Pin& origin_pin = origin_net->get_pin_list()[pa_pin.get_pin_idx()];
      if (origin_pin.get_pin_idx() != pa_pin.get_pin_idx()) {
        RTLOG.error(Loc::current(), "The pin idx is not equal!");
      }
      AccessPoint& access_point = pa_pin.get_access_point();
      access_point.set_grid_coord(RTUTIL.getGCellGridCoordByBBox(access_point.get_real_coord(), gcell_axis, bounding_box));
      origin_pin.set_access_point(access_point);

      const int32_t layer_idx = access_point.get_layer_idx();
      const bool has_non_default_via = accessPointRequiresNonDefaultVia(access_point, config.bottom_routing_layer_idx, config.top_routing_layer_idx);
      const bool below_bottom_core_pin = pa_pin.get_is_core() && layer_idx >= 0 && layer_idx < config.bottom_routing_layer_idx;
      const bool in_routing_range = layer_idx >= config.bottom_routing_layer_idx && layer_idx <= config.top_routing_layer_idx;
      if (pa_pin.get_is_pad() || has_non_default_via || (!in_routing_range && !below_bottom_core_pin)) {
        origin_pin.get_candidate_access_point_list().clear();
        origin_pin.set_early_candidate_access_point_count(0);
        continue;
      }
      work_items.push_back({pa_net.get_net_idx(), &bounding_box, &pa_pin, &origin_pin, access_point});
    }
  }

  if (!work_items.empty()) {
    const auto& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
    const auto& die = RTDM.getDatabase().get_die();
    const auto macro_obs_rtree_list = buildMacroObsRTreeList();
#pragma omp parallel for schedule(dynamic, 64) \
    reduction(+ : early_multi_ap_pin_count, early_alternate_ap_count, multi_ap_pin_count, alternate_ap_count)
    for (size_t i = 0; i < work_items.size(); ++i) {
      const auto& [net_idx, bounding_box, pa_pin, origin_pin, primary_ap] = work_items[i];
      const int32_t primary_lb_x = RTUTIL.getGCellGridLB(primary_ap.get_real_x(), gcell_axis.get_x_grid_list());
      const int32_t primary_lb_y = RTUTIL.getGCellGridLB(primary_ap.get_real_y(), gcell_axis.get_y_grid_list());
      std::vector<AccessPoint> early_candidates;
      for (const AccessPoint& candidate : pa_pin->get_access_point_list()) {
        if (RTUTIL.getGCellGridCoordByBBox(candidate.get_real_coord(), gcell_axis, *bounding_box) != primary_ap.get_grid_coord()
            || RTUTIL.getGCellGridLB(candidate.get_real_x(), gcell_axis.get_x_grid_list()) != primary_lb_x
            || RTUTIL.getGCellGridLB(candidate.get_real_y(), gcell_axis.get_y_grid_list()) != primary_lb_y) {
          continue;
        }
        early_candidates.push_back(candidate);
        early_candidates.back().set_grid_coord(primary_ap.get_grid_coord());
      }

      const int32_t layer_idx = primary_ap.get_layer_idx();
      std::vector<AccessPoint> clean_candidates;
      if (layer_idx >= config.bottom_routing_layer_idx && layer_idx <= config.top_routing_layer_idx && layer_idx >= 0
          && static_cast<size_t>(layer_idx) < routing_layer_list.size()) {
        const int32_t half_min_width = routing_layer_list[static_cast<size_t>(layer_idx)].get_min_width() / 2;
        PlanarRect die_valid_rect = die.get_real_rect();
        if (RTUTIL.hasShrinkedRect(die_valid_rect, half_min_width)) {
          die_valid_rect = RTUTIL.getShrinkedRect(die_valid_rect, half_min_width);
        }
        clean_candidates
            = getWireLegalOnTrackAccessPoints(net_idx, *pa_pin, primary_ap, *bounding_box, primary_lb_x, primary_lb_y,
                                             die_valid_rect, macro_obs_rtree_list);
      }
      const auto tiered = selectTieredOnTrackCandidateAccessPoints(primary_ap, early_candidates, clean_candidates, 4, config.bottom_routing_layer_idx,
                                                                  config.top_routing_layer_idx);
      origin_pin->set_candidate_access_point_list(tiered.candidates);
      origin_pin->set_early_candidate_access_point_count(tiered.early_count);
      if (tiered.early_count >= 2) {
        ++early_multi_ap_pin_count;
        early_alternate_ap_count += tiered.early_count - 1;
      }
      if (!tiered.candidates.empty()) {
        ++multi_ap_pin_count;
        alternate_ap_count += tiered.candidates.size() - 1;
      }
    }
  }
  RTDM.rebuildAccessPointRTree();
  RTLOG.info(Loc::current(), "DR Tier 1 multi-AP candidates for ", early_multi_ap_pin_count, " pins, with ", early_alternate_ap_count,
             " alternate access points");
  RTLOG.info(Loc::current(), "DR multi-AP candidates for ", multi_ap_pin_count, " pins, with ", alternate_ap_count, " alternate access points");
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

std::vector<AccessPoint> PinAccessor::getWireLegalOnTrackAccessPoints(int32_t net_idx, const PAPin& pa_pin, const AccessPoint& primary_ap,
                                                                     const BoundingBox& bounding_box, int32_t primary_lb_x,
                                                                     int32_t primary_lb_y, const PlanarRect& die_valid_rect,
                                                                     const std::vector<MacroObsRTree>& macro_obs_rtree_list)
{
  if (!pa_pin.get_is_core()) {
    return {};
  }
  const auto& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  const int32_t curr_layer_idx = primary_ap.get_layer_idx();
  const int32_t manufacture_grid = RTDM.getDatabase().get_manufacture_grid();
  if (curr_layer_idx < 0 || curr_layer_idx >= static_cast<int32_t>(routing_layer_list.size()) || manufacture_grid <= 0) {
    return {};
  }

  std::vector<PlanarRect> origin_pin_shape_list;
  for (const auto& shape : pa_pin.get_routing_shape_list()) {
    if (shape.get_layer_idx() == curr_layer_idx) {
      origin_pin_shape_list.push_back(shape.get_real_rect());
    }
  }
  if (origin_pin_shape_list.empty()) {
    return {};
  }
  const RoutingLayer& curr_layer = routing_layer_list[curr_layer_idx];
  const int32_t half_min_width = curr_layer.get_min_width() / 2;
  auto legal_rect_list
      = RTUTIL.getClosedShrinkedRectListByBoost(origin_pin_shape_list, half_min_width, half_min_width, half_min_width, half_min_width);
  if (legal_rect_list.empty()) {
    return {};
  }

  for (int32_t obs_layer_idx : getAccessObstacleLayerList(curr_layer_idx, nullptr)) {
    auto obs_shape_list = getAccessObstacleList(net_idx, curr_layer_idx, obs_layer_idx, legal_rect_list, nullptr);
    const auto& macro_obs_rtree = macro_obs_rtree_list[obs_layer_idx];
    if (!macro_obs_rtree.empty()) {
      const RoutingLayer& obs_layer = routing_layer_list[obs_layer_idx];
      const PlanarRect enclosure = getDefaultAccessEnclosure(curr_layer_idx, obs_layer_idx);
      const int32_t enclosure_half_x = enclosure.getXSpan() / 2;
      const int32_t enclosure_half_y = enclosure.getYSpan() / 2;
      const PlanarRect legal_bounds = RTUTIL.getBoundingBox(legal_rect_list);
      const auto query = getMacroSearchBounds(legal_bounds, enclosure_half_x, enclosure_half_y);
      for (auto iter = macro_obs_rtree.qbegin(bgi::intersects(query)); iter != macro_obs_rtree.qend(); ++iter) {
        const auto& [macro, max_spacing] = iter->second;
        const int32_t max_enlarge_x = enclosure_half_x + max_spacing;
        const int32_t max_enlarge_y = enclosure_half_y + max_spacing;
        const auto enlarged_bounds
            = RTUTIL.getEnlargedRect(legal_bounds, max_enlarge_x, max_enlarge_y, max_enlarge_x, max_enlarge_y);
        if (!RTUTIL.isClosedOverlap(macro->bounding_box, enlarged_bounds)) {
          continue;
        }
        for (const auto& obs_rect : macro->obs_rect_list) {
          const int32_t spacing = std::max(macro->min_spacing, obs_layer.getPRLSpacing(obs_rect));
          const int32_t enlarged_x = spacing + enclosure_half_x;
          const int32_t enlarged_y = spacing + enclosure_half_y;
          const PlanarRect enlarged_rect = RTUTIL.getEnlargedRect(obs_rect, enlarged_x, enlarged_y, enlarged_x, enlarged_y);
          if (std::ranges::any_of(legal_rect_list, [&](const PlanarRect& rect) { return RTUTIL.isOpenOverlap(rect, enlarged_rect); })) {
            obs_shape_list.push_back(enlarged_rect);
          }
        }
      }
    }
    if (!obs_shape_list.empty()) {
      std::sort(obs_shape_list.begin(), obs_shape_list.end(), CmpPlanarRectByXASC());
      obs_shape_list.erase(std::unique(obs_shape_list.begin(), obs_shape_list.end()), obs_shape_list.end());
      legal_rect_list = RTUTIL.getClosedCuttingRectListByBoost(legal_rect_list, obs_shape_list);
      if (legal_rect_list.empty()) {
        return {};
      }
    }
  }

  const auto round_up = [manufacture_grid](int64_t coord) {
    const int64_t remainder = coord % manufacture_grid;
    return coord - remainder + (remainder > 0 ? manufacture_grid : 0);
  };
  const auto round_down = [manufacture_grid](int64_t coord) {
    const int64_t remainder = coord % manufacture_grid;
    return coord - remainder - (remainder < 0 ? manufacture_grid : 0);
  };
  const auto& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  const PlanarCoord& primary_grid_coord = primary_ap.get_grid_coord();
  std::vector<AccessPoint> access_point_list;
  for (const PlanarRect& rect : legal_rect_list) {
    const int64_t ll_x = round_up(rect.get_ll_x());
    const int64_t ll_y = round_up(rect.get_ll_y());
    const int64_t ur_x = round_down(rect.get_ur_x());
    const int64_t ur_y = round_down(rect.get_ur_y());
    if (ll_x > ur_x || ll_y > ur_y) {
      continue;
    }
    const auto x_tracks = RTUTIL.getScaleList(static_cast<int32_t>(ll_x), static_cast<int32_t>(ur_x), curr_layer.getXTrackGridList());
    const auto y_tracks = RTUTIL.getScaleList(static_cast<int32_t>(ll_y), static_cast<int32_t>(ur_y), curr_layer.getYTrackGridList());
    for (int32_t x : x_tracks) {
      for (int32_t y : y_tracks) {
        const LayerCoord coord(x, y, curr_layer_idx);
        if (x % manufacture_grid != 0 || y % manufacture_grid != 0 || !RTUTIL.isInside(die_valid_rect, coord)
            || RTUTIL.getGCellGridLB(x, gcell_axis.get_x_grid_list()) != primary_lb_x
            || RTUTIL.getGCellGridLB(y, gcell_axis.get_y_grid_list()) != primary_lb_y
            || RTUTIL.getGCellGridCoordByBBox(coord, gcell_axis, bounding_box) != primary_grid_coord) {
          continue;
        }
        auto& access_point = access_point_list.emplace_back(pa_pin.get_pin_idx(), coord);
        access_point.set_grid_coord(primary_grid_coord);
        access_point.set_init_cost(0.0);
      }
    }
  }
  return access_point_list;
}

void PinAccessor::uploadAccessResult(PAModel& pa_model)
{
  std::map<int32_t, std::vector<Segment<LayerCoord>>>& net_detailed_result_map = RTDM.getDatabase().get_net_detailed_result_map();
  net_detailed_result_map.clear();
  auto& access_results = pa_model.get_net_pin_access_results();
  for (size_t net_idx = 0; net_idx < access_results.size(); net_idx++) {
    auto& pin_results = access_results[net_idx];
    auto& pin_list = pa_model.get_pa_net_list()[net_idx].get_pa_pin_list();
    for (size_t pin_idx = 0; pin_idx < pin_results.size(); pin_idx++) {
      auto& segment_list = pin_results[pin_idx];
      if (!segment_list.empty() || pin_list[pin_idx].has_empty_access_result()) {
        auto& result = net_detailed_result_map[static_cast<int32_t>(net_idx)];
        result.insert(result.end(), std::make_move_iterator(segment_list.begin()), std::make_move_iterator(segment_list.end()));
      }
    }
  }
}

void PinAccessor::uploadAccessPatch(PAModel& pa_model)
{
  std::map<int32_t, std::vector<EXTLayerRect>>& net_detailed_patch_map = RTDM.getDatabase().get_net_detailed_patch_map();
  net_detailed_patch_map.clear();
  for (auto& [net_idx, pin_access_patch_map] : pa_model.get_net_pin_access_patch_map()) {
    for (auto& [pin_idx, patch_list] : pin_access_patch_map) {
      net_detailed_patch_map[net_idx].insert(net_detailed_patch_map[net_idx].end(), std::make_move_iterator(patch_list.begin()),
                                             std::make_move_iterator(patch_list.end()));
    }
  }
}

void PinAccessor::uploadViolation(PAModel& pa_model)
{
  Die& die = RTDM.getDatabase().get_die();
  for (const Violation& violation : RTDM.getViolationList(die)) {
    RTDM.updateViolationToRTree(ChangeType::kDel, violation);
  }
  for (Violation& violation : pa_model.get_route_violation_list()) {
    RTDM.updateViolationToRTree(ChangeType::kAdd, violation);
  }
}

// Environment projection.

void PinAccessor::updateFixedRectToEnvironment(PABox& pa_box, ChangeType change_type, int32_t net_idx, EXTLayerRect* fixed_rect, bool is_routing)
{
  NetShape net_shape(net_idx, fixed_rect->getRealLayerRect(), is_routing);
  updateNetShapeToGraph(pa_box, change_type, net_shape, true);
  updateNetShapeToShadow(pa_box, change_type, net_shape, true);
}

void PinAccessor::updateFixedRectToEnvironment(PABox& pa_box, ChangeType change_type, int32_t net_idx, Segment<LayerCoord>* segment)
{
  for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, *segment)) {
    updateNetShapeToGraph(pa_box, change_type, net_shape, true);
    updateNetShapeToShadow(pa_box, change_type, net_shape, true);
  }
}

void PinAccessor::updateRoutedRectToEnvironment(PABox& pa_box, ChangeType change_type, int32_t net_idx, Segment<LayerCoord>& segment)
{
  for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, segment)) {
    updateNetShapeToGraph(pa_box, change_type, net_shape, false);
    updateNetShapeToShadow(pa_box, change_type, net_shape, false);
  }
}

void PinAccessor::updateRoutedRectToEnvironment(PABox& pa_box, ChangeType change_type, int32_t net_idx, EXTLayerRect& routed_rect, bool is_routing)
{
  NetShape net_shape(net_idx, routed_rect.getRealLayerRect(), is_routing);
  updateNetShapeToGraph(pa_box, change_type, net_shape, false);
  updateNetShapeToShadow(pa_box, change_type, net_shape, false);
}

void PinAccessor::addRouteViolationToGraph(PABox& pa_box, Violation& violation)
{
  LayerRect searched_rect = violation.get_violation_shape().get_real_rect();
  std::vector<Segment<LayerCoord>> overlap_segment_list;
  while (true) {
    searched_rect.set_rect(RTUTIL.getEnlargedRect(searched_rect, RTDM.getOnlyPitch()));
    if (violation.get_is_routing()) {
      searched_rect.set_layer_idx(violation.get_violation_shape().get_layer_idx());
    } else {
      RTLOG.error(Loc::current(), "The violation layer is cut!");
    }
    for (PATask& pa_task : pa_box.get_pa_task_list()) {
      if (!RTUTIL.exist(violation.get_violation_net_set(), pa_task.get_net_idx())) {
        continue;
      }
      for (Segment<LayerCoord>& segment : pa_box.get_curr_result().get_task_result_list()[pa_task.get_task_idx()].get_segment_list()) {
        if (!RTUTIL.isOverlap(searched_rect, segment)) {
          continue;
        }
        overlap_segment_list.push_back(segment);
      }
    }
    if (!overlap_segment_list.empty()) {
      break;
    }
    if (!RTUTIL.isInside(pa_box.get_box_rect().get_real_rect(), searched_rect)) {
      break;
    }
  }
  addRouteViolationToGraph(pa_box, searched_rect, overlap_segment_list);
}

void PinAccessor::addRouteViolationToGraph(PABox& pa_box, LayerRect& searched_rect, std::vector<Segment<LayerCoord>>& overlap_segment_list)
{
  ScaleAxis& box_track_axis = pa_box.get_box_track_axis();
  std::vector<GridMap<PANode>>& layer_node_map = pa_box.get_layer_node_map();

  for (Segment<LayerCoord>& overlap_segment : overlap_segment_list) {
    LayerCoord& first_coord = overlap_segment.get_first();
    LayerCoord& second_coord = overlap_segment.get_second();
    if (first_coord == second_coord) {
      continue;
    }
    PlanarRect real_rect = RTUTIL.getRect(first_coord, second_coord);
    if (!RTUTIL.existTrackGrid(real_rect, box_track_axis)) {
      continue;
    }
    PlanarRect grid_rect = RTUTIL.getTrackGrid(real_rect, box_track_axis);
    std::map<int32_t, std::set<PANode*>> distance_node_map;
    {
      int32_t first_layer_idx = first_coord.get_layer_idx();
      int32_t second_layer_idx = second_coord.get_layer_idx();
      RTUTIL.swapByASC(first_layer_idx, second_layer_idx);
      for (int32_t layer_idx = first_layer_idx; layer_idx <= second_layer_idx; layer_idx++) {
        for (int32_t x = grid_rect.get_ll_x(); x <= grid_rect.get_ur_x(); x++) {
          for (int32_t y = grid_rect.get_ll_y(); y <= grid_rect.get_ur_y(); y++) {
            PANode* pa_node = &layer_node_map[layer_idx][x][y];
            if (searched_rect.get_layer_idx() != pa_node->get_layer_idx()) {
              continue;
            }
            int32_t distance = 0;
            if (!RTUTIL.isInside(searched_rect.get_rect(), pa_node->get_planar_coord())) {
              distance = RTUTIL.getManhattanDistance(searched_rect.getMidPoint(), pa_node->get_planar_coord());
            }
            distance_node_map[distance].insert(pa_node);
          }
        }
      }
    }
    std::set<PANode*> valid_node_set;
    if (!distance_node_map[0].empty()) {
      valid_node_set = distance_node_map[0];
    } else {
      for (auto& [distance, node_set] : distance_node_map) {
        valid_node_set.insert(node_set.begin(), node_set.end());
        if (valid_node_set.size() >= 2) {
          break;
        }
      }
    }
    Orientation orientation = RTUTIL.getOrientation(first_coord, second_coord);
    Orientation oppo_orientation = RTUTIL.getOppositeOrientation(orientation);
    for (PANode* valid_node : valid_node_set) {
      if (LayerCoord(*valid_node) != first_coord) {
        valid_node->addViolationNumber(oppo_orientation);
        if (PANode* neighbor_node = valid_node->getNeighborNode(oppo_orientation)) {
          neighbor_node->addViolationNumber(orientation);
        }
      }
      if (LayerCoord(*valid_node) != second_coord) {
        valid_node->addViolationNumber(orientation);
        if (PANode* neighbor_node = valid_node->getNeighborNode(orientation)) {
          neighbor_node->addViolationNumber(oppo_orientation);
        }
      }
    }
  }
}

void PinAccessor::updateNetShapeToGraph(PABox& pa_box, ChangeType change_type, NetShape& net_shape, bool is_fixed)
{
  if (net_shape.get_is_routing()) {
    updateRoutingNetShapeToGraph(pa_box, change_type, net_shape, is_fixed);
  } else {
    updateCutNetShapeToGraph(pa_box, change_type, net_shape, is_fixed);
  }
}

void PinAccessor::updateNodeNetToGraph(PANode& pa_node, ChangeType change_type, int32_t net_idx, Orientation orientation, bool is_fixed)
{
  if (change_type == ChangeType::kAdd) {
    if (is_fixed) {
      pa_node.addFixedRectNet(orientation, net_idx);
    } else {
      pa_node.addRoutedRectNet(orientation, net_idx);
    }
  } else if (change_type == ChangeType::kDel) {
    if (is_fixed) {
      pa_node.delFixedRectNet(orientation, net_idx);
    } else {
      pa_node.delRoutedRectNet(orientation, net_idx);
    }
  }
}

void PinAccessor::updateRoutingNetShapeToGraph(PABox& pa_box, ChangeType change_type, NetShape& net_shape, bool is_fixed)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  std::map<int32_t, PlanarRect>& layer_enclosure_map = RTDM.getDatabase().get_layer_enclosure_map();
  if (!net_shape.get_is_routing()) {
    RTLOG.error(Loc::current(), "The type of net_shape is cut!");
  }
  int32_t layer_idx = net_shape.get_layer_idx();
  RoutingLayer& routing_layer = routing_layer_list[layer_idx];
  // x_spacing y_spacing
  std::array<std::pair<int32_t, int32_t>, 2> spacing_pair_list = getRoutingSpacingPairList(net_shape);
  int32_t half_wire_width = routing_layer.get_min_width() / 2;
  PlanarRect& enclosure = layer_enclosure_map[layer_idx];
  int32_t enclosure_half_x_span = enclosure.getXSpan() / 2;
  int32_t enclosure_half_y_span = enclosure.getYSpan() / 2;

  // wire 与 net_shape
  for (auto& [x_spacing, y_spacing] : spacing_pair_list) {
    // 膨胀size为 half_wire_width + spacing
    int32_t enlarged_x_size = half_wire_width + x_spacing;
    int32_t enlarged_y_size = half_wire_width + y_spacing;
    // 贴合的也不算违例
    enlarged_x_size -= 1;
    enlarged_y_size -= 1;
    PlanarRect planar_enlarged_rect = RTUTIL.getEnlargedRect(net_shape.get_rect(), enlarged_x_size, enlarged_y_size, enlarged_x_size, enlarged_y_size);
    updatePlanarRectToGraph(pa_box, change_type, net_shape.get_net_idx(), layer_idx, planar_enlarged_rect, is_fixed);
  }
  // enclosure 与 net_shape
  for (auto& [x_spacing, y_spacing] : spacing_pair_list) {
    // 膨胀size为 enclosure_half_span + spacing
    int32_t enlarged_x_size = enclosure_half_x_span + x_spacing;
    int32_t enlarged_y_size = enclosure_half_y_span + y_spacing;
    // 贴合的也不算违例
    enlarged_x_size -= 1;
    enlarged_y_size -= 1;
    PlanarRect space_enlarged_rect = RTUTIL.getEnlargedRect(net_shape.get_rect(), enlarged_x_size, enlarged_y_size, enlarged_x_size, enlarged_y_size);
    updateViaRectToGraph(pa_box, change_type, net_shape.get_net_idx(), layer_idx, space_enlarged_rect, is_fixed);
  }
}

void PinAccessor::updatePlanarRectToGraph(PABox& pa_box, ChangeType change_type, int32_t net_idx, int32_t layer_idx, const PlanarRect& rect, bool is_fixed)
{
  GridMap<PANode>& pa_node_map = pa_box.get_layer_node_map()[layer_idx];
  for (const TrackGridOrientation& grid_orientation : RTUTIL.getTrackGridOrientationList(rect, pa_box.get_box_track_axis())) {
    if (!grid_orientation.isValid()) {
      continue;
    }
    const PlanarRect& grid_rect = grid_orientation.grid_rect;
    for (int32_t grid_x = grid_rect.get_ll_x(); grid_x <= grid_rect.get_ur_x(); grid_x++) {
      for (int32_t grid_y = grid_rect.get_ll_y(); grid_y <= grid_rect.get_ur_y(); grid_y++) {
        PANode& node = pa_node_map[grid_x][grid_y];
        for (Orientation orientation : grid_orientation) {
          if (orientation == Orientation::kAbove || orientation == Orientation::kBelow) {
            continue;
          }
          PANode* neighbor_node = node.getNeighborNode(orientation);
          if (neighbor_node == nullptr) {
            continue;
          }
          updateNodeNetToGraph(node, change_type, net_idx, orientation, is_fixed);
          updateNodeNetToGraph(*neighbor_node, change_type, net_idx, RTUTIL.getOppositeOrientation(orientation), is_fixed);
        }
      }
    }
  }
}

void PinAccessor::updateViaRectToGraph(PABox& pa_box, ChangeType change_type, int32_t net_idx, int32_t layer_idx, const PlanarRect& rect, bool is_fixed)
{
  GridMap<PANode>& pa_node_map = pa_box.get_layer_node_map()[layer_idx];
  for (const TrackGridOrientation& grid_orientation : RTUTIL.getTrackGridOrientationList(rect, pa_box.get_box_track_axis())) {
    if (!grid_orientation.isValid()) {
      continue;
    }
    const PlanarRect& grid_rect = grid_orientation.grid_rect;
    for (int32_t grid_x = grid_rect.get_ll_x(); grid_x <= grid_rect.get_ur_x(); grid_x++) {
      for (int32_t grid_y = grid_rect.get_ll_y(); grid_y <= grid_rect.get_ur_y(); grid_y++) {
        PANode& node = pa_node_map[grid_x][grid_y];
        for (Orientation orientation : grid_orientation) {
          if (orientation == Orientation::kEast || orientation == Orientation::kWest || orientation == Orientation::kSouth
              || orientation == Orientation::kNorth) {
            continue;
          }
          PANode* neighbor_node = node.getNeighborNode(orientation);
          if (neighbor_node == nullptr) {
            continue;
          }
          updateNodeNetToGraph(node, change_type, net_idx, orientation, is_fixed);
          updateNodeNetToGraph(*neighbor_node, change_type, net_idx, RTUTIL.getOppositeOrientation(orientation), is_fixed);
        }
      }
    }
  }
}

void PinAccessor::updateCutNetShapeToGraph(PABox& pa_box, ChangeType change_type, NetShape& net_shape, bool is_fixed)
{
  std::vector<CutLayer>& cut_layer_list = RTDM.getDatabase().get_cut_layer_list();
  std::map<int32_t, std::vector<int32_t>>& cut_to_adjacent_routing_map = RTDM.getDatabase().get_cut_to_adjacent_routing_map();
  std::vector<std::vector<ViaMaster>>& layer_via_master_list = RTDM.getDatabase().get_layer_via_master_list();
  if (net_shape.get_is_routing()) {
    RTLOG.error(Loc::current(), "The type of net_shape is routing!");
  }
  CutLayer& cut_layer = cut_layer_list[net_shape.get_layer_idx()];
  std::map<int32_t, std::vector<std::pair<int32_t, int32_t>>> cut_spacing_map;
  {
    int32_t curr_cut_layer_idx = net_shape.get_layer_idx();
    if (0 <= curr_cut_layer_idx && curr_cut_layer_idx < static_cast<int32_t>(cut_layer_list.size())) {
      std::vector<int32_t> adjacent_routing_layer_idx_list = cut_to_adjacent_routing_map[curr_cut_layer_idx];
      if (adjacent_routing_layer_idx_list.size() == 2) {
        std::vector<std::pair<int32_t, int32_t>> spacing_pair_list;
        // prl
        spacing_pair_list.emplace_back(0, cut_layer.get_curr_spacing());
        spacing_pair_list.emplace_back(cut_layer.get_curr_spacing(), 0);
        spacing_pair_list.emplace_back(cut_layer.get_curr_spacing() / RT_SQRT_2, cut_layer.get_curr_spacing() / RT_SQRT_2);
        spacing_pair_list.emplace_back(cut_layer.get_curr_prl(), cut_layer.get_curr_prl_spacing());
        spacing_pair_list.emplace_back(cut_layer.get_curr_prl_spacing(), cut_layer.get_curr_prl());
        // eol
        spacing_pair_list.emplace_back(0, cut_layer.get_curr_eol_spacing());
        spacing_pair_list.emplace_back(cut_layer.get_curr_eol_spacing(), 0);
        spacing_pair_list.emplace_back(cut_layer.get_curr_eol_spacing() / RT_SQRT_2, cut_layer.get_curr_eol_spacing() / RT_SQRT_2);
        spacing_pair_list.emplace_back(cut_layer.get_curr_eol_prl(), cut_layer.get_curr_eol_prl_spacing());
        spacing_pair_list.emplace_back(cut_layer.get_curr_eol_prl_spacing(), cut_layer.get_curr_eol_prl());
        cut_spacing_map[curr_cut_layer_idx] = spacing_pair_list;
      }
    }
    int32_t below_cut_layer_idx = net_shape.get_layer_idx() - 1;
    if (0 <= below_cut_layer_idx && below_cut_layer_idx < static_cast<int32_t>(cut_layer_list.size())) {
      std::vector<int32_t> adjacent_routing_layer_idx_list = cut_to_adjacent_routing_map[below_cut_layer_idx];
      if (adjacent_routing_layer_idx_list.size() == 2) {
        std::vector<std::pair<int32_t, int32_t>> spacing_pair_list;
        // prl
        spacing_pair_list.emplace_back(0, cut_layer.get_below_spacing());
        spacing_pair_list.emplace_back(cut_layer.get_below_spacing(), 0);
        spacing_pair_list.emplace_back(cut_layer.get_below_spacing() / RT_SQRT_2, cut_layer.get_below_spacing() / RT_SQRT_2);
        spacing_pair_list.emplace_back(cut_layer.get_below_prl(), cut_layer.get_below_prl_spacing());
        spacing_pair_list.emplace_back(cut_layer.get_below_prl_spacing(), cut_layer.get_below_prl());
        cut_spacing_map[below_cut_layer_idx] = spacing_pair_list;
      }
    }
    int32_t above_cut_layer_idx = net_shape.get_layer_idx() + 1;
    if (0 <= above_cut_layer_idx && above_cut_layer_idx < static_cast<int32_t>(cut_layer_list.size())) {
      std::vector<int32_t> adjacent_routing_layer_idx_list = cut_to_adjacent_routing_map[above_cut_layer_idx];
      if (adjacent_routing_layer_idx_list.size() == 2) {
        std::vector<std::pair<int32_t, int32_t>> spacing_pair_list;
        // prl
        spacing_pair_list.emplace_back(0, cut_layer.get_above_spacing());
        spacing_pair_list.emplace_back(cut_layer.get_above_spacing(), 0);
        spacing_pair_list.emplace_back(cut_layer.get_above_spacing() / RT_SQRT_2, cut_layer.get_above_spacing() / RT_SQRT_2);
        spacing_pair_list.emplace_back(cut_layer.get_above_prl(), cut_layer.get_above_prl_spacing());
        spacing_pair_list.emplace_back(cut_layer.get_above_prl_spacing(), cut_layer.get_above_prl());
        cut_spacing_map[above_cut_layer_idx] = spacing_pair_list;
      }
    }
  }
  for (auto& [cut_layer_idx, spacing_pair_list] : cut_spacing_map) {
    std::vector<int32_t> adjacent_routing_layer_idx_list = cut_to_adjacent_routing_map[cut_layer_idx];
    int32_t below_routing_layer_idx = adjacent_routing_layer_idx_list.front();
    int32_t above_routing_layer_idx = adjacent_routing_layer_idx_list.back();
    RTUTIL.swapByASC(below_routing_layer_idx, above_routing_layer_idx);
    PlanarRect& cut_shape = layer_via_master_list[below_routing_layer_idx].front().get_cut_shape_list().front();
    int32_t cut_shape_half_x_span = cut_shape.getXSpan() / 2;
    int32_t cut_shape_half_y_span = cut_shape.getYSpan() / 2;
    std::vector<GridMap<PANode>>& layer_node_map = pa_box.get_layer_node_map();
    for (auto& [x_spacing, y_spacing] : spacing_pair_list) {
      // 膨胀size为 cut_shape_half_span + spacing
      int32_t enlarged_x_size = cut_shape_half_x_span + x_spacing;
      int32_t enlarged_y_size = cut_shape_half_y_span + y_spacing;
      // 贴合的也不算违例
      enlarged_x_size -= 1;
      enlarged_y_size -= 1;
      PlanarRect space_enlarged_rect = RTUTIL.getEnlargedRect(net_shape.get_rect(), enlarged_x_size, enlarged_y_size, enlarged_x_size, enlarged_y_size);
      for (const TrackGridOrientation& grid_orientation : RTUTIL.getTrackGridOrientationList(space_enlarged_rect, pa_box.get_box_track_axis())) {
        if (!grid_orientation.isValid() || (!grid_orientation.hasOrientation(Orientation::kAbove) && !grid_orientation.hasOrientation(Orientation::kBelow))) {
          continue;
        }
        const PlanarRect& grid_rect = grid_orientation.grid_rect;
        for (int32_t x = grid_rect.get_ll_x(); x <= grid_rect.get_ur_x(); x++) {
          for (int32_t y = grid_rect.get_ll_y(); y <= grid_rect.get_ur_y(); y++) {
            PANode& below_node = layer_node_map[below_routing_layer_idx][x][y];
            if (below_node.getNeighborNode(Orientation::kAbove) != nullptr) {
              updateNodeNetToGraph(below_node, change_type, net_shape.get_net_idx(), Orientation::kAbove, is_fixed);
            }
            PANode& above_node = layer_node_map[above_routing_layer_idx][x][y];
            if (above_node.getNeighborNode(Orientation::kBelow) != nullptr) {
              updateNodeNetToGraph(above_node, change_type, net_shape.get_net_idx(), Orientation::kBelow, is_fixed);
            }
          }
        }
      }
    }
  }
}

void PinAccessor::updateNetShapeToShadow(PABox& pa_box, ChangeType change_type, NetShape& net_shape, bool is_fixed)
{
  if (!net_shape.get_is_routing()) {
    return;
  }
  PAShadow& pa_shadow = pa_box.get_layer_shadow_map()[net_shape.get_layer_idx()];
  int32_t net_idx = net_shape.get_net_idx();
  for (const PlanarRect& shadow_shape : getRoutingShadowShapeList(net_shape)) {
    if (is_fixed) {
      if (change_type != ChangeType::kAdd) {
        RTLOG.error(Loc::current(), "The fixed PA shadow is immutable during routing!");
      }
      pa_shadow.addFixedRect(net_idx, shadow_shape);
    } else if (change_type == ChangeType::kAdd) {
      pa_shadow.addRoutedRect(net_idx, shadow_shape);
    } else {
      pa_shadow.delRoutedRect(net_idx, shadow_shape);
    }
  }
}

std::vector<PlanarRect> PinAccessor::getRoutingShadowShapeList(const NetShape& net_shape)
{
  if (!net_shape.get_is_routing()) {
    RTLOG.error(Loc::current(), "The type of net_shape is cut!");
  }
  // x_spacing y_spacing
  std::array<std::pair<int32_t, int32_t>, 2> spacing_pair_list = getRoutingSpacingPairList(net_shape);
  std::vector<PlanarRect> shadow_shape_list;
  // wire 与 net_shape
  for (auto& [x_spacing, y_spacing] : spacing_pair_list) {
    // 膨胀size为 spacing
    int32_t enlarged_x_size = x_spacing;
    int32_t enlarged_y_size = y_spacing;
    // 贴合的也不算违例
    enlarged_x_size = std::max(enlarged_x_size - 1, 0);
    enlarged_y_size = std::max(enlarged_y_size - 1, 0);
    shadow_shape_list.push_back(RTUTIL.getEnlargedRect(net_shape.get_rect(), enlarged_x_size, enlarged_y_size, enlarged_x_size, enlarged_y_size));
  }
  return shadow_shape_list;
}

std::array<std::pair<int32_t, int32_t>, 2> PinAccessor::getRoutingSpacingPairList(const NetShape& net_shape)
{
  RoutingLayer& routing_layer = RTDM.getDatabase().get_routing_layer_list()[net_shape.get_layer_idx()];
  int32_t prl_spacing = routing_layer.getPRLSpacing(net_shape.get_rect());
  int32_t max_eol_spacing = std::max(routing_layer.get_eol_spacing(), routing_layer.get_eol_ete());
  std::pair<int32_t, int32_t> eol_spacing = {max_eol_spacing, routing_layer.get_eol_within()};
  if (!routing_layer.isPreferH()) {
    std::swap(eol_spacing.first, eol_spacing.second);
  }
  return {std::make_pair(prl_spacing, prl_spacing), eol_spacing};
}

// Environment costs.

double PinAccessor::getFixedRectCost(PABox& pa_box, int32_t net_idx, EXTLayerRect& patch)
{
  double fixed_rect_unit = pa_box.get_pa_iter_param()->get_fixed_rect_unit();
  return pa_box.get_layer_shadow_map()[patch.get_layer_idx()].getFixedRectCost(net_idx, patch.get_real_rect(), fixed_rect_unit);
}

double PinAccessor::getRoutedRectCost(PABox& pa_box, int32_t net_idx, EXTLayerRect& patch)
{
  double routed_rect_unit = pa_box.get_pa_iter_param()->get_routed_rect_unit();
  return pa_box.get_layer_shadow_map()[patch.get_layer_idx()].getRoutedRectCost(net_idx, patch.get_real_rect(), routed_rect_unit);
}

// DRC input and checks.

bool PinAccessor::overlapCheckRegion(int32_t layer_idx, const PlanarRect& real_rect, const std::vector<LayerRect>& check_region_list)
{
  if (check_region_list.empty()) {
    return true;
  }
  for (const LayerRect& check_region : check_region_list) {
    if (layer_idx == check_region.get_layer_idx() && RTUTIL.isClosedOverlap(real_rect, check_region)) {
      return true;
    }
  }
  return false;
}

void PinAccessor::addFixedRectToDETask(DETask& de_task, int32_t net_idx, EXTLayerRect* fixed_rect, bool is_routing)
{
  auto& shape_list = net_idx == -1 ? de_task.get_env_shape_list() : de_task.get_net_pin_shape_map()[net_idx];
  if (overlapCheckRegion(fixed_rect->get_layer_idx(), fixed_rect->get_real_rect(), de_task.get_check_region_list())) {
    shape_list.emplace_back(fixed_rect, is_routing);
  }
}

void PinAccessor::buildFixedDETask(DETask& de_task, const std::map<bool, std::map<int32_t, std::map<int32_t, std::set<EXTLayerRect*>>>>& fixed_rect_map)
{
  for (const auto& [is_routing, layer_net_fixed_rect_map] : fixed_rect_map) {
    for (const auto& [layer_idx, net_fixed_rect_map] : layer_net_fixed_rect_map) {
      for (const auto& [net_idx, fixed_rect_set] : net_fixed_rect_map) {
        if (net_idx != -1) {
          de_task.get_net_pin_shape_map().try_emplace(net_idx);
        }
        for (EXTLayerRect* fixed_rect : fixed_rect_set) {
          addFixedRectToDETask(de_task, net_idx, fixed_rect, is_routing);
        }
      }
    }
  }
}

void PinAccessor::buildFixedDETask(DETask& de_task, const PAFixedGeometry& fixed_geometry)
{
  std::vector<size_t> shape_idx_list = fixed_geometry.query(de_task.get_check_region_list());
  // Preserve checked nets even when none of their shapes overlap the local region.
  for (int32_t net_idx : fixed_geometry.get_net_idx_list()) {
    de_task.get_net_pin_shape_map().try_emplace(net_idx);
  }
  const auto& shape_list = fixed_geometry.get_shape_list();
  for (size_t shape_idx : shape_idx_list) {
    const PAFixedShape& shape = shape_list[shape_idx];
    auto& checked_shape_list = shape.net_idx == -1 ? de_task.get_env_shape_list() : de_task.get_net_pin_shape_map()[shape.net_idx];
    checked_shape_list.emplace_back(shape.rect, shape.is_routing);
  }
}

void PinAccessor::addResultToDETask(DETask& de_task, int32_t net_idx, Segment<LayerCoord>* segment)
{
  std::vector<Segment<LayerCoord>*>& result_list = de_task.get_net_result_map()[net_idx];
  if (de_task.get_check_region_list().empty()) {
    result_list.push_back(segment);
    return;
  }
  for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, *segment)) {
    if (overlapCheckRegion(net_shape.get_layer_idx(), net_shape.get_rect(), de_task.get_check_region_list())) {
      result_list.push_back(segment);
      return;
    }
  }
}

void PinAccessor::addPatchToDETask(DETask& de_task, int32_t net_idx, EXTLayerRect* patch)
{
  std::vector<EXTLayerRect*>& patch_list = de_task.get_net_patch_map()[net_idx];
  if (overlapCheckRegion(patch->get_layer_idx(), patch->get_real_rect(), de_task.get_check_region_list())) {
    patch_list.push_back(patch);
  }
}

void PinAccessor::buildCheckedNetSet(DETask& de_task)
{
  for (const auto& [net_idx, shape_list] : de_task.get_net_pin_shape_map()) {
    de_task.get_need_checked_net_set().insert(net_idx);
  }
  for (const auto& [net_idx, segment_list] : de_task.get_net_result_map()) {
    de_task.get_need_checked_net_set().insert(net_idx);
  }
  for (const auto& [net_idx, patch_list] : de_task.get_net_patch_map()) {
    de_task.get_need_checked_net_set().insert(net_idx);
  }
}

std::vector<Violation> PinAccessor::getPatchViolationList(PABox& pa_box, const std::set<ViolationType>& check_type_set,
                                                          const std::vector<LayerRect>& check_region_list)
{
  DETask de_task = buildPatchDETask(pa_box, check_type_set, check_region_list);
  return RTDE.getViolationList(de_task);
}

DETask PinAccessor::buildPatchDETask(PABox& pa_box, const std::set<ViolationType>& check_type_set, const std::vector<LayerRect>& check_region_list)
{
  DETask de_task;
  de_task.set_proc_type(DEProcType::kGet);
  de_task.set_net_type(DENetType::kPatchHybrid);
  de_task.set_top_name(RTUTIL.getString("pa_box_", pa_box.get_pa_box_id().get_x(), "_", pa_box.get_pa_box_id().get_y()));
  de_task.set_check_type_set(check_type_set);
  de_task.set_check_region_list(check_region_list);
  buildFixedDETask(de_task, pa_box.get_fixed_geometry());
  for (auto& [net_idx, pin_result_map] : pa_box.get_net_pin_env_result_map()) {
    for (auto& [pin_idx, segment_set] : pin_result_map) {
      de_task.get_net_result_map().try_emplace(net_idx);
      for (Segment<LayerCoord>* segment : segment_set) {
        addResultToDETask(de_task, net_idx, segment);
      }
    }
  }
  for (PATask& pa_task : pa_box.get_pa_task_list()) {
    for (Segment<LayerCoord>& segment : pa_box.get_curr_result().get_task_result_list()[pa_task.get_task_idx()].get_segment_list()) {
      addResultToDETask(de_task, pa_task.get_net_idx(), &segment);
    }
  }
  for (auto& [net_idx, pin_patch_map] : pa_box.get_net_pin_env_patch_map()) {
    for (auto& [pin_idx, patch_set] : pin_patch_map) {
      de_task.get_net_patch_map().try_emplace(net_idx);
      for (EXTLayerRect* patch : patch_set) {
        addPatchToDETask(de_task, net_idx, patch);
      }
    }
  }
  PATask* curr_task = pa_box.get_patch_state().get_curr_patch_task();
  for (PATask& pa_task : pa_box.get_pa_task_list()) {
    auto& patch_list = pa_box.get_curr_result().get_task_result_list()[pa_task.get_task_idx()].get_patch_list();
    auto& checked_patch_list = pa_task.get_task_idx() == curr_task->get_task_idx() ? pa_box.get_patch_state().get_routing_patch_list() : patch_list;
    for (EXTLayerRect& patch : checked_patch_list) {
      addPatchToDETask(de_task, pa_task.get_net_idx(), &patch);
    }
  }
  for (PATask& pa_task : pa_box.get_pa_task_list()) {
    de_task.get_need_checked_net_set().insert(pa_task.get_net_idx());
  }
  buildCheckedNetSet(de_task);
  return de_task;
}

std::vector<Violation> PinAccessor::getRouteViolationList(DETask& route_task, DETask& ap_via_task)
{
  route_task.set_proc_type(DEProcType::kGet);
  route_task.set_net_type(DENetType::kRouteHybrid);
  std::vector<Violation> violation_list = RTDE.getViolationList(route_task);

  // Both views use the same fixed geometry, but AP-via-only must exclude all patches and other results.
  ap_via_task.set_proc_type(DEProcType::kGet);
  ap_via_task.set_net_type(DENetType::kRouteHybrid);
  ap_via_task.set_top_name(route_task.get_top_name());
  ap_via_task.set_env_shape_list(std::move(route_task.get_env_shape_list()));
  ap_via_task.set_net_pin_shape_map(std::move(route_task.get_net_pin_shape_map()));
  ap_via_task.set_check_type_set(route_task.get_check_type_set());
  ap_via_task.set_check_region_list(route_task.get_check_region_list());
  ap_via_task.set_skip_single_net_violation(true);
  std::vector<Violation> ap_violation_list = RTDE.getViolationList(ap_via_task);
  violation_list.insert(violation_list.end(), std::make_move_iterator(ap_violation_list.begin()), std::make_move_iterator(ap_violation_list.end()));
  return violation_list;
}

std::vector<Violation> PinAccessor::getRouteViolationList(PABox& pa_box)
{
  DETask route_task;
  DETask ap_via_task;
  route_task.set_top_name(RTUTIL.getString("pa_box_", pa_box.get_pa_box_id().get_x(), "_", pa_box.get_pa_box_id().get_y()));
  buildFixedDETask(route_task, pa_box.get_fixed_geometry());
  buildCheckedNetSet(route_task);
  for (PATask& pa_task : pa_box.get_pa_task_list()) {
    route_task.get_need_checked_net_set().insert(pa_task.get_net_idx());
  }
  ap_via_task.set_need_checked_net_set(route_task.get_need_checked_net_set());

  for (auto& [net_idx, pin_result_map] : pa_box.get_net_pin_env_result_map()) {
    for (auto& [pin_idx, segment_set] : pin_result_map) {
      auto& result_list = route_task.get_net_result_map()[net_idx];
      result_list.insert(result_list.end(), segment_set.begin(), segment_set.end());
    }
  }
  for (PATask& pa_task : pa_box.get_pa_task_list()) {
    int32_t net_idx = pa_task.get_net_idx();
    auto& segment_list = pa_box.get_curr_result().get_task_result_list()[pa_task.get_task_idx()].get_segment_list();
    auto& result_list = route_task.get_net_result_map()[net_idx];
    for (Segment<LayerCoord>& segment : segment_list) {
      result_list.push_back(&segment);
    }
    LayerCoord access_coord = getAccessCoord(&pa_task);
    auto& ap_result_list = ap_via_task.get_net_result_map()[net_idx];
    for (Segment<LayerCoord>& segment : segment_list) {
      if (isAPViaSegment(segment, access_coord)) {
        ap_result_list.push_back(&segment);
        break;
      }
    }
  }
  for (auto& [net_idx, pin_patch_map] : pa_box.get_net_pin_env_patch_map()) {
    for (auto& [pin_idx, patch_set] : pin_patch_map) {
      auto& patch_list = route_task.get_net_patch_map()[net_idx];
      patch_list.insert(patch_list.end(), patch_set.begin(), patch_set.end());
    }
  }
  for (PATask& pa_task : pa_box.get_pa_task_list()) {
    auto& result_patch_list = route_task.get_net_patch_map()[pa_task.get_net_idx()];
    for (EXTLayerRect& patch : pa_box.get_curr_result().get_task_result_list()[pa_task.get_task_idx()].get_patch_list()) {
      result_patch_list.push_back(&patch);
    }
  }
  buildCheckedNetSet(route_task);
  return getRouteViolationList(route_task, ap_via_task);
}

std::vector<Violation> PinAccessor::getFullRouteViolationList(PAModel& pa_model)
{
  auto& pa_net_list = pa_model.get_pa_net_list();
  const size_t net_count = pa_net_list.size();

  auto order_by_net = [](size_t bucket_count, auto visit, auto sample) {
    std::vector<size_t> offsets(bucket_count + 1, 0);
    visit([&](size_t bucket, const auto&) { ++offsets[bucket + 1]; });
    std::partial_sum(offsets.begin(), offsets.end(), offsets.begin());
    std::vector<size_t> next = offsets;
    std::vector<decltype(sample)> entries(offsets.back());
    visit([&](size_t bucket, const auto& entry) { entries[next[bucket]++] = entry; });
    return std::make_pair(std::move(offsets), std::move(entries));
  };

  std::vector<ids::Shape> env_shapes;
  {
    auto& fixed_rect_rtree_map = RTDM.getDatabase().get_type_layer_fixed_rect_rtree_map();
    auto visit_fixed = [&](auto emit) {
      for (bool is_routing : {false, true}) {
        for (const auto& [layer_idx, fixed_rect_rtree] : fixed_rect_rtree_map[is_routing]) {
          for (const auto& [rect, net_fixed_rect] : fixed_rect_rtree) {
            auto [net_idx, fixed_rect] = net_fixed_rect;
            // Bucket zero holds unowned geometry and the remaining buckets hold pins in net order.
            emit(net_idx + 1, PAFixedShape{net_idx, fixed_rect, is_routing});
          }
        }
      }
    };
    auto fixed = order_by_net(net_count + 1, visit_fixed, PAFixedShape{});
    const auto& entries = fixed.second;
    env_shapes.resize(entries.size());
#pragma omp parallel for schedule(static)
    for (size_t i = 0; i < entries.size(); i++) {
      const auto& [net_idx, rect, is_routing] = entries[i];
      env_shapes[i] = RTI.getIDSShape(net_idx, rect->getRealLayerRect(), is_routing);
    }
  }

  auto& pa_box_map = pa_model.get_pa_box_map();
  auto visit_boxes = [&](auto visit_box) {
    for (int32_t x = 0; x < pa_box_map.get_x_size(); x++) {
      for (int32_t y = 0; y < pa_box_map.get_y_size(); y++) {
        visit_box(pa_box_map[x][y]);
      }
    }
  };
  using PinRoute = std::pair<int32_t, std::vector<Segment<LayerCoord>>*>;
  auto [route_offsets, routes] = order_by_net(
      net_count,
      [&](auto emit) {
        visit_boxes([&](PABox& pa_box) {
          for (auto& [net_idx, pin_result_map] : pa_box.get_net_pin_own_result_map()) {
            for (auto& [pin_idx, segment_list] : pin_result_map) {
              emit(net_idx, PinRoute{pin_idx, &segment_list});
            }
          }
        });
      },
      PinRoute{});

  std::set<int32_t> checked_nets;
  for (PANet& pa_net : pa_net_list) {
    checked_nets.insert(checked_nets.end(), pa_net.get_net_idx());
  }
  auto check_routes = [&](bool ap_via_only) {
    constexpr size_t nets_per_chunk = 256;
    std::vector<std::vector<ids::Shape>> chunks((net_count + nets_per_chunk - 1) / nets_per_chunk);
#pragma omp parallel for schedule(dynamic, 1)
    for (size_t chunk_idx = 0; chunk_idx < chunks.size(); chunk_idx++) {
      auto& shapes = chunks[chunk_idx];
      size_t end_net = std::min((chunk_idx + 1) * nets_per_chunk, net_count);
      for (size_t net_idx = chunk_idx * nets_per_chunk; net_idx < end_net; net_idx++) {
        for (size_t i = route_offsets[net_idx]; i < route_offsets[net_idx + 1]; i++) {
          const auto& [pin_idx, segment_list] = routes[i];
          if (ap_via_only) {
            AccessPoint& access_point = pa_net_list[net_idx].get_pa_pin_list()[pin_idx].get_access_point();
            if (access_point.get_real_coord() == PlanarCoord(-1, -1) || access_point.get_layer_idx() < 0) {
              RTLOG.error(Loc::current(), "The pin access point is invalid!");
            }
            LayerCoord access_coord = access_point.getRealLayerCoord();
            for (auto& segment : *segment_list) {
              if (isAPViaSegment(segment, access_coord)) {
                RTI.appendIDSShapes(static_cast<int32_t>(net_idx), segment, shapes);
                break;
              }
            }
          } else {
            for (auto& segment : *segment_list) {
              RTI.appendIDSShapes(static_cast<int32_t>(net_idx), segment, shapes);
            }
          }
        }
      }
    }

    using Patch = std::pair<int32_t, EXTLayerRect*>;
    std::vector<Patch> patches;
    if (!ap_via_only) {
      patches = order_by_net(
          net_count,
          [&](auto emit) {
            visit_boxes([&](PABox& pa_box) {
              for (auto& [net_idx, pin_patch_map] : pa_box.get_net_pin_own_patch_map()) {
                for (auto& [pin_idx, patch_list] : pin_patch_map) {
                  for (EXTLayerRect& patch : patch_list) {
                    emit(net_idx, Patch{net_idx, &patch});
                  }
                }
              }
            });
          },
          Patch{}).second;
    }

    std::vector<size_t> shape_offsets(chunks.size() + 1, 0);
    for (size_t i = 0; i < chunks.size(); i++) {
      shape_offsets[i + 1] = shape_offsets[i] + chunks[i].size();
    }
    std::vector<ids::Shape> result_shapes(shape_offsets.back() + patches.size());
#pragma omp parallel for schedule(dynamic, 1)
    for (size_t i = 0; i < chunks.size(); i++) {
      std::move(chunks[i].begin(), chunks[i].end(), result_shapes.begin() + shape_offsets[i]);
      std::vector<ids::Shape>().swap(chunks[i]);
    }
#pragma omp parallel for schedule(static)
    for (size_t i = 0; i < patches.size(); i++) {
      const auto& [net_idx, patch] = patches[i];
      result_shapes[shape_offsets.back() + i] = RTI.getIDSShape(net_idx, patch->getRealLayerRect(), true);
    }
    return RTDE.getViolationList(env_shapes, result_shapes, checked_nets, {}, {}, DEProcType::kGet, DENetType::kRouteHybrid, nullptr, ap_via_only);
  };

  std::vector<Violation> violation_list = check_routes(false);
  std::vector<Violation> ap_violation_list = check_routes(true);
  violation_list.insert(violation_list.end(), std::make_move_iterator(ap_violation_list.begin()), std::make_move_iterator(ap_violation_list.end()));
  return violation_list;
}

std::vector<Violation> PinAccessor::getDirtyRouteViolationList(PAModel& pa_model, PABox& pa_box)
{
  DETask route_task;
  DETask ap_via_task;
  route_task.set_top_name(RTUTIL.getString("pa_box_", pa_box.get_pa_box_id().get_x(), "_", pa_box.get_pa_box_id().get_y(), "_dirty"));
  buildFixedDETask(route_task, RTDM.getTypeLayerNetFixedRectMap(pa_box.get_box_rect()));
  buildCheckedNetSet(route_task);
  for (auto& [net_idx, pin_result_map] : pa_box.get_net_pin_env_result_map()) {
    route_task.get_need_checked_net_set().insert(net_idx);
    for (auto& [pin_idx, segment_set] : pin_result_map) {
      for (Segment<LayerCoord>* segment : segment_set) {
        route_task.get_net_result_map()[net_idx].push_back(segment);
      }
      AccessPoint& access_point = pa_model.get_pa_net_list()[net_idx].get_pa_pin_list()[pin_idx].get_access_point();
      if (access_point.get_real_coord() == PlanarCoord(-1, -1) || access_point.get_layer_idx() < 0) {
        RTLOG.error(Loc::current(), "The environment pin access point is invalid!");
      }
      LayerCoord access_coord = access_point.getRealLayerCoord();
      for (Segment<LayerCoord>* segment : segment_set) {
        if (isAPViaSegment(*segment, access_coord)) {
          ap_via_task.get_net_result_map()[net_idx].push_back(segment);
          break;
        }
      }
    }
  }
  ap_via_task.set_need_checked_net_set(route_task.get_need_checked_net_set());
  for (auto& [net_idx, pin_patch_map] : pa_box.get_net_pin_env_patch_map()) {
    route_task.get_need_checked_net_set().insert(net_idx);
    for (auto& [pin_idx, patch_set] : pin_patch_map) {
      for (EXTLayerRect* patch : patch_set) {
        route_task.get_net_patch_map()[net_idx].push_back(patch);
      }
    }
  }
  for (RoutingLayer& routing_layer : RTDM.getDatabase().get_routing_layer_list()) {
    route_task.get_check_region_list().emplace_back(pa_box.get_box_rect().get_real_rect(), routing_layer.get_layer_idx());
  }
  std::vector<Violation> owned_violation_list;
  for (Violation& violation : getRouteViolationList(route_task, ap_via_task)) {
    PABoxId owner_box_id = getPABoxId(pa_model, violation.get_violation_shape().get_real_rect().getMidPoint());
    if (owner_box_id.get_x() == pa_box.get_pa_box_id().get_x() && owner_box_id.get_y() == pa_box.get_pa_box_id().get_y()) {
      owned_violation_list.push_back(std::move(violation));
    }
  }
  return owned_violation_list;
}

// Summary and output.

void PinAccessor::updateSummary(PAModel& pa_model)
{
  int32_t micron_dbu = RTDM.getDatabase().get_micron_dbu();
  std::vector<std::vector<ViaMaster>>& layer_via_master_list = RTDM.getDatabase().get_layer_via_master_list();
  Summary& summary = RTDM.getDatabase().get_summary();

  std::map<int32_t, double>& routing_wire_length_map = summary.iter_pa_summary_map[pa_model.get_iter()].routing_wire_length_map;
  double& total_wire_length = summary.iter_pa_summary_map[pa_model.get_iter()].total_wire_length;
  std::map<int32_t, int32_t>& cut_via_num_map = summary.iter_pa_summary_map[pa_model.get_iter()].cut_via_num_map;
  int32_t& total_via_num = summary.iter_pa_summary_map[pa_model.get_iter()].total_via_num;
  std::map<int32_t, int32_t>& routing_patch_num_map = summary.iter_pa_summary_map[pa_model.get_iter()].routing_patch_num_map;
  int32_t& total_patch_num = summary.iter_pa_summary_map[pa_model.get_iter()].total_patch_num;
  std::map<int32_t, int32_t>& routing_violation_num_map = summary.iter_pa_summary_map[pa_model.get_iter()].routing_violation_num_map;
  int32_t& total_violation_num = summary.iter_pa_summary_map[pa_model.get_iter()].total_violation_num;

  routing_wire_length_map.clear();
  total_wire_length = 0;
  cut_via_num_map.clear();
  total_via_num = 0;
  routing_patch_num_map.clear();
  total_patch_num = 0;
  routing_violation_num_map.clear();
  total_violation_num = 0;

  for (auto& pin_results : pa_model.get_net_pin_access_results()) {
    for (auto& segment_list : pin_results) {
      for (Segment<LayerCoord>& segment : segment_list) {
        LayerCoord& first_coord = segment.get_first();
        int32_t first_layer_idx = first_coord.get_layer_idx();
        LayerCoord& second_coord = segment.get_second();
        int32_t second_layer_idx = second_coord.get_layer_idx();

        if (first_layer_idx == second_layer_idx) {
          double wire_length = RTUTIL.getManhattanDistance(first_coord, second_coord) / 1.0 / micron_dbu;
          routing_wire_length_map[first_layer_idx] += wire_length;
          total_wire_length += wire_length;
        } else {
          RTUTIL.swapByASC(first_layer_idx, second_layer_idx);
          for (int32_t layer_idx = first_layer_idx; layer_idx < second_layer_idx; layer_idx++) {
            cut_via_num_map[layer_via_master_list[layer_idx].front().get_cut_layer_idx()]++;
            total_via_num++;
          }
        }
      }
    }
  }
  for (auto& [net_idx, pin_access_patch_map] : pa_model.get_net_pin_access_patch_map()) {
    for (auto& [pin_idx, patch_list] : pin_access_patch_map) {
      for (EXTLayerRect& patch : patch_list) {
        routing_patch_num_map[patch.get_layer_idx()]++;
        total_patch_num++;
      }
    }
  }
  for (Violation& violation : pa_model.get_route_violation_list()) {
    routing_violation_num_map[violation.get_violation_shape().get_layer_idx()]++;
    total_violation_num++;
  }
}

void PinAccessor::printSummary(PAModel& pa_model)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  std::vector<CutLayer>& cut_layer_list = RTDM.getDatabase().get_cut_layer_list();
  Summary& summary = RTDM.getDatabase().get_summary();

  std::map<int32_t, double>& routing_wire_length_map = summary.iter_pa_summary_map[pa_model.get_iter()].routing_wire_length_map;
  double& total_wire_length = summary.iter_pa_summary_map[pa_model.get_iter()].total_wire_length;
  std::map<int32_t, int32_t>& cut_via_num_map = summary.iter_pa_summary_map[pa_model.get_iter()].cut_via_num_map;
  int32_t& total_via_num = summary.iter_pa_summary_map[pa_model.get_iter()].total_via_num;
  std::map<int32_t, int32_t>& routing_patch_num_map = summary.iter_pa_summary_map[pa_model.get_iter()].routing_patch_num_map;
  int32_t& total_patch_num = summary.iter_pa_summary_map[pa_model.get_iter()].total_patch_num;
  std::map<int32_t, int32_t>& routing_violation_num_map = summary.iter_pa_summary_map[pa_model.get_iter()].routing_violation_num_map;
  int32_t& total_violation_num = summary.iter_pa_summary_map[pa_model.get_iter()].total_violation_num;

  fort::char_table routing_wire_length_map_table;
  {
    routing_wire_length_map_table.set_cell_text_align(fort::text_align::right);
    routing_wire_length_map_table << fort::header << "routing"
                                  << "wire_length"
                                  << "prop" << fort::endr;
    for (RoutingLayer& routing_layer : routing_layer_list) {
      routing_wire_length_map_table << routing_layer.get_layer_name() << routing_wire_length_map[routing_layer.get_layer_idx()]
                                    << RTUTIL.getPercentage(routing_wire_length_map[routing_layer.get_layer_idx()], total_wire_length) << fort::endr;
    }
    routing_wire_length_map_table << fort::header << "Total" << total_wire_length << RTUTIL.getPercentage(total_wire_length, total_wire_length) << fort::endr;
  }
  fort::char_table cut_via_num_map_table;
  {
    cut_via_num_map_table.set_cell_text_align(fort::text_align::right);
    cut_via_num_map_table << fort::header << "cut"
                          << "#via"
                          << "prop" << fort::endr;
    for (CutLayer& cut_layer : cut_layer_list) {
      cut_via_num_map_table << cut_layer.get_layer_name() << cut_via_num_map[cut_layer.get_layer_idx()]
                            << RTUTIL.getPercentage(cut_via_num_map[cut_layer.get_layer_idx()], total_via_num) << fort::endr;
    }
    cut_via_num_map_table << fort::header << "Total" << total_via_num << RTUTIL.getPercentage(total_via_num, total_via_num) << fort::endr;
  }
  fort::char_table routing_patch_num_map_table;
  {
    routing_patch_num_map_table.set_cell_text_align(fort::text_align::right);
    routing_patch_num_map_table << fort::header << "routing"
                                << "#patch"
                                << "prop" << fort::endr;
    for (RoutingLayer& routing_layer : routing_layer_list) {
      routing_patch_num_map_table << routing_layer.get_layer_name() << routing_patch_num_map[routing_layer.get_layer_idx()]
                                  << RTUTIL.getPercentage(routing_patch_num_map[routing_layer.get_layer_idx()], total_patch_num) << fort::endr;
    }
    routing_patch_num_map_table << fort::header << "Total" << total_patch_num << RTUTIL.getPercentage(total_patch_num, total_patch_num) << fort::endr;
  }
  fort::char_table routing_violation_num_map_table;
  {
    routing_violation_num_map_table.set_cell_text_align(fort::text_align::right);
    routing_violation_num_map_table << fort::header << "routing"
                                    << "#violation"
                                    << "prop" << fort::endr;
    for (RoutingLayer& routing_layer : routing_layer_list) {
      routing_violation_num_map_table << routing_layer.get_layer_name() << routing_violation_num_map[routing_layer.get_layer_idx()]
                                      << RTUTIL.getPercentage(routing_violation_num_map[routing_layer.get_layer_idx()], total_violation_num) << fort::endr;
    }
    routing_violation_num_map_table << fort::header << "Total" << total_violation_num << RTUTIL.getPercentage(total_violation_num, total_violation_num)
                                    << fort::endr;
  }
  RTUTIL.printTableList({routing_wire_length_map_table, cut_via_num_map_table, routing_patch_num_map_table});
  RTUTIL.printTableList({routing_violation_num_map_table});
}

void PinAccessor::outputNetCSV(PAModel& pa_model)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  Die& die = RTDM.getDatabase().get_die();
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  GridMap<PlanarRect>& gcell_map = RTDM.getDatabase().get_gcell_map();
  std::string& pa_temp_directory_path = RTDM.getConfig().pa_temp_directory_path;
  int32_t output_inter_result = RTDM.getConfig().output_inter_result;
  if (!output_inter_result) {
    return;
  }
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
  std::vector<GridMap<std::set<int32_t>>> layer_net_map(routing_layer_list.size());
  for (GridMap<std::set<int32_t>>& net_map : layer_net_map) {
    net_map.init(gcell_map.get_x_size(), gcell_map.get_y_size());
  }
  auto& access_results = pa_model.get_net_pin_access_results();
  for (int32_t net_idx = 0; net_idx < static_cast<int32_t>(access_results.size()); net_idx++) {
    for (auto& segment_list : access_results[net_idx]) {
      for (Segment<LayerCoord>& segment : segment_list) {
        int32_t first_layer_idx = segment.get_first().get_layer_idx();
        int32_t second_layer_idx = segment.get_second().get_layer_idx();
        RTUTIL.swapByASC(first_layer_idx, second_layer_idx);
        for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, segment)) {
          PlanarRect real_rect = RTUTIL.getEnlargedRect(net_shape, detection_distance);
          if (!RTUTIL.hasRegularRect(real_rect, die.get_real_rect())) {
            continue;
          }
          PlanarRect grid_rect = RTUTIL.getClosedGCellGridRect(RTUTIL.getRegularRect(real_rect, die.get_real_rect()), gcell_axis);
          for (int32_t x = grid_rect.get_ll_x(); x <= grid_rect.get_ur_x(); x++) {
            for (int32_t y = grid_rect.get_ll_y(); y <= grid_rect.get_ur_y(); y++) {
              for (int32_t layer_idx = first_layer_idx; layer_idx <= second_layer_idx; layer_idx++) {
                layer_net_map[layer_idx][x][y].insert(net_idx);
              }
            }
          }
        }
      }
    }
  }
  for (auto& [net_idx, pin_access_patch_map] : pa_model.get_net_pin_access_patch_map()) {
    for (auto& [pin_idx, patch_list] : pin_access_patch_map) {
      for (EXTLayerRect& patch : patch_list) {
        PlanarRect real_rect = RTUTIL.getEnlargedRect(patch.get_real_rect(), detection_distance);
        if (!RTUTIL.hasRegularRect(real_rect, die.get_real_rect())) {
          continue;
        }
        PlanarRect grid_rect = RTUTIL.getClosedGCellGridRect(RTUTIL.getRegularRect(real_rect, die.get_real_rect()), gcell_axis);
        for (int32_t x = grid_rect.get_ll_x(); x <= grid_rect.get_ur_x(); x++) {
          for (int32_t y = grid_rect.get_ll_y(); y <= grid_rect.get_ur_y(); y++) {
            layer_net_map[patch.get_layer_idx()][x][y].insert(net_idx);
          }
        }
      }
    }
  }
  for (RoutingLayer& routing_layer : routing_layer_list) {
    std::ofstream* net_csv_file
        = RTUTIL.getOutputFileStream(RTUTIL.getString(pa_temp_directory_path, "net_map_", routing_layer.get_layer_name(), "_", pa_model.get_iter(), ".csv"));
    GridMap<std::set<int32_t>>& net_map = layer_net_map[routing_layer.get_layer_idx()];
    for (int32_t y = net_map.get_y_size() - 1; y >= 0; y--) {
      for (int32_t x = 0; x < net_map.get_x_size(); x++) {
        RTUTIL.pushStream(net_csv_file, net_map[x][y].size(), ",");
      }
      RTUTIL.pushStream(net_csv_file, "\n");
    }
    RTUTIL.closeFileStream(net_csv_file);
  }
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void PinAccessor::outputViolationCSV(PAModel& pa_model)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  GridMap<PlanarRect>& gcell_map = RTDM.getDatabase().get_gcell_map();
  std::string& pa_temp_directory_path = RTDM.getConfig().pa_temp_directory_path;
  int32_t output_inter_result = RTDM.getConfig().output_inter_result;
  if (!output_inter_result) {
    return;
  }
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  std::vector<GridMap<int32_t>> layer_violation_map;
  layer_violation_map.resize(routing_layer_list.size());
  for (GridMap<int32_t>& violation_map : layer_violation_map) {
    violation_map.init(gcell_map.get_x_size(), gcell_map.get_y_size());
  }
  for (Violation& violation : pa_model.get_route_violation_list()) {
    EXTLayerRect& violation_shape = violation.get_violation_shape();
    PlanarRect& grid_rect = violation_shape.get_grid_rect();
    for (int32_t x = grid_rect.get_ll_x(); x <= grid_rect.get_ur_x(); x++) {
      for (int32_t y = grid_rect.get_ll_y(); y <= grid_rect.get_ur_y(); y++) {
        layer_violation_map[violation_shape.get_layer_idx()][x][y]++;
      }
    }
  }
  for (RoutingLayer& routing_layer : routing_layer_list) {
    std::ofstream* violation_csv_file = RTUTIL.getOutputFileStream(
        RTUTIL.getString(pa_temp_directory_path, "violation_map_", routing_layer.get_layer_name(), "_", pa_model.get_iter(), ".csv"));
    GridMap<int32_t>& violation_map = layer_violation_map[routing_layer.get_layer_idx()];
    for (int32_t y = violation_map.get_y_size() - 1; y >= 0; y--) {
      for (int32_t x = 0; x < violation_map.get_x_size(); x++) {
        RTUTIL.pushStream(violation_csv_file, violation_map[x][y], ",");
      }
      RTUTIL.pushStream(violation_csv_file, "\n");
    }
    RTUTIL.closeFileStream(violation_csv_file);
  }
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

// Debugging.

void PinAccessor::debugPlotPAModel(PAModel& pa_model, std::string flag)
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  Die& die = RTDM.getDatabase().get_die();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  std::string& pa_temp_directory_path = RTDM.getConfig().pa_temp_directory_path;

  int32_t point_size = 5;

  GPGDS gp_gds;

  // base_region
  {
    GPStruct base_region_struct("base_region");
    base_region_struct.push(GPBoundary(die.get_real_rect(), 0, 0));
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

  // track_axis_struct
  {
    GPStruct track_axis_struct("track_axis_struct");
    for (RoutingLayer& routing_layer : routing_layer_list) {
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
      std::map<int32_t, GPStruct> net_fixed_rect_struct_map;
      for (const auto& [rect, net_fixed_rect] : fixed_rect_rtree) {
        auto [net_idx, fixed_rect] = net_fixed_rect;
        auto struct_iter = net_fixed_rect_struct_map.try_emplace(net_idx, RTUTIL.getString("fixed_rect(net_", net_idx, ")")).first;
        int32_t gds_layer_idx = is_routing ? RTGP.getGDSIdxByRouting(layer_idx) : RTGP.getGDSIdxByCut(layer_idx);
        struct_iter->second.push(GPBoundary(fixed_rect->get_real_rect(), gds_layer_idx, static_cast<int32_t>(GPDataType::kShape)));
      }
      for (auto& [net_idx, fixed_rect_struct] : net_fixed_rect_struct_map) {
        gp_gds.addStruct(fixed_rect_struct);
      }
    }
  }

  // access_point
  for (PANet& pa_net : pa_model.get_pa_net_list()) {
    GPStruct access_point_struct(RTUTIL.getString("access_point(net_", pa_net.get_net_idx(), ")"));
    for (PAPin& pa_pin : pa_net.get_pa_pin_list()) {
      for (AccessPoint& access_point : pa_pin.get_access_point_list()) {
        access_point_struct.push(GPBoundary(RTUTIL.getEnlargedRect(access_point.get_real_coord(), point_size),
                                            RTGP.getGDSIdxByRouting(access_point.get_layer_idx()), static_cast<int32_t>(GPDataType::kAccessPoint)));
      }
    }
    gp_gds.addStruct(access_point_struct);
  }

  // access result
  auto& access_results = pa_model.get_net_pin_access_results();
  for (int32_t net_idx = 0; net_idx < static_cast<int32_t>(access_results.size()); net_idx++) {
    GPStruct access_result_struct(RTUTIL.getString("access_result(net_", net_idx, ")"));
    bool has_access_result = false;
    auto& pin_results = access_results[net_idx];
    auto& pin_list = pa_model.get_pa_net_list()[net_idx].get_pa_pin_list();
    for (size_t pin_idx = 0; pin_idx < pin_results.size(); pin_idx++) {
      auto& segment_list = pin_results[pin_idx];
      has_access_result |= !segment_list.empty() || pin_list[pin_idx].has_empty_access_result();
      for (Segment<LayerCoord>& segment : segment_list) {
        for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, segment)) {
          int32_t gds_layer_idx
              = net_shape.get_is_routing() ? RTGP.getGDSIdxByRouting(net_shape.get_layer_idx()) : RTGP.getGDSIdxByCut(net_shape.get_layer_idx());
          access_result_struct.push(GPBoundary(net_shape.get_rect(), gds_layer_idx, static_cast<int32_t>(GPDataType::kDetailedPath)));
        }
      }
    }
    if (has_access_result) {
      gp_gds.addStruct(access_result_struct);
    }
  }

  // access patch
  for (auto& [net_idx, pin_access_patch_map] : pa_model.get_net_pin_access_patch_map()) {
    GPStruct access_patch_struct(RTUTIL.getString("access_patch(net_", net_idx, ")"));
    for (auto& [pin_idx, patch_list] : pin_access_patch_map) {
      for (EXTLayerRect& patch : patch_list) {
        access_patch_struct.push(GPBoundary(patch.get_real_rect(), RTGP.getGDSIdxByRouting(patch.get_layer_idx()), static_cast<int32_t>(GPDataType::kPatch)));
      }
    }
    gp_gds.addStruct(access_patch_struct);
  }

  // violation
  {
    for (Violation& violation : pa_model.get_route_violation_list()) {
      GPStruct violation_struct(RTUTIL.getString("violation_", GetViolationTypeName()(violation.get_violation_type())));
      EXTLayerRect& violation_shape = violation.get_violation_shape();

      int32_t gds_layer_idx
          = violation.get_is_routing() ? RTGP.getGDSIdxByRouting(violation_shape.get_layer_idx()) : RTGP.getGDSIdxByCut(violation_shape.get_layer_idx());
      violation_struct.push(GPBoundary(violation_shape.get_real_rect(), gds_layer_idx, static_cast<int32_t>(GPDataType::kRouteViolation)));
      gp_gds.addStruct(violation_struct);
    }
  }

  std::string gds_file_path = RTUTIL.getString(pa_temp_directory_path, flag, "_pa_model.gds");
  RTGP.plot(gp_gds, gds_file_path);
}

void PinAccessor::debugPlotPABox(PABox& pa_box, std::string flag)
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  std::string& pa_temp_directory_path = RTDM.getConfig().pa_temp_directory_path;

  PlanarRect box_real_rect = pa_box.get_box_rect().get_real_rect();

  int32_t point_size = 5;

  GPGDS gp_gds;

  // base_region
  {
    GPStruct base_region_struct("base_region");
    base_region_struct.push(GPBoundary(box_real_rect, 0, 0));
    gp_gds.addStruct(base_region_struct);
  }

  // gcell_axis
  {
    GPStruct gcell_axis_struct("gcell_axis");
    for (int32_t x : RTUTIL.getScaleList(box_real_rect.get_ll_x(), box_real_rect.get_ur_x(), gcell_axis.get_x_grid_list())) {
      GPPath gp_path;
      gp_path.set_layer_idx(0);
      gp_path.set_data_type(1);
      gp_path.set_segment(x, box_real_rect.get_ll_y(), x, box_real_rect.get_ur_y());
      gcell_axis_struct.push(gp_path);
    }
    for (int32_t y : RTUTIL.getScaleList(box_real_rect.get_ll_y(), box_real_rect.get_ur_y(), gcell_axis.get_y_grid_list())) {
      GPPath gp_path;
      gp_path.set_layer_idx(0);
      gp_path.set_data_type(1);
      gp_path.set_segment(box_real_rect.get_ll_x(), y, box_real_rect.get_ur_x(), y);
      gcell_axis_struct.push(gp_path);
    }
    gp_gds.addStruct(gcell_axis_struct);
  }

  // box_track_axis
  {
    GPStruct box_track_axis_struct("box_track_axis");
    PlanarCoord& real_ll = box_real_rect.get_ll();
    PlanarCoord& real_ur = box_real_rect.get_ur();
    ScaleAxis& box_track_axis = pa_box.get_box_track_axis();
    std::vector<int32_t> x_list = RTUTIL.getScaleList(real_ll.get_x(), real_ur.get_x(), box_track_axis.get_x_grid_list());
    std::vector<int32_t> y_list = RTUTIL.getScaleList(real_ll.get_y(), real_ur.get_y(), box_track_axis.get_y_grid_list());
    for (int32_t layer_idx = 0; layer_idx < static_cast<int32_t>(routing_layer_list.size()); layer_idx++) {
      for (int32_t x : x_list) {
        GPPath gp_path;
        gp_path.set_data_type(static_cast<int32_t>(GPDataType::kAxis));
        gp_path.set_segment(x, real_ll.get_y(), x, real_ur.get_y());
        gp_path.set_layer_idx(RTGP.getGDSIdxByRouting(layer_idx));
        box_track_axis_struct.push(gp_path);
      }
      for (int32_t y : y_list) {
        GPPath gp_path;
        gp_path.set_data_type(static_cast<int32_t>(GPDataType::kAxis));
        gp_path.set_segment(real_ll.get_x(), y, real_ur.get_x(), y);
        gp_path.set_layer_idx(RTGP.getGDSIdxByRouting(layer_idx));
        box_track_axis_struct.push(gp_path);
      }
    }
    gp_gds.addStruct(box_track_axis_struct);
  }

  // fixed_rect
  {
    std::map<int32_t, GPStruct> net_fixed_rect_struct_map;
    for (const PAFixedShape& shape : pa_box.get_fixed_geometry().get_shape_list()) {
      auto [iter, inserted] = net_fixed_rect_struct_map.try_emplace(shape.net_idx, RTUTIL.getString("fixed_rect(net_", shape.net_idx, ")"));
      int32_t gds_layer_idx = shape.is_routing ? RTGP.getGDSIdxByRouting(shape.rect->get_layer_idx()) : RTGP.getGDSIdxByCut(shape.rect->get_layer_idx());
      iter->second.push(GPBoundary(shape.rect->get_real_rect(), gds_layer_idx, static_cast<int32_t>(GPDataType::kShape)));
    }
    for (auto& [net_idx, fixed_rect_struct] : net_fixed_rect_struct_map) {
      gp_gds.addStruct(fixed_rect_struct);
    }
  }

  // access_point
  for (auto& [net_idx, access_point_set] : pa_box.get_net_access_point_map()) {
    GPStruct access_point_struct(RTUTIL.getString("access_point(net_", net_idx, ")"));
    for (AccessPoint* access_point : access_point_set) {
      access_point_struct.push(GPBoundary(RTUTIL.getEnlargedRect(access_point->get_real_coord(), point_size),
                                          RTGP.getGDSIdxByRouting(access_point->get_layer_idx()), static_cast<int32_t>(GPDataType::kAccessPoint)));
    }
    gp_gds.addStruct(access_point_struct);
  }

  // access result
  for (auto& [net_idx, pin_access_result_map] : pa_box.get_net_pin_env_result_map()) {
    GPStruct access_result_struct(RTUTIL.getString("access_result(net_", net_idx, ")"));
    for (auto& [pin_idx, segment_set] : pin_access_result_map) {
      for (Segment<LayerCoord>* segment : segment_set) {
        for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, *segment)) {
          int32_t gds_layer_idx
              = net_shape.get_is_routing() ? RTGP.getGDSIdxByRouting(net_shape.get_layer_idx()) : RTGP.getGDSIdxByCut(net_shape.get_layer_idx());
          access_result_struct.push(GPBoundary(net_shape.get_rect(), gds_layer_idx, static_cast<int32_t>(GPDataType::kShape)));
        }
      }
    }
    gp_gds.addStruct(access_result_struct);
  }

  // access patch
  for (auto& [net_idx, pin_access_patch_map] : pa_box.get_net_pin_env_patch_map()) {
    GPStruct access_patch_struct(RTUTIL.getString("access_patch(net_", net_idx, ")"));
    for (auto& [pin_idx, patch_set] : pin_access_patch_map) {
      for (EXTLayerRect* patch : patch_set) {
        access_patch_struct.push(GPBoundary(patch->get_real_rect(), RTGP.getGDSIdxByRouting(patch->get_layer_idx()), static_cast<int32_t>(GPDataType::kShape)));
      }
    }
    gp_gds.addStruct(access_patch_struct);
  }

  // layer_node_map
  {
    std::vector<GridMap<PANode>>& layer_node_map = pa_box.get_layer_node_map();
    // pa_node_map
    {
      GPStruct pa_node_map_struct("pa_node_map");
      for (GridMap<PANode>& pa_node_map : layer_node_map) {
        for (int32_t grid_x = 0; grid_x < pa_node_map.get_x_size(); grid_x++) {
          for (int32_t grid_y = 0; grid_y < pa_node_map.get_y_size(); grid_y++) {
            PANode& pa_node = pa_node_map[grid_x][grid_y];
            PlanarRect real_rect = RTUTIL.getEnlargedRect(pa_node.get_planar_coord(), point_size);
            int32_t y_reduced_span = std::max(1, real_rect.getYSpan() / 12);
            int32_t y = real_rect.get_ur_y();

            GPBoundary gp_boundary;
            switch (pa_node.get_state()) {
              case PANodeState::kNone:
                gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kNone));
                break;
              case PANodeState::kOpen:
                gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kOpen));
                break;
              case PANodeState::kClose:
                gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kClose));
                break;
              default:
                RTLOG.error(Loc::current(), "The type is error!");
                break;
            }
            gp_boundary.set_rect(real_rect);
            gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(pa_node.get_layer_idx()));
            pa_node_map_struct.push(gp_boundary);

            int32_t gds_layer_idx = gp_boundary.get_layer_idx();
            int32_t text_type = static_cast<int32_t>(GPDataType::kInfo);
            y -= y_reduced_span;
            pa_node_map_struct.push(GPText(gds_layer_idx, text_type, GPTextPresentation::kLeftMiddle, PlanarCoord(real_rect.get_ll_x(), y),
                                           RTUTIL.getString("(", pa_node.get_x(), " , ", pa_node.get_y(), " , ", pa_node.get_layer_idx(), ")")));

            y -= y_reduced_span;
            pa_node_map_struct.push(GPText(gds_layer_idx, text_type, GPTextPresentation::kLeftMiddle, PlanarCoord(real_rect.get_ll_x(), y),
                                           RTUTIL.getString("(", grid_x, " , ", grid_y, " , ", pa_node.get_layer_idx(), ")")));

            y -= y_reduced_span;
            pa_node_map_struct.push(
                GPText(gds_layer_idx, text_type, GPTextPresentation::kLeftMiddle, PlanarCoord(real_rect.get_ll_x(), y), "orient_fixed_rect_map: "));

            if (!pa_node.get_orient_fixed_rect_set().empty()) {
              y -= y_reduced_span;
              std::string orient_fixed_rect_map_info_message = "--";
              for (auto& [orient, net_idx] : pa_node.get_orient_fixed_rect_set()) {
                orient_fixed_rect_map_info_message += RTUTIL.getString("(", GetOrientationName()(orient), ",", net_idx, ")");
              }
              pa_node_map_struct.push(GPText(gds_layer_idx, text_type, GPTextPresentation::kLeftMiddle, PlanarCoord(real_rect.get_ll_x(), y),
                                             std::move(orient_fixed_rect_map_info_message)));
            }

            y -= y_reduced_span;
            pa_node_map_struct.push(
                GPText(gds_layer_idx, text_type, GPTextPresentation::kLeftMiddle, PlanarCoord(real_rect.get_ll_x(), y), "orient_routed_rect_map: "));

            if (!pa_node.get_orient_routed_rect_map().empty()) {
              y -= y_reduced_span;
              std::string orient_routed_rect_map_info_message = "--";
              for (const auto& [orient_net, count] : pa_node.get_orient_routed_rect_map()) {
                auto [orient, net_idx] = orient_net;
                orient_routed_rect_map_info_message += RTUTIL.getString("(", GetOrientationName()(orient), ",", net_idx, ",", count, ")");
              }
              pa_node_map_struct.push(GPText(gds_layer_idx, text_type, GPTextPresentation::kLeftMiddle, PlanarCoord(real_rect.get_ll_x(), y),
                                             std::move(orient_routed_rect_map_info_message)));
            }

            y -= y_reduced_span;
            pa_node_map_struct.push(
                GPText(gds_layer_idx, text_type, GPTextPresentation::kLeftMiddle, PlanarCoord(real_rect.get_ll_x(), y), "orient_violation_number_map: "));

            if (pa_node.hasViolation()) {
              y -= y_reduced_span;
              std::string orient_violation_number_map_info_message = "--";
              for (Orientation orient : PANode::kOrientationList) {
                if (pa_node.getViolationNumber(orient) != 0) {
                  orient_violation_number_map_info_message += RTUTIL.getString("(", GetOrientationName()(orient), ",", true, ")");
                }
              }
              pa_node_map_struct.push(GPText(gds_layer_idx, text_type, GPTextPresentation::kLeftMiddle, PlanarCoord(real_rect.get_ll_x(), y),
                                             std::move(orient_violation_number_map_info_message)));
            }
          }
        }
      }
      gp_gds.addStruct(pa_node_map_struct);
    }

    // neighbor_map
    {
      GPStruct neighbor_map_struct("neighbor_map");
      for (GridMap<PANode>& pa_node_map : layer_node_map) {
        for (int32_t grid_x = 0; grid_x < pa_node_map.get_x_size(); grid_x++) {
          for (int32_t grid_y = 0; grid_y < pa_node_map.get_y_size(); grid_y++) {
            PANode& pa_node = pa_node_map[grid_x][grid_y];
            PlanarRect real_rect = RTUTIL.getEnlargedRect(pa_node.get_planar_coord(), point_size);

            int32_t ll_x = real_rect.get_ll_x();
            int32_t ll_y = real_rect.get_ll_y();
            int32_t ur_x = real_rect.get_ur_x();
            int32_t ur_y = real_rect.get_ur_y();
            int32_t mid_x = (ll_x + ur_x) / 2;
            int32_t mid_y = (ll_y + ur_y) / 2;
            int32_t x_reduced_span = (ur_x - ll_x) / 4;
            int32_t y_reduced_span = (ur_y - ll_y) / 4;

            for (Orientation orientation : PANode::kOrientationList) {
              if (pa_node.getNeighborNode(orientation) == nullptr) {
                continue;
              }
              GPPath gp_path;
              switch (orientation) {
                case Orientation::kEast:
                  gp_path.set_segment(ur_x - x_reduced_span, mid_y, ur_x, mid_y);
                  break;
                case Orientation::kSouth:
                  gp_path.set_segment(mid_x, ll_y, mid_x, ll_y + y_reduced_span);
                  break;
                case Orientation::kWest:
                  gp_path.set_segment(ll_x, mid_y, ll_x + x_reduced_span, mid_y);
                  break;
                case Orientation::kNorth:
                  gp_path.set_segment(mid_x, ur_y - y_reduced_span, mid_x, ur_y);
                  break;
                case Orientation::kAbove:
                  gp_path.set_segment(ur_x - x_reduced_span, ur_y - y_reduced_span, ur_x, ur_y);
                  break;
                case Orientation::kBelow:
                  gp_path.set_segment(ll_x, ll_y, ll_x + x_reduced_span, ll_y + y_reduced_span);
                  break;
                default:
                  RTLOG.error(Loc::current(), "The orientation is oblique!");
                  break;
              }
              gp_path.set_layer_idx(RTGP.getGDSIdxByRouting(pa_node.get_layer_idx()));
              gp_path.set_width(std::min(x_reduced_span, y_reduced_span) / 2);
              gp_path.set_data_type(static_cast<int32_t>(GPDataType::kNeighbor));
              neighbor_map_struct.push(gp_path);
            }
          }
        }
      }
      gp_gds.addStruct(neighbor_map_struct);
    }
  }

  // layer_shadow_map
  {
    std::vector<PAShadow>& layer_shadow_map = pa_box.get_layer_shadow_map();
    for (int32_t layer_idx = 0; layer_idx < static_cast<int32_t>(routing_layer_list.size()); layer_idx++) {
      PAShadow& pa_shadow = layer_shadow_map[layer_idx];

      std::map<int32_t, std::set<PlanarRect, CmpPlanarRectByXASC>> net_fixed_rect_map;
      for (const auto& [bg_rect, net_idx] : pa_shadow.get_fixed_rect_rtree()) {
        BGRectInt rect = bg_rect;
        net_fixed_rect_map[net_idx].insert(RTUTIL.convertToPlanarRect(rect));
      }
      for (const auto& [net_idx, rect_set] : net_fixed_rect_map) {
        GPStruct fixed_rect_struct(RTUTIL.getString("shadow_fixed_rect(net_", net_idx, ")"));
        for (const PlanarRect& rect : rect_set) {
          fixed_rect_struct.push(GPBoundary(rect, RTGP.getGDSIdxByRouting(layer_idx), static_cast<int32_t>(GPDataType::kShadow)));
        }
        gp_gds.addStruct(fixed_rect_struct);
      }

      for (const auto& [net_idx, rect_set] : pa_shadow.get_net_routed_rect_map()) {
        GPStruct routed_rect_struct(RTUTIL.getString("shadow_routed_rect(net_", net_idx, ")"));
        for (const auto& [rect, count] : rect_set) {
          (void) count;
          routed_rect_struct.push(GPBoundary(rect, RTGP.getGDSIdxByRouting(layer_idx), static_cast<int32_t>(GPDataType::kShadow)));
        }
        gp_gds.addStruct(routed_rect_struct);
      }
    }
  }

  // task
  for (int32_t task_idx : pa_box.get_task_order_list()) {
    PATask* pa_task = &pa_box.get_pa_task_list()[task_idx];
    GPStruct task_struct(RTUTIL.getString("task(net_", pa_task->get_net_idx(), ")"));

    for (const PAGroup& pa_group : pa_task->get_pa_group_list()) {
      for (const LayerCoord& coord : pa_group.get_coord_list()) {
        task_struct.push(
            GPBoundary(RTUTIL.getEnlargedRect(coord, point_size), RTGP.getGDSIdxByRouting(coord.get_layer_idx()), static_cast<int32_t>(GPDataType::kKey)));
      }
    }
    {
      // bounding_box
      task_struct.push(GPBoundary(pa_task->get_bounding_box(), 0, 2));
    }
    for (Segment<LayerCoord>& segment : pa_box.get_curr_result().get_task_result_list()[pa_task->get_task_idx()].get_segment_list()) {
      for (NetShape& net_shape : RTDM.getNetDetailedShapeList(pa_task->get_net_idx(), segment)) {
        int32_t gds_layer_idx
            = net_shape.get_is_routing() ? RTGP.getGDSIdxByRouting(net_shape.get_layer_idx()) : RTGP.getGDSIdxByCut(net_shape.get_layer_idx());
        task_struct.push(GPBoundary(net_shape.get_rect(), gds_layer_idx, static_cast<int32_t>(GPDataType::kDetailedPath)));
      }
    }
    for (EXTLayerRect& patch : pa_box.get_curr_result().get_task_result_list()[pa_task->get_task_idx()].get_patch_list()) {
      task_struct.push(GPBoundary(patch.get_real_rect(), RTGP.getGDSIdxByRouting(patch.get_layer_idx()), static_cast<int32_t>(GPDataType::kPatch)));
    }
    gp_gds.addStruct(task_struct);
  }

  // violation
  {
    for (Violation& violation : pa_box.get_curr_result().get_route_violation_list()) {
      GPStruct violation_struct(RTUTIL.getString("violation_", GetViolationTypeName()(violation.get_violation_type())));
      EXTLayerRect& violation_shape = violation.get_violation_shape();

      int32_t gds_layer_idx
          = violation.get_is_routing() ? RTGP.getGDSIdxByRouting(violation_shape.get_layer_idx()) : RTGP.getGDSIdxByCut(violation_shape.get_layer_idx());
      violation_struct.push(GPBoundary(violation_shape.get_real_rect(), gds_layer_idx, static_cast<int32_t>(GPDataType::kRouteViolation)));
      gp_gds.addStruct(violation_struct);
    }
    for (Violation& violation : pa_box.get_patch_state().get_patch_violation_list()) {
      GPStruct violation_struct(RTUTIL.getString("violation_", GetViolationTypeName()(violation.get_violation_type())));
      EXTLayerRect& violation_shape = violation.get_violation_shape();

      int32_t gds_layer_idx
          = violation.get_is_routing() ? RTGP.getGDSIdxByRouting(violation_shape.get_layer_idx()) : RTGP.getGDSIdxByCut(violation_shape.get_layer_idx());
      violation_struct.push(GPBoundary(violation_shape.get_real_rect(), gds_layer_idx, static_cast<int32_t>(GPDataType::kPatchViolation)));
      gp_gds.addStruct(violation_struct);
    }
  }

  std::string gds_file_path
      = RTUTIL.getString(pa_temp_directory_path, flag, "_pa_box_", pa_box.get_pa_box_id().get_x(), "_", pa_box.get_pa_box_id().get_y(), ".gds");
  RTGP.plot(gp_gds, gds_file_path);
}

}  // namespace irt
