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
#include "MJInterface.hpp"

#include <type_traits>

#include "AntennaChecker.hpp"
#include "AntennaRepairer.hpp"
#include "DEFCutter.hpp"
#include "DataManager.hpp"
#include "DefFlattener.hpp"
#include "DriverAnalyzer.hpp"
#include "FillerInserter.hpp"
#include "IdbDesign.h"
#include "IdbLayout.h"
#include "Logger.hpp"
#include "MetalInserter.hpp"
#include "Monitor.hpp"
#include "Utility.hpp"
#include "idm.h"

namespace imj {

// public

void MJInterface::destroyInst()
{
  if (_mj_interface_instance != nullptr) {
    delete _mj_interface_instance;
    _mj_interface_instance = nullptr;
  }
}

#if 1  // 外部调用MJ的API

#if 1  // iMJ

void MJInterface::initMJ(std::map<std::string, std::any> config_map)
{
  Logger::initInst();
  // clang-format off
  MJLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  MJLOG.info(Loc::current(), "___________  ___________   _____________________________________ ");
  MJLOG.info(Loc::current(), "___(_)__   |/  /_____  /   __  ___/__  __/__    |__  __ \\__  __/");
  MJLOG.info(Loc::current(), "__  /__  /|_/ /___ _  /    _____ \\__  /  __  /| |_  /_/ /_  /   ");
  MJLOG.info(Loc::current(), "_  / _  /  / / / /_/ /     ____/ /_  /   _  ___ |  _, _/_  /     ");
  MJLOG.info(Loc::current(), "/_/  /_/  /_/  \\____/      /____/ /_/    /_/  |_/_/ |_| /_/     ");
  MJLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  // clang-format on
  MJLOG.printLogFilePath();
  //////////////////////////////////////////////////////
  //////////////////////////////////////////////////////
  //////////////////////////////////////////////////////
  Monitor monitor;
  MJLOG.info(Loc::current(), "Starting...");

  DataManager::initInst();
  MJDM.input(config_map);

  MJLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

MJInterface::FillResult MJInterface::insertFiller(std::map<std::string, std::any> config_map)
{
  FillerInserter::initInst();
  const auto stats = MJFI.insert(config_map);
  FillerInserter::destroyInst();
  return {stats.inserted, stats.unfilled_sites, stats.short_gaps, stats.inserted_area_dbu2};
}

void MJInterface::insertMetal(std::map<std::string, std::any> config_map)
{
  MetalInserter::initInst();
  MJMI.insert(config_map);
  MetalInserter::destroyInst();
}

void MJInterface::checkAntenna(std::map<std::string, std::any> config_map)
{
  AntennaChecker::initInst();
  MJAC.check(config_map);
  AntennaChecker::destroyInst();
}

bool MJInterface::repairAntenna(std::map<std::string, std::any> config_map)
{
  AntennaRepairer::initInst();
  ARSummary summary = MJAR.repair(config_map);
  AntennaRepairer::destroyInst();
  return summary.ok;
}

void MJInterface::flattenDef(std::map<std::string, std::any> config_map)
{
  DefFlattener::initInst();
  MJDF.flatten(config_map);
  DefFlattener::destroyInst();
}

void MJInterface::analyzeDriver()
{
  DriverAnalyzer::initInst();
  MJDA.analyze();
  DriverAnalyzer::destroyInst();
}

void MJInterface::cutDEF(std::map<std::string, std::any> config_map)
{
  DEFCutter::initInst();
  MJDC.cut(config_map);
  DEFCutter::destroyInst();
}

void MJInterface::destroyMJ()
{
  Monitor monitor;
  MJLOG.info(Loc::current(), "Starting...");

  MJDM.output();
  DataManager::destroyInst();

  MJLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());

  MJLOG.printLogFilePath();
  // clang-format off
  MJLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  MJLOG.info(Loc::current(), "___________  ___________   _____________________   _____________________  __ ");
  MJLOG.info(Loc::current(), "___(_)__   |/  /_____  /   ___  ____/___  _/__  | / /___  _/_  ___/__  / / / ");
  MJLOG.info(Loc::current(), "__  /__  /|_/ /___ _  /    __  /_    __  / __   |/ / __  / _____ \\__  /_/ / ");
  MJLOG.info(Loc::current(), "_  / _  /  / / / /_/ /     _  __/   __/ /  _  /|  / __/ /  ____/ /_  __  /   ");
  MJLOG.info(Loc::current(), "/_/  /_/  /_/  \\____/      /_/      /___/  /_/ |_/  /___/  /____/ /_/ /_/   ");
  MJLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  // clang-format on
  Logger::destroyInst();
}

#endif

#endif

#if 1  // MJ调用外部的API

#if 1  // TopData

#if 1  // input

void MJInterface::input(std::map<std::string, std::any>& config_map)
{
  wrapConfig(config_map);
}

void MJInterface::wrapConfig(std::map<std::string, std::any>& config_map)
{
  MJDM.getConfig().temp_directory_path = MJUTIL.getConfigValue<std::string>(config_map, "-temp_directory_path", "./mj_temp_directory");
}

void MJInterface::wrapDriverDesign(DAModel& da_model)
{
  idb::IdbDesign* design = dmInst->get_idb_design();
  if (design == nullptr) {
    MJLOG.error(Loc::current(), "No design loaded for driver analysis.");
  }
  da_model.set_design_name(design->get_design_name());
  std::set<std::string> pg_net_name_set = getDriverPGNetNameSet(design);
  da_model.set_excluded_pg_net_num(static_cast<int32_t>(pg_net_name_set.size()));
  std::map<std::string, int32_t> net_idx_map;
  for (int32_t special = 0; special < 2; special++) {
    int32_t count = special ? design->get_special_net_list()->get_num() : design->get_net_list()->get_num();
    for (int32_t idx = 0; idx < count; idx++) {
      idb::IdbNet* net = special ? nullptr : design->get_net_list()->get_net_list()[idx];
      idb::IdbSpecialNet* pg_net = special ? design->get_special_net_list()->get_net_list()[idx] : nullptr;
      std::string net_name = special ? pg_net->get_net_name() : net->get_net_name();
      if (pg_net_name_set.contains(net_name)) {
        continue;
      }
      DANet da_net;
      da_net.set_name(net_name);
      for (int32_t io = 0; io < 2; io++) {
        std::vector<idb::IdbPin*> pin_list
            = special ? getSpecialNetPinList(design, pg_net, io != 0) : (io ? net->get_io_pins() : net->get_instance_pin_list())->get_pin_list();
        for (idb::IdbPin* pin : pin_list) {
          da_net.get_pin_list().push_back(wrapDriverPin(pin, io != 0));
        }
      }
      if (net_idx_map.contains(da_net.get_name())) {
        std::vector<DAPin>& pin_list = da_model.get_net_list()[net_idx_map[da_net.get_name()]].get_pin_list();
        pin_list.insert(pin_list.end(), da_net.get_pin_list().begin(), da_net.get_pin_list().end());
      } else {
        net_idx_map[da_net.get_name()] = static_cast<int32_t>(da_model.get_net_list().size());
        da_model.get_net_list().push_back(da_net);
      }
    }
  }
}

std::set<std::string> MJInterface::getDriverPGNetNameSet(idb::IdbDesign* design)
{
  std::set<std::string> pg_net_name_set;
  const auto isPgTerm = [](idb::IdbTerm* term) {
    return term != nullptr && (term->get_type() == idb::IdbConnectType::kPower || term->get_type() == idb::IdbConnectType::kGround);
  };
  const auto hasPgPinInList = [&](const std::vector<idb::IdbPin*>& pins) {
    for (idb::IdbPin* pin : pins) {
      if (pin != nullptr && isPgTerm(pin->get_term())) {
        return true;
      }
    }
    return false;
  };

  // Pre-collect which terminal names exist as power/ground vs non-PG across present cell masters
  // so wildcard SPECIALNETS (e.g. "* VDD") never scan 1M post-filler instances merely to classify PG nets.
  std::unordered_map<std::string, bool> present_term_has_pg;
  if (design->get_instance_list() != nullptr) {
    std::unordered_set<idb::IdbCellMaster*> seen_masters;
    for (idb::IdbInstance* instance : design->get_instance_list()->get_instance_list()) {
      if (instance == nullptr || instance->get_cell_master() == nullptr) {
        continue;
      }
      idb::IdbCellMaster* master = instance->get_cell_master();
      if (!seen_masters.insert(master).second) {
        continue;
      }
      for (idb::IdbTerm* term : master->get_term_list()) {
        if (term == nullptr) {
          continue;
        }
        auto [it, inserted] = present_term_has_pg.try_emplace(term->get_name(), isPgTerm(term));
        if (!inserted && isPgTerm(term)) {
          it->second = true;
        }
      }
    }
  }

  // Classify the whole logical net before wrapping either its NETS or SPECIALNETS record.
  for (int32_t special = 0; special < 2; special++) {
    int32_t count = special ? design->get_special_net_list()->get_num() : design->get_net_list()->get_num();
    for (int32_t idx = 0; idx < count; idx++) {
      idb::IdbNet* net = special ? nullptr : design->get_net_list()->get_net_list()[idx];
      idb::IdbSpecialNet* special_net = special ? design->get_special_net_list()->get_net_list()[idx] : nullptr;
      idb::IdbConnectType type = special ? special_net->get_connect_type() : net->get_connect_type();
      bool is_pg = type == idb::IdbConnectType::kPower || type == idb::IdbConnectType::kGround;
      if (!is_pg) {
        if (special) {
          is_pg = hasPgPinInList(special_net->get_instance_pin_list()->get_pin_list()) || hasPgPinInList(special_net->get_io_pins()->get_pin_list());
          if (!is_pg) {
            for (const std::string& term_name : special_net->get_pin_string_list()) {
              auto it = present_term_has_pg.find(term_name);
              if (it != present_term_has_pg.end() && it->second) {
                is_pg = true;
                break;
              }
            }
          }
        } else {
          is_pg = hasPgPinInList(net->get_instance_pin_list()->get_pin_list()) || hasPgPinInList(net->get_io_pins()->get_pin_list());
        }
      }
      if (is_pg) {
        pg_net_name_set.insert(special ? special_net->get_net_name() : net->get_net_name());
      }
    }
  }
  return pg_net_name_set;
}

std::vector<idb::IdbPin*> MJInterface::getSpecialNetPinList(idb::IdbDesign* design, idb::IdbSpecialNet* net, bool is_io)
{
  std::vector<idb::IdbPin*> pin_list = (is_io ? net->get_io_pins() : net->get_instance_pin_list())->get_pin_list();
  if (!is_io && !net->get_pin_string_list().empty() && design->get_instance_list() != nullptr) {
    const auto& instances = design->get_instance_list()->get_instance_list();
    std::vector<std::string> unique_terms;
    unique_terms.reserve(net->get_pin_string_list().size());
    for (const std::string& term_name : net->get_pin_string_list()) {
      if (std::find(unique_terms.begin(), unique_terms.end(), term_name) == unique_terms.end()) {
        unique_terms.push_back(term_name);
      }
    }

    // Cache matching terminal names per cell master so masters lacking wildcard PG pins are skipped in O(1).
    std::unordered_map<idb::IdbCellMaster*, std::vector<const std::string*>> master_matching_terms;
    std::unordered_set<idb::IdbPin*> pin_set;
    pin_set.reserve(pin_list.size() + instances.size() * unique_terms.size());
    for (idb::IdbPin* existing : pin_list) {
      pin_set.insert(existing);
    }
    pin_list.reserve(pin_list.size() + instances.size());

    for (idb::IdbInstance* instance : instances) {
      if (instance == nullptr) {
        continue;
      }
      idb::IdbCellMaster* master = instance->get_cell_master();
      if (master != nullptr) {
        auto [it, inserted] = master_matching_terms.try_emplace(master);
        if (inserted) {
          for (const std::string& term_name : unique_terms) {
            for (idb::IdbTerm* term : master->get_term_list()) {
              if (term != nullptr && term->get_name() == term_name) {
                it->second.push_back(&term_name);
                break;
              }
            }
          }
        }
        for (const std::string* term_ptr : it->second) {
          idb::IdbPin* pin = instance->get_pin_by_term(*term_ptr);
          if (pin != nullptr && pin_set.insert(pin).second) {
            pin_list.push_back(pin);
          }
        }
      } else {
        for (const std::string& term_name : unique_terms) {
          idb::IdbPin* pin = instance->get_pin_by_term(term_name);
          if (pin != nullptr && pin_set.insert(pin).second) {
            pin_list.push_back(pin);
          }
        }
      }
    }
  }
  return pin_list;
}

DAPin MJInterface::wrapDriverPin(idb::IdbPin* pin, bool is_io)
{
  DAPin da_pin;
  da_pin.set_pin_name(pin->get_pin_name());
  da_pin.set_is_io(is_io);
  if (!is_io && pin->get_instance() != nullptr) {
    da_pin.set_instance_name(pin->get_instance()->get_name());
    idb::IdbCellMaster* cell_master = pin->get_instance()->get_cell_master();
    da_pin.set_is_pad(cell_master != nullptr && cell_master->is_pad());
  }
  idb::IdbConnectDirection direction = pin->get_term() == nullptr ? idb::IdbConnectDirection::kNone : pin->get_term()->get_direction();
  if (direction == idb::IdbConnectDirection::kInput) {
    da_pin.set_type(is_io ? DAPinType::kDriver : DAPinType::kLoad);
  } else if (direction == idb::IdbConnectDirection::kOutput || direction == idb::IdbConnectDirection::kOutputTriState) {
    da_pin.set_type(is_io ? DAPinType::kLoad : DAPinType::kDriver);
  } else if (direction == idb::IdbConnectDirection::kInOut) {
    da_pin.set_type(DAPinType::kInout);
  }
  return da_pin;
}

void MJInterface::wrapCutDesign(DCModel& dc_model)
{
  if (dmInst->get_idb_design() == nullptr || dmInst->get_idb_layout() == nullptr) {
    MJLOG.error(Loc::current(), "Load LEF and DEF before cut_def.");
  }
  dc_model.set_design_name(dmInst->get_idb_design()->get_design_name());
  wrapCutFloorplan(dc_model);
  wrapCutObjectList(dc_model);
  wrapCutNetList(dc_model);
}

void MJInterface::wrapCutFloorplan(DCModel& dc_model)
{
  idb::IdbLayout* layout = dmInst->get_idb_layout();
  dc_model.set_micron_dbu(layout->get_units()->get_micron_dbu());
  dc_model.set_input_die(wrapCutRect(layout->get_die()->get_bounding_box()));
  if (dc_model.get_micron_dbu() <= 0 || !dc_model.get_input_die().isValid() || layout->get_die()->get_points().size() != 2) {
    MJLOG.error(Loc::current(), "cut_def requires a rectangular DIEAREA and valid database units.");
  }
  int32_t idx = 0;
  for (idb::IdbRow* row : layout->get_rows()->get_row_list()) {
    DCGrid grid;
    grid.set_source_idx(idx++);
    grid.set_origin({row->get_original_coordinate()->get_x(), row->get_original_coordinate()->get_y()});
    grid.set_count({row->get_row_num_x(), row->get_row_num_y()});
    grid.set_step({row->get_step_x(), row->get_step_y()});
    grid.set_extent({row->get_site()->get_width(), row->get_site()->get_height()});
    idb::IdbOrient orient = row->get_orient();
    if (orient == idb::IdbOrient::kW_R90 || orient == idb::IdbOrient::kE_R270 || orient == idb::IdbOrient::kFE_MY90 || orient == idb::IdbOrient::kFW_MX90) {
      std::swap(grid.get_extent()[0], grid.get_extent()[1]);
    }
    dc_model.get_row_list().push_back(grid);
  }
  idx = 0;
  for (idb::IdbTrackGrid* track : layout->get_track_grid_list()->get_track_grid_list()) {
    DCGrid grid;
    grid.set_source_idx(idx++);
    int32_t axis = track->get_track()->get_direction() == idb::IdbTrackDirection::kDirectionX ? 0 : 1;
    grid.set_axis(axis);
    grid.get_origin()[axis] = track->get_track()->get_start();
    grid.get_count()[axis] = track->get_track_num();
    grid.get_step()[axis] = track->get_track()->get_pitch();
    dc_model.get_track_list().push_back(grid);
  }
  idx = 0;
  for (idb::IdbGCellGrid* gcell : layout->get_gcell_grid_list()->get_gcell_grid_list()) {
    DCGrid grid;
    grid.set_source_idx(idx++);
    int32_t axis = gcell->get_direction() == idb::IdbTrackDirection::kDirectionX ? 0 : 1;
    grid.set_axis(axis);
    grid.get_origin()[axis] = gcell->get_start();
    grid.get_count()[axis] = gcell->get_num();
    grid.get_step()[axis] = gcell->get_space();
    dc_model.get_gcell_list().push_back(grid);
  }
}

DCRect MJInterface::wrapCutRect(idb::IdbRect* rect)
{
  return DCRect(rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y());
}

void MJInterface::wrapCutObjectList(DCModel& dc_model)
{
  idb::IdbDesign* design = dmInst->get_idb_design();
  int32_t idx = 0;
  for (idb::IdbInstance* instance : design->get_instance_list()->get_instance_list()) {
    DCObject object;
    object.set_source_idx(idx++);
    object.set_name(instance->get_name());
    if (instance->get_status() == idb::IdbPlacementStatus::kPlaced || instance->get_status() == idb::IdbPlacementStatus::kFixed
        || instance->get_status() == idb::IdbPlacementStatus::kCover) {
      object.get_rect_list().push_back(wrapCutRect(instance->get_bounding_box()));
    }
    dc_model.get_instance_list().push_back(object);
  }
  idx = 0;
  for (idb::IdbPin* pin : design->get_io_pin_list()->get_pin_list()) {
    DCObject object;
    object.set_source_idx(idx++);
    object.set_name(pin->get_pin_name());
    for (DCLayerRect& shape : wrapCutPinShapeList(pin)) {
      object.get_rect_list().push_back(shape.get_rect());
    }
    dc_model.get_io_pin_list().push_back(object);
  }
  idx = 0;
  for (idb::IdbBlockage* blockage : design->get_blockage_list()->get_blockage_list()) {
    DCObject object;
    object.set_source_idx(idx++);
    for (idb::IdbRect* rect : blockage->get_rect_list()) {
      object.get_rect_list().push_back(wrapCutRect(rect));
    }
    dc_model.get_blockage_list().push_back(object);
  }
  idx = 0;
  for (idb::IdbFill* fill : design->get_fill_list()->get_fill_list()) {
    if (fill->get_type() == idb::IdbFill::kLayer) {
      DCObject object;
      object.set_source_idx(idx);
      for (idb::IdbRect* rect : fill->get_layer()->get_rect_list()) {
        object.get_rect_list().push_back(wrapCutRect(rect));
      }
      dc_model.get_fill_list().push_back(object);
    } else if (fill->get_type() == idb::IdbFill::kVia) {
      int32_t part_idx = 0;
      for (idb::IdbCoordinate<int32_t>* coord : fill->get_via()->get_coordinate_list()) {
        DCObject object;
        object.set_source_idx(idx);
        object.set_part_idx(part_idx++);
        std::unique_ptr<idb::IdbVia> via(fill->get_via()->get_via()->clone());
        via->set_coordinate(coord->get_x(), coord->get_y());
        object.get_rect_list().push_back(wrapCutViaRect(via.get()));
        dc_model.get_fill_list().push_back(object);
      }
    }
    idx++;
  }
  idx = 0;
  for (idb::IdbRegion* region : design->get_region_list()->get_region_list()) {
    DCObject object;
    object.set_source_idx(idx++);
    for (idb::IdbRect* rect : region->get_boundary()) {
      object.get_rect_list().push_back(wrapCutRect(rect));
    }
    dc_model.get_region_list().push_back(object);
  }
  idx = 0;
  for (idb::IdbSlot* slot : design->get_slot_list()->get_slot_list()) {
    DCObject object;
    object.set_source_idx(idx++);
    for (idb::IdbRect* rect : slot->get_rect_list()) {
      object.get_rect_list().push_back(wrapCutRect(rect));
    }
    dc_model.get_slot_list().push_back(object);
  }
}

std::vector<DCLayerRect> MJInterface::wrapCutPinShapeList(idb::IdbPin* pin)
{
  std::vector<DCLayerRect> shape_list;
  if (pin->get_term() == nullptr) {
    return shape_list;
  }
  std::vector<idb::IdbPlacementStatus> status_list;
  if (pin->is_io_pin()) {
    if (pin->get_term()->is_port_exist()) {
      for (idb::IdbPort* port : pin->get_term()->get_port_list()) {
        status_list.push_back(port->get_placement_status());
      }
    } else {
      status_list.push_back(pin->get_term()->get_placement_status());
    }
  } else if (pin->get_instance() != nullptr) {
    status_list.push_back(pin->get_instance()->get_status());
  }
  if (status_list.empty()) {
    return shape_list;
  }
  for (idb::IdbPlacementStatus status : status_list) {
    if (status != idb::IdbPlacementStatus::kPlaced && status != idb::IdbPlacementStatus::kFixed && status != idb::IdbPlacementStatus::kCover) {
      return shape_list;
    }
  }
  for (idb::IdbLayerShape* shape : pin->get_port_box_list()) {
    if (shape->get_layer() == nullptr || !shape->get_layer()->is_routing()) {
      continue;
    }
    for (idb::IdbRect* rect : shape->get_rect_list()) {
      shape_list.emplace_back(shape->get_layer()->get_name(), wrapCutRect(rect));
    }
  }
  for (idb::IdbVia* via : pin->get_via_list()) {
    std::vector<DCLayerRect> via_shape_list = wrapCutViaShapeList(via);
    shape_list.insert(shape_list.end(), via_shape_list.begin(), via_shape_list.end());
  }
  return shape_list;
}

std::vector<DCLayerRect> MJInterface::wrapCutViaShapeList(idb::IdbVia* via)
{
  std::vector<DCLayerRect> shape_list;
  idb::IdbLayerShape bottom = via->get_bottom_layer_shape();
  idb::IdbLayerShape top = via->get_top_layer_shape();
  for (idb::IdbLayerShape* shape : {&bottom, &top}) {
    for (idb::IdbRect* rect : shape->get_rect_list()) {
      shape_list.emplace_back(shape->get_layer()->get_name(), wrapCutRect(rect), shape == &bottom ? via->get_mask().bottom : via->get_mask().top);
    }
  }
  return shape_list;
}

DCRect MJInterface::wrapCutViaRect(idb::IdbVia* via)
{
  idb::IdbRect bottom = via->get_bottom_bounding_box();
  idb::IdbRect top = via->get_top_bounding_box();
  idb::IdbRect cut = via->get_cut_bounding_box();
  return DCRect(std::min({bottom.get_low_x(), top.get_low_x(), cut.get_low_x()}), std::min({bottom.get_low_y(), top.get_low_y(), cut.get_low_y()}),
                std::max({bottom.get_high_x(), top.get_high_x(), cut.get_high_x()}), std::max({bottom.get_high_y(), top.get_high_y(), cut.get_high_y()}));
}

void MJInterface::wrapCutNetList(DCModel& dc_model)
{
  idb::IdbDesign* design = dmInst->get_idb_design();
  std::unordered_map<idb::IdbInstance*, int32_t> instance_idx_map;
  std::unordered_map<idb::IdbPin*, int32_t> io_idx_map;
  for (DCObject& object : dc_model.get_instance_list()) {
    instance_idx_map[design->get_instance_list()->get_instance_list()[object.get_source_idx()]] = object.get_source_idx();
  }
  for (DCObject& object : dc_model.get_io_pin_list()) {
    io_idx_map[design->get_io_pin_list()->get_pin_list()[object.get_source_idx()]] = object.get_source_idx();
  }
  for (int32_t special = 0; special < 2; special++) {
    int32_t count = special ? design->get_special_net_list()->get_num() : design->get_net_list()->get_num();
    for (int32_t idx = 0; idx < count; idx++) {
      DCNet net;
      net.set_source_idx(idx);
      net.set_is_special(special != 0);
      idb::IdbNet* regular_net = special ? nullptr : design->get_net_list()->get_net_list()[idx];
      idb::IdbSpecialNet* special_net = special ? design->get_special_net_list()->get_net_list()[idx] : nullptr;
      net.set_name(special ? special_net->get_net_name() : regular_net->get_net_name());
      idb::IdbConnectType net_type = special ? special_net->get_connect_type() : regular_net->get_connect_type();
      net.set_is_pg(net_type == idb::IdbConnectType::kPower || net_type == idb::IdbConnectType::kGround);
      for (int32_t io = 0; io < 2; io++) {
        std::vector<idb::IdbPin*> pin_list = special ? getSpecialNetPinList(design, special_net, io != 0)
                                                     : (io ? regular_net->get_io_pins() : regular_net->get_instance_pin_list())->get_pin_list();
        for (idb::IdbPin* pin : pin_list) {
          DCConnection connection;
          connection.set_is_io(io != 0);
          connection.set_pin_name(pin->get_pin_name());
          connection.set_pin_type(wrapCutPinType(pin));
          connection.set_layer_name_set(wrapCutPinLayerNameSet(pin));
          connection.set_shape_list(wrapCutPinShapeList(pin));
          if ((io && !io_idx_map.contains(pin)) || (!io && !instance_idx_map.contains(pin->get_instance()))) {
            MJLOG.error(Loc::current(), "Invalid pin owner on net ", net.get_name());
          }
          connection.set_object_idx(io ? io_idx_map[pin] : instance_idx_map[pin->get_instance()]);
          net.get_connection_list().push_back(connection);
        }
      }
      wrapCutRouteList(net);
      dc_model.get_net_list().push_back(net);
    }
  }
}

DCPinType MJInterface::wrapCutPinType(idb::IdbPin* pin)
{
  idb::IdbConnectDirection direction = pin->get_term() == nullptr ? idb::IdbConnectDirection::kNone : pin->get_term()->get_direction();
  if (direction == idb::IdbConnectDirection::kInput) {
    return DCPinType::kInput;
  }
  if (direction == idb::IdbConnectDirection::kOutput || direction == idb::IdbConnectDirection::kOutputTriState) {
    return DCPinType::kOutput;
  }
  if (direction == idb::IdbConnectDirection::kInOut) {
    return DCPinType::kInout;
  }
  return DCPinType::kNone;
}

std::set<std::string> MJInterface::wrapCutPinLayerNameSet(idb::IdbPin* pin)
{
  std::set<std::string> layer_name_set;
  if (pin->get_term() == nullptr) {
    return layer_name_set;
  }
  // Terminal layers are valid even when the pin has no placed geometry.
  for (idb::IdbPort* port : pin->get_term()->get_port_list()) {
    for (idb::IdbLayerShape* shape : port->get_layer_shape()) {
      if (shape->get_layer() != nullptr && shape->get_layer()->is_routing() && !shape->get_rect_list().empty()) {
        layer_name_set.insert(shape->get_layer()->get_name());
      }
    }
    for (idb::IdbVia* via : port->get_via_list()) {
      for (DCLayerRect& shape : wrapCutViaShapeList(via)) {
        layer_name_set.insert(shape.get_layer_name());
      }
    }
  }
  return layer_name_set;
}

void MJInterface::wrapCutRouteList(DCNet& net)
{
  idb::IdbDesign* design = dmInst->get_idb_design();
  auto append = [&](auto* list) {
    constexpr bool special = std::is_same_v<decltype(list), idb::IdbSpecialWireList*>;
    const auto& wires = list->get_wire_list();
    for (size_t i = 0; i < wires.size(); ++i) {
      int32_t j = 0;
      for (auto* segment : wires[i]->segments()) {
        auto* layer = segment->get_layer();
        if ((!layer || !layer->is_routing()) && !(special && !layer && segment->is_via() && segment->get_point_list().size() <= 1)) {
          MJLOG.error(Loc::current(), "Missing routing layer on net ", net.get_name());
        }
        DCRoute route;
        route.set_special_wire(special);
        route.set_mask(segment->get_mask());
        route.set_wire_idx(static_cast<int32_t>(i));
        route.set_segment_idx(j++);
        if (layer)
          route.set_layer_name(layer->get_name());
        if constexpr (special) {
          int32_t edge = 0;
          for (auto& rect : segment->get_metal_rects()) {
            route.set_mask(segment->get_mask(edge));
            route.set_edge_idx(edge < static_cast<int32_t>(segment->get_point_list().size()) - 1 ? edge : -1);
            route.set_rect(wrapCutRect(&rect));
            net.get_route_list().push_back(route);
            ++edge;
          }
        } else if (segment->is_rect()) {
          auto rect = segment->get_segment_rect();
          route.set_rect(wrapCutRect(&rect));
          net.get_route_list().push_back(route);
        } else {
          segment->for_each_wire_rect([&](size_t edge, idb::IdbRect rect) {
            auto* start = segment->get_point(edge);
            auto* end = segment->get_point(edge + 1);
            route.set_edge_idx(static_cast<int32_t>(edge));
            if (segment->get_effective_width() <= 0 || (start->get_x() != end->get_x() && start->get_y() != end->get_y())) {
              MJLOG.error(Loc::current(), "cut_def supports positive-width Manhattan wires only.");
            }
            route.set_rect(wrapCutRect(&rect));
            net.get_route_list().push_back(route);
          });
        }
        route.set_edge_idx(-1);
        int32_t via_idx = 0;
        for (auto* via : segment->get_via_list()) {
          route.set_via_idx(via_idx++);
          route.set_rect(wrapCutViaRect(via));
          route.set_via_shape_list(wrapCutViaShapeList(via));
          net.get_route_list().push_back(route);
        }
      }
    }
  };
  if (net.get_is_special()) {
    append(design->get_special_net_list()->get_net_list()[net.get_source_idx()]->get_wire_list());
  } else {
    auto* owner = design->get_net_list()->get_net_list()[net.get_source_idx()];
    append(owner->get_wire_list());
    if (owner->has_special_wires()) {
      append(owner->get_special_wire_list());
    }
  }
}

#endif

#if 1  // output

void MJInterface::output()
{
}

#endif

#endif

#endif

// private

MJInterface* MJInterface::_mj_interface_instance = nullptr;

}  // namespace imj
