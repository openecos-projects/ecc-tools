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
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "EntityChecker.hpp"

#include <map>

#include "ECSummary.hpp"
#include "LVSHeader.hpp"
#include "Logger.hpp"
#include "Utility.hpp"

namespace ilvs {

namespace {

// Apply the same one-to-one alias rule as signal nets. Only instance pins
// participate in supply comparison. Keep their supply types in the signature.
std::unordered_map<std::string, std::string> matchSupplyAliases(const NetlistData& logical, const DefData& physical,
                                                              const std::unordered_map<std::string, std::string>& owners)
{
  std::unordered_map<std::string, std::string> matches;
  if (owners.empty()) return matches;
  const auto& aliases = logical.get_net_alias_map();
  const auto signatures = [&](const DesignData& data) {
    std::unordered_map<std::string, std::map<std::string, ConnectType>> result;
    const auto& types = data.get_terminal_connect_type_map();
    for (const auto& [terminal, net] : data.get_pg_terminal_net_map()) {
      if (!owners.contains(net) && !aliases.contains(net)) continue;
      auto& pins = result[net];
      if (LVSUTIL.isIOName(terminal)) continue;
      const auto type = types.find(terminal);
      pins.emplace(terminal, type == types.end() ? ConnectType::kNone : type->second);
    }
    return result;
  };
  const auto expected = signatures(logical);
  if (expected.empty()) return matches;
  const auto actual = signatures(physical);
  const auto& graph = physical.get_physical_graph();
  const auto present = [&](const std::string& name) {
    return physical.get_net_map().contains(name) || actual.contains(name) || physical.get_pg_net_name_set().contains(name)
           || graph.get_power_net_name_set().contains(name) || graph.get_ground_net_name_set().contains(name);
  };
  for (const auto& [net, pins] : expected) {
    const auto group = aliases.find(net);
    if (group == aliases.end() || pins.empty() || present(net)) continue;
    std::unordered_set<std::string> candidates;
    for (const auto& alias : group->second) {
      if (present(alias)) candidates.insert(alias);
    }
    if (candidates.size() != 1u) continue;
    const auto& alias = *candidates.begin();
    const auto found = actual.find(alias);
    if (owners.at(alias) == net && !expected.contains(alias) && !logical.get_net_map().contains(alias)
        && found != actual.end() && pins == found->second) {
      matches.emplace(net, alias);
    }
  }
  return matches;
}

}  // namespace

// public

void EntityChecker::initInst()
{
  if (_ec_instance == nullptr) {
    _ec_instance = new EntityChecker();
  }
}

EntityChecker& EntityChecker::getInst()
{
  if (_ec_instance == nullptr) {
    LVSLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_ec_instance;
}

void EntityChecker::destroyInst()
{
  if (_ec_instance != nullptr) {
    delete _ec_instance;
    _ec_instance = nullptr;
  }
}

// function

void EntityChecker::check()
{
  Monitor monitor;
  LVSLOG.info(Loc::current(), "Starting...");

  ECModel ec_model = initECModel();
  checkIO(ec_model);
  checkInstance(ec_model);
  checkNet(ec_model);
  updateSummary(ec_model);

  LVSLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

ECModel EntityChecker::initECModel()
{
  Database& database = LVSDM.getDatabase();
  NetlistData& netlist_data = database.get_netlist_data();
  DefData& def_data = database.get_def_data();

  ECModel ec_model;
  ec_model.set_netlist_io_name_list(getComparedIONameList(netlist_data));
  ec_model.set_def_io_name_list(getComparedIONameList(def_data));
  ec_model.set_netlist_instance_name_list(
      LVSUTIL.getSortedUniqueList(std::vector<std::string>(netlist_data.get_instance_name_set().begin(), netlist_data.get_instance_name_set().end())));
  ec_model.set_def_instance_name_list(
      LVSUTIL.getSortedUniqueList(std::vector<std::string>(def_data.get_instance_name_set().begin(), def_data.get_instance_name_set().end())));
  ec_model.set_netlist_net_name_list(LVSUTIL.getSortedKeyNameList(netlist_data.get_net_map()));
  ec_model.set_def_net_name_list(LVSUTIL.getSortedKeyNameList(def_data.get_net_map()));
  return ec_model;
}

std::vector<std::string> EntityChecker::getComparedIONameList(const DesignData& design_data)
{
  std::vector<std::string> compared_io_name_list;
  for (std::string& io_terminal_name : LVSUTIL.getSortedUniqueList(design_data.get_io_terminal_name_list())) {
    if (!isPowerGroundIO(design_data, io_terminal_name)) {
      compared_io_name_list.push_back(io_terminal_name);
    }
  }
  return compared_io_name_list;
}

bool EntityChecker::isPowerGroundIO(const DesignData& design_data, const std::string& io_terminal_name)
{
  const std::unordered_map<std::string, ConnectType>& terminal_connect_type_map = design_data.get_terminal_connect_type_map();
  std::vector<std::string> candidate_terminal_name_list = {io_terminal_name};
  if (LVSUTIL.isIOName(io_terminal_name)) {
    candidate_terminal_name_list.push_back(LVSUTIL.getIOPinName(io_terminal_name));
  } else {
    candidate_terminal_name_list.push_back(LVSUTIL.getIOName(io_terminal_name));
  }
  for (std::string& candidate_terminal_name : candidate_terminal_name_list) {
    auto terminal_connect_type_iter = terminal_connect_type_map.find(candidate_terminal_name);
    if (terminal_connect_type_iter == terminal_connect_type_map.end()) {
      continue;
    }
    ConnectType connect_type = terminal_connect_type_iter->second;
    if (connect_type == ConnectType::kPower || connect_type == ConnectType::kGround) {
      return true;
    }
  }
  return false;
}

void EntityChecker::checkIO(ECModel& ec_model)
{
  std::vector<std::string>& netlist_io_name_list = ec_model.get_netlist_io_name_list();
  std::vector<std::string>& def_io_name_list = ec_model.get_def_io_name_list();
  std::vector<Violation>& violation_list = ec_model.get_violation_list();

  std::vector<std::string> missing_io_name_list = getDifference(netlist_io_name_list, def_io_name_list);
  std::vector<std::string> unexpected_io_name_list = getDifference(def_io_name_list, netlist_io_name_list);
  for (std::string& io_terminal_name : missing_io_name_list) {
    Violation violation;
    violation.set_violation_type(ViolationType::kIO);
    violation.get_terminal_name_list().push_back(LVSUTIL.getString("NETLIST/", io_terminal_name));
    violation_list.push_back(std::move(violation));
  }
  for (std::string& io_terminal_name : unexpected_io_name_list) {
    Violation violation;
    violation.set_violation_type(ViolationType::kIO);
    violation.get_terminal_name_list().push_back(LVSUTIL.getString("DEF/", io_terminal_name));
    violation_list.push_back(std::move(violation));
  }
}

std::vector<std::string> EntityChecker::getDifference(const std::vector<std::string>& first_name_list, const std::vector<std::string>& second_name_list)
{
  std::vector<std::string> difference_name_list;
  std::set_difference(first_name_list.begin(), first_name_list.end(), second_name_list.begin(), second_name_list.end(),
                      std::back_inserter(difference_name_list));
  return difference_name_list;
}

void EntityChecker::checkInstance(ECModel& ec_model)
{
  std::vector<std::string>& netlist_instance_name_list = ec_model.get_netlist_instance_name_list();
  std::vector<std::string>& def_instance_name_list = ec_model.get_def_instance_name_list();
  std::vector<Violation>& violation_list = ec_model.get_violation_list();

  std::vector<std::string> missing_instance_name_list = getDifference(netlist_instance_name_list, def_instance_name_list);
  std::vector<std::string> unexpected_instance_name_list = getDifference(def_instance_name_list, netlist_instance_name_list);
  for (std::string& instance_name : missing_instance_name_list) {
    Violation violation;
    violation.set_violation_type(ViolationType::kInstance);
    violation.set_instance_name(LVSUTIL.getString("NETLIST/", instance_name));
    violation_list.push_back(std::move(violation));
  }
  for (std::string& instance_name : unexpected_instance_name_list) {
    Violation violation;
    violation.set_violation_type(ViolationType::kInstance);
    violation.set_instance_name(LVSUTIL.getString("DEF/", instance_name));
    violation_list.push_back(std::move(violation));
  }
  auto& database = LVSDM.getDatabase();
  const auto& netlist_masters = database.get_netlist_data().get_instance_master_map();
  const auto& def_data = database.get_def_data();
  const auto& def_masters = def_data.get_instance_master_map();
  for (const auto& instance_name : netlist_instance_name_list) {
    const auto netlist_master = netlist_masters.find(instance_name);
    const auto def_master = def_masters.find(instance_name);
    if (!def_data.get_instance_name_set().contains(instance_name) || netlist_master == netlist_masters.end() || def_master == def_masters.end()
        || netlist_master->second.empty() || def_master->second.empty() || netlist_master->second == def_master->second) {
      continue;
    }
    Violation violation;
    violation.set_violation_type(ViolationType::kInstance);
    violation.set_instance_name(instance_name);
    violation.set_terminal_name_list({LVSUTIL.getString("NETLIST/", netlist_master->second), LVSUTIL.getString("DEF/", def_master->second)});
    violation_list.push_back(std::move(violation));
  }
}

void EntityChecker::checkNet(ECModel& ec_model)
{
  Database& database = LVSDM.getDatabase();
  NetlistData& netlist_data = database.get_netlist_data();
  DefData& def_data = database.get_def_data();
  std::vector<std::string>& netlist_net_name_list = ec_model.get_netlist_net_name_list();
  std::vector<std::string>& def_net_name_list = ec_model.get_def_net_name_list();
  std::vector<Violation>& violation_list = ec_model.get_violation_list();

  std::vector<std::string> missing_net_name_list = getDifference(netlist_net_name_list, def_net_name_list);
  std::vector<std::string> unexpected_net_name_list = getDifference(def_net_name_list, netlist_net_name_list);
  // Exact names remain authoritative. Alias fallback only pairs two unmatched
  // names with identical terminals; it never merges physical nets or repairs
  // connectivity. A split alias group or ambiguous provenance stays a failure.
  std::unordered_map<std::string, std::string> alias_owner;
  for (const auto& [canonical, aliases] : netlist_data.get_net_alias_map()) {
    for (const auto& alias : aliases) {
      const auto [owner, inserted] = alias_owner.emplace(alias, canonical);
      if (!inserted && owner->second != canonical) {
        owner->second.clear();
      }
    }
  }
  std::unordered_set<std::string> matched_logical_aliases;
  std::unordered_set<std::string> matched_physical_aliases;
  for (const auto& name : missing_net_name_list) {
    const auto aliases = netlist_data.get_net_alias_map().find(name);
    if (aliases == netlist_data.get_net_alias_map().end()) {
      continue;
    }
    std::unordered_set<std::string> physical_matches;
    for (const auto& alias : aliases->second) {
      if (def_data.get_net_map().contains(alias)) {
        physical_matches.insert(alias);
      }
    }
    if (physical_matches.size() != 1u) {
      continue;
    }
    const auto& physical = *physical_matches.begin();
    if (alias_owner.at(physical) != name || matched_physical_aliases.contains(physical)
        || !std::binary_search(unexpected_net_name_list.begin(), unexpected_net_name_list.end(), physical)) {
      continue;
    }
    if (LVSUTIL.getSortedUniqueList(netlist_data.get_net_map().at(name).get_terminal_name_list())
        != LVSUTIL.getSortedUniqueList(def_data.get_net_map().at(physical).get_terminal_name_list())) {
      continue;
    }
    matched_logical_aliases.insert(name);
    matched_physical_aliases.insert(physical);
  }
  for (std::string& net_name : missing_net_name_list) {
    if (matched_logical_aliases.contains(net_name)) {
      continue;
    }
    Violation violation;
    violation.set_violation_type(ViolationType::kNet);
    violation.set_net_name(LVSUTIL.getString("NETLIST/", net_name));
    violation.set_terminal_name_list(netlist_data.get_net_map().at(net_name).get_terminal_name_list());
    violation_list.push_back(std::move(violation));
  }
  for (std::string& net_name : unexpected_net_name_list) {
    if (matched_physical_aliases.contains(net_name)) {
      continue;
    }
    Violation violation;
    violation.set_violation_type(ViolationType::kNet);
    violation.set_net_name(LVSUTIL.getString("DEF/", net_name));
    violation.set_terminal_name_list(def_data.get_net_map().at(net_name).get_terminal_name_list());
    violation_list.push_back(std::move(violation));
  }
  for (std::string& net_name : netlist_net_name_list) {
    auto def_net_iter = def_data.get_net_map().find(net_name);
    if (def_net_iter == def_data.get_net_map().end()) {
      continue;
    }
    std::vector<std::string> netlist_terminal_name_list = LVSUTIL.getSortedUniqueList(netlist_data.get_net_map().at(net_name).get_terminal_name_list());
    std::vector<std::string> def_terminal_name_list = LVSUTIL.getSortedUniqueList(def_net_iter->second.get_terminal_name_list());
    if (netlist_terminal_name_list == def_terminal_name_list) {
      continue;
    }
    Violation violation;
    violation.set_violation_type(ViolationType::kNet);
    violation.set_net_name(net_name);
    for (std::string& terminal_name : getDifference(netlist_terminal_name_list, def_terminal_name_list)) {
      violation.get_terminal_name_list().push_back(LVSUTIL.getString("NETLIST/", terminal_name));
    }
    for (std::string& terminal_name : getDifference(def_terminal_name_list, netlist_terminal_name_list)) {
      violation.get_terminal_name_list().push_back(LVSUTIL.getString("DEF/", terminal_name));
    }
    violation_list.push_back(std::move(violation));
  }
  const auto& def_pg_bindings = def_data.get_pg_terminal_net_map();
  if (def_pg_bindings.empty()) {
    return;
  }
  const auto supply_aliases = matchSupplyAliases(netlist_data, def_data, alias_owner);
  std::map<std::string, std::vector<std::string>> mismatched_pg_terminals;
  for (const auto& [terminal, net] : netlist_data.get_pg_terminal_net_map()) {
    // DEF top-level supply ports can be represented differently in NETS and SPECIALNETS.
    if (LVSUTIL.isIOName(terminal)) {
      continue;
    }
    const auto def_binding = def_pg_bindings.find(terminal);
    const auto alias = supply_aliases.find(net);
    if (def_binding == def_pg_bindings.end()
        || (def_binding->second != net && (alias == supply_aliases.end() || alias->second != def_binding->second))) {
      mismatched_pg_terminals[net].push_back(terminal);
    }
  }
  for (auto& [net, terminals] : mismatched_pg_terminals) {
    std::sort(terminals.begin(), terminals.end());
    Violation violation;
    violation.set_violation_type(ViolationType::kNet);
    violation.set_net_name(net);
    for (const auto& terminal : terminals) {
      violation.get_terminal_name_list().push_back(LVSUTIL.getString("NETLIST/", terminal));
      if (const auto def_binding = def_pg_bindings.find(terminal); def_binding != def_pg_bindings.end()) {
        violation.get_terminal_name_list().push_back(LVSUTIL.getString("DEF/", terminal, ":", def_binding->second));
      }
    }
    violation_list.push_back(std::move(violation));
  }
}

void EntityChecker::updateSummary(ECModel& ec_model)
{
  ECSummary& ec_summary = LVSDM.getDatabase().get_summary().ec_summary;
  ec_summary.reset();

  ec_summary.netlist_io_num = ec_model.get_netlist_io_name_list().size();
  ec_summary.def_io_num = ec_model.get_def_io_name_list().size();
  ec_summary.netlist_instance_num = ec_model.get_netlist_instance_name_list().size();
  ec_summary.def_instance_num = ec_model.get_def_instance_name_list().size();
  ec_summary.netlist_net_num = ec_model.get_netlist_net_name_list().size();
  ec_summary.def_net_num = ec_model.get_def_net_name_list().size();

  std::vector<Violation>& violation_list = ec_model.get_violation_list();
  for (Violation& violation : violation_list) {
    if (violation.get_violation_type() == ViolationType::kIO) {
      ec_summary.io_difference_num++;
    } else if (violation.get_violation_type() == ViolationType::kInstance) {
      ec_summary.instance_difference_num++;
    } else if (violation.get_violation_type() == ViolationType::kNet) {
      ec_summary.net_difference_num++;
    }
  }
  ec_summary.violation_list = std::move(violation_list);
}

// private

EntityChecker* EntityChecker::_ec_instance = nullptr;

}  // namespace ilvs
