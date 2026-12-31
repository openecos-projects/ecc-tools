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
#include "TrackAssigner.hpp"

#include "GDSPlotter.hpp"
#include "LayerCoord.hpp"
#include "Monitor.hpp"
#include "RTHeader.hpp"
#include "RTInterface.hpp"
#include "TAPanel.hpp"

namespace irt {

struct TrackAssigner::DetailedEnvironment
{
  using DetailedShape = std::pair<int32_t, LayerRect>;
  using DetailedRTree = bgi::rtree<std::pair<BGRectInt, int32_t>, bgi::quadratic<16>>;

  explicit DetailedEnvironment(size_t layer_num)
      : layer_result_shape_list(layer_num), layer_patch_shape_list(layer_num), layer_result_rtree_list(layer_num), layer_patch_rtree_list(layer_num)
  {
  }

  std::vector<std::vector<DetailedShape>> layer_result_shape_list;
  std::vector<std::vector<DetailedShape>> layer_patch_shape_list;
  std::vector<DetailedRTree> layer_result_rtree_list;
  std::vector<DetailedRTree> layer_patch_rtree_list;
};

// public

void TrackAssigner::initInst()
{
  if (_ta_instance == nullptr) {
    _ta_instance = new TrackAssigner();
  }
}

TrackAssigner& TrackAssigner::getInst()
{
  if (_ta_instance == nullptr) {
    RTLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_ta_instance;
}

void TrackAssigner::destroyInst()
{
  if (_ta_instance != nullptr) {
    delete _ta_instance;
    _ta_instance = nullptr;
  }
}

// function

void TrackAssigner::assign()
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");
  TAModel ta_model = initTAModel();
  // debugPlotTAModel(ta_model, "before");
  setTAComParam(ta_model);
  initTAPanelMap(ta_model);
  buildPanelSchedule(ta_model);
  splitDetailedResult(ta_model);
  assignTAPanelMap(ta_model);
  updateTAModel(ta_model);
  uploadTAModel(ta_model);
  // debugPlotTAModel(ta_model, "after");
  updateSummary(ta_model);
  printSummary(ta_model);
  outputNetCSV(ta_model);
  outputViolationCSV(ta_model);

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

// private

TrackAssigner* TrackAssigner::_ta_instance = nullptr;

TAModel TrackAssigner::initTAModel()
{
  std::vector<Net>& net_list = RTDM.getDatabase().get_net_list();

  TAModel ta_model;
  ta_model.set_ta_net_list(convertToTANetList(net_list));
  ta_model.get_net_detailed_result_map() = RTDM.getDatabase().get_net_detailed_result_map();
  ta_model.get_net_detailed_patch_map() = RTDM.getDatabase().get_net_detailed_patch_map();
  return ta_model;
}

std::vector<TANet> TrackAssigner::convertToTANetList(std::vector<Net>& net_list)
{
  std::vector<TANet> ta_net_list;
  ta_net_list.reserve(net_list.size());
  for (size_t i = 0; i < net_list.size(); i++) {
    ta_net_list.emplace_back(convertToTANet(net_list[i]));
  }
  return ta_net_list;
}

TANet TrackAssigner::convertToTANet(Net& net)
{
  TANet ta_net;
  ta_net.set_origin_net(&net);
  ta_net.set_net_idx(net.get_net_idx());
  ta_net.set_connect_type(net.get_connect_type());
  for (Pin& pin : net.get_pin_list()) {
    ta_net.get_ta_pin_list().emplace_back(pin);
  }
  return ta_net;
}

void TrackAssigner::setTAComParam(TAModel& ta_model)
{
  int32_t cost_unit = RTDM.getReferencePitch();
  double prefer_wire_unit = 1;
  double non_prefer_wire_unit = 2.5 * prefer_wire_unit;
  double fixed_rect_unit = 4 * non_prefer_wire_unit * cost_unit;
  double routed_rect_unit = 2 * non_prefer_wire_unit * cost_unit;
  double violation_unit = 4 * non_prefer_wire_unit * cost_unit;
  /**
   * prefer_wire_unit, schedule_interval, fixed_rect_unit, routed_rect_unit, violation_unit, max_routed_times
   */
  TAComParam ta_com_param(prefer_wire_unit, 3, fixed_rect_unit, routed_rect_unit, violation_unit, 3);
  RTLOG.info(Loc::current(), "prefer_wire_unit: ", ta_com_param.get_prefer_wire_unit());
  RTLOG.info(Loc::current(), "schedule_interval: ", ta_com_param.get_schedule_interval());
  RTLOG.info(Loc::current(), "fixed_rect_unit: ", ta_com_param.get_fixed_rect_unit());
  RTLOG.info(Loc::current(), "routed_rect_unit: ", ta_com_param.get_routed_rect_unit());
  RTLOG.info(Loc::current(), "violation_unit: ", ta_com_param.get_violation_unit());
  RTLOG.info(Loc::current(), "max_routed_times: ", ta_com_param.get_max_routed_times());
  ta_model.set_ta_com_param(ta_com_param);
}

void TrackAssigner::initTAPanelMap(TAModel& ta_model)
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  Die& die = RTDM.getDatabase().get_die();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();

  TAComParam& ta_com_param = ta_model.get_ta_com_param();
  std::vector<std::vector<TAPanel>>& layer_panel_list = ta_model.get_layer_panel_list();
  for (RoutingLayer& routing_layer : routing_layer_list) {
    std::vector<TAPanel> ta_panel_list;
    if (routing_layer.isPreferH()) {
      for (ScaleGrid& gcell_grid : gcell_axis.get_y_grid_list()) {
        for (int32_t line = gcell_grid.get_start_line(); line < gcell_grid.get_end_line(); line += gcell_grid.get_step_length()) {
          TAPanel ta_panel;
          EXTLayerRect ta_panel_rect;
          ta_panel_rect.set_real_ll(die.get_real_ll_x(), line);
          ta_panel_rect.set_real_ur(die.get_real_ur_x(), line + gcell_grid.get_step_length());
          ta_panel_rect.set_grid_rect(RTUTIL.getOpenGCellGridRect(ta_panel_rect.get_real_rect(), gcell_axis));
          ta_panel_rect.set_layer_idx(routing_layer.get_layer_idx());
          ta_panel.set_panel_rect(ta_panel_rect);
          TAPanelId ta_panel_id;
          ta_panel_id.set_layer_idx(routing_layer.get_layer_idx());
          ta_panel_id.set_panel_idx(static_cast<int32_t>(ta_panel_list.size()));
          ta_panel.set_ta_panel_id(ta_panel_id);
          ta_panel.set_ta_com_param(&ta_com_param);
          ta_panel_list.push_back(ta_panel);
        }
      }
    } else {
      for (ScaleGrid& gcell_grid : gcell_axis.get_x_grid_list()) {
        for (int32_t line = gcell_grid.get_start_line(); line < gcell_grid.get_end_line(); line += gcell_grid.get_step_length()) {
          TAPanel ta_panel;
          EXTLayerRect ta_panel_rect;
          ta_panel_rect.set_real_ll(line, die.get_real_ll_y());
          ta_panel_rect.set_real_ur(line + gcell_grid.get_step_length(), die.get_real_ur_y());
          ta_panel_rect.set_grid_rect(RTUTIL.getOpenGCellGridRect(ta_panel_rect.get_real_rect(), gcell_axis));
          ta_panel_rect.set_layer_idx(routing_layer.get_layer_idx());
          ta_panel.set_panel_rect(ta_panel_rect);
          TAPanelId ta_panel_id;
          ta_panel_id.set_layer_idx(routing_layer.get_layer_idx());
          ta_panel_id.set_panel_idx(static_cast<int32_t>(ta_panel_list.size()));
          ta_panel.set_ta_panel_id(ta_panel_id);
          ta_panel.set_ta_com_param(&ta_com_param);
          ta_panel_list.push_back(ta_panel);
        }
      }
    }
    layer_panel_list.push_back(ta_panel_list);
  }
}

void TrackAssigner::buildPanelSchedule(TAModel& ta_model)
{
  std::vector<std::vector<TAPanel>>& layer_panel_list = ta_model.get_layer_panel_list();
  int32_t schedule_interval = ta_model.get_ta_com_param().get_schedule_interval();

  std::vector<std::vector<TAPanelId>> ta_panel_id_list_list;
  for (int32_t layer_idx = 0; layer_idx < static_cast<int32_t>(layer_panel_list.size()); layer_idx++) {
    for (int32_t start_i = 0; start_i < schedule_interval; start_i++) {
      std::vector<TAPanelId> ta_panel_id_list;
      for (int32_t i = start_i; i < static_cast<int32_t>(layer_panel_list[layer_idx].size()); i += schedule_interval) {
        ta_panel_id_list.emplace_back(layer_idx, i);
      }
      ta_panel_id_list_list.push_back(ta_panel_id_list);
    }
  }
  ta_model.set_ta_panel_id_list_list(ta_panel_id_list_list);
}

TAPanelId TrackAssigner::getTAPanelId(const LayerCoord& coord)
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  RoutingLayer& routing_layer = RTDM.getDatabase().get_routing_layer_list()[coord.get_layer_idx()];
  int32_t panel_idx = routing_layer.isPreferH() ? RTUTIL.getGCellGridLB(coord.get_y(), gcell_axis.get_y_grid_list())
                                                : RTUTIL.getGCellGridLB(coord.get_x(), gcell_axis.get_x_grid_list());
  return TAPanelId(coord.get_layer_idx(), panel_idx);
}

void TrackAssigner::splitDetailedResult(TAModel& ta_model)
{
  std::vector<std::vector<TAPanel>>& layer_panel_list = ta_model.get_layer_panel_list();
  for (auto& [net_idx, segment_list] : ta_model.get_net_detailed_result_map()) {
    for (Segment<LayerCoord>& segment : segment_list) {
      TAPanelId owner_id = getTAPanelId(segment.get_first());
      layer_panel_list[owner_id.get_layer_idx()][owner_id.get_panel_idx()].get_net_owner_detailed_result_map()[net_idx].push_back(segment);
    }
  }
  ta_model.get_net_detailed_result_map().clear();
  for (auto& [net_idx, patch_list] : ta_model.get_net_detailed_patch_map()) {
    for (EXTLayerRect& patch : patch_list) {
      TAPanelId owner_id = getTAPanelId(LayerCoord(patch.get_real_rect().getMidPoint(), patch.get_layer_idx()));
      layer_panel_list[owner_id.get_layer_idx()][owner_id.get_panel_idx()].get_net_owner_detailed_patch_map()[net_idx].push_back(patch);
    }
  }
  ta_model.get_net_detailed_patch_map().clear();
}

void TrackAssigner::assignTAPanelMap(TAModel& ta_model)
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  DetailedEnvironment detailed_env = buildDetailedEnvironment(ta_model);
  size_t total_panel_num = 0;
  for (std::vector<TAPanelId>& ta_panel_id_list : ta_model.get_ta_panel_id_list_list()) {
    total_panel_num += ta_panel_id_list.size();
  }

  size_t assigned_panel_num = 0;
  for (std::vector<TAPanelId>& ta_panel_id_list : ta_model.get_ta_panel_id_list_list()) {
    Monitor stage_monitor;
    buildTAPanelEnvironment(ta_model, ta_panel_id_list, detailed_env);
    routeTAPanelList(ta_model, ta_panel_id_list);
    updateTAPanelEnvironment(ta_model, ta_panel_id_list, detailed_env);
    freeTAPanelList(ta_model, ta_panel_id_list);
    assigned_panel_num += ta_panel_id_list.size();
    RTLOG.info(Loc::current(), "Assigned ", assigned_panel_num, "/", total_panel_num, "(", RTUTIL.getPercentage(assigned_panel_num, total_panel_num),
               ") panels with ", getViolationNum(ta_model), " violations", stage_monitor.getStatsInfo());
  }

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

TrackAssigner::DetailedEnvironment TrackAssigner::buildDetailedEnvironment(TAModel& ta_model)
{
  std::vector<std::vector<TAPanel>>& layer_panel_list = ta_model.get_layer_panel_list();
  DetailedEnvironment detailed_env(layer_panel_list.size());
  {
    std::vector<TAPanel*> owner_panel_list;
    for (std::vector<TAPanel>& panel_list : layer_panel_list) {
      for (TAPanel& ta_panel : panel_list) {
        if (!ta_panel.get_net_owner_detailed_result_map().empty() || !ta_panel.get_net_owner_detailed_patch_map().empty()) {
          owner_panel_list.push_back(&ta_panel);
        }
      }
    }

    std::vector<std::vector<DetailedEnvironment::DetailedShape>> owner_result_shape_list(owner_panel_list.size());
    std::vector<std::vector<DetailedEnvironment::DetailedShape>> owner_patch_shape_list(owner_panel_list.size());
#pragma omp parallel for schedule(dynamic, 1)
    for (int32_t i = 0; i < static_cast<int32_t>(owner_panel_list.size()); i++) {
      for (auto& [net_idx, segment_list] : owner_panel_list[i]->get_net_owner_detailed_result_map()) {
        for (Segment<LayerCoord>& segment : segment_list) {
          for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, segment)) {
            if (net_shape.get_is_routing()) {
              owner_result_shape_list[i].emplace_back(net_idx, net_shape);
            }
          }
        }
      }
      for (auto& [net_idx, patch_list] : owner_panel_list[i]->get_net_owner_detailed_patch_map()) {
        for (EXTLayerRect& patch : patch_list) {
          owner_patch_shape_list[i].emplace_back(net_idx, patch.getRealLayerRect());
        }
      }
    }
    for (int32_t i = 0; i < static_cast<int32_t>(owner_panel_list.size()); i++) {
      for (auto& [net_idx, shape] : owner_result_shape_list[i]) {
        detailed_env.layer_result_shape_list[shape.get_layer_idx()].emplace_back(net_idx, shape);
      }
      for (auto& [net_idx, shape] : owner_patch_shape_list[i]) {
        detailed_env.layer_patch_shape_list[shape.get_layer_idx()].emplace_back(net_idx, shape);
      }
    }
  }

#pragma omp parallel for
  for (int32_t layer_idx = 0; layer_idx < static_cast<int32_t>(layer_panel_list.size()); layer_idx++) {
    std::vector<std::pair<BGRectInt, int32_t>> result_value_list;
    result_value_list.reserve(detailed_env.layer_result_shape_list[layer_idx].size());
    for (int32_t i = 0; i < static_cast<int32_t>(detailed_env.layer_result_shape_list[layer_idx].size()); i++) {
      result_value_list.emplace_back(RTUTIL.convertToBGRectInt(detailed_env.layer_result_shape_list[layer_idx][i].second), i);
    }
    detailed_env.layer_result_rtree_list[layer_idx] = DetailedEnvironment::DetailedRTree(result_value_list.begin(), result_value_list.end());
    std::vector<std::pair<BGRectInt, int32_t>> patch_value_list;
    patch_value_list.reserve(detailed_env.layer_patch_shape_list[layer_idx].size());
    for (int32_t i = 0; i < static_cast<int32_t>(detailed_env.layer_patch_shape_list[layer_idx].size()); i++) {
      patch_value_list.emplace_back(RTUTIL.convertToBGRectInt(detailed_env.layer_patch_shape_list[layer_idx][i].second), i);
    }
    detailed_env.layer_patch_rtree_list[layer_idx] = DetailedEnvironment::DetailedRTree(patch_value_list.begin(), patch_value_list.end());
  }

  return detailed_env;
}

void TrackAssigner::buildTAPanelEnvironment(TAModel& ta_model, const std::vector<TAPanelId>& ta_panel_id_list, DetailedEnvironment& detailed_env)
{
  std::vector<std::vector<TAPanel>>& layer_panel_list = ta_model.get_layer_panel_list();
  int32_t detection_distance = RTDM.getDatabase().get_detection_distance();

#pragma omp parallel for schedule(dynamic, 1)
  for (const TAPanelId& ta_panel_id : ta_panel_id_list) {
    TAPanel& ta_panel = layer_panel_list[ta_panel_id.get_layer_idx()][ta_panel_id.get_panel_idx()];
    int32_t layer_idx = ta_panel_id.get_layer_idx();
    BGRectInt query_rect = RTUTIL.convertToBGRectInt(RTUTIL.getEnlargedRect(ta_panel.get_panel_rect().get_real_rect(), detection_distance));
    std::vector<std::pair<BGRectInt, int32_t>> value_list;
    detailed_env.layer_result_rtree_list[layer_idx].query(bgi::intersects(query_rect), std::back_inserter(value_list));
    for (auto& [rect, shape_idx] : value_list) {
      auto& [net_idx, shape] = detailed_env.layer_result_shape_list[layer_idx][shape_idx];
      ta_panel.get_net_detailed_result_map()[net_idx].push_back(shape);
    }
    value_list.clear();
    detailed_env.layer_patch_rtree_list[layer_idx].query(bgi::intersects(query_rect), std::back_inserter(value_list));
    for (auto& [rect, shape_idx] : value_list) {
      auto& [net_idx, shape] = detailed_env.layer_patch_shape_list[layer_idx][shape_idx];
      ta_panel.get_net_detailed_patch_map()[net_idx].push_back(shape);
    }
    buildFixedRect(ta_panel);
    initTATaskList(ta_model, ta_panel);
  }

  for (const TAPanelId& ta_panel_id : ta_panel_id_list) {
    buildViolation(layer_panel_list[ta_panel_id.get_layer_idx()][ta_panel_id.get_panel_idx()]);
  }
}

void TrackAssigner::routeTAPanelList(TAModel& ta_model, const std::vector<TAPanelId>& ta_panel_id_list)
{
  std::vector<std::vector<TAPanel>>& layer_panel_list = ta_model.get_layer_panel_list();
#pragma omp parallel for schedule(dynamic, 1)
  for (const TAPanelId& ta_panel_id : ta_panel_id_list) {
    TAPanel& ta_panel = layer_panel_list[ta_panel_id.get_layer_idx()][ta_panel_id.get_panel_idx()];
    if (!needRouting(ta_panel)) {
      continue;
    }
    buildPanelTrackAxis(ta_panel);
    buildTANodeMap(ta_panel);
    buildTANodeNeighbor(ta_panel);
    buildOrientNetMap(ta_panel);
    // debugCheckTAPanel(ta_panel);
    // debugPlotTAPanel(ta_panel, "before");
    routeTAPanel(ta_panel);
    // debugPlotTAPanel(ta_panel, "after");
    updateTAPanel(ta_panel);
  }
}

void TrackAssigner::updateTAPanelEnvironment(TAModel& ta_model, const std::vector<TAPanelId>& ta_panel_id_list, DetailedEnvironment& detailed_env)
{
  std::vector<std::vector<TAPanel>>& layer_panel_list = ta_model.get_layer_panel_list();
  for (const TAPanelId& ta_panel_id : ta_panel_id_list) {
    TAPanel& ta_panel = layer_panel_list[ta_panel_id.get_layer_idx()][ta_panel_id.get_panel_idx()];
    uploadViolation(ta_panel);
    for (auto& [net_idx, shape] : ta_panel.get_detailed_result_update_list()) {
      int32_t layer_idx = shape.get_layer_idx();
      auto shape_idx = static_cast<int32_t>(detailed_env.layer_result_shape_list[layer_idx].size());
      BGRectInt bg_rect = RTUTIL.convertToBGRectInt(shape);
      detailed_env.layer_result_shape_list[layer_idx].emplace_back(net_idx, shape);
      detailed_env.layer_result_rtree_list[layer_idx].insert(std::make_pair(bg_rect, shape_idx));
    }
  }
}

void TrackAssigner::freeTAPanelList(TAModel& ta_model, const std::vector<TAPanelId>& ta_panel_id_list)
{
  std::vector<std::vector<TAPanel>>& layer_panel_list = ta_model.get_layer_panel_list();
#pragma omp parallel for
  for (const TAPanelId& ta_panel_id : ta_panel_id_list) {
    freeTAPanel(layer_panel_list[ta_panel_id.get_layer_idx()][ta_panel_id.get_panel_idx()]);
  }
}

void TrackAssigner::buildFixedRect(TAPanel& ta_panel)
{
  ta_panel.set_net_fixed_rect_map(RTDM.getNetFixedRectMap(true, ta_panel.get_panel_rect()));
}

void TrackAssigner::initTATaskList(TAModel& ta_model, TAPanel& ta_panel)
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();

  std::vector<TANet>& ta_net_list = ta_model.get_ta_net_list();
  std::vector<TATask*>& ta_task_list = ta_panel.get_ta_task_list();
  RegionRoute& region_route = RTDM.getDatabase().get_region_route();

  for (auto& [net_idx, segment_set] : RTDM.getNetGlobalResultMap(ta_panel.get_panel_rect())) {
    if (!region_route.isActiveNet(net_idx)) {
      continue;
    }
    TANet& ta_net = ta_net_list[net_idx];
    for (Segment<LayerCoord>& segment_value : segment_set) {
      Segment<LayerCoord>* segment = &segment_value;
      LayerCoord& first_coord = segment->get_first();
      LayerCoord& second_coord = segment->get_second();
      if (first_coord.get_layer_idx() != second_coord.get_layer_idx()) {
        continue;
      }
      if (first_coord.get_layer_idx() != ta_panel.get_ta_panel_id().get_layer_idx()) {
        continue;
      }
      PlanarRect ll_rect = RTUTIL.getRealRectByGCell(first_coord, gcell_axis);
      PlanarRect ur_rect = RTUTIL.getRealRectByGCell(second_coord, gcell_axis);
      int32_t layer_idx = first_coord.get_layer_idx();

      RoutingLayer& routing_layer = routing_layer_list[layer_idx];
      std::vector<ScaleGrid>& x_track_grid_list = routing_layer.getXTrackGridList();
      std::vector<ScaleGrid>& y_track_grid_list = routing_layer.getYTrackGridList();

      std::vector<TAGroup> ta_group_list(2);
      if (RTUTIL.isHorizontal(first_coord, second_coord)) {
        RTUTIL.swapByCMP(ll_rect, ur_rect, [](PlanarRect& a, PlanarRect& b) { return CmpPlanarCoordByXASC()(a.getMidPoint(), b.getMidPoint()); });
        std::vector<int32_t> ll_scale_list = RTUTIL.getScaleList(ll_rect.get_ll_x(), ll_rect.get_ur_x(), x_track_grid_list);
        std::vector<int32_t> ur_scale_list = RTUTIL.getScaleList(ur_rect.get_ll_x(), ur_rect.get_ur_x(), x_track_grid_list);
        const auto endpoints = RTUTIL.getTrackEndpoints(ll_scale_list, ur_scale_list);
        if (!endpoints)
          continue;
        const auto [ll_x, ur_x] = *endpoints;
        for (int32_t y : RTUTIL.getScaleList(ll_rect.get_ll_y(), ll_rect.get_ur_y(), y_track_grid_list)) {
          ta_group_list.front().get_coord_list().emplace_back(ll_x, y, layer_idx);
          ta_group_list.back().get_coord_list().emplace_back(ur_x, y, layer_idx);
        }
      } else if (RTUTIL.isVertical(first_coord, second_coord)) {
        RTUTIL.swapByCMP(ll_rect, ur_rect, [](PlanarRect& a, PlanarRect& b) { return CmpPlanarCoordByYASC()(a.getMidPoint(), b.getMidPoint()); });
        std::vector<int32_t> ll_scale_list = RTUTIL.getScaleList(ll_rect.get_ll_y(), ll_rect.get_ur_y(), y_track_grid_list);
        std::vector<int32_t> ur_scale_list = RTUTIL.getScaleList(ur_rect.get_ll_y(), ur_rect.get_ur_y(), y_track_grid_list);
        const auto endpoints = RTUTIL.getTrackEndpoints(ll_scale_list, ur_scale_list);
        if (!endpoints)
          continue;
        const auto [ll_y, ur_y] = *endpoints;
        for (int32_t x : RTUTIL.getScaleList(ll_rect.get_ll_x(), ll_rect.get_ur_x(), x_track_grid_list)) {
          ta_group_list.front().get_coord_list().emplace_back(x, ll_y, layer_idx);
          ta_group_list.back().get_coord_list().emplace_back(x, ur_y, layer_idx);
        }
      }
      if (ta_group_list.front().get_coord_list().empty() || ta_group_list.back().get_coord_list().empty())
        continue;
      TATask* ta_task = new TATask();
      ta_task->set_net_idx(ta_net.get_net_idx());
      ta_task->set_task_idx(static_cast<int32_t>(ta_task_list.size()));
      ta_task->set_connect_type(ta_net.get_connect_type());
      ta_task->set_ta_group_list(ta_group_list);
      {
        std::vector<PlanarCoord> coord_list;
        for (TAGroup& ta_group : ta_task->get_ta_group_list()) {
          for (LayerCoord& coord : ta_group.get_coord_list()) {
            coord_list.push_back(coord);
          }
        }
        ta_task->set_bounding_box(RTUTIL.getBoundingBox(coord_list));
      }
      ta_task->set_routed_times(0);
      ta_task_list.push_back(ta_task);
    }
  }
  std::ranges::sort(ta_task_list, CmpTATask());
}

void TrackAssigner::buildViolation(TAPanel& ta_panel)
{
  std::set<int32_t> need_checked_net_set;
  for (TATask* ta_task : ta_panel.get_ta_task_list()) {
    need_checked_net_set.insert(ta_task->get_net_idx());
  }
  for (const Violation& violation : RTDM.getViolationList(ta_panel.get_panel_rect())) {
    if (!violation.get_is_routing() || violation.get_violation_shape().get_layer_idx() != ta_panel.get_panel_rect().get_layer_idx()) {
      continue;
    }
    bool exist_checked_net = false;
    for (int32_t violation_net_idx : violation.get_violation_net_set()) {
      if (RTUTIL.exist(need_checked_net_set, violation_net_idx)) {
        exist_checked_net = true;
        break;
      }
    }
    if (exist_checked_net) {
      ta_panel.get_violation_list().push_back(violation);
      RTDM.updateViolationToRTree(ChangeType::kDel, violation);
    }
  }
}

bool TrackAssigner::needRouting(TAPanel& ta_panel)
{
  return !ta_panel.get_ta_task_list().empty();
}

void TrackAssigner::buildPanelTrackAxis(TAPanel& ta_panel)
{
  std::vector<int32_t> x_scale_list;
  std::vector<int32_t> y_scale_list;

  for (TATask* ta_task : ta_panel.get_ta_task_list()) {
    for (TAGroup& ta_group : ta_task->get_ta_group_list()) {
      for (LayerCoord& coord : ta_group.get_coord_list()) {
        x_scale_list.push_back(coord.get_x());
        y_scale_list.push_back(coord.get_y());
      }
    }
  }

  ScaleAxis& panel_track_axis = ta_panel.get_panel_track_axis();
  std::ranges::sort(x_scale_list);
  x_scale_list.erase(std::ranges::unique(x_scale_list).begin(), x_scale_list.end());
  panel_track_axis.set_x_grid_list(RTUTIL.makeScaleGridList(x_scale_list));
  std::ranges::sort(y_scale_list);
  y_scale_list.erase(std::ranges::unique(y_scale_list).begin(), y_scale_list.end());
  panel_track_axis.set_y_grid_list(RTUTIL.makeScaleGridList(y_scale_list));
}

void TrackAssigner::buildTANodeMap(TAPanel& ta_panel)
{
  PlanarCoord& real_ll = ta_panel.get_panel_rect().get_real_ll();
  PlanarCoord& real_ur = ta_panel.get_panel_rect().get_real_ur();
  ScaleAxis& panel_track_axis = ta_panel.get_panel_track_axis();
  std::vector<int32_t> x_list = RTUTIL.getScaleList(real_ll.get_x(), real_ur.get_x(), panel_track_axis.get_x_grid_list());
  std::vector<int32_t> y_list = RTUTIL.getScaleList(real_ll.get_y(), real_ur.get_y(), panel_track_axis.get_y_grid_list());

  GridMap<TANode>& ta_node_map = ta_panel.get_ta_node_map();
  ta_node_map.init(x_list.size(), y_list.size());
  for (size_t x = 0; x < x_list.size(); x++) {
    for (size_t y = 0; y < y_list.size(); y++) {
      TANode& ta_node = ta_node_map[x][y];
      ta_node.set_x(x_list[x]);
      ta_node.set_y(y_list[y]);
      ta_node.set_layer_idx(ta_panel.get_panel_rect().get_layer_idx());
    }
  }
}

void TrackAssigner::buildTANodeNeighbor(TAPanel& ta_panel)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();

  GridMap<TANode>& ta_node_map = ta_panel.get_ta_node_map();
  for (int32_t x = 0; x < ta_node_map.get_x_size(); x++) {
    for (int32_t y = 0; y < ta_node_map.get_y_size(); y++) {
      TANode& ta_node = ta_node_map[x][y];
      if (routing_layer_list[ta_panel.get_panel_rect().get_layer_idx()].isPreferH()) {
        if (x != 0) {
          ta_node.setNeighborNode(Orientation::kWest, &ta_node_map[x - 1][y]);
        }
        if (x != (ta_node_map.get_x_size() - 1)) {
          ta_node.setNeighborNode(Orientation::kEast, &ta_node_map[x + 1][y]);
        }
      } else {
        if (y != 0) {
          ta_node.setNeighborNode(Orientation::kSouth, &ta_node_map[x][y - 1]);
        }
        if (y != (ta_node_map.get_y_size() - 1)) {
          ta_node.setNeighborNode(Orientation::kNorth, &ta_node_map[x][y + 1]);
        }
      }
    }
  }
}

void TrackAssigner::buildOrientNetMap(TAPanel& ta_panel)
{
  for (auto& [net_idx, fixed_rect_set] : ta_panel.get_net_fixed_rect_map()) {
    for (EXTLayerRect* fixed_rect : fixed_rect_set) {
      updateFixedRectToGraph(ta_panel, ChangeType::kAdd, net_idx, fixed_rect, true);
    }
  }
  for (auto& [net_idx, rect_list] : ta_panel.get_net_detailed_result_map()) {
    for (LayerRect& rect : rect_list) {
      updateFixedRectToGraph(ta_panel, ChangeType::kAdd, net_idx, rect, true);
    }
  }
  for (auto& [net_idx, rect_list] : ta_panel.get_net_detailed_patch_map()) {
    for (LayerRect& rect : rect_list) {
      updateFixedRectToGraph(ta_panel, ChangeType::kAdd, net_idx, rect, true);
    }
  }
  for (Violation& violation : ta_panel.get_violation_list()) {
    addViolationToGraph(ta_panel, violation);
  }
}

void TrackAssigner::routeTAPanel(TAPanel& ta_panel)
{
  std::vector<TATask*> routing_task_list = initTaskSchedule(ta_panel);
  while (!routing_task_list.empty()) {
    for (TATask* routing_task : routing_task_list) {
      routeTATask(ta_panel, routing_task);
      routing_task->addRoutedTimes();
    }
    updateViolationList(ta_panel);
    updateTaskSchedule(ta_panel, routing_task_list);
  }
}

std::vector<TATask*> TrackAssigner::initTaskSchedule(TAPanel& ta_panel)
{
  std::vector<TATask*> ta_task_list;
  for (TATask* ta_task : ta_panel.get_ta_task_list()) {
    ta_task_list.push_back(ta_task);
  }
  return ta_task_list;
}

void TrackAssigner::routeTATask(TAPanel& ta_panel, TATask* ta_task)
{
  initSingleTask(ta_panel, ta_task);
  bool routed = true;
  while (!isConnectedAllEnd(ta_panel)) {
    routeSinglePath(ta_panel);
    if (ta_panel.get_path_head_node() == nullptr || ta_panel.get_end_node_list_idx() < 0) {
      RTLOG.warn(Loc::current(), "TrackAssigner open queue exhausted for net ", ta_task->get_net_idx(), " task ", ta_task->get_task_idx(),
                 "; skipping incomplete path.");
      resetSinglePath(ta_panel);
      routed = false;
      break;
    }
    updatePathResult(ta_panel);
    resetStartAndEnd(ta_panel);
    resetSinglePath(ta_panel);
  }
  if (routed) {
    updateTaskResult(ta_panel);
  }
  resetSingleTask(ta_panel);
}

void TrackAssigner::initSingleTask(TAPanel& ta_panel, TATask* ta_task)
{
  ScaleAxis& panel_track_axis = ta_panel.get_panel_track_axis();
  GridMap<TANode>& ta_node_map = ta_panel.get_ta_node_map();

  // single task
  ta_panel.set_curr_ta_task(ta_task);
  {
    std::vector<std::vector<TANode*>> node_list_list;
    std::vector<TAGroup>& ta_group_list = ta_task->get_ta_group_list();
    for (TAGroup& ta_group : ta_group_list) {
      std::vector<TANode*> node_list;
      for (LayerCoord& coord : ta_group.get_coord_list()) {
        if (!RTUTIL.existTrackGrid(coord, panel_track_axis)) {
          RTLOG.error(Loc::current(), "The coord can not find grid!");
        }
        PlanarCoord grid_coord = RTUTIL.getTrackGrid(coord, panel_track_axis);
        TANode& ta_node = ta_node_map[grid_coord.get_x()][grid_coord.get_y()];
        node_list.push_back(&ta_node);
      }
      node_list_list.push_back(node_list);
    }
    for (size_t i = 0; i < node_list_list.size(); i++) {
      if (i == 0) {
        ta_panel.get_start_node_list_list().push_back(node_list_list[i]);
      } else {
        ta_panel.get_end_node_list_list().push_back(node_list_list[i]);
      }
    }
  }
  ta_panel.get_path_node_list().clear();
  ta_panel.get_single_task_visited_node_list().clear();
  ta_panel.get_routing_segment_list().clear();
}

bool TrackAssigner::isConnectedAllEnd(TAPanel& ta_panel)
{
  return ta_panel.get_end_node_list_list().empty();
}

void TrackAssigner::routeSinglePath(TAPanel& ta_panel)
{
  initPathHead(ta_panel);
  while (!searchEnded(ta_panel)) {
    expandSearching(ta_panel);
    resetPathHead(ta_panel);
  }
}

void TrackAssigner::initPathHead(TAPanel& ta_panel)
{
  std::vector<std::vector<TANode*>>& start_node_list_list = ta_panel.get_start_node_list_list();
  std::vector<TANode*>& path_node_list = ta_panel.get_path_node_list();

  for (std::vector<TANode*>& start_node_list : start_node_list_list) {
    for (TANode* start_node : start_node_list) {
      start_node->set_estimated_cost(getEstimateCostToEnd(ta_panel, start_node));
      pushToOpenList(ta_panel, start_node);
    }
  }
  for (TANode* path_node : path_node_list) {
    path_node->set_estimated_cost(getEstimateCostToEnd(ta_panel, path_node));
    pushToOpenList(ta_panel, path_node);
  }
  resetPathHead(ta_panel);
}

bool TrackAssigner::searchEnded(TAPanel& ta_panel)
{
  std::vector<std::vector<TANode*>>& end_node_list_list = ta_panel.get_end_node_list_list();
  TANode* path_head_node = ta_panel.get_path_head_node();

  if (path_head_node == nullptr) {
    ta_panel.set_end_node_list_idx(-1);
    return true;
  }
  for (size_t i = 0; i < end_node_list_list.size(); i++) {
    for (TANode* end_node : end_node_list_list[i]) {
      if (path_head_node == end_node) {
        ta_panel.set_end_node_list_idx(static_cast<int32_t>(i));
        return true;
      }
    }
  }
  return false;
}

void TrackAssigner::expandSearching(TAPanel& ta_panel)
{
  OpenQueue<TANode>& open_queue = ta_panel.get_open_queue();
  TANode* path_head_node = ta_panel.get_path_head_node();

  for (Orientation orientation : TANode::kOrientationList) {
    TANode* neighbor_node = path_head_node->getNeighborNode(orientation);
    if (neighbor_node == nullptr) {
      continue;
    }
    if (!RTUTIL.isInside(ta_panel.get_curr_ta_task()->get_bounding_box(), *neighbor_node)) {
      continue;
    }
    if (neighbor_node->isClose()) {
      continue;
    }
    double known_cost = getKnownCost(ta_panel, path_head_node, neighbor_node);
    if (neighbor_node->isOpen() && known_cost < neighbor_node->get_known_cost()) {
      neighbor_node->set_known_cost(known_cost);
      neighbor_node->set_parent_node(path_head_node);
      open_queue.push(neighbor_node);
    } else if (neighbor_node->isNone()) {
      neighbor_node->set_known_cost(known_cost);
      neighbor_node->set_parent_node(path_head_node);
      neighbor_node->set_estimated_cost(getEstimateCostToEnd(ta_panel, neighbor_node));
      pushToOpenList(ta_panel, neighbor_node);
    }
  }
}

void TrackAssigner::resetPathHead(TAPanel& ta_panel)
{
  ta_panel.set_path_head_node(popFromOpenList(ta_panel));
}

void TrackAssigner::updatePathResult(TAPanel& ta_panel)
{
  if (ta_panel.get_path_head_node() == nullptr) {
    return;
  }
  for (Segment<LayerCoord>& routing_segment : getRoutingSegmentListByNode(ta_panel.get_path_head_node())) {
    ta_panel.get_routing_segment_list().push_back(routing_segment);
  }
}

std::vector<Segment<LayerCoord>> TrackAssigner::getRoutingSegmentListByNode(TANode* node)
{
  std::vector<Segment<LayerCoord>> routing_segment_list;
  if (node == nullptr) {
    return routing_segment_list;
  }

  TANode* curr_node = node;
  TANode* pre_node = curr_node->get_parent_node();

  if (pre_node == nullptr) {
    // 起点和终点重合
    return routing_segment_list;
  }
  Orientation curr_orientation = RTUTIL.getOrientation(*curr_node, *pre_node);
  while (pre_node->get_parent_node() != nullptr) {
    Orientation pre_orientation = RTUTIL.getOrientation(*pre_node, *pre_node->get_parent_node());
    if (curr_orientation != pre_orientation) {
      routing_segment_list.emplace_back(*curr_node, *pre_node);
      curr_orientation = pre_orientation;
      curr_node = pre_node;
    }
    pre_node = pre_node->get_parent_node();
  }
  routing_segment_list.emplace_back(*curr_node, *pre_node);

  return routing_segment_list;
}

void TrackAssigner::resetStartAndEnd(TAPanel& ta_panel)
{
  std::vector<std::vector<TANode*>>& start_node_list_list = ta_panel.get_start_node_list_list();
  std::vector<std::vector<TANode*>>& end_node_list_list = ta_panel.get_end_node_list_list();
  std::vector<TANode*>& path_node_list = ta_panel.get_path_node_list();
  TANode* path_head_node = ta_panel.get_path_head_node();
  int32_t end_node_list_idx = ta_panel.get_end_node_list_idx();
  if (path_head_node == nullptr || end_node_list_idx < 0 || end_node_list_idx >= static_cast<int32_t>(end_node_list_list.size())) {
    return;
  }

  // 对于抵达的终点pin,只保留到达的node
  end_node_list_list[end_node_list_idx].clear();
  end_node_list_list[end_node_list_idx].push_back(path_head_node);

  TANode* path_node = path_head_node->get_parent_node();
  if (path_node == nullptr) {
    // 起点和终点重合
    path_node = path_head_node;
  } else {
    // 起点和终点不重合
    while (path_node->get_parent_node() != nullptr) {
      path_node_list.push_back(path_node);
      path_node = path_node->get_parent_node();
    }
  }
  if (start_node_list_list.size() == 1) {
    start_node_list_list.front().clear();
    start_node_list_list.front().push_back(path_node);
  }
  start_node_list_list.push_back(end_node_list_list[end_node_list_idx]);
  end_node_list_list.erase(end_node_list_list.begin() + end_node_list_idx);
}

void TrackAssigner::resetSinglePath(TAPanel& ta_panel)
{
  ta_panel.get_open_queue().clear();
  std::vector<TANode*>& single_path_visited_node_list = ta_panel.get_single_path_visited_node_list();
  for (TANode* visited_node : single_path_visited_node_list) {
    visited_node->set_state(TANodeState::kNone);
    visited_node->set_parent_node(nullptr);
    visited_node->set_known_cost(0);
    visited_node->set_estimated_cost(0);
  }
  single_path_visited_node_list.clear();

  ta_panel.set_path_head_node(nullptr);
  ta_panel.set_end_node_list_idx(-1);
}

void TrackAssigner::updateTaskResult(TAPanel& ta_panel)
{
  std::vector<Segment<LayerCoord>> new_routing_segment_list = getRoutingSegmentList(ta_panel);

  int32_t curr_net_idx = ta_panel.get_curr_ta_task()->get_net_idx();
  int32_t curr_task_idx = ta_panel.get_curr_ta_task()->get_task_idx();
  std::vector<Segment<LayerCoord>>& routing_segment_list = ta_panel.get_net_task_detailed_result_map()[curr_net_idx][curr_task_idx];
  // 原结果从graph删除,由于task有对应net_idx,所以不需要在布线前进行删除也不会影响结果
  for (Segment<LayerCoord>& routing_segment : routing_segment_list) {
    updateRoutedRectToGraph(ta_panel, ChangeType::kDel, curr_net_idx, routing_segment);
  }
  routing_segment_list = new_routing_segment_list;
  // 新结果添加到graph
  for (Segment<LayerCoord>& routing_segment : routing_segment_list) {
    updateRoutedRectToGraph(ta_panel, ChangeType::kAdd, curr_net_idx, routing_segment);
  }
}

std::vector<Segment<LayerCoord>> TrackAssigner::getRoutingSegmentList(TAPanel& ta_panel)
{
  TATask* curr_ta_task = ta_panel.get_curr_ta_task();

  std::vector<LayerCoord> candidate_root_coord_list;
  std::map<LayerCoord, std::set<int32_t>, CmpLayerCoordByXASC> key_coord_pin_map;
  std::vector<TAGroup>& ta_group_list = curr_ta_task->get_ta_group_list();
  for (size_t i = 0; i < ta_group_list.size(); i++) {
    for (LayerCoord& coord : ta_group_list[i].get_coord_list()) {
      candidate_root_coord_list.push_back(coord);
      key_coord_pin_map[coord].insert(static_cast<int32_t>(i));
    }
  }
  MTree<LayerCoord> coord_tree = RTUTIL.getTreeByFullFlow(candidate_root_coord_list, ta_panel.get_routing_segment_list(), key_coord_pin_map);

  std::vector<Segment<LayerCoord>> routing_segment_list;
  for (Segment<TNode<LayerCoord>*>& coord_segment : RTUTIL.getSegListByTree(coord_tree)) {
    routing_segment_list.emplace_back(coord_segment.get_first()->value(), coord_segment.get_second()->value());
  }
  return routing_segment_list;
}

void TrackAssigner::resetSingleTask(TAPanel& ta_panel)
{
  ta_panel.set_curr_ta_task(nullptr);
  ta_panel.get_start_node_list_list().clear();
  ta_panel.get_end_node_list_list().clear();
  ta_panel.get_path_node_list().clear();
  ta_panel.get_single_task_visited_node_list().clear();
  ta_panel.get_routing_segment_list().clear();
}

// manager open list

void TrackAssigner::pushToOpenList(TAPanel& ta_panel, TANode* curr_node)
{
  OpenQueue<TANode>& open_queue = ta_panel.get_open_queue();
  std::vector<TANode*>& single_task_visited_node_list = ta_panel.get_single_task_visited_node_list();
  std::vector<TANode*>& single_path_visited_node_list = ta_panel.get_single_path_visited_node_list();

  open_queue.push(curr_node);
  curr_node->set_state(TANodeState::kOpen);
  single_task_visited_node_list.push_back(curr_node);
  single_path_visited_node_list.push_back(curr_node);
}

TANode* TrackAssigner::popFromOpenList(TAPanel& ta_panel)
{
  TANode* node = ta_panel.get_open_queue().pop();
  if (node != nullptr) {
    node->set_state(TANodeState::kClose);
  }
  return node;
}

// calculate known

double TrackAssigner::getKnownCost(TAPanel& ta_panel, TANode* start_node, TANode* end_node)
{
  Orientation orientation = RTUTIL.getOrientation(*start_node, *end_node);
  if (!TANode::isNeighborOrientation(orientation) || start_node->getNeighborNode(orientation) != end_node) {
    RTLOG.error(Loc::current(), "The neighbor not exist!");
  }

  double cost = 0;
  cost += start_node->get_known_cost();
  cost += getNodeCost(ta_panel, start_node, orientation);
  cost += getNodeCost(ta_panel, end_node, RTUTIL.getOppositeOrientation(orientation));
  cost += getKnownWireCost(ta_panel, start_node, end_node);
  cost += getKnownViaCost(ta_panel, start_node, end_node);
  return cost;
}

double TrackAssigner::getNodeCost(TAPanel& ta_panel, TANode* curr_node, Orientation orientation)
{
  double fixed_rect_unit = ta_panel.get_ta_com_param()->get_fixed_rect_unit();
  double routed_rect_unit = ta_panel.get_ta_com_param()->get_routed_rect_unit();
  double violation_unit = ta_panel.get_ta_com_param()->get_violation_unit();

  int32_t net_idx = ta_panel.get_curr_ta_task()->get_net_idx();

  double cost = 0;
  cost += curr_node->getFixedRectCost(net_idx, orientation, fixed_rect_unit);
  cost += curr_node->getRoutedRectCost(net_idx, orientation, routed_rect_unit);
  cost += curr_node->getViolationCost(orientation, violation_unit);
  return cost;
}

double TrackAssigner::getKnownWireCost(TAPanel& ta_panel, TANode* start_node, TANode* end_node)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  double prefer_wire_unit = ta_panel.get_ta_com_param()->get_prefer_wire_unit();

  double wire_cost = 0;
  if (start_node->get_layer_idx() == end_node->get_layer_idx()) {
    wire_cost += RTUTIL.getManhattanDistance(start_node->get_planar_coord(), end_node->get_planar_coord());

    RoutingLayer& routing_layer = routing_layer_list[start_node->get_layer_idx()];
    if (routing_layer.get_prefer_direction() == RTUTIL.getDirection(*start_node, *end_node)) {
      wire_cost *= prefer_wire_unit;
    }
  }
  return wire_cost;
}

double TrackAssigner::getKnownViaCost(TAPanel& ta_panel, TANode* start_node, TANode* end_node)
{
  return 0;
}

// calculate estimate

double TrackAssigner::getEstimateCostToEnd(TAPanel& ta_panel, TANode* curr_node)
{
  std::vector<std::vector<TANode*>>& end_node_list_list = ta_panel.get_end_node_list_list();

  double estimate_cost = DBL_MAX;
  for (std::vector<TANode*>& end_node_list : end_node_list_list) {
    for (TANode* end_node : end_node_list) {
      if (end_node->isClose()) {
        continue;
      }
      estimate_cost = std::min(estimate_cost, getEstimateCost(ta_panel, curr_node, end_node));
    }
  }
  return estimate_cost;
}

double TrackAssigner::getEstimateCost(TAPanel& ta_panel, TANode* start_node, TANode* end_node)
{
  double estimate_cost = 0;
  estimate_cost += getEstimateWireCost(ta_panel, start_node, end_node);
  estimate_cost += getEstimateViaCost(ta_panel, start_node, end_node);
  return estimate_cost;
}

double TrackAssigner::getEstimateWireCost(TAPanel& ta_panel, TANode* start_node, TANode* end_node)
{
  double prefer_wire_unit = ta_panel.get_ta_com_param()->get_prefer_wire_unit();

  double wire_cost = 0;
  wire_cost += RTUTIL.getManhattanDistance(start_node->get_planar_coord(), end_node->get_planar_coord());
  wire_cost *= prefer_wire_unit;
  return wire_cost;
}

double TrackAssigner::getEstimateViaCost(TAPanel& ta_panel, TANode* start_node, TANode* end_node)
{
  return 0;
}

void TrackAssigner::updateViolationList(TAPanel& ta_panel)
{
  ta_panel.get_violation_list().clear();
  for (Violation new_violation : getViolationList(ta_panel)) {
    if (!new_violation.get_is_routing() || new_violation.get_violation_shape().get_layer_idx() != ta_panel.get_panel_rect().get_layer_idx()) {
      continue;
    }
    if (!RTUTIL.isInside(ta_panel.get_panel_rect().get_real_rect(), new_violation.get_violation_shape().get_real_rect())) {
      continue;
    }
    ta_panel.get_violation_list().push_back(new_violation);
  }
  // 新结果添加到graph
  for (Violation& violation : ta_panel.get_violation_list()) {
    addViolationToGraph(ta_panel, violation);
  }
}

std::vector<Violation> TrackAssigner::getViolationList(TAPanel& ta_panel)
{
  std::map<int32_t, std::vector<PlanarRect>> env_net_rect_map;
  std::map<int32_t, std::vector<PlanarRect>> result_net_rect_map;
  {
    // init env_net_rect_map
    for (auto& [net_idx, fixed_rect_set] : ta_panel.get_net_fixed_rect_map()) {
      for (EXTLayerRect* fixed_rect : fixed_rect_set) {
        env_net_rect_map[net_idx].push_back(fixed_rect->get_real_rect());
      }
    }
    for (auto& [net_idx, rect_list] : ta_panel.get_net_detailed_result_map()) {
      for (LayerRect& rect : rect_list) {
        env_net_rect_map[net_idx].push_back(rect.get_rect());
      }
    }
    for (auto& [net_idx, rect_list] : ta_panel.get_net_detailed_patch_map()) {
      for (LayerRect& rect : rect_list) {
        env_net_rect_map[net_idx].push_back(rect.get_rect());
      }
    }
  }
  std::set<Violation, CmpViolation> ignore_violation_set;
  for (Violation& violation : getViolationListByShort(ta_panel, env_net_rect_map, result_net_rect_map)) {
    ignore_violation_set.insert(violation);
  }
  {
    // init result_net_rect_map
    for (auto& [net_idx, task_detailed_result_map] : ta_panel.get_net_task_detailed_result_map()) {
      for (auto& [task_idx, segment_list] : task_detailed_result_map) {
        for (Segment<LayerCoord>& segment : segment_list) {
          for (NetShape net_shape : RTDM.getNetDetailedShapeList(net_idx, segment)) {
            result_net_rect_map[net_idx].push_back(net_shape.get_rect());
          }
        }
      }
    }
  }
  std::vector<Violation> violation_list;
  for (Violation& violation : getViolationListByShort(ta_panel, env_net_rect_map, result_net_rect_map)) {
    if (RTUTIL.exist(ignore_violation_set, violation)) {
      continue;
    }
    violation_list.push_back(violation);
  }
  return violation_list;
}

std::vector<Violation> TrackAssigner::getViolationListByShort(TAPanel& ta_panel, std::map<int32_t, std::vector<PlanarRect>>& env_net_rect_map,
                                                              std::map<int32_t, std::vector<PlanarRect>>& result_net_rect_map)
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();

  std::map<int32_t, std::vector<PlanarRect>> net_rect_map;
  bgi::rtree<std::pair<BGRectInt, int32_t>, bgi::quadratic<16>> bg_rtree_map;
  for (auto& [net_idx, rect_list] : env_net_rect_map) {
    for (PlanarRect rect : rect_list) {
      net_rect_map[net_idx].push_back(rect);
      bg_rtree_map.insert(std::make_pair(RTUTIL.convertToBGRectInt(rect), net_idx));
    }
  }
  for (auto& [net_idx, rect_list] : result_net_rect_map) {
    for (PlanarRect rect : rect_list) {
      net_rect_map[net_idx].push_back(rect);
      bg_rtree_map.insert(std::make_pair(RTUTIL.convertToBGRectInt(rect), net_idx));
    }
  }
  std::map<std::set<int32_t>, std::vector<PlanarRect>> net_violation_rect_map;
  for (auto& [net_idx, rect_list] : net_rect_map) {
    for (PlanarRect& rect : rect_list) {
      std::vector<std::pair<BGRectInt, int32_t>> bg_rect_net_pair_list;
      {
        bg_rtree_map.query(bgi::intersects(RTUTIL.convertToBGRectInt(rect)), std::back_inserter(bg_rect_net_pair_list));
      }
      for (auto& [bg_env_rect, env_net_idx] : bg_rect_net_pair_list) {
        if (net_idx == env_net_idx) {
          continue;
        }
        PlanarRect env_rect = RTUTIL.convertToPlanarRect(bg_env_rect);
        if (!RTUTIL.isClosedOverlap(rect, env_rect)) {
          continue;
        }
        net_violation_rect_map[{net_idx, env_net_idx}].push_back(RTUTIL.getOverlap(rect, env_rect));
      }
    }
  }
  std::vector<Violation> violation_list;
  for (auto& [violation_net_set, violation_rect_list] : net_violation_rect_map) {
    GTLPolySetInt violation_poly_set;
    for (PlanarRect& violation_rect : violation_rect_list) {
      violation_poly_set += RTUTIL.convertToGTLRectInt(RTUTIL.getEnlargedRect(violation_rect, 1));
    }
    std::vector<GTLRectInt> gtl_rect_list;
    gtl::get_max_rectangles(gtl_rect_list, violation_poly_set);
    for (GTLRectInt& gtl_rect : gtl_rect_list) {
      PlanarRect violation_rect = RTUTIL.convertToPlanarRect(gtl_rect);
      if (RTUTIL.hasShrinkedRect(violation_rect, 1)) {
        violation_rect = RTUTIL.getShrinkedRect(violation_rect, 1);
      }
      EXTLayerRect ext_layer_rect;
      ext_layer_rect.set_real_rect(violation_rect);
      ext_layer_rect.set_grid_rect(RTUTIL.getClosedGCellGridRect(ext_layer_rect.get_real_rect(), gcell_axis));
      ext_layer_rect.set_layer_idx(ta_panel.get_ta_panel_id().get_layer_idx());

      Violation violation;
      violation.set_violation_type(ViolationType::kMetalShort);
      violation.set_violation_shape(ext_layer_rect);
      violation.set_is_routing(true);
      violation.set_violation_net_set(violation_net_set);
      violation.set_required_size(0);
      violation_list.push_back(violation);
    }
  }
  return violation_list;
}

void TrackAssigner::updateTaskSchedule(TAPanel& ta_panel, std::vector<TATask*>& routing_task_list)
{
  int32_t max_routed_times = ta_panel.get_ta_com_param()->get_max_routed_times();

  std::set<TATask*> visited_routing_task_set;
  std::vector<TATask*> new_routing_task_list;
  for (Violation& violation : ta_panel.get_violation_list()) {
    EXTLayerRect& violation_shape = violation.get_violation_shape();
    if (!RTUTIL.isInside(ta_panel.get_panel_rect().get_real_rect(), violation_shape.get_real_rect())) {
      continue;
    }
    for (TATask* ta_task : ta_panel.get_ta_task_list()) {
      if (!RTUTIL.exist(violation.get_violation_net_set(), ta_task->get_net_idx())) {
        continue;
      }
      bool result_overlap = false;
      for (Segment<LayerCoord>& segment : ta_panel.get_net_task_detailed_result_map()[ta_task->get_net_idx()][ta_task->get_task_idx()]) {
        for (NetShape& net_shape : RTDM.getNetDetailedShapeList(ta_task->get_net_idx(), segment)) {
          if (violation_shape.get_layer_idx() == net_shape.get_layer_idx() && RTUTIL.isClosedOverlap(violation_shape.get_real_rect(), net_shape.get_rect())) {
            result_overlap = true;
            break;
          }
        }
        if (result_overlap) {
          break;
        }
      }
      if (!result_overlap) {
        continue;
      }
      if (ta_task->get_routed_times() < max_routed_times && !RTUTIL.exist(visited_routing_task_set, ta_task)) {
        visited_routing_task_set.insert(ta_task);
        new_routing_task_list.push_back(ta_task);
      }
      break;
    }
  }
  routing_task_list = new_routing_task_list;

  std::vector<TATask*> new_ta_task_list;
  for (TATask* ta_task : ta_panel.get_ta_task_list()) {
    if (!RTUTIL.exist(visited_routing_task_set, ta_task)) {
      new_ta_task_list.push_back(ta_task);
    }
  }
  for (TATask* routing_task : routing_task_list) {
    new_ta_task_list.push_back(routing_task);
  }
  ta_panel.set_ta_task_list(new_ta_task_list);
}

void TrackAssigner::updateTAPanel(TAPanel& ta_panel)
{
  RegionRoute& region_route = RTDM.getDatabase().get_region_route();
  for (auto& [net_idx, task_detailed_result_map] : ta_panel.get_net_task_detailed_result_map()) {
    if (!region_route.isActiveNet(net_idx)) {
      continue;
    }
    for (auto& [task_idx, segment_list] : task_detailed_result_map) {
      for (Segment<LayerCoord>& segment : segment_list) {
        for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, segment)) {
          if (net_shape.get_is_routing()) {
            ta_panel.get_detailed_result_update_list().emplace_back(net_idx, net_shape);
          }
        }
      }
      std::vector<Segment<LayerCoord>>& owner_segment_list = ta_panel.get_net_owner_detailed_result_map()[net_idx];
      owner_segment_list.insert(owner_segment_list.end(), std::make_move_iterator(segment_list.begin()), std::make_move_iterator(segment_list.end()));
    }
  }
}

void TrackAssigner::uploadViolation(TAPanel& ta_panel)
{
  for (Violation& violation : ta_panel.get_violation_list()) {
    RTDM.updateViolationToRTree(ChangeType::kAdd, violation);
  }
}

void TrackAssigner::freeTAPanel(TAPanel& ta_panel)
{
  ta_panel.get_open_queue().release();
  for (TATask* ta_task : ta_panel.get_ta_task_list()) {
    delete ta_task;
    ta_task = nullptr;
  }
  std::vector<TATask*>().swap(ta_panel.get_ta_task_list());

  ta_panel.get_net_fixed_rect_map().clear();
  ta_panel.get_net_detailed_result_map().clear();
  ta_panel.get_net_detailed_patch_map().clear();
  std::vector<std::pair<int32_t, LayerRect>>().swap(ta_panel.get_detailed_result_update_list());
  ta_panel.get_net_task_detailed_result_map().clear();
  std::vector<Violation>().swap(ta_panel.get_violation_list());
  std::vector<ScaleGrid>().swap(ta_panel.get_panel_track_axis().get_x_grid_list());
  std::vector<ScaleGrid>().swap(ta_panel.get_panel_track_axis().get_y_grid_list());
  ta_panel.get_ta_node_map().free();

  ta_panel.set_curr_ta_task(nullptr);
  ta_panel.get_start_node_list_list().clear();
  ta_panel.get_end_node_list_list().clear();
  std::vector<TANode*>().swap(ta_panel.get_path_node_list());
  std::vector<TANode*>().swap(ta_panel.get_single_task_visited_node_list());
  std::vector<Segment<LayerCoord>>().swap(ta_panel.get_routing_segment_list());
  std::vector<TANode*>().swap(ta_panel.get_single_path_visited_node_list());
  ta_panel.set_path_head_node(nullptr);
  ta_panel.set_end_node_list_idx(-1);
}

void TrackAssigner::updateTAModel(TAModel& ta_model)
{
  for (std::vector<TAPanel>& panel_list : ta_model.get_layer_panel_list()) {
    for (TAPanel& ta_panel : panel_list) {
      for (auto& [net_idx, segment_list] : ta_panel.get_net_owner_detailed_result_map()) {
        std::vector<Segment<LayerCoord>>& model_segment_list = ta_model.get_net_detailed_result_map()[net_idx];
        model_segment_list.insert(model_segment_list.end(), std::make_move_iterator(segment_list.begin()), std::make_move_iterator(segment_list.end()));
      }
      for (auto& [net_idx, patch_list] : ta_panel.get_net_owner_detailed_patch_map()) {
        std::vector<EXTLayerRect>& model_patch_list = ta_model.get_net_detailed_patch_map()[net_idx];
        model_patch_list.insert(model_patch_list.end(), std::make_move_iterator(patch_list.begin()), std::make_move_iterator(patch_list.end()));
      }
    }
  }
}

void TrackAssigner::uploadTAModel(TAModel& ta_model)
{
  RegionRoute& region_route = RTDM.getDatabase().get_region_route();
  if (!region_route.get_enable()) {
    RTDM.getDatabase().get_net_detailed_result_map() = std::move(ta_model.get_net_detailed_result_map());
    RTDM.getDatabase().get_net_detailed_patch_map() = std::move(ta_model.get_net_detailed_patch_map());
    return;
  }
  auto& dst_result_map = RTDM.getDatabase().get_net_detailed_result_map();
  std::erase_if(dst_result_map, [&](const auto& entry) { return region_route.isActiveNet(entry.first); });
  for (auto& [net_idx, segment_list] : ta_model.get_net_detailed_result_map()) {
    if (region_route.isActiveNet(net_idx) && !segment_list.empty()) {
      dst_result_map[net_idx] = std::move(segment_list);
    }
  }
  auto& dst_patch_map = RTDM.getDatabase().get_net_detailed_patch_map();
  std::erase_if(dst_patch_map, [&](const auto& entry) { return region_route.isActiveNet(entry.first); });
  for (auto& [net_idx, patch_list] : ta_model.get_net_detailed_patch_map()) {
    if (region_route.isActiveNet(net_idx) && !patch_list.empty()) {
      dst_patch_map[net_idx] = std::move(patch_list);
    }
  }
}

int32_t TrackAssigner::getViolationNum(TAModel& ta_model)
{
  Die& die = RTDM.getDatabase().get_die();

  return static_cast<int32_t>(RTDM.getViolationList(die).size());
}

#if 1  // update env

void TrackAssigner::updateFixedRectToGraph(TAPanel& ta_panel, ChangeType change_type, int32_t net_idx, EXTLayerRect* fixed_rect, bool is_routing)
{
  NetShape net_shape(net_idx, fixed_rect->getRealLayerRect(), is_routing);
  updateNetShapeToGraph(ta_panel, change_type, net_shape, true);
}

void TrackAssigner::updateFixedRectToGraph(TAPanel& ta_panel, ChangeType change_type, int32_t net_idx, LayerRect& rect, bool is_routing)
{
  NetShape net_shape(net_idx, rect, is_routing);
  updateNetShapeToGraph(ta_panel, change_type, net_shape, true);
}

void TrackAssigner::updateRoutedRectToGraph(TAPanel& ta_panel, ChangeType change_type, int32_t net_idx, Segment<LayerCoord>& segment)
{
  for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, segment)) {
    updateNetShapeToGraph(ta_panel, change_type, net_shape, false);
  }
}

void TrackAssigner::addViolationToGraph(TAPanel& ta_panel, Violation& violation)
{
  NetShape net_shape(-1, violation.get_violation_shape().getRealLayerRect(), violation.get_is_routing());
  if (!net_shape.get_is_routing() || (ta_panel.get_ta_panel_id().get_layer_idx() != net_shape.get_layer_idx())) {
    return;
  }
  LayerRect searched_rect = violation.get_violation_shape().get_real_rect();
  std::vector<Segment<LayerCoord>> overlap_segment_list;
  const auto pitch = RTDM.getViolationPitch(violation);
  while (true) {
    searched_rect.set_rect(RTUTIL.getEnlargedRect(searched_rect, pitch));
    if (violation.get_is_routing()) {
      searched_rect.set_layer_idx(violation.get_violation_shape().get_layer_idx());
    } else {
      RTLOG.error(Loc::current(), "The violation layer is cut!");
    }
    for (auto& [net_idx, task_detailed_result_map] : ta_panel.get_net_task_detailed_result_map()) {
      for (auto& [task_idx, segment_list] : task_detailed_result_map) {
        if (!RTUTIL.exist(violation.get_violation_net_set(), net_idx)) {
          continue;
        }
        for (Segment<LayerCoord>& segment : segment_list) {
          if (!RTUTIL.isOverlap(searched_rect, segment)) {
            continue;
          }
          overlap_segment_list.push_back(segment);
        }
      }
    }
    if (!overlap_segment_list.empty()) {
      break;
    }
    if (!RTUTIL.isInside(ta_panel.get_panel_rect().get_real_rect(), searched_rect)) {
      break;
    }
  }
  addViolationToGraph(ta_panel, searched_rect, overlap_segment_list);
}

void TrackAssigner::addViolationToGraph(TAPanel& ta_panel, LayerRect& searched_rect, std::vector<Segment<LayerCoord>>& overlap_segment_list)
{
  ScaleAxis& panel_track_axis = ta_panel.get_panel_track_axis();
  GridMap<TANode>& ta_node_map = ta_panel.get_ta_node_map();

  for (Segment<LayerCoord>& overlap_segment : overlap_segment_list) {
    LayerCoord& first_coord = overlap_segment.get_first();
    LayerCoord& second_coord = overlap_segment.get_second();
    if (first_coord == second_coord) {
      continue;
    }
    PlanarRect real_rect = RTUTIL.getRect(first_coord, second_coord);
    if (!RTUTIL.existTrackGrid(real_rect, panel_track_axis)) {
      continue;
    }
    PlanarRect grid_rect = RTUTIL.getTrackGrid(real_rect, panel_track_axis);
    std::map<int32_t, std::set<TANode*>> distance_node_map;
    {
      for (int32_t x = grid_rect.get_ll_x(); x <= grid_rect.get_ur_x(); x++) {
        for (int32_t y = grid_rect.get_ll_y(); y <= grid_rect.get_ur_y(); y++) {
          TANode* ta_node = &ta_node_map[x][y];
          if (searched_rect.get_layer_idx() != ta_node->get_layer_idx()) {
            continue;
          }
          int32_t distance = 0;
          if (!RTUTIL.isInside(searched_rect.get_rect(), ta_node->get_planar_coord())) {
            distance = RTUTIL.getManhattanDistance(searched_rect.getMidPoint(), ta_node->get_planar_coord());
          }
          distance_node_map[distance].insert(ta_node);
        }
      }
    }
    std::set<TANode*> valid_node_set;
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
    for (TANode* valid_node : valid_node_set) {
      if (LayerCoord(*valid_node) != first_coord) {
        valid_node->addViolationNumber(oppo_orientation);
        if (TANode* neighbor_node = valid_node->getNeighborNode(oppo_orientation)) {
          neighbor_node->addViolationNumber(orientation);
        }
      }
      if (LayerCoord(*valid_node) != second_coord) {
        valid_node->addViolationNumber(orientation);
        if (TANode* neighbor_node = valid_node->getNeighborNode(orientation)) {
          neighbor_node->addViolationNumber(oppo_orientation);
        }
      }
    }
  }
}

void TrackAssigner::updateNetShapeToGraph(TAPanel& ta_panel, ChangeType change_type, NetShape& net_shape, bool is_fixed)
{
  if (!net_shape.get_is_routing() || ta_panel.get_panel_rect().get_layer_idx() != net_shape.get_layer_idx()) {
    return;
  }
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  int32_t layer_idx = net_shape.get_layer_idx();
  RoutingLayer& routing_layer = routing_layer_list[layer_idx];
  // x_spacing y_spacing
  std::vector<std::pair<int32_t, int32_t>> spacing_pair_list;
  {
    // prl
    int32_t prl_spacing = routing_layer.getPRLSpacing(net_shape.get_rect());
    spacing_pair_list.emplace_back(prl_spacing, prl_spacing);
    // eol
    int32_t max_eol_spacing = std::max(routing_layer.get_eol_spacing(), routing_layer.get_eol_ete());
    if (routing_layer.isPreferH()) {
      spacing_pair_list.emplace_back(max_eol_spacing, routing_layer.get_eol_within());
    } else {
      spacing_pair_list.emplace_back(routing_layer.get_eol_within(), max_eol_spacing);
    }
  }
  int32_t half_wire_width = routing_layer.get_min_width() / 2;

  GridMap<TANode>& ta_node_map = ta_panel.get_ta_node_map();
  // wire 与 net_shape
  for (auto& [x_spacing, y_spacing] : spacing_pair_list) {
    // 膨胀size为 half_wire_width + spacing
    int32_t enlarged_x_size = half_wire_width + x_spacing;
    int32_t enlarged_y_size = half_wire_width + y_spacing;
    // 贴合的也不算违例
    enlarged_x_size -= 1;
    enlarged_y_size -= 1;
    PlanarRect planar_enlarged_rect = RTUTIL.getEnlargedRect(net_shape.get_rect(), enlarged_x_size, enlarged_y_size, enlarged_x_size, enlarged_y_size);
    for (const TrackGridOrientation& grid_orientation : RTUTIL.getTrackGridOrientationList(planar_enlarged_rect, ta_panel.get_panel_track_axis())) {
      if (!grid_orientation.isValid()) {
        continue;
      }
      const PlanarRect& grid_rect = grid_orientation.grid_rect;
      for (int32_t x = grid_rect.get_ll_x(); x <= grid_rect.get_ur_x(); x++) {
        for (int32_t y = grid_rect.get_ll_y(); y <= grid_rect.get_ur_y(); y++) {
          TANode& node = ta_node_map[x][y];
          for (Orientation orientation : grid_orientation) {
            TANode* neighbor_node = node.getNeighborNode(orientation);
            if (neighbor_node == nullptr) {
              continue;
            }
            updateNodeNetToGraph(node, change_type, net_shape.get_net_idx(), orientation, is_fixed);
            updateNodeNetToGraph(*neighbor_node, change_type, net_shape.get_net_idx(), RTUTIL.getOppositeOrientation(orientation), is_fixed);
          }
        }
      }
    }
  }
}

void TrackAssigner::updateNodeNetToGraph(TANode& ta_node, ChangeType change_type, int32_t net_idx, Orientation orientation, bool is_fixed)
{
  if (change_type == ChangeType::kAdd) {
    if (is_fixed) {
      ta_node.addFixedRectNet(orientation, net_idx);
    } else {
      ta_node.addRoutedRectNet(orientation, net_idx);
    }
  } else if (change_type == ChangeType::kDel) {
    if (is_fixed) {
      ta_node.delFixedRectNet(orientation, net_idx);
    } else {
      ta_node.delRoutedRectNet(orientation, net_idx);
    }
  }
}

#endif

#if 1  // exhibit

void TrackAssigner::updateSummary(TAModel& ta_model)
{
  int32_t micron_dbu = RTDM.getDatabase().get_micron_dbu();
  Die& die = RTDM.getDatabase().get_die();
  Summary& summary = RTDM.getDatabase().get_summary();

  std::map<int32_t, double>& routing_wire_length_map = summary.ta_summary.routing_wire_length_map;
  double& total_wire_length = summary.ta_summary.total_wire_length;
  std::map<int32_t, int32_t>& routing_violation_num_map = summary.ta_summary.routing_violation_num_map;
  int32_t& total_violation_num = summary.ta_summary.total_violation_num;

  routing_wire_length_map.clear();
  total_wire_length = 0;
  routing_violation_num_map.clear();
  total_violation_num = 0;

  for (auto& [net_idx, segment_set] : RTDM.getNetDetailedResultMap(die)) {
    for (Segment<LayerCoord>* segment : segment_set) {
      LayerCoord& first_coord = segment->get_first();
      LayerCoord& second_coord = segment->get_second();
      if (first_coord.get_layer_idx() == second_coord.get_layer_idx()) {
        double wire_length = RTUTIL.getManhattanDistance(first_coord, second_coord) / 1.0 / micron_dbu;
        routing_wire_length_map[first_coord.get_layer_idx()] += wire_length;
        total_wire_length += wire_length;
      }
    }
  }
  for (const Violation& violation : RTDM.getViolationList(die)) {
    routing_violation_num_map[violation.get_violation_shape().get_layer_idx()]++;
    total_violation_num++;
  }
}

void TrackAssigner::printSummary(TAModel& ta_model)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  Summary& summary = RTDM.getDatabase().get_summary();

  std::map<int32_t, double>& routing_wire_length_map = summary.ta_summary.routing_wire_length_map;
  double& total_wire_length = summary.ta_summary.total_wire_length;
  std::map<int32_t, int32_t>& routing_violation_num_map = summary.ta_summary.routing_violation_num_map;
  int32_t& total_violation_num = summary.ta_summary.total_violation_num;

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
  RTUTIL.printTableList({routing_wire_length_map_table, routing_violation_num_map_table});
}

void TrackAssigner::outputNetCSV(TAModel& ta_model)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  GridMap<PlanarRect>& gcell_map = RTDM.getDatabase().get_gcell_map();
  std::string& ta_temp_directory_path = RTDM.getConfig().ta_temp_directory_path;
  int32_t output_inter_result = RTDM.getConfig().output_inter_result;
  if (!output_inter_result) {
    return;
  }
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  std::vector<GridMap<std::set<int32_t>>> layer_net_map;
  layer_net_map.resize(routing_layer_list.size());
  for (GridMap<std::set<int32_t>>& net_map : layer_net_map) {
    net_map.init(gcell_map.get_x_size(), gcell_map.get_y_size());
  }
  Die& die = RTDM.getDatabase().get_die();
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
  for (auto& [net_idx, segment_list] : RTDM.getDatabase().get_net_detailed_result_map()) {
    for (Segment<LayerCoord>& segment : segment_list) {
      for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, segment)) {
        PlanarRect real_rect = RTUTIL.getEnlargedRect(net_shape, detection_distance);
        if (!RTUTIL.hasRegularRect(real_rect, die.get_real_rect())) {
          continue;
        }
        PlanarRect grid_rect = RTUTIL.getClosedGCellGridRect(RTUTIL.getRegularRect(real_rect, die.get_real_rect()), gcell_axis);
        for (int32_t x = grid_rect.get_ll_x(); x <= grid_rect.get_ur_x(); x++) {
          for (int32_t y = grid_rect.get_ll_y(); y <= grid_rect.get_ur_y(); y++) {
            layer_net_map[net_shape.get_layer_idx()][x][y].insert(net_idx);
          }
        }
      }
    }
  }
  for (RoutingLayer& routing_layer : routing_layer_list) {
    std::ofstream* net_csv_file = RTUTIL.getOutputFileStream(RTUTIL.getString(ta_temp_directory_path, "net_map_", routing_layer.get_layer_name(), ".csv"));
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

void TrackAssigner::outputViolationCSV(TAModel& ta_model)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  GridMap<PlanarRect>& gcell_map = RTDM.getDatabase().get_gcell_map();
  std::string& ta_temp_directory_path = RTDM.getConfig().ta_temp_directory_path;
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
  for (const Violation& violation : RTDM.getViolationList(RTDM.getDatabase().get_die())) {
    const PlanarRect& grid_rect = violation.get_violation_shape().get_grid_rect();
    for (int32_t x = grid_rect.get_ll_x(); x <= grid_rect.get_ur_x(); x++) {
      for (int32_t y = grid_rect.get_ll_y(); y <= grid_rect.get_ur_y(); y++) {
        layer_violation_map[violation.get_violation_shape().get_layer_idx()][x][y]++;
      }
    }
  }
  for (RoutingLayer& routing_layer : routing_layer_list) {
    std::ofstream* violation_csv_file
        = RTUTIL.getOutputFileStream(RTUTIL.getString(ta_temp_directory_path, "violation_map_", routing_layer.get_layer_name(), ".csv"));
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

#endif

#if 1  // debug

void TrackAssigner::debugPlotTAModel(TAModel& ta_model, std::string flag)
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  Die& die = RTDM.getDatabase().get_die();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  std::string& ta_temp_directory_path = RTDM.getConfig().ta_temp_directory_path;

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

  // routing result
  for (auto& [net_idx, segment_set] : RTDM.getNetGlobalResultMap(die)) {
    GPStruct global_result_struct(RTUTIL.getString("global_result(net_", net_idx, ")"));
    for (Segment<LayerCoord>& segment_value : segment_set) {
      Segment<LayerCoord>* segment = &segment_value;
      for (NetShape& net_shape : RTDM.getNetGlobalShapeList(net_idx, *segment)) {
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

  // routing result
  for (auto& [net_idx, segment_set] : RTDM.getNetDetailedResultMap(die)) {
    GPStruct detailed_result_struct(RTUTIL.getString("detailed_result(net_", net_idx, ")"));
    for (Segment<LayerCoord>* segment : segment_set) {
      for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, *segment)) {
        GPBoundary gp_boundary;
        gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kDetailedPath));
        gp_boundary.set_rect(net_shape.get_rect());
        if (net_shape.get_is_routing()) {
          gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(net_shape.get_layer_idx()));
        } else {
          gp_boundary.set_layer_idx(RTGP.getGDSIdxByCut(net_shape.get_layer_idx()));
        }
        detailed_result_struct.push(gp_boundary);
      }
    }
    gp_gds.addStruct(detailed_result_struct);
  }

  // routing patch
  for (auto& [net_idx, patch_set] : RTDM.getNetDetailedPatchMap(die)) {
    GPStruct detailed_patch_struct(RTUTIL.getString("detailed_patch(net_", net_idx, ")"));
    for (EXTLayerRect* patch : patch_set) {
      GPBoundary gp_boundary;
      gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kPatch));
      gp_boundary.set_rect(patch->get_real_rect());
      gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(patch->get_layer_idx()));
      detailed_patch_struct.push(gp_boundary);
    }
    gp_gds.addStruct(detailed_patch_struct);
  }

  // violation
  {
    for (const Violation& violation : RTDM.getViolationList(die)) {
      GPStruct violation_struct(RTUTIL.getString("violation_", GetViolationTypeName()(violation.get_violation_type())));
      const EXTLayerRect& violation_shape = violation.get_violation_shape();

      GPBoundary gp_boundary;
      gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kRouteViolation));
      gp_boundary.set_rect(violation_shape.get_real_rect());
      if (violation.get_is_routing()) {
        gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(violation_shape.get_layer_idx()));
      } else {
        gp_boundary.set_layer_idx(RTGP.getGDSIdxByCut(violation_shape.get_layer_idx()));
      }
      violation_struct.push(gp_boundary);
      gp_gds.addStruct(violation_struct);
    }
  }

  std::string gds_file_path = RTUTIL.getString(ta_temp_directory_path, flag, "_ta_model.gds");
  RTGP.plot(gp_gds, gds_file_path);
}

void TrackAssigner::debugCheckTAPanel(TAPanel& ta_panel)
{
  TAPanelId& ta_panel_id = ta_panel.get_ta_panel_id();
  if (ta_panel.get_ta_panel_id().get_layer_idx() < 0 || ta_panel.get_ta_panel_id().get_panel_idx() < 0) {
    RTLOG.error(Loc::current(), "The ta_panel_id is error!");
  }

  GridMap<TANode>& ta_node_map = ta_panel.get_ta_node_map();
  for (int32_t x = 0; x < ta_node_map.get_x_size(); x++) {
    for (int32_t y = 0; y < ta_node_map.get_y_size(); y++) {
      TANode& ta_node = ta_node_map[x][y];
      if (!RTUTIL.isInside(ta_panel.get_panel_rect().get_real_rect(), ta_node.get_planar_coord())) {
        RTLOG.error(Loc::current(), "The ta_node is out of panel!");
      }
      for (Orientation orient : TANode::kOrientationList) {
        TANode* neighbor = ta_node.getNeighborNode(orient);
        if (neighbor == nullptr) {
          continue;
        }
        Orientation opposite_orient = RTUTIL.getOppositeOrientation(orient);
        if (neighbor->getNeighborNode(opposite_orient) != &ta_node) {
          RTLOG.error(Loc::current(), "The ta_node neighbor is not bidirectional!");
        }
        if (RTUTIL.getOrientation(LayerCoord(ta_node), LayerCoord(*neighbor)) == orient) {
          continue;
        }
        RTLOG.error(Loc::current(), "The neighbor orient is different with real region!");
      }
    }
  }

  for (TATask* ta_task : ta_panel.get_ta_task_list()) {
    if (ta_task->get_net_idx() < 0) {
      RTLOG.error(Loc::current(), "The idx of origin net is illegal!");
    }
    for (TAGroup& ta_group : ta_task->get_ta_group_list()) {
      if (ta_group.get_coord_list().empty()) {
        RTLOG.error(Loc::current(), "The coord_list is empty!");
      }
      for (LayerCoord& coord : ta_group.get_coord_list()) {
        int32_t layer_idx = coord.get_layer_idx();
        if (layer_idx != ta_panel.get_panel_rect().get_layer_idx()) {
          RTLOG.error(Loc::current(), "The layer idx of group coord is illegal!");
        }
        if (!RTUTIL.existTrackGrid(coord, ta_panel.get_panel_track_axis())) {
          RTLOG.error(Loc::current(), "There is no grid coord for real coord(", coord.get_x(), ",", coord.get_y(), ")!");
        }
        PlanarCoord grid_coord = RTUTIL.getTrackGrid(coord, ta_panel.get_panel_track_axis());
        TANode& ta_node = ta_node_map[grid_coord.get_x()][grid_coord.get_y()];
        if (ta_node.get_neighbor_node_num() == 0) {
          RTLOG.error(Loc::current(), "The neighbor of group coord (", coord.get_x(), ",", coord.get_y(), ",", layer_idx, ") is empty in panel(",
                      ta_panel_id.get_layer_idx(), ",", ta_panel_id.get_panel_idx(), ")");
        }
        if (RTUTIL.isInside(ta_panel.get_panel_rect().get_real_rect(), coord)) {
          continue;
        }
        RTLOG.error(Loc::current(), "The coord (", coord.get_x(), ",", coord.get_y(), ") is out of panel!");
      }
    }
  }
}

void TrackAssigner::debugPlotTAPanel(TAPanel& ta_panel, std::string flag)
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  std::string& ta_temp_directory_path = RTDM.getConfig().ta_temp_directory_path;

  PlanarRect panel_real_rect = ta_panel.get_panel_rect().get_real_rect();

  int32_t point_size = 5;

  GPGDS gp_gds;

  // base_region
  {
    GPStruct base_region_struct("base_region");
    GPBoundary gp_boundary;
    gp_boundary.set_layer_idx(0);
    gp_boundary.set_data_type(0);
    gp_boundary.set_rect(panel_real_rect);
    base_region_struct.push(gp_boundary);
    gp_gds.addStruct(base_region_struct);
  }

  // gcell_axis
  {
    GPStruct gcell_axis_struct("gcell_axis");
    std::vector<int32_t> gcell_x_list = RTUTIL.getScaleList(panel_real_rect.get_ll_x(), panel_real_rect.get_ur_x(), gcell_axis.get_x_grid_list());
    std::vector<int32_t> gcell_y_list = RTUTIL.getScaleList(panel_real_rect.get_ll_y(), panel_real_rect.get_ur_y(), gcell_axis.get_y_grid_list());
    for (int32_t x : gcell_x_list) {
      GPPath gp_path;
      gp_path.set_layer_idx(0);
      gp_path.set_data_type(1);
      gp_path.set_segment(x, panel_real_rect.get_ll_y(), x, panel_real_rect.get_ur_y());
      gcell_axis_struct.push(gp_path);
    }
    for (int32_t y : gcell_y_list) {
      GPPath gp_path;
      gp_path.set_layer_idx(0);
      gp_path.set_data_type(1);
      gp_path.set_segment(panel_real_rect.get_ll_x(), y, panel_real_rect.get_ur_x(), y);
      gcell_axis_struct.push(gp_path);
    }
    gp_gds.addStruct(gcell_axis_struct);
  }
  GridMap<TANode>& ta_node_map = ta_panel.get_ta_node_map();

  // ta_node_map
  {
    GPStruct ta_node_map_struct("ta_node_map");
    for (int32_t grid_x = 0; grid_x < ta_node_map.get_x_size(); grid_x++) {
      for (int32_t grid_y = 0; grid_y < ta_node_map.get_y_size(); grid_y++) {
        TANode& ta_node = ta_node_map[grid_x][grid_y];
        PlanarRect real_rect = RTUTIL.getEnlargedRect(ta_node.get_planar_coord(), point_size);
        int32_t y_reduced_span = std::max(1, real_rect.getYSpan() / 12);
        int32_t y = real_rect.get_ur_y();

        GPBoundary gp_boundary;
        switch (ta_node.get_state()) {
          case TANodeState::kNone:
            gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kNone));
            break;
          case TANodeState::kOpen:
            gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kOpen));
            break;
          case TANodeState::kClose:
            gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kClose));
            break;
          default:
            RTLOG.error(Loc::current(), "The type is error!");
            break;
        }
        gp_boundary.set_rect(real_rect);
        gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(ta_node.get_layer_idx()));
        ta_node_map_struct.push(gp_boundary);

        y -= y_reduced_span;
        GPText gp_text_node_real_coord;
        gp_text_node_real_coord.set_coord(real_rect.get_ll_x(), y);
        gp_text_node_real_coord.set_text_type(static_cast<int32_t>(GPDataType::kInfo));
        gp_text_node_real_coord.set_message(RTUTIL.getString("(", ta_node.get_x(), " , ", ta_node.get_y(), " , ", ta_node.get_layer_idx(), ")"));
        gp_text_node_real_coord.set_layer_idx(RTGP.getGDSIdxByRouting(ta_node.get_layer_idx()));
        gp_text_node_real_coord.set_presentation(GPTextPresentation::kLeftMiddle);
        ta_node_map_struct.push(gp_text_node_real_coord);

        y -= y_reduced_span;
        GPText gp_text_node_grid_coord;
        gp_text_node_grid_coord.set_coord(real_rect.get_ll_x(), y);
        gp_text_node_grid_coord.set_text_type(static_cast<int32_t>(GPDataType::kInfo));
        gp_text_node_grid_coord.set_message(RTUTIL.getString("(", grid_x, " , ", grid_y, " , ", ta_node.get_layer_idx(), ")"));
        gp_text_node_grid_coord.set_layer_idx(RTGP.getGDSIdxByRouting(ta_node.get_layer_idx()));
        gp_text_node_grid_coord.set_presentation(GPTextPresentation::kLeftMiddle);
        ta_node_map_struct.push(gp_text_node_grid_coord);

        y -= y_reduced_span;
        GPText gp_text_orient_fixed_rect_map;
        gp_text_orient_fixed_rect_map.set_coord(real_rect.get_ll_x(), y);
        gp_text_orient_fixed_rect_map.set_text_type(static_cast<int32_t>(GPDataType::kInfo));
        gp_text_orient_fixed_rect_map.set_message("orient_fixed_rect_map: ");
        gp_text_orient_fixed_rect_map.set_layer_idx(RTGP.getGDSIdxByRouting(ta_node.get_layer_idx()));
        gp_text_orient_fixed_rect_map.set_presentation(GPTextPresentation::kLeftMiddle);
        ta_node_map_struct.push(gp_text_orient_fixed_rect_map);

        if (!ta_node.get_orient_fixed_rect_set().empty()) {
          y -= y_reduced_span;
          GPText gp_text_orient_fixed_rect_map_info;
          gp_text_orient_fixed_rect_map_info.set_coord(real_rect.get_ll_x(), y);
          gp_text_orient_fixed_rect_map_info.set_text_type(static_cast<int32_t>(GPDataType::kInfo));
          std::string orient_fixed_rect_map_info_message = "--";
          for (auto& [orient, net_idx] : ta_node.get_orient_fixed_rect_set()) {
            orient_fixed_rect_map_info_message += RTUTIL.getString("(", GetOrientationName()(orient), ",", net_idx, ")");
          }
          gp_text_orient_fixed_rect_map_info.set_message(orient_fixed_rect_map_info_message);
          gp_text_orient_fixed_rect_map_info.set_layer_idx(RTGP.getGDSIdxByRouting(ta_node.get_layer_idx()));
          gp_text_orient_fixed_rect_map_info.set_presentation(GPTextPresentation::kLeftMiddle);
          ta_node_map_struct.push(gp_text_orient_fixed_rect_map_info);
        }

        y -= y_reduced_span;
        GPText gp_text_orient_routed_rect_map;
        gp_text_orient_routed_rect_map.set_coord(real_rect.get_ll_x(), y);
        gp_text_orient_routed_rect_map.set_text_type(static_cast<int32_t>(GPDataType::kInfo));
        gp_text_orient_routed_rect_map.set_message("orient_routed_rect_map: ");
        gp_text_orient_routed_rect_map.set_layer_idx(RTGP.getGDSIdxByRouting(ta_node.get_layer_idx()));
        gp_text_orient_routed_rect_map.set_presentation(GPTextPresentation::kLeftMiddle);
        ta_node_map_struct.push(gp_text_orient_routed_rect_map);

        if (!ta_node.get_orient_routed_rect_set().empty()) {
          y -= y_reduced_span;
          GPText gp_text_orient_routed_rect_map_info;
          gp_text_orient_routed_rect_map_info.set_coord(real_rect.get_ll_x(), y);
          gp_text_orient_routed_rect_map_info.set_text_type(static_cast<int32_t>(GPDataType::kInfo));
          std::string orient_routed_rect_map_info_message = "--";
          for (auto& [orient, net_idx] : ta_node.get_orient_routed_rect_set()) {
            orient_routed_rect_map_info_message += RTUTIL.getString("(", GetOrientationName()(orient), ",", net_idx, ")");
          }
          gp_text_orient_routed_rect_map_info.set_message(orient_routed_rect_map_info_message);
          gp_text_orient_routed_rect_map_info.set_layer_idx(RTGP.getGDSIdxByRouting(ta_node.get_layer_idx()));
          gp_text_orient_routed_rect_map_info.set_presentation(GPTextPresentation::kLeftMiddle);
          ta_node_map_struct.push(gp_text_orient_routed_rect_map_info);
        }

        y -= y_reduced_span;
        GPText gp_text_orient_violation_number_map;
        gp_text_orient_violation_number_map.set_coord(real_rect.get_ll_x(), y);
        gp_text_orient_violation_number_map.set_text_type(static_cast<int32_t>(GPDataType::kInfo));
        gp_text_orient_violation_number_map.set_message("orient_violation_number_map: ");
        gp_text_orient_violation_number_map.set_layer_idx(RTGP.getGDSIdxByRouting(ta_node.get_layer_idx()));
        gp_text_orient_violation_number_map.set_presentation(GPTextPresentation::kLeftMiddle);
        ta_node_map_struct.push(gp_text_orient_violation_number_map);

        if (ta_node.hasViolation()) {
          y -= y_reduced_span;
          GPText gp_text_orient_violation_number_map_info;
          gp_text_orient_violation_number_map_info.set_coord(real_rect.get_ll_x(), y);
          gp_text_orient_violation_number_map_info.set_text_type(static_cast<int32_t>(GPDataType::kInfo));
          std::string orient_violation_number_map_info_message = "--";
          for (Orientation orient : TANode::kOrientationList) {
            orient_violation_number_map_info_message += RTUTIL.getString("(", GetOrientationName()(orient), ",", ta_node.getViolationNumber(orient) != 0, ")");
          }
          gp_text_orient_violation_number_map_info.set_message(orient_violation_number_map_info_message);
          gp_text_orient_violation_number_map_info.set_layer_idx(RTGP.getGDSIdxByRouting(ta_node.get_layer_idx()));
          gp_text_orient_violation_number_map_info.set_presentation(GPTextPresentation::kLeftMiddle);
          ta_node_map_struct.push(gp_text_orient_violation_number_map_info);
        }
      }
    }
    gp_gds.addStruct(ta_node_map_struct);
  }

  // neighbor_map
  {
    GPStruct neighbor_map_struct("neighbor_map");
    for (int32_t grid_x = 0; grid_x < ta_node_map.get_x_size(); grid_x++) {
      for (int32_t grid_y = 0; grid_y < ta_node_map.get_y_size(); grid_y++) {
        TANode& ta_node = ta_node_map[grid_x][grid_y];
        PlanarRect real_rect = RTUTIL.getEnlargedRect(ta_node.get_planar_coord(), point_size);

        int32_t ll_x = real_rect.get_ll_x();
        int32_t ll_y = real_rect.get_ll_y();
        int32_t ur_x = real_rect.get_ur_x();
        int32_t ur_y = real_rect.get_ur_y();
        int32_t mid_x = (ll_x + ur_x) / 2;
        int32_t mid_y = (ll_y + ur_y) / 2;
        int32_t x_reduced_span = (ur_x - ll_x) / 4;
        int32_t y_reduced_span = (ur_y - ll_y) / 4;

        for (Orientation orientation : TANode::kOrientationList) {
          if (!ta_node.hasNeighborNode(orientation)) {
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
          gp_path.set_layer_idx(RTGP.getGDSIdxByRouting(ta_node.get_layer_idx()));
          gp_path.set_width(std::min(x_reduced_span, y_reduced_span) / 2);
          gp_path.set_data_type(static_cast<int32_t>(GPDataType::kNeighbor));
          neighbor_map_struct.push(gp_path);
        }
      }
    }
    gp_gds.addStruct(neighbor_map_struct);
  }

  // panel_track_axis
  {
    GPStruct panel_track_axis_struct("panel_track_axis");
    PlanarCoord& real_ll = panel_real_rect.get_ll();
    PlanarCoord& real_ur = panel_real_rect.get_ur();
    ScaleAxis& panel_track_axis = ta_panel.get_panel_track_axis();
    std::vector<int32_t> x_list = RTUTIL.getScaleList(real_ll.get_x(), real_ur.get_x(), panel_track_axis.get_x_grid_list());
    std::vector<int32_t> y_list = RTUTIL.getScaleList(real_ll.get_y(), real_ur.get_y(), panel_track_axis.get_y_grid_list());

    for (int32_t x : x_list) {
      GPPath gp_path;
      gp_path.set_data_type(static_cast<int32_t>(GPDataType::kAxis));
      gp_path.set_segment(x, real_ll.get_y(), x, real_ur.get_y());
      gp_path.set_layer_idx(RTGP.getGDSIdxByRouting(ta_panel.get_panel_rect().get_layer_idx()));
      panel_track_axis_struct.push(gp_path);
    }
    for (int32_t y : y_list) {
      GPPath gp_path;
      gp_path.set_data_type(static_cast<int32_t>(GPDataType::kAxis));
      gp_path.set_segment(real_ll.get_x(), y, real_ur.get_x(), y);
      gp_path.set_layer_idx(RTGP.getGDSIdxByRouting(ta_panel.get_panel_rect().get_layer_idx()));
      panel_track_axis_struct.push(gp_path);
    }
    gp_gds.addStruct(panel_track_axis_struct);
  }

  // fixed_rect
  for (auto& [net_idx, fixed_rect_set] : ta_panel.get_net_fixed_rect_map()) {
    GPStruct fixed_rect_struct(RTUTIL.getString("fixed_rect(net_", net_idx, ")"));
    for (auto& fixed_rect : fixed_rect_set) {
      GPBoundary gp_boundary;
      gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kShape));
      gp_boundary.set_rect(fixed_rect->get_real_rect());
      gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(fixed_rect->get_layer_idx()));
      fixed_rect_struct.push(gp_boundary);
    }
    gp_gds.addStruct(fixed_rect_struct);
  }

  // net_detailed_result
  for (auto& [net_idx, rect_list] : ta_panel.get_net_detailed_result_map()) {
    GPStruct detailed_result_struct(RTUTIL.getString("detailed_result(net_", net_idx, ")"));
    for (LayerRect& rect : rect_list) {
      GPBoundary gp_boundary;
      gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kShape));
      gp_boundary.set_rect(rect);
      gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(rect.get_layer_idx()));
      detailed_result_struct.push(gp_boundary);
    }
    gp_gds.addStruct(detailed_result_struct);
  }

  // net_detailed_patch
  for (auto& [net_idx, rect_list] : ta_panel.get_net_detailed_patch_map()) {
    GPStruct detailed_patch_struct(RTUTIL.getString("detailed_patch(net_", net_idx, ")"));
    for (LayerRect& rect : rect_list) {
      GPBoundary gp_boundary;
      gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kShape));
      gp_boundary.set_rect(rect);
      gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(rect.get_layer_idx()));
      detailed_patch_struct.push(gp_boundary);
    }
    gp_gds.addStruct(detailed_patch_struct);
  }

  // task
  for (TATask* ta_task : ta_panel.get_ta_task_list()) {
    GPStruct task_struct(RTUTIL.getString("task(net_", ta_task->get_net_idx(), ")"));

    for (TAGroup& ta_group : ta_task->get_ta_group_list()) {
      for (LayerCoord& coord : ta_group.get_coord_list()) {
        GPBoundary gp_boundary;
        gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kKey));
        gp_boundary.set_rect(RTUTIL.getEnlargedRect(coord, point_size));
        gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(coord.get_layer_idx()));
        task_struct.push(gp_boundary);
      }
    }
    {
      // bounding_box
      GPBoundary gp_boundary;
      gp_boundary.set_layer_idx(0);
      gp_boundary.set_data_type(2);
      gp_boundary.set_rect(ta_task->get_bounding_box());
      task_struct.push(gp_boundary);
    }
    for (Segment<LayerCoord>& segment : ta_panel.get_net_task_detailed_result_map()[ta_task->get_net_idx()][ta_task->get_task_idx()]) {
      for (NetShape& net_shape : RTDM.getNetDetailedShapeList(ta_task->get_net_idx(), segment)) {
        GPBoundary gp_boundary;
        gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kDetailedPath));
        gp_boundary.set_rect(net_shape.get_rect());
        if (net_shape.get_is_routing()) {
          gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(net_shape.get_layer_idx()));
        } else {
          gp_boundary.set_layer_idx(RTGP.getGDSIdxByCut(net_shape.get_layer_idx()));
        }
        task_struct.push(gp_boundary);
      }
    }
    gp_gds.addStruct(task_struct);
  }

  // violation
  {
    for (Violation& violation : ta_panel.get_violation_list()) {
      GPStruct violation_struct(RTUTIL.getString("violation_", GetViolationTypeName()(violation.get_violation_type())));
      EXTLayerRect& violation_shape = violation.get_violation_shape();

      GPBoundary gp_boundary;
      gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kRouteViolation));
      gp_boundary.set_rect(violation_shape.get_real_rect());
      if (violation.get_is_routing()) {
        gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(violation_shape.get_layer_idx()));
      } else {
        gp_boundary.set_layer_idx(RTGP.getGDSIdxByCut(violation_shape.get_layer_idx()));
      }
      violation_struct.push(gp_boundary);
      gp_gds.addStruct(violation_struct);
    }
  }

  std::string gds_file_path = RTUTIL.getString(ta_temp_directory_path, flag, "_ta_panel_", ta_panel.get_ta_panel_id().get_layer_idx(), "_",
                                               ta_panel.get_ta_panel_id().get_panel_idx(), ".gds");
  RTGP.plot(gp_gds, gds_file_path);
}

#endif

}  // namespace irt
