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

#include <idm.h>
#include <pybind11/numpy.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <report_manager.h>

#include <algorithm>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "IdbEnum.h"
#include "IdbInstance.h"
#include "py_path_utils.h"

namespace python_interface {
bool setNet(const std::string& net_name, const std::string& type)
{
  return dmInst->setNetType(net_name, type);
}

bool removeExceptPgNet()
{
  dmInst->removeBlockageExceptPGNet();
  return true;
}

bool clearBlockage(const std::string& type)
{
  dmInst->clearBlockage(type);
  return true;
}

bool idbGet(const std::string& inst_name, const std::string& net_name, const std::optional<std::filesystem::path>& file_name)
{
  const std::string file_name_ = path_or_empty(file_name);
  bool ok = false;
  if (not inst_name.empty()) {
    ok |= rptInst->reportInstance(file_name_, inst_name);
  }
  if (not net_name.empty()) {
    ok |= rptInst->reportNet(file_name_, net_name);
  }
  return ok;
}

bool idbDeleteInstance(const std::string& inst_name)
{
  bool deleted = dmInst->get_idb_design()->removeInstanceSafe(inst_name);
  return deleted;
}

bool idbDeleteNet(const std::string& net_name)
{
  bool deleted = dmInst->get_idb_design()->removeNetSafe(net_name);
  return deleted;
}

bool idbCreateInstance(const std::string& inst_name, const std::string& cell_master, int coord_x, int coord_y, const std::string& orient,
                       const std::string& type, const std::string& status)
{
  auto* enumInst = IdbEnum::GetInstance();
  IdbOrient orient_enum = enumInst->get_site_property()->get_orient_value(orient);
  IdbInstanceType type_enum = enumInst->get_instance_property()->get_type(type);
  IdbPlacementStatus status_enum = status.empty() ? IdbPlacementStatus::kUnplaced : enumInst->get_instance_property()->get_status(status);

  IdbInstance* inst = dmInst->createInstance(inst_name, cell_master, coord_x, coord_y, orient_enum, type_enum, status_enum);
  return inst;
}

bool idbReplaceInstanceMaster(const std::string& inst_name, const std::string& new_master, bool preserve_pins = true)
{
  auto* design = dmInst->get_idb_design();
  return design != nullptr && design->replaceInstanceMaster(inst_name, new_master, preserve_pins);
}

bool idbCreateNet(const std::string& net_name, const std::string& conn_type)
{
  IdbConnectType type = IdbEnum::GetInstance()->get_connect_property()->get_type(conn_type);
  IdbNet* net = dmInst->createNet(net_name, type);
  return net;
}

// Netlist ECO primitives: attach and detach one instance pin, and read the
// pins a net carries. connectPinToNet moves a pin that is already on another
// net, so a rewire is one call per pin. Pin names follow net_pin_names:
// "inst/pin" for instance pins, and an empty or "PIN" instance name selects
// the IO pin "pin".
bool idbConnectPinToNet(const std::string& inst_name, const std::string& pin_name, const std::string& net_name)
{
  auto* design = dmInst->get_idb_design();
  if (design == nullptr) {
    return false;
  }
  IdbNet* net = design->get_net_list()->find_net(net_name);
  if (net == nullptr) {
    return false;
  }
  IdbPin* pin = nullptr;
  if (inst_name.empty() || inst_name == "PIN") {
    pin = design->get_io_pin_list()->find_pin(pin_name);
  } else if (IdbInstance* inst = design->get_instance_list()->find_instance(inst_name)) {
    pin = inst->get_pin_list()->find_pin(pin_name);
  }
  return pin != nullptr && design->connectPinToNet(pin, net);
}

bool idbDisconnectPinFromNet(const std::string& inst_name, const std::string& pin_name)
{
  auto* design = dmInst->get_idb_design();
  if (design == nullptr) {
    return false;
  }
  IdbPin* pin = nullptr;
  if (inst_name.empty() || inst_name == "PIN") {
    pin = design->get_io_pin_list()->find_pin(pin_name);
  } else if (IdbInstance* inst = design->get_instance_list()->find_instance(inst_name)) {
    pin = inst->get_pin_list()->find_pin(pin_name);
  }
  return pin != nullptr && pin->get_net() != nullptr && design->disconnectPinFromNet(pin);
}

std::vector<std::string> idbNetPinNames(const std::string& net_name)
{
  std::vector<std::string> names;
  auto* design = dmInst->get_idb_design();
  if (design == nullptr) {
    return names;
  }
  IdbNet* net = design->get_net_list()->find_net(net_name);
  if (net == nullptr) {
    return names;
  }
  for (IdbPin* pin : net->get_instance_pin_list()->get_pin_list()) {
    if (pin != nullptr && pin->get_instance() != nullptr) {
      names.push_back(pin->get_instance()->get_name() + "/" + pin->get_pin_name());
    }
  }
  for (IdbPin* pin : net->get_io_pins()->get_pin_list()) {
    if (pin != nullptr) {
      names.push_back("PIN/" + pin->get_pin_name());
    }
  }
  return names;
}
idm::DataManager* getDMInst()
{
  return dmInst;
}

template <typename T>
bool write_placement_back(idm::DataManager* db, pybind11::array_t<T, pybind11::array::c_style | pybind11::array::forcecast> const& x,
                          pybind11::array_t<T, pybind11::array::c_style | pybind11::array::forcecast> const& y)
{
  // assume all the movable nodes are in front of fixed nodes
  // this is ensured by sortNodeByPlaceStatus()
  auto len = std::min(x.size(), y.size());
  db->write_placement_back(x.data(), y.data(), static_cast<int>(len));

  return true;
}

}  // namespace python_interface
