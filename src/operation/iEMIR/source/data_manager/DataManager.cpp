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

#include <cerrno>

#include "EMIRInterface.hpp"
#include "EMTech.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "InstancePowerReader.hpp"
#include "PowerSourceReader.hpp"
#include "Utility.hpp"

namespace {

std::string trim(const std::string& text)
{
  std::size_t begin = 0;
  while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin]))) {
    begin++;
  }
  std::size_t end = text.size();
  while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) {
    end--;
  }
  return text.substr(begin, end - begin);
}

std::string toUpper(std::string text)
{
  std::transform(text.begin(), text.end(), text.begin(), [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
  return text;
}

std::string normalizeRuleName(const std::string& name)
{
  std::string result;
  for (char ch : name) {
    if (std::isalnum(static_cast<unsigned char>(ch)) || ch == '_') {
      result.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(ch))));
    }
  }
  return result;
}

std::vector<std::string> getRuleAliases(const std::string& name)
{
  std::vector<std::string> aliases;
  std::string normalized_name = normalizeRuleName(name);
  if (normalized_name.empty()) {
    return aliases;
  }
  aliases.push_back(normalized_name);
  std::smatch match;
  if (std::regex_match(normalized_name, match, std::regex("^M([0-9]+)$"))) {
    aliases.push_back("MET" + match.str(1));
  } else if (std::regex_match(normalized_name, match, std::regex("^MET([0-9]+)$"))) {
    aliases.push_back("M" + match.str(1));
  } else if (std::regex_match(normalized_name, match, std::regex("^V([0-9]+)$"))) {
    aliases.push_back("VIA" + match.str(1));
  } else if (std::regex_match(normalized_name, match, std::regex("^VIA([0-9]+)$"))) {
    aliases.push_back("V" + match.str(1));
  } else if (normalized_name == "TM") {
    aliases.push_back("T4M2");
  } else if (normalized_name == "T4M2") {
    aliases.push_back("TM");
  } else if (normalized_name == "TV") {
    aliases.push_back("T4V2");
  } else if (normalized_name == "T4V2") {
    aliases.push_back("TV");
  }
  std::sort(aliases.begin(), aliases.end());
  aliases.erase(std::unique(aliases.begin(), aliases.end()), aliases.end());
  return aliases;
}

bool parseDouble(const std::string& text, double& value)
{
  errno = 0;
  char* end = nullptr;
  value = std::strtod(text.c_str(), &end);
  while (end != nullptr && std::isspace(static_cast<unsigned char>(*end))) {
    end++;
  }
  return end != text.c_str() && end != nullptr && *end == '\0' && errno != ERANGE && std::isfinite(value);
}

void addMetalRule(iemir::EMTech& em_tech, const std::string& name, double em_limit_ma_per_um, double em_adjust_um,
                  double resistance_per_square = 0.0, double tnom_c = 25.0, double coeff_rt1 = 0.0, double coeff_rt2 = 0.0, bool has_em_rule = true)
{
  if (name.empty() || (!has_em_rule && resistance_per_square <= 0.0)) {
    return;
  }
  for (const std::string& alias : getRuleAliases(name)) {
    iemir::EMMetalRule rule;
    auto existing = em_tech.get_metal_rule_map().find(alias);
    if (existing != em_tech.get_metal_rule_map().end()) {
      rule = existing->second;
    }
    rule.set_name(name);
    if (has_em_rule) {
      rule.set_em_limit_ma_per_um(em_limit_ma_per_um);
      rule.set_em_adjust_um(em_adjust_um);
    }
    if (resistance_per_square > 0.0) {
      rule.set_resistance_per_square(resistance_per_square);
      rule.set_tnom_c(tnom_c);
      rule.set_coeff_rt1(coeff_rt1);
      rule.set_coeff_rt2(coeff_rt2);
    }
    em_tech.get_metal_rule_map()[alias] = rule;
  }
}

void addViaRule(iemir::EMTech& em_tech, const std::string& name, double em_limit_ma, double reference_area_um2,
                double resistance_per_cut = 0.0, const std::string& lower_layer = "", const std::string& upper_layer = "", bool has_em_rule = true)
{
  if (name.empty() || (!has_em_rule && resistance_per_cut <= 0.0)) {
    return;
  }
  for (const std::string& alias : getRuleAliases(name)) {
    iemir::EMViaRule rule;
    auto existing = em_tech.get_via_rule_map().find(alias);
    if (existing != em_tech.get_via_rule_map().end()) {
      rule = existing->second;
    }
    rule.set_name(name);
    if (has_em_rule) {
      rule.set_em_limit_ma(em_limit_ma);
      rule.set_reference_area_um2(reference_area_um2);
    }
    if (resistance_per_cut > 0.0) {
      rule.set_resistance_per_cut(resistance_per_cut);
      rule.set_lower_layer_name(lower_layer);
      rule.set_upper_layer_name(upper_layer);
    }
    em_tech.get_via_rule_map()[alias] = rule;
  }
}

std::vector<std::string> tokenizeTechnologyFile(const std::string& file_path)
{
  std::ifstream input(file_path);
  std::vector<std::string> tokens;
  std::string token;
  std::string line;
  while (std::getline(input, line)) {
    std::size_t comment_pos = line.find('#');
    if (comment_pos != std::string::npos) {
      line = line.substr(0, comment_pos);
    }
    for (char ch : line) {
      if (ch == '{' || ch == '}') {
        if (!token.empty()) {
          tokens.push_back(token);
          token.clear();
        }
        tokens.emplace_back(1, ch);
      } else if (std::isspace(static_cast<unsigned char>(ch))) {
        if (!token.empty()) {
          tokens.push_back(token);
          token.clear();
        }
      } else {
        token.push_back(ch);
      }
    }
    if (!token.empty()) {
      tokens.push_back(token);
      token.clear();
    }
  }
  return tokens;
}

}  // namespace

namespace iemir {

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
    EMIRLOG.error(Loc::current(), "The instance not initialized!");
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

void DataManager::input(std::map<std::string, std::any>& config_map, std::vector<InstancePowerWindow> windows)
{
  Monitor monitor;
  EMIRLOG.info(Loc::current(), "Starting...");

  EMIRI.input(config_map);
  _power_windows = std::move(windows);
  _selected_window = 0;
  _window_supplies.clear();
  buildConfig();
  buildDatabase();
  printConfig();
  printDatabase();

  EMIRLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void DataManager::output()
{
  Monitor monitor;
  EMIRLOG.info(Loc::current(), "Starting...");

  EMIRLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

// private

DataManager* DataManager::_dm_instance = nullptr;

#if 1  // build

void DataManager::buildConfig()
{
  /////////////////////////////////////////////
  // **********       EMIR        ********** //
  _config.temp_directory_path = std::filesystem::absolute(_config.temp_directory_path);
  _config.temp_directory_path += "/";
  if (!_config.technology_file_path.empty()) {
    _config.technology_file_path = std::filesystem::absolute(_config.technology_file_path);
  }
  if (!_config.power_path.empty()) {
    _config.power_path = std::filesystem::absolute(_config.power_path);
  }
  if (!_config.ploc_file_path.empty()) {
    _config.ploc_file_path = std::filesystem::absolute(_config.ploc_file_path);
  }
  for (auto& path : _config.pad_files) path = std::filesystem::absolute(path);
  if (!_config.em_limit_file_path.empty()) {
    _config.em_limit_file_path = std::filesystem::absolute(_config.em_limit_file_path);
  }
  _config.log_file_path = _config.temp_directory_path + "emir.log";
  // **********    DataManager    ********** //
  _config.dm_temp_directory_path = _config.temp_directory_path + "data_manager/";
  // **********   GraphBuilder    ********** //
  _config.gb_temp_directory_path = _config.temp_directory_path + "graph_builder/";
  // **********    IRAnalyzer     ********** //
  _config.ia_temp_directory_path = _config.temp_directory_path + "ir_analyzer/";
  // **********    EMAnalyzer     ********** //
  _config.ea_temp_directory_path = _config.temp_directory_path + "em_analyzer/";
  // **********   EMIRReporter    ********** //
  _config.er_temp_directory_path = _config.temp_directory_path + "emir_reporter/";
  /////////////////////////////////////////////
  // **********       EMIR        ********** //
  EMIRUTIL.removeDir(_config.temp_directory_path);
  EMIRUTIL.createDir(_config.temp_directory_path);
  EMIRUTIL.createDirByFile(_config.log_file_path);
  // **********    DataManager    ********** //
  EMIRUTIL.createDir(_config.dm_temp_directory_path);
  // **********   GraphBuilder    ********** //
  EMIRUTIL.createDir(_config.gb_temp_directory_path);
  // **********    IRAnalyzer     ********** //
  EMIRUTIL.createDir(_config.ia_temp_directory_path);
  // **********    EMAnalyzer     ********** //
  EMIRUTIL.createDir(_config.ea_temp_directory_path);
  // **********   EMIRReporter    ********** //
  EMIRUTIL.createDir(_config.er_temp_directory_path);
  /////////////////////////////////////////////
  EMIRLOG.openLogFileStream(_config.log_file_path);
}

void DataManager::buildDatabase()
{
  loadPowerWindow(0);
  readPowerSourceFile();
  readEMTech();
}

void DataManager::readPowerSourceFile()
{
  std::vector<PowerSource>& source_list = _database.get_power_source_list();
  source_list.clear();
  if (_config.pad_files.empty() && _config.ploc_file_path.empty()) return;
  source_list = _config.pad_files.empty()
                    ? PowerSourceReader::read(_config.ploc_file_path, _database.get_micron_dbu())
                    : PowerSourceReader::read(_config.pad_files, _database.get_micron_dbu());
  EMIRLOG.info(Loc::current(), "Loaded ", source_list.size(), " absolute source locations");
}

void DataManager::loadPowerWindow(std::size_t index)
{
  const auto& window = _power_windows.at(index);
  try {
    readInstancePower(window);
    _selected_window = index;
  } catch (const std::exception& error) {
    throw std::runtime_error("Power window " + std::to_string(index) + " (" + _config.power_path + "): " + error.what());
  }
}

void DataManager::readInstancePower(const InstancePowerWindow& window)
{
  const auto records = InstancePowerReader::read(_config.power_path, window, _config.supply_ground_pins);
  decltype(_window_supplies) initial_supplies;
  if (window.mode == ecc::PowerMode::kWindowed) {
    const bool first = _window_supplies.empty();
    for (const auto& record : records) {
      auto key = std::make_pair(record.instance_name, record.power_pin);
      auto supply = std::make_pair(record.ground_pin, record.voltage);
      if (first) {
        initial_supplies.emplace(std::move(key), std::move(supply));
      } else {
        auto found = _window_supplies.find(key);
        if (found == _window_supplies.end() || found->second != supply) {
          throw std::runtime_error("Window supply changed for " + record.instance_name + "/" + record.power_pin);
        }
      }
    }
  }

  // A rejected frame must leave the active loads and their window index paired.
  std::map<uint64_t, InstancePower> instance_power_map;
  std::map<std::string, uint64_t>& instance_name_to_id_map = _database.get_instance_name_to_id_map();
  std::size_t unknown_record_num = 0;
  double report_total_power = 0.0;
  double matched_total_power = 0.0;
  for (const InstancePowerRecord& record : records) {
    report_total_power += record.totalPower();
    auto instance_iter = instance_name_to_id_map.find(record.instance_name);
    if (instance_iter == instance_name_to_id_map.end() && !record.instance_name.empty() && record.instance_name.front() == '\\') {
      instance_iter = instance_name_to_id_map.find(record.instance_name.substr(1));
    }
    if (instance_iter == instance_name_to_id_map.end()) {
      unknown_record_num++;
      continue;
    }
    InstancePower& instance_power = instance_power_map[instance_iter->second];
    if (instance_power.get_has_average_current() && (record.power_pin.empty() || instance_power.get_supply_currents().empty())) {
      throw std::runtime_error("Duplicate power records resolve to DEF instance " + record.instance_name);
    }
    instance_power.set_instance_id(instance_iter->second);
    if (record.power_pin.empty()) {
      instance_power.set_voltage(record.voltage);
    } else if (!instance_power.get_supply_currents()
                    .emplace(record.power_pin, SupplyCurrent{record.ground_pin, record.voltage, record.averageCurrent()})
                    .second) {
      throw std::runtime_error("Duplicate supply power for DEF instance " + record.instance_name + "/" + record.power_pin);
    }
    instance_power.set_internal_power(instance_power.get_internal_power() + record.internal_power);
    instance_power.set_switching_power(instance_power.get_switching_power() + record.switching_power);
    instance_power.set_leakage_power(instance_power.get_leakage_power() + record.leakage_power);
    instance_power.set_average_current(instance_power.get_average_current() + record.averageCurrent());
    if (!std::isfinite(instance_power.get_average_current())) {
      throw std::runtime_error("Non-finite total current for DEF instance " + record.instance_name);
    }
    matched_total_power += record.totalPower();
  }
  // A quiet interval is a valid zero RHS and still needs a solve.
  if (instance_power_map.empty() || (matched_total_power <= 0.0 && report_total_power > 0.0)) {
    throw std::runtime_error("No non-zero Instance power matched the DEF design.");
  }
  if (!std::isfinite(report_total_power)) {
    throw std::runtime_error("Non-finite total power in dataset");
  }
  const double power_coverage = report_total_power > 0.0 ? 100.0 * (matched_total_power / report_total_power) : 100.0;
  EMIRLOG.info(Loc::current(), "Loaded instance power: matched_instances=", instance_power_map.size(), ", unknown_records=", unknown_record_num,
               ", power_coverage=", power_coverage, "% from ", _config.power_path);
  if (power_coverage < 95.0) {
    throw std::runtime_error("Instance power coverage is below 95%: " + std::to_string(power_coverage) + "%");
  }
  if (!initial_supplies.empty())
    _window_supplies.swap(initial_supplies);
  _database.get_instance_power_map().swap(instance_power_map);
}

void DataManager::readEMTech()
{
  _database.get_em_tech().clear();
  if (_config.technology_file_path.empty()) {
    EMIRLOG.error(Loc::current(), "technology_file_path is required for internal power-grid resistance extraction!");
  }
  if (!_config.technology_file_path.empty()) {
    readTechnologyFile(_config.technology_file_path);
  }
  if (!_config.em_limit_file_path.empty()) {
    readEMLimitFile(_config.em_limit_file_path);
  }
  if (!_database.get_em_tech().get_has_rule()) {
    EMIRLOG.warn(Loc::current(), "No EM rule was parsed; EM_Ratio will be reported as 0%.");
    return;
  }
  EMIRLOG.info(Loc::current(), "Loaded EM tech rules from ", _database.get_em_tech().get_source_file_path(),
               ": metal=", _database.get_em_tech().get_metal_rule_map().size(), ", via=", _database.get_em_tech().get_via_rule_map().size());
}

void DataManager::readTechnologyFile(const std::string& technology_file_path)
{
  if (!std::filesystem::is_regular_file(technology_file_path)) {
    EMIRLOG.error(Loc::current(), "The technology file is missing: ", technology_file_path);
  }
  EMTech& em_tech = _database.get_em_tech();
  em_tech.set_source_file_path(technology_file_path);
  std::vector<std::string> tokens = tokenizeTechnologyFile(technology_file_path);
  for (std::size_t token_idx = 0; token_idx + 1 < tokens.size(); token_idx++) {
    if (toUpper(tokens[token_idx]) != "HALF_NODE_SCALE_FACTOR") {
      continue;
    }
    double scale_factor = 0.0;
    if (parseDouble(tokens[token_idx + 1], scale_factor) && scale_factor > 0.0) {
      em_tech.set_half_node_scale_factor(scale_factor);
    }
  }
  for (std::size_t token_idx = 0; token_idx + 2 < tokens.size(); token_idx++) {
    std::string block_type = toUpper(tokens[token_idx]);
    if (block_type != "METAL" && block_type != "VIA") {
      continue;
    }
    std::string rule_name = tokens[token_idx + 1];
    if (tokens[token_idx + 2] != "{") {
      continue;
    }
    std::size_t cursor = token_idx + 3;
    int32_t depth = 1;
    double em_limit = 0.0;
    bool has_em_rule = false;
    double em_adjust = 0.0;
    double area = 0.0;
    double resistance = 0.0;
    double tnom = 25.0;
    double coeff_rt1 = 0.0;
    double coeff_rt2 = 0.0;
    std::string lower_layer;
    std::string upper_layer;
    while (cursor < tokens.size() && depth > 0) {
      std::string key = toUpper(tokens[cursor]);
      if (tokens[cursor] == "{") {
        depth++;
      } else if (tokens[cursor] == "}") {
        depth--;
      } else if (depth == 1 && cursor + 1 < tokens.size()) {
        double value = 0.0;
        if ((key == "EM" || key == "EM_ADJUST" || key == "AREA" || key == "RESISTANCE" || key == "TNOM" || key == "COEFF_RT1"
             || key == "COEFF_RT2")
            && parseDouble(tokens[cursor + 1], value)) {
          if (key == "EM") {
            has_em_rule = true;
            em_limit = value;
          } else if (key == "EM_ADJUST") {
            em_adjust = value;
          } else if (key == "AREA") {
            area = value;
          } else if (key == "RESISTANCE") {
            resistance = value;
          } else if (key == "TNOM") {
            tnom = value;
          } else if (key == "COEFF_RT1") {
            coeff_rt1 = value;
          } else if (key == "COEFF_RT2") {
            coeff_rt2 = value;
          }
          cursor++;
        } else if (depth == 1 && cursor + 1 < tokens.size() && (key == "LOWERLAYER" || key == "UPPERLAYER")) {
          if (key == "LOWERLAYER") {
            lower_layer = tokens[cursor + 1];
          } else {
            upper_layer = tokens[cursor + 1];
          }
          cursor++;
        }
      }
      cursor++;
    }
    if (block_type == "METAL") {
      addMetalRule(em_tech, rule_name, em_limit, em_adjust, resistance, tnom, coeff_rt1, coeff_rt2, has_em_rule);
    } else {
      addViaRule(em_tech, rule_name, em_limit, area, resistance, lower_layer, upper_layer, has_em_rule);
    }
    if (cursor > 0) {
      token_idx = cursor - 1;
    }
  }
}

void DataManager::readEMLimitFile(const std::string& em_limit_file_path)
{
  if (!std::filesystem::is_regular_file(em_limit_file_path)) {
    EMIRLOG.error(Loc::current(), "The EM limit file is missing: ", em_limit_file_path);
  }
  EMTech& em_tech = _database.get_em_tech();
  em_tech.set_source_file_path(em_limit_file_path);
  std::ifstream input(em_limit_file_path);
  std::string line;
  while (std::getline(input, line)) {
    std::size_t comment_pos = line.find('#');
    if (comment_pos != std::string::npos) {
      line = line.substr(0, comment_pos);
    }
    line = trim(line);
    if (line.empty()) {
      continue;
    }
    std::istringstream iss(line);
    std::string name;
    double em_limit = 0.0;
    double em_adjust = 0.0;
    iss >> name;
    std::string limit_text;
    iss >> limit_text;
    if (name.empty() || !parseDouble(limit_text, em_limit)) {
      continue;
    }
    iss >> em_adjust;
    std::string normalized_name = normalizeRuleName(name);
    if (em_tech.get_metal_rule_map().contains(normalized_name)) {
      addMetalRule(em_tech, name, em_limit, em_adjust);
    } else if (em_tech.get_via_rule_map().contains(normalized_name)) {
      addViaRule(em_tech, name, em_limit, 0.0);
    } else {
      EMIRLOG.error(Loc::current(), "EM limit refers to an undeclared technology object: ", name);
    }
  }
}

#endif

#if 1  // exhibit

void DataManager::printConfig()
{
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(0), "EMIR_CONFIG_INPUT");
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(1), "temp_directory_path");
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(2), _config.temp_directory_path);
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(1), "power_path");
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(2), _config.power_path);
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(1), "ploc_file_path");
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(2), _config.ploc_file_path);
  for (const auto& path : _config.pad_files) EMIRLOG.info(Loc::current(), "pad_files: ", path);
  EMIRLOG.info(Loc::current(), "add_ploc_from_top_def: ", _config.add_ploc_from_top_def);
  EMIRLOG.info(Loc::current(), "allow_unmapped_pg_pins: ", _config.allow_unmapped_pg_pins);
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(1), "technology_file_path");
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(2), _config.technology_file_path);
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(1), "temperature_c");
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(2), _config.temperature_c);
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(1), "em_limit_file_path");
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(2), _config.em_limit_file_path);
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(1), "em_violation_threshold_percent");
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(2), _config.em_violation_threshold_percent);
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(1), "thread_number");
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(2), _config.thread_number);
  EMIRLOG.info(Loc::current(), "IR solver: ", _config.ir_solver, ", tolerance=", _config.ir_solver_tolerance,
               ", max_iterations=", _config.ir_solver_max_iterations);
}

void DataManager::printDatabase()
{
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(0), "EMIR_DATABASE_INPUT");
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(1), "design_name");
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(2), _database.get_design_name());
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(1), "power_net_num");
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(2), _database.get_power_net_map().size());
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(1), "instance_power_num");
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(2), _database.get_instance_power_map().size());
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(1), "power_source_num");
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(2), _database.get_power_source_list().size());
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(1), "em_tech_metal_rule_num");
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(2), _database.get_em_tech().get_metal_rule_map().size());
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(1), "em_tech_via_rule_num");
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(2), _database.get_em_tech().get_via_rule_map().size());
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(1), "half_node_scale_factor");
  EMIRLOG.info(Loc::current(), EMIRUTIL.getSpaceByTabNum(2), _database.get_em_tech().get_half_node_scale_factor());
}

#endif

}  // namespace iemir
