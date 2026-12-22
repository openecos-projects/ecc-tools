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
#include "DataManager.hpp"

#include "AdjacentCutSpacingRule.hpp"
#include "Monitor.hpp"
#include "ParallelRunLengthSpacingRule.hpp"
#include "SameLayerCutSpacingRule.hpp"
#include "Utility.hpp"

namespace idrc {

// public

void DataManager::initInst()
{
  if (_dm_instance == nullptr) {
    _dm_instance = new DataManager();
  }
}

DataManager& DataManager::getInst()
{
  if (_dm_instance == nullptr) {
    DRCLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_dm_instance;
}

void DataManager::destroyInst()
{
  if (_dm_instance != nullptr) {
    delete _dm_instance;
    _dm_instance = nullptr;
  }
}

// function

void DataManager::input(std::map<std::string, std::any>& config_map, std::function<void()> database_wrapper)
{
  auto monitor = Monitor::create();
  DRCLOG.info(Loc::current(), "Starting...");
  wrapConfig(config_map);
  ++_database_revision;
  database_wrapper();
  buildMacroObsLayerIndexes();
  buildConfig();
  buildDatabase();
  printConfig();
  printDatabase();
  DRCLOG.info(Loc::current(), "Completed", monitor ? monitor->getStatsInfo() : "");
}

void DataManager::inputDatabase(std::map<std::string, std::any>& config_map, Database database)
{
  input(config_map, [&] {
    _database = std::move(database);
    wrapLayerInfo();
  });
}

#if 1  // 获得唯一的pitch

int32_t DataManager::getOnlyPitch()
{
  if (_only_pitch <= 0) {
    DRCLOG.error(Loc::current(), "The cluster reference pitch is not initialized!");
  }
  return _only_pitch;
}

#endif

const std::vector<int32_t>& DataManager::getAdjacentCutLayerIdxList(int32_t routing_layer_idx)
{
  const auto& adjacent_map = _database.get_routing_to_adjacent_cut_map();
  auto iter = adjacent_map.find(routing_layer_idx);
  if (iter == adjacent_map.end() || iter->second.empty()) {
    DRCLOG.error(Loc::current(), "The routing layer '", routing_layer_idx, "' has no adjacent cut layer!");
  }
  return iter->second;
}

const std::vector<int32_t>& DataManager::getAdjacentRoutingLayerIdxList(int32_t cut_layer_idx)
{
  const auto& adjacent_map = _database.get_cut_to_adjacent_routing_map();
  auto iter = adjacent_map.find(cut_layer_idx);
  if (iter == adjacent_map.end() || iter->second.empty()) {
    DRCLOG.error(Loc::current(), "The cut layer '", cut_layer_idx, "' has no adjacent routing layer!");
  }
  return iter->second;
}

// private

DataManager* DataManager::_dm_instance = nullptr;
uint64_t DataManager::_database_revision = 0;

void DataManager::wrapConfig(std::map<std::string, std::any>& config_map)
{
  /////////////////////////////////////////////
  _config.temp_directory_path = DRCUTIL.getConfigValue<std::string>(config_map, "-temp_directory_path", "./drc_temp_directory");
  _config.thread_number = DRCUTIL.getConfigValue<int32_t>(config_map, "-thread_number", 128);
  omp_set_num_threads(std::max(_config.thread_number, 1));
  /////////////////////////////////////////////
}

void DataManager::wrapLayerInfo()
{
  std::map<int32_t, int32_t>& routing_idb_layer_id_to_idx_map = _database.get_routing_idb_layer_id_to_idx_map();
  std::map<int32_t, int32_t>& cut_idb_layer_id_to_idx_map = _database.get_cut_idb_layer_id_to_idx_map();
  std::map<std::string, int32_t>& routing_layer_name_to_idx_map = _database.get_routing_layer_name_to_idx_map();
  std::map<std::string, int32_t>& cut_layer_name_to_idx_map = _database.get_cut_layer_name_to_idx_map();
  routing_idb_layer_id_to_idx_map.clear();
  cut_idb_layer_id_to_idx_map.clear();
  routing_layer_name_to_idx_map.clear();
  cut_layer_name_to_idx_map.clear();

  std::vector<RoutingLayer>& routing_layer_list = _database.get_routing_layer_list();
  for (size_t i = 0; i < routing_layer_list.size(); i++) {
    if (!routing_idb_layer_id_to_idx_map.emplace(routing_layer_list[i].get_layer_idx(), static_cast<int32_t>(i)).second
        || !routing_layer_name_to_idx_map.emplace(routing_layer_list[i].get_layer_name(), static_cast<int32_t>(i)).second) {
      DRCLOG.error(Loc::current(), "The routing layer id or name is duplicated!");
    }
  }
  std::vector<CutLayer>& cut_layer_list = _database.get_cut_layer_list();
  for (size_t i = 0; i < cut_layer_list.size(); i++) {
    if (!cut_idb_layer_id_to_idx_map.emplace(cut_layer_list[i].get_layer_idx(), static_cast<int32_t>(i)).second
        || !cut_layer_name_to_idx_map.emplace(cut_layer_list[i].get_layer_name(), static_cast<int32_t>(i)).second) {
      DRCLOG.error(Loc::current(), "The cut layer id or name is duplicated!");
    }
  }
}

void DataManager::buildMacroObsLayerIndexes()
{
  const auto& macro_obs_list = _database.get_macro_obs_list();
  std::map<std::pair<bool, int32_t>, std::vector<MacroObsLayerRTree::value_type>> inputs_by_layer;
  for (std::size_t macro_idx = 0; macro_idx < macro_obs_list.size(); ++macro_idx) {
    const auto& obs_layers = macro_obs_list[macro_idx].obs_layer_list;
    for (std::size_t obs_layer_idx = 0; obs_layer_idx < obs_layers.size(); ++obs_layer_idx) {
      const auto& obs_layer = obs_layers[obs_layer_idx];
      const PlanarRect check_rect = DRCUTIL.getEnlargedRect(obs_layer.bounding_box, obs_layer.min_spacing);
      inputs_by_layer[{obs_layer.is_routing, obs_layer.layer_idx}].emplace_back(getMacroObsIndexBox(check_rect), MacroObsLayerId{macro_idx, obs_layer_idx});
    }
  }
  _macro_obs_layer_indexes.clear();
  for (const auto& [layer, inputs] : inputs_by_layer) {
    _macro_obs_layer_indexes.try_emplace(layer, inputs);
  }
}

DataManager::MacroObsIndexBox DataManager::getMacroObsIndexBox(const PlanarRect& rect)
{
  // Use wider coordinates because packed box centers and spans can exceed the input type.
  MacroObsIndexBox box;
  bg::convert(DRCUTIL.convertToBGRectInt(rect), box);
  return box;
}

namespace {

int32_t getLayerIdx(const std::map<int32_t, int32_t>& idb_layer_id_to_idx_map, int32_t idb_layer_id, const char* layer_type);

}  // namespace

#if 1  // build

void DataManager::buildConfig()
{
  //////////////////////////////////////////////
  // **********        DRC         ********** //
  _config.temp_directory_path = std::filesystem::absolute(_config.temp_directory_path);
  _config.temp_directory_path += "/";
  _config.log_file_path = _config.temp_directory_path + "drc.log";
  // **********     RuleValidator  ********** //
  _config.rv_temp_directory_path = _config.temp_directory_path + "rule_validator/";
  // **********     GDSPlotter     ********** //
  _config.gp_temp_directory_path = _config.temp_directory_path + "gds_plotter/";
  /////////////////////////////////////////////
  // **********        DRC         ********** //
  DRCUTIL.removeDir(_config.temp_directory_path);
  DRCUTIL.createDir(_config.temp_directory_path);
  DRCUTIL.createDirByFile(_config.log_file_path);
  // **********   RuleValidator    ********** //
  DRCUTIL.createDir(_config.rv_temp_directory_path);
  // **********     GDSPlotter     ********** //
  DRCUTIL.createDir(_config.gp_temp_directory_path);
  //////////////////////////////////////////////
  DRCLOG.openLogFileStream(_config.log_file_path);
}

void DataManager::buildDatabase()
{
  buildDie();
  buildDesignRule();
  buildLayerList();
  buildLayerInfo();
}

void DataManager::buildDie()
{
  checkDie();
}

void DataManager::checkDie()
{
  Die& die = _database.get_die();

  if (die.get_ll_x() < 0 || die.get_ll_y() < 0 || die.get_ur_x() < 0 || die.get_ur_y() < 0) {
    DRCLOG.error(Loc::current(), "The die '(", die.get_ll_x(), " , ", die.get_ll_y(), ") - (", die.get_ur_x(), " , ", die.get_ur_y(), ")' is wrong!");
  }
  if ((die.get_ur_x() <= die.get_ll_x()) || (die.get_ur_y() <= die.get_ll_y())) {
    DRCLOG.error(Loc::current(), "The die '(", die.get_ll_x(), " , ", die.get_ll_y(), ") - (", die.get_ur_x(), " , ", die.get_ur_y(), ")' is wrong!");
  }
}

void DataManager::buildDesignRule()
{
  if (!DRCUTIL.exist(_database.get_exist_rule_set(), ViolationType::kMaxViaStack)) {
    return;
  }
  std::map<int32_t, int32_t>& routing_idb_layer_id_to_idx_map = _database.get_routing_idb_layer_id_to_idx_map();
  MaxViaStackRule& max_via_stack_rule = _database.get_max_via_stack_rule();
  max_via_stack_rule.bottom_routing_layer_idx
      = getLayerIdx(routing_idb_layer_id_to_idx_map, max_via_stack_rule.bottom_routing_layer_idx, "routing");
  max_via_stack_rule.top_routing_layer_idx
      = getLayerIdx(routing_idb_layer_id_to_idx_map, max_via_stack_rule.top_routing_layer_idx, "routing");
}

void DataManager::buildLayerList()
{
  transLayerList();
  checkLayerList();
  makeLayerList();
}

void DataManager::transLayerList()
{
  std::map<int32_t, int32_t>& routing_idb_layer_id_to_idx_map = _database.get_routing_idb_layer_id_to_idx_map();
  std::map<int32_t, int32_t>& cut_idb_layer_id_to_idx_map = _database.get_cut_idb_layer_id_to_idx_map();

  for (RoutingLayer& routing_layer : _database.get_routing_layer_list()) {
    routing_layer.set_layer_idx(getLayerIdx(routing_idb_layer_id_to_idx_map, routing_layer.get_layer_idx(), "routing"));
  }
  for (CutLayer& cut_layer : _database.get_cut_layer_list()) {
    cut_layer.set_layer_idx(getLayerIdx(cut_idb_layer_id_to_idx_map, cut_layer.get_layer_idx(), "cut"));
  }
}

void DataManager::makeLayerList()
{
  makeRoutingLayerList();
  makeCutLayerList();
}

void DataManager::makeRoutingLayerList()
{
  std::vector<RoutingLayer>& routing_layer_list = _database.get_routing_layer_list();
  // Cluster sizing uses the most common pitch without changing per-layer technology data.
  std::map<int32_t, int32_t> pitch_count_map;
  for (RoutingLayer& routing_layer : routing_layer_list) {
    pitch_count_map[routing_layer.get_pitch()]++;
  }
  int32_t max_count = -1;
  for (const auto& [pitch, count] : pitch_count_map) {
    if (count > max_count) {
      _only_pitch = pitch;
      max_count = count;
    }
  }
}

void DataManager::makeCutLayerList()
{
  std::vector<CutLayer>& cut_layer_list = _database.get_cut_layer_list();

  for (size_t i = 1; i < cut_layer_list.size(); i++) {
    DifferentLayerCutSpacingRule& pre_different_layer_cut_spacing_rule = cut_layer_list[i - 1].get_different_layer_cut_spacing_rule();
    DifferentLayerCutSpacingRule& curr_different_layer_cut_spacing_rule = cut_layer_list[i].get_different_layer_cut_spacing_rule();
    pre_different_layer_cut_spacing_rule.above_spacing = curr_different_layer_cut_spacing_rule.below_spacing;
    pre_different_layer_cut_spacing_rule.above_prl = curr_different_layer_cut_spacing_rule.below_prl;
    pre_different_layer_cut_spacing_rule.above_prl_spacing = curr_different_layer_cut_spacing_rule.below_prl_spacing;
  }
  cut_layer_list.back().get_different_layer_cut_spacing_rule().above_spacing = 0;
  cut_layer_list.back().get_different_layer_cut_spacing_rule().above_prl = 0;
  cut_layer_list.back().get_different_layer_cut_spacing_rule().above_prl_spacing = 0;
}

void DataManager::checkLayerList()
{
  std::vector<RoutingLayer>& routing_layer_list = _database.get_routing_layer_list();
  std::vector<CutLayer>& cut_layer_list = _database.get_cut_layer_list();

  if (routing_layer_list.empty()) {
    DRCLOG.error(Loc::current(), "The routing_layer_list is empty!");
  }
  if (cut_layer_list.empty()) {
    DRCLOG.error(Loc::current(), "The cut_layer_list is empty!");
  }
  for (RoutingLayer& routing_layer : routing_layer_list) {
    std::string& layer_name = routing_layer.get_layer_name();
    if (routing_layer.get_prefer_direction() == Direction::kNone) {
      DRCLOG.error(Loc::current(), "The layer '", layer_name, "' prefer_direction is none!");
    }
    if (routing_layer.get_pitch() <= 0) {
      DRCLOG.error(Loc::current(), "The layer '", layer_name, "' pitch '", routing_layer.get_pitch(), "' is wrong!");
    }
  }
}

void DataManager::buildLayerInfo()
{
  std::map<int32_t, std::vector<int32_t>>& routing_to_adjacent_cut_map = _database.get_routing_to_adjacent_cut_map();
  std::map<int32_t, std::vector<int32_t>>& cut_to_adjacent_routing_map = _database.get_cut_to_adjacent_routing_map();

  routing_to_adjacent_cut_map.clear();
  cut_to_adjacent_routing_map.clear();

  std::vector<std::tuple<int32_t, bool, int32_t>> ordered_layer_list;
  for (RoutingLayer& routing_layer : _database.get_routing_layer_list()) {
    ordered_layer_list.emplace_back(routing_layer.get_layer_order(), true, routing_layer.get_layer_idx());
  }
  for (CutLayer& cut_layer : _database.get_cut_layer_list()) {
    ordered_layer_list.emplace_back(cut_layer.get_layer_order(), false, cut_layer.get_layer_idx());
  }
  std::sort(ordered_layer_list.begin(), ordered_layer_list.end(),
            [](const std::tuple<int32_t, bool, int32_t>& a, const std::tuple<int32_t, bool, int32_t>& b) {
              return std::get<0>(a) < std::get<0>(b);
            });
  for (int32_t i = 0; i < static_cast<int32_t>(ordered_layer_list.size()); i++) {
    bool is_routing = std::get<1>(ordered_layer_list[i]);
    int32_t layer_idx = std::get<2>(ordered_layer_list[i]);
    std::vector<int32_t>& adjacent_layer_idx_list
        = is_routing ? routing_to_adjacent_cut_map[layer_idx] : cut_to_adjacent_routing_map[layer_idx];
    if (i > 0 && std::get<1>(ordered_layer_list[i - 1]) != is_routing) {
      adjacent_layer_idx_list.push_back(std::get<2>(ordered_layer_list[i - 1]));
    }
    if (i + 1 < static_cast<int32_t>(ordered_layer_list.size()) && std::get<1>(ordered_layer_list[i + 1]) != is_routing) {
      adjacent_layer_idx_list.push_back(std::get<2>(ordered_layer_list[i + 1]));
    }
    if (adjacent_layer_idx_list.empty()) {
      if (is_routing) {
        DRCLOG.error(Loc::current(), "The routing layer '", layer_idx, "' has no adjacent cut layer!");
      } else {
        DRCLOG.error(Loc::current(), "The cut layer '", layer_idx, "' has no adjacent routing layer!");
      }
    }
  }
}

void DataManager::printConfig()
{
  /////////////////////////////////////////////
  // **********        DRC         ********** //
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(0), "DRC_CONFIG_INPUT");
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(1), "temp_directory_path");
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(2), _config.temp_directory_path);
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(1), "thread_number");
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(2), _config.thread_number);
  // **********        DRC         ********** //
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(0), "DRC_CONFIG_BUILD");
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(1), "log_file_path");
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(2), _config.log_file_path);
  // **********     DRCEngine     ********** //
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(1), "RuleValidator");
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(2), "rv_temp_directory_path");
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(3), _config.rv_temp_directory_path);
  // **********     GDSPlotter     ********** //
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(1), "GDSPlotter");
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(2), "gp_temp_directory_path");
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(3), _config.gp_temp_directory_path);
  /////////////////////////////////////////////
}

void DataManager::printDatabase()
{
  ////////////////////////////////////////////////
  // ********** DRC ********** //
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(0), "DRC_DATABASE");
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(1), "design_name");
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(2), _database.get_design_name());
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(1), "lef_file_path_list");
  for (std::string& lef_file_path : _database.get_lef_file_path_list()) {
    DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(2), lef_file_path);
  }
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(1), "def_file_path");
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(2), _database.get_def_file_path());
  // **********     MicronDBU     ********** //
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(1), "micron_dbu");
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(2), _database.get_micron_dbu());
  // **********  ManufactureGrid  ********** //
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(1), "manufacture_grid");
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(2), _database.get_manufacture_grid());
  // **********        Die        ********** //
  Die& die = _database.get_die();
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(1), "die");
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(2), "(", die.get_ll_x(), ",", die.get_ll_y(), ")-(", die.get_ur_x(), ",", die.get_ur_y(), ")");
  // ********** RoutingLayer ********** //
  std::vector<RoutingLayer>& routing_layer_list = _database.get_routing_layer_list();
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(1), "routing_layer_num");
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(2), routing_layer_list.size());
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(1), "routing_layer");
  for (RoutingLayer& routing_layer : routing_layer_list) {
    DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(2), "idx:", routing_layer.get_layer_idx(), " order:", routing_layer.get_layer_order(),
                " name:", routing_layer.get_layer_name(), " prefer_direction:", GetDirectionName()(routing_layer.get_prefer_direction()),
                " pitch:", routing_layer.get_pitch());
  }
  // ********** CutLayer ********** //
  std::vector<CutLayer>& cut_layer_list = _database.get_cut_layer_list();
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(1), "cut_layer_num");
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(2), cut_layer_list.size());
  DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(1), "cut_layer");
  for (CutLayer& cut_layer : cut_layer_list) {
    DRCLOG.info(Loc::current(), DRCUTIL.getSpaceByTabNum(2), "idx:", cut_layer.get_layer_idx(), " order:", cut_layer.get_layer_order(),
                " name:", cut_layer.get_layer_name());
  }
  ////////////////////////////////////////////////
}

#endif

namespace {

int32_t getLayerIdx(const std::map<int32_t, int32_t>& idb_layer_id_to_idx_map, int32_t idb_layer_id, const char* layer_type)
{
  auto iter = idb_layer_id_to_idx_map.find(idb_layer_id);
  if (iter == idb_layer_id_to_idx_map.end()) {
    DRCLOG.error(Loc::current(), "The ", layer_type, " layer id '", idb_layer_id, "' is not mapped!");
  }
  return iter->second;
}

}  // namespace

}  // namespace idrc
