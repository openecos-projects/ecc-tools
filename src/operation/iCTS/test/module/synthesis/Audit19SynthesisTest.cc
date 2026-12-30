// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO, NON-INFRINGEMENT,
// FITNESS FOR A PARTICULAR PURPOSE, OR NONINFRINGEMENT.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "FastSTAClockNetParasitic.hh"
#include "data_manager/summary/StageSummary.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "synthesis/clustering/ClockTreeBuilder.hh"
#include "synthesis/clustering/ClusterSynthesizer.hh"
#include "synthesis/model/ClockLoad.hh"
#include "synthesis/model/RouteEstimator.hh"

namespace {

using icts::ClockLoad;
using icts::ClockRouteSegmentRc;
using icts::FastStaLibertyAxisKind;
using icts::FastStaLibertyCell;
using icts::FastStaLibertyTable;
using icts::FastStaLibertyTableKind;
using icts::FastStaTransition;
using icts::LoadKind;
using icts::Point;
using icts::RouteEstimator;
using icts::TriggerEdge;
using icts::clustering::ClusterSynthesizer;
using icts::clustering::ClusterSynthInput;

auto makeTable(FastStaLibertyTableKind kind, FastStaTransition transition, double delay_factor) -> FastStaLibertyTable
{
  FastStaLibertyTable table{.kind = kind,
                            .transition = transition,
                            .axes = {{FastStaLibertyAxisKind::kInputSlew, {0.0, 0.1, 0.5}}, {FastStaLibertyAxisKind::kOutputLoad, {0.0, 0.05, 0.2}}},
                            .values = {}};
  for (const double slew : table.axes[0].values) {
    for (const double cap : table.axes[1].values) {
      table.values.push_back(kind == FastStaLibertyTableKind::kCellDelay ? delay_factor * (0.04 + 0.10 * cap + 0.20 * slew) : 0.02 + 0.20 * cap + 0.50 * slew);
    }
  }
  return table;
}

auto makeMaster() -> icts::DriverMaster
{
  FastStaLibertyCell cell;
  cell.cell_master = "TESTBUF";
  cell.input_port = "A";
  cell.output_port = "Y";
  cell.input_cap_pf = 0.01;
  cell.area_um2 = 1.0;
  cell.input_slew_limit_ns = 0.5;
  cell.output_slew_limit_ns = 0.5;
  cell.output_cap_limit_pf = 0.2;
  cell.timing_arc.positive_unate = true;
  for (const auto transition : {FastStaTransition::kRise, FastStaTransition::kFall}) {
    cell.timing_arc.delay_tables.push_back(makeTable(FastStaLibertyTableKind::kCellDelay, transition, 1.0));
    cell.timing_arc.slew_tables.push_back(makeTable(FastStaLibertyTableKind::kOutputSlew, transition, 1.0));
  }
  return {std::move(cell), {.width_dbu = 4, .height_dbu = 4, .input_offset_dbu = {0, 0}, .output_offset_dbu = {0, 0}, .site_name = "core"}};
}

class ClusterFixture
{
 public:
  ClusterFixture(Point<int> source, unsigned fanout, int side = 400, int row_pitch = 10) : source_pin("clock", icts::PinType::kIn, source, nullptr, &root, true)
  {
    root.set_driver(&source_pin);
    input.root_net = &root;
    input.masters = {makeMaster()};
    input.source = {.point = source, .cap_limit_pf = 0.2, .slew_ns = {0.044, 0.044}};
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
  }

  auto addLoad(Point<int> point) -> void
  {
    pins.push_back(std::make_unique<icts::Pin>("sink_" + std::to_string(pins.size()), icts::PinType::kIn, point, nullptr, &root));
    pins.back()->set_net(&root);
    input.loads.push_back({.kind = LoadKind::kSinkFF, .access_geom = {.point = point}, .pin_cap_pf = 0.01, .slew_limit_ns = 0.5, .pin = pins.back().get()});
    root.add_load(pins.back().get());
  }

  ClusterSynthInput input;

 private:
  icts::Net root{"root"};
  icts::Pin source_pin;
  std::vector<std::unique_ptr<icts::Pin>> pins;
};

TEST(Audit19Synthesis, ClockLoadOffsetAndWideWirelengthContracts)
{
  ClockLoad load;
  load.arrival_min_ns = 0.1;
  load.arrival_max_ns = 0.2;
  load.late_arrivals.min_ns[0] = 0.15;
  load.late_arrivals.max_ns[0] = 0.25;
  load.applyArrivalOffset(0.3);

  EXPECT_DOUBLE_EQ(load.arrival_min_ns, 0.4);
  EXPECT_DOUBLE_EQ(load.arrival_max_ns, 0.5);
  EXPECT_DOUBLE_EQ(load.late_arrivals.min_ns[0], 0.45);
  EXPECT_DOUBLE_EQ(load.late_arrivals.max_ns[0], 0.55);

  icts::QorSummary summary;
  summary.max_clock_net_wirelength_dbu = static_cast<int64_t>(std::numeric_limits<int32_t>::max()) + 1;
  EXPECT_GT(summary.max_clock_net_wirelength_dbu, std::numeric_limits<int32_t>::max());
}

TEST(Audit19Synthesis, FallingReceiverRecordsTriggerEdgeWithoutSignalInversion)
{
  FastStaLibertyCell receiver;
  receiver.timing_arc.edge_triggered = true;
  receiver.timing_arc.trigger_transition = FastStaTransition::kFall;

  ClockLoad load{.polarity = icts::Polarity::kNonInverted, .trigger_edge = icts::clustering::clockLoadTriggerEdge(&receiver)};
  EXPECT_EQ(load.polarity, icts::Polarity::kNonInverted);
  EXPECT_EQ(load.trigger_edge, TriggerEdge::kFall);

  receiver.clock_gate.emplace();
  EXPECT_EQ(icts::clustering::clockLoadTriggerEdge(&receiver), TriggerEdge::kRise);
}

TEST(Audit19Synthesis, RectilinearMacroBankKeepsTheConcaveCoreAvailable)
{
  ClusterFixture fixture({200, 200}, 4U);
  auto& input = fixture.input;
  input.placement.blockages.push_back({.bounds = {0, 0, 100, 400}, .max_density = std::nullopt});
  input.placement.blockages.push_back({.bounds = {0, 0, 400, 100}, .max_density = std::nullopt});
  fixture.addLoad({300, 300});

  const auto tree = ClusterSynthesizer::build(input);
  ASSERT_TRUE(tree.summary.success) << tree.summary.failure_reason;
}

TEST(Audit19Synthesis, ResistiveViasIncreaseElmoreDelay)
{
  auto technology = std::make_shared<icts::ClockWireTechnology>();
  technology->dbu_per_um = 2;
  technology->horizontal_layer = 1;
  technology->vertical_layer = 2;
  technology->layers.resize(3);
  for (std::size_t i = 0; i < technology->layers.size(); ++i) {
    auto& layer = technology->layers[i];
    layer.id = static_cast<int32_t>(2 * i);
    layer.preferred_pitch_dbu = 2;
    layer.area_capacitance_pf_per_um2 = 0.001 * static_cast<double>(i + 1);
    layer.edge_capacitance_pf_per_um = 0.002 * static_cast<double>(i + 1);
  }
  technology->layers[1].horizontal = true;
  technology->layers[1].tracks.push_back({.vertical = false, .start_dbu = 0, .pitch_dbu = 10, .count = std::nullopt});
  technology->layers[2].tracks.push_back({.vertical = true, .start_dbu = 0, .pitch_dbu = 10, .count = std::nullopt});
  technology->vias = {
      icts::ClockWireVia{.name = {}, .bottom_metal = {{-1, -1, 1, 1}}, .top_metal = {{-1, -1, 1, 1}}},
      icts::ClockWireVia{.name = {}, .bottom_metal = {{-2, -1, 2, 1}}, .top_metal = {{-1, -1, 1, 1}}},
  };
  const std::array signals{icts::ClockWireRect{0, 0, 10, 10}, icts::ClockWireRect{10, 10, 20, 20}};
  const auto occupancy = icts::ClockWireOccupancyMap::build({0, 0, 320, 160}, signals, *technology);
  ASSERT_TRUE(occupancy);
  if (!occupancy) {
    return;
  }
  const auto spatial = std::make_shared<const icts::ClockWireOccupancyMap>(*occupancy);
  const ClockRouteSegmentRc rc{.dbu_per_um = 2};
  const std::array loads{ClockLoad{.access_geom = {.point = {13, 13}, .pin_layers = std::vector<int32_t>{0}}, .pin_cap_pf = 0.020}};
  const std::vector<int32_t> driver_layers{0};
  const RouteEstimator routing(rc, {}, {}, spatial, technology);
  const auto priced = routing.measure({3, 3}, loads, driver_layers);
  ASSERT_TRUE(priced);
  if (!priced) {
    return;
  }

  auto resistive_technology = std::make_shared<icts::ClockWireTechnology>(*technology);
  for (auto& via : resistive_technology->vias) {
    if (via) {
      via->resistance_ohm = 2.0;
    }
  }
  const RouteEstimator resistive_routing(rc, {}, {}, spatial, resistive_technology);
  const auto resistive = resistive_routing.measure({3, 3}, loads, driver_layers);
  ASSERT_TRUE(resistive);
  if (!resistive) {
    return;
  }
  EXPECT_GT(resistive->elmore_ns.front(), priced->elmore_ns.front());
}

auto makeViaBranchTechnology() -> std::shared_ptr<icts::ClockWireTechnology>
{
  auto technology = std::make_shared<icts::ClockWireTechnology>();
  technology->dbu_per_um = 2;
  technology->horizontal_layer = 1;
  technology->vertical_layer = 2;
  technology->layers.resize(3);
  for (std::size_t i = 0U; i < technology->layers.size(); ++i) {
    technology->layers[i].id = static_cast<int32_t>(2 * i);
    technology->layers[i].preferred_pitch_dbu = 2;
    technology->layers[i].area_capacitance_pf_per_um2 = 0.001 * static_cast<double>(i + 1);
    technology->layers[i].edge_capacitance_pf_per_um = 0.002 * static_cast<double>(i + 1);
  }
  technology->layers[1].horizontal = true;
  technology->layers[1].tracks.push_back({.vertical = false, .start_dbu = 0, .pitch_dbu = 10, .count = std::nullopt});
  technology->layers[2].tracks.push_back({.vertical = true, .start_dbu = 0, .pitch_dbu = 10, .count = std::nullopt});
  technology->vias = {
      icts::ClockWireVia{.name = {}, .resistance_ohm = 0.0, .bottom_metal = {{-1, -1, 1, 1}}, .top_metal = {{-1, -1, 1, 1}}},
      icts::ClockWireVia{.name = {}, .resistance_ohm = 0.0, .bottom_metal = {{-2, -1, 2, 1}}, .top_metal = {{-1, -1, 1, 1}}},
  };
  return technology;
}

auto setViaResistance(const std::shared_ptr<icts::ClockWireTechnology>& technology) -> bool
{
  for (auto& via : technology->vias) {
    if (via.has_value()) {
      via->resistance_ohm = 2.0;
      return true;
    }
  }
  return false;
}

TEST(Audit19Synthesis, ViaResistanceOnlyAffectsTheTraversedBranch)
{
  auto technology = makeViaBranchTechnology();
  const std::array signals{icts::ClockWireRect{0, 0, 10, 10}, icts::ClockWireRect{10, 10, 20, 20}};
  const auto occupancy = icts::ClockWireOccupancyMap::build({0, 0, 320, 160}, signals, *technology);
  ASSERT_TRUE(occupancy);
  if (!occupancy)
    return;
  const auto spatial = std::make_shared<const icts::ClockWireOccupancyMap>(*occupancy);
  const ClockRouteSegmentRc rc{.dbu_per_um = 2};
  const std::array loads{
      ClockLoad{.access_geom = {.point = {73, 13}, .pin_layers = std::vector<int32_t>{0}}, .pin_cap_pf = 0.020},
      ClockLoad{.access_geom = {.point = {13, 73}, .pin_layers = std::vector<int32_t>{1}}, .pin_cap_pf = 0.080},
  };
  const std::vector<int32_t> driver_layers{1};
  auto resistive_technology = std::make_shared<icts::ClockWireTechnology>(*technology);
  if (!setViaResistance(resistive_technology))
    return;
  const RouteEstimator baseline(rc, {}, {}, spatial, technology);
  const RouteEstimator resistive(rc, {}, {}, spatial, resistive_technology);
  const auto plain = baseline.measure({3, 3}, loads, driver_layers);
  const auto priced = resistive.measure({3, 3}, loads, driver_layers);
  ASSERT_TRUE(plain);
  ASSERT_TRUE(priced);
  if (!plain || !priced)
    return;
  ASSERT_EQ(plain->elmore_ns.size(), 2U);
  ASSERT_EQ(priced->elmore_ns.size(), 2U);
  EXPECT_GT(priced->elmore_ns[0], plain->elmore_ns[0]);
  EXPECT_NEAR(priced->elmore_ns[1], plain->elmore_ns[1], 1e-12);
  const auto child_via_delay = priced->elmore_ns[0] - plain->elmore_ns[0];
  EXPECT_LT(child_via_delay, 2.0 * (loads[0].pin_cap_pf + loads[1].pin_cap_pf) * icts::kOhmPfToNs);
}

}  // namespace
