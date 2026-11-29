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
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include "GeometryLayerMetadata.h"
#include "GeometryStore.h"
#include "IdbLayer.h"
#include "Logger.hpp"
#include "MIModel.hpp"
#include "Monitor.hpp"

namespace imj {

#define MJMI (imj::MetalInserter::getInst())

class MetalInserter
{
 public:
  static void initInst();
  static MetalInserter& getInst();
  static void destroyInst();
  // function
  void insert(std::map<std::string, std::any> config_map);

 private:
  // self
  static MetalInserter* _mi_instance;

  MetalInserter() = default;
  MetalInserter(const MetalInserter& other) = delete;
  MetalInserter(MetalInserter&& other) = delete;
  ~MetalInserter() = default;
  MetalInserter& operator=(const MetalInserter& other) = delete;
  MetalInserter& operator=(MetalInserter&& other) = delete;
  // function

#if 1  // 初始化

  MIModel initMIModel(std::map<std::string, std::any>& config_map);
  void setMIComParam(MIModel& mi_model, std::map<std::string, std::any>& config_map);
  void initDatabaseInfo(MIModel& mi_model);
  void initMILayerList(MIModel& mi_model);
  int32_t getRoutingLayerIdx(const std::vector<idb::IdbLayer*>& idb_routing_layer_list, const std::string& layer_name);
  MILayer initMILayer(idb::IdbLayerRouting* idb_routing_layer, const std::vector<ecc::geometry::GeometryLayerMetadata>& geometry_layer_list);
  int32_t getGeometryLayerIdx(const std::string& layer_name, const std::vector<ecc::geometry::GeometryLayerMetadata>& geometry_layer_list);
  int32_t getMinArea(idb::IdbLayerRouting* idb_routing_layer);
  int32_t getCeilDiv(int32_t dividend, int32_t divisor);
  int32_t getMaxSpacing(idb::IdbLayerRouting* idb_routing_layer);

#endif

#if 1  // 构建

  void buildMetalFill(MIModel& mi_model);
  void buildGeometryStore(ecc::geometry::GeometryStore& geometry_store);
  idb::IdbLayerRouting* getRoutingLayer(const std::string& layer_name);
  int32_t getDefaultSpacing(idb::IdbLayerRouting* idb_routing_layer, int32_t wire_width);
  int32_t getPRLSpacing(idb::IdbLayerRouting* idb_routing_layer, int32_t wire_width, int32_t parallel_length);
#endif

#if 1  // 输出

  void writeMetalFill(MIModel& mi_model);
  void printResult(MIModel& mi_model);
  void printLayerResult(MIModel& mi_model, MILayer& mi_layer);

#endif
};

}  // namespace imj
