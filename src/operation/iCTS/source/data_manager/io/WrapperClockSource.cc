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
/**
 * @file WrapperClockSource.cc
 * @brief Physical and Liberty facts for existing clock source cells.
 */
#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "IdbCellMaster.h"
#include "IdbDesign.h"
#include "IdbInstance.h"
#include "IdbLayout.h"
#include "IdbNet.h"
#include "IdbPins.h"
#include "IdbSite.h"
#include "IdbTerm.h"
#include "Wrapper.hh"
#include "adapter/fast_sta/liberty_model/FastSTACondition.hh"
#include "design/Design.hh"
#include "liberty/Lib.hh"

namespace icts {
namespace {

auto signalTerm(idb::IdbTerm* term) -> bool
{
  return term != nullptr && term->get_type() != idb::IdbConnectType::kPower && term->get_type() != idb::IdbConnectType::kGround;
}

auto hasRouting(idb::IdbNet* net) -> bool
{
  return net != nullptr
         && (net->has_special_wires() || net->has_unmodeled_def_routing()
             || (net->get_wire_list() != nullptr && !net->get_wire_list()->get_wire_list().empty()));
}

auto pinName(idb::IdbPin& pin) -> std::string
{
  auto* inst = pin.get_instance();
  return inst == nullptr ? pin.get_pin_name() : inst->get_name() + "/" + pin.get_pin_name();
}

auto netPins(idb::IdbNet& net) -> std::vector<idb::IdbPin*>
{
  const auto& cells = net.get_instance_pin_list()->get_pin_list();
  const auto& ports = net.get_io_pins()->get_pin_list();
  std::vector<idb::IdbPin*> pins(cells.begin(), cells.end());
  pins.insert(pins.end(), ports.begin(), ports.end());
  return pins;
}

auto lefSignalDirections(idb::IdbCellMaster& master) -> std::map<std::string, idb::IdbConnectDirection>
{
  std::map<std::string, idb::IdbConnectDirection> directions;
  for (auto* pin : master.get_term_list()) {
    if (signalTerm(pin)) {
      directions.emplace(pin->get_name(), pin->get_direction());
    }
  }
  return directions;
}

using PortType = idb::LibPort::LibertyPortType;

auto signalPorts(idb::LibCell& cell) -> std::map<std::string, PortType>
{
  std::map<std::string, PortType> ports;
  for (const auto& port : cell.get_cell_ports()) {
    if (port && port->get_port_type() != PortType::kDefault) {
      ports.emplace(port->get_port_name(), port->get_port_type());
    }
  }
  return ports;
}

auto truthTables(idb::LibCell& cell, const std::map<std::string, PortType>& ports) -> std::optional<std::map<std::string, std::vector<bool>>>
{
  std::vector<std::string> inputs;
  for (const auto& [port, direction] : ports) {
    if (direction == PortType::kInput || direction == PortType::kInOut) {
      inputs.push_back(port);
    }
  }
  if (inputs.size() >= std::numeric_limits<std::size_t>::digits || cell.isSequentialCell() || !cell.get_cell_buses().empty()) {
    return std::nullopt;
  }
  std::map<std::string, std::vector<bool>> tables;
  for (const auto& [port, direction] : ports) {
    if (direction != PortType::kOutput && direction != PortType::kInOut) {
      continue;
    }
    const auto& function = cell.get_cell_port_or_port_bus(port.c_str())->get_func_expr_str();
    if (function.empty()) {
      return std::nullopt;
    }
    auto& table = tables[port];
    const std::size_t count = std::size_t{1} << inputs.size();
    for (std::size_t bits = 0; bits < count; ++bits) {
      const auto value = FastStaCondition::evaluate(function, [&](const std::string& pin) -> std::optional<bool> {
        const auto item = std::ranges::lower_bound(inputs, pin);
        if (item == inputs.end() || *item != pin) {
          return std::nullopt;
        }
        return ((bits >> (item - inputs.begin())) & 1U) != 0U;
      });
      if (value != FastStaLogicValue::kZero && value != FastStaLogicValue::kOne) {
        return std::nullopt;
      }
      table.push_back(value == FastStaLogicValue::kOne);
    }
  }
  return tables;
}

auto arcSenses(idb::LibCell& cell, const std::string& from, const std::string& to)
{
  std::set<idb::LibArc::TimingSense> senses;
  if (const auto group = cell.findLibertyArcSet(from.c_str(), to.c_str()); group) {
    for (const auto& arc : (*group)->get_arcs()) {
      if (arc && arc->isDisableArc() == 0U && arc->isDelayArc() != 0U) {
        senses.insert(arc->get_timing_sense());
      }
    }
  }
  return senses;
}

}  // namespace

auto WrapperCellMasterGeometry::oriented(CellOrientation orientation) const -> std::optional<WrapperCellMasterGeometry>
{
  const auto geometry = OrientClockCellGeometry(footprint, orientation);
  if (!geometry) {
    return std::nullopt;
  }
  WrapperCellMasterGeometry result{.footprint = *geometry, .signal_pin_offsets = {}};
  for (const auto& [name, offset] : signal_pin_offsets) {
    auto pin = footprint;
    pin.input_offset_dbu = offset;
    const auto transformed = OrientClockCellGeometry(pin, orientation);
    if (!transformed) {
      return std::nullopt;
    }
    result.signal_pin_offsets.emplace(name, transformed->input_offset_dbu);
  }
  return result;
}

auto Wrapper::queryCellMasterGeometry(const std::string& master_name) const -> std::optional<WrapperCellMasterGeometry>
{
  if (_idb_layout == nullptr || _idb_layout->get_cell_master_list() == nullptr) {
    return std::nullopt;
  }
  auto* master = _idb_layout->get_cell_master_list()->find_cell_master(master_name);
  if (master == nullptr || master->get_site() == nullptr || master->get_width() == 0U || master->get_height() == 0U
      || master->get_width() > static_cast<unsigned>(std::numeric_limits<int>::max())
      || master->get_height() > static_cast<unsigned>(std::numeric_limits<int>::max())) {
    return std::nullopt;
  }
  const auto width = static_cast<int>(master->get_width());
  const auto height = static_cast<int>(master->get_height());
  WrapperCellMasterGeometry result{.footprint = {.width_dbu = width,
                                                 .height_dbu = height,
                                                 .input_offset_dbu = {0, 0},
                                                 .output_offset_dbu = {0, 0},
                                                 .site_name = master->get_site()->get_name(),
                                                 .symmetry_x = master->is_symmetry_x(),
                                                 .symmetry_y = master->is_symmetry_y(),
                                                 .symmetry_r90 = master->is_symmetry_R90()},
                                   .signal_pin_offsets = {}};
  for (auto* term : master->get_term_list()) {
    if (!signalTerm(term)) {
      continue;
    }
    const auto* box = term->get_bounding_box();
    auto point = term->get_average_position();
    if (box == nullptr || box->get_width() <= 0 || box->get_height() <= 0 || point.get_x() < box->get_low_x() || point.get_x() > box->get_high_x()
        || point.get_y() < box->get_low_y() || point.get_y() > box->get_high_y() || point.get_x() < 0 || point.get_x() > width || point.get_y() < 0
        || point.get_y() > height || !result.signal_pin_offsets.emplace(term->get_name(), Point<int>{point.get_x(), point.get_y()}).second) {
      return std::nullopt;
    }
  }
  return result;
}

auto Wrapper::queryCompatibleMasters(const std::string& master, const std::string& active_input, const std::string& active_output) const
    -> std::vector<std::string>
{
  auto* current = findLibertyCell(master);
  const auto current_geometry = queryCellMasterGeometry(master);
  if (current == nullptr || !current_geometry) {
    return {};
  }
  auto* lef_masters = _idb_layout->get_cell_master_list();
  const auto lef_ports = lefSignalDirections(*lef_masters->find_cell_master(master));
  const auto ports = signalPorts(*current);
  const auto tables = truthTables(*current, ports);
  const auto senses = arcSenses(*current, active_input, active_output);
  if (!tables || tables->empty() || senses.empty() || !ports.contains(active_input) || !ports.contains(active_output)) {
    return {};
  }
  std::vector<std::string> compatible;
  for (const auto& [name, cell] : _lib_cell_by_master) {
    if (cell == nullptr || cell->isDontUse() != 0U || signalPorts(*cell) != ports || arcSenses(*cell, active_input, active_output) != senses) {
      continue;
    }
    const auto geometry = queryCellMasterGeometry(name);
    if (!geometry || lefSignalDirections(*lef_masters->find_cell_master(name)) != lef_ports
        || geometry->footprint.height_dbu != current_geometry->footprint.height_dbu || geometry->footprint.site_name != current_geometry->footprint.site_name
        || geometry->signal_pin_offsets.size() != ports.size()
        || !std::ranges::all_of(ports, [&](const auto& port) -> bool { return geometry->signal_pin_offsets.contains(port.first); })
        || truthTables(*cell, ports) != tables) {
      continue;
    }
    compatible.push_back(name);
  }
  std::ranges::sort(compatible);
  return compatible;
}

auto Wrapper::countClockNetDrivers(const std::string& name) const -> std::size_t
{
  auto* net = _idb_design == nullptr ? nullptr : _idb_design->get_net_list()->find_net(name);
  if (net == nullptr) {
    return 0;
  }
  const auto count = std::ranges::count_if(netPins(*net), [](auto* pin) -> bool {
    return pin != nullptr
           && (pin->is_io_pin() ? pin->is_primary_input()
                                : pin->get_term() != nullptr && pin->get_term()->get_direction() == idb::IdbConnectDirection::kOutput);
  });
  return static_cast<std::size_t>(count);
}

auto Wrapper::hasOnlyClockDesignNetPins(const Design& design, const std::string& name) const -> bool
{
  auto* net = _idb_design == nullptr ? nullptr : _idb_design->get_net_list()->find_net(name);
  const auto* model_net = design.findNet(name);
  return net != nullptr && model_net != nullptr && std::ranges::all_of(netPins(*net), [&](auto* pin) -> bool {
           if (pin == nullptr) {
             return false;
           }
           const auto full_name = pinName(*pin);
           const auto* model_pin = design.findPin(full_name);
           return design.preexisting_clock_edits().absorbsPin(full_name) || (model_pin != nullptr && model_pin->get_net() == model_net);
         });
}

auto Wrapper::hasPreexistingNetRouting(const std::string& name) const -> bool
{
  if (_idb_design == nullptr || _idb_design->get_net_list() == nullptr) {
    return true;
  }
  auto* net = _idb_design->get_net_list()->find_net(name);
  return net == nullptr || hasRouting(net);
}

auto Wrapper::hasSignalTrunk(const std::string& name) const -> bool
{
  auto* nets = _idb_design ? _idb_design->get_net_list() : nullptr;
  auto* net = nets ? nets->find_net(name) : nullptr;
  return net && !net->is_pdn() && net->has_special_wires();
}

auto Wrapper::isPreexistingRoutedNet(const std::string& name) const -> bool
{
  if (_idb_design == nullptr || _idb_design->get_net_list() == nullptr) {
    return false;
  }
  auto* net = _idb_design->get_net_list()->find_net(name);
  // An immutable trunk may receive new branches. Preserve the existing veto
  // for unmodeled routing, fixed ordinary wires and ordinary-only routed nets.
  if (net && !net->is_pdn() && net->has_special_wires() && !net->has_unmodeled_def_routing()) {
    return std::ranges::any_of(net->get_wire_list()->get_wire_list(),
                               [](auto* wire) { return !wire || wire->get_wire_statement() != idb::IdbWiringStatement::kRouted; });
  }
  return hasRouting(net);
}

auto Wrapper::hasPreexistingRoutedInstConnection(const std::string& inst_name) const -> bool
{
  auto* inst = _idb_design == nullptr ? nullptr : _idb_design->get_instance_list()->find_instance(inst_name);
  return inst != nullptr && inst->get_pin_list() != nullptr
         && std::ranges::any_of(inst->get_pin_list()->get_pin_list(), [](auto* pin) -> bool { return pin != nullptr && hasRouting(pin->get_net()); });
}

auto Wrapper::hasNonPgSpecialNetConnection(const std::string& inst_name) const -> bool
{
  if (_idb_design == nullptr || _idb_design->get_instance_list() == nullptr) {
    return true;
  }
  auto* inst = _idb_design->get_instance_list()->find_instance(inst_name);
  if (inst == nullptr || inst->get_pin_list() == nullptr) {
    return true;
  }
  return std::ranges::any_of(inst->get_pin_list()->get_pin_list(), [](auto* pin) -> bool {
    if (pin == nullptr) {
      return false;
    }
    if (pin->get_net() && pin->get_net()->has_special_wires())
      return true;
    auto* special = pin->get_special_net();
    if (special == nullptr) {
      return false;
    }
    const auto type = special->get_connect_type();
    return type != idb::IdbConnectType::kPower && type != idb::IdbConnectType::kGround;
  });
}

auto Wrapper::queryInstInputDriverNet(const std::string& instance, const std::string& port) const -> std::optional<WrapperInputDriverNet>
{
  auto* inst = _idb_design == nullptr ? nullptr : _idb_design->get_instance_list()->find_instance(instance);
  auto* input = inst == nullptr ? nullptr : inst->get_pin_list()->find_pin(port);
  auto* net = input == nullptr ? nullptr : input->get_net();
  auto* driver = net == nullptr ? nullptr : net->get_driving_pin();
  if (driver == nullptr || countClockNetDrivers(net->get_net_name()) != 1U) {
    return std::nullopt;
  }
  auto* upstream = driver->get_instance();
  auto* coordinate = driver->get_average_coordinate();
  auto* input_location = input->get_average_coordinate();
  if (coordinate == nullptr || input_location == nullptr) {
    return std::nullopt;
  }
  WrapperInputDriverNet result{.net_name = net->get_net_name(),
                               .driver_master = upstream == nullptr ? "" : upstream->get_cell_master()->get_name(),
                               .driver_port = driver->get_pin_name(),
                               .driver_input_ports = {},
                               .original_input_location = {input_location->get_x(), input_location->get_y()},
                               .driver_location = {coordinate->get_x(), coordinate->get_y()},
                               .driver_cap_limit_pf = std::nullopt,
                               .driver_slew_limit_ns = std::nullopt,
                               .top_level = driver->is_io_pin()};
  if (auto* cell = findLibertyCell(result.driver_master); cell != nullptr) {
    auto* output = cell->get_cell_port_or_port_bus(result.driver_port.c_str());
    if (output == nullptr) {
      return std::nullopt;
    }
    for (const auto& candidate : cell->get_cell_ports()) {
      if (candidate && (candidate->isInput() != 0U || candidate->isInout() != 0U)
          && !arcSenses(*cell, candidate->get_port_name(), result.driver_port).empty()) {
        result.driver_input_ports.emplace_back(candidate->get_port_name());
      }
    }
    if (const auto cap = output->get_port_cap_limit(idb::AnalysisMode::kMax); cap && *cap > 0.0) {
      result.driver_cap_limit_pf = cap;
    }
    if (const auto slew = output->get_port_slew_limit(idb::AnalysisMode::kMax); slew && *slew > 0.0) {
      result.driver_slew_limit_ns = slew;
    } else if (cell->get_owner_lib() != nullptr) {
      result.driver_slew_limit_ns = cell->get_owner_lib()->get_default_max_transition();
    }
  }
  const auto dbu = queryDbUnit();
  const auto routing = queryConfiguredSignalRoutingAuthority();
  if (!dbu || *dbu <= 0 || !routing.horizontal || !routing.vertical) {
    return std::nullopt;
  }
  for (auto* load : net->get_load_pins()) {
    if (load == input || load == nullptr || load == driver) {
      continue;
    }
    auto* load_inst = load->get_instance();
    if (load_inst != nullptr) {
      const auto cap = queryMasterPinCapacitance(load_inst->get_cell_master()->get_name(), load->get_pin_name());
      if (!cap) {
        return std::nullopt;
      }
      result.other_load_cap_pf += *cap;
    }
    auto* loc = load->get_average_coordinate();
    result.other_wire_cap_pf += (std::abs(static_cast<double>(loc->get_x()) - coordinate->get_x()) * routing.horizontal->capacitance_pf_per_um
                                 + std::abs(static_cast<double>(loc->get_y()) - coordinate->get_y()) * routing.vertical->capacitance_pf_per_um)
                                / *dbu;
  }
  return result;
}

}  // namespace icts
