// SPDX-License-Identifier: MulanPSL-2.0
#include "network/LinkNetwork.hpp"

#include <algorithm>
#include <map>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ista {
void LinkNetwork::link()
{
  linkInstancePins();
  linkNets();
  linkInstances();
  _network.markChanged();
}

void LinkNetwork::linkInstancePins()
{
  for (std::pair<const std::string, Instance>& instance_pair : _network.instances()) {
    instance_pair.second.get_pin_name_list().clear();
  }

  for (std::pair<const std::string, Pin>& pin_pair : _network.pins()) {
    Pin& pin = pin_pair.second;
    if (!isInstancePin(pin)) {
      continue;
    }

    _network.instances()[pin.get_instance_name(_network.strings())].get_pin_name_list().push_back(pin_pair.first);
  }
}

void LinkNetwork::linkInstances()
{
  for (std::pair<const std::string, Instance>& instance_pair : _network.instances()) {
    linkInstance(instance_pair.second);
  }
}

void LinkNetwork::linkInstance(Instance& instance)
{
  std::map<std::string, LibertyCell>& timing_cell_map = _liberty.get_cell_map();
  if (timing_cell_map.count(instance.get_cell_name()) == 0) {
    return;
  }

  LibertyCell& timing_cell = timing_cell_map[instance.get_cell_name()];
  instance.set_is_sequential(timing_cell.get_is_sequential());
  instance.set_is_clock_gating(timing_cell.get_is_clock_gating());
  instance.set_has_clear_arc(timing_cell.get_has_clear_arc());
  instance.set_has_preset_arc(timing_cell.get_has_preset_arc());
  instance.clearSequentialPorts();
  TimingCellArc* clock_to_q_arc = findClockToQArc(instance, timing_cell);
  if (clock_to_q_arc != nullptr) {
    instance.set_output_pin_name(instancePinName(instance, clock_to_q_arc->get_sink_port()));
    instance.set_clock_to_q_delay(clock_to_q_arc->get_delay());
    if (_copy_timing_tables) {
      instance.set_clock_to_q_arc(*clock_to_q_arc);
    }
  } else {
    instance.set_output_pin_name(findOutputPinName(instance, timing_cell));
  }
  instance.get_check_arc_list().clear();
  for (TimingCheckArc& timing_check_arc : timing_cell.get_check_arc_list()) {
    instance.get_check_arc_list().push_back(instanceCheck(instance, timing_check_arc));
  }

  TimingCheckArc* representative_check_arc = nullptr;
  for (TimingCheckArc& timing_check_arc : timing_cell.get_check_arc_list()) {
    if (representative_check_arc == nullptr || timing_check_arc.get_check_type() == TimingCheckType::kSetup) {
      representative_check_arc = &timing_check_arc;
    }
    if (timing_check_arc.get_check_type() == TimingCheckType::kSetup) {
      break;
    }
  }
  if (representative_check_arc != nullptr) {
    instance.set_clock_pin_name(instancePinName(instance, representative_check_arc->get_clock_port()));
    instance.set_data_pin_name(instancePinName(instance, representative_check_arc->get_data_port()));
  }

  if (timing_cell.get_is_sequential() || timing_cell.get_is_clock_gating()) {
    std::vector<std::string> clock_port_names;
    for (auto& [port_name, timing_cell_port] : timing_cell.get_port_map()) {
      if (timing_cell_port.get_is_clock()) {
        appendUnique(clock_port_names, port_name);
      }
    }
    for (TimingCheckArc& timing_check_arc : timing_cell.get_check_arc_list()) {
      if (!timing_check_arc.get_clock_port().empty()) {
        appendUnique(clock_port_names, timing_check_arc.get_clock_port());
      }
    }
    for (TimingCellArc& timing_cell_arc : timing_cell.get_cell_arc_list()) {
      if (timing_cell_arc.get_is_clock_arc() && !timing_cell_arc.get_source_port().empty()) {
        appendUnique(clock_port_names, timing_cell_arc.get_source_port());
      }
    }

    for (std::string& clock_port_name : clock_port_names) {
      SequentialClockPort seq_port;
      seq_port.clock_pin = instancePinName(instance, clock_port_name);

      TimingCellArc* first_port_arc = nullptr;
      TimingCellArc* connected_port_arc = nullptr;
      for (TimingCellArc& timing_cell_arc : timing_cell.get_cell_arc_list()) {
        if (!timing_cell_arc.get_is_clock_arc() || timing_cell_arc.get_source_port() != clock_port_name) {
          continue;
        }
        const std::string sink_pin = instancePinName(instance, timing_cell_arc.get_sink_port());
        instance.addSequentialOutputPin(sink_pin, seq_port.clock_pin);
        if (first_port_arc == nullptr) {
          first_port_arc = &timing_cell_arc;
        }
        if (connected_port_arc == nullptr) {
          const auto pin = _network.pins().find(sink_pin);
          if (pin != _network.pins().end() && !pin->second.get_net_name(_network.strings()).empty()) {
            connected_port_arc = &timing_cell_arc;
          }
        }
      }
      TimingCellArc* selected_arc = connected_port_arc != nullptr ? connected_port_arc : first_port_arc;
      if (selected_arc != nullptr) {
        seq_port.output_pin = instancePinName(instance, selected_arc->get_sink_port());
        if (!selected_arc->get_timing_arc_list().empty()
            && selected_arc->get_timing_arc_list().front().get_trigger_trans_type() != TransType::kNone) {
          seq_port.trigger_trans = selected_arc->get_timing_arc_list().front().get_trigger_trans_type();
        }
        if (_copy_timing_tables) {
          seq_port.clock_to_q_arc = *selected_arc;
        }
      }

      TimingCheckArc* port_check = nullptr;
      for (TimingCheckArc& timing_check_arc : timing_cell.get_check_arc_list()) {
        if (timing_check_arc.get_clock_port() != clock_port_name) {
          continue;
        }
        if (port_check == nullptr || timing_check_arc.get_check_type() == TimingCheckType::kSetup) {
          port_check = &timing_check_arc;
        }
        if (timing_check_arc.get_check_type() == TimingCheckType::kSetup) {
          break;
        }
      }
      if (port_check != nullptr) {
        seq_port.data_pin = instancePinName(instance, port_check->get_data_port());
        if (selected_arc == nullptr && port_check->get_clock_trans_type() != TransType::kNone) {
          seq_port.trigger_trans = port_check->get_clock_trans_type();
        }
      }
      instance.addSequentialClockPort(std::move(seq_port));
    }

    if (instance.get_clock_pin_name().empty() && !instance.get_clock_ports().empty()) {
      instance.set_clock_pin_name(instance.get_clock_ports().front().clock_pin);
    }
  }
}

TimingCheckArc LinkNetwork::instanceCheck(Instance& instance, TimingCheckArc& timing_check_arc)
{
  TimingCheckArc instance_timing_check_arc;
  instance_timing_check_arc.set_clock_port(instancePinName(instance, timing_check_arc.get_clock_port()));
  instance_timing_check_arc.set_data_port(instancePinName(instance, timing_check_arc.get_data_port()));
  instance_timing_check_arc.set_check_type(timing_check_arc.get_check_type());
  instance_timing_check_arc.set_check_time(timing_check_arc.get_check_time());
  if (_copy_timing_tables) {
    instance_timing_check_arc.set_timing_arc_list(timing_check_arc.get_timing_arc_list());
  }
  instance_timing_check_arc.set_clock_trans_type(timing_check_arc.get_clock_trans_type());
  return instance_timing_check_arc;
}

TimingCellArc* LinkNetwork::findClockToQArc(Instance& instance, LibertyCell& timing_cell)
{
  TimingCellArc* first_clock_arc = nullptr;
  for (TimingCellArc& timing_cell_arc : timing_cell.get_cell_arc_list()) {
    if (!timing_cell_arc.get_is_clock_arc())
      continue;
    if (first_clock_arc == nullptr)
      first_clock_arc = &timing_cell_arc;
    const std::string sink_pin = instancePinName(instance, timing_cell_arc.get_sink_port());
    const auto pin = _network.pins().find(sink_pin);
    // A sequential master can expose both Q and QN.  The DEF may connect only
    // one of them; bind the clock-to-output metadata to that physical output
    // instead of whichever Liberty arc happens to be listed first.
    if (pin != _network.pins().end() && !pin->second.get_net_name(_network.strings()).empty())
      return &timing_cell_arc;
  }
  return first_clock_arc;
}

std::string LinkNetwork::instancePinName(Instance& instance, std::string& port_name)
{
  return instance.get_instance_name() + ":" + port_name;
}

std::string LinkNetwork::findOutputPinName(Instance& instance, LibertyCell& timing_cell)
{
  for (auto& [port_name, timing_cell_port] : timing_cell.get_port_map()) {
    if (timing_cell_port.get_is_output() && !timing_cell_port.get_is_clock()) {
      return instancePinName(instance, timing_cell_port.get_port_name());
    }
  }
  return "";
}

bool LinkNetwork::isInstancePin(Pin& pin)
{
  return !pin.get_is_port();
}

void LinkNetwork::appendUnique(std::vector<std::string>& list, const std::string& value)
{
  if (std::find(list.begin(), list.end(), value) == list.end()) {
    list.push_back(value);
  }
}

void LinkNetwork::linkNets()
{
  for (std::pair<const std::string, Pin>& pin_pair : _network.pins()) {
    pin_pair.second.set_net_name(_network.strings(), "");
  }

  for (std::pair<const std::string, Net>& net_pair : _network.nets()) {
    linkNet(net_pair.first, net_pair.second);
  }
}

void LinkNetwork::linkNet(const std::string& net_name, Net& net)
{
  net.get_driver_pin().clear();
  net.get_driver_pin_list().clear();
  net.get_load_pin_list().clear();

  const auto high_fanout = net.get_pin_name_list().size() >= 64U;
  std::unordered_set<std::string_view> seen;
  if (high_fanout) {
    seen.reserve(net.get_pin_name_list().size());
    net.get_load_pin_list().reserve(net.get_pin_name_list().size());
  }
  for (std::string& pin_name : net.get_pin_name_list()) {
    if (high_fanout && !seen.insert(pin_name).second) {
      continue;
    }
    Pin& pin = _network.pins()[pin_name];
    pin.set_net_name(_network.strings(), net_name);
    if (high_fanout) {
      net.get_load_pin_list().push_back(pin_name);
    } else {
      appendUnique(net.get_load_pin_list(), pin_name);
    }
  }
}
}  // namespace ista
