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
 * @file CTSProcessExitTest.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-08-10
 * @brief Process-exit fallback test for CTS static RAII owners.
 */

#include <string>

#include "CTSAPI.hh"
#include "Design.hh"
#include "Logger.hh"
#include "data_manager/DataManager.hh"

auto main() -> int
{
  bool caught_cts_error = false;
  try {
    CTSLOG.error(icts::Loc::current(), "non_exiting_invariant_probe");
  } catch (const icts::CtsError&) {
    caught_cts_error = true;
  }
  if (!caught_cts_error) {
    return 1;
  }

  const auto init_status = icts::CTSAPI::init("/nonexistent/cts_config.json", "/nonexistent/work");
  if (init_status.code != icts::CTSStatusCode::kConfigError || icts::CTSAPI::lastStatus().code != icts::CTSStatusCode::kConfigError) {
    return 1;
  }

  const auto run_status = icts::CTSAPI::runCTS();
  if (run_status.code != icts::CTSStatusCode::kNotInitialized || icts::CTSAPI::lastStatus().code != icts::CTSStatusCode::kNotInitialized) {
    return 1;
  }

  icts::Logger::initInst();
  icts::DataManager::initInst();
  return CTSDM.getDesign().makeInst("process_exit_owned_inst") == nullptr ? 1 : 0;
}
