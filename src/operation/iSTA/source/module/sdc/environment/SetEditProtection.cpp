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
#include <queue>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "DataManager.hpp"
#include "environment/EnvironmentCommands.hpp"
#include "query/ObjectQuery.hpp"

namespace ista::sdc {
namespace {

struct EditTargets
{
  std::set<std::string> insts;
  std::set<std::string> nets;
};

void addPinConnectedNet(const Network& network, const std::string& pin_name, std::set<std::string>& nets)
{
  const auto pin = network.pins().find(pin_name);
  if (pin != network.pins().end()) {
    if (!pin->second.get_net_name(network.strings()).empty() && network.hasNet(pin->second.get_net_name(network.strings()))) {
      nets.insert(network.physicalNet(pin->second.get_net_name(network.strings())));
    }
    return;
  }
  if (network.isHierarchyPin(pin_name)) {
    for (const auto& net : network.pinNets(pin_name)) {
      if (!net.empty() && network.hasNet(net)) {
        nets.insert(network.physicalNet(net));
      }
    }
  }
}

void addPinTarget(const Network& network, const std::string& pin_name, bool include_inst, EditTargets& targets)
{
  const auto pin = network.pins().find(pin_name);
  if (pin != network.pins().end()) {
    if (include_inst && !pin->second.get_is_port()) {
      targets.insts.insert(pin->second.get_instance_name(network.strings()));
    }
    if (!pin->second.get_net_name(network.strings()).empty() && network.hasNet(pin->second.get_net_name(network.strings()))) {
      targets.nets.insert(network.physicalNet(pin->second.get_net_name(network.strings())));
    }
    return;
  }
  if (network.isHierarchyPin(pin_name)) {
    (void) network.checkedHierarchyPin(pin_name);
    for (const auto& net : network.pinNets(pin_name)) {
      if (!net.empty() && network.hasNet(net)) {
        targets.nets.insert(network.physicalNet(net));
      }
    }
    return;
  }
  throw std::invalid_argument("pin does not exist: " + pin_name);
}

PinDirection resolvePinDirection(const Database& database, const Pin& pin)
{
  const auto& network = database.network();
  const auto instance = network.instances().find(pin.get_instance_name(network.strings()));
  if (!pin.get_is_port() && instance != network.instances().end()) {
    const auto cell = database.liberty().get_cell_map().find(instance->second.get_cell_name());
    if (cell != database.liberty().get_cell_map().end()) {
      const auto port = cell->second.get_port_map().find(pin.get_pin_name(database.strings()));
      if (port != cell->second.get_port_map().end()) {
        if (port->second.get_is_input() && port->second.get_is_output()) {
          return PinDirection::kInout;
        }
        if (port->second.get_is_input() != port->second.get_is_output()) {
          return port->second.get_is_input() ? PinDirection::kInput : PinDirection::kOutput;
        }
      }
    }
  }
  return pin.get_direction();
}

bool isLoadPin(const Database& database, const Pin& pin)
{
  const PinDirection dir = resolvePinDirection(database, pin);
  return dir == PinDirection::kInout || dir == (pin.get_is_port() ? PinDirection::kOutput : PinDirection::kInput);
}

bool isDriverPin(const Database& database, const Pin& pin)
{
  const PinDirection dir = resolvePinDirection(database, pin);
  return dir == PinDirection::kInout || dir == (pin.get_is_port() ? PinDirection::kInput : PinDirection::kOutput);
}

bool isClockGatingTriggerPin(Database& database, const Instance& instance, const Pin& pin)
{
  if (!instance.get_is_clock_gating()) {
    return false;
  }
  if (instance.isClockPin(pin.get_full_name(database.strings()))) {
    return true;
  }
  auto cell = database.liberty().get_cell_map().find(instance.get_cell_name());
  if (cell == database.liberty().get_cell_map().end()) {
    return false;
  }
  const auto port = cell->second.get_port_map().find(pin.get_pin_name(database.strings()));
  if (port != cell->second.get_port_map().end() && port->second.get_is_clock()) {
    return true;
  }
  for (TimingCellArc& arc : cell->second.get_cell_arc_list()) {
    if (arc.get_is_clock_arc() && arc.get_source_port() == pin.get_pin_name(database.strings())) {
      return true;
    }
  }
  return false;
}

void addNetworkSeedFromPin(const Database& database, const std::string& pin_name, bool throw_if_missing, std::vector<std::string>& seed_nets,
                           std::vector<std::string>& seed_input_pins, std::set<std::string>& static_nets)
{
  const auto& network = database.network();
  const auto pin = network.pins().find(pin_name);
  if (pin != network.pins().end()) {
    const auto& net_name = pin->second.get_net_name(database.strings());
    if (!net_name.empty() && network.hasNet(net_name)) {
      const auto& phys = network.physicalNet(net_name);
      if (isDriverPin(database, pin->second)) {
        seed_nets.push_back(phys);
      } else {
        static_nets.insert(phys);
      }
    }
    if (!pin->second.get_is_port() && !isDriverPin(database, pin->second)) {
      seed_input_pins.push_back(pin->second.get_full_name(database.strings()));
    }
    return;
  }
  if (network.isHierarchyPin(pin_name)) {
    if (throw_if_missing) {
      (void) network.checkedHierarchyPin(pin_name);
    }
    for (const auto& net : network.pinNets(pin_name)) {
      if (!net.empty() && network.hasNet(net)) {
        seed_nets.push_back(network.physicalNet(net));
      }
    }
    return;
  }
  if (throw_if_missing) {
    throw std::invalid_argument("pin does not exist: " + pin_name);
  }
}

void addClockNetworkSeeds(const Database& database, const TimingClock& clock, std::vector<std::string>& seed_nets, std::vector<std::string>& seed_input_pins,
                          std::set<std::string>& static_nets)
{
  const auto& network = database.network();
  const auto& source_objects = clock.get_source_objects();
  const auto& source_kinds = clock.get_source_kinds();
  if (!source_objects.empty()) {
    for (std::size_t index = 0; index < source_objects.size(); ++index) {
      const auto& src = source_objects[index];
      ClockSourceKind kind = ClockSourceKind::kPort;
      if (index < source_kinds.size()) {
        kind = source_kinds[index];
      } else if (network.pins().contains(src) || network.isHierarchyPin(src)) {
        kind = ClockSourceKind::kPin;
      } else if (network.hasNet(src)) {
        kind = ClockSourceKind::kNet;
      }
      if (kind == ClockSourceKind::kNet) {
        if (network.hasNet(src)) {
          seed_nets.push_back(network.physicalNet(src));
        }
      } else {
        addNetworkSeedFromPin(database, src, false, seed_nets, seed_input_pins, static_nets);
      }
    }
    return;
  }
  for (const auto& src : clock.get_source_list()) {
    addNetworkSeedFromPin(database, src, false, seed_nets, seed_input_pins, static_nets);
  }
}

void propagateDontTouchNetwork(Database& database, const std::vector<std::string>& seed_nets, const std::vector<std::string>& seed_input_pins,
                               const std::vector<std::string>& seed_cells, EditTargets& targets)
{
  const auto& network = database.network();
  std::queue<std::string> pending_nets;
  std::set<std::string> visited_nets;
  std::set<std::string> visited_input_pins;
  std::set<std::string> visited_seed_cells;

  const auto enqueue_all_instance_outputs = [&](const Instance& instance, const std::string& exclude_pin) -> void {
    for (const auto& out_pin_name : instance.get_pin_name_list()) {
      if (out_pin_name == exclude_pin) {
        continue;
      }
      const auto out_pin = network.pins().find(out_pin_name);
      if (out_pin == network.pins().end() || out_pin->second.get_is_port() || !isDriverPin(database, out_pin->second)) {
        continue;
      }
      const auto& out_net = out_pin->second.get_net_name(database.strings());
      if (!out_net.empty() && network.hasNet(out_net)) {
        pending_nets.push(network.physicalNet(out_net));
      }
    }
  };

  const auto enqueue_instance_outputs_for_input = [&](const Instance& instance, const Pin& input_pin) -> void {
    const auto cell = database.liberty().get_cell_map().find(instance.get_cell_name());
    if (cell == database.liberty().get_cell_map().end()) {
      enqueue_all_instance_outputs(instance, input_pin.get_full_name(database.strings()));
      return;
    }
    std::set<std::string> modeled_outputs;
    std::set<std::string> target_ports;
    for (TimingCellArc& arc : cell->second.get_cell_arc_list()) {
      if (arc.get_is_disable_arc() || arc.get_sink_port().empty()) {
        continue;
      }
      modeled_outputs.insert(arc.get_sink_port());
      if (arc.get_source_port() == input_pin.get_pin_name(database.strings())) {
        target_ports.insert(arc.get_sink_port());
      }
    }
    for (const auto& out_pin_name : instance.get_pin_name_list()) {
      if (out_pin_name == input_pin.get_full_name(database.strings())) {
        continue;
      }
      const auto out_pin = network.pins().find(out_pin_name);
      if (out_pin == network.pins().end() || out_pin->second.get_is_port() || !isDriverPin(database, out_pin->second)) {
        continue;
      }
      const auto& output = out_pin->second.get_pin_name(database.strings());
      if (!target_ports.contains(output)) {
        const auto port = cell->second.get_port_map().find(output);
        bool modeled = modeled_outputs.contains(output);
        bool sensitive = false;
        if (port != cell->second.get_port_map().end()) {
          for (auto* expression : {&port->second.get_function_expression(), &port->second.get_three_state_expression()}) {
            if (!expression->get_is_empty()) {
              modeled = true;
              sensitive = sensitive || expression->is_sensitive_to(input_pin.get_pin_name(database.strings()), {});
            }
          }
        }
        if (modeled && !sensitive) {
          continue;
        }
      }
      const auto& out_net = out_pin->second.get_net_name(database.strings());
      if (!out_net.empty() && network.hasNet(out_net)) {
        pending_nets.push(network.physicalNet(out_net));
      }
    }
  };

  const auto visit_instance_input = [&](const std::string& inst_name, const std::string& input_pin_name) -> void {
    const auto inst = network.instances().find(inst_name);
    if (inst == network.instances().end()) {
      return;
    }
    const auto pin = network.pins().find(input_pin_name);
    if (pin == network.pins().end()) {
      return;
    }
    if (inst->second.get_is_sequential()) {
      if (!isClockGatingTriggerPin(database, inst->second, pin->second)) {
        return;
      }
    }
    targets.insts.insert(inst_name);
    if (visited_input_pins.insert(input_pin_name).second) {
      enqueue_instance_outputs_for_input(inst->second, pin->second);
    }
  };

  for (const auto& net : seed_nets) {
    pending_nets.push(net);
  }
  for (const auto& cell_name : seed_cells) {
    targets.insts.insert(cell_name);
    const auto inst = network.instances().find(cell_name);
    if (inst != network.instances().end() && (!inst->second.get_is_sequential() || inst->second.get_is_clock_gating())
        && visited_seed_cells.insert(cell_name).second) {
      enqueue_all_instance_outputs(inst->second, {});
    }
  }
  for (const auto& pin_name : seed_input_pins) {
    const auto pin = network.pins().find(pin_name);
    if (pin != network.pins().end() && !pin->second.get_is_port()) {
      visit_instance_input(pin->second.get_instance_name(database.strings()), pin_name);
    }
  }

  while (!pending_nets.empty()) {
    const std::string net_name = pending_nets.front();
    pending_nets.pop();
    if (!network.hasNet(net_name)) {
      continue;
    }
    const std::string& phys = network.physicalNet(net_name);
    if (!visited_nets.insert(phys).second) {
      continue;
    }
    targets.nets.insert(phys);
    const auto net_it = network.nets().find(phys);
    if (net_it == network.nets().end()) {
      continue;
    }
    for (const auto& pin_name : net_it->second.get_pin_name_list()) {
      const auto pin = network.pins().find(pin_name);
      if (pin == network.pins().end() || pin->second.get_is_port() || !isLoadPin(database, pin->second)) {
        continue;
      }
      visit_instance_input(pin->second.get_instance_name(database.strings()), pin_name);
    }
  }
}

bool parseEnableFlag(SdcTclCmd& command, const char* command_name)
{
  ecc::TclOption* enable = command.getOptionOrArg("enable");
  if (enable == nullptr || !enable->is_set_val()) {
    return true;
  }
  int flag = 0;
  if (Tcl_GetBoolean(command.interpreter(), enable->getStringVal(), &flag) != TCL_OK) {
    throw std::invalid_argument(std::string(command_name) + " expected boolean enable value: " + enable->getStringVal());
  }
  return flag != 0;
}

EditTargets resolveDontTouchTargets(Tcl_Interp* interp, Database& database, const std::vector<Tcl_Obj*>& objects)
{
  EditTargets targets;
  const auto& network = database.network();
  for (Tcl_Obj* object : objects) {
    const std::string name = Tcl_GetString(object);
    const auto type = SdcObject::getType(object);
    if (type == SdcObjectType::kCell) {
      if (!network.instances().contains(name)) {
        throw std::invalid_argument("set_dont_touch cell no longer exists: " + name);
      }
      targets.insts.insert(name);
      continue;
    }
    if (type == SdcObjectType::kNet) {
      if (!network.hasNet(name)) {
        throw std::invalid_argument("set_dont_touch net no longer exists: " + name);
      }
      targets.nets.insert(network.physicalNet(name));
      continue;
    }
    if (type == SdcObjectType::kPin) {
      addPinTarget(network, name, true, targets);
      continue;
    }
    if (type == SdcObjectType::kPort) {
      const auto pin = network.pins().find(name);
      if (pin == network.pins().end() || !pin->second.get_is_port()) {
        throw std::invalid_argument("set_dont_touch port no longer exists: " + name);
      }
      addPinConnectedNet(network, name, targets.nets);
      continue;
    }
    if (type == SdcObjectType::kDesign) {
      if (name.empty() || name != network.name()) {
        throw std::invalid_argument("set_dont_touch design no longer exists: " + name);
      }
      for (const auto& [inst_name, inst] : network.instances()) {
        targets.insts.insert(inst_name);
      }
      for (const auto& [net_name, net] : network.nets()) {
        targets.nets.insert(network.physicalNet(net_name));
      }
      continue;
    }
    if (type != SdcObjectType::kNone) {
      throw std::invalid_argument("set_dont_touch requires cell, net, pin, port, or design objects: " + name);
    }
    bool matched = false;
    for (const auto query : {QueryObjectType::kCell, QueryObjectType::kNet, QueryObjectType::kPin, QueryObjectType::kPort}) {
      const auto names = findObjects(interp, database, {name}, query);
      if (names.empty()) {
        continue;
      }
      matched = true;
      for (const auto& match : names) {
        if (query == QueryObjectType::kCell) {
          targets.insts.insert(match);
        } else if (query == QueryObjectType::kNet) {
          targets.nets.insert(network.physicalNet(match));
        } else {
          addPinTarget(network, match, query == QueryObjectType::kPin, targets);
        }
      }
    }
    if (!matched) {
      throw std::invalid_argument("set_dont_touch object not found: " + name);
    }
  }
  if (targets.insts.empty() && targets.nets.empty()) {
    throw EmptySelection("set_dont_touch requires a non-empty object collection");
  }
  return targets;
}

EditTargets resolveDontTouchNetworkTargets(Tcl_Interp* interp, Database& database, const std::vector<Tcl_Obj*>& objects, bool no_clocks)
{
  EditTargets targets;
  std::vector<std::string> seed_nets;
  std::vector<std::string> seed_input_pins;
  std::vector<std::string> seed_cells;
  const auto& network = database.network();
  const auto& sdc = database.sdc();
  for (Tcl_Obj* object : objects) {
    const std::string name = Tcl_GetString(object);
    const auto type = SdcObject::getType(object);
    if (type == SdcObjectType::kNet) {
      if (!network.hasNet(name)) {
        throw std::invalid_argument("set_dont_touch_network net no longer exists: " + name);
      }
      seed_nets.push_back(network.physicalNet(name));
      continue;
    }
    if (type == SdcObjectType::kPort) {
      const auto pin = network.pins().find(name);
      if (pin == network.pins().end() || !pin->second.get_is_port()) {
        throw std::invalid_argument("set_dont_touch_network port no longer exists: " + name);
      }
      addNetworkSeedFromPin(database, name, true, seed_nets, seed_input_pins, targets.nets);
      continue;
    }
    if (type == SdcObjectType::kPin) {
      addNetworkSeedFromPin(database, name, true, seed_nets, seed_input_pins, targets.nets);
      continue;
    }
    if (type == SdcObjectType::kCell) {
      if (!network.instances().contains(name)) {
        throw std::invalid_argument("set_dont_touch_network cell no longer exists: " + name);
      }
      seed_cells.push_back(name);
      continue;
    }
    if (type == SdcObjectType::kClock) {
      const auto clock = sdc.get_clock_map().find(name);
      if (clock == sdc.get_clock_map().end()) {
        throw std::invalid_argument("set_dont_touch_network clock no longer exists: " + name);
      }
      if (!no_clocks) {
        addClockNetworkSeeds(database, clock->second, seed_nets, seed_input_pins, targets.nets);
      }
      continue;
    }
    if (type != SdcObjectType::kNone) {
      throw std::invalid_argument("set_dont_touch_network requires clock, port, pin, net, or cell objects: " + name);
    }
    bool matched = false;
    for (const auto query : {QueryObjectType::kClock, QueryObjectType::kPort, QueryObjectType::kPin, QueryObjectType::kNet, QueryObjectType::kCell}) {
      const auto names = findObjects(interp, database, {name}, query);
      if (names.empty()) {
        continue;
      }
      matched = true;
      for (const auto& match : names) {
        if (query == QueryObjectType::kClock) {
          if (!no_clocks) {
            if (const auto clock = sdc.get_clock_map().find(match); clock != sdc.get_clock_map().end()) {
              addClockNetworkSeeds(database, clock->second, seed_nets, seed_input_pins, targets.nets);
            }
          }
        } else if (query == QueryObjectType::kNet) {
          seed_nets.push_back(network.physicalNet(match));
        } else if (query == QueryObjectType::kCell) {
          seed_cells.push_back(match);
        } else {
          addNetworkSeedFromPin(database, match, false, seed_nets, seed_input_pins, targets.nets);
        }
      }
    }
    if (!matched) {
      throw std::invalid_argument("set_dont_touch_network object not found: " + name);
    }
  }
  propagateDontTouchNetwork(database, seed_nets, seed_input_pins, seed_cells, targets);
  return targets;
}

std::set<std::string> resolveSizeOnlyTargets(Tcl_Interp* interp, Database& database, const std::vector<Tcl_Obj*>& objects)
{
  std::set<std::string> insts;
  const auto& network = database.network();
  for (Tcl_Obj* object : objects) {
    const std::string name = Tcl_GetString(object);
    const auto type = SdcObject::getType(object);
    if (type == SdcObjectType::kCell) {
      if (!network.instances().contains(name)) {
        throw std::invalid_argument("set_size_only cell no longer exists: " + name);
      }
      insts.insert(name);
      continue;
    }
    if (type == SdcObjectType::kPin) {
      const auto pin = network.pins().find(name);
      if (pin == network.pins().end() || pin->second.get_is_port()) {
        throw std::invalid_argument("set_size_only pin does not belong to an instance: " + name);
      }
      insts.insert(pin->second.get_instance_name(database.strings()));
      continue;
    }
    if (type != SdcObjectType::kNone) {
      throw std::invalid_argument("set_size_only requires cell or instance pin objects: " + name);
    }
    bool matched = false;
    for (const auto query : {QueryObjectType::kCell, QueryObjectType::kPin}) {
      const auto names = findObjects(interp, database, {name}, query);
      for (const auto& match : names) {
        if (query == QueryObjectType::kCell) {
          matched = true;
          insts.insert(match);
        } else if (const auto pin = network.pins().find(match); pin != network.pins().end() && !pin->second.get_is_port()) {
          matched = true;
          insts.insert(pin->second.get_instance_name(database.strings()));
        }
      }
    }
    if (!matched) {
      throw std::invalid_argument("set_size_only object not found: " + name);
    }
  }
  if (insts.empty()) {
    throw EmptySelection("set_size_only requires a non-empty cell or pin collection");
  }
  return insts;
}

}  // namespace

TclSetDontTouch::TclSetDontTouch(const char* cmd_name, ClientData client_data) : SdcTclCmd(cmd_name, client_data)
{
  addOption(new ecc::TclStringListOption("objects", 1));
  addOption(new ecc::TclStringOption("enable", 1));
}

unsigned TclSetDontTouch::exec()
{
  ecc::TclOption* object_option = getOptionOrArg("objects");
  if (object_option == nullptr || !object_option->is_set_val()) {
    throw std::invalid_argument("set_dont_touch requires an object collection");
  }
  Database& database = STADM.getDatabase();
  const bool enabled = parseEnableFlag(*this, "set_dont_touch");
  const auto objects = getOptionObjects("objects");
  bool design_wide = false;
  for (Tcl_Obj* object : objects) {
    const std::string name = Tcl_GetString(object);
    const auto type = SdcObject::getType(object);
    if (type == SdcObjectType::kDesign)
      design_wide = true;
  }
  const auto targets = resolveDontTouchTargets(interpreter(), database, objects);
  auto& sdc = database.sdc();
  const std::string scope = design_wide ? "DESIGN_WIDE" : "OBJECTS";
  for (const auto& inst : targets.insts) {
    if (enabled) {
      sdc.dontTouchInsts().insert(inst);
    } else {
      sdc.dontTouchInsts().erase(inst);
    }
    addAppliedTo("cell", inst, enabled ? "inserted" : "erased", scope);
  }
  for (const auto& net : targets.nets) {
    if (enabled) {
      sdc.dontTouchNets().insert(net);
    } else {
      sdc.dontTouchNets().erase(net);
    }
    addAppliedTo("net", net, enabled ? "inserted" : "erased", scope);
  }
  return 1;
}

TclSetDontTouchNetwork::TclSetDontTouchNetwork(const char* cmd_name, ClientData client_data) : SdcTclCmd(cmd_name, client_data)
{
  addOption(new ecc::TclSwitchOption("-no_clocks"));
  addOption(new ecc::TclStringListOption("objects", 1));
}

unsigned TclSetDontTouchNetwork::exec()
{
  ecc::TclOption* object_option = getOptionOrArg("objects");
  if (object_option == nullptr || !object_option->is_set_val()) {
    throw std::invalid_argument("set_dont_touch_network requires an object collection");
  }
  Database& database = STADM.getDatabase();
  const bool no_clocks = getOptionOrArg("-no_clocks")->is_set_val();
  const auto objects = getOptionObjects("objects");
  if (objects.empty()) {
    throw EmptySelection("set_dont_touch_network requires a non-empty object collection");
  }
  const auto targets = resolveDontTouchNetworkTargets(interpreter(), database, objects, no_clocks);
  auto& sdc = database.sdc();
  sdc.dontTouchInsts().insert(targets.insts.begin(), targets.insts.end());
  sdc.dontTouchNets().insert(targets.nets.begin(), targets.nets.end());
  for (const std::string& inst : targets.insts)
    addAppliedTo("cell", inst, "inserted", "TRANSITIVE_CLOSURE");
  for (const std::string& net : targets.nets)
    addAppliedTo("net", net, "inserted", "TRANSITIVE_CLOSURE");
  if (targets.insts.empty() && targets.nets.empty())
    markAppliedTo("PROVEN", "TRANSITIVE_CLOSURE");
  return 1;
}

TclSetSizeOnly::TclSetSizeOnly(const char* cmd_name, ClientData client_data) : SdcTclCmd(cmd_name, client_data)
{
  addOption(new ecc::TclStringListOption("objects", 1));
  addOption(new ecc::TclStringOption("enable", 1));
}

unsigned TclSetSizeOnly::exec()
{
  ecc::TclOption* object_option = getOptionOrArg("objects");
  if (object_option == nullptr || !object_option->is_set_val()) {
    throw std::invalid_argument("set_size_only requires an object collection");
  }
  Database& database = STADM.getDatabase();
  const bool enabled = parseEnableFlag(*this, "set_size_only");
  const auto insts = resolveSizeOnlyTargets(interpreter(), database, getOptionObjects("objects"));
  auto& sdc = database.sdc();
  for (const auto& inst : insts) {
    if (enabled) {
      sdc.sizeOnlyInsts().insert(inst);
    } else {
      sdc.sizeOnlyInsts().erase(inst);
    }
    addAppliedTo("cell", inst, enabled ? "inserted" : "erased");
  }
  return 1;
}

}  // namespace ista::sdc
