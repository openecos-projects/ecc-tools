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

#include "Config.hpp"
#include "Database.hpp"
#include "InstancePowerReader.hpp"

namespace iemir {

#define EMIRDM (iemir::DataManager::getInst())

class DataManager
{
 public:
  static void initInst();
  static DataManager& getInst();
  static void destroyInst();
  // getter
  Config& getConfig() { return _config; }
  Database& getDatabase() { return _database; }
  // setter

  // function
  void input(std::map<std::string, std::any>& config_map, std::vector<InstancePowerWindow> windows);
  const std::vector<InstancePowerWindow>& getPowerWindows() const { return _power_windows; }
  const InstancePowerWindow* getSelectedPowerWindow() const
  {
    return _power_windows.empty() || _power_windows.front().mode == ecc::PowerMode::kAverage ? nullptr : &_power_windows.at(_selected_window);
  }
  void loadPowerWindow(std::size_t index);
  void output();

 private:
  // self
  static DataManager* _dm_instance;
  // config & database
  Config _config;
  Database _database;
  std::vector<InstancePowerWindow> _power_windows;
  std::size_t _selected_window = 0;
  // A rail may have zero current in any window. Its identity and voltage stay fixed.
  std::map<std::pair<std::string, std::string>, std::pair<std::string, double>> _window_supplies;

  DataManager() = default;
  DataManager(const DataManager& other) = delete;
  DataManager(DataManager&& other) = delete;
  ~DataManager() = default;
  DataManager& operator=(const DataManager& other) = delete;
  DataManager& operator=(DataManager&& other) = delete;
  // function
  void buildConfig();
  void buildDatabase();
  void readInstancePower(const InstancePowerWindow& window);
  void readPowerSourceFile();
  void readEMTech();
  void readTechnologyFile(const std::string& technology_file_path);
  void readEMLimitFile(const std::string& em_limit_file_path);
  void printConfig();
  void printDatabase();
};

}  // namespace iemir
