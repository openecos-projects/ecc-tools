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
 * @File Name: data_manager.cpp
 * @Brief :
 * @Author : Yell (12112088@qq.com)
 * @Version : 1.0
 * @Creat Date : 2022-04-15
 *
 */

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

#include "idm.h"

#include <algorithm>
#include <cassert>
#include <limits>
#include <stdexcept>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ReplayCapture.h"
#include "utility/logger/Logger.hpp"
namespace idm {

namespace {

void commitPlacement(IdbInstance* instance, int32_t x, int32_t y, IdbOrient orient)
{
  instance->set_orient(orient, false);
  instance->set_coodinate(x, y, false);
  instance->set_status(IdbPlacementStatus::kPlaced);
  instance->set_bounding_box();
  for (auto* pin : instance->get_pin_list()->get_pin_list()) {
    auto* term = pin->get_term();
    if (term == nullptr || term->get_port_number() <= 0) {
      continue;
    }
    pin->set_average_coordinate(x + term->get_average_position().get_x(), y + term->get_average_position().get_y());
    pin->set_bounding_box();
    pin->set_grid_coordinate();
  }
  instance->set_halo_coodinate();
  instance->set_obs_box_list();
}

}  // namespace

DataManager* DataManager::_instance = nullptr;

bool DataManager::initConfig(string config_path)
{
  return _config.initConfig(config_path);
}

bool DataManager::init(string config_path)
{
  if (_idb_builder == nullptr) {
    _idb_builder = new IdbBuilder();
  }

  if (!initConfig(config_path)) {
    return false;
  }

  if (!initLef(std::vector<std::string>{_config.get_tech_lef_path()}, true)) {
    return false;
  }

  if (!initLef(_config.get_lef_paths())) {
    return false;
  }

  if (!initDef(_config.get_def_path())) {
    return false;
  }

  return true;
}

void DataManager::reset()
{
  ecc::replay::reset();
  resetData();
  _config = DataConfig();
}

void DataManager::resetData()
{
  std::lock_guard<std::mutex> liberty_load_lock(_liberty_load_mutex);
  if (_idb_verilog_service != nullptr) {
    delete _idb_verilog_service;
    _idb_verilog_service = nullptr;
  }

  delete _idb_builder;
  _idb_builder = nullptr;

  _idb_def_service = nullptr;
  _idb_lef_service = nullptr;
  _design = nullptr;
  _layout = nullptr;
  {
    std::lock_guard<std::mutex> liberty_generation_lock(_liberty_generation_mutex);
    _liberty_generation.reset();
  }
  _spef_reader.reset();
  _vcd_reader.reset();
}

std::shared_ptr<const RawLibertyGeneration> DataManager::get_liberty_generation() const
{
  std::lock_guard<std::mutex> lock(_liberty_generation_mutex);
  return _liberty_generation;
}

bool DataManager::readLef(string config_path)
{
  if (_idb_builder == nullptr) {
    _idb_builder = new IdbBuilder();
  }

  if (!initConfig(config_path)) {
    return false;
  }

  // tech lef
  if (!initLef(std::vector<std::string>{_config.get_tech_lef_path()}, true)) {
    return false;
  }
  // lef
  if (!initLef(_config.get_lef_paths())) {
    return false;
  }

  return true;
}

bool DataManager::readLef(vector<string> lef_paths, bool b_techlef)
{
  if (_idb_builder == nullptr) {
    _idb_builder = new IdbBuilder();
  }

  if (!initLef(lef_paths, b_techlef)) {
    return false;
  }

  return true;
}

void DataManager::write_placement_back(const double* x, const double* y, std::size_t len)
{
  std::size_t i = 0;
  ECCLOG.info(ecc::Loc::current(), "write_placement_back start. Db address is ", this);
  ECCLOG.info(ecc::Loc::current(), "write_placement_back start. idb_design address is ", this->get_idb_design());
  if (x == nullptr || y == nullptr || len == 0) {
    ECCLOG.info(ecc::Loc::current(), "WriteBack placement finished!!");
    return;
  }
  // Validate both axes before changing any instances. The comparisons also reject NaN.
  const auto in_range
      = [](double value) { return value >= std::numeric_limits<int32_t>::min() && value <= std::numeric_limits<int32_t>::max(); };
  for (std::size_t j = 0; j < len; ++j) {
    if (!in_range(x[j]) || !in_range(y[j])) {
      throw std::invalid_argument("Placement coordinates must be finite and within the int32 DBU range");
    }
  }
  auto const& row_list = this->get_idb_layout()->get_rows()->get_row_list();
  std::vector<std::pair<int32_t, IdbRow*>> sorted_rows;
  sorted_rows.reserve(row_list.size());
  IdbRow* last_row = nullptr;
  int32_t last_y = 0;
  for (auto* row : row_list) {
    int32_t row_y = row->get_original_coordinate()->get_y();
    if (last_row == nullptr || row_y > last_y) {
      last_row = row;
      last_y = row_y;
    }
    sorted_rows.emplace_back(row_y, row);
  }
  std::stable_sort(sorted_rows.begin(), sorted_rows.end(), [](auto const& lhs, auto const& rhs) { return lhs.first < rhs.first; });
  for (auto name : this->get_idb_design()->m_instID2Name) {
    // std::string name;
    if (i >= len) {
      break;
    }

    auto inst = this->get_idb_design()->get_instance_list()->find_instance(name);
    if (inst == nullptr) {
      i++;
      continue;
    }
    const auto xx = static_cast<int32_t>(x[i]);
    const auto yy = static_cast<int32_t>(y[i]);
    auto orient = IdbOrient::kN_R0;
    auto* cell_master = inst->get_cell_master();
    if (cell_master == nullptr) {
      i++;
      continue;
    }
    if (!cell_master->is_block()) {
      if (sorted_rows.empty()) {
        i++;
        continue;
      }
      auto it = std::lower_bound(sorted_rows.begin(), sorted_rows.end(), yy,
                                 [](auto const& entry, int32_t y_val) { return entry.first < y_val; });
      IdbRow* matched_row = (it != sorted_rows.end()) ? it->second : last_row;
      if (matched_row == nullptr) {
        i++;
        continue;
      }
      orient = matched_row->get_orient();
    } else {
      orient = inst->get_orient();
    }
    commitPlacement(inst, xx, yy, orient);
    i++;
    // flag = true;
  }
  // output hpwl
  ECCLOG.info(ecc::Loc::current(), "WriteBack placement finished!!");
  // ECCLOG.info(ecc::Loc::current(), "WriteBack double finished, Current Contest DB Total HPWL: ",
  //              contest_db->obtainTotalHPWL());

  return;
}

std::size_t DataManager::write_selected_placement_back(const std::vector<InstancePlacementUpdate>& updates)
{
  auto* design = get_idb_design();
  if (design == nullptr || design->get_instance_list() == nullptr) {
    throw std::runtime_error("Cannot write selected placement without an active iDB design");
  }

  std::unordered_set<std::string> names;
  std::vector<IdbInstance*> instances;
  instances.reserve(updates.size());
  for (const auto& update : updates) {
    if (!names.insert(update.instance_name).second) {
      throw std::invalid_argument("Selected placement contains duplicate instance " + update.instance_name);
    }
    auto* instance = design->get_instance_list()->find_instance(update.instance_name);
    if (instance == nullptr) {
      throw std::runtime_error("Selected placement instance no longer exists: " + update.instance_name);
    }
    if (instance->get_id() != update.expected_instance_id) {
      throw std::runtime_error("Selected placement no longer refers to the same instance: " + update.instance_name);
    }
    auto* cell_master = instance->get_cell_master();
    if (cell_master == nullptr || !cell_master->is_block()) {
      throw std::runtime_error("Selected placement instance is no longer a hard macro: " + update.instance_name);
    }
    instances.push_back(instance);
  }

  for (std::size_t index = 0; index < updates.size(); ++index) {
    const auto& update = updates[index];
    commitPlacement(instances[index], update.x, update.y, update.orient);
  }
  return updates.size();
}

bool DataManager::readDef(string path)
{
  if (_idb_builder == nullptr || _idb_lef_service == nullptr || _layout == nullptr) {
    return false;
  }

  if (!initDef(path)) {
    return false;
  }

  return true;
}

bool DataManager::readVerilog(string path, string top_module)
{
  if (_idb_builder == nullptr || _idb_lef_service == nullptr || _layout == nullptr) {
    return false;
  }

  if (!initVerilog(path, top_module)) {
    return false;
  }

  return true;
}

bool DataManager::addVerilog(string path, string top_module)
{
  if (_idb_builder == nullptr || _idb_lef_service == nullptr || _layout == nullptr) {
    return false;
  }

  IdbDefService* verilog_service = _idb_builder->addVerilog(path, top_module);
  if (verilog_service == nullptr) {
    return false;
  }

  delete _idb_verilog_service;
  _idb_verilog_service = verilog_service;

  return true;
}

bool DataManager::readLib(vector<string> lib_paths)
{
  return loadLibertyImpl(lib_paths, {}, true) != nullptr;
}

bool DataManager::readSpef(string spef_path)
{
  if (!initSpef(spef_path)) {
    return false;
  }

  return true;
}

bool DataManager::readVcd(string vcd_path)
{
  if (!initVcd(vcd_path)) {
    return false;
  }

  return true;
}

int DataManager::get_routing_layer_1st()
{
  string routing_layer_1st = _config.get_routing_layer_1st();
  auto layout = get_idb_layout();
  auto layer_list = layout->get_layers();

  auto layer_find = layer_list->find_layer(routing_layer_1st);

  return layer_find != nullptr ? layer_find->get_id() : 0;
}

}  // namespace idm
