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
/**
 * @File Name: dm_save.cpp
 * @Brief :
 * @Author : Yell (12112088@qq.com)
 * @Version : 1.0
 * @Creat Date : 2022-04-15
 *
 */

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

#include "utility/logger/Logger.hpp"
#include <fstream>
#include <iomanip>
#include <iostream>
#include <stdexcept>

#include "idm.h"
#include "liberty/Lib.hh"

namespace idm {

bool DataManager::save(std::string name, std::string def_path)
{
  std::string full_path = def_path + "/" + name + ".def";
  ECCLOG.info(ecc::Loc::current(), full_path);

  if (_idb_builder == nullptr) {
    return false;
  }

  if (def_path.empty()) {
    def_path = _config.get_output_path();
  }

  if (def_path.empty()) {
    return false;
  }

  full_path = def_path + "/" + name + ".def";

  if (!saveDef(full_path)) {
    return false;
  }

  return true;
}

bool DataManager::saveDef(string def_path)
{
  if (_idb_builder == nullptr || _idb_lef_service == nullptr || _layout == nullptr) {
    return false;
  }
  return _idb_builder->saveDef(def_path);
}

bool DataManager::saveLef(string lef_path)
{
  if (_idb_builder == nullptr || _idb_lef_service == nullptr || _layout == nullptr) {
    return false;
  }
  return _idb_builder->saveLef(lef_path);
}
bool DataManager::saveMacroTCL(string tcl_path)
{
  if (_idb_builder == nullptr || _idb_lef_service == nullptr || _layout == nullptr) {
    return false;
  }
  if (_design == nullptr || _layout->get_units() == nullptr || tcl_path.empty()) {
    return false;
  }
  std::ofstream out(tcl_path);
  if (!out.is_open()) {
    return false;
  }
  out << std::fixed << std::setprecision(6);
  std::string status = "fixed";
  auto dbu = _layout->get_units()->get_micron_dbu();
  for (auto& idb_inst : _design->get_instance_list()->get_instance_list()) {
    if (idb_inst->get_cell_master()->is_block()) {
      if (!idb_inst->is_placed() && !idb_inst->is_fixed()) {
        continue;
      }
      out << "placeInstance " << idb_inst->get_name() << " " << 1.* idb_inst->get_coordinate()->get_x() / dbu << " "
          << 1.* idb_inst->get_coordinate()->get_y() / dbu << " " << IdbEnum::GetInstance()->get_orient_type_str(idb_inst->get_orient())
          << std::endl;
      out << "setInstancePlacementStatus -status " << status << " -name " << idb_inst->get_name() << std::endl;
    }
  }
  return true;
}

void DataManager::saveVerilog(string verilog_path, std::set<std::string>&& exclude_cell_names /*={}*/,
                              bool is_add_space_for_escape_name, bool lec_clean, const vector<string>& liberty_files)
{
  if (_idb_builder == nullptr || _idb_lef_service == nullptr || _layout == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "idb_builder error.");
    return;
  }
  idb::VerilogLecOptions lec;
  lec.enabled = lec_clean;
  if (!liberty_files.empty()) {
    if (!lec_clean)
      throw std::invalid_argument("liberty_files requires lec_clean=True");
    // Load privately so exporting cannot replace the active timing libraries.
    const auto generation = loadLiberty(liberty_files);
    if (!generation)
      throw std::runtime_error("Failed to load Liberty files for LEC export");
    for (const auto& library : generation->get_libraries())
      for (const auto& cell : library->get_cells())
        for (const auto& pin : cell->get_supply_pins())
          lec.pg_pins.emplace(cell->get_cell_name(), pin.first);
  }
  _idb_builder->saveVerilog(verilog_path, exclude_cell_names, is_add_space_for_escape_name, lec);
}

bool DataManager::saveGDSII(string path, string layer_map_path /* = "" */)
{
  if (_idb_builder == nullptr || _idb_lef_service == nullptr || _layout == nullptr) {
    return false;
  }
  return _idb_builder->saveGDSII(path, layer_map_path);
}
bool DataManager::saveJSON(string path, string options)
{
  if (_idb_builder == nullptr || _idb_lef_service == nullptr || _layout == nullptr) {
    return false;
  }
  return _idb_builder->saveJSON(path, options);
}

bool DataManager::saveData(string data_path)
{
  if (_idb_builder == nullptr) {
    return false;
  }

  return _idb_builder->saveData(data_path);
}

bool DataManager::loadData(string data_path)
{
  resetData();
  _idb_builder = new IdbBuilder();

  if (!_idb_builder->loadData(data_path)) {
    return false;
  }

  _idb_lef_service = _idb_builder->get_lef_service();
  _idb_def_service = _idb_builder->get_def_service();
  _layout = get_idb_layout();
  _design = get_idb_design();

  return _idb_lef_service != nullptr && _idb_def_service != nullptr && _layout != nullptr && _design != nullptr;
}

}  // namespace idm
