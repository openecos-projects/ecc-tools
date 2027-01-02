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
/**
 * @file WrapperLiberty.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-29
 * @brief Wrapper-backed Liberty queries for iCTS.
 */
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "IdbCellMaster.h"
#include "IdbLayout.h"
#include "IdbUnits.h"
#include "Logger.hh"
#include "Monitor.hh"
#include "Type.hh"
#include "Wrapper.hh"
#include "config/Config.hh"
#include "constraints/ElectricalLimits.hh"
#include "design/Design.hh"
#include "design/Inst.hh"
#include "design/Pin.hh"
#include "dm_config.h"
#include "idm.h"
#include "liberty/Lib.hh"

namespace icts {
auto Wrapper::clockLibertyMasters(const Config& config) const -> std::set<std::string>
{
  const auto& buffers = config.get_buffer_types();
  std::set<std::string> masters(buffers.begin(), buffers.end());
  if (_clock_liberty_generation != nullptr && _clock_liberty_generation == _liberty_generation) {
    for (const auto& library : _clock_liberty_generation->get_libraries()) {
      if (library == nullptr) {
        continue;
      }
      for (const auto& cell : library->get_cells()) {
        if (cell != nullptr) {
          _lib_cell_by_master.emplace(cell->get_cell_name(), cell.get());
          masters.insert(cell->get_cell_name());
        }
      }
    }
  }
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
  for (const auto& [name, cell] : _lib_cell_by_master) {
    if (cell != nullptr) {
      masters.insert(name);
    }
  }
  return masters;
}

auto Wrapper::getClockLibertyMasters(const Config& config) const -> std::set<std::string>
{
  return clockLibertyMasters(config);
}

namespace {

constexpr std::array<idb::LibTable::TableType, 4> kCharArcTableTypes = {
    idb::LibTable::TableType::kCellRise,
    idb::LibTable::TableType::kCellFall,
    idb::LibTable::TableType::kRiseTransition,
    idb::LibTable::TableType::kFallTransition,
};

auto normalizePortName(const std::string& pin_name) -> std::string
{
  const auto separator_pos = pin_name.rfind('/');
  return separator_pos == std::string::npos ? pin_name : pin_name.substr(separator_pos + 1);
}

auto resolvePositiveMax(const std::vector<std::optional<double>>& values) -> std::optional<double>
{
  std::optional<double> max_value = std::nullopt;
  for (const auto& value : values) {
    if (!value.has_value() || !std::isfinite(*value) || *value <= 0.0) {
      continue;
    }
    max_value = max_value.has_value() ? std::optional<double>{std::max(*max_value, *value)} : value;
  }
  return max_value;
}

auto convertLibCapToPf(idb::LibCell* lib_cell, double cap_value) -> double
{
  (void) lib_cell;
  // Pin attributes are normalized by LibParserCpp; only table axes stay raw.
  return cap_value;
}

auto convertLibTimeToNs(idb::LibCell* lib_cell, double time_value) -> double
{
  (void) lib_cell;
  return time_value;
}

auto queryLibPortCapacitancePf(idb::LibCell* lib_cell, idb::LibPort* lib_port) -> std::optional<double>
{
  if (lib_cell == nullptr || lib_port == nullptr || lib_port->isInput() == 0U) {
    return std::nullopt;
  }

  std::optional<double> cap_value = std::nullopt;
  const auto consider_cap = [&cap_value](std::optional<double> candidate) -> void {
    if (!candidate.has_value() || !std::isfinite(*candidate) || *candidate < 0.0) {
      return;
    }
    cap_value = cap_value.has_value() ? std::optional<double>{std::max(*cap_value, *candidate)} : candidate;
  };
  if (lib_port->has_port_cap()) {
    consider_cap(lib_port->get_port_cap());
  }
  consider_cap(lib_port->get_port_cap(idb::AnalysisMode::kMax, idb::TransType::kRise));
  consider_cap(lib_port->get_port_cap(idb::AnalysisMode::kMax, idb::TransType::kFall));
  consider_cap(lib_port->get_port_cap(idb::AnalysisMode::kMin, idb::TransType::kRise));
  consider_cap(lib_port->get_port_cap(idb::AnalysisMode::kMin, idb::TransType::kFall));
  if (!cap_value.has_value()) {
    return std::nullopt;
  }
  const double cap_pf = convertLibCapToPf(lib_cell, *cap_value);
  return std::isfinite(cap_pf) && cap_pf >= 0.0 ? std::optional<double>{cap_pf} : std::nullopt;
}

auto findBufferArcSet(idb::LibCell* lib_cell) -> std::optional<idb::LibArcSet*>
{
  if (lib_cell == nullptr) {
    return std::nullopt;
  }

  idb::LibPort* input = nullptr;
  idb::LibPort* output = nullptr;
  lib_cell->bufferPorts(input, output);
  if (input == nullptr || output == nullptr) {
    return std::nullopt;
  }

  auto timing_arc_set = lib_cell->findLibertyArcSet(input->get_port_name(), output->get_port_name(), idb::LibArc::TimingType::kComb);
  if (!timing_arc_set.has_value()) {
    timing_arc_set = lib_cell->findLibertyArcSet(input->get_port_name(), output->get_port_name());
  }
  return timing_arc_set;
}

auto convertAxisValue(idb::LibLibrary* owner_lib, idb::LibLutTableTemplate::Variable variable, double axis_value) -> std::optional<double>
{
  if (owner_lib == nullptr) {
    return std::nullopt;
  }

  switch (variable) {
    case idb::LibLutTableTemplate::Variable::TOTAL_OUTPUT_NET_CAPACITANCE:
    case idb::LibLutTableTemplate::Variable::EQUAL_OR_OPPOSITE_OUTPUT_NET_CAPACITANCE:
      return idb::ConvertCapUnit(owner_lib->get_cap_unit(), idb::CapacitiveUnit::kPF, axis_value);
    case idb::LibLutTableTemplate::Variable::INPUT_NET_TRANSITION:
    case idb::LibLutTableTemplate::Variable::RELATED_PIN_TRANSITION:
    case idb::LibLutTableTemplate::Variable::INPUT_TRANSITION_TIME:
    case idb::LibLutTableTemplate::Variable::CONSTRAINED_PIN_TRANSITION:
      return owner_lib->convert_time_unit_to_ns(axis_value);
    default:
      return std::nullopt;
  }
}

auto queryBufferTableAxisMax(idb::LibCell* lib_cell, std::initializer_list<idb::LibLutTableTemplate::Variable> target_variables) -> std::optional<double>
{
  if (lib_cell == nullptr) {
    return std::nullopt;
  }

  auto timing_arc_set = findBufferArcSet(lib_cell);
  if (!timing_arc_set.has_value() || timing_arc_set.value() == nullptr || timing_arc_set.value()->get_arcs().empty()) {
    return std::nullopt;
  }

  auto* owner_lib = lib_cell->get_owner_lib();
  if (owner_lib == nullptr) {
    return std::nullopt;
  }

  auto is_target_variable = [&target_variables](idb::LibLutTableTemplate::Variable variable) -> bool {
    return std::ranges::find(target_variables, variable) != target_variables.end();
  };

  double min_axis_max = std::numeric_limits<double>::infinity();
  bool found_axis = false;

  for (const auto& timing_arc_holder : timing_arc_set.value()->get_arcs()) {
    auto* timing_arc = timing_arc_holder.get();
    auto* delay_model = timing_arc != nullptr ? dynamic_cast<idb::LibDelayTableModel*>(timing_arc->get_table_model()) : nullptr;
    if (delay_model == nullptr) {
      continue;
    }

    for (const auto table_type : kCharArcTableTypes) {
      auto* table = delay_model->getTable(static_cast<int>(table_type));
      if (table == nullptr || table->get_axes().empty()) {
        continue;
      }

      auto* table_template = table->get_table_template();
      if (table_template == nullptr) {
        continue;
      }

      auto inspect_axis = [&](std::optional<idb::LibLutTableTemplate::Variable> variable, unsigned axis_index) -> void {
        if (!variable.has_value() || !is_target_variable(*variable) || axis_index >= table->get_axes().size()) {
          return;
        }

        auto& axis_values = table->getAxis(axis_index).get_axis_values();
        if (axis_values.empty()) {
          return;
        }

        const auto converted_axis_max = convertAxisValue(owner_lib, *variable, axis_values.back());
        if (converted_axis_max.has_value() && *converted_axis_max > 0.0) {
          min_axis_max = std::min(min_axis_max, *converted_axis_max);
          found_axis = true;
        }
      };

      inspect_axis(table_template->get_template_variable1(), 0U);
      inspect_axis(table_template->get_template_variable2(), 1U);
    }
  }

  if (!found_axis) {
    return std::nullopt;
  }

  return min_axis_max;
}

auto queryLibOutputPinCapLimitPf(idb::LibCell* lib_cell, const Pin* pin) -> std::optional<double>
{
  if (pin == nullptr || pin->get_inst() == nullptr) {
    return std::nullopt;
  }
  if (lib_cell == nullptr) {
    return std::nullopt;
  }

  const auto port_name = normalizePortName(pin->get_name());
  auto* lib_port = lib_cell->get_cell_port_or_port_bus(port_name.c_str());
  if (lib_port == nullptr) {
    return std::nullopt;
  }
  if (lib_port->isOutput() == 0U) {
    return std::nullopt;
  }

  const auto cap_limit = lib_port->get_port_cap_limit(idb::AnalysisMode::kMax);
  if (!cap_limit.has_value() || !std::isfinite(*cap_limit) || *cap_limit <= 0.0) {
    return std::nullopt;
  }
  const double cap_limit_pf = convertLibCapToPf(lib_cell, *cap_limit);
  return std::isfinite(cap_limit_pf) && cap_limit_pf > 0.0 ? std::optional<double>{cap_limit_pf} : std::nullopt;
}

auto queryConfiguredMaxCapBoundaryPf(std::optional<double> configured_max_cap_pf, const Pin* clock_source) -> std::optional<double>
{
  if (configured_max_cap_pf.has_value() && std::isfinite(*configured_max_cap_pf) && *configured_max_cap_pf > 0.0) {
    CTSLOG.warn(Loc::current(), "Clock-source drive-cap query uses configured max_cap=", *configured_max_cap_pf, " pF as the hard source boundary for ",
                Design::getPinFullName(clock_source), " because source-specific Liberty cap limit is unavailable.");
    return configured_max_cap_pf;
  }
  return std::nullopt;
}

}  // namespace

auto Wrapper::queryParallelWorkerCount() -> std::size_t
{
  constexpr int max_workers = 16;
  return static_cast<std::size_t>(std::clamp(dmInst->get_config().get_thread_number(), 1, max_workers));
}

auto Wrapper::prepareClockLiberty(const Config& config) -> std::shared_ptr<const idm::RawLibertyGeneration>
{
  _rc_model_options = config.rcModelOptions();
  auto generation = dmInst->get_liberty_generation();
  const auto& paths = dmInst->get_config().get_lib_paths();
  _clock_liberty_generation.reset();
  if (!paths.empty() && (generation == nullptr || generation->get_paths() != paths)) {
    _clock_liberty_generation = dmInst->loadLiberty(paths, {});
  }
  loadLibertyIfNeeded();
  return _liberty_generation;
}

auto Wrapper::loadLibertyIfNeeded() const -> void
{
  const auto& configured_paths = dmInst->get_config().get_lib_paths();
  const auto current_generation
      = _clock_liberty_generation && _clock_liberty_generation->get_paths() == configured_paths ? _clock_liberty_generation : dmInst->get_liberty_generation();
  if (_liberty_loaded && current_generation == _liberty_generation
      && (_liberty_generation == nullptr ? configured_paths.empty() : _liberty_generation->get_paths() == configured_paths)) {
    return;
  }
  ++_liberty_revision;
  _lib_cell_by_master.clear();
  _clock_replacement_liberty.clear();
  _loaded_replacement_signatures.clear();
  _requested_clock_replacement_masters.clear();
  _liberty_electrical_pins.clear();
  _liberty_generation.reset();

  auto& lib_paths = dmInst->get_config().get_lib_paths();
  if (lib_paths.empty()) {
    _liberty_loaded = true;
    CTSLOG.warn(Loc::current(), "Wrapper: no Liberty files are configured; Liberty-backed CTS queries will return empty values.");
    return;
  }

  auto generation = current_generation;
  if (generation == nullptr || generation->get_paths() != lib_paths) {
    if (!dmInst->readLib(lib_paths)) {
      CTSLOG.warn(Loc::current(), "Wrapper: central Liberty generation load failed; Liberty-backed CTS queries will return empty values.");
      return;
    }
    generation = dmInst->get_liberty_generation();
  }
  if (generation == nullptr) {
    _liberty_loaded = true;
    CTSLOG.warn(Loc::current(), "Wrapper: central Liberty generation is unavailable; Liberty-backed CTS queries will return empty values.");
    return;
  }

  Monitor index_monitor;
  const auto index_start = std::chrono::steady_clock::now();
  size_t cell_count = 0U;
  for (const auto& library : generation->get_libraries()) {
    if (library == nullptr) {
      continue;
    }
    for (const auto& cell : library->get_cells()) {
      if (cell == nullptr) {
        continue;
      }
      _lib_cell_by_master[cell->get_cell_name()] = cell.get();
      ++cell_count;
    }
  }
  _liberty_generation = std::move(generation);
  _liberty_loaded = true;
  const double index_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - index_start).count();
  CTSLOG.info(Loc::current(), "Wrapper: indexed central Liberty generation: libraries=", _liberty_generation->get_libraries().size(),
              ", configured_workers=", _liberty_generation->get_configured_workers(), ", active_workers=", _liberty_generation->get_active_workers(),
              ", cells=", cell_count, ", index_seconds=", index_seconds, index_monitor.getStatsInfo());
}

auto Wrapper::queryLibertyRevision() const -> std::uint64_t
{
  loadLibertyIfNeeded();
  return _liberty_revision;
}

auto Wrapper::queryCellSupplyVoltage(const std::string& cell_master) const -> std::optional<double>
{
  auto* cell = findLibertyCell(cell_master);
  auto* library = cell != nullptr ? cell->get_owner_lib() : nullptr;
  if (library == nullptr || !std::isfinite(library->get_nom_voltage()) || library->get_nom_voltage() <= 0.0) {
    return std::nullopt;
  }
  return library->get_nom_voltage();
}

auto Wrapper::findLibertyCell(const std::string& cell_master) const -> idb::LibCell*
{
  if (cell_master.empty()) {
    return nullptr;
  }
  loadLibertyIfNeeded();
  const auto iter = _lib_cell_by_master.find(cell_master);
  return iter == _lib_cell_by_master.end() ? nullptr : iter->second;
}

auto Wrapper::queryCellOutPinCapTableAxisMax(const std::string& cell_master) const -> std::optional<double>
{
  return queryBufferTableAxisMax(findLibertyCell(cell_master), {idb::LibLutTableTemplate::Variable::TOTAL_OUTPUT_NET_CAPACITANCE,
                                                                idb::LibLutTableTemplate::Variable::EQUAL_OR_OPPOSITE_OUTPUT_NET_CAPACITANCE});
}

auto Wrapper::queryLibertyClockSourceDriveCapLimit(const Pin* clock_source) const -> std::optional<double>
{
  if (clock_source == nullptr) {
    return std::nullopt;
  }
  auto* inst = clock_source->get_inst();
  if (inst == nullptr) {
    return std::nullopt;
  }
  return queryLibOutputPinCapLimitPf(findLibertyCell(inst->get_cell_master()), clock_source);
}

auto Wrapper::queryClockSourceDriveCapLimit(const ClockSourceDriveCapLimitInput& input) const -> std::optional<double>
{
  if (input.configured_max_cap_pf.has_value() && (!std::isfinite(*input.configured_max_cap_pf) || *input.configured_max_cap_pf <= 0.0)) {
    return std::nullopt;
  }
  const auto* clock_source = input.clock_source;
  if (clock_source == nullptr) {
    return std::nullopt;
  }

  const auto positive_or_null
      = [](double value) -> std::optional<double> { return std::isfinite(value) && value > 0.0 ? std::optional<double>{value} : std::nullopt; };
  const auto liberty_limit = queryLibertyClockSourceDriveCapLimit(clock_source);

  // An SDC capacitance limit is the design owner's rule, so it outranks the configured
  // fallback and may only tighten the source's own Liberty rule.
  if (const auto& sdc_limit = input.sdc_max_cap_pf; sdc_limit.has_value()) {
    if (const auto usable_sdc_limit = positive_or_null(*sdc_limit); usable_sdc_limit.has_value()) {
      return liberty_limit.has_value() && *liberty_limit < *usable_sdc_limit ? liberty_limit : usable_sdc_limit;
    }
  }
  if (liberty_limit.has_value()) {
    return input.configured_max_cap_pf.has_value() ? std::min(*liberty_limit, *input.configured_max_cap_pf) : liberty_limit;
  }

  if (clock_source->get_inst() == nullptr && !clock_source->is_io()) {
    CTSLOG.warn(Loc::current(), "Clock-source drive-cap query skipped: CTS pin \"", Design::getPinFullName(clock_source),
                "\" has no owning inst and is not marked as top-level IO.");
  }
  return queryConfiguredMaxCapBoundaryPf(input.configured_max_cap_pf, clock_source);
}

auto Wrapper::queryClockSourceDriveCapLimit(const Config& config, const Pin* clock_source) const -> std::optional<double>
{
  return queryClockSourceDriveCapLimit(ClockSourceDriveCapLimitInput{
      .clock_source = clock_source,
      .configured_max_cap_pf = config.has_max_cap() && config.get_max_cap() > 0.0 ? std::optional<double>{config.get_max_cap()} : std::nullopt,
      .sdc_max_cap_pf = config.has_sdc_max_cap() && config.get_sdc_max_cap_pf() > 0.0 ? std::optional<double>{config.get_sdc_max_cap_pf()} : std::nullopt,
  });
}

auto Wrapper::queryPinSlewLimit(const PinSlewLimitInput& input) const -> std::optional<double>
{
  const auto positive_or_null
      = [](double value) -> std::optional<double> { return std::isfinite(value) && value > 0.0 ? std::optional<double>{value} : std::nullopt; };
  const auto liberty_limit = queryLibertyPinSlewLimit(input.pin);

  // An SDC transition limit is the design owner's rule, so it outranks the configured
  // fallback and may only tighten the receiving cell's own Liberty rule. Without one the
  // cell rule stands alone and the configured value remains the last resort, which is
  // the historical behaviour.
  std::optional<double> result = liberty_limit;
  if (const auto& sdc_limit = input.sdc_max_transition_ns; sdc_limit.has_value()) {
    const auto usable_sdc_limit = positive_or_null(*sdc_limit);
    if (usable_sdc_limit.has_value()) {
      result = result.has_value() ? std::min(*result, *usable_sdc_limit) : usable_sdc_limit;
    }
  }
  if (!result.has_value()) {
    result = positive_or_null(input.configured_max_sink_tran_ns);
  }
  return result;
}

auto Wrapper::queryLibertyPinSlewLimit(const Pin* pin) const -> std::optional<double>
{
  if (pin == nullptr) {
    return std::nullopt;
  }
  auto* inst = pin->get_inst();
  if (inst == nullptr) {
    return std::nullopt;
  }
  const auto& cell_master = inst->get_cell_master();
  if (cell_master.empty()) {
    return std::nullopt;
  }
  auto* lib_cell = findLibertyCell(cell_master);
  if (lib_cell == nullptr) {
    return std::nullopt;
  }

  const auto port_name = normalizePortName(pin->get_name());
  auto* lib_port = lib_cell->get_cell_port_or_port_bus(port_name.c_str());
  if (lib_port != nullptr && lib_port->isInput() != 0U) {
    if (auto slew_limit = lib_port->get_port_slew_limit(idb::AnalysisMode::kMax); slew_limit.has_value() && std::isfinite(*slew_limit) && *slew_limit > 0.0) {
      const double slew_limit_ns = convertLibTimeToNs(lib_cell, *slew_limit);
      if (std::isfinite(slew_limit_ns) && slew_limit_ns > 0.0) {
        return slew_limit_ns;
      }
    }
  }

  auto* owner_lib = lib_cell->get_owner_lib();
  if (owner_lib != nullptr) {
    const auto default_max_transition = owner_lib->get_default_max_transition();
    const auto default_max_transition_ns = resolvePositiveMax({default_max_transition});
    if (default_max_transition_ns.has_value()) {
      const double converted_limit_ns = convertLibTimeToNs(lib_cell, *default_max_transition_ns);
      if (std::isfinite(converted_limit_ns) && converted_limit_ns > 0.0) {
        return converted_limit_ns;
      }
    }
  }
  return std::nullopt;
}

auto Wrapper::queryLibertyElectricalPin(std::string_view master, std::string_view port) const -> const LibertyElectricalPin&
{
  static const LibertyElectricalPin empty;
  if (master.empty()) {
    return empty;
  }
  loadLibertyIfNeeded();
  if (const auto cell_iter = _liberty_electrical_pins.find(master); cell_iter != _liberty_electrical_pins.end()) {
    if (const auto port_iter = cell_iter->second.find(port); port_iter != cell_iter->second.end()) {
      return port_iter->second;
    }
  }
  return _liberty_electrical_pins[std::string(master)].emplace(std::string(port), readLibertyElectricalPin(master, port)).first->second;
}

auto Wrapper::readLibertyElectricalPin(std::string_view master, std::string_view port) const -> LibertyElectricalPin
{
  const auto& cells = std::as_const(_lib_cell_by_master);
  const auto lib_iter = cells.find(std::string(master));
  auto* cell = lib_iter == cells.end() ? nullptr : lib_iter->second;
  auto* library = cell == nullptr ? nullptr : cell->get_owner_lib();
  LibertyElectricalPin facts;
  if (library != nullptr) {
    facts.library_name = library->get_lib_name();
    facts.slew_range = {
        LibertySlewRange(library->get_slew_lower_threshold_pct_rise(), library->get_slew_upper_threshold_pct_rise(), library->get_slew_derate_from_library()),
        LibertySlewRange(library->get_slew_lower_threshold_pct_fall(), library->get_slew_upper_threshold_pct_fall(), library->get_slew_derate_from_library())};
    if (auto* lib_port = cell->get_cell_port_or_port_bus(normalizePortName(std::string(port)).c_str()); lib_port != nullptr) {
      facts.max_slew_ns = lib_port->get_port_slew_limit(idb::AnalysisMode::kMax);
      if (!facts.max_slew_ns) {
        facts.max_slew_ns = library->get_default_max_transition();
      }
      facts.max_cap_pf = lib_port->get_port_cap_limit(idb::AnalysisMode::kMax);
    }
  }
  return facts;
}

auto Wrapper::queryPinSlewLimit(const Config& config, const Pin* pin) const -> std::optional<double>
{
  return queryPinSlewLimit(PinSlewLimitInput{
      .pin = pin,
      .configured_max_sink_tran_ns = config.get_max_sink_tran(),
      .sdc_max_transition_ns = config.has_sdc_max_transition() ? std::optional<double>{config.get_sdc_max_transition_ns()} : std::nullopt,
  });
}

auto Wrapper::queryCellAreaUm2(const std::string& cell_master) const -> std::optional<double>
{
  if (_idb_layout == nullptr || _idb_layout->get_cell_master_list() == nullptr || _idb_layout->get_units() == nullptr) {
    return std::nullopt;
  }

  auto* idb_master = _idb_layout->get_cell_master_list()->find_cell_master(cell_master);
  if (idb_master == nullptr) {
    return std::nullopt;
  }

  const int dbu_per_micron = _idb_layout->get_units()->get_micron_dbu();
  if (dbu_per_micron <= 0) {
    return std::nullopt;
  }

  const auto dbu_per_micron_double = static_cast<double>(dbu_per_micron);
  const double area_um2
      = (static_cast<double>(idb_master->get_width()) * static_cast<double>(idb_master->get_height())) / (dbu_per_micron_double * dbu_per_micron_double);
  return std::isfinite(area_um2) && area_um2 > 0.0 ? std::optional<double>{area_um2} : std::nullopt;
}

auto Wrapper::queryLibertyFanoutLoad(const std::string& master, const std::string& port) const -> std::optional<double>
{
  constexpr double default_fanout_load = 1.0;  // Same implicit Liberty load as the iSTA reader.
  if (master.empty()) {
    return default_fanout_load;
  }
  auto* cell = findLibertyCell(master);
  auto* pin = cell == nullptr ? nullptr : cell->get_cell_port_or_port_bus(port.c_str());
  if (pin == nullptr || cell->get_owner_lib() == nullptr) {
    return std::nullopt;
  }
  const double value = pin->get_fanout_load().value_or(cell->get_owner_lib()->get_default_fanout_load().value_or(default_fanout_load));
  return std::isfinite(value) && value >= 0.0 ? std::optional{value} : std::nullopt;
}

auto Wrapper::queryLibertyFanoutLimit(const std::string& master, const std::string& port) const -> std::optional<double>
{
  auto* cell = findLibertyCell(master);
  auto* pin = cell == nullptr ? nullptr : cell->get_cell_port_or_port_bus(port.c_str());
  if (pin == nullptr) {
    return std::nullopt;
  }
  auto limit = UsableElectricalLimit(pin->get_max_fanout().value_or(0.0));
  if (!limit && cell->get_owner_lib() != nullptr) {
    limit = UsableElectricalLimit(cell->get_owner_lib()->get_default_max_fanout().value_or(0.0));
  }
  return limit;
}

auto Wrapper::queryClockResizePulseMargin(const std::string& master, const std::string& port, bool high, double slew_ns, double other_slew_ns, double width_ns,
                                          double period_ns) const -> std::optional<double>
{
  if (!(width_ns > 0.0) || !(width_ns < period_ns) || !std::isfinite(period_ns)) {
    return std::nullopt;
  }
  if (master.empty()) {
    return width_ns;
  }
  auto* cell = findLibertyCell(master);
  auto* pin = cell == nullptr ? nullptr : cell->get_cell_port_or_port_bus(port.c_str());
  if (pin == nullptr || cell->get_owner_lib() == nullptr) {
    return std::nullopt;
  }
  const auto transition = high ? idb::TransType::kRise : idb::TransType::kFall;
  auto width_limit = pin->get_min_pulse_width(transition).value_or(0.0);
  auto period_limit = pin->get_min_period().value_or(0.0);
  for (const auto& set : cell->get_cell_arcs()) {
    for (const auto& arc : set->get_arcs()) {
      if (arc == nullptr || arc->isDisableArc() || port != arc->get_snk_port()
          || (!arc->isMpwArc() && arc->get_timing_type() != idb::LibArc::TimingType::kMinimunPeriod)) {
        continue;
      }
      const auto type = high ? idb::LibTable::TableType::kRiseConstrain : idb::LibTable::TableType::kFallConstrain;
      auto* model = arc->get_table_model();
      if (model == nullptr || !model->isCheckModel()) {
        return std::nullopt;
      }
      if (model->getTable(CAST_TYPE_TO_INDEX(type)) == nullptr) {
        const auto opposite = high ? idb::LibTable::TableType::kFallConstrain : idb::LibTable::TableType::kRiseConstrain;
        if (model->getTable(CAST_TYPE_TO_INDEX(opposite)) == nullptr) {
          return std::nullopt;
        }
        continue;
      }
      auto* library = cell->get_owner_lib();
      const double scale = library->convert_time_unit_to_ns(1.0);
      const auto raw = model->gateCheckConstrain(transition, slew_ns / scale, other_slew_ns / scale);
      if (!raw || !std::isfinite(*raw)) {
        return std::nullopt;
      }
      auto& limit = arc->isMpwArc() ? width_limit : period_limit;
      limit = std::max(limit, *raw * scale);
    }
  }
  if (!std::isfinite(width_limit) || !std::isfinite(period_limit) || width_limit < 0.0 || period_limit < 0.0) {
    return std::nullopt;
  }
  return std::min(width_ns - width_limit, period_ns - period_limit);
}

auto Wrapper::queryMasterPinCapacitance(const std::string& master, const std::string& port) const -> std::optional<double>
{
  auto* cell = findLibertyCell(master);
  auto* pin = cell == nullptr ? nullptr : cell->get_cell_port_or_port_bus(port.c_str());
  return queryLibPortCapacitancePf(cell, pin);
}

auto Wrapper::queryPinCapacitance(const Pin* pin) const -> std::optional<double>
{
  if (pin == nullptr) {
    return std::nullopt;
  }

  auto* inst = pin->get_inst();
  if (inst == nullptr) {
    return std::nullopt;
  }

  const auto& cell_master = inst->get_cell_master();
  if (cell_master.empty()) {
    return std::nullopt;
  }

  auto* lib_cell = findLibertyCell(cell_master);
  if (lib_cell == nullptr) {
    return std::nullopt;
  }

  const auto port_name = normalizePortName(pin->get_name());
  auto* lib_port = lib_cell->get_cell_port_or_port_bus(port_name.c_str());
  if (lib_port == nullptr) {
    return std::nullopt;
  }
  return queryLibPortCapacitancePf(lib_cell, lib_port);
}

auto Wrapper::queryPinCapacitance(const Pin* pin, bool early, WrapperTimingTransition transition) const -> std::optional<double>
{
  if (pin == nullptr || pin->get_inst() == nullptr) {
    return std::nullopt;
  }
  auto* lib_cell = findLibertyCell(pin->get_inst()->get_cell_master());
  auto* lib_port = lib_cell == nullptr ? nullptr : lib_cell->get_cell_port_or_port_bus(normalizePortName(pin->get_name()).c_str());
  if (lib_port == nullptr || lib_port->isInput() == 0U) {
    return std::nullopt;
  }
  const auto analysis = early ? idb::AnalysisMode::kMin : idb::AnalysisMode::kMax;
  const auto trans_type = transition == WrapperTimingTransition::kRise ? idb::TransType::kRise : idb::TransType::kFall;
  const auto cap = lib_port->get_port_cap(analysis, trans_type);
  if (cap.has_value()) {
    return std::isfinite(*cap) && *cap >= 0.0 ? cap : std::nullopt;
  }
  const auto nominal = lib_port->get_port_cap();
  return lib_port->has_port_cap() && std::isfinite(nominal) && nominal >= 0.0 ? std::optional<double>{nominal} : std::nullopt;
}

auto Wrapper::queryBufferPorts(const std::string& cell_master) const -> std::optional<BufferPorts>
{
  auto* lib_cell = findLibertyCell(cell_master);
  if (lib_cell == nullptr) {
    return std::nullopt;
  }
  idb::LibPort* input = nullptr;
  idb::LibPort* output = nullptr;
  lib_cell->bufferPorts(input, output);
  if (input == nullptr || output == nullptr) {
    return std::nullopt;
  }
  BufferPorts ports{.input = input->get_port_name(), .output = output->get_port_name()};
  if (ports.input.empty() || ports.output.empty() || ports.input == ports.output) {
    return std::nullopt;
  }
  return ports;
}

auto Wrapper::queryIntegratedClockGateControlsForTiming(const std::string& master, const std::string& clock_port, const std::string& output_port) const
    -> std::optional<std::vector<std::string>>
{
  auto* cell = findLibertyCell(master);
  if (cell == nullptr) {
    return std::nullopt;
  }
  auto* clock = cell->get_cell_port_or_port_bus(clock_port.c_str());
  auto* output = cell->get_cell_port_or_port_bus(output_port.c_str());
  if (clock == nullptr || output == nullptr || !clock->get_clock_gate_clock_pin() || !output->get_clock_gate_out_pin()) {
    return std::nullopt;
  }
  std::vector<std::string> controls;
  for (const auto& port : cell->get_cell_ports()) {
    if (port->get_clock_gate_enable_pin() || port->get_clock_gate_test_pin() || (port->isInput() != 0 && port.get() != clock)) {
      // Unmodeled resize semantics still expose the physical control inputs.
      // Include every remaining input so local timing and electrical checks
      // cover the complete enable/test interface conservatively.
      controls.emplace_back(port->get_port_name());
    }
  }
  return controls.empty() ? std::nullopt : std::optional{std::move(controls)};
}

}  // namespace icts
