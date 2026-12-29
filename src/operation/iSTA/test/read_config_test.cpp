// SPDX-License-Identifier: MulanPSL-2.0
#include <omp.h>
#include <unistd.h>

#include <algorithm>
#include <any>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>

#include "DataManager.hpp"
#include "Logger.hpp"
#include "utility/logger/NativeOperation.hpp"

using namespace ista;

void require(bool value, const char* message)
{
  if (!value)
    throw std::runtime_error(message);
}

int main()
{
  Logger::initInst();
  DataManager::initInst();
  Config& config = STADM.getConfig();
  std::map<std::string, std::any> options;
  const int available_threads = std::min(omp_get_num_procs(), omp_get_thread_limit());
  omp_set_num_threads(available_threads == 1 ? 2 : 1);
  STADM.readConfig(options);
  require(options.empty(), "default lookup mutated input");
  require(config.temp_directory_path == "./sta_temp_directory", "default output directory");
  require(config.thread_number == available_threads && omp_get_max_threads() == available_threads, "default thread count ignored available CPUs");
  require(config.path_report_number == 1 && config.endpoint_path_report_number == 1 && !config.is_path_report_number_specified, "default report limits");
  require(config.output_timing_reports == 1 && config.output_timing_features == 1 && config.timing_path_limit == 20 && config.min_slew_degradation == 0
              && config.adjust_driver_resistance == 0 && config.timing_corner.empty(),
          "default export config");
  require(config.check_constant_capacitance == 0, "default calculation/check policy changed");
  require(!config.input_pins, "core reports should default to compact paths");
  options = {{"-input_pins", int32_t{1}}};
  STADM.readConfig(options);
  require(config.input_pins, "input pins were not enabled");
  options.clear();
  STADM.readConfig(options);
  require(!config.input_pins, "input pins leaked across sessions");
  const double default_limit = config.small_net_limit_ps;
  for (double value : {0., 2., 5.}) {
    options = {{"-small_net_limit_ps", value}};
    STADM.readConfig(options);
    require(config.small_net_limit_ps == value, "small network limit lost its ps-valued override");
  }
  options.clear();
  STADM.readConfig(options);
  require(config.small_net_limit_ps == default_limit, "small network limit leaked across initialization");
  options = {{"-nworst", int32_t{4}}, {"-thread_number", int32_t{0}}};
  STADM.readConfig(options);
  require(config.path_report_number == 4 && !config.is_path_report_number_specified, "nworst did not raise implicit max_paths");
  require(config.thread_number == 0 && omp_get_max_threads() == 1, "OpenMP clamp changed stored thread count");
  options = {{"-max_paths", int32_t{2}},
             {"-max_path", int32_t{3}},
             {"-path_report_number", int32_t{5}},
             {"-nworst", int32_t{8}},
             {"-slack_lesser_than", 0.25},
             {"-slack_greater_than", -0.75},
             {"-temp_directory_path", std::string{"custom"}},
             {"-timing_corner", std::string{"slow"}},
             {"-thread_number", int32_t{2}},
             {"-output_timing_reports", int32_t{0}},
             {"-output_timing_features", int32_t{0}},
             {"-timing_path_limit", int32_t{9}},
             {"-min_slew_degradation", int32_t{1}},
             {"-adjust_driver_resistance", int32_t{0}},
             {"-check_constant_capacitance", int32_t{1}}};
  STADM.readConfig(options);
  require(config.path_report_number == 5 && config.endpoint_path_report_number == 8 && config.is_path_report_number_specified,
          "alias precedence or explicit limit changed");
  require(config.has_timing_report_slack_lesser_than && config.has_timing_report_slack_greater_than && config.timing_report_slack_lesser_than == 0.25
              && config.timing_report_slack_greater_than == -0.75,
          "slack bounds changed");
  require(config.thread_number == 2 && omp_get_max_threads() == 2, "explicit thread count ignored");
  require(config.temp_directory_path == "custom" && config.timing_corner == "slow" && config.output_timing_reports == 0
              && config.output_timing_features == 0 && config.timing_path_limit == 9 && config.min_slew_degradation == 1
              && config.adjust_driver_resistance == 0,
          "explicit config changed");
  require(config.check_constant_capacitance == 1, "explicit calculation/check policy ignored");
  options.clear();
  STADM.readConfig(options);
  require(config.thread_number == available_threads && omp_get_max_threads() == available_threads, "thread override leaked across initialization");
  require(config.check_constant_capacitance == 0, "calculation/check policy leaked across initialization");
  require(!config.has_timing_report_slack_lesser_than && !config.has_timing_report_slack_greater_than && config.timing_report_slack_lesser_than == 0.25
              && config.timing_report_slack_greater_than == -0.75,
          "repeat import must disable bounds while retaining inactive values");
  options = {{"-thread_number", std::string{"wrong type"}}};
  bool rejected = false;
  try {
    STADM.readConfig(options);
  } catch (const std::bad_any_cast&) {
    rejected = true;
  }
  require(rejected, "wrong config type accepted");
  // The caller chooses an output root; only STA-owned subdirectories may be
  // refreshed. A design or unrelated note in the parent must survive init.
  const auto directory = std::filesystem::temp_directory_path() / ("ista-output-owner-" + std::to_string(getpid()));
  std::filesystem::create_directories(directory / "inputs");
  std::ofstream(directory / "inputs/design.sdc") << "create_clock -period 10 clk\n";
  std::ofstream(directory / "notes.txt") << "keep";
  std::filesystem::create_directories(directory / "timing_reporter");
  std::ofstream(directory / "timing_reporter/timing_max.rpt") << "previous run";
  options = {{"-temp_directory_path", directory.string()}};
  STADM.readConfig(options);
  STADM.buildDesign();
  const bool preserved = std::filesystem::is_regular_file(directory / "inputs/design.sdc") && std::filesystem::is_regular_file(directory / "notes.txt");
  const bool refreshed = std::filesystem::is_directory(directory / "timing_reporter") && !std::filesystem::exists(directory / "timing_reporter/timing_max.rpt");
  Logger::getInst().closeLogFileStream();
  {
    ecc::NativeOperation operation("run_sta");
    try {
      STALOG.openLogFileStream(directory.string());
      require(false, "opened a directory as a log file");
    } catch (const ecos::diag::NativeToolError& error) {
      require(error.canonical_code() == "artifact.write_failed" && error.operation() == "run_sta", "missing native log error metadata");
    }
    try {
      STALOG.error(Loc::current(), "corner failed");
    } catch (const ecos::diag::NativeToolError& error) {
      require(error.canonical_code() == "sta.corner_failed" && error.operation() == "run_sta", "missing native corner error metadata");
    }
  }
  std::filesystem::remove_all(directory);
  require(preserved, "STA initialization removed unrelated files from the output root");
  require(refreshed, "STA-owned report directory retained stale results");
  DataManager::destroyInst();
  Logger::destroyInst();
}
