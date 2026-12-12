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
#include "LVSInterface.hpp"

#include "ConnectType.hpp"
#include "DataManager.hpp"
#include "EntityChecker.hpp"
#include "IdbBusBitChars.h"
#include "IdbDesign.h"
#include "IdbDie.h"
#include "IdbInstance.h"
#include "IdbLayout.h"
#include "IdbNet.h"
#include "IdbPins.h"
#include "IdbSite.h"
#include "IdbSpecialNet.h"
#include "IdbVias.h"
#include "LVSHeader.hpp"
#include "LVSReporter.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "PDNChecker.hpp"
#include "ReplayCapture.h"
#include "RoutingChecker.hpp"
#include "RoutingShape.hpp"
#include "Utility.hpp"
#include "VerilogConstantNet.hh"
#include "idm.h"

namespace ilvs {

namespace {

bool hasEscapedBusDelimiter(std::string_view name, char left_delim, char right_delim)
{
  for (size_t idx = 0; idx + 1 < name.size(); ++idx) {
    if (name[idx] == '\\' && (name[idx + 1] == left_delim || name[idx + 1] == right_delim)) {
      return true;
    }
  }
  return false;
}

std::string unescapeBusDelimiters(std::string_view name, char left_delim, char right_delim)
{
  std::string out;
  out.reserve(name.size());
  for (size_t idx = 0; idx < name.size(); ++idx) {
    if (name[idx] == '\\' && idx + 1 < name.size() && (name[idx + 1] == left_delim || name[idx + 1] == right_delim)) {
      out.push_back(name[++idx]);
      continue;
    }
    out.push_back(name[idx]);
  }
  return out;
}

std::unordered_map<std::string, std::string> buildCollisionSafeRenameMap(const std::vector<std::string>& raw_names, char left_delim,
                                                                         char right_delim)
{
  std::unordered_set<std::string> unique_raw_names(raw_names.begin(), raw_names.end());
  std::unordered_map<std::string, size_t> target_counts;
  std::vector<std::pair<std::string, std::string>> candidates;
  for (const std::string& raw : unique_raw_names) {
    if (!hasEscapedBusDelimiter(raw, left_delim, right_delim)) {
      continue;
    }
    std::string candidate = unescapeBusDelimiters(raw, left_delim, right_delim);
    ++target_counts[candidate];
    candidates.emplace_back(raw, std::move(candidate));
  }
  if (candidates.empty()) {
    return {};
  }
  for (const std::string& raw : unique_raw_names) {
    if (hasEscapedBusDelimiter(raw, left_delim, right_delim)) {
      continue;
    }
    auto iter = target_counts.find(raw);
    if (iter != target_counts.end()) {
      ++iter->second;
    }
  }

  std::unordered_map<std::string, std::string> rename_map;
  rename_map.reserve(candidates.size());
  for (auto& [raw, candidate] : candidates) {
    if (target_counts[candidate] == 1) {
      rename_map.emplace(std::move(raw), std::move(candidate));
    }
  }
  return rename_map;
}

}  // namespace

struct LVSInterface::DesignNameNormalizer
{
  char left_delimiter = '[';
  char right_delimiter = ']';
  std::unordered_map<std::string, std::string> instance_rename_map;
  std::unordered_map<std::string, std::string> io_pin_rename_map;
  std::unordered_map<std::string, std::string> net_rename_map;

  DesignNameNormalizer(idb::IdbDesign* design, const idb::IdbBusBitChars* bus_bit_chars)
  {
    const idb::IdbBusBitChars* effective_bus_chars
        = bus_bit_chars != nullptr ? bus_bit_chars : (design != nullptr ? design->get_bus_bit_chars() : nullptr);
    if (effective_bus_chars != nullptr) {
      left_delimiter = effective_bus_chars->getLeftDelimiter();
      right_delimiter = effective_bus_chars->getRightDelimiter();
    }
    if (design == nullptr) {
      return;
    }

    if (idb::IdbInstanceList* instance_list = design->get_instance_list(); instance_list != nullptr) {
      bool any_escaped = false;
      for (idb::IdbInstance* instance : instance_list->get_instance_list()) {
        if (instance != nullptr && hasEscapedBusDelimiter(instance->get_name(), left_delimiter, right_delimiter)) {
          any_escaped = true;
          break;
        }
      }
      if (any_escaped) {
        std::vector<std::string> raw_names;
        raw_names.reserve(instance_list->get_instance_list().size());
        for (idb::IdbInstance* instance : instance_list->get_instance_list()) {
          if (instance != nullptr) {
            raw_names.push_back(instance->get_name());
          }
        }
        instance_rename_map = buildCollisionSafeRenameMap(raw_names, left_delimiter, right_delimiter);
      }
    }

    if (idb::IdbPins* io_pin_list = design->get_io_pin_list(); io_pin_list != nullptr) {
      bool any_escaped = false;
      for (idb::IdbPin* pin : io_pin_list->get_pin_list()) {
        if (pin != nullptr && hasEscapedBusDelimiter(pin->get_pin_name(), left_delimiter, right_delimiter)) {
          any_escaped = true;
          break;
        }
      }
      if (any_escaped) {
        std::vector<std::string> raw_names;
        raw_names.reserve(io_pin_list->get_pin_list().size());
        for (idb::IdbPin* pin : io_pin_list->get_pin_list()) {
          if (pin != nullptr) {
            raw_names.push_back(pin->get_pin_name());
          }
        }
        io_pin_rename_map = buildCollisionSafeRenameMap(raw_names, left_delimiter, right_delimiter);
      }
    }

    bool any_escaped_net = false;
    if (idb::IdbNetList* net_list = design->get_net_list(); net_list != nullptr) {
      for (idb::IdbNet* net : net_list->get_net_list()) {
        if (net != nullptr && hasEscapedBusDelimiter(net->get_net_name(), left_delimiter, right_delimiter)) {
          any_escaped_net = true;
          break;
        }
      }
    }
    if (!any_escaped_net && design->get_special_net_list() != nullptr) {
      for (idb::IdbSpecialNet* special_net : design->get_special_net_list()->get_net_list()) {
        if (special_net != nullptr && hasEscapedBusDelimiter(special_net->get_net_name(), left_delimiter, right_delimiter)) {
          any_escaped_net = true;
          break;
        }
      }
    }
    if (any_escaped_net) {
      std::vector<std::string> raw_net_names;
      if (idb::IdbNetList* net_list = design->get_net_list(); net_list != nullptr) {
        raw_net_names.reserve(net_list->get_net_list().size());
        for (idb::IdbNet* net : net_list->get_net_list()) {
          if (net != nullptr) {
            raw_net_names.push_back(net->get_net_name());
          }
        }
      }
      if (idb::IdbSpecialNetList* special_net_list = design->get_special_net_list(); special_net_list != nullptr) {
        for (idb::IdbSpecialNet* special_net : special_net_list->get_net_list()) {
          if (special_net != nullptr) {
            raw_net_names.push_back(special_net->get_net_name());
          }
        }
      }
      net_rename_map = buildCollisionSafeRenameMap(raw_net_names, left_delimiter, right_delimiter);
    }
  }
};

// public

LVSInterface& LVSInterface::getInst()
{
  if (_lvs_interface_instance == nullptr) {
    _lvs_interface_instance = new LVSInterface();
  }
  return *_lvs_interface_instance;
}

void LVSInterface::destroyInst()
{
  if (_lvs_interface_instance != nullptr) {
    delete _lvs_interface_instance;
    _lvs_interface_instance = nullptr;
  }
}

#if 1  // 外部调用LVS的API

#if 1  // iLVS

void LVSInterface::initLVS(std::map<std::string, std::any> config_map)
{
  Logger::initInst();
  // clang-format off
  LVSLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  LVSLOG.info(Loc::current(), "______________    _________    _____________________________________  ");
  LVSLOG.info(Loc::current(), "___(_)__  /__ |  / /_  ___/    __  ___/__  __/__    |__  __ \\__  __/ ");
  LVSLOG.info(Loc::current(), "__  /__  / __ | / /_____ \\     _____ \\__  /  __  /| |_  /_/ /_  /   ");
  LVSLOG.info(Loc::current(), "_  / _  /____ |/ / ____/ /     ____/ /_  /   _  ___ |  _, _/_  /      ");
  LVSLOG.info(Loc::current(), "/_/  /_____/____/  /____/      /____/ /_/    /_/  |_/_/ |_| /_/       ");
  LVSLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  // clang-format on
  LVSLOG.printLogFilePath();
  //////////////////////////////////////////////////////
  //////////////////////////////////////////////////////
  //////////////////////////////////////////////////////
  Monitor monitor;
  LVSLOG.info(Loc::current(), "Starting...");

  DataManager::initInst();
  try {
    LVSDM.input(config_map);
  } catch (...) {
    DataManager::destroyInst();
    Logger::destroyInst();
    throw;
  }

  LVSLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void LVSInterface::runLVS()
{
  Monitor monitor;
  LVSLOG.info(Loc::current(), "Starting...");

  try {
    ecc::replay::analysisPhase("entity_check_started", "run LVS");
    EntityChecker::initInst();
    LVSEC.check();
    EntityChecker::destroyInst();
    ecc::replay::analysisPhase("entity_check_completed", "run LVS");

    ecc::replay::analysisPhase("routing_check_started", "run LVS");
    RoutingChecker::initInst();
    LVSRC.check();
    RoutingChecker::destroyInst();
    ecc::replay::analysisPhase("routing_check_completed", "run LVS");

    ecc::replay::analysisPhase("pdn_check_started", "run LVS");
    PDNChecker::initInst();
    LVSPC.check();
    PDNChecker::destroyInst();
    ecc::replay::analysisPhase("pdn_check_completed", "run LVS");

    LVSReporter::initInst();
    LVSLR.report();
    LVSReporter::destroyInst();
    ecc::replay::analysisPhase("lvs_report_completed", "run LVS");
  } catch (...) {
    EntityChecker::destroyInst();
    RoutingChecker::destroyInst();
    PDNChecker::destroyInst();
    LVSReporter::destroyInst();
    throw;
  }

  LVSLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void LVSInterface::destroyLVS()
{
  Monitor monitor;
  LVSLOG.info(Loc::current(), "Starting...");

  try {
    LVSDM.output();
  } catch (...) {
    DataManager::destroyInst();
    Logger::destroyInst();
    throw;
  }
  DataManager::destroyInst();

  LVSLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
  LVSLOG.printLogFilePath();
  // clang-format off
  LVSLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  LVSLOG.info(Loc::current(), "______________    _________    _____________________   _____________________  __  ");
  LVSLOG.info(Loc::current(), "___(_)__  /__ |  / /_  ___/    ___  ____/___  _/__  | / /___  _/_  ___/__  / / /  ");
  LVSLOG.info(Loc::current(), "__  /__  / __ | / /_____ \\     __  /_    __  / __   |/ / __  / _____ \\__  /_/ / ");
  LVSLOG.info(Loc::current(), "_  / _  /____ |/ / ____/ /     _  __/   __/ /  _  /|  / __/ /  ____/ /_  __  /    ");
  LVSLOG.info(Loc::current(), "/_/  /_____/____/  /____/      /_/      /___/  /_/ |_/  /___/  /____/ /_/ /_/     ");
  LVSLOG.info(Loc::current(), ">>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>>");
  // clang-format on
  Logger::destroyInst();
}

#endif

#endif

#if 1  // LVS调用外部的API

#if 1  // 顶层数据

#if 1  // 输入

void LVSInterface::input(std::map<std::string, std::any>& config_map)
{
  wrapConfig(config_map);
  wrapDatabase();
}

void LVSInterface::wrapConfig(std::map<std::string, std::any>& config_map)
{
  LVSDM.getConfig().temp_directory_path = LVSUTIL.getConfigValue<std::string>(config_map, "-temp_directory_path", "./lvs_temp_directory");
  LVSDM.getConfig().thread_number = LVSUTIL.getConfigValue<int32_t>(config_map, "-thread_number", 128);
}

void LVSInterface::wrapDatabase()
{
  Monitor wrap_monitor;
  if (dmInst->get_config().get_def_path().empty()) {
    LVSLOG.error(Loc::current(), "Direct iLVS database wrapping requires def_init before init_lvs.");
  }

  idb::IdbDesign* netlist_idb_design = dmInst->get_netlist_idb_design();
  idb::IdbDesign* def_idb_design = dmInst->get_def_idb_design();
  if (netlist_idb_design == nullptr || def_idb_design == nullptr) {
    LVSLOG.error(Loc::current(), "Direct iLVS requires both netlist and DEF IDB design views.");
  }
  if (netlist_idb_design == def_idb_design) {
    LVSLOG.error(Loc::current(), "Direct iLVS requires independent netlist and DEF IDB views; one shared view makes the comparison vacuous.");
  }

  const idb::IdbBusBitChars* bus_bit_chars
      = def_idb_design->get_bus_bit_chars() != nullptr ? def_idb_design->get_bus_bit_chars() : netlist_idb_design->get_bus_bit_chars();
  Monitor netlist_monitor;
  NetlistData netlist_data = wrapNetlistData(netlist_idb_design, bus_bit_chars);
  LVSLOG.info(Loc::current(), "Wrapped netlist IDB view", netlist_monitor.getStatsInfo());
  Monitor def_monitor;
  DefData def_data = wrapDefData(def_idb_design, bus_bit_chars);
  LVSLOG.info(Loc::current(), "Wrapped DEF IDB view", def_monitor.getStatsInfo());
  if (netlist_data.get_design_name().empty() || def_data.get_design_name().empty()) {
    LVSLOG.error(Loc::current(), "Direct iLVS IDB views must both contain a design name.");
  }
  if (netlist_data.get_design_name() != def_data.get_design_name()) {
    LVSLOG.error(Loc::current(), "Direct iLVS IDB design names differ: netlist='", netlist_data.get_design_name(), "' def='", def_data.get_design_name(), "'.");
  }

  Database& database = LVSDM.getDatabase();
  Monitor transfer_monitor;
  database.set_netlist_data(std::move(netlist_data));
  database.set_def_data(std::move(def_data));
  LVSLOG.info(Loc::current(), "Installed iLVS IDB views", transfer_monitor.getStatsInfo());
  LVSLOG.info(Loc::current(), "Wrapped direct iLVS IDB views: netlist_nets=", database.get_netlist_data().get_net_map().size(),
              " def_nets=", database.get_def_data().get_net_map().size(),
              " def_routing_nets=", database.get_def_data().get_physical_graph().get_net_routing_graph_list().size(), ".",
              wrap_monitor.getStatsInfo());
}

NetlistData LVSInterface::wrapNetlistData(idb::IdbDesign* design, const idb::IdbBusBitChars* bus_bit_chars)
{
  DesignNameNormalizer normalizer(design, bus_bit_chars);
  DesignNameNormalizer* prev_normalizer = _active_name_normalizer;
  _active_name_normalizer = &normalizer;
  struct RestoreGuard
  {
    DesignNameNormalizer*& slot;
    DesignNameNormalizer* prev;
    ~RestoreGuard() { slot = prev; }
  } guard{_active_name_normalizer, prev_normalizer};

  NetlistData netlist_data;
  wrapDesignData(design, netlist_data);
  wrapPowerGroundTerminal(design, netlist_data);
  return netlist_data;
}

DefData LVSInterface::wrapDefData(idb::IdbDesign* design, const idb::IdbBusBitChars* bus_bit_chars)
{
  DesignNameNormalizer normalizer(design, bus_bit_chars);
  DesignNameNormalizer* prev_normalizer = _active_name_normalizer;
  _active_name_normalizer = &normalizer;
  struct RestoreGuard
  {
    DesignNameNormalizer*& slot;
    DesignNameNormalizer* prev;
    ~RestoreGuard() { slot = prev; }
  } guard{_active_name_normalizer, prev_normalizer};

  DefData def_data;
  wrapDesignData(design, def_data);
  wrapPowerGroundTerminal(design, def_data);
  wrapDie(design, def_data);
  wrapDefRoutingData(design, def_data);
  return def_data;
}

void LVSInterface::wrapDie(idb::IdbDesign* design, DefData& def_data)
{
  if (design == nullptr || design->get_layout() == nullptr || design->get_layout()->get_die() == nullptr) {
    return;
  }

  idb::IdbDie* idb_die = design->get_layout()->get_die();
  Die& die = def_data.get_die();
  die.set_real_ll(idb_die->get_llx(), idb_die->get_lly());
  die.set_real_ur(idb_die->get_urx(), idb_die->get_ury());
}

void LVSInterface::wrapDesignData(idb::IdbDesign* design, DesignData& design_data)
{
  if (design == nullptr) {
    return;
  }

  design_data.set_design_name(getNormalizedDesignName(design->get_design_name()));
  wrapInstanceList(design, design_data);
  wrapIOPinList(design, design_data);
  wrapNetList(design, design_data);
}

void LVSInterface::wrapInstanceList(idb::IdbDesign* design, DesignData& design_data)
{
  if (design == nullptr) {
    return;
  }

  if (idb::IdbInstanceList* instance_list = design->get_instance_list(); instance_list != nullptr) {
    design_data.get_instance_name_set().reserve(instance_list->get_instance_list().size());
    for (idb::IdbInstance* instance : instance_list->get_instance_list()) {
      if (instance != nullptr) {
        wrapInstance(instance, design_data);
      }
    }
  }
}

void LVSInterface::wrapInstance(idb::IdbInstance* instance, DesignData& design_data)
{
  if (instance != nullptr) {
    design_data.get_instance_name_set().insert(getNormalizedInstanceName(instance->get_name()));
  }
}

void LVSInterface::wrapIOPinList(idb::IdbDesign* design, DesignData& design_data)
{
  if (design == nullptr) {
    return;
  }

  if (idb::IdbPins* io_pin_list = design->get_io_pin_list(); io_pin_list != nullptr) {
    for (idb::IdbPin* pin : io_pin_list->get_pin_list()) {
      std::string terminal_name = wrapDesignTerminal(pin);
      if (terminal_name.empty()) {
        continue;
      }
      design_data.get_io_terminal_name_list().push_back(terminal_name);
      if (pin->get_term() != nullptr) {
        if (pin->get_term()->get_type() == idb::IdbConnectType::kPower) {
          design_data.get_terminal_connect_type_map()[terminal_name] = ConnectType::kPower;
        } else if (pin->get_term()->get_type() == idb::IdbConnectType::kGround) {
          design_data.get_terminal_connect_type_map()[terminal_name] = ConnectType::kGround;
        }
      }
    }
  }
}

std::string LVSInterface::wrapDesignTerminal(idb::IdbPin* pin)
{
  if (pin == nullptr) {
    return "";
  }
  std::string terminal_name = getTerminalName(pin);
  if (terminal_name.empty()) {
    return "";
  }
  return terminal_name;
}

void LVSInterface::wrapNetList(idb::IdbDesign* design, DesignData& design_data)
{
  if (design == nullptr) {
    return;
  }

  if (idb::IdbNetList* net_list = design->get_net_list(); net_list != nullptr) {
    design_data.get_net_map().reserve(net_list->get_net_list().size());
    for (idb::IdbNet* idb_net : net_list->get_net_list()) {
      if (idb_net == nullptr) {
        continue;
      }
      if (getRegularNetConnectType(design, idb_net) != ConnectType::kNone) {
        continue;
      }
      std::string net_name = getNormalizedNetName(idb_net->get_net_name());
      Net net;
      wrapNetPinList(idb_net->get_io_pins(), net);
      wrapNetPinList(idb_net->get_instance_pin_list(), net);
      design_data.get_net_map()[net_name] = std::move(net);
    }
  }
}

void LVSInterface::wrapNetPinList(idb::IdbPins* pin_list, Net& net)
{
  if (pin_list == nullptr) {
    return;
  }

  for (idb::IdbPin* pin : pin_list->get_pin_list()) {
    std::string terminal_name = wrapDesignTerminal(pin);
    if (terminal_name.empty()) {
      continue;
    }
    net.get_terminal_name_list().push_back(terminal_name);
  }
}

ConnectType LVSInterface::getRegularNetConnectType(idb::IdbDesign* design, idb::IdbNet* idb_net)
{
  if (idb_net == nullptr) {
    return ConnectType::kNone;
  }
  if (idb_net->is_power()) {
    return ConnectType::kPower;
  }
  if (idb_net->is_ground()) {
    return ConnectType::kGround;
  }
  if (design != nullptr && design->get_special_net_list() != nullptr) {
    if (idb::IdbSpecialNet* special_net = design->get_special_net_list()->find_net(idb_net->get_net_name()); special_net != nullptr) {
      if (special_net->is_vdd()) {
        return ConnectType::kPower;
      }
      if (special_net->is_vss()) {
        return ConnectType::kGround;
      }
    }
  }
  if (idb_net->get_connect_type() != idb::IdbConnectType::kSignal && idb_net->get_connect_type() != idb::IdbConnectType::kNone) {
    return ConnectType::kNone;
  }

  bool has_power_term = false;
  bool has_ground_term = false;
  bool has_instance_pg_term = false;
  bool has_non_pg_term = false;
  if (idb::IdbPins* instance_pins = idb_net->get_instance_pin_list(); instance_pins != nullptr) {
    for (idb::IdbPin* pin : instance_pins->get_pin_list()) {
      idb::IdbTerm* term = pin == nullptr ? nullptr : pin->get_term();
      if (term == nullptr) {
        has_non_pg_term = true;
      } else if (term->is_power()) {
        has_power_term = true;
        has_instance_pg_term = true;
      } else if (term->is_ground()) {
        has_ground_term = true;
        has_instance_pg_term = true;
      } else {
        has_non_pg_term = true;
      }
    }
  }
  const bool has_special_nets
      = design != nullptr && design->get_special_net_list() != nullptr && !design->get_special_net_list()->get_net_list().empty();
  bool has_untyped_io_term = false;
  if (idb::IdbPins* io_pins = idb_net->get_io_pins(); io_pins != nullptr) {
    for (idb::IdbPin* pin : io_pins->get_pin_list()) {
      idb::IdbTerm* term = pin == nullptr ? nullptr : pin->get_term();
      if (term == nullptr) {
        has_non_pg_term = true;
      } else if (term->is_power()) {
        has_power_term = true;
      } else if (term->is_ground()) {
        has_ground_term = true;
      } else if (!has_special_nets
                 && (term->get_type() == idb::IdbConnectType::kSignal || term->get_type() == idb::IdbConnectType::kNone)) {
        has_untyped_io_term = true;
      } else {
        has_non_pg_term = true;
      }
    }
  }
  if (has_untyped_io_term && !has_instance_pg_term) {
    has_non_pg_term = true;
  }
  if (!has_non_pg_term && has_power_term != has_ground_term) {
    return has_power_term ? ConnectType::kPower : ConnectType::kGround;
  }
  return ConnectType::kNone;
}

bool LVSInterface::isVerilogConstantSupplyNet(idb::IdbNet* idb_net)
{
  if (idb_net == nullptr) {
    return false;
  }
  const std::string net_name = idb_net->get_net_name();
  return (net_name == idb::verilogZeroNet && idb_net->is_ground()) || (net_name == idb::verilogOneNet && idb_net->is_power());
}

void LVSInterface::wrapPowerGroundTerminal(idb::IdbDesign* design, DesignData& design_data)
{
  if (design == nullptr) {
    return;
  }

  size_t power_ground_net_num = 0;
  if (idb::IdbNetList* net_list = design->get_net_list(); net_list != nullptr) {
    for (idb::IdbNet* idb_net : net_list->get_net_list()) {
      if (idb_net != nullptr && !isVerilogConstantSupplyNet(idb_net) && getRegularNetConnectType(design, idb_net) != ConnectType::kNone) {
        power_ground_net_num++;
      }
    }
  }
  if (idb::IdbSpecialNetList* special_net_list = design->get_special_net_list(); special_net_list != nullptr) {
    for (idb::IdbSpecialNet* special_net : special_net_list->get_net_list()) {
      if (special_net != nullptr && (special_net->is_vdd() || special_net->is_vss())) {
        power_ground_net_num++;
      }
    }
  }
  if (power_ground_net_num > 0 && design->get_instance_list() != nullptr) {
    constexpr size_t kTypicalPowerGroundNetNum = 2;
    size_t reserve_net_num = std::min(power_ground_net_num, kTypicalPowerGroundNetNum);
    design_data.get_terminal_connect_type_map().reserve(design->get_instance_list()->get_instance_list().size() * reserve_net_num);
  }
  if (idb::IdbNetList* net_list = design->get_net_list(); net_list != nullptr) {
    for (idb::IdbNet* idb_net : net_list->get_net_list()) {
      if (idb_net == nullptr || isVerilogConstantSupplyNet(idb_net)) {
        continue;
      }
      ConnectType connect_type = getRegularNetConnectType(design, idb_net);
      if (connect_type != ConnectType::kPower && connect_type != ConnectType::kGround) {
        continue;
      }
      std::unordered_set<idb::IdbPin*> regular_pin_set;
      if (idb::IdbPins* io_pin_list = idb_net->get_io_pins(); io_pin_list != nullptr) {
        for (idb::IdbPin* pin : io_pin_list->get_pin_list()) {
          wrapPowerGroundPin(pin, design_data, connect_type, regular_pin_set);
        }
      }
      if (idb::IdbPins* instance_pin_list = idb_net->get_instance_pin_list(); instance_pin_list != nullptr) {
        for (idb::IdbPin* pin : instance_pin_list->get_pin_list()) {
          wrapPowerGroundPin(pin, design_data, connect_type, regular_pin_set);
        }
      }
    }
  }
  if (design->get_special_net_list() == nullptr) {
    return;
  }
  for (idb::IdbSpecialNet* special_net : design->get_special_net_list()->get_net_list()) {
    if (special_net == nullptr || (!special_net->is_vdd() && !special_net->is_vss())) {
      continue;
    }
    ConnectType connect_type = special_net->is_vdd() ? ConnectType::kPower : ConnectType::kGround;
    std::unordered_set<idb::IdbPin*> special_pin_set;
    if (idb::IdbPins* io_pin_list = special_net->get_io_pins(); io_pin_list != nullptr) {
      for (idb::IdbPin* pin : io_pin_list->get_pin_list()) {
        wrapPowerGroundPin(pin, design_data, connect_type, special_pin_set);
      }
    }
    if (idb::IdbPins* instance_pin_list = special_net->get_instance_pin_list(); instance_pin_list != nullptr) {
      for (idb::IdbPin* pin : instance_pin_list->get_pin_list()) {
        wrapPowerGroundPin(pin, design_data, connect_type, special_pin_set);
      }
    }
    if (special_net->has_wildcard_instance_pins() && design->get_instance_list() != nullptr) {
      for (idb::IdbInstance* instance : design->get_instance_list()->get_instance_list()) {
        if (instance == nullptr || instance->get_pin_list() == nullptr) {
          continue;
        }
        for (idb::IdbPin* pin : instance->get_pin_list()->get_pin_list()) {
          if (design->findSpecialNetForInstancePin(pin) == special_net) {
            wrapPowerGroundPin(pin, design_data, connect_type, special_pin_set);
          }
        }
      }
    }
  }
}

void LVSInterface::wrapPowerGroundPin(idb::IdbPin* pin, DesignData& design_data, const ConnectType connect_type, std::unordered_set<idb::IdbPin*>& pin_set)
{
  if (pin == nullptr || !pin_set.insert(pin).second) {
    return;
  }
  std::string terminal_name = getTerminalName(pin);
  if (terminal_name.empty()) {
    return;
  }
  design_data.get_terminal_connect_type_map()[terminal_name] = connect_type;
}

void LVSInterface::wrapDefRoutingData(idb::IdbDesign* design, DefData& def_data)
{
  if (design == nullptr) {
    return;
  }

  PhysicalGraph& physical_graph = def_data.get_physical_graph();
  std::vector<std::string> net_name_list;
  if (idb::IdbNetList* net_list = design->get_net_list(); net_list != nullptr) {
    net_name_list.reserve(net_list->get_net_list().size());
    for (idb::IdbNet* net : net_list->get_net_list()) {
      if (net != nullptr && !(isVerilogConstantSupplyNet(net) && net->get_pin_number() == 0 && net->get_segment_num() == 0)) {
        net_name_list.push_back(getNormalizedNetName(net->get_net_name()));
      }
    }
  }
  if (idb::IdbSpecialNetList* special_net_list = design->get_special_net_list(); special_net_list != nullptr) {
    for (idb::IdbSpecialNet* net : special_net_list->get_net_list()) {
      if (net != nullptr) {
        net_name_list.push_back(getNormalizedNetName(net->get_net_name()));
      }
    }
  }
  net_name_list = LVSUTIL.getSortedUniqueList(std::move(net_name_list));
  physical_graph.reserveNetNum(net_name_list.size());
  for (const std::string& net_name : net_name_list) {
    physical_graph.getOrCreateNetId(net_name);
  }

  wrapNetTerminalData(design, def_data);
  wrapSpecialNetTerminalData(design, def_data);
  for (NetRoutingGraph& routing_graph : physical_graph.get_net_routing_graph_list()) {
    routing_graph.set_terminal_routing_shape_num(static_cast<int32_t>(routing_graph.get_routing_shape_list().size()));
  }
  wrapNetWireData(design, def_data);
  wrapSpecialNetWireData(design, def_data);
  wrapNetViaData(design, def_data);
  wrapSpecialNetViaData(design, def_data);
  wrapObstacleData(design, def_data);
}

void LVSInterface::wrapNetTerminalData(idb::IdbDesign* design, DefData& def_data)
{
  if (design == nullptr) {
    return;
  }

  PhysicalGraph& physical_graph = def_data.get_physical_graph();
  if (idb::IdbNetList* net_list = design->get_net_list(); net_list != nullptr) {
    for (idb::IdbNet* idb_net : net_list->get_net_list()) {
      if (idb_net == nullptr) {
        continue;
      }
      std::string net_name = getNormalizedNetName(idb_net->get_net_name());
      int32_t net_id = physical_graph.getNetId(net_name);
      NetRoutingGraph* routing_graph = physical_graph.getNetRoutingGraph(net_id);
      if (routing_graph == nullptr) {
        continue;
      }
      ConnectType net_connect_type = getRegularNetConnectType(design, idb_net);
      const bool is_constant_supply = isVerilogConstantSupplyNet(idb_net);
      const bool is_power_net = !is_constant_supply && net_connect_type == ConnectType::kPower;
      const bool is_ground_net = !is_constant_supply && net_connect_type == ConnectType::kGround;
      const bool is_pg_net = net_connect_type != ConnectType::kNone;
      if (is_power_net) {
        physical_graph.get_power_net_name_set().insert(net_name);
      } else if (is_ground_net) {
        physical_graph.get_ground_net_name_set().insert(net_name);
      }
      if (!is_pg_net && idb_net->get_pin_number() > 0) {
        if (idb::IdbPin* driving_pin = idb_net->get_driving_pin(); driving_pin != nullptr) {
          routing_graph->set_driver_terminal_name(getTerminalName(driving_pin));
        }
      }
      std::vector<std::pair<std::string, idb::IdbPin*>> pin_list;
      if (idb::IdbPins* io_pins = idb_net->get_io_pins(); io_pins != nullptr) {
        for (idb::IdbPin* pin : io_pins->get_pin_list()) {
          pin_list.emplace_back(getTerminalName(pin), pin);
        }
      }
      if (idb::IdbPins* instance_pins = idb_net->get_instance_pin_list(); instance_pins != nullptr) {
        for (idb::IdbPin* pin : instance_pins->get_pin_list()) {
          pin_list.emplace_back(getTerminalName(pin), pin);
        }
      }
      std::sort(pin_list.begin(), pin_list.end(), [](const auto& first, const auto& second) { return first.first < second.first; });
      for (auto& [terminal_name, pin] : pin_list) {
        wrapRoutingDataPin(net_name, net_id, terminal_name, pin, is_power_net, is_ground_net, def_data);
      }
      if (is_pg_net) {
        continue;
      }
      // Only a dedicated 1-to-1 chip-boundary pad net (exactly 1 portless top-level IO pin and
      // 1 placed CLASS PAD external bondpad pin, with no core/other terminals) may share the
      // pad's physical access shapes.
      std::string portless_io_terminal_name;
      idb::IdbPin* single_io_pin = nullptr;
      std::string single_inst_terminal_name;
      idb::IdbPin* single_inst_pin = nullptr;
      size_t io_pin_count = 0;
      size_t inst_pin_count = 0;
      for (const auto& [terminal_name, pin] : pin_list) {
        if (pin == nullptr || terminal_name.empty()) {
          continue;
        }
        if (pin->is_io_pin()) {
          ++io_pin_count;
          single_io_pin = pin;
          portless_io_terminal_name = terminal_name;
        } else {
          ++inst_pin_count;
          single_inst_pin = pin;
          single_inst_terminal_name = terminal_name;
        }
      }
      if (io_pin_count == 1 && inst_pin_count == 1 && single_io_pin != nullptr && single_io_pin->get_port_box_list().empty()
          && single_io_pin->get_via_list().empty() && isExternalPadSignalPin(single_inst_pin)) {
        auto& terminal_shape_idx_map = routing_graph->get_terminal_shape_idx_map();
        auto shape_iter = terminal_shape_idx_map.find(single_inst_terminal_name);
        if (shape_iter != terminal_shape_idx_map.end() && !shape_iter->second.empty()) {
          terminal_shape_idx_map.try_emplace(portless_io_terminal_name, shape_iter->second);
        }
      }
    }
  }
}

bool LVSInterface::isExternalPadSignalPin(idb::IdbPin* pin)
{
  if (pin == nullptr || pin->is_io_pin()) {
    return false;
  }
  idb::IdbInstance* inst = pin->get_instance();
  idb::IdbCellMaster* master = inst == nullptr ? nullptr : inst->get_cell_master();
  if (inst == nullptr || !inst->has_placed() || master == nullptr || !master->is_pad()) {
    return false;
  }
  idb::IdbTerm* term = pin->get_term();
  if (term != nullptr && term->is_pdn()) {
    return false;
  }

  bool has_bump_port = false;
  bool has_core_port = false;
  bool has_unclassified_port = false;
  if (term != nullptr) {
    for (idb::IdbPort* port : term->get_port_list()) {
      if (port == nullptr) {
        continue;
      }
      if (port->get_port_class() == idb::IdbPortClass::kBump) {
        has_bump_port = true;
      } else if (port->get_port_class() == idb::IdbPortClass::kCore) {
        has_core_port = true;
      } else {
        has_unclassified_port = true;
      }
    }
  }
  if (has_bump_port) {
    return true;
  }
  if (has_core_port && !has_unclassified_port) {
    return false;
  }

  int32_t pin_max_order = -1;
  for (idb::IdbLayerShape* layer_shape : pin->get_port_box_list()) {
    if (layer_shape != nullptr && layer_shape->get_layer() != nullptr && layer_shape->get_layer()->is_routing()
        && !layer_shape->get_rect_list().empty()) {
      pin_max_order = std::max<int32_t>(pin_max_order, layer_shape->get_layer()->get_order());
    }
  }
  if (pin_max_order < 0) {
    return false;
  }

  int32_t cell_max_signal_order = pin_max_order;
  for (idb::IdbTerm* candidate_term : master->get_term_list()) {
    if (candidate_term == nullptr || candidate_term->is_pdn()) {
      continue;
    }
    for (idb::IdbPort* port : candidate_term->get_port_list()) {
      if (port == nullptr) {
        continue;
      }
      for (idb::IdbLayerShape* layer_shape : port->get_layer_shape()) {
        if (layer_shape != nullptr && layer_shape->get_layer() != nullptr && layer_shape->get_layer()->is_routing()
            && !layer_shape->get_rect_list().empty()) {
          cell_max_signal_order = std::max<int32_t>(cell_max_signal_order, layer_shape->get_layer()->get_order());
        }
      }
    }
  }
  if (idb::IdbPins* inst_pins = inst->get_pin_list(); inst_pins != nullptr) {
    for (idb::IdbPin* candidate_pin : inst_pins->get_pin_list()) {
      if (candidate_pin == nullptr || (candidate_pin->get_term() != nullptr && candidate_pin->get_term()->is_pdn())) {
        continue;
      }
      for (idb::IdbLayerShape* layer_shape : candidate_pin->get_port_box_list()) {
        if (layer_shape != nullptr && layer_shape->get_layer() != nullptr && layer_shape->get_layer()->is_routing()
            && !layer_shape->get_rect_list().empty()) {
          cell_max_signal_order = std::max<int32_t>(cell_max_signal_order, layer_shape->get_layer()->get_order());
        }
      }
    }
  }
  return pin_max_order >= cell_max_signal_order;
}

void LVSInterface::wrapNetWireData(idb::IdbDesign* design, DefData& def_data)
{
  if (design == nullptr) {
    return;
  }
  PhysicalGraph& physical_graph = def_data.get_physical_graph();
  if (idb::IdbNetList* net_list = design->get_net_list(); net_list != nullptr) {
    for (idb::IdbNet* idb_net : net_list->get_net_list()) {
      if (idb_net == nullptr) {
        continue;
      }
      NetRoutingGraph* routing_graph = physical_graph.getNetRoutingGraph(getNormalizedNetName(idb_net->get_net_name()));
      if (routing_graph == nullptr) {
        continue;
      }
      if (idb::IdbRegularWireList* wire_list = idb_net->get_wire_list(); wire_list != nullptr) {
        for (idb::IdbRegularWire* wire : wire_list->get_wire_list()) {
          if (wire == nullptr) {
            continue;
          }
          for (idb::IdbRegularWireSegment* segment : wire->get_segment_list()) {
            if (segment == nullptr || segment->get_layer() == nullptr || !segment->get_layer()->is_routing()) {
              continue;
            }
            const auto& point_list = segment->get_point_list();
            if (point_list.size() >= 2) {
              auto* routing_layer = dynamic_cast<idb::IdbLayerRouting*>(segment->get_layer());
              int32_t routing_width = routing_layer == nullptr ? 0 : std::max(routing_layer->get_width(), 0);
              for (size_t idx = 0; idx + 1 < point_list.size(); ++idx) {
                idb::IdbCoordinate<int32_t>* point_1 = point_list[idx];
                idb::IdbCoordinate<int32_t>* point_2 = point_list[idx + 1];
                if (point_1 == nullptr || point_2 == nullptr || segment->is_virtual(point_2)) {
                  continue;
                }
                idb::IdbRect wire_rect;
                if (point_1->get_y() == point_2->get_y()) {
                  idb::IdbCoordinate<int32_t>* point_low = point_1->get_x() <= point_2->get_x() ? point_1 : point_2;
                  idb::IdbCoordinate<int32_t>* point_high = point_low == point_1 ? point_2 : point_1;
                  int32_t ll_x = point_low->get_x() - segment->get_point_ext(point_low).value_or(routing_width / 2);
                  int32_t ll_y = point_1->get_y() - routing_width / 2;
                  int32_t ur_x = point_high->get_x() + segment->get_point_ext(point_high).value_or(routing_width / 2);
                  wire_rect.set_rect(ll_x, ll_y, ur_x, ll_y + routing_width);
                } else if (point_1->get_x() == point_2->get_x()) {
                  idb::IdbCoordinate<int32_t>* point_low = point_1->get_y() <= point_2->get_y() ? point_1 : point_2;
                  idb::IdbCoordinate<int32_t>* point_high = point_low == point_1 ? point_2 : point_1;
                  int32_t ll_x = point_1->get_x() - routing_width / 2;
                  int32_t ll_y = point_low->get_y() - segment->get_point_ext(point_low).value_or(routing_width / 2);
                  int32_t ur_y = point_high->get_y() + segment->get_point_ext(point_high).value_or(routing_width / 2);
                  wire_rect.set_rect(ll_x, ll_y, ll_x + routing_width, ur_y);
                } else {
                  wire_rect = idb::IdbRect(point_1->get_x(), point_1->get_y(), point_2->get_x(), point_2->get_y(),
                                           std::max(routing_width, 1));
                }
                appendRoutingShape(*routing_graph, wrapRoutingDataShape(segment->get_layer(), wire_rect));
              }
            }
            if (segment->is_rect() && segment->get_delta_rect() != nullptr) {
              idb::IdbRect patch_rect(segment->get_delta_rect());
              if (idb::IdbCoordinate<int32_t>* anchor = segment->get_point_end(); anchor != nullptr) {
                patch_rect.moveByStep(anchor->get_x(), anchor->get_y());
              }
              appendRoutingShape(*routing_graph, wrapRoutingDataShape(segment->get_layer(), patch_rect));
            }
          }
        }
      }
    }
  }
}

void LVSInterface::wrapNetViaData(idb::IdbDesign* design, DefData& def_data)
{
  if (design == nullptr) {
    return;
  }
  PhysicalGraph& physical_graph = def_data.get_physical_graph();
  if (idb::IdbNetList* net_list = design->get_net_list(); net_list != nullptr) {
    for (idb::IdbNet* idb_net : net_list->get_net_list()) {
      if (idb_net == nullptr) {
        continue;
      }
      NetRoutingGraph* routing_graph = physical_graph.getNetRoutingGraph(getNormalizedNetName(idb_net->get_net_name()));
      if (routing_graph == nullptr) {
        continue;
      }
      if (idb::IdbRegularWireList* wire_list = idb_net->get_wire_list(); wire_list != nullptr) {
        for (idb::IdbRegularWire* wire : wire_list->get_wire_list()) {
          if (wire == nullptr) {
            continue;
          }
          for (idb::IdbRegularWireSegment* segment : wire->get_segment_list()) {
            if (segment == nullptr || !segment->is_via()) {
              continue;
            }
            for (idb::IdbVia* via : segment->get_via_list()) {
              wrapRoutingDataVia(via, *routing_graph);
            }
          }
        }
      }
    }
  }
}

void LVSInterface::wrapRoutingDataPin(const std::string& net_name, const int32_t net_id, const std::string& terminal_name, idb::IdbPin* pin,
                                      const bool is_power_net, const bool is_ground_net, DefData& def_data)
{
  if (pin == nullptr) {
    return;
  }

  PhysicalGraph& physical_graph = def_data.get_physical_graph();
  NetRoutingGraph* routing_graph = physical_graph.getNetRoutingGraph(net_id);
  if (routing_graph == nullptr) {
    return;
  }
  if (terminal_name.empty()) {
    return;
  }
  if (is_power_net) {
    def_data.get_terminal_connect_type_map()[terminal_name] = ConnectType::kPower;
  } else if (is_ground_net) {
    def_data.get_terminal_connect_type_map()[terminal_name] = ConnectType::kGround;
  }
  // Well/implant terminals have no metal connection to the routing graph.
  // Keep their logical supply assignment, and report the missing extraction
  // coverage separately. Empty, unknown, cut-only, and mixed metal pins still
  // participate in PDN checks so malformed or disconnected power pins fail.
  bool substrate_only = !pin->get_port_box_list().empty() && pin->get_via_list().empty();
  for (idb::IdbLayerShape* shape : pin->get_port_box_list()) {
    auto* layer = shape == nullptr ? nullptr : shape->get_layer();
    if (layer == nullptr || shape->get_rect_list().empty()
        || (layer->get_type() != idb::IdbLayerType::kLayerMasterslice && layer->get_type() != idb::IdbLayerType::kLayerImplant)) {
      substrate_only = false;
      break;
    }
  }
  if ((is_power_net || is_ground_net) && substrate_only) {
    physical_graph.get_non_routing_supply_pin_net_map()[terminal_name] = net_name;
    return;
  }
  if (!pin->is_io_pin()) {
    if (is_power_net) {
      physical_graph.get_power_instance_pin_net_map()[terminal_name] = net_name;
    } else if (is_ground_net) {
      physical_graph.get_ground_instance_pin_net_map()[terminal_name] = net_name;
    }
    if ((is_power_net || is_ground_net) && pin->get_instance() != nullptr) {
      auto* master = pin->get_instance()->get_cell_master();
      if (master != nullptr
          && (master->is_io_cell() || (master->is_endcap() && master->get_site() != nullptr && master->get_site()->is_pad_site()))) {
        physical_graph.get_io_supply_terminal_set().insert(terminal_name);
      }
    }
  }

  if (routing_graph->get_terminal_shape_idx_map().find(terminal_name) != routing_graph->get_terminal_shape_idx_map().end()) {
    return;
  }
  std::vector<int32_t> terminal_shape_idx_list;
  for (idb::IdbLayerShape* layer_shape : pin->get_port_box_list()) {
    if (layer_shape == nullptr || layer_shape->get_layer() == nullptr || !layer_shape->get_layer()->is_routing()) {
      continue;
    }
    for (idb::IdbRect* rect : layer_shape->get_rect_list()) {
      if (rect == nullptr) {
        continue;
      }
      terminal_shape_idx_list.push_back(appendRoutingShape(*routing_graph, wrapRoutingDataShape(layer_shape->get_layer(), *rect)));
    }
  }
  for (idb::IdbVia* via : pin->get_via_list()) {
    wrapRoutingDataVia(via, *routing_graph, &terminal_shape_idx_list);
  }
  if (!terminal_shape_idx_list.empty()) {
    routing_graph->get_terminal_shape_idx_map()[terminal_name] = std::move(terminal_shape_idx_list);
  }
}

RoutingShape LVSInterface::wrapRoutingDataShape(idb::IdbLayer* layer, const idb::IdbRect& rect)
{
  RoutingShape routing_shape;
  routing_shape.set_shape(wrapShape(layer->get_id(), rect));
  routing_shape.set_layer_order(layer->get_order());
  return routing_shape;
}

int32_t LVSInterface::appendRoutingShape(NetRoutingGraph& net_routing_graph, RoutingShape routing_shape)
{
  net_routing_graph.get_routing_shape_list().push_back(std::move(routing_shape));
  return static_cast<int32_t>(net_routing_graph.get_routing_shape_list().size()) - 1;
}

void LVSInterface::wrapRoutingDataVia(idb::IdbVia* via, NetRoutingGraph& net_routing_graph, std::vector<int32_t>* shape_idx_sink)
{
  if (via == nullptr) {
    return;
  }

  idb::IdbLayerShape bottom_shape = via->get_bottom_layer_shape();
  idb::IdbLayerShape top_shape = via->get_top_layer_shape();
  if (bottom_shape.get_layer() == nullptr || top_shape.get_layer() == nullptr || !bottom_shape.get_layer()->is_routing()
      || !top_shape.get_layer()->is_routing()) {
    return;
  }

  std::vector<idb::IdbRect*> bottom_rects;
  for (idb::IdbRect* rect : bottom_shape.get_rect_list()) {
    if (rect != nullptr) {
      bottom_rects.push_back(rect);
    }
  }
  std::vector<idb::IdbRect*> top_rects;
  for (idb::IdbRect* rect : top_shape.get_rect_list()) {
    if (rect != nullptr) {
      top_rects.push_back(rect);
    }
  }
  if (bottom_rects.empty() || top_rects.empty()) {
    return;
  }

  std::vector<int32_t> bottom_shape_idx_list;
  bottom_shape_idx_list.reserve(bottom_rects.size());
  for (idb::IdbRect* rect : bottom_rects) {
    bottom_shape_idx_list.push_back(appendRoutingShape(net_routing_graph, wrapRoutingDataShape(bottom_shape.get_layer(), *rect)));
  }
  std::vector<int32_t> top_shape_idx_list;
  top_shape_idx_list.reserve(top_rects.size());
  for (idb::IdbRect* rect : top_rects) {
    top_shape_idx_list.push_back(appendRoutingShape(net_routing_graph, wrapRoutingDataShape(top_shape.get_layer(), *rect)));
  }
  if (shape_idx_sink != nullptr) {
    shape_idx_sink->insert(shape_idx_sink->end(), bottom_shape_idx_list.begin(), bottom_shape_idx_list.end());
    shape_idx_sink->insert(shape_idx_sink->end(), top_shape_idx_list.begin(), top_shape_idx_list.end());
  }

  int32_t primary_bottom_idx = bottom_shape_idx_list.front();
  int32_t primary_top_idx = top_shape_idx_list.front();
  net_routing_graph.get_via_shape_idx_pair_list().emplace_back(primary_bottom_idx, primary_top_idx);
  for (size_t idx = 1; idx < bottom_shape_idx_list.size(); ++idx) {
    net_routing_graph.get_via_shape_idx_pair_list().emplace_back(bottom_shape_idx_list[idx], primary_top_idx);
  }
  for (size_t idx = 1; idx < top_shape_idx_list.size(); ++idx) {
    net_routing_graph.get_via_shape_idx_pair_list().emplace_back(primary_bottom_idx, top_shape_idx_list[idx]);
  }
}

void LVSInterface::wrapSpecialNetTerminalData(idb::IdbDesign* design, DefData& def_data)
{
  if (design == nullptr) {
    return;
  }

  PhysicalGraph& physical_graph = def_data.get_physical_graph();
  if (idb::IdbSpecialNetList* special_net_list = design->get_special_net_list(); special_net_list != nullptr) {
    if (design->get_instance_list() != nullptr) {
      size_t instance_num = design->get_instance_list()->get_instance_list().size();
      physical_graph.get_power_instance_pin_net_map().reserve(instance_num);
      physical_graph.get_ground_instance_pin_net_map().reserve(instance_num);
    }
    for (idb::IdbSpecialNet* special_net : special_net_list->get_net_list()) {
      if (special_net == nullptr) {
        continue;
      }
      std::string net_name = getNormalizedNetName(special_net->get_net_name());
      int32_t net_id = physical_graph.getNetId(net_name);
      bool is_power_net = special_net->is_vdd();
      bool is_ground_net = special_net->is_vss();
      if (is_power_net) {
        physical_graph.get_power_net_name_set().insert(net_name);
      } else if (is_ground_net) {
        physical_graph.get_ground_net_name_set().insert(net_name);
      }

      std::unordered_set<idb::IdbPin*> special_pin_set;
      std::vector<std::pair<std::string, idb::IdbPin*>> pin_list;
      if (idb::IdbPins* io_pin_list = special_net->get_io_pins(); io_pin_list != nullptr) {
        for (idb::IdbPin* pin : io_pin_list->get_pin_list()) {
          if (pin != nullptr && special_pin_set.insert(pin).second) {
            pin_list.emplace_back(getTerminalName(pin), pin);
          }
        }
      }
      if (idb::IdbPins* instance_pin_list = special_net->get_instance_pin_list(); instance_pin_list != nullptr) {
        for (idb::IdbPin* pin : instance_pin_list->get_pin_list()) {
          if (pin != nullptr && special_pin_set.insert(pin).second) {
            pin_list.emplace_back(getTerminalName(pin), pin);
          }
        }
      }
      if (special_net->has_wildcard_instance_pins() && design->get_instance_list() != nullptr) {
        for (idb::IdbInstance* instance : design->get_instance_list()->get_instance_list()) {
          if (instance == nullptr || instance->get_pin_list() == nullptr) {
            continue;
          }
          for (idb::IdbPin* pin : instance->get_pin_list()->get_pin_list()) {
            if (pin == nullptr || design->findSpecialNetForInstancePin(pin) != special_net || !special_pin_set.insert(pin).second) {
              continue;
            }
            pin_list.emplace_back(getTerminalName(pin), pin);
          }
        }
      }
      std::sort(pin_list.begin(), pin_list.end(), [](const auto& first, const auto& second) { return first.first < second.first; });
      for (auto& [terminal_name, pin] : pin_list) {
        wrapRoutingDataPin(net_name, net_id, terminal_name, pin, is_power_net, is_ground_net, def_data);
      }
    }
  }
}

void LVSInterface::wrapSpecialNetWireData(idb::IdbDesign* design, DefData& def_data)
{
  if (design == nullptr) {
    return;
  }
  PhysicalGraph& physical_graph = def_data.get_physical_graph();
  if (idb::IdbSpecialNetList* special_net_list = design->get_special_net_list(); special_net_list != nullptr) {
    for (idb::IdbSpecialNet* special_net : special_net_list->get_net_list()) {
      if (special_net == nullptr) {
        continue;
      }
      NetRoutingGraph* routing_graph = physical_graph.getNetRoutingGraph(getNormalizedNetName(special_net->get_net_name()));
      if (routing_graph == nullptr) {
        continue;
      }
      if (idb::IdbSpecialWireList* wire_list = special_net->get_wire_list(); wire_list != nullptr) {
        for (idb::IdbSpecialWire* wire : wire_list->get_wire_list()) {
          if (wire == nullptr) {
            continue;
          }
          for (idb::IdbSpecialWireSegment* segment : wire->get_segment_list()) {
            if (segment == nullptr || segment->get_layer() == nullptr || !segment->get_layer()->is_routing()) {
              continue;
            }
            const auto& point_list = segment->get_point_list();
            if (point_list.size() >= 2) {
              auto* routing_layer = dynamic_cast<idb::IdbLayerRouting*>(segment->get_layer());
              int32_t routing_width = segment->get_route_width() > 0
                                          ? segment->get_route_width()
                                          : (routing_layer == nullptr ? 0 : std::max(routing_layer->get_width(), 0));
              for (size_t idx = 0; idx + 1 < point_list.size(); ++idx) {
                idb::IdbCoordinate<int32_t>* point_1 = point_list[idx];
                idb::IdbCoordinate<int32_t>* point_2 = point_list[idx + 1];
                if (point_1 == nullptr || point_2 == nullptr) {
                  continue;
                }
                int32_t default_ext_1 = idx > 0 ? routing_width / 2 : 0;
                int32_t default_ext_2 = (idx + 2 < point_list.size()) ? routing_width / 2 : 0;
                idb::IdbRect wire_rect;
                if (point_1->get_y() == point_2->get_y()) {
                  bool first_is_low = point_1->get_x() <= point_2->get_x();
                  idb::IdbCoordinate<int32_t>* point_low = first_is_low ? point_1 : point_2;
                  idb::IdbCoordinate<int32_t>* point_high = first_is_low ? point_2 : point_1;
                  int32_t ext_low = segment->get_point_ext(point_low).value_or(first_is_low ? default_ext_1 : default_ext_2);
                  int32_t ext_high = segment->get_point_ext(point_high).value_or(first_is_low ? default_ext_2 : default_ext_1);
                  int32_t ll_x = point_low->get_x() - ext_low;
                  int32_t ll_y = point_1->get_y() - routing_width / 2;
                  int32_t ur_x = point_high->get_x() + ext_high;
                  wire_rect.set_rect(ll_x, ll_y, ur_x, ll_y + routing_width);
                } else if (point_1->get_x() == point_2->get_x()) {
                  bool first_is_low = point_1->get_y() <= point_2->get_y();
                  idb::IdbCoordinate<int32_t>* point_low = first_is_low ? point_1 : point_2;
                  idb::IdbCoordinate<int32_t>* point_high = first_is_low ? point_2 : point_1;
                  int32_t ext_low = segment->get_point_ext(point_low).value_or(first_is_low ? default_ext_1 : default_ext_2);
                  int32_t ext_high = segment->get_point_ext(point_high).value_or(first_is_low ? default_ext_2 : default_ext_1);
                  int32_t ll_x = point_1->get_x() - routing_width / 2;
                  int32_t ll_y = point_low->get_y() - ext_low;
                  int32_t ur_y = point_high->get_y() + ext_high;
                  wire_rect.set_rect(ll_x, ll_y, ll_x + routing_width, ur_y);
                } else {
                  wire_rect = idb::IdbRect(point_1->get_x(), point_1->get_y(), point_2->get_x(), point_2->get_y(),
                                           std::max(routing_width, 1));
                }
                appendRoutingShape(*routing_graph, wrapRoutingDataShape(segment->get_layer(), wire_rect));
              }
            }
            if (segment->is_rect() && segment->get_delta_rect() != nullptr) {
              appendRoutingShape(*routing_graph, wrapRoutingDataShape(segment->get_layer(), *segment->get_delta_rect()));
            }
          }
        }
      }
    }
  }
}

void LVSInterface::wrapSpecialNetViaData(idb::IdbDesign* design, DefData& def_data)
{
  if (design == nullptr) {
    return;
  }
  PhysicalGraph& physical_graph = def_data.get_physical_graph();
  if (idb::IdbSpecialNetList* special_net_list = design->get_special_net_list(); special_net_list != nullptr) {
    for (idb::IdbSpecialNet* special_net : special_net_list->get_net_list()) {
      if (special_net == nullptr) {
        continue;
      }
      NetRoutingGraph* routing_graph = physical_graph.getNetRoutingGraph(getNormalizedNetName(special_net->get_net_name()));
      if (routing_graph == nullptr) {
        continue;
      }
      if (idb::IdbSpecialWireList* wire_list = special_net->get_wire_list(); wire_list != nullptr) {
        for (idb::IdbSpecialWire* wire : wire_list->get_wire_list()) {
          if (wire == nullptr) {
            continue;
          }
          for (idb::IdbSpecialWireSegment* segment : wire->get_segment_list()) {
            if (segment != nullptr && segment->is_via()) {
              wrapRoutingDataVia(segment->get_via(), *routing_graph);
            }
          }
        }
      }
    }
  }
}

void LVSInterface::wrapObstacleData(idb::IdbDesign* design, DefData& def_data)
{
  if (design == nullptr || design->get_instance_list() == nullptr) {
    return;
  }

  struct Box2D
  {
    int32_t ll_x, ll_y, ur_x, ur_y;
  };
  struct MasterObsRect
  {
    int32_t layer_idx;
    Box2D box;
  };
  auto to_box = [](const idb::IdbRect& r) -> Box2D {
    return {std::min(r.get_low_x(), r.get_high_x()), std::min(r.get_low_y(), r.get_high_y()), std::max(r.get_low_x(), r.get_high_x()),
            std::max(r.get_low_y(), r.get_high_y())};
  };
  auto subtract_boxes = [](const Box2D& initial, const std::vector<Box2D>& cutouts) {
    std::vector<Box2D> pieces;
    if (initial.ll_x < initial.ur_x && initial.ll_y < initial.ur_y) {
      pieces.push_back(initial);
    }
    std::vector<Box2D> next_pieces;
    for (const Box2D& cut : cutouts) {
      if (pieces.empty() || cut.ll_x >= cut.ur_x || cut.ll_y >= cut.ur_y) {
        continue;
      }
      next_pieces.clear();
      for (const Box2D& p : pieces) {
        int32_t ix0 = std::max(p.ll_x, cut.ll_x), iy0 = std::max(p.ll_y, cut.ll_y);
        int32_t ix1 = std::min(p.ur_x, cut.ur_x), iy1 = std::min(p.ur_y, cut.ur_y);
        if (ix0 >= ix1 || iy0 >= iy1) {
          next_pieces.push_back(p);
          continue;
        }
        if (p.ll_x < ix0) {
          next_pieces.push_back({p.ll_x, p.ll_y, ix0, p.ur_y});
        }
        if (ix1 < p.ur_x) {
          next_pieces.push_back({ix1, p.ll_y, p.ur_x, p.ur_y});
        }
        if (p.ll_y < iy0) {
          next_pieces.push_back({ix0, p.ll_y, ix1, iy0});
        }
        if (iy1 < p.ur_y) {
          next_pieces.push_back({ix0, iy1, ix1, p.ur_y});
        }
      }
      pieces.swap(next_pieces);
    }
    return pieces;
  };
  auto build_master_obs = [&](idb::IdbCellMaster* master) {
    std::unordered_map<int32_t, std::vector<Box2D>> pin_boxes_by_layer;
    for (idb::IdbTerm* term : master->get_term_list()) {
      for (idb::IdbPort* port : (term == nullptr ? std::vector<idb::IdbPort*>{} : term->get_port_list())) {
        for (idb::IdbLayerShape* shape : (port == nullptr ? std::vector<idb::IdbLayerShape*>{} : port->get_layer_shape())) {
          if (shape == nullptr || shape->get_layer() == nullptr || !shape->get_layer()->is_routing()) {
            continue;
          }
          auto& boxes = pin_boxes_by_layer[shape->get_layer()->get_id()];
          for (idb::IdbRect* rect : shape->get_rect_list()) {
            if (rect != nullptr) {
              boxes.push_back(to_box(*rect));
            }
          }
        }
      }
    }
    std::vector<MasterObsRect> result;
    const std::vector<Box2D> empty_cuts;
    for (idb::IdbObs* obs : master->get_obs_list()) {
      if (obs == nullptr) {
        continue;
      }
      for (idb::IdbObsLayer* obs_layer : obs->get_obs_layer_list()) {
        idb::IdbLayerShape* shape = obs_layer == nullptr ? nullptr : obs_layer->get_shape();
        if (shape == nullptr || shape->get_layer() == nullptr || !shape->get_layer()->is_routing()) {
          continue;
        }
        int32_t layer_idx = shape->get_layer()->get_id();
        auto pin_iter = pin_boxes_by_layer.find(layer_idx);
        const auto& cutouts = pin_iter == pin_boxes_by_layer.end() ? empty_cuts : pin_iter->second;
        for (idb::IdbRect* rect : shape->get_rect_list()) {
          if (rect != nullptr) {
            for (const Box2D& piece : subtract_boxes(to_box(*rect), cutouts)) {
              result.push_back({layer_idx, piece});
            }
          }
        }
      }
    }
    return result;
  };

  PhysicalGraph& physical_graph = def_data.get_physical_graph();
  std::unordered_map<idb::IdbCellMaster*, std::vector<MasterObsRect>> master_obs_cache;
  for (idb::IdbInstance* instance : design->get_instance_list()->get_instance_list()) {
    if (instance == nullptr || !instance->has_placed() || instance->is_unplaced()) {
      continue;
    }
    idb::IdbCellMaster* master = instance->get_cell_master();
    idb::IdbCoordinate<int32_t>* coord = instance->get_coordinate();
    if (master == nullptr || coord == nullptr || master->get_obs_list().empty()) {
      continue;
    }
    auto [cache_iter, inserted] = master_obs_cache.try_emplace(master);
    if (inserted) {
      cache_iter->second = build_master_obs(master);
    }
    if (cache_iter->second.empty()) {
      continue;
    }
    int32_t obs_instance_id = physical_graph.getOrCreateObsInstanceId(getNormalizedInstanceName(instance->get_name()));
    idb::IdbOrientTransform db_transform(instance->get_orient(), coord, master->get_width(), master->get_height());
    for (const MasterObsRect& master_obs : cache_iter->second) {
      idb::IdbRect transformed(master_obs.box.ll_x, master_obs.box.ll_y, master_obs.box.ur_x, master_obs.box.ur_y);
      transformed.moveByStep(coord->get_x(), coord->get_y());
      db_transform.transformRect(&transformed);
      physical_graph.addObstacleShape(wrapShape(master_obs.layer_idx, transformed), obs_instance_id);
    }
  }
}

Shape LVSInterface::wrapShape(const int32_t layer_idx, idb::IdbRect idb_rect)
{
  Shape shape;
  shape.set_layer_idx(layer_idx);
  shape.set_ll_x(std::min(idb_rect.get_low_x(), idb_rect.get_high_x()));
  shape.set_ll_y(std::min(idb_rect.get_low_y(), idb_rect.get_high_y()));
  shape.set_ur_x(std::max(idb_rect.get_low_x(), idb_rect.get_high_x()));
  shape.set_ur_y(std::max(idb_rect.get_low_y(), idb_rect.get_high_y()));
  return shape;
}

idb::IdbRect LVSInterface::getPhysicalSegmentRect(idb::IdbRegularWireSegment* idb_segment)
{
  // DEF path RECT coordinates are offsets from the preceding path point, resolved by get_segment_rect().
  return idb_segment->get_segment_rect();
}

std::string LVSInterface::getTerminalName(idb::IdbPin* pin)
{
  if (pin == nullptr) {
    return "";
  }
  if (pin->is_io_pin()) {
    return LVSUTIL.getIOName(getNormalizedIOPinName(pin->get_pin_name()));
  }
  if (idb::IdbInstance* instance = pin->get_instance(); instance != nullptr) {
    return LVSUTIL.getInstancePinName(getNormalizedInstanceName(instance->get_name()), pin->get_pin_name());
  }
  return LVSUTIL.getIOName(getNormalizedIOPinName(pin->get_pin_name()));
}

#endif

#if 1  // 输出

void LVSInterface::output()
{
}

#endif

#endif

#endif

// private

LVSInterface* LVSInterface::_lvs_interface_instance = nullptr;

std::string LVSInterface::getNormalizedDesignName(const std::string& design_name) const
{
  if (_active_name_normalizer == nullptr
      || !hasEscapedBusDelimiter(design_name, _active_name_normalizer->left_delimiter, _active_name_normalizer->right_delimiter)) {
    return design_name;
  }
  return unescapeBusDelimiters(design_name, _active_name_normalizer->left_delimiter, _active_name_normalizer->right_delimiter);
}

std::string LVSInterface::getNormalizedInstanceName(const std::string& instance_name) const
{
  if (_active_name_normalizer == nullptr) {
    return instance_name;
  }
  auto iter = _active_name_normalizer->instance_rename_map.find(instance_name);
  return iter != _active_name_normalizer->instance_rename_map.end() ? iter->second : instance_name;
}

std::string LVSInterface::getNormalizedIOPinName(const std::string& io_pin_name) const
{
  if (_active_name_normalizer == nullptr) {
    return io_pin_name;
  }
  auto iter = _active_name_normalizer->io_pin_rename_map.find(io_pin_name);
  return iter != _active_name_normalizer->io_pin_rename_map.end() ? iter->second : io_pin_name;
}

std::string LVSInterface::getNormalizedNetName(const std::string& net_name) const
{
  if (_active_name_normalizer == nullptr) {
    return net_name;
  }
  auto iter = _active_name_normalizer->net_rename_map.find(net_name);
  return iter != _active_name_normalizer->net_rename_map.end() ? iter->second : net_name;
}

}  // namespace ilvs
