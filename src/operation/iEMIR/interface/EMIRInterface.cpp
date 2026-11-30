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
#include "EMIRInterface.hpp"

#include <filesystem>
#include <utility>

#include "DataManager.hpp"
#include "EMAnalyzer.hpp"
#include "EMIRReporter.hpp"
#include "GraphBuilder.hpp"
#include "IRAnalyzer.hpp"
#include "IRLinearSolver.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "PowerNet.hpp"
#include "PowerNetType.hpp"
#include "PowerPin.hpp"
#include "PowerVia.hpp"
#include "PowerWireSegment.hpp"
#include "Utility.hpp"

namespace iemir {

EMIRInterface* EMIRInterface::_emir_interface_instance = nullptr;

// public

EMIRInterface& EMIRInterface::getInst()
{
  if (_emir_interface_instance == nullptr) {
    _emir_interface_instance = new EMIRInterface();
  }
  return *_emir_interface_instance;
}

void EMIRInterface::setDatabaseWrapper(std::function<void()> database_wrapper)
{
  _database_wrapper = std::move(database_wrapper);
}

void EMIRInterface::destroyInst()
{
  if (_emir_interface_instance != nullptr) {
    delete _emir_interface_instance;
    _emir_interface_instance = nullptr;
  }
}

#if 1  // 外部调用EMIR的API

#if 1  // iEMIR

void EMIRInterface::initEMIR(std::map<std::string, std::any> config_map)
{
  Logger::initInst();
  const auto pad_files = EMIRUTIL.getConfigValue<std::vector<std::string>>(config_map, "-pad_files", {});
  const auto ploc_path = EMIRUTIL.getConfigValue<std::string>(config_map, "-ploc_file_path", "");
  const auto def_sources = EMIRUTIL.getConfigValue<int32_t>(config_map, "-add_ploc_from_top_def", 0);
  if (def_sources != 0 && def_sources != 1)
    throw std::invalid_argument("add_ploc_from_top_def must be 0 or 1");
  if (!pad_files.empty() && !ploc_path.empty())
    throw std::invalid_argument("pad_files and ploc_file_path are mutually exclusive");
  if (config_map.count("-pad_files") && pad_files.empty())
    throw std::invalid_argument("pad_files must contain at least one supply input file");
  if (def_sources == 1 && (!pad_files.empty() || !ploc_path.empty()))
    throw std::invalid_argument("add_ploc_from_top_def and supply files (pad_files or ploc_file_path) are mutually exclusive");
  if (def_sources == 0 && pad_files.empty() && ploc_path.empty())
    throw std::invalid_argument("No supply inputs: provide -pad_files or -ploc_file_path, or explicitly enable -add_ploc_from_top_def 1");
  // Initialization clears its output directory. Reject inputs inside it before
  // mutating either the analysis database or the filesystem, including aliases.
  namespace fs = std::filesystem;
  auto output = fs::weakly_canonical(fs::absolute(
      EMIRUTIL.getConfigValue<std::string>(config_map, "-temp_directory_path", "./emir_temp_directory"))).lexically_normal();
  if (output.filename().empty()) output = output.parent_path();
  std::vector<std::string> inputs = pad_files;
  for (const char* key : {"-ploc_file_path", "-instance_power_file_path", "-technology_file_path", "-em_limit_file_path"}) {
    auto path = EMIRUTIL.getConfigValue<std::string>(config_map, key, "");
    if (!path.empty()) inputs.push_back(path);
  }
  for (const auto& path : inputs) {
    if (path.empty()) throw std::invalid_argument("empty supply input path");
    auto input = fs::weakly_canonical(fs::absolute(path));
    // A symlink can point outside the output tree while its directory entry
    // (or a symlinked parent directory) is still removed by cleanup. Check each
    // path component as well as the final target before accepting the input.
    for (auto entry = fs::absolute(path); !entry.empty();) {
      auto resolved = fs::weakly_canonical(entry);
      auto mismatch = std::mismatch(output.begin(), output.end(), resolved.begin(), resolved.end());
      if (mismatch.first == output.end())
        throw std::invalid_argument("input is inside the analysis output directory: " + path);
      auto parent = entry.parent_path();
      if (parent == entry) break;
      entry = parent;
    }
    if (!fs::is_regular_file(input)) throw std::invalid_argument("cannot read input file: " + path);
  }
  // clang-format off
  EMIRLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  EMIRLOG.info(Loc::current(), "____________________  _________________     _____________________________________  ");
  EMIRLOG.info(Loc::current(), "___(_)__  ____/__   |/  /___  _/__  __ \\    __  ___/__  __/__    |__  __ \\__  __/");
  EMIRLOG.info(Loc::current(), "__  /__  __/  __  /|_/ / __  / __  /_/ /    _____ \\__  /  __  /| |_  /_/ /_  /    ");
  EMIRLOG.info(Loc::current(), "_  / _  /___  _  /  / / __/ /  _  _, _/     ____/ /_  /   _  ___ |  _, _/_  /      ");
  EMIRLOG.info(Loc::current(), "/_/  /_____/  /_/  /_/  /___/  /_/ |_|      /____/ /_/    /_/  |_/_/ |_| /_/       ");
  EMIRLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  // clang-format on
  EMIRLOG.printLogFilePath();
  //////////////////////////////////////////////////////
  //////////////////////////////////////////////////////
  //////////////////////////////////////////////////////
  Monitor monitor;
  EMIRLOG.info(Loc::current(), "Starting...");

  IRAnalyzer::destroyInst();
  DataManager::initInst();
  EMIRDM.input(config_map);

  EMIRLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void EMIRInterface::runEMIR()
{
  Monitor monitor;
  EMIRLOG.info(Loc::current(), "Starting...");

  GraphBuilder::initInst();
  EMIRGB.build();
  GraphBuilder::destroyInst();

  IRAnalyzer::initInst();
  EMIRIA.analyze();
  for (const auto* name : {"supply_coverage.tsv", "supply_coverage.rpt"}) {
    const auto source_path = std::filesystem::path(EMIRDM.getConfig().ia_temp_directory_path) / name;
    const auto target_path = std::filesystem::path(EMIRDM.getConfig().er_temp_directory_path) / name;
    if (std::filesystem::exists(source_path)) {
      std::filesystem::copy_file(source_path, target_path, std::filesystem::copy_options::overwrite_existing);
    } else {
      std::error_code ec;
      std::filesystem::remove(target_path, ec);
    }
  }

  EMAnalyzer::initInst();
  EMIREA.analyze();
  EMAnalyzer::destroyInst();

  EMIRReporter::initInst();
  EMIRER.report();
  EMIRReporter::destroyInst();

  EMIRLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void EMIRInterface::destroyEMIR()
{
  Monitor monitor;
  EMIRLOG.info(Loc::current(), "Starting...");

  EMIRDM.output();
  IRAnalyzer::destroyInst();
  DataManager::destroyInst();

  EMIRLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());

  EMIRLOG.printLogFilePath();
  // clang-format off
  EMIRLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  EMIRLOG.info(Loc::current(), "____________________  _________________     _____________________   _____________________  __ ");
  EMIRLOG.info(Loc::current(), "___(_)__  ____/__   |/  /___  _/__  __ \\    ___  ____/___  _/__  | / /___  _/_  ___/__  / / /");
  EMIRLOG.info(Loc::current(), "__  /__  __/  __  /|_/ / __  / __  /_/ /    __  /_    __  / __   |/ / __  / _____ \\__  /_/ / ");
  EMIRLOG.info(Loc::current(), "_  / _  /___  _  /  / / __/ /  _  _, _/     _  __/   __/ /  _  /|  / __/ /  ____/ /_  __  /   ");
  EMIRLOG.info(Loc::current(), "/_/  /_____/  /_/  /_/  /___/  /_/ |_|      /_/      /___/  /_/ |_/  /___/  /____/ /_/ /_/    ");
  EMIRLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  // clang-format on
  Logger::destroyInst();
}

void EMIRInterface::abortEMIR() noexcept
{
  try {
    EMIRReporter::destroyInst();
    EMAnalyzer::destroyInst();
    IRAnalyzer::destroyInst();
    GraphBuilder::destroyInst();
    DataManager::destroyInst();
    Logger::destroyInst();
  } catch (...) {
  }
}

#endif

#endif

#if 1  // EMIR调用外部的API

#if 1  // TopData

#if 1  // input

void EMIRInterface::input(std::map<std::string, std::any>& config_map)
{
  wrapConfig(config_map);
  wrapDatabase();
}

void EMIRInterface::wrapConfig(std::map<std::string, std::any>& config_map)
{
  /////////////////////////////////////////////
  EMIRDM.getConfig().temp_directory_path = EMIRUTIL.getConfigValue<std::string>(config_map, "-temp_directory_path", "./emir_temp_directory");
  EMIRDM.getConfig().instance_power_file_path = EMIRUTIL.getConfigValue<std::string>(config_map, "-instance_power_file_path", "");
  EMIRDM.getConfig().supply_ground_pins = EMIRUTIL.getConfigValue<std::map<std::string, std::string>>(config_map, "-supply_ground_pins", {});
  EMIRDM.getConfig().allow_unmapped_pg_pins = EMIRUTIL.getConfigValue<bool>(config_map, "-allow_unmapped_pg_pins", false);
  EMIRDM.getConfig().ploc_file_path = EMIRUTIL.getConfigValue<std::string>(config_map, "-ploc_file_path", "");
  EMIRDM.getConfig().pad_files = EMIRUTIL.getConfigValue<std::vector<std::string>>(config_map, "-pad_files", {});
  EMIRDM.getConfig().add_ploc_from_top_def = EMIRUTIL.getConfigValue<int32_t>(config_map, "-add_ploc_from_top_def", 0) == 1;
  EMIRDM.getConfig().technology_file_path = EMIRUTIL.getConfigValue<std::string>(config_map, "-technology_file_path", "");
  EMIRDM.getConfig().em_limit_file_path = EMIRUTIL.getConfigValue<std::string>(config_map, "-em_limit_file_path", "");
  EMIRDM.getConfig().temperature_c = EMIRUTIL.getConfigValue<double>(config_map, "-temperature_c", 25.0);
  EMIRDM.getConfig().em_violation_threshold_percent = EMIRUTIL.getConfigValue<double>(config_map, "-em_violation_threshold_percent", 100.0);
  EMIRDM.getConfig().thread_number = EMIRUTIL.getConfigValue<int32_t>(config_map, "-thread_number", 128);
  auto& config = EMIRDM.getConfig();
  config.ir_solver = EMIRUTIL.getConfigValue<std::string>(config_map, "-ir_solver", "auto");
  config.ir_solver_tolerance = EMIRUTIL.getConfigValue<double>(config_map, "-ir_solver_tolerance", 1.e-10);
  config.ir_solver_max_iterations = EMIRUTIL.getConfigValue<int32_t>(config_map, "-ir_solver_max_iterations", 2000);
  IRSolverOptions options;
  options.method = config.ir_solver;
  options.relative_tolerance = config.ir_solver_tolerance;
  options.max_iterations = config.ir_solver_max_iterations;
  try {
    IRLinearSolver::validateOptions(options);
    if (options.relative_tolerance > 1.e-8) {
      throw std::invalid_argument("ir_solver_tolerance must be <= 1e-8 to preserve IR residual/current-balance checks");
    }
  } catch (const std::exception& error) {
    EMIRLOG.error(Loc::current(), "Invalid IR solver configuration: ", error.what());
  }
  omp_set_num_threads(std::max(EMIRDM.getConfig().thread_number, 1));
  /////////////////////////////////////////////
}

void EMIRInterface::wrapDatabase()
{
  if (!_database_wrapper) {
    throw std::logic_error("iEMIR requires an EccDB design source");
  }
  _database_wrapper();
}

void EMIRInterface::output()
{
}

#endif

#endif

#endif

}  // namespace iemir
