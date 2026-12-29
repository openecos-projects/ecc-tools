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
#pragma once

#include <any>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>

#include "Config.hpp"
#include "Database.hpp"

namespace ista {

#define STADM (ista::DataManager::getInst())

class DataManager
{
 public:
  static void initInst();
  static bool isInitialized() { return _dm_instance != nullptr; }
  static DataManager& getInst();
  static void destroyInst();
  struct ReportSwitches
  {
    bool output_sdf;
    bool input_pins;
  };
  static ReportSwitches readReportSwitches(const std::map<std::string, std::any>& config_map);
  // Read run options into the owned Config; buildDesign prepares directories.
  void readConfig(std::map<std::string, std::any>& config_map);
  // Build derived database data after readers have populated the model.
  void buildDesign(bool copy_instance_timing_tables = true);

  void deferSdcNetwork(std::function<void()> load) { _load_sdc_network = std::move(load); }
  [[nodiscard]] bool hasDeferredSdcNetwork() const { return static_cast<bool>(_load_sdc_network); }
  void ensureSdcNetwork(std::string_view command);
  [[nodiscard]] std::size_t sdcNetworkRequests() const { return _sdc_network_requests; }
  [[nodiscard]] const std::string& firstSdcNetworkPromotionCommand() const { return _first_sdc_network_promotion_command; }

  Config& getConfig() { return _config; }
  Database& getDatabase() { return _database; }
  // Follow the live database even when a design reload replaces its network.
  StringTable& getStringTable() { return _database.strings(); }

 private:
  static DataManager* _dm_instance;

  // config & database
  Config _config;
  Database _database{std::make_shared<StringTable>()};
  std::function<void()> _load_sdc_network;
  std::size_t _sdc_network_requests = 0;
  std::string _first_sdc_network_promotion_command;

  DataManager() = default;
  DataManager(const DataManager& other) = delete;
  DataManager(DataManager&& other) = delete;
  ~DataManager() = default;
  DataManager& operator=(const DataManager& other) = delete;
  DataManager& operator=(DataManager&& other) = delete;

#if 1  // build
  void buildConfig();
  void printConfig();
  void printDatabase();
#endif
};

}  // namespace ista
