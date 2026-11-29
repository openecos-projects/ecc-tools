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
 * @file Wrapper.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-01-11
 * @brief DB wrapper for iCTS
 */
#include "Wrapper.hh"

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "IdbCellMaster.h"
#include "IdbCore.h"
#include "IdbDesign.h"
#include "IdbGeometry.h"
#include "IdbInstance.h"
#include "IdbLayout.h"
#include "IdbTerm.h"
#include "IdbUnits.h"
#include "Logger.hh"
#include "adapter/sdc/clock_trace/ClockTrace.hh"
#include "builder.h"
#include "def_service.h"
#include "design/Clock.hh"
#include "design/Design.hh"
#include "geometry/Point.hh"
#include "lef_service.h"
#include "spatial/Point.hh"
#include "CtsDesignSource.hh"

namespace icts {
namespace {

auto BuildCellGeometry(idb::IdbInstance* idb_inst) -> WrapperCellGeometry
{
  WrapperCellGeometry geometry;
  if (idb_inst == nullptr) {
    return geometry;
  }

  auto* cell_master = idb_inst->get_cell_master();
  auto* bbox = idb_inst->get_bounding_box();
  auto* coordinate = idb_inst->get_coordinate();
  geometry.name = idb_inst->get_name();
  geometry.cell_master = cell_master == nullptr ? std::string{} : cell_master->get_name();
  if (bbox != nullptr) {
    geometry.origin = Point<int>(bbox->get_low_x(), bbox->get_low_y());
    geometry.width_dbu = bbox->get_width();
    geometry.height_dbu = bbox->get_height();
  } else if (coordinate != nullptr) {
    geometry.origin = Point<int>(coordinate->get_x(), coordinate->get_y());
    if (cell_master != nullptr) {
      geometry.width_dbu = static_cast<int32_t>(cell_master->get_width());
      geometry.height_dbu = static_cast<int32_t>(cell_master->get_height());
    }
  }
  return geometry;
}

}  // namespace

Wrapper::Wrapper() = default;

Wrapper::~Wrapper() = default;

auto Wrapper::init(idb::IdbBuilder* idb) -> void
{
  _design_source.reset();
  _liberty_generation.reset();
  _liberty_loaded = false;
  _idb = idb;
  _idb_design = _idb->get_def_service()->get_design();
  _idb_layout = _idb->get_lef_service()->get_layout();
  clearClockWireGeometry();
}

auto Wrapper::init(std::shared_ptr<CtsDesignSource> source) -> void
{
  reset();
  _design_source = std::move(source);
}

auto Wrapper::reset() -> void
{
  _idb = nullptr;
  _idb_design = nullptr;
  _idb_layout = nullptr;
  clearClockWireGeometry();
  _liberty_loaded = false;
  _lib_cell_by_master.clear();
  _clock_replacement_liberty.clear();
  _loaded_replacement_signatures.clear();
  _requested_clock_replacement_masters.clear();
  _liberty_generation.reset();
  _design_source.reset();
  _cts2idb_inst_map.clear();
  _idb2cts_inst_map.clear();
  _cts2idb_net_map.clear();
  _idb2cts_net_map.clear();
  _cts2idb_pin_map.clear();
  _idb2cts_pin_map.clear();
}

auto Wrapper::is_design_ready() const -> bool
{
  return _design_source != nullptr ? _design_source->isDesignReady() : _idb_design != nullptr;
}

auto Wrapper::is_layout_ready() const -> bool
{
  return _design_source != nullptr ? _design_source->isLayoutReady() : (_idb != nullptr && _idb_layout != nullptr);
}

auto Wrapper::clearCtsBindings() -> void
{
  _cts2idb_inst_map.clear();
  _idb2cts_inst_map.clear();
  _cts2idb_net_map.clear();
  _idb2cts_net_map.clear();
  _cts2idb_pin_map.clear();
  _idb2cts_pin_map.clear();
}

auto Wrapper::queryDbUnit() const -> std::optional<int32_t>
{
  if (_design_source != nullptr) {
    return _design_source->queryDbUnit();
  }
  if (_idb_design == nullptr || _idb_design->get_units() == nullptr) {
    return std::nullopt;
  }
  const auto dbu_per_um = _idb_design->get_units()->get_micron_dbu();
  return dbu_per_um > 0 ? std::optional<int32_t>{dbu_per_um} : std::nullopt;
}

auto Wrapper::withinCore(int32_t point_x, int32_t point_y) const -> std::optional<bool>
{
  if (_design_source != nullptr) {
    return _design_source->withinCore(point_x, point_y);
  }
  if (_idb_layout == nullptr) {
    return std::nullopt;
  }
  auto* core = _idb_layout->get_core();
  if (core == nullptr || core->get_bounding_box() == nullptr) {
    return std::nullopt;
  }
  auto* core_box = core->get_bounding_box();
  return point_x >= core_box->get_low_x() && point_x <= core_box->get_high_x() && point_y >= core_box->get_low_y() && point_y <= core_box->get_high_y();
}

auto Wrapper::read(Design& design) -> void
{
  std::vector<std::pair<std::string, std::string>> clock_net_pairs;
  for (const auto* clock : design.get_clocks()) {
    if (clock == nullptr) {
      continue;
    }
    clock_net_pairs.emplace_back(clock->get_clock_name(), clock->get_clock_net_name());
  }
  if (!readClocks(design, clock_net_pairs)) {
    CTSLOG.warn(Loc::current(), "Wrapper read failed while materializing predeclared CTS clocks.");
  }
}

auto Wrapper::idbToCts(idb::IdbCoordinate<int32_t>& coord) -> Point<int>
{
  return {coord.get_x(), coord.get_y()};
}

auto Wrapper::traceSdcClocks(const SdcClockTraceInput& input) const -> ClockTraceBuild
{
  if (_design_source != nullptr) {
    return _design_source->traceSdcClocks(input);
  }
  if (input.clock_data == nullptr) {
    CTSLOG.error(Loc::current(), "Wrapper: SDC clock trace requires clock data.");
  }
  auto* idb_design = _idb_design;
  if (idb_design == nullptr && _idb != nullptr && _idb->get_def_service() != nullptr) {
    idb_design = _idb->get_def_service()->get_design();
  }
  loadLibertyIfNeeded();
  const auto& library = _lib_cell_by_master;
  const SdcLibertyCellLookup liberty_cell_lookup = [&](const std::string& cell_master) -> idb::LibCell* {
    const auto cell = library.find(cell_master);
    return cell == library.end() ? nullptr : cell->second;
  };
  return ClockTraceResolver::resolve(*input.clock_data, idb_design, liberty_cell_lookup, input.max_fanout, queryParallelWorkerCount());
}

auto Wrapper::collectLogicCellGeometries() const -> std::vector<WrapperCellGeometry>
{
  if (_design_source != nullptr) {
    return _design_source->collectLogicCellGeometries();
  }
  std::vector<WrapperCellGeometry> geometries;
  if (_idb_design == nullptr || _idb_design->get_instance_list() == nullptr) {
    CTSLOG.warn(Loc::current(), "Cannot collect iDB logic-cell geometry: iDB design or instance list is not ready.");
    return geometries;
  }

  const auto& idb_insts = _idb_design->get_instance_list()->get_instance_list();
  geometries.reserve(idb_insts.size());
  for (auto* idb_inst : idb_insts) {
    if (idb_inst == nullptr || idb_inst->is_physical()) {
      continue;
    }
    auto* cell_master = idb_inst->get_cell_master();
    if (cell_master == nullptr || !cell_master->is_logic()) {
      continue;
    }
    if (idb_inst->is_clock_instance()) {
      continue;
    }
    geometries.push_back(BuildCellGeometry(idb_inst));
  }
  return geometries;
}

auto Wrapper::queryInstGeometry(const std::string& inst_name) const -> std::optional<WrapperCellGeometry>
{
  if (_design_source != nullptr) {
    return _design_source->queryInstGeometry(inst_name);
  }
  if (inst_name.empty()) {
    return std::nullopt;
  }
  if (_idb_design == nullptr || _idb_design->get_instance_list() == nullptr) {
    CTSLOG.warn(Loc::current(), "Cannot query iDB inst geometry: iDB design or instance list is not ready.");
    return std::nullopt;
  }

  auto* idb_inst = _idb_design->get_instance_list()->find_instance(inst_name);
  if (idb_inst == nullptr) {
    return std::nullopt;
  }
  return BuildCellGeometry(idb_inst);
}

auto Wrapper::queryClockBufferGeometry(const std::string& cell_master, const std::string& input_pin, const std::string& output_pin) const
    -> std::optional<WrapperClockBufferGeometry>
{
  if (_idb_layout == nullptr || _idb_layout->get_cell_master_list() == nullptr || cell_master.empty() || input_pin.empty() || output_pin.empty()
      || input_pin == output_pin) {
    return std::nullopt;
  }
  auto* master = _idb_layout->get_cell_master_list()->find_cell_master(cell_master);
  if (master == nullptr || master->get_width() == 0 || master->get_height() == 0
      || master->get_width() > static_cast<uint32_t>(std::numeric_limits<int32_t>::max())
      || master->get_height() > static_cast<uint32_t>(std::numeric_limits<int32_t>::max())) {
    return std::nullopt;
  }
  const auto offset = [master](const std::string& name, idb::IdbConnectDirection direction) -> std::optional<Point<int>> {
    for (auto* term : master->get_term_list()) {
      if (term == nullptr || term->get_name() != name) {
        continue;
      }
      auto* box = term->get_bounding_box();
      if (term->get_direction() != direction || box == nullptr || box->get_width() <= 0 || box->get_height() <= 0) {
        return std::nullopt;
      }
      bool has_geometry = false;
      for (auto* port : term->get_port_list()) {
        if (port == nullptr) {
          continue;
        }
        has_geometry = has_geometry || !port->get_via_list().empty();
        for (auto* shape : port->get_layer_shape()) {
          if (shape == nullptr) {
            continue;
          }
          for (auto* rect : shape->get_rect_list()) {
            has_geometry = has_geometry || (rect != nullptr && rect->get_width() > 0 && rect->get_height() > 0);
          }
        }
      }
      if (!has_geometry) {
        return std::nullopt;
      }
      auto average = term->get_average_position();
      if (average.get_x() < box->get_low_x() || average.get_x() > box->get_high_x() || average.get_y() < box->get_low_y()
          || average.get_y() > box->get_high_y()) {
        return std::nullopt;
      }
      return Point<int>(average.get_x(), average.get_y());
    }
    return std::nullopt;
  };
  const auto input = offset(input_pin, idb::IdbConnectDirection::kInput);
  const auto output = offset(output_pin, idb::IdbConnectDirection::kOutput);
  if (!input.has_value() || !output.has_value()) {
    return std::nullopt;
  }
  return WrapperClockBufferGeometry{.width_dbu = static_cast<int32_t>(master->get_width()),
                                    .height_dbu = static_cast<int32_t>(master->get_height()),
                                    .input_offset_dbu = *input,
                                    .output_offset_dbu = *output,
                                    .site_name = master->get_site() == nullptr ? std::string{} : master->get_site()->get_name(),
                                    .symmetry_x = master->is_symmetry_x(),
                                    .symmetry_y = master->is_symmetry_y(),
                                    .symmetry_r90 = master->is_symmetry_R90()};
}

}  // namespace icts
