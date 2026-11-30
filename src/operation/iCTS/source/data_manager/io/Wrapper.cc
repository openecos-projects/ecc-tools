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
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "Logger.hh"
#include "adapter/sdc/ClockTrace.hh"
#include "design/Clock.hh"
#include "design/Design.hh"
#include "spatial/Point.hh"
#include "CtsDesignSource.hh"

namespace icts {

Wrapper::Wrapper() = default;

Wrapper::~Wrapper() = default;


auto Wrapper::init(std::shared_ptr<CtsDesignSource> source) -> void
{
  reset();
  _design_source = std::move(source);
  ++_liberty_revision;
}

auto Wrapper::reset() -> void
{
  _design_source.reset();
}

auto Wrapper::is_design_ready() const -> bool
{
  return _design_source && _design_source->isDesignReady();
}

auto Wrapper::is_layout_ready() const -> bool
{
  return _design_source && _design_source->isLayoutReady();
}


auto Wrapper::queryDbUnit() const -> std::optional<int32_t>
{
  return _design_source ? _design_source->queryDbUnit() : std::nullopt;
}

auto Wrapper::withinCore(int32_t point_x, int32_t point_y) const -> std::optional<bool>
{
  return _design_source ? _design_source->withinCore(point_x, point_y) : std::nullopt;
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



auto Wrapper::traceSdcClocks(const SdcClockTraceInput& input) const -> ClockTraceBuild
{
  return _design_source ? _design_source->traceSdcClocks(input) : ClockTraceBuild{};
}

auto Wrapper::collectLogicCellGeometries() const -> std::vector<WrapperCellGeometry>
{
  return _design_source ? _design_source->collectLogicCellGeometries() : std::vector<WrapperCellGeometry>{};
}

auto Wrapper::queryInstGeometry(const std::string& inst_name) const -> std::optional<WrapperCellGeometry>
{
  return _design_source ? _design_source->queryInstGeometry(inst_name) : std::nullopt;
}

auto Wrapper::collectTimingGraph(std::optional<unsigned> routing_layer, std::string_view routing_anchor_name) const -> WrapperTimingGraph
{
  if (!_design_source) {
    return {};
  }
  return _design_source->collectTimingGraph(routing_anchor_name, routing_layer);
}

}  // namespace icts
