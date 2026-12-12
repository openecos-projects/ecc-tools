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
#include "FPInterface.hpp"

#include <omp.h>

#include "DataManager.hpp"
#include "DieBuilder.hpp"
#include "IOPlacer.hpp"
#include "Logger.hpp"
#include "MacroPlacer.hpp"
#include "Monitor.hpp"
#include "PDNGenerator.hpp"
#include "PhyPlacer.hpp"
#include "ReplayCapture.hpp"
#include "Utility.hpp"
#include "idm.h"

namespace ifp {

FPInterface* FPInterface::_fp_interface_instance = nullptr;

// public

FPInterface& FPInterface::getInst()
{
  if (_fp_interface_instance == nullptr) {
    _fp_interface_instance = new FPInterface();
  }
  return *_fp_interface_instance;
}

void FPInterface::destroyInst()
{
  if (_fp_interface_instance != nullptr) {
    delete _fp_interface_instance;
    _fp_interface_instance = nullptr;
  }
}

void FPInterface::initFP(std::map<std::string, std::any> config_map)
{
  _run_state = RunCommitState::kFailed;
  if (_previous_max_threads == 0) {
    _previous_max_threads = omp_get_max_threads();
  } else {
    Logger::destroyInst();
  }
  ReplayCaptureGuard replay_capture;
  beginReplayCapture();
  _pg_via_min_size_cache.clear();
  _pg_via_stack_cache.clear();
  _pg_via_shapes_cache.clear();
  _core_obs_max_via_height_cache.clear();
  _adjusted_via_count = 0;
  Logger::initInst();
  // clang-format off
  FPLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  FPLOG.info(Loc::current(), "______________________     _____________________________________  ");
  FPLOG.info(Loc::current(), "___(_)__  ____/__  __ \\    __  ___/__  __/__    |__  __ \\__  __/");
  FPLOG.info(Loc::current(), "__  /__  /_   __  /_/ /    _____ \\__  /  __  /| |_  /_/ /_  /    ");
  FPLOG.info(Loc::current(), "_  / _  __/   _  ____/     ____/ /_  /   _  ___ |  _, _/_  /      ");
  FPLOG.info(Loc::current(), "/_/  /_/      /_/          /____/ /_/    /_/  |_/_/ |_| /_/       ");
  FPLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  // clang-format on
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  DataManager::initInst();
  input(config_map);
  FPDM.finalizeInput();

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
  _run_state = RunCommitState::kReady;
  replay_capture.release();
}

void FPInterface::runFP()
{
  ReplayCaptureGuard replay_capture;
  _run_state = RunCommitState::kFailed;
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  DieBuilder::initInst();
  FPDB.build();
  DieBuilder::destroyInst();

  IOPlacer::initInst();
  if (FPDM.getConfig().io_placer_mode == IOPlacerMode::kIOCell && !FPIP.planDieForIO()) {
    FPLOG.error(Loc::current(), "IO cell capacity check failed; stopping floorplan.");
    IOPlacer::destroyInst();
    return;
  }
  FPIP.place();
  captureReplay("io_placement", "place io pins");
  IOPlacer::destroyInst();

  MacroPlacer::initInst();
  FPMP.place();
  MacroPlacer::destroyInst();

  PhyPlacer::initInst();
  FPPP.place();
  PhyPlacer::destroyInst();

  PDNGenerator::initInst();
  FPPG.generate();
  captureReplay("pdn_complete", "PDN");
  PDNGenerator::destroyInst();

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
  _run_state = RunCommitState::kPendingFullOutput;
  replay_capture.release();
}

void FPInterface::runSimpleFP()
{
  _run_state = RunCommitState::kFailed;
  ReplayCaptureGuard replay_capture;
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  DieBuilder::initInst();
  FPDB.build();
  DieBuilder::destroyInst();

  IOPlacer::initInst();
  if (FPDM.getConfig().io_placer_mode == IOPlacerMode::kIOCell && !FPIP.planDieForIO()) {
    FPLOG.error(Loc::current(), "IO cell capacity check failed; stopping simple floorplan.");
    IOPlacer::destroyInst();
    return;
  }
  FPIP.placeAuto();
  captureReplay("io_placement", "init floorplan");
  IOPlacer::destroyInst();

  outputInstanceNameChanges();
  outputFloorplan();
  outputIOPinList();
  outputIOInstancePlacement();
  outputNewInstanceList();
  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
  _run_state = RunCommitState::kCommitted;
  replay_capture.release();
}

void FPInterface::destroyFP()
{
  ReplayCaptureGuard replay_capture;
  // Teardown must run even when an IDB write fails in an embedded host.
  struct Cleanup
  {
    int previous_max_threads;
    ~Cleanup()
    {
      DieBuilder::destroyInst();
      IOPlacer::destroyInst();
      MacroPlacer::destroyInst();
      PhyPlacer::destroyInst();
      PDNGenerator::destroyInst();
      DataManager::destroyInst();
      Logger::destroyInst();
      if (previous_max_threads > 0) {
        omp_set_num_threads(previous_max_threads);
      }
    }
  } cleanup{std::exchange(_previous_max_threads, 0)};

  if (_run_state == RunCommitState::kPendingFullOutput) {
    _run_state = RunCommitState::kFailed;
    Monitor monitor;
    FPLOG.info(Loc::current(), "Starting...");

    output();
    _run_state = RunCommitState::kCommitted;

    FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
  }
}

void FPInterface::debugInputMacro(std::map<std::string, std::any> config_map)
{
  const auto path = FPUTIL.getConfigValue<std::string>(config_map, "-path", "");
  if (path.empty()) {
    FPLOG.error(Loc::current(), "The macro placement file path is empty!");
  }
  const auto placements = parseMacroPlacements(path, checkedMicronDBU(), true);
  auto* design = dmInst->get_idb_design();
  for (const auto& placement : placements) {
    if (!design->placeInstance(placement.name, placement.x, placement.y, unwrapPlacementOrientation(placement.orient), idb::IdbPlacementStatus::kFixed)) {
      FPLOG.error(Loc::current(), "Failed to place macro '", placement.name, "' from '", path, "'.");
    }
  }
  FPLOG.info(Loc::current(), "Loaded ", placements.size(), " macro placement(s) from '", path, "'.");
}

}  // namespace ifp
