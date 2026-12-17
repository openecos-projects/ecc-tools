#include "ReplayCapture.h"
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
#include "RTInterface.hpp"
#include "RTDesignSource.hpp"

#include <utility>

#include "DRCEngine.hpp"
#include "DRCInterface.hpp"
#include "DetailedRouter.hpp"
#include "EarlyRouter.hpp"
#include "GDSPlotter.hpp"
#include "GlobalRouter.hpp"
#include "Monitor.hpp"
#include "PinAccessor.hpp"
#include "PlanarRect.hpp"
#include "RTHeader.hpp"
#include "TARouter.hpp"
#include "TOPOBuilder.hpp"
#include "ViolationReporter.hpp"

namespace irt {

// public

RTInterface& RTInterface::getInst()
{
  if (_rt_interface_instance == nullptr) {
    _rt_interface_instance = new RTInterface();
  }
  return *_rt_interface_instance;
}

void RTInterface::destroyInst()
{
  if (_rt_interface_instance != nullptr) {
    delete _rt_interface_instance;
    _rt_interface_instance = nullptr;
  }
}

RTInterface::~RTInterface() = default;

void RTInterface::setDesignSource(std::shared_ptr<RTDesignSource> source)
{
  _design_source = std::move(source);
}



void RTInterface::initRT(std::map<std::string, std::any> config_map)
{
  _early_route_congestion = {};
  Logger::initInst();
  // clang-format off
  RTLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  RTLOG.info(Loc::current(), "_____ ________ ________     _______________________ ________ ________  ");
  RTLOG.info(Loc::current(), "___(_)___  __ \\___  __/     __  ___/___  __/___    |___  __ \\___  __/");
  RTLOG.info(Loc::current(), "__  / __  /_/ /__  /        _____ \\ __  /   __  /| |__  /_/ /__  /    ");
  RTLOG.info(Loc::current(), "_  /  _  _, _/ _  /         ____/ / _  /    _  ___ |_  _, _/ _  /      ");
  RTLOG.info(Loc::current(), "/_/   /_/ |_|  /_/          /____/  /_/     /_/  |_|/_/ |_|  /_/       ");
  RTLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  // clang-format on
  RTLOG.printLogFilePath();
  //////////////////////////////////////////////////////
  //////////////////////////////////////////////////////
  //////////////////////////////////////////////////////
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  DataManager::initInst();
  RTDM.input(config_map);
  TOPOBuilder::initInst();
  DRCEngine::initInst();
  GDSPlotter::initInst();
  _rt_initialized = true;

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void RTInterface::runERT(std::map<std::string, std::any> config_map)
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  RTTB.init();
  _topo_initialized = true;
  RTGP.init();

  EarlyRouter::initInst();
  _early_route_congestion = {};
  _early_route_congestion = RTER.route(std::move(config_map));
  EarlyRouter::destroyInst();

  RTTB.destroy();
  _topo_initialized = false;
  RTGP.destroy();

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

bool RTInterface::runRT()
{
  if (ecc::replay::enabled())
    ecc::replay::sample("routing_start", "run routing", nlohmann::json::object(), "patch", "analysis_state");
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  RTTB.init();
  _topo_initialized = true;
  RTGP.init();
  _drc_engine_initialized = true;
  RTDE.init();

  PinAccessor::initInst();
  RTPA.access();
  PinAccessor::destroyInst();
  RTUTIL.releaseMemory("PinAccessor");
  // outputDef("irt_pa.def");

  initNetSteinerLengthMap();

  initRegionRoute();

  GlobalRouter::initInst();
  bool completed = RTGR.route();
  GlobalRouter::destroyInst();

  if (completed) {
    TARouter::initInst();
    RTTR.route();
    RTDM.getDatabase().get_summary().ta_measured = true;
    TARouter::destroyInst();
    // outputDef("irt_ta.def");

    DetailedRouter::initInst();
    completed = RTDR.route();
    DetailedRouter::destroyInst();
    RTUTIL.releaseMemory("DetailedRouter");
  }

  if (completed) {
    ViolationReporter::initInst();
    RTVR.report();
    RTDM.getDatabase().get_summary().vr_measured = true;
    ViolationReporter::destroyInst();
  }

  RTTB.destroy();
  _topo_initialized = false;
  RTGP.destroy();
  RTDE.destroy();
  _drc_engine_initialized = false;

  RTLOG.info(Loc::current(), completed ? "Completed" : "Stopped early", monitor.getStatsInfo());
  if (!completed) {
    destroyRT(false);
  }
  return completed;
}

void RTInterface::initRegionRoute()
{
  RegionRoute& region_route = RTDM.getDatabase().get_region_route();
  region_route = RegionRoute();

  const std::optional<PlanarRect> region_rect;
  if (!region_rect.has_value()) {
    return;
  }

  PlanarRect real_rect = region_rect.value();
  Die& die = RTDM.getDatabase().get_die();
  if (real_rect.isIncorrect() || !RTUTIL.isInside(die.get_real_rect(), real_rect)) {
    RTLOG.error(Loc::current(), "The regional routing rectangle is invalid or outside the die!");
  }

  std::vector<Net>& net_list = RTDM.getDatabase().get_net_list();
  for (Net& net : net_list) {
    if (net.get_pin_list().size() < 2) {
      continue;
    }
    for (Pin& pin : net.get_pin_list()) {
      if (RTUTIL.isInside(real_rect, pin.get_access_point().get_real_coord())) {
        region_route.get_net_idx_set().insert(net.get_net_idx());
        break;
      }
    }
  }
  if (region_route.get_net_idx_set().empty()) {
    RTLOG.error(Loc::current(), "The regional routing rectangle has no net with at least two pins!");
  }
  region_route.set_enable(true);
  RTLOG.info(Loc::current(), "Enabled regional routing in rect ", real_rect.get_ll_x(), ",", real_rect.get_ll_y(), "-", real_rect.get_ur_x(), ",",
             real_rect.get_ur_y(), " for ", region_route.get_net_idx_set().size(), " complete nets across the die");
}

void RTInterface::initNetSteinerLengthMap()
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  int32_t micron_dbu = RTDM.getDatabase().get_micron_dbu();
  std::vector<Net>& net_list = RTDM.getDatabase().get_net_list();
  std::map<int32_t, double>& net_steiner_length_map = RTDM.getDatabase().get_net_steiner_length_map();
  net_steiner_length_map.clear();

  std::vector<double> steiner_length_list(net_list.size(), 0.0);
#pragma omp parallel for schedule(dynamic, 1)
  for (int32_t net_idx = 0; net_idx < static_cast<int32_t>(net_list.size()); net_idx++) {
    Net& net = net_list[net_idx];
    if (net.get_pin_list().size() < 2) {
      continue;
    }
    std::vector<PlanarCoord> coord_list;
    coord_list.reserve(net.get_pin_list().size());
    for (Pin& pin : net.get_pin_list()) {
      coord_list.push_back(pin.get_access_point().get_real_coord());
    }
    std::ranges::sort(coord_list, CmpPlanarCoordByXASC());
    coord_list.erase(std::unique(coord_list.begin(), coord_list.end()), coord_list.end());
    if (coord_list.size() < 2) {
      continue;
    }
    TBTask tb_task;
    tb_task.set_topo_mode(TBTopoMode::kGeometry);
    tb_task.set_planar_coord_list(coord_list);
    double steiner_length = 0;
    for (Segment<PlanarCoord>& segment : RTTB.getPlanarTopoList(tb_task)) {
      steiner_length += RTUTIL.getManhattanDistance(segment);
    }
    steiner_length_list[net_idx] = steiner_length / micron_dbu;
  }
  for (int32_t net_idx = 0; net_idx < static_cast<int32_t>(net_list.size()); net_idx++) {
    if (steiner_length_list[net_idx] > 0) {
      net_steiner_length_map[net_idx] = steiner_length_list[net_idx];
    }
  }
  RTLOG.info(Loc::current(), "Net steiner length num: ", net_steiner_length_map.size());
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

const Summary& RTInterface::summary() const
{
  return RTDM.getDatabase().get_summary();
}

void RTInterface::destroyRT()
{
  destroyRT(true);
}

void RTInterface::abortRT()
{
  _early_route_congestion = {};
  // runRT owns these short-lived workers between their init/destroy pairs.
  // An exception skips the pair's trailing destroy call, so release them
  // before the persistent DataManager is torn down.
  PinAccessor::destroyInst();
  GlobalRouter::destroyInst();
  TARouter::destroyInst();
  DetailedRouter::destroyInst();
  ViolationReporter::destroyInst();
  EarlyRouter::destroyInst();
  // RTDE may fail while iDRC is still only partially initialized, so do not
  // rely on _idrc_initialized as the cleanup gate.
  if (_drc_engine_initialized || _idrc_initialized) {
    abortIDRC();
  }
  _drc_engine_initialized = false;
  if (_topo_initialized) {
    RTTB.destroy();
  }
  _topo_initialized = false;

  if (_rt_initialized) {
    RTGP.destroy();
    destroyRT(false);
    return;
  }

  // initRT can fail before publishing _rt_initialized.  Static destruction
  // is null-safe and releases the partially created persistent modules.
  GDSPlotter::destroyInst();
  DRCEngine::destroyInst();
  TOPOBuilder::destroyInst();
  DataManager::destroyInst();
  Logger::destroyInst();
}

void RTInterface::destroyRT(bool write_result)
{
  if (!DataManager::hasInst()) {
    return;
  }
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  GDSPlotter::destroyInst();
  DRCEngine::destroyInst();
  TOPOBuilder::destroyInst();
  if (write_result) {
    RTDM.output();
  }
  DataManager::destroyInst();
  RTUTIL.releaseMemory("DataManager");
  _rt_initialized = false;

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());

  RTLOG.printLogFilePath();
  // clang-format off
  RTLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  RTLOG.info(Loc::current(), "_____ ________ ________     _______________________   ________________________  __  ");
  RTLOG.info(Loc::current(), "___(_)___  __ \\___  __/     ___  ____/____  _/___  | / /____  _/__  ___/___  / / / ");
  RTLOG.info(Loc::current(), "__  / __  /_/ /__  /        __  /_     __  /  __   |/ /  __  /  _____ \\ __  /_/ /  ");
  RTLOG.info(Loc::current(), "_  /  _  _, _/ _  /         _  __/    __/ /   _  /|  /  __/ /   ____/ / _  __  /    ");
  RTLOG.info(Loc::current(), "/_/   /_/ |_|  /_/          /_/       /___/   /_/ |_/   /___/   /____/  /_/ /_/     ");
  RTLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  // clang-format on
  Logger::destroyInst();
}






void RTInterface::input(std::map<std::string, std::any>& config_map)
{
  wrapConfig(config_map);
  wrapDatabase();
}

void RTInterface::wrapConfig(std::map<std::string, std::any>& config_map)
{
  /////////////////////////////////////////////
  RTDM.getConfig().temp_directory_path = RTUTIL.getConfigValue<std::string>(config_map, "-temp_directory_path", "./rt_temp_directory");
  RTDM.getConfig().thread_number = RTUTIL.getConfigValue<int32_t>(config_map, "-thread_number", 128);
  omp_set_num_threads(std::max(RTDM.getConfig().thread_number, 1));
  RTDM.getConfig().bottom_routing_layer = RTUTIL.getConfigValue<std::string>(config_map, "-bottom_routing_layer", "");
  RTDM.getConfig().top_routing_layer = RTUTIL.getConfigValue<std::string>(config_map, "-top_routing_layer", "");
  RTDM.getConfig().output_inter_result = RTUTIL.getConfigValue<int32_t>(config_map, "-output_inter_result", 0);
  /////////////////////////////////////////////
}

void RTInterface::wrapDatabase()
{
  if (!_design_source) {
    throw std::logic_error("iRT requires an EccDB design source");
  }
  _design_source->wrapDatabase(RTDM.getDatabase(), RTDM.getConfig());
}

void RTInterface::wrapLayerInfo()
{
  std::map<int32_t, int32_t>& routing_idb_layer_id_to_idx_map = RTDM.getDatabase().get_routing_idb_layer_id_to_idx_map();
  std::map<int32_t, int32_t>& cut_idb_layer_id_to_idx_map = RTDM.getDatabase().get_cut_idb_layer_id_to_idx_map();
  std::map<std::string, int32_t>& routing_layer_name_to_idx_map = RTDM.getDatabase().get_routing_layer_name_to_idx_map();
  std::map<std::string, int32_t>& cut_layer_name_to_idx_map = RTDM.getDatabase().get_cut_layer_name_to_idx_map();

  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  for (size_t i = 0; i < routing_layer_list.size(); i++) {
    routing_idb_layer_id_to_idx_map[routing_layer_list[i].get_layer_idx()] = static_cast<int32_t>(i);
    routing_layer_name_to_idx_map[routing_layer_list[i].get_layer_name()] = static_cast<int32_t>(i);
  }
  std::vector<CutLayer>& cut_layer_list = RTDM.getDatabase().get_cut_layer_list();
  for (size_t i = 0; i < cut_layer_list.size(); i++) {
    cut_idb_layer_id_to_idx_map[cut_layer_list[i].get_layer_idx()] = static_cast<int32_t>(i);
    cut_layer_name_to_idx_map[cut_layer_list[i].get_layer_name()] = static_cast<int32_t>(i);
  }
}

MacroPinEdge RTInterface::getMacroPinEdge(Pin& pin)
{
  PlanarRect& inst_bbox = pin.get_inst_bbox();
  int32_t north_count = 0;
  int32_t south_count = 0;
  int32_t east_count = 0;
  int32_t west_count = 0;

  for (EXTLayerRect& pin_shape : pin.get_routing_shape_list()) {
    int32_t north_dist = inst_bbox.get_ur_y() - pin_shape.get_real_ur_y();
    int32_t south_dist = pin_shape.get_real_ll_y() - inst_bbox.get_ll_y();
    int32_t east_dist = inst_bbox.get_ur_x() - pin_shape.get_real_ur_x();
    int32_t west_dist = pin_shape.get_real_ll_x() - inst_bbox.get_ll_x();
    int32_t min_dist = std::min({north_dist, south_dist, east_dist, west_dist});
    if (north_dist == min_dist) {
      north_count++;
    } else if (south_dist == min_dist) {
      south_count++;
    } else if (east_dist == min_dist) {
      east_count++;
    } else {
      west_count++;
    }
  }

  int32_t max_count = std::max({north_count, south_count, east_count, west_count});
  if (max_count == 0) {
    return MacroPinEdge::kNone;
  }
  if (north_count == max_count) {
    return MacroPinEdge::kNorth;
  }
  if (south_count == max_count) {
    return MacroPinEdge::kSouth;
  }
  if (east_count == max_count) {
    return MacroPinEdge::kEast;
  }
  return MacroPinEdge::kWest;
}

int32_t RTInterface::getPreferredConnLayerIdx(Pin& pin)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  Direction preferred_direction = pin.get_preferred_escape_direction();
  int32_t best_layer_idx = -1;
  int32_t best_layer_order = -1;
  int32_t fallback_layer_idx = -1;
  int32_t fallback_layer_order = -1;

  for (EXTLayerRect& pin_shape : pin.get_routing_shape_list()) {
    for (RoutingLayer& routing_layer : routing_layer_list) {
      if (routing_layer.get_layer_idx() != pin_shape.get_layer_idx()) {
        continue;
      }
      if (routing_layer.get_layer_order() > fallback_layer_order) {
        fallback_layer_order = routing_layer.get_layer_order();
        fallback_layer_idx = routing_layer.get_layer_idx();
      }
      if (routing_layer.get_prefer_direction() == preferred_direction && routing_layer.get_layer_order() > best_layer_order) {
        best_layer_order = routing_layer.get_layer_order();
        best_layer_idx = routing_layer.get_layer_idx();
      }
    }
  }
  return best_layer_idx == -1 ? fallback_layer_idx : best_layer_idx;
}

void RTInterface::output()
{
  outputTrackGrid();
  outputGCellGrid();
  outputNetList();
}

void RTInterface::outputTrackGrid()
{
  _design_source->outputTrackGrid(RTDM.getDatabase());
}

void RTInterface::outputGCellGrid()
{
  _design_source->outputGCellGrid(RTDM.getDatabase());
}

void RTInterface::outputNetList()
{
  _design_source->outputNetList(RTDM);
}

void RTInterface::initIDRC()
{
  std::string temp_directory_path = RTDM.getConfig().temp_directory_path;
  int32_t thread_number = RTDM.getConfig().thread_number;

  std::map<std::string, std::any> config_map;
  config_map.insert({"-temp_directory_path", RTUTIL.getString(temp_directory_path, "other_tools/idrc/")});
  config_map.insert({"-thread_number", thread_number});
  DRCI.initDRC(config_map, true);
  _idrc_initialized = true;
}

void RTInterface::destroyIDRC()
{
  if (!_idrc_initialized) {
    return;
  }
  DRCI.destroyDRC();
  _idrc_initialized = false;
}

void RTInterface::abortIDRC()
{
  DRCI.abortDRC();
  _idrc_initialized = false;
}

std::vector<Violation> RTInterface::getViolationList(std::vector<std::pair<EXTLayerRect*, bool>>& env_shape_list,
                                                     std::map<int32_t, std::vector<std::pair<EXTLayerRect*, bool>>>& net_pin_shape_map,
                                                     std::map<int32_t, std::vector<Segment<LayerCoord>*>>& net_result_map,
                                                     std::map<int32_t, std::vector<EXTLayerRect*>>& net_patch_map, std::set<ViolationType>& check_type_set,
                                                     std::vector<LayerRect>& check_region_list)
{
  std::vector<ids::Shape> ids_env_shape_list;
  ids_env_shape_list.reserve(env_shape_list.size());
  for (std::pair<EXTLayerRect*, bool>& env_shape : env_shape_list) {
    ids_env_shape_list.emplace_back(getIDSShape(-1, env_shape.first->getRealLayerRect(), env_shape.second));
  }
  for (auto& [net_idx, pin_shape_list] : net_pin_shape_map) {
    for (std::pair<EXTLayerRect*, bool>& pin_shape : pin_shape_list) {
      ids_env_shape_list.emplace_back(getIDSShape(net_idx, pin_shape.first->getRealLayerRect(), pin_shape.second));
    }
  }
  std::vector<ids::Shape> ids_result_shape_list;
  for (auto& [net_idx, segment_list] : net_result_map) {
    for (Segment<LayerCoord>* segment : segment_list) {
      for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, *segment)) {
        ids_result_shape_list.emplace_back(getIDSShape(net_idx, LayerRect(net_shape), net_shape.get_is_routing()));
      }
    }
  }
  for (auto& [net_idx, patch_set] : net_patch_map) {
    for (EXTLayerRect* patch : patch_set) {
      ids_result_shape_list.emplace_back(getIDSShape(net_idx, patch->getRealLayerRect(), true));
    }
  }
  std::set<std::string> ids_check_type_set;
  for (const ViolationType& check_type : check_type_set) {
    ids_check_type_set.insert(GetViolationTypeName()(check_type));
  }
  std::vector<ids::Shape> ids_check_region_list;
  ids_check_region_list.reserve(check_region_list.size());
  for (LayerRect& check_region : check_region_list) {
    ids_check_region_list.emplace_back(getIDSShape(-1, check_region, true));
  }
  std::vector<ids::Violation> ids_violation_list;
  {
    ids_violation_list = DRCI.getViolationList(ids_env_shape_list, ids_result_shape_list, ids_check_type_set, ids_check_region_list);
  }
  std::vector<Violation> violation_list;
  for (ids::Violation& ids_violation : ids_violation_list) {
    EXTLayerRect ext_layer_rect;
    ext_layer_rect.set_real_ll(ids_violation.ll_x, ids_violation.ll_y);
    ext_layer_rect.set_real_ur(ids_violation.ur_x, ids_violation.ur_y);
    ext_layer_rect.set_layer_idx(ids_violation.layer_idx);
    Violation violation;
    violation.set_violation_type(GetViolationTypeByName()(ids_violation.violation_type));
    violation.set_violation_shape(ext_layer_rect);
    violation.set_is_routing(ids_violation.is_routing);
    violation.set_violation_net_set(ids_violation.violation_net_set);
    violation.set_required_size(ids_violation.required_size);
    violation_list.push_back(violation);
  }
  return violation_list;
}

ids::Shape RTInterface::getIDSShape(int32_t net_idx, LayerRect layer_rect, bool is_routing)
{
  ids::Shape ids_shape;
  ids_shape.net_idx = net_idx;
  ids_shape.ll_x = layer_rect.get_ll_x();
  ids_shape.ll_y = layer_rect.get_ll_y();
  ids_shape.ur_x = layer_rect.get_ur_x();
  ids_shape.ur_y = layer_rect.get_ur_y();
  ids_shape.layer_idx = layer_rect.get_layer_idx();
  ids_shape.is_routing = is_routing;
  return ids_shape;
}



// private

RTInterface* RTInterface::_rt_interface_instance = nullptr;

}  // namespace irt
