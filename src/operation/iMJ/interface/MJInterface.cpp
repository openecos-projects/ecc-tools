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

#include <stdexcept>
#include <utility>

#include "DEFCutter.hpp"
#include "DataManager.hpp"
#include "DriverAnalyzer.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "Utility.hpp"

namespace imj {

// public

void MJInterface::destroyInst()
{
  if (_mj_interface_instance != nullptr) {
    delete _mj_interface_instance;
    _mj_interface_instance = nullptr;
  }
}

void MJInterface::setDesignSource(MJDesignSource source)
{
  _design_source = std::move(source);
}

bool MJInterface::hasDesignOperations() const noexcept
{
  return static_cast<bool>(_design_source.insert_filler) || static_cast<bool>(_design_source.insert_metal)
         || static_cast<bool>(_design_source.check_antenna) || static_cast<bool>(_design_source.wrap_driver_design)
         || static_cast<bool>(_design_source.flatten_def) || static_cast<bool>(_design_source.cut_def)
         || static_cast<bool>(_design_source.repair_antenna);
}



void MJInterface::initMJ(MJConfigMap config_map)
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

void MJInterface::insertFiller(MJConfigMap config_map)
{
  if (!_design_source.insert_filler) {
    throw std::logic_error("iMJ requires an EccDB source for insertFiller");
  }
  _design_source.insert_filler(config_map);
}

void MJInterface::insertMetal(MJConfigMap config_map)
{
  if (!_design_source.insert_metal) {
    throw std::logic_error("iMJ requires an EccDB source for insertMetal");
  }
  _design_source.insert_metal(config_map);
}

void MJInterface::checkAntenna(MJConfigMap config_map)
{
  _last_antenna_summary = {};
  if (!_design_source.check_antenna) {
    throw std::logic_error("iMJ requires an EccDB source for checkAntenna");
  }
  _last_antenna_summary = _design_source.check_antenna(config_map);
}

bool MJInterface::repairAntenna(std::map<std::string, std::any> config_map)
{
  if (!_design_source.repair_antenna) {
    throw std::logic_error("iMJ requires an EccDB source for repairAntenna");
  }
  return _design_source.repair_antenna(config_map);
}

void MJInterface::flattenDef(MJConfigMap config_map)
{
  if (!_design_source.flatten_def) {
    throw std::logic_error("iMJ requires an EccDB source for flattenDef");
  }
  _design_source.flatten_def(config_map);
}

void MJInterface::analyzeDriver()
{
  DriverAnalyzer::initInst();
  MJDA.analyze();
  DriverAnalyzer::destroyInst();
}

void MJInterface::cutDEF(MJConfigMap config_map)
{
  if (!_design_source.cut_def) {
    throw std::logic_error("iMJ requires an EccDB source for cutDEF");
  }
  _design_source.cut_def(config_map);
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

void MJInterface::abortMJ() noexcept
{
  DriverAnalyzer::destroyInst();
  DEFCutter::destroyInst();
  DataManager::destroyInst();
  Logger::destroyInst();
}






void MJInterface::input(MJConfigMap& config_map)
{
  wrapConfig(config_map);
}

void MJInterface::wrapConfig(MJConfigMap& config_map)
{
  MJDM.getConfig().temp_directory_path = MJUTIL.getConfigValue<std::string>(config_map, "-temp_directory_path", "./mj_temp_directory");
}

void MJInterface::wrapDriverDesign(DAModel& da_model)
{
  if (!_design_source.wrap_driver_design) {
    throw std::logic_error("iMJ requires an EccDB source for wrapDriverDesign");
  }
  _design_source.wrap_driver_design(da_model);
}



void MJInterface::output()
{
}




// private

MJInterface* MJInterface::_mj_interface_instance = nullptr;

}  // namespace imj
