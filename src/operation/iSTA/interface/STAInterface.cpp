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
#include "STAInterface.hpp"

#include <any>
#include <cmath>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <unordered_map>

#include "ClockTreeGraphExporter.hpp"
#include "MinTimingDataExporter.hpp"
#include "ReadHierarchy.hpp"
#include "ReadLiberty.hpp"
#include "ReadNetwork.hpp"
#include "ReadParasitics.hpp"
#include "SdcWriter.hpp"
#include "SparseTimingSnapshot.hpp"
#include "TimingDataExporter.hpp"

#ifdef __GLIBC__
#include <malloc.h>
#endif

#include <chrono>

#include "DataManager.hpp"
#include "DelayCalculator.hpp"
#include "LibertyWriter.hpp"
#include "Logger.hpp"
#include "ModelExtractor.hpp"
#include "Monitor.hpp"
#include "PathChecker.hpp"
#include "SdcCommand.hpp"
#include "SdcReader.hpp"
#include "SdcTraceJson.hpp"
#include "SdfWriter.hpp"
#include "TimingAnalyzer.hpp"
#include "TimingReporter.hpp"
#include "Utility.hpp"
#include "idm.h"
#include "network/LinkNetwork.hpp"
#include "sdc/SdcModelDump.hpp"
#include "sdc/TimingClock.hpp"
#include "sdc/TimingPortConstraint.hpp"

namespace ista {

namespace {

double modelTransitionPs(TimingClock& clock, TransType transition, double time_unit_ps)
{
  const auto max = clock.get_transition_map().find(AnalysisType::kMax);
  if (max != clock.get_transition_map().end()) {
    const auto value = max->second.find(transition);
    if (value != max->second.end())
      return value->second * time_unit_ps;
  }
  const auto min = clock.get_transition_map().find(AnalysisType::kMin);
  if (min != clock.get_transition_map().end()) {
    const auto value = min->second.find(transition);
    if (value != min->second.end())
      return value->second * time_unit_ps;
  }
  return 0.0;
}

void seedStructuralElectricalInputs(TimingData& snapshot, Database& database)
{
  std::unordered_map<std::string, TimingPinData*> pins;
  pins.reserve(snapshot.pins.size());
  for (auto& pin : snapshot.pins)
    pins.emplace(pin.name, &pin);

  // Input transition constraints are the electrical boundary for PI-launched
  // model states. Keep the seed in the same ps unit as the exported LUTs.
  for (const auto& [name, constraint] : database.sdc().get_port_constraint_map()) {
    const auto pin_it = database.network().pins().find(name);
    const auto exported = pins.find(name);
    if (pin_it == database.network().pins().end() || exported == pins.end() || !pin_it->second.get_is_port()
        || (pin_it->second.get_direction() != PinDirection::kInput && pin_it->second.get_direction() != PinDirection::kInout))
      continue;
    exported->second->max_rise_slew_ps = constraint.get_input_transition(AnalysisType::kMax, TransType::kRise) * snapshot.time_unit_ps;
    exported->second->max_fall_slew_ps = constraint.get_input_transition(AnalysisType::kMax, TransType::kFall) * snapshot.time_unit_ps;
  }

  // Clock pins have no numeric waveform in structural preparation. Use the
  // SDC ideal transition as the CK boundary so the normal LUT CK->Q arc still
  // evaluates with the same electrical seed as complete STA.
  for (const auto& pin_name : snapshot.clock_pins) {
    const auto exported = pins.find(pin_name);
    const auto point = database.graph().points().find(pin_name);
    if (exported == pins.end() || point == database.graph().points().end())
      continue;
    double rise = 0.0;
    double fall = 0.0;
    for (const auto& [clock_name, state] : point->second.get_clock_state_map()) {
      (void) state;
      const auto clock = database.sdc().get_clock_map().find(clock_name);
      if (clock == database.sdc().get_clock_map().end())
        continue;
      rise = std::max(rise, modelTransitionPs(clock->second, TransType::kRise, snapshot.time_unit_ps));
      fall = std::max(fall, modelTransitionPs(clock->second, TransType::kFall, snapshot.time_unit_ps));
    }
    exported->second->max_rise_slew_ps = rise;
    exported->second->max_fall_slew_ps = fall;
  }
}

}  // namespace

// public

STAInterface& STAInterface::getInst()
{
  if (_sta_interface_instance == nullptr) {
    _sta_interface_instance = new STAInterface();
  }
  return *_sta_interface_instance;
}

void STAInterface::destroyInst()
{
  if (_sta_interface_instance != nullptr) {
    delete _sta_interface_instance;
    _sta_interface_instance = nullptr;
  }
}

bool STAInterface::initSTA(std::map<std::string, std::any> config_map)
{
  return initialize(std::move(config_map), InputScope::kTiming);
}

bool STAInterface::initialize(std::map<std::string, std::any> config_map, InputScope scope, std::shared_ptr<const idm::RawLibertyGeneration> liberty)
{
  if (config_map.contains("-small_net_limit_ps")) {
    const double value = std::any_cast<double>(config_map.at("-small_net_limit_ps"));
    if (!std::isfinite(value) || value < 0.)
      throw std::invalid_argument("-small_net_limit_ps must be finite and nonnegative");
  }
  for (const std::string key : {"-min_slew_degradation", "-adjust_driver_resistance", "-check_constant_capacitance"}) {
    if (config_map.contains(key)) {
      int32_t value = std::any_cast<int32_t>(config_map.at(key));
      if (value != 0 && value != 1)
        throw std::invalid_argument(key + " must be 0 or 1");
    }
  }
  // From this point initialization may mutate the shared design and constraints.
  _initialized = false;
  _model_ready = false;
  _timing_ready = false;
  Logger::initInst();
  // clang-format off
  STALOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  STALOG.info(Loc::current(), "_____ _______________________       _______________________ ________ ________ ");
  STALOG.info(Loc::current(), "___(_)__  ___/___  __/___    |      __  ___/___  __/___    |___  __ \\___  __/");
  STALOG.info(Loc::current(), "__  / _____ \\ __  /   __  /| |      _____ \\ __  /   __  /| |__  /_/ /__  /  ");
  STALOG.info(Loc::current(), "_  /  ____/ / _  /    _  ___ |      ____/ / _  /    _  ___ |_  _, _/ _  /     ");
  STALOG.info(Loc::current(), "/_/   /____/  /_/     /_/  |_|      /____/  /_/     /_/  |_|/_/ |_|  /_/      ");
  STALOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  // clang-format on
  STALOG.printLogFilePath();
  //////////////////////////////////////////////////////
  //////////////////////////////////////////////////////
  //////////////////////////////////////////////////////
  Monitor monitor;
  STALOG.info(Loc::current(), "Starting...");

  DataManager::initInst();
  readDesign(config_map, scope, std::move(liberty));
  DelayCalculator::initInst();
  SdcCommand::initInst();
  sdc::registerSdcCommands(SdcCommand::getInst());
  if (config_map.contains("-hierarchy_verilog")) {
    const auto file = std::any_cast<std::string>(config_map.at("-hierarchy_verilog"));
    if (!file.empty())
      readHierarchy(STADM.getDatabase().network(), *dmInst->get_idb_layout(), file);
  }
  if (scope == InputScope::kTiming)
    ReadParasitics(STADM.getDatabase().parasitics(), STADM.getDatabase().network()).read();
  // Simulation values are derived from constraints and are rebuilt by analysis.
  STADM.getDatabase().graph().simValues().clear();
  if (!readSdc(STADM.getDatabase().sdc())) {
    return false;
  }

  _initialized = true;
  _model_ready = false;
  _timing_ready = false;

  STALOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
  return true;
}

bool STAInterface::tryInitConstraints(std::map<std::string, std::any> config_map, std::string& diagnostic, bool defer_internal_network,
                                      std::shared_ptr<const idm::RawLibertyGeneration> liberty)
{
  diagnostic.clear();
  try {
    const auto scope = defer_internal_network && !config_map.contains("-hierarchy_verilog") ? InputScope::kPortConstraints : InputScope::kConstraints;
    if (initialize(std::move(config_map), scope, std::move(liberty)))
      return true;
    const auto& errors = SdcCommand::getInst().getErrors();
    diagnostic = errors.empty() ? "native_sdc_load_failed" : "line " + std::to_string(errors.front().line_number) + ": " + errors.front().message;
  } catch (const std::exception& error) {
    // initialize() invalidates readiness at its mutation boundary. A rejected
    // configuration never crosses that boundary and must preserve a live session.
    diagnostic = error.what();
  }
  return false;
}

void STAInterface::prepareTimingModel()
{
  if (!_initialized) {
    throw std::runtime_error("STA must be initialized before prepareTimingModel");
  }
  TimingAnalyzer analyzer(STADM.getDatabase(), STADC, STADM.getConfig().check_constant_capacitance != 0);
  if (_model_ready && analyzer.isStructureCurrent()) {
    return;
  }

  _model_ready = false;
  _timing_ready = false;
  Monitor monitor;
  STALOG.info(Loc::current(), "Starting structural timing model preparation...");
  analyzer.prepareStructure();
  _model_ready = true;
  _timing_ready = false;
  STALOG.info(Loc::current(), "Completed structural timing model preparation", monitor.getStatsInfo());
}

void STAInterface::runSTA()
{
  if (!_initialized) {
    throw std::runtime_error("STA must be initialized before runSTA");
  }
  _timing_ready = false;
  Monitor monitor;
  STALOG.info(Loc::current(), "Starting...");

  try {
    TimingAnalyzer(STADM.getDatabase(), STADC, STADM.getConfig().check_constant_capacitance != 0, STADM.getConfig().thread_number).analyze(_model_ready);

    TimingReporter(STADM.getDatabase(), STADM.getConfig()).report();

    if (STADM.getConfig().output_sdf) {
      STADC.completeCellArcDelays(STADM.getDatabase().graph());
      SdfWriter(STADM.getDatabase(), STADM.getConfig()).write();
    }

    STADC.clear();

    _analyzed_sdc_revision = STADM.getDatabase().sdc().revision();
    _timing_ready = true;
    _model_ready = true;
  } catch (...) {
    STADC.clear();
    _timing_ready = false;
    _model_ready = false;
    throw;
  }

  STALOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void STAInterface::writeSdc(const std::string& file_path)
{
  if (!_initialized) {
    throw std::runtime_error("STA must be initialized before write_sdc");
  }
  sdc::writeSdcFile(STADM.getDatabase(), file_path);
}

void STAInterface::extractLib()
{
  if (!_initialized) {
    throw std::runtime_error("STA must be initialized before extractLib");
  }
  _timing_ready = false;
  Monitor monitor;
  STALOG.info(Loc::current(), "Starting...");

  try {
    TimingAnalyzer(STADM.getDatabase(), STADC, STADM.getConfig().check_constant_capacitance != 0, STADM.getConfig().thread_number).analyze();

    PathChecker check(STADM.getDatabase(), STADC);
    auto timing_model = ModelExtractor(STADM.getDatabase(), check).extract();
    std::string output_path = STADM.getConfig().tc_temp_directory_path;
    liberty_writer::writeLib(timing_model, STADM.getDatabase().liberty(), output_path);

    STADC.clear();
    _analyzed_sdc_revision = STADM.getDatabase().sdc().revision();
    _timing_ready = true;
    _model_ready = true;
  } catch (...) {
    _timing_ready = false;
    _model_ready = false;
    throw;
  }

  STALOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void STAInterface::destroySTA()
{
  Monitor monitor;
  STALOG.info(Loc::current(), "Starting...");

  // Destruction also releases caches and is safe when init failed before the
  // calculator was constructed; getInst().clear() would throw in that case.
  DelayCalculator::destroyInst();
  {
    Monitor monitor;
    STALOG.info(Loc::current(), "Starting...");
    STALOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
  }
  SdcCommand::destroyInst();
  DataManager::destroyInst();

  STALOG.info(Loc::current(), "Completed", monitor.getStatsInfo());

  STALOG.printLogFilePath();
  // clang-format off
  STALOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  STALOG.info(Loc::current(), "_____ _______________________       _______________________   ________________________  __  ");
  STALOG.info(Loc::current(), "___(_)__  ___/___  __/___    |      ___  ____/____  _/___  | / /____  _/__  ___/___  / / /  ");
  STALOG.info(Loc::current(), "__  / _____ \\ __  /   __  /| |      __  /_     __  /  __   |/ /  __  /  _____ \\ __  /_/ / ");
  STALOG.info(Loc::current(), "_  /  ____/ / _  /    _  ___ |      _  __/    __/ /   _  /|  /  __/ /   ____/ / _  __  /    ");
  STALOG.info(Loc::current(), "/_/   /____/  /_/     /_/  |_|      /_/       /___/   /_/ |_/   /___/   /____/  /_/ /_/     ");
  STALOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  // clang-format on
  Logger::destroyInst();

  _initialized = false;
  _model_ready = false;
  _timing_ready = false;
  _analyzed_sdc_revision = 0;

#ifdef __GLIBC__
  // Every STA object (liberty trees, wrapped netlist, timing graph, report
  // buffers, ...) has been deleted above, but glibc keeps the freed pages
  // mapped in its arenas, so repeated in-process STA sessions keep inflating
  // the process RSS. Hand every freeable heap page back to the OS here.
  malloc_trim(0);
#endif
}

bool STAInterface::isTimingReady() const
{
  return _initialized && _timing_ready && DataManager::isInitialized() && _analyzed_sdc_revision == STADM.getDatabase().sdc().revision();
}

TimingData STAInterface::exportTimingData()
{
  if (!isTimingReady()) {
    throw std::runtime_error("timing export requires initialized and executed current-main STA");
  }
  TimingData snapshot = TimingDataExporter::exportData(STADM.getDatabase(), STADM.getConfig());
  exportMinTimingData(snapshot, STADM.getDatabase(), STADM.getConfig());
  SparseTimingExportAdapter::compile(snapshot);
  return snapshot;
}

TimingData STAInterface::exportTimingModel()
{
  if (!isModelReady()) {
    throw std::runtime_error("timing model export requires initialized and prepared structural timing model");
  }
  Monitor monitor;
  STALOG.info(Loc::current(), "Starting structural timing snapshot export...");
  TimingData snapshot = TimingDataExporter::exportData(STADM.getDatabase(), STADM.getConfig());
  STALOG.info(Loc::current(), "Structural base snapshot ready: pins=", snapshot.pins.size(), ", arcs=", snapshot.graph_arcs.size(),
              ", diagnostics=", snapshot.diagnostics.size(), "; phase ", monitor.getStatsInfo());
  seedStructuralElectricalInputs(snapshot, STADM.getDatabase());
  STALOG.info(Loc::current(), "Structural electrical seeds ready; phase ", monitor.getStatsInfo());
  exportMinTimingModel(snapshot, STADM.getDatabase(), STADM.getConfig());
  STALOG.info(Loc::current(), "Structural min contexts ready: contexts=", snapshot.min_contexts.size(), "; phase ", monitor.getStatsInfo());
  SparseTimingExportAdapter::compileModel(snapshot);
  STALOG.info(Loc::current(), "Structural max/min sparse snapshots ready: states=", snapshot.sparse.states.size(), "/", snapshot.sparse_min.states.size(),
              "; phase ", monitor.getStatsInfo());
  snapshot.diagnostics.push_back("preparation_mode=model_only; numeric timing values are not reference data");
  return snapshot;
}

ClockTreeGraphData STAInterface::exportClockTreeGraph()
{
  if (!isTimingReady()) {
    throw std::runtime_error("clock-tree graph export requires initialized and executed current-main STA");
  }
  return ista::exportClockTreeGraph(STADM.getDatabase());
}

// Fidelity channels [B] and [C] (plan §4.6). Deliberately not gated on
// _initialized: a rejected SDC leaves _initialized false while the commands
// before the failure are already retained (plan F5), which is exactly the state
// the comparator must see. An interpreter that never ran yields an empty trace,
// whose mode is "" - rejected by the consumer rather than read as "clean".
void STAInterface::setSdcTraceEnabled(bool enabled)
{
  SdcCommand::setTraceEnabled(enabled);
}

std::string STAInterface::exportSdcTraceJson()
{
  return ista::traceToJson(SdcCommand::getInst().getTrace()).dump();
}

std::string STAInterface::exportSdcModelJson()
{
  return ista::dumpSdcModel(STADM.getDatabase()).dump();
}

std::vector<TimingSlackData> STAInterface::exportSlackData()
{
  if (!isTimingReady()) {
    throw std::runtime_error("slack export requires initialized and executed current-main STA");
  }
  std::vector<TimingSlackData> result;
  for (PathGroup& group : STADM.getDatabase().pathGroups()) {
    for (auto& [endpoint, paths] : group.endpointPaths()) {
      for (TimingPath& path : paths) {
        TimingSlackData row;
        row.endpoint = endpoint;
        row.check = path.get_analysis_type() == AnalysisType::kMax ? "setup" : "hold";
        row.slack = path.get_slack();
        row.required = path.get_required_time();
        for (TimingPathPoint& point : path.get_point_list()) {
          TimingSlackPoint entry;
          entry.pin = point.get_pin_name();
          entry.arc = point.get_arc_name();
          entry.cell = point.get_cell_name();
          entry.arc_delay = point.get_arc_delay();
          entry.arrival = point.get_arrival();
          row.arrival = point.get_arrival();
          row.points.push_back(std::move(entry));
        }
        result.push_back(std::move(row));
      }
    }
  }
  return result;
}

void STAInterface::readDesign(std::map<std::string, std::any>& config_map, InputScope scope, std::shared_ptr<const idm::RawLibertyGeneration> generation)
{
  Monitor monitor;
  STALOG.info(Loc::current(), "Starting...");
  STADM.readConfig(config_map);
  STADM.getDatabase().sdc().set_sdc_file_path(dmInst->get_config().get_sdc_path());
  auto& database = STADM.getDatabase();
  ReadLiberty liberty(database.liberty(), database.network());
  if (scope == InputScope::kPortConstraints && STADM.getConfig().min_lib_paths.empty() && liberty.readMetadataFromIdb(generation)) {
    readPortNetwork(database.network());
    STADM.buildDesign(false);
    STADM.deferSdcNetwork([generation] {
      auto& database = STADM.getDatabase();
      readNetwork(database.network());
      ReadLiberty(database.liberty(), database.network()).read(STADM.getConfig().min_lib_paths, generation);
      LinkNetwork(database.network(), database.liberty(), false).link();
    });
    STALOG.info(Loc::current(), "Prepared iDB port constraint view.", monitor.getStatsInfo());
    return;
  }
  readNetwork(database.network());
  liberty.read(STADM.getConfig().min_lib_paths, generation);
  STADM.buildDesign(scope == InputScope::kTiming);
  STALOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

STAInterface* STAInterface::_sta_interface_instance = nullptr;

}  // namespace ista
