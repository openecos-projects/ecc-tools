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

#include "DataManager.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "Net.hpp"
#include "RCXHeader.hpp"
#include "Segment.hpp"
#include "TBNodeKey.hpp"
#include "TBTopo.hpp"
#include "TopoNode.hpp"

namespace ircx {

#define RCXTB (ircx::TopoBuilder::getInst())

class TopoBuilder
{
 public:
  static void initInst();
  static TopoBuilder& getInst();
  static void destroyInst();

  void build();

 private:
  static TopoBuilder* _tb_instance;

  TopoBuilder() = default;
  TopoBuilder(const TopoBuilder& other) = delete;
  TopoBuilder(TopoBuilder&& other) = delete;
  ~TopoBuilder() = default;
  TopoBuilder& operator=(const TopoBuilder& other) = delete;
  TopoBuilder& operator=(TopoBuilder&& other) = delete;

  void buildRegularNetTopoList(TopoPool& topo_pool);
  TBTopo buildNetTopo(Net& net);
  void buildSpecialEdgeList(TopoPool& topo_pool);
};

}  // namespace ircx
