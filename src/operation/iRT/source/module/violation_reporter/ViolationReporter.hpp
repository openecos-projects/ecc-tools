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
#include "DataManager.hpp"
#include "Database.hpp"
#include "Monitor.hpp"

namespace irt {

#define RTVR (irt::ViolationReporter::getInst())

class ViolationReporter
{
 public:
  static void initInst();
  static ViolationReporter& getInst();
  static void destroyInst();
  // function
  void report();

 private:
  // self
  static ViolationReporter* _vr_instance;

  ViolationReporter() = default;
  ViolationReporter(const ViolationReporter& other) = delete;
  ViolationReporter(ViolationReporter&& other) = delete;
  ~ViolationReporter() = default;
  ViolationReporter& operator=(const ViolationReporter& other) = delete;
  ViolationReporter& operator=(ViolationReporter&& other) = delete;
  // function
  void uploadViolation();
  std::vector<Violation> getViolationList();

#if 1  // exhibit
  void updateSummary();
  void printSummary();
  void outputNetCSV();
  void outputViolationCSV();
#endif

#if 1  // debug
  void debugPlotVRModel(std::string flag);
#endif
};

}  // namespace irt
