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

#include <array>
#include <map>
#include "PWHeader.hpp"

namespace ipw {

class Config
{
 public:
  Config() = default;
  ~Config() = default;
  /////////////////////////////////////////////
  // **********        PW        ********** //
  std::string temp_directory_path;  // required
  int32_t thread_number;            // optional
  std::string replay_geometry_directory;  // Empty disables Replay geometry collection.
  std::map<std::string, std::array<int32_t, 4>> replay_instance_bounds;
  int32_t min_slew_degradation = 1;
  std::string sdc_file_path;  // input
  // 峰值（time_based）流程的 X 翻转折算系数和初始化处理选项。
  double x_transition_derate_factor = 0.5;
  bool include_initial_x_transitions = false;
  /////////////////////////////////////////////
  // **********        PW        ********** //
  std::string log_file_path;  // building
  // **********    DataManager    ********** //
  std::string dm_temp_directory_path;  // building
  // **********   GraphBuilder    ********** //
  std::string gb_temp_directory_path;  // building
  // ********* DelayCalculator   ********* //
  std::string dc_temp_directory_path;  // building
  // ******** ClockPropagator    ********* //
  std::string cp_temp_directory_path;  // building
  // ********* SignalPropagator   ********* //
  std::string sp_temp_directory_path;  // building
  // ********* PowerPropagator    ********* //
  std::string pp_temp_directory_path;  // building
  // ********** PowerAnalyzer    ********* //
  std::string pa_temp_directory_path;  // building
  // **********  PowerReporter    ********** //
  std::string pr_temp_directory_path;  // building
  /////////////////////////////////////////////
};

}  // namespace ipw
