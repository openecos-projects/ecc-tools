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
#include <mutex>
#include <optional>
#include <ranges>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include "Logger.hh"
#include "CtsDesignSource.hh"
#include "adapter/fast_sta/liberty_model/FastSTACondition.hh"
#include "config/Config.hh"
#include "design/Design.hh"
#include "liberty/Lib.hh"

namespace icts {
namespace {

auto lefSignalDirections(const ClockMaster& master) -> std::map<std::string, int>
{
  std::map<std::string, int> directions;
  for (const auto& [name, pin] : master.pins) {
    if (pin.signal) {
      directions.emplace(name, pin.direction);
    }
  }
  return directions;
}

using PortType = eccdb::LibPort::LibertyPortType;

auto signalPorts(eccdb::LibCell& cell) -> std::map<std::string, PortType>
{
  std::map<std::string, PortType> ports;
  for (const auto& port : cell.get_cell_ports()) {
    if (port && port->get_port_type() != PortType::kDefault) {
      ports.emplace(port->get_port_name(), port->get_port_type());
    }
  }
  return ports;
}

auto truthTables(eccdb::LibCell& cell, const std::map<std::string, PortType>& ports) -> std::optional<std::map<std::string, std::vector<bool>>>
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

auto arcSenses(eccdb::LibCell& cell, const std::string& from, const std::string& to)
{
  std::set<eccdb::LibArc::TimingSense> senses;
  if (const auto group = cell.findLibertyArcSet(from.c_str(), to.c_str()); group) {
    for (const auto& arc : (*group)->get_arcs()) {
      if (arc && arc->isDisableArc() == 0U && arc->isDelayArc() != 0U) {
        senses.insert(arc->get_timing_sense());
      }
    }
  }
  return senses;
}

auto portRoles(eccdb::LibCell& cell)
{
  using Role = std::tuple<bool, bool, bool, bool, bool, std::string, std::string, std::string>;
  std::map<std::string, Role> roles;
  for (const auto& port : cell.get_cell_ports()) {
    if (port) {
      roles.emplace(port->get_port_name(),
                    Role{port->isClock(), port->get_clock_gate_clock_pin(), port->get_clock_gate_enable_pin(), port->get_clock_gate_test_pin(),
                         port->get_clock_gate_out_pin(), port->get_related_power_pin(), port->get_related_ground_pin(), port->get_three_state_expr_str()});
    }
  }
  return roles;
}

auto timingSignature(eccdb::LibCell& cell)
{
  using Arc = std::tuple<std::string, std::string, eccdb::LibArc::TimingType, eccdb::LibArc::TimingSense, std::string, std::string>;
  std::multiset<Arc> signature;
  for (const auto& set : cell.get_cell_arcs()) {
    for (const auto& arc : set->get_arcs()) {
      if (arc && arc->isDisableArc() == 0U) {
        signature.emplace(arc->get_src_port(), arc->get_snk_port(), arc->get_timing_type(), arc->get_timing_sense(), arc->get_when(), arc->get_sdf_cond());
      }
    }
  }
  return signature;
}

auto sameIntegratedGateBehavior(eccdb::LibCell& current, eccdb::LibCell& candidate) -> bool
{
  const auto& state = current.get_sequentials();
  const auto& replacement = candidate.get_sequentials();
  return current.get_clock_gating_integrated_cell() == candidate.get_clock_gating_integrated_cell() && state.size() == replacement.size()
         && std::ranges::equal(state, replacement,
                               [](const auto& lhs, const auto& rhs) -> bool {
                                 return std::tie(lhs.is_latch, lhs.state_variables, lhs.attributes)
                                        == std::tie(rhs.is_latch, rhs.state_variables, rhs.attributes);
                               })
         && std::ranges::all_of(current.get_cell_ports(), [&](const auto& port) -> bool {
              auto* other = candidate.get_cell_port_or_port_bus(port->get_port_name());
              return other != nullptr && port->get_func_expr_str() == other->get_func_expr_str() && (!port->isOutput() || !port->get_func_expr_str().empty());
            });
}

using PinShape = std::tuple<std::string, int, int, int, int>;

auto boundaryRailSignature(const std::multiset<PinShape>& shapes, int width) -> std::multiset<PinShape>
{
  std::multiset<PinShape> rails;
  for (const auto& [layer, xmin, ymin, xmax, ymax] : shapes) {
    if (xmin <= 0 && xmax >= width) {
      rails.emplace(layer, xmin, ymin, xmax - width, ymax);
    }
  }
  return rails;
}

auto pgPinCompatible(const std::multiset<PinShape>& original, const std::multiset<PinShape>& replacement, int original_width, int replacement_width, int height)
    -> bool
{
  const auto rails = boundaryRailSignature(original, original_width);
  if (rails.empty() || rails != boundaryRailSignature(replacement, replacement_width)) {
    return false;
  }
  // Preserve the whole boundary contact on its LEF layer. Interior taps can
  // differ in size if the portion touching the boundary stays within the rail.
  const auto covered = [&](const auto& shapes, int width) {
    return std::ranges::all_of(shapes, [&](const PinShape& shape) {
      const auto& [layer, xmin, ymin, xmax, ymax] = shape;
      if (xmin <= 0 && xmax >= width) {
        return true;
      }
      if (xmin <= 0 || xmax >= width) {
        return false;
      }
      if (ymin > 0 && ymax < height) {
        return true;
      }
      return std::ranges::any_of(rails, [&](const PinShape& rail) {
        const auto& [rail_layer, rail_xmin, rail_ymin, rail_xmax, rail_ymax] = rail;
        return layer == rail_layer && rail_xmin <= xmin && rail_xmax + width >= xmax && (ymin > 0 || (rail_ymin <= ymin && rail_ymax >= 0))
               && (ymax < height || (rail_ymin <= height && rail_ymax >= ymax));
      });
    });
  };
  return covered(original, original_width) && covered(replacement, replacement_width);
}

auto compatibleLefPins(const ClockMaster& current, const ClockMaster& candidate) -> bool
{
  if (!current.core || !candidate.core || current.pins.size() != candidate.pins.size()) {
    return false;
  }
  for (const auto& [name, pin] : current.pins) {
    const auto other = candidate.pins.find(name);
    if (other == candidate.pins.end() || pin.direction != other->second.direction || pin.use != other->second.use) {
      return false;
    }
    const auto& original = pin.shapes;
    const auto& replacement = other->second.shapes;
    if (!original || !replacement) {
      return false;
    }
    if (!pin.signal) {
      if (original != replacement
          && !pgPinCompatible(*original, *replacement, current.width, candidate.width,
                              current.height)) {
        return false;
      }
      continue;
    }
    // A LEF pin's arithmetic centroid can fall between valid rectangles.
    // The physical route is evaluated with the individual pin shapes.
    const auto inside = [](const auto& shapes, const ClockMaster& master) -> bool {
      return std::ranges::all_of(shapes, [&](const auto& shape) {
        const auto& [layer, xmin, ymin, xmax, ymax] = shape;
        return xmin >= 0 && ymin >= 0 && xmax <= master.width && ymax <= master.height;
      });
    };
    if (!inside(*original, current) || !inside(*replacement, candidate)) {
      return false;
    }
  }
  return true;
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

auto Wrapper::hasClockDelayArc(eccdb::LibCell& cell, const std::string& from, const std::string& to) -> bool
{
  return !arcSenses(cell, from, to).empty();
}

auto Wrapper::queryCompatibleMasters(const std::string& master, const std::string& active_input, const std::string& active_output) const
    -> std::vector<std::string>
{
  auto* current = findLibertyCell(master);
  const auto current_geometry = queryCellMasterGeometry(master);
  if (current == nullptr || !current_geometry) {
    return {};
  }
  const auto lef_master = _source->clockMaster(master);
  if (!lef_master) {
    return {};
  }
  const auto lef_ports = lefSignalDirections(*lef_master);
  const auto ports = signalPorts(*current);
  const auto tables = truthTables(*current, ports);
  const auto senses = arcSenses(*current, active_input, active_output);
  if (!tables || tables->empty() || senses.empty() || !ports.contains(active_input) || !ports.contains(active_output)) {
    return {};
  }
  std::vector<std::string> compatible;
  for (const auto& name : _source->clockMasterNames()) {
    auto* cell = findLibertyCell(name);
    if (cell == nullptr || cell->isDontUse() != 0U || signalPorts(*cell) != ports || arcSenses(*cell, active_input, active_output) != senses) {
      continue;
    }
    const auto geometry = queryCellMasterGeometry(name);
    const auto candidate = _source->clockMaster(name);
    if (!geometry || !candidate || lefSignalDirections(*candidate) != lef_ports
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

auto Wrapper::queryCombinationalClockGate(const std::string& master, const std::string& clock_port, const std::string& output_port) const
    -> std::optional<WrapperCombinationalClockGate>
{
  auto* cell = findLibertyCell(master);
  if (cell == nullptr || cell->isICG()) {
    return std::nullopt;
  }
  const auto ports = signalPorts(*cell);
  constexpr std::size_t signal_pin_count = 2U + 1U;  // Clock, enable, and gated output.
  if (ports.size() != signal_pin_count || !ports.contains(clock_port) || !ports.contains(output_port) || ports.at(clock_port) != PortType::kInput
      || ports.at(output_port) != PortType::kOutput) {
    return std::nullopt;
  }
  const auto control = std::ranges::find_if(ports, [&](const auto& port) -> bool { return port.first != clock_port && port.second == PortType::kInput; });
  const auto tables = truthTables(*cell, ports);
  if (control == ports.end() || !tables || !tables->contains(output_port)) {
    return std::nullopt;
  }
  const auto& table = tables->at(output_port);
  // An AND/OR family gate has exactly one exceptional output state. The
  // clock level of that state identifies the active pulse, even for an inverter.
  const auto highs = std::ranges::count(table, true);
  if (highs != 1 && highs != std::ssize(table) - 1) {
    return std::nullopt;
  }
  const auto state = std::ranges::find(table, highs == 1) - table.begin();
  const bool low_bit = (state & 1) != 0;
  const bool high_bit = (state >> 1) != 0;
  const bool clock_first = clock_port < control->first;
  return WrapperCombinationalClockGate{
      .control_port = control->first, .active_clock_level = clock_first ? low_bit : high_bit, .active_control_level = clock_first ? high_bit : low_bit};
}

auto Wrapper::queryIntegratedClockGateControls(const std::string& master, const std::string& clock_port, const std::string& output_port) const
    -> std::optional<std::vector<std::string>>
{
  auto* cell = findLibertyCell(master);
  if (cell == nullptr || !cell->isICG() || cell->has_unmodeled_resize_semantics()) {
    return std::nullopt;
  }
  auto* clock = cell->get_cell_port_or_port_bus(clock_port.c_str());
  auto* output = cell->get_cell_port_or_port_bus(output_port.c_str());
  if (clock == nullptr || output == nullptr || !clock->get_clock_gate_clock_pin() || !output->get_clock_gate_out_pin()) {
    return std::nullopt;
  }
  std::vector<std::string> controls;
  for (const auto& port : cell->get_cell_ports()) {
    if (port->get_clock_gate_enable_pin() || port->get_clock_gate_test_pin()) {
      controls.emplace_back(port->get_port_name());
    } else if (port->isInput() && port.get() != clock) {
      return std::nullopt;
    }
  }
  return controls.empty() ? std::nullopt : std::optional{std::move(controls)};
}

auto Wrapper::queryClockResizeMasters(const std::string& master, const std::string& active_input, const std::string& active_output) const
    -> std::vector<std::string>
{
  {
    const std::scoped_lock guard(_liberty_cache_mutex);
    const auto cached = _resize_candidates.find({master, active_input, active_output});
    if (cached != _resize_candidates.end()) {
      return cached->second;
    }
  }
  return resolveClockResizeMasters(master, active_input, active_output);
}

void Wrapper::preloadClockResizeMasters(std::span<const PreexistingInstEdit> edits) const
{
  // Liberty is loaded by the caller before binding this session. Prepare each
  // candidate set once, before parallel reads of the immutable technology.
  for (const auto& edit : edits) {
    const ResizeKey key{edit.original_master, edit.resize_input, edit.resize_output};
    {
      const std::scoped_lock guard(_liberty_cache_mutex);
      if (_resize_candidates.contains(key)) {
        continue;
      }
    }
    auto candidates = resolveClockResizeMasters(edit.original_master, edit.resize_input, edit.resize_output);
    const std::scoped_lock guard(_liberty_cache_mutex);
    _resize_candidates.emplace(key, std::move(candidates));
  }
}

auto Wrapper::resolveClockResizeMasters(const std::string& master, const std::string& active_input, const std::string& active_output) const
    -> std::vector<std::string>
{
  auto* current = findLibertyCell(master);
  const auto footprint = queryCellMasterGeometry(master);
  if (current == nullptr || !footprint || current->has_unmodeled_resize_semantics() || !current->get_cell_buses().empty()) {
    return {};
  }
  const auto ports = signalPorts(*current);
  const auto roles = portRoles(*current);
  const auto signature = timingSignature(*current);
  const auto senses = arcSenses(*current, active_input, active_output);
  const auto tables = current->isICG() ? std::nullopt : truthTables(*current, ports);
  if (senses.empty() || signature.empty() || (!current->isICG() && (!tables || tables->empty()))) {
    return {};
  }

  const auto original_lef = _source->clockMaster(master);
  if (!original_lef) {
    return {};
  }
  const auto directions = lefSignalDirections(*original_lef);
  auto* original_library = current->get_owner_lib();
  const auto same_library = [&](eccdb::LibLibrary* library) {
    return library == original_library
           || (library != nullptr && original_library != nullptr && std::string_view(library->get_file_name()) == original_library->get_file_name()
               && std::string_view(library->get_lib_name()) == original_library->get_lib_name());
  };
  const auto same_operating_corner = [&](eccdb::LibLibrary* library) {
    return same_library(library)
           || (library != nullptr && original_library != nullptr && original_library->get_nom_process() && original_library->get_nom_temperature()
               && original_library->get_nom_voltage() > 0.0 && library->get_nom_process() == original_library->get_nom_process()
               && library->get_nom_temperature() == original_library->get_nom_temperature()
               && library->get_nom_voltage() == original_library->get_nom_voltage());
  };
  std::vector<std::string> physical_candidates;
  std::map<std::string, std::size_t> liberty_rejections;
  for (const auto& name : _source->clockMasterNames()) {
    const auto lef = _source->clockMaster(name);
    if (!lef || name == master || lefSignalDirections(*lef) != directions) {
      continue;
    }
    const auto geometry = queryCellMasterGeometry(name);
    if (!geometry || geometry->footprint.site_name != footprint->footprint.site_name || geometry->footprint.height_dbu != footprint->footprint.height_dbu
        || geometry->footprint.symmetry_x != footprint->footprint.symmetry_x || geometry->footprint.symmetry_y != footprint->footprint.symmetry_y
        || geometry->footprint.symmetry_r90 != footprint->footprint.symmetry_r90 || !compatibleLefPins(*original_lef, *lef)
        || geometry->signal_pin_offsets.size() != ports.size()) {
      continue;
    }
    physical_candidates.push_back(name);
  }
  std::vector<std::string> compatible;
  for (const auto& name : physical_candidates) {
    auto* cell = findLibertyCell(name);
    if (cell == nullptr) {
      ++liberty_rejections["missing_liberty_cell"];
      continue;
    }
    if (cell->isDontUse()) {
      ++liberty_rejections["dont_use"];
      continue;
    }
    if (cell->has_unmodeled_resize_semantics() || !cell->get_cell_buses().empty()) {
      ++liberty_rejections["unmodeled_semantics"];
      continue;
    }
    if (!same_operating_corner(cell->get_owner_lib())) {
      ++liberty_rejections["different_operating_corner"];
      continue;
    }
    if (cell->get_cell_footprint() != current->get_cell_footprint() || cell->get_threshold_voltage_group() != current->get_threshold_voltage_group()) {
      ++liberty_rejections["liberty_footprint"];
      continue;
    }
    if (cell->get_supply_pins() != current->get_supply_pins()) {
      ++liberty_rejections["supply_pins"];
      continue;
    }
    if (signalPorts(*cell) != ports || portRoles(*cell) != roles || timingSignature(*cell) != signature || cell->isICG() != current->isICG()) {
      ++liberty_rejections["pin_roles_or_timing_signature"];
      continue;
    }
    if (current->isICG() ? !sameIntegratedGateBehavior(*current, *cell)
                         : (arcSenses(*cell, active_input, active_output) != senses || truthTables(*cell, ports) != tables)) {
      continue;
    }
    const auto geometry = queryCellMasterGeometry(name);
    const auto characterized = std::ranges::all_of(ports, [&](const auto& entry) -> bool {
      const auto& [port, direction] = entry;
      if (!geometry->signal_pin_offsets.contains(port) || !queryLibertyElectricalPin(name, port).max_slew_ns) {
        return false;
      }
      if (direction == PortType::kOutput) {
        return queryLibertyElectricalPin(name, port).max_cap_pf.has_value();
      }
      if (direction != PortType::kInput) {
        return false;
      }
      Inst inst("", name, InstType::kUnknown, {0, 0});
      const Pin pin(port, PinType::kIn, {0, 0}, &inst);
      for (const bool early : {true, false}) {
        for (const auto edge : {WrapperTimingTransition::kRise, WrapperTimingTransition::kFall}) {
          if (!queryPinCapacitance(&pin, early, edge)) {
            return false;
          }
        }
      }
      return true;
    });
    if (characterized) {
      compatible.push_back(name);
    }
  }
  std::ranges::sort(compatible,
                    [&](const auto& lhs, const auto& rhs) -> bool { return std::pair{queryCellAreaUm2(lhs), lhs} < std::pair{queryCellAreaUm2(rhs), rhs}; });
  return compatible;
}

}  // namespace icts
