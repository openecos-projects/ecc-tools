// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the License at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include "CEModel.hpp"
#include "CornerData.hpp"
#include "CrossLayerOverlap.hpp"
#include "DataManager.hpp"
#include "EdgeEnvInterval.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "ProcessConductor.hpp"
#include "RCXHeader.hpp"
#include "ReciprocalCap.hpp"
#include "TopoEdge.hpp"

namespace ircx {

#define RCXCE (ircx::CapExtractor::getInst())

class CapExtractor
{
 public:
  static void initInst();
  static CapExtractor& getInst();
  static void destroyInst();

  void extract();

 private:
  static CapExtractor* _ce_instance;

  CapExtractor() = default;
  CapExtractor(const CapExtractor& other) = delete;
  CapExtractor(CapExtractor&& other) = delete;
  ~CapExtractor() = default;
  CapExtractor& operator=(const CapExtractor& other) = delete;
  CapExtractor& operator=(CapExtractor&& other) = delete;

  void buildGridSections(CEModel& ce_model, CornerData& corner);
  void finishPatternCoupling(CEModel& ce_model);
  void addDirectedCoupling(CEModel& ce_model, int32_t corner_idx, int32_t net_idx, int32_t edge_idx, TopoEdge* neighbor,
                           int32_t lo, int32_t hi, double cap);
  void extractCapacitance(CEModel& ce_model);
  void extractCornerCapacitance(CEModel& ce_model, int32_t corner_idx);
  std::string extractNetCapacitance(CEModel& ce_model, int32_t corner_idx, int32_t net_idx);
  std::string extractEdgeCapacitance(CEModel& ce_model, int32_t corner_idx, int32_t net_idx, int32_t edge_idx);
  std::string extractEdgeIntervalCapacitance(CEModel& ce_model, int32_t corner_idx, int32_t net_idx, int32_t edge_idx,
                                             int32_t interval_idx);
  std::string extractCapacitanceSpan(CEModel& ce_model, int32_t corner_idx, int32_t net_idx, int32_t edge_idx,
                                     int32_t interval_idx, int32_t start_coord, int32_t end_coord);
  const ProcessConductor* getProcessConductor(CornerData& corner_data, int32_t design_layer_idx);
};

}  // namespace ircx
