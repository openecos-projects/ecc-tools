// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
//
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <memory>
#include <unordered_map>

#include "Core.hpp"
#include "IOEdgeType.hpp"
#include "IOPin.hpp"
#include "NetPin.hpp"
#include "RoutingLayer.hpp"

namespace ifp {

class IOCellPlacer;

#define FPIP (ifp::IOPlacer::getInst())

class IOPlacer
{
 public:
  static void initInst();
  static IOPlacer& getInst();
  static void destroyInst();
  // function
  void place();
  void placeAuto();
  bool planDieForIO();

 private:
  // self
  static IOPlacer* _ip_instance;

  IOPlacer() = default;
  IOPlacer(const IOPlacer& other) = delete;
  IOPlacer(IOPlacer&& other) = delete;
  ~IOPlacer();
  IOPlacer& operator=(const IOPlacer& other) = delete;
  IOPlacer& operator=(IOPlacer&& other) = delete;
  // function

  void placeIOCell();
  void placePins(bool from_file);
  void buildNetIOPinIndex();
  void updateNetIOPin(IOPin& io_pin);

  std::unordered_map<std::string, std::vector<NetPin*>> _io_pin_to_net_pin_map;
  // Shared across the capacity checks and the final placement so the IO cell
  // definition is parsed once per run.
  std::unique_ptr<IOCellPlacer> _io_cell_placer;
};

}  // namespace ifp
