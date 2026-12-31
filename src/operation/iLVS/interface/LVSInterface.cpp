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
#include "IdbInstance.h"
#include "IdbNet.h"
#include "IdbPins.h"
#include "IdbSite.h"
#include "IdbSpecialNet.h"
#include "LVSHeader.hpp"
#include "LVSReporter.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "PDNChecker.hpp"
#include "ReplayCapture.h"
#include "RoutingChecker.hpp"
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

std::unordered_map<std::string, std::string> buildCollisionSafeRenameMap(const std::vector<std::string>& raw_names, char left_delim, char right_delim)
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

Config wrapConfig(std::map<std::string, std::any>& config_map)
{
  Config config;
  config.temp_directory_path = LVSUTIL.getConfigValue<std::string>(config_map, "-temp_directory_path", "./lvs_temp_directory");
  config.thread_number = LVSUTIL.getConfigValue<int32_t>(config_map, "-thread_number", 128);
  return config;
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
    const idb::IdbBusBitChars* effective_bus_chars = bus_bit_chars != nullptr ? bus_bit_chars : (design != nullptr ? design->get_bus_bit_chars() : nullptr);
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

// The database's legacy is_pdn() recognizes only conventional rail names.
bool LVSInterface::isSupplyTerm(idb::IdbTerm* term)
{
  return term && (term->is_power() || term->is_ground() || term->is_pdn());
}

idb::IdbSpecialNet* LVSInterface::WrapConnectivityCache::getSpecialNet(idb::IdbPin* pin) const
{
  if (pin->get_special_net() || !pin->get_term()) {
    return pin->get_special_net();
  }
  const std::string& term_name = pin->get_term()->get_name();
  for (auto* net : wildcard_special_net_list) {
    if (net->matches_wildcard_instance_pin(term_name)) {
      return net;
    }
  }
  return nullptr;
}

bool LVSInterface::WrapConnectivityCache::isPhysicalOnlyInstance(idb::IdbInstance* instance) const
{
  auto* master = instance == nullptr ? nullptr : instance->get_cell_master();
  if (!master) {
    return false;
  }
  auto [it, inserted] = physical_only_masters.try_emplace(master, false);
  if (inserted) {
    if (master->is_cover() || (master->is_pad() && master->get_term_list().empty())) {
      it->second = true;
    } else if (master->is_core_filler() || master->is_endcap() || master->is_pad_filler() || master->is_core()
               || (master->get_site() && master->get_site()->get_site_class() == idb::IdbSiteClass::kCorner)) {
      const auto terms = master->get_term_list();
      it->second = std::all_of(terms.begin(), terms.end(), isSupplyTerm);
    }
  }
  if (!it->second) {
    return false;
  }
  const bool cover = master->is_cover();
  for (auto* pin : instance->get_existing_pin_list()->get_pin_list()) {
    auto* net = pin ? pin->get_net() : nullptr;
    // A cover may expose an unused landing pin. A bound signal makes it active.
    if (cover && pin && !isSupplyTerm(pin->get_term()) && (net || getSpecialNet(pin))) {
      return false;
    }
    if (net == nullptr || net->is_pdn()) {
      continue;
    }
    auto binding = regular_net_connect_types.find(net);
    if (net->get_connect_type() != idb::IdbConnectType::kNone || binding == regular_net_connect_types.end() || binding->second == ConnectType::kNone) {
      return false;
    }
  }
  return true;
}

namespace {

bool isPassivePadTerm(idb::IdbPin* pin)
{
  if (pin == nullptr || pin->is_io_pin()) {
    return false;
  }
  auto* term = pin->get_term();
  auto* instance = pin->get_instance();
  auto* master = instance == nullptr ? nullptr : instance->get_cell_master();
  if (master == nullptr || (!master->is_pad() && !master->is_cover()) || master->is_pad_filler() || term == nullptr) {
    return false;
  }
  if (term->get_type() != idb::IdbConnectType::kSignal && term->get_type() != idb::IdbConnectType::kNone) {
    return false;
  }
  const auto is_passive_dir = [](idb::IdbConnectDirection dir) {
    return dir == idb::IdbConnectDirection::kInOut || dir == idb::IdbConnectDirection::kFeedThru || dir == idb::IdbConnectDirection::kNone;
  };
  if (!is_passive_dir(term->get_direction())) {
    return false;
  }
  bool has_bump_port = false;
  bool has_core_port = false;
  bool has_non_core_port = false;
  for (idb::IdbPort* port : term->get_port_list()) {
    if (port == nullptr) {
      continue;
    }
    if (port->get_port_class() == idb::IdbPortClass::kBump) {
      has_bump_port = true;
      has_non_core_port = true;
    } else if (port->get_port_class() == idb::IdbPortClass::kCore) {
      has_core_port = true;
    } else {
      has_non_core_port = true;
    }
  }
  if (has_core_port && !has_non_core_port) {
    return false;
  }
  if (has_bump_port || master->is_cover()) {
    return true;
  }
  for (idb::IdbTerm* candidate : master->get_term_list()) {
    if (candidate == nullptr || candidate->is_pdn()) {
      continue;
    }
    if (!is_passive_dir(candidate->get_direction())) {
      return false;
    }
  }
  return true;
}

ConnectType classifyRegularNet(idb::IdbNet* idb_net, const std::unordered_map<std::string_view, idb::IdbSpecialNet*>& special_nets_by_name)
{
  if (idb_net->is_power()) {
    return ConnectType::kPower;
  }
  if (idb_net->is_ground()) {
    return ConnectType::kGround;
  }
  // An omitted USE still permits a physical rail or pure PG terminals to identify the supply.
  if (idb_net->has_explicit_non_pg_special_use()) {
    return ConnectType::kNone;
  }
  if (!special_nets_by_name.empty()) {
    auto iter = special_nets_by_name.find(idb_net->get_net_name());
    if (iter != special_nets_by_name.end()) {
      if (iter->second->is_vdd()) {
        return ConnectType::kPower;
      }
      if (iter->second->is_vss()) {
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
  bool has_untyped_pad_term = false;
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
      } else if (isPassivePadTerm(pin)) {
        has_untyped_pad_term = true;
      } else {
        has_non_pg_term = true;
      }
    }
  }
  // Verilog supply ports can lack a PG type. A DEF SPECIALNETS entry
  // without USE needs consistent PG terminals when no physical rail matched.
  const bool allow_untyped_io = !idb_net->has_special_def_section();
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
      } else if (allow_untyped_io && (term->get_type() == idb::IdbConnectType::kSignal || term->get_type() == idb::IdbConnectType::kNone)) {
        has_untyped_io_term = true;
      } else {
        has_non_pg_term = true;
      }
    }
  }
  if ((has_untyped_pad_term && !has_instance_pg_term && !has_power_term && !has_ground_term) || (has_untyped_io_term && !has_instance_pg_term)) {
    has_non_pg_term = true;
  }
  if (!has_non_pg_term && has_power_term != has_ground_term) {
    return has_power_term ? ConnectType::kPower : ConnectType::kGround;
  }
  return ConnectType::kNone;
}

}  // namespace

LVSInterface::WrapConnectivityCache::WrapConnectivityCache(idb::IdbDesign* design, const DesignNameNormalizer& normalizer) : names(normalizer)
{
  if (design == nullptr) {
    return;
  }

  std::unordered_map<std::string_view, idb::IdbSpecialNet*> special_nets_by_name;
  if (auto* special_net_list = design->get_special_net_list(); special_net_list != nullptr) {
    special_nets_by_name.reserve(special_net_list->get_net_list().size());
    for (idb::IdbSpecialNet* net : special_net_list->get_net_list()) {
      if (net == nullptr) {
        continue;
      }
      special_nets_by_name.try_emplace(net->get_net_name(), net);
      if (net->has_wildcard_instance_pins()) {
        wildcard_pins_by_special_net.try_emplace(net);
        wildcard_special_net_list.push_back(net);
      }
    }
  }
  if (auto* net_list = design->get_net_list(); net_list != nullptr) {
    regular_net_connect_types.reserve(net_list->get_net_list().size());
    for (idb::IdbNet* net : net_list->get_net_list()) {
      if (net != nullptr) {
        regular_net_connect_types.emplace(net, classifyRegularNet(net, special_nets_by_name));
      }
    }
  }
  if (!wildcard_pins_by_special_net.empty() && design->get_instance_list() != nullptr) {
    for (idb::IdbInstance* instance : design->get_instance_list()->get_instance_list()) {
      if (instance == nullptr || instance->get_pin_list() == nullptr) {
        continue;
      }
      for (idb::IdbPin* pin : instance->get_pin_list()->get_pin_list()) {
        if (pin == nullptr || pin->is_io_pin() || pin->get_term() == nullptr) {
          continue;
        }
        if (idb::IdbSpecialNet* special_net = getSpecialNet(pin)) {
          if (auto iter = wildcard_pins_by_special_net.find(special_net); iter != wildcard_pins_by_special_net.end()) {
            iter->second.push_back(pin);
          }
        }
      }
    }
  }
}

// public

LVSInterface& LVSInterface::getInst()
{
  static LVSInterface instance;
  return instance;
}

void LVSInterface::destroyInst()
{
  // The stateless interface has no per-design resources to release.
}

void LVSInterface::initLVS(std::map<std::string, std::any> config_map)
{
  destroyLVS();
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

  try {
    DataManager::initInst();
    Config config = wrapConfig(config_map);
    LVSDM.build(std::move(config), wrapDatabase());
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
  if (!Logger::hasInst()) {
    DataManager::destroyInst();
    return;
  }
  Monitor monitor;
  LVSLOG.info(Loc::current(), "Starting...");

  try {
    if (DataManager::hasInst()) {
      LVSDM.destroyLVS();
    }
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

Database LVSInterface::wrapDatabase()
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

  Database database;
  Monitor transfer_monitor;
  database.set_netlist_data(std::move(netlist_data));
  database.set_def_data(std::move(def_data));
  LVSLOG.info(Loc::current(), "Installed iLVS IDB views", transfer_monitor.getStatsInfo());
  LVSLOG.info(Loc::current(), "Wrapped direct iLVS IDB views: netlist_nets=", database.get_netlist_data().get_net_map().size(),
              " def_nets=", database.get_def_data().get_net_map().size(),
              " def_routing_nets=", database.get_def_data().get_physical_graph().get_net_routing_graph_list().size(), ".", wrap_monitor.getStatsInfo());
  return database;
}

NetlistData LVSInterface::wrapNetlistData(idb::IdbDesign* design, const idb::IdbBusBitChars* bus_bit_chars)
{
  const DesignNameNormalizer normalizer(design, bus_bit_chars);
  const WrapConnectivityCache cache(design, normalizer);
  NetlistData netlist_data;
  wrapDesignData(design, netlist_data, cache);
  wrapPowerGroundTerminal(design, netlist_data, cache);
  return netlist_data;
}

DefData LVSInterface::wrapDefData(idb::IdbDesign* design, const idb::IdbBusBitChars* bus_bit_chars)
{
  const DesignNameNormalizer normalizer(design, bus_bit_chars);
  const WrapConnectivityCache cache(design, normalizer);
  DefData def_data;
  wrapDesignData(design, def_data, cache);
  wrapPowerGroundTerminal(design, def_data, cache);
  wrapDie(design, def_data);
  wrapDefRoutingData(design, def_data, cache);
  return def_data;
}

void LVSInterface::wrapDesignData(idb::IdbDesign* design, DesignData& design_data, const WrapConnectivityCache& cache)
{
  if (design == nullptr) {
    return;
  }

  design_data.set_design_name(cache.getNormalizedDesignName(design->get_design_name()));
  wrapInstanceList(design, design_data, cache);
  wrapIOPinList(design, design_data, cache);
  wrapNetList(design, design_data, cache);
}

void LVSInterface::wrapInstanceList(idb::IdbDesign* design, DesignData& design_data, const WrapConnectivityCache& cache)
{
  if (design == nullptr) {
    return;
  }

  if (idb::IdbInstanceList* instance_list = design->get_instance_list(); instance_list != nullptr) {
    design_data.get_instance_name_set().reserve(instance_list->get_instance_list().size());
    for (idb::IdbInstance* instance : instance_list->get_instance_list()) {
      if (instance != nullptr) {
        wrapInstance(instance, design_data, cache);
      }
    }
  }
}

void LVSInterface::wrapInstance(idb::IdbInstance* instance, DesignData& design_data, const WrapConnectivityCache& cache)
{
  if (instance != nullptr) {
    std::string instance_name = cache.getNormalizedInstanceName(instance->get_name());
    design_data.get_instance_name_set().insert(instance_name);
    if (cache.isPhysicalOnlyInstance(instance)) {
      design_data.get_physical_only_instance_name_set().insert(instance_name);
    }
    if (auto* master = instance->get_cell_master(); master != nullptr && !master->get_name().empty()) {
      design_data.get_instance_master_map()[instance_name] = master->get_name();
    }
  }
}

void LVSInterface::wrapIOPinList(idb::IdbDesign* design, DesignData& design_data, const WrapConnectivityCache& cache)
{
  if (design == nullptr) {
    return;
  }

  if (idb::IdbPins* io_pin_list = design->get_io_pin_list(); io_pin_list != nullptr) {
    for (idb::IdbPin* pin : io_pin_list->get_pin_list()) {
      std::string terminal_name = cache.getTerminalName(pin);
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

void LVSInterface::wrapNetList(idb::IdbDesign* design, DesignData& design_data, const WrapConnectivityCache& cache)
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
      // wrapDefRoutingData independently retains pinless conductors for shorts.
      if (cache.regular_net_connect_types.at(idb_net) != ConnectType::kNone || (idb_net->is_pinless_special_net() && !idb_net->has_unmodeled_def_routing())) {
        continue;
      }
      std::string net_name = cache.getNormalizedNetName(idb_net->get_net_name());
      Net net;
      net.set_explicit_non_pg_use(idb_net->has_explicit_non_pg_special_use()
                                  || (idb_net->get_connect_type() != idb::IdbConnectType::kNone && !idb_net->is_signal()));
      wrapNetPinList(idb_net->get_io_pins(), net, design_data, cache);
      wrapNetPinList(idb_net->get_instance_pin_list(), net, design_data, cache);
      design_data.get_net_map()[net_name] = std::move(net);
    }
  }
}

void LVSInterface::wrapNetPinList(idb::IdbPins* pin_list, Net& net, DesignData& design_data, const WrapConnectivityCache& cache)
{
  if (pin_list == nullptr) {
    return;
  }

  for (idb::IdbPin* pin : pin_list->get_pin_list()) {
    std::string terminal_name = cache.getTerminalName(pin);
    if (terminal_name.empty()) {
      continue;
    }
    if (!pin->is_io_pin() && isPassivePadTerm(pin)) {
      design_data.get_passive_pad_terminal_name_set().insert(terminal_name);
    } else if (auto* term = pin->get_term(); term != nullptr && (term->is_power() || term->is_ground())) {
      design_data.get_terminal_connect_type_map()[terminal_name] = term->is_power() ? ConnectType::kPower : ConnectType::kGround;
    }
    net.get_terminal_name_list().push_back(std::move(terminal_name));
  }
}

bool LVSInterface::isVerilogConstantSupplyNet(idb::IdbNet* idb_net)
{
  if (idb_net == nullptr) {
    return false;
  }
  const std::string net_name = idb_net->get_net_name();
  return (net_name == idb::verilogZeroNet && idb_net->is_ground()) || (net_name == idb::verilogOneNet && idb_net->is_power());
}

void LVSInterface::wrapPowerGroundTerminal(idb::IdbDesign* design, DesignData& design_data, const WrapConnectivityCache& cache)
{
  if (design == nullptr) {
    return;
  }

  size_t power_ground_net_num = 0;
  if (idb::IdbNetList* net_list = design->get_net_list(); net_list != nullptr) {
    for (idb::IdbNet* idb_net : net_list->get_net_list()) {
      if (idb_net != nullptr && !isVerilogConstantSupplyNet(idb_net) && cache.regular_net_connect_types.at(idb_net) != ConnectType::kNone) {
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
    design_data.get_terminal_connect_type_map().reserve((design_data.get_instance_name_set().size() - design_data.get_physical_only_instance_name_set().size())
                                                        * reserve_net_num);
  }
  if (idb::IdbNetList* net_list = design->get_net_list(); net_list != nullptr) {
    for (idb::IdbNet* idb_net : net_list->get_net_list()) {
      if (idb_net == nullptr || isVerilogConstantSupplyNet(idb_net)) {
        continue;
      }
      ConnectType connect_type = cache.regular_net_connect_types.at(idb_net);
      if (connect_type != ConnectType::kPower && connect_type != ConnectType::kGround) {
        continue;
      }
      const std::string net_name = cache.getNormalizedNetName(idb_net->get_net_name());
      design_data.get_pg_net_type_map()[net_name] = connect_type;
      std::unordered_set<idb::IdbPin*> regular_pin_set;
      if (idb::IdbPins* io_pin_list = idb_net->get_io_pins(); io_pin_list != nullptr) {
        for (idb::IdbPin* pin : io_pin_list->get_pin_list()) {
          wrapPowerGroundPin(pin, design_data, net_name, connect_type, regular_pin_set, cache);
        }
      }
      if (idb::IdbPins* instance_pin_list = idb_net->get_instance_pin_list(); instance_pin_list != nullptr) {
        for (idb::IdbPin* pin : instance_pin_list->get_pin_list()) {
          wrapPowerGroundPin(pin, design_data, net_name, connect_type, regular_pin_set, cache);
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
    const std::string net_name = cache.getNormalizedNetName(special_net->get_net_name());
    design_data.get_pg_net_type_map()[net_name] = connect_type;
    std::unordered_set<idb::IdbPin*> special_pin_set;
    if (idb::IdbPins* io_pin_list = special_net->get_io_pins(); io_pin_list != nullptr) {
      for (idb::IdbPin* pin : io_pin_list->get_pin_list()) {
        wrapPowerGroundPin(pin, design_data, net_name, connect_type, special_pin_set, cache);
      }
    }
    if (idb::IdbPins* instance_pin_list = special_net->get_instance_pin_list(); instance_pin_list != nullptr) {
      for (idb::IdbPin* pin : instance_pin_list->get_pin_list()) {
        wrapPowerGroundPin(pin, design_data, net_name, connect_type, special_pin_set, cache);
      }
    }
    if (auto iter = cache.wildcard_pins_by_special_net.find(special_net); iter != cache.wildcard_pins_by_special_net.end()) {
      for (idb::IdbPin* pin : iter->second) {
        wrapPowerGroundPin(pin, design_data, net_name, connect_type, special_pin_set, cache);
      }
    }
  }
}

void LVSInterface::wrapPowerGroundPin(idb::IdbPin* pin, DesignData& design_data, const std::string& net_name, const ConnectType connect_type,
                                      std::unordered_set<idb::IdbPin*>& pin_set, const WrapConnectivityCache& cache)
{
  if (pin == nullptr) {
    return;
  }
  const auto& physical_only = design_data.get_physical_only_instance_name_set();
  if (!pin->is_io_pin() && pin->get_instance() && !physical_only.empty()
      && physical_only.contains(cache.getNormalizedInstanceName(pin->get_instance()->get_name()))) {
    return;
  }
  if (!pin_set.insert(pin).second) {
    return;
  }
  std::string terminal_name = cache.getTerminalName(pin);
  if (terminal_name.empty()) {
    return;
  }
  design_data.get_terminal_connect_type_map()[terminal_name] = connect_type;
  design_data.get_pg_terminal_net_map()[terminal_name] = net_name;
}

// private

std::string LVSInterface::WrapConnectivityCache::getNormalizedDesignName(const std::string& design_name) const
{
  if (!hasEscapedBusDelimiter(design_name, names.left_delimiter, names.right_delimiter)) {
    return design_name;
  }
  return unescapeBusDelimiters(design_name, names.left_delimiter, names.right_delimiter);
}

const std::string& LVSInterface::WrapConnectivityCache::getNormalizedInstanceName(const std::string& instance_name) const
{
  auto iter = names.instance_rename_map.find(instance_name);
  return iter != names.instance_rename_map.end() ? iter->second : instance_name;
}

std::string LVSInterface::WrapConnectivityCache::getNormalizedIOPinName(const std::string& io_pin_name) const
{
  auto iter = names.io_pin_rename_map.find(io_pin_name);
  return iter != names.io_pin_rename_map.end() ? iter->second : io_pin_name;
}

std::string LVSInterface::WrapConnectivityCache::getNormalizedNetName(const std::string& net_name) const
{
  auto iter = names.net_rename_map.find(net_name);
  return iter != names.net_rename_map.end() ? iter->second : net_name;
}

}  // namespace ilvs
