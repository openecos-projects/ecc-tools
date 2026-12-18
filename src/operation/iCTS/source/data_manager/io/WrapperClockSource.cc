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
#include <ranges>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include "IdbCellMaster.h"
#include "IdbDesign.h"
#include "IdbInstance.h"
#include "IdbLayout.h"
#include "IdbNet.h"
#include "IdbPins.h"
#include "IdbSite.h"
#include "IdbSpecialNet.h"
#include "IdbTerm.h"
#include "Logger.hh"
#include "Wrapper.hh"
#include "adapter/fast_sta/liberty_model/FastSTACondition.hh"
#include "config/Config.hh"
#include "design/Design.hh"
#include "idm.h"
#include "liberty/Lib.hh"

namespace icts {
namespace {

auto signalTerm(idb::IdbTerm* term) -> bool
{
  return term != nullptr && term->get_type() != idb::IdbConnectType::kPower && term->get_type() != idb::IdbConnectType::kGround;
}

auto hasRouting(idb::IdbNet* net) -> bool
{
  return net != nullptr && (net->has_special_wires() || net->has_unmodeled_def_routing() || !net->wires().empty());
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

auto portRoles(idb::LibCell& cell)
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

auto timingSignature(idb::LibCell& cell)
{
  using Arc = std::tuple<std::string, std::string, idb::LibArc::TimingType, idb::LibArc::TimingSense, std::string, std::string>;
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

auto sameIntegratedGateBehavior(idb::LibCell& current, idb::LibCell& candidate) -> bool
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

auto pinShapes(idb::IdbTerm& term) -> std::optional<std::multiset<PinShape>>
{
  std::multiset<PinShape> shapes;
  for (auto* port : term.get_port_list()) {
    if (port == nullptr || !port->get_via_list().empty()) {
      return std::nullopt;
    }
    for (auto* shape : port->get_layer_shape()) {
      if (shape == nullptr || !shape->is_rect() || shape->get_layer() == nullptr) {
        return std::nullopt;
      }
      for (auto* rect : shape->get_rect_list()) {
        if (rect == nullptr || rect->get_width() <= 0 || rect->get_height() <= 0) {
          return std::nullopt;
        }
        shapes.emplace(shape->get_layer()->get_name(), rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y());
      }
    }
  }
  return shapes.empty() ? std::nullopt : std::optional{std::move(shapes)};
}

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

auto compatibleLefPins(idb::IdbCellMaster& current, idb::IdbCellMaster& candidate) -> bool
{
  if (!current.is_core() || !candidate.is_core() || current.get_term_list().size() != candidate.get_term_list().size()) {
    return false;
  }
  for (auto* pin : current.get_term_list()) {
    auto* other = candidate.findTerm(pin->get_name());
    if (other == nullptr || pin->get_direction() != other->get_direction() || pin->get_type() != other->get_type()) {
      return false;
    }
    const auto original = pinShapes(*pin);
    const auto replacement = pinShapes(*other);
    if (!original || !replacement) {
      return false;
    }
    if (!signalTerm(pin)) {
      if (original != replacement
          && !pgPinCompatible(*original, *replacement, static_cast<int>(current.get_width()), static_cast<int>(candidate.get_width()),
                              static_cast<int>(current.get_height()))) {
        return false;
      }
      continue;
    }
    // A LEF pin's arithmetic centroid can fall between valid rectangles.
    // The physical route is evaluated with the individual pin shapes.
    const auto inside = [](const auto& shapes, const idb::IdbCellMaster& master) -> bool {
      return std::ranges::all_of(shapes, [&](const auto& shape) {
        const auto& [layer, xmin, ymin, xmax, ymax] = shape;
        return xmin >= 0 && ymin >= 0 && xmax <= static_cast<int>(master.get_width()) && ymax <= static_cast<int>(master.get_height());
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

auto Wrapper::clockLibertyMasters(const Config& config) const -> std::set<std::string>
{
  const auto& buffers = config.get_buffer_types();
  std::set<std::string> masters(buffers.begin(), buffers.end());
  if (_idb_design == nullptr || _idb_layout == nullptr) {
    return {};
  }
  std::set<idb::IdbCellMaster*> instantiated;
  for (auto* instance : _idb_design->get_instance_list()->get_instance_list()) {
    if (instance != nullptr && instance->get_cell_master() != nullptr) {
      instantiated.insert(instance->get_cell_master());
    }
  }
  for (auto* master : instantiated) {
    masters.insert(master->get_name());
  }
  return masters;
}

void Wrapper::loadClockReplacementMasters(const std::set<std::string>& reference_masters) const
{
  // The live graph and SDC need only instantiated and explicitly configured
  // masters. A real clock edit can request its entire compatible LEF family.
  if (_clock_liberty_generation == nullptr || _clock_liberty_generation != _liberty_generation) {
    return;
  }
  auto* masters = _idb_layout->get_cell_master_list();
  decltype(_loaded_replacement_signatures) signatures;
  for (const auto& name : reference_masters) {
    if (auto* master = masters->find_cell_master(name); master != nullptr) {
      auto signature = lefSignalDirections(*master);
      if (!_loaded_replacement_signatures.contains(signature)) {
        signatures.insert(std::move(signature));
      }
    }
  }
  if (signatures.empty()) {
    return;
  }
  std::set<std::string> missing;
  for (auto* candidate : _idb_layout->get_cell_master_list()->get_cell_master()) {
    if (candidate != nullptr && !_lib_cell_by_master.contains(candidate->get_name()) && !_requested_clock_replacement_masters.contains(candidate->get_name())
        && signatures.contains(lefSignalDirections(*candidate))) {
      missing.insert(candidate->get_name());
    }
  }
  loadMissingClockMasters(missing);
  _loaded_replacement_signatures.merge(signatures);
}

void Wrapper::loadMissingClockMasters(const std::set<std::string>& missing) const
{
  if (missing.empty() || _clock_liberty_generation == nullptr || _clock_liberty_generation != _liberty_generation) {
    return;
  }
  const auto& paths = _clock_liberty_generation->get_paths();
  const auto& libraries = _clock_liberty_generation->get_libraries();
  std::vector<std::string> selected_paths;
  for (std::size_t i = 0; i < paths.size(); ++i) {
    if (libraries[i] != nullptr && std::ranges::any_of(missing, [&](const auto& name) { return libraries[i]->declaresCell(name); })) {
      selected_paths.push_back(paths[i]);
    }
  }
  if (selected_paths.empty()) {
    _requested_clock_replacement_masters.insert(missing.begin(), missing.end());
    return;
  }
  auto generation = dmInst->loadLiberty(selected_paths, missing, true);
  if (generation == nullptr) {
    throw std::runtime_error("clock replacement Liberty loading failed");
  }
  _clock_replacement_liberty.push_back(generation);
  for (const auto& library : generation->get_libraries()) {
    if (library != nullptr) {
      for (const auto& cell : library->get_cells()) {
        if (cell != nullptr) {
          _lib_cell_by_master[cell->get_cell_name()] = cell.get();
        }
      }
    }
  }
  _requested_clock_replacement_masters.insert(missing.begin(), missing.end());
  CTSLOG.info(Loc::current(), "Clock replacement Liberty: requested_masters=", missing.size(), ", indexed_cells=", _lib_cell_by_master.size());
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
  loadClockReplacementMasters({master});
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
  return resolveClockResizeMasters(master, active_input, active_output, nullptr);
}

void Wrapper::preloadClockResizeMasters(std::span<const PreexistingInstEdit> edits) const
{
  std::set<std::string> missing;
  for (const auto& edit : edits) {
    resolveClockResizeMasters(edit.original_master, edit.resize_input, edit.resize_output, &missing);
  }
  loadMissingClockMasters(missing);
}

auto Wrapper::resolveClockResizeMasters(const std::string& master, const std::string& active_input, const std::string& active_output,
                                        std::set<std::string>* prefetch) const -> std::vector<std::string>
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

  auto* masters = _idb_layout->get_cell_master_list();
  auto* original_lef = masters->find_cell_master(master);
  const auto directions = lefSignalDirections(*original_lef);
  auto* original_library = current->get_owner_lib();
  const auto same_library = [&](idb::LibLibrary* library) {
    return library == original_library
           || (library != nullptr && original_library != nullptr && std::string_view(library->get_file_name()) == original_library->get_file_name()
               && std::string_view(library->get_lib_name()) == original_library->get_lib_name());
  };
  const auto same_operating_corner = [&](idb::LibLibrary* library) {
    return same_library(library)
           || (library != nullptr && original_library != nullptr && original_library->get_nom_process() && original_library->get_nom_temperature()
               && original_library->get_nom_voltage() > 0.0 && library->get_nom_process() == original_library->get_nom_process()
               && library->get_nom_temperature() == original_library->get_nom_temperature()
               && library->get_nom_voltage() == original_library->get_nom_voltage());
  };
  const auto can_load = [&](const std::string& name) {
    if (_clock_liberty_generation == nullptr || _clock_liberty_generation != _liberty_generation) {
      return false;
    }
    const auto& libraries = _clock_liberty_generation->get_libraries();
    const auto found
        = std::ranges::find_if(libraries | std::views::reverse, [&](const auto& library) { return library != nullptr && library->declaresCell(name); });
    if (found == std::ranges::rend(libraries) || !same_operating_corner(found->get())) {
      return false;
    }
    const auto* header = (*found)->findCellHeader(name);
    return header == nullptr
           || (!header->dont_use && header->footprint == current->get_cell_footprint()
               && header->threshold_voltage_group == current->get_threshold_voltage_group());
  };
  std::vector<std::string> physical_candidates;
  std::set<std::string> missing;
  std::map<std::string, std::size_t> liberty_rejections;
  for (auto* lef : masters->get_cell_master()) {
    if (lef == nullptr || lef == original_lef || lefSignalDirections(*lef) != directions) {
      continue;
    }
    const auto& name = lef->get_name();
    const auto geometry = queryCellMasterGeometry(name);
    if (!geometry || geometry->footprint.site_name != footprint->footprint.site_name || geometry->footprint.height_dbu != footprint->footprint.height_dbu
        || geometry->footprint.symmetry_x != footprint->footprint.symmetry_x || geometry->footprint.symmetry_y != footprint->footprint.symmetry_y
        || geometry->footprint.symmetry_r90 != footprint->footprint.symmetry_r90 || !compatibleLefPins(*original_lef, *lef)
        || geometry->signal_pin_offsets.size() != ports.size()) {
      continue;
    }
    physical_candidates.push_back(name);
    if (!_lib_cell_by_master.contains(name) && !_requested_clock_replacement_masters.contains(name)) {
      if (can_load(name)) {
        missing.insert(name);
      } else {
        ++liberty_rejections["no_compatible_library_header"];
      }
    }
  }
  if (prefetch != nullptr) {
    prefetch->merge(missing);
    return {};
  }
  loadMissingClockMasters(missing);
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

auto Wrapper::captureClockResizePinBindings(PreexistingInstEdit& edit) const -> bool
{
  auto* inst = _idb_design == nullptr ? nullptr : _idb_design->get_instance_list()->find_instance(edit.inst_name);
  if (inst == nullptr || inst->get_cell_master() == nullptr || inst->get_cell_master()->get_name() != edit.original_master
      || inst->get_status() != idb::IdbPlacementStatus::kPlaced || inst->get_pin_list() == nullptr
      || queryInstOrientation(edit.inst_name) != edit.original_orientation || hasNonPgSpecialNetConnection(edit.inst_name)) {
    return false;
  }
  auto* origin = inst->get_coordinate();
  if (origin == nullptr || Point<int>(origin->get_x(), origin->get_y()) != edit.original_location) {
    return false;
  }
  auto* replacement = _idb_layout == nullptr ? nullptr : _idb_layout->get_cell_master_list()->find_cell_master(edit.new_master);
  if (replacement == nullptr) {
    return false;
  }
  std::map<std::string, PreexistingPinBinding> bindings;
  for (auto* pin : inst->get_pin_list()->get_pin_list()) {
    if (pin == nullptr || pin->get_term() == nullptr || hasRouting(pin->get_net()) || (signalTerm(pin->get_term()) && pin->get_net() == nullptr)) {
      return false;
    }
    auto* net = pin->get_net();
    auto* special = pin->get_special_net();
    if ((net != nullptr && !net->get_instance_pin_list()->contains(pin))
        || (special != nullptr && (!special->has_instance_pin(pin) || !special->has_instance(inst)))) {
      return false;
    }
    if (special != nullptr && special->get_wire_list() != nullptr && !special->get_wire_list()->get_wire_list().empty()) {
      auto* replacement_term = replacement->findTerm(pin->get_term()->get_name());
      const auto replacement_shapes = replacement_term == nullptr ? std::nullopt : pinShapes(*replacement_term);
      if (replacement->get_width() != inst->get_cell_master()->get_width() || !replacement_shapes || pinShapes(*pin->get_term()) != replacement_shapes) {
        return false;
      }
    }
    if (!bindings
             .emplace(pin->get_pin_name(),
                      PreexistingPinBinding{.net = net == nullptr ? "" : net->get_net_name(), .special_net = special == nullptr ? "" : special->get_net_name()})
             .second) {
      return false;
    }
  }
  edit.resize_pin_bindings = std::move(bindings);
  return !edit.resize_pin_bindings.empty();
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
    return std::ranges::any_of(net->wires(), [](auto* wire) { return !wire || wire->get_wire_statement() != idb::IdbWiringStatement::kRouted; });
  }
  return hasRouting(net);
}

auto Wrapper::hasPreexistingClockEditName(const std::string& instance, const std::string& net) const -> bool
{
  if (_idb_design == nullptr) {
    return false;
  }
  auto* insts = _idb_design->get_instance_list();
  auto* nets = _idb_design->get_net_list();
  auto* special_nets = _idb_design->get_special_net_list();
  return (insts != nullptr && insts->find_instance(instance) != nullptr) || (nets != nullptr && nets->find_net(net) != nullptr)
         || (special_nets != nullptr && special_nets->find_net(net) != nullptr);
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
