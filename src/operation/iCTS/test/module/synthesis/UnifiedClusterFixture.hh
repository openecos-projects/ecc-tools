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
#pragma once

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "design/Net.hh"
#include "design/Pin.hh"
#include "synthesis/clustering/ClusterSynthesizer.hh"
namespace icts::clustering::test {
constexpr double kSourceSlew = 0.044;
constexpr double kTolerance = 1e-10;

inline auto makeTable(FastStaLibertyTableKind kind, FastStaTransition transition, double delay_factor) -> FastStaLibertyTable
{
  FastStaLibertyTable table{
      .kind = kind,
      .transition = transition,
      .axes = {{FastStaLibertyAxisKind::kInputSlew, {0.0, 0.1, 0.5}}, {FastStaLibertyAxisKind::kOutputLoad, {0.0, 0.05, 0.2}}},
      .values = {},
  };
  for (const double slew : table.axes[0].values) {
    for (const double cap : table.axes[1].values) {
      table.values.push_back(kind == FastStaLibertyTableKind::kCellDelay ? delay_factor * (0.04 + 0.10 * cap + 0.20 * slew) : 0.02 + 0.20 * cap + 0.50 * slew);
    }
  }
  return table;
}

inline auto makeMaster(bool invert = false, double cap = 0.2, double delay_factor = 1.0) -> DriverMaster
{
  FastStaLibertyCell cell;
  cell.cell_master = invert ? "TESTINV" : "TESTBUF";
  cell.input_port = "A";
  cell.output_port = "Y";
  cell.input_cap_pf = 0.01;
  cell.area_um2 = 1.0;
  cell.input_slew_limit_ns = 0.5;
  cell.output_slew_limit_ns = 0.5;
  cell.output_cap_limit_pf = cap;
  cell.timing_arc.positive_unate = !invert;
  cell.timing_arc.negative_unate = invert;
  for (const auto transition : {FastStaTransition::kRise, FastStaTransition::kFall}) {
    cell.timing_arc.delay_tables.push_back(makeTable(FastStaLibertyTableKind::kCellDelay, transition, delay_factor));
    cell.timing_arc.slew_tables.push_back(makeTable(FastStaLibertyTableKind::kOutputSlew, transition, delay_factor));
  }
  return {std::move(cell), {.width_dbu = 4, .height_dbu = 4, .input_offset_dbu = {0, 0}, .output_offset_dbu = {0, 0}, .site_name = "core"}};
}

class ClusterFixture
{
 public:
  ClusterFixture(const Point<int>& source, unsigned fanout, int side = 400, int row_pitch = 10)
      : _source("clock", icts::PinType::kIn, source, nullptr, &_root, true)
  {
    _root.set_driver(&_source);
    input.root_net = &_root;
    input.masters = {makeMaster()};
    input.source = {.point = source, .cap_limit_pf = 0.2, .slew_ns = {kSourceSlew, kSourceSlew}};
    input.max_fanout = fanout;
    input.max_cap_pf = 0.2;
    input.max_slew_ns = 0.5;
    input.route_rc.dbu_per_um = 10;
    input.placement.core = {0, 0, side, side};
    input.placement.rows.push_back({.name = "rows",
                                    .site_name = "core",
                                    .origin = {0, 0},
                                    .count_x = side,
                                    .count_y = side / row_pitch,
                                    .pitch_x_dbu = 1,
                                    .pitch_y_dbu = row_pitch,
                                    .site_width_dbu = 1,
                                    .site_height_dbu = 4});
    input.object_name_prefix = "unified_test";
  }

  auto addLoad(Point<int> point, ClockLoad load = {}) -> Pin*
  {
    _pins.push_back(std::make_unique<Pin>("sink_" + std::to_string(_pins.size()), icts::PinType::kIn, point, nullptr, &_root));
    load.pin = _pins.back().get();
    load.access_geom.point = point;
    load.pin_cap_pf = 0.01;
    load.slew_limit_ns = 0.5;
    input.loads.push_back(load);
    _root.add_load(load.pin);
    return load.pin;
  }

  ClusterSynthInput input;

 private:
  icts::Net _root{"root"};
  Pin _source;
  std::vector<std::unique_ptr<Pin>> _pins;
};

}  // namespace icts::clustering::test
