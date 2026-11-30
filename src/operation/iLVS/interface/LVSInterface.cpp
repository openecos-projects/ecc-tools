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
#include "LVSHeader.hpp"
#include "LVSReporter.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "PDNChecker.hpp"
#include "ReplayCapture.h"
#include "RoutingChecker.hpp"
#include "Utility.hpp"

#include <utility>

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

namespace {

ConnectType classifyRegularNet(idb::IdbNet* idb_net, const std::unordered_map<std::string_view, idb::IdbSpecialNet*>& special_nets_by_name,
                               bool has_special_nets)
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
  // Verilog supply ports can lack a PG type. A DEF SPECIALNETS entry
  // without USE needs consistent PG terminals when no physical rail matched.
  const bool allow_untyped_io = !has_special_nets && !idb_net->has_special_def_section();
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
  if (has_untyped_io_term && !has_instance_pg_term) {
    has_non_pg_term = true;
  }
  if (!has_non_pg_term && has_power_term != has_ground_term) {
    return has_power_term ? ConnectType::kPower : ConnectType::kGround;
  }
  return ConnectType::kNone;
}

}  // namespace

LVSInterface::WrapConnectivityCache::WrapConnectivityCache(idb::IdbDesign* design)
{
  if (design == nullptr) {
    return;
  }

  bool has_special_nets = false;
  std::unordered_map<std::string_view, idb::IdbSpecialNet*> special_nets_by_name;
  if (auto* special_net_list = design->get_special_net_list(); special_net_list != nullptr) {
    has_special_nets = !special_net_list->get_net_list().empty();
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
        regular_net_connect_types.emplace(net, classifyRegularNet(net, special_nets_by_name, has_special_nets));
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
        if (idb::IdbSpecialNet* special_net = pin->get_special_net(); special_net != nullptr) {
          if (auto iter = wildcard_pins_by_special_net.find(special_net); iter != wildcard_pins_by_special_net.end()) {
            iter->second.push_back(pin);
          }
          continue;
        }
        const std::string term_name = pin->get_term_name();
        for (idb::IdbSpecialNet* net : wildcard_special_net_list) {
          if (net->matches_wildcard_instance_pin(term_name)) {
            wildcard_pins_by_special_net.at(net).push_back(pin);
            break;
          }
        }
      }
    }
  }
}

// public

LVSInterface& LVSInterface::getInst()
{
  if (_lvs_interface_instance == nullptr) {
    _lvs_interface_instance = new LVSInterface();
  }
  return *_lvs_interface_instance;
}

void LVSInterface::setDatabaseWrapper(std::function<void()> database_wrapper)
{
  _database_wrapper = std::move(database_wrapper);
}

void LVSInterface::destroyInst()
{
  if (_lvs_interface_instance != nullptr) {
    delete _lvs_interface_instance;
    _lvs_interface_instance = nullptr;
  }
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

void LVSInterface::abortLVS() noexcept
{
  try {
    LVSReporter::destroyInst();
    PDNChecker::destroyInst();
    RoutingChecker::destroyInst();
    EntityChecker::destroyInst();
    DataManager::destroyInst();
    Logger::destroyInst();
  } catch (...) {
  }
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
  omp_set_num_threads(std::max(LVSDM.getConfig().thread_number, 1));
}

void LVSInterface::wrapDatabase()
{
  if (!_database_wrapper) {
    throw std::logic_error("iLVS requires an EccDB design source");
  }
  _database_wrapper();
}

void LVSInterface::output()
{
  if (_active_name_normalizer == nullptr) {
    return net_name;
  }
  auto iter = _active_name_normalizer->net_rename_map.find(net_name);
  return iter != _active_name_normalizer->net_rename_map.end() ? iter->second : net_name;
}

}  // namespace ilvs
