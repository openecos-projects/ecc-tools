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
 * @file FastSTALifecycleTest.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-09-13
 * @brief Real Liberty context transactions, topology splice and reset regressions.
 */

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <ranges>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "FastSTA.hh"
#include "FastSTAClockNetParasitic.hh"
#include "FastSTATiming.hh"
#include "IdbCellMaster.h"
#include "IdbLayout.h"
#include "IdbUnits.h"
#include "Point.hh"
#include "TimingConstraints.hh"
#include "builder/FastSTABuilder.hh"
#include "design/Clock.hh"
#include "design/Design.hh"
#include "design/Inst.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "dm_config.h"
#include "gtest/gtest.h"
#include "idm.h"
#include "io/Wrapper.hh"
#include "liberty/FastSTALiberty.hh"
#include "liberty/Lib.hh"
#include "liberty_model/FastSTALibertyModel.hh"
#include "state/FastSTAClockState.hh"

namespace icts_test {
namespace {

TEST(FastSTATest, ClockTopologySpliceRetainsLogicIdentityAndRollsBackWithoutRebuild)
{
  const auto path = (std::filesystem::path(__FILE__).parent_path() / "FastSTAContracts.lib").string();
  dmInst->get_config().set_lib_paths({path});
  ASSERT_TRUE(dmInst->readLib({path}));
  idb::IdbLayout layout;
  layout.get_units()->set_microns_dbu(1000);
  for (const auto* name : {"GOODBUF", "SLOWBUF", "BADBUF", "SEQ"}) {
    auto* master = layout.get_cell_master_list()->set_cell_master(name);
    master->set_width(1000U);
    master->set_height(1000U);
  }
  icts::Wrapper wrapper;
  wrapper.set_idb_layout(&layout);
  icts::Pin source("clk", icts::PinType::kIn, {0, 0}, nullptr, nullptr, true);
  icts::Inst sink_inst("end", "SEQ", icts::InstType::kFlipFlop, {2000, 0});
  icts::Pin sink("CLK", icts::PinType::kIn, {2000, 0}, &sink_inst);
  sink_inst.add_pin(&sink);
  icts::Net root("root");
  root.set_driver(&source);
  root.set_loads({&sink});
  icts::Clock original_clock("ROOT", "root");
  original_clock.set_clock_period_ns(1.0);
  original_clock.set_clock_source(&source);
  original_clock.set_clock_source_net(&root);
  original_clock.add_load(&sink);
  original_clock.add_net(&root);
  const icts::FastStaClockRouteGeometry original_route{
      .design_dbu_per_um = 1000,
      .clock_nets = {{.net_name = "root",
                      .routed_segments = {{.begin = {0, 0}, .end = {2000, 0}, .resistance_ohm = 20, .capacitance_pf = .02, .electrical_values_valid = true}}}}};
  icts::WrapperTimingGraph graph;
  graph.status = icts::WrapperTimingGraphStatus::kComplete;
  graph.nodes = {{.pin_name = "clk", .input = true, .top_level = true},
                 {.pin_name = "end/CLK",
                  .inst_name = "end",
                  .cell_master = "SEQ",
                  .x_dbu = 2000,
                  .input_cap_pf = .01,
                  .input_cap_pf_by_timing = {{{.01, .01}, {.01, .01}}},
                  .input = true,
                  .port_name = "CLK",
                  .clock_pin = true,
                  .input_cap_profile_available = true},
                 {.pin_name = "din", .y_dbu = 1000, .input = true, .top_level = true},
                 {.pin_name = "logic/A",
                  .inst_name = "logic",
                  .cell_master = "GOODBUF",
                  .x_dbu = 1000,
                  .y_dbu = 1000,
                  .input = true,
                  .port_name = "A",
                  .input_cap_profile_available = true},
                 {.pin_name = "logic/Y",
                  .inst_name = "logic",
                  .cell_master = "GOODBUF",
                  .x_dbu = 1000,
                  .y_dbu = 1000,
                  .output = true,
                  .port_name = "Y",
                  .logic_function = "A"},
                 {.pin_name = "dout",
                  .x_dbu = 2000,
                  .y_dbu = 1000,
                  .input_cap_pf = .01,
                  .input_cap_pf_by_timing = {{{.01, .01}, {.01, .01}}},
                  .output = true,
                  .top_level = true,
                  .input_cap_profile_available = true},
                 {.pin_name = "end/Q", .inst_name = "end", .cell_master = "SEQ", .x_dbu = 2000, .output = true, .port_name = "Q", .logic_function = "IQ"},
                 {.pin_name = "end/D",
                  .inst_name = "end",
                  .cell_master = "SEQ",
                  .x_dbu = 2000,
                  .y_dbu = 1000,
                  .input_cap_pf = .01,
                  .input_cap_pf_by_timing = {{{.01, .01}, {.01, .01}}},
                  .input = true,
                  .port_name = "D",
                  .input_cap_profile_available = true}};
  graph.nets
      = {{.net_name = "root",
          .driver_pin = "clk",
          .load_pins = {"end/CLK"},
          .rc_segments = {{.begin_x_dbu = 0, .end_x_dbu = 2000, .resistance_ohm = 20, .capacitance_pf = .02}}},
         {.net_name = "data_in",
          .driver_pin = "end/Q",
          .load_pins = {"logic/A"},
          .rc_segments = {{.begin_x_dbu = 2000, .end_x_dbu = 1000, .resistance_ohm = 10, .capacitance_pf = .01},
                          {.begin_x_dbu = 1000, .end_x_dbu = 1000, .end_y_dbu = 1000, .resistance_ohm = 10, .capacitance_pf = .01}}},
         {.net_name = "data_out",
          .driver_pin = "logic/Y",
          .load_pins = {"dout", "end/D"},
          .rc_segments = {{.begin_x_dbu = 1000, .begin_y_dbu = 1000, .end_x_dbu = 2000, .end_y_dbu = 1000, .resistance_ohm = 10, .capacitance_pf = .01}}}};
  graph.arcs = {{.inst_name = "logic",
                 .cell_master = "GOODBUF",
                 .input_port = "A",
                 .output_port = "Y",
                 .input_pin = "logic/A",
                 .output_pin = "logic/Y",
                 .positive_unate = true}};
  graph.launches = {{.inst_name = "end", .cell_master = "SEQ", .clock_port = "CLK", .output_port = "Q", .clock_pin = "end/CLK", .output_pin = "end/Q"}};
  graph.checks = {{.inst_name = "end",
                   .cell_master = "SEQ",
                   .clock_port = "CLK",
                   .data_port = "D",
                   .clock_pin = "end/CLK",
                   .data_pin = "end/D",
                   .kind = icts::WrapperTimingCheckKind::kSetup},
                  {.inst_name = "end",
                   .cell_master = "SEQ",
                   .clock_port = "CLK",
                   .data_port = "D",
                   .clock_pin = "end/CLK",
                   .data_pin = "end/D",
                   .kind = icts::WrapperTimingCheckKind::kHold}};
  icts::SdcClockData constraints;
  constraints.clocks.push_back({.clock_name = "ROOT",
                                .targets = {{.kind = icts::SdcObjectKind::kPort, .name = "clk"}},
                                .generated_sources = {},
                                .period_ns = 1,
                                .period_resolved = true,
                                .waveform_ns = {0, .5},
                                .generated_edges = {},
                                .generated_edge_shifts_ns = {},
                                .waveform_resolved = true});
  constraints.propagated_clocks.push_back({.kind = icts::SdcObjectKind::kClock, .name = "ROOT"});
  constraints.clocks.push_back({.clock_name = "VIRTUAL",
                                .targets = {},
                                .generated_sources = {},
                                .period_ns = 2,
                                .period_resolved = true,
                                .is_virtual = true,
                                .waveform_ns = {0, 1},
                                .generated_edges = {},
                                .generated_edge_shifts_ns = {},
                                .waveform_resolved = true});
  const icts::FastStaEnvironment environment{.wrapper = &wrapper, .dbu_per_um = 1000, .routing_layer = 1, .root_input_slew_ns = .03, .max_cap_pf = 3.0};
  icts::FastSTA authority;
  authority.bindEnvironment(environment);
  const icts::FastStaBuildInput original_input{
      .clock = &original_clock, .route_geometry = &original_route, .timing_graph = &graph, .constraints = &constraints, .require_power = true};
  const auto original = authority.buildContext(original_input);
  if (!original.context_id.has_value()) {
    FAIL() << original.failure_reason;
  }
  const auto original_graph = authority.collectClockGraph(*original.context_id);
  ASSERT_TRUE(original_graph.has_value());
  const auto unchanged = authority.beginContextTransaction(*original.context_id);
  if (!unchanged.context_id.has_value()) {
    FAIL() << unchanged.failure_reason;
  }
  ASSERT_TRUE(authority.synchronizeClockContext(*unchanged.context_id, original_input).ok());
  auto changed_constraints = constraints;
  changed_constraints.clock_transitions.push_back({.clocks = {{.kind = icts::SdcObjectKind::kClock, .name = "ROOT"}}, .value_ns = .2});
  auto changed_input = original_input;
  changed_input.constraints = &changed_constraints;
  const auto stale_constraints = authority.synchronizeClockContext(*unchanged.context_id, changed_input);
  EXPECT_FALSE(stale_constraints.ok());
  EXPECT_EQ(stale_constraints.failure_reason, "clock_topology_constraint_input_changed");
  changed_input = original_input;
  changed_input.propagate_all_clocks = true;
  EXPECT_FALSE(authority.synchronizeClockContext(*unchanged.context_id, changed_input).ok());
  ASSERT_TRUE(authority.discardContextTransaction(*unchanged.context_id));
  auto timing_only_input = original_input;
  timing_only_input.require_power = false;
  const auto timing_only = authority.buildContext(timing_only_input);
  if (!timing_only.context_id.has_value()) {
    FAIL() << timing_only.failure_reason;
  }
  const auto incomplete_power = authority.beginContextTransaction(*timing_only.context_id);
  if (!incomplete_power.context_id.has_value()) {
    FAIL() << incomplete_power.failure_reason;
  }
  const auto missing_power = authority.synchronizeClockContext(*incomplete_power.context_id, original_input);
  EXPECT_FALSE(missing_power.ok());
  EXPECT_EQ(missing_power.failure_reason, "clock_topology_complete_power_unavailable");
  ASSERT_TRUE(authority.discardContextTransaction(*incomplete_power.context_id));

  icts::Inst buffer("cts", "GOODBUF", icts::InstType::kBuffer, {1000, 0});
  icts::Pin buffer_in("A", icts::PinType::kIn, {1000, 0}, &buffer);
  icts::Pin buffer_out("Y", icts::PinType::kOut, {1000, 0}, &buffer);
  buffer.add_pin(&buffer_in);
  buffer.add_pin(&buffer_out);
  icts::Net next_root("root");
  next_root.set_driver(&source);
  next_root.set_loads({&buffer_in});
  icts::Net leaf("leaf");
  leaf.set_driver(&buffer_out);
  leaf.set_loads({&sink});
  icts::Clock next_clock("ROOT", "root");
  next_clock.set_clock_period_ns(1.0);
  next_clock.set_clock_source(&source);
  next_clock.set_clock_source_net(&next_root);
  next_clock.add_load(&sink);
  next_clock.add_net(&next_root);
  next_clock.add_net(&leaf);
  ASSERT_TRUE(next_clock.addPropagationArc({.inst = &buffer, .input_pin = &buffer_in, .output_pin = &buffer_out}).ok());
  const icts::FastStaClockRouteGeometry next_route{
      .design_dbu_per_um = 1000,
      .clock_nets
      = {{.net_name = "root",
          .routed_segments = {{.begin = {0, 0}, .end = {1000, 0}, .resistance_ohm = 10, .capacitance_pf = .01, .electrical_values_valid = true}}},
         {.net_name = "leaf",
          .routed_segments = {{.begin = {1000, 0}, .end = {2000, 0}, .resistance_ohm = 10, .capacitance_pf = .01, .electrical_values_valid = true}}}}};
  const icts::FastStaBuildInput next_input{
      .clock = &next_clock, .route_geometry = &next_route, .timing_graph = &graph, .constraints = &constraints, .require_power = true};
  const auto cold = authority.buildContext(next_input);
  if (!cold.context_id.has_value()) {
    FAIL() << cold.failure_reason;
  }
  const auto cold_graph = authority.collectClockGraph(*cold.context_id);
  ASSERT_TRUE(cold_graph.has_value());
  const auto compare_graphs = [&](const std::optional<icts::FastStaClockGraph>& expected, const std::optional<icts::FastStaClockGraph>& actual) -> void {
    ASSERT_TRUE(expected.has_value());
    ASSERT_TRUE(actual.has_value());
    ASSERT_EQ(expected->nodes.size(), actual->nodes.size());
    for (const auto& expected_node : expected->nodes) {
      const auto found = std::ranges::find_if(actual->nodes, [&](const auto& other) -> bool { return expected_node.name == other.name; });
      ASSERT_NE(found, actual->nodes.end()) << expected_node.name;
      EXPECT_EQ(expected_node.arrival_ns.has_value(), found->arrival_ns.has_value()) << expected_node.name;
      if (expected_node.arrival_ns.has_value() && found->arrival_ns.has_value()) {
        EXPECT_DOUBLE_EQ(*expected_node.arrival_ns, *found->arrival_ns) << expected_node.name;
      }
      if (expected_node.slew_ns.has_value() && found->slew_ns.has_value()) {
        EXPECT_DOUBLE_EQ(*expected_node.slew_ns, *found->slew_ns) << expected_node.name;
      }
    }
  };
  const auto reused = authority.buildContext(next_input, cold.context_id);
  if (!reused.context_id.has_value()) {
    FAIL() << reused.failure_reason;
    return;
  }
  compare_graphs(cold_graph, authority.collectClockGraph(*reused.context_id));
  EXPECT_FALSE(authority.buildContext(next_input, icts::kInvalidFastStaContextId).ok());
  // Same pin names and positions do not certify the same access geometry or
  // receiver load after a master change. Both incident nets must be repriced.
  buffer.set_cell_master("SLOWBUF");
  const auto master_cold = authority.buildContext(next_input);
  const auto master_reused = authority.buildContext(next_input, cold.context_id);
  if (!master_cold.context_id.has_value()) {
    FAIL() << master_cold.failure_reason;
    return;
  }
  if (!master_reused.context_id.has_value()) {
    FAIL() << master_reused.failure_reason;
    return;
  }
  compare_graphs(authority.collectClockGraph(*master_cold.context_id), authority.collectClockGraph(*master_reused.context_id));
  buffer.set_cell_master("GOODBUF");
  const auto pending = authority.beginContextTransaction(*original.context_id);
  if (!pending.context_id.has_value()) {
    FAIL() << pending.failure_reason;
  }
  const auto synchronized = authority.synchronizeClockContext(*pending.context_id, next_input, cold.context_id);
  ASSERT_TRUE(synchronized.ok()) << synchronized.failure_reason;
  compare_graphs(cold_graph, authority.collectClockGraph(*pending.context_id));
  compare_graphs(original_graph, authority.collectClockGraph(*original.context_id));
  buffer.set_cell_master("SLOWBUF");
  buffer_in.set_location({1100, 20});
  buffer_out.set_location({1250, 20});
  auto moved_route = next_route;
  moved_route.clock_nets[0].routed_segments
      = {{.begin = {0, 0}, .end = {1100, 0}, .resistance_ohm = 11, .capacitance_pf = .011, .electrical_values_valid = true},
         {.begin = {1100, 0}, .end = {1100, 20}, .resistance_ohm = .2, .capacitance_pf = .0002, .electrical_values_valid = true}};
  moved_route.clock_nets[1].routed_segments
      = {{.begin = {1250, 20}, .end = {2000, 20}, .resistance_ohm = 7.5, .capacitance_pf = .0075, .electrical_values_valid = true},
         {.begin = {2000, 20}, .end = {2000, 0}, .resistance_ohm = .2, .capacitance_pf = .0002, .electrical_values_valid = true}};
  auto moved_input = next_input;
  moved_input.route_geometry = &moved_route;
  const auto moved_cold = authority.buildContext(moved_input);
  if (!moved_cold.context_id.has_value()) {
    FAIL() << moved_cold.failure_reason;
    return;
  }
  const auto moved_graph = authority.collectClockGraph(*moved_cold.context_id);
  const auto moved_reused = authority.buildContext(moved_input, cold.context_id);
  if (!moved_reused.context_id.has_value()) {
    FAIL() << moved_reused.failure_reason;
    return;
  }
  compare_graphs(moved_graph, authority.collectClockGraph(*moved_reused.context_id));
  // The proposal still holds the old route. Changed segments must rebuild
  // even though the old proposal itself remains a valid context.
  const auto moved_sync = authority.synchronizeClockContext(*pending.context_id, moved_input, cold.context_id);
  ASSERT_TRUE(moved_sync.ok()) << moved_sync.failure_reason;
  compare_graphs(moved_graph, authority.collectClockGraph(*pending.context_id));
  compare_graphs(original_graph, authority.collectClockGraph(*original.context_id));
  buffer.set_cell_master("BADBUF");
  EXPECT_FALSE(authority.synchronizeClockContext(*pending.context_id, moved_input).ok());
  buffer.set_cell_master("SLOWBUF");
  compare_graphs(moved_graph, authority.collectClockGraph(*pending.context_id));
  compare_graphs(original_graph, authority.collectClockGraph(*original.context_id));
  ASSERT_TRUE(authority.discardContextTransaction(*pending.context_id));
  compare_graphs(original_graph, authority.collectClockGraph(*original.context_id));
  buffer.set_cell_master("GOODBUF");
  buffer_in.set_location({1000, 0});
  buffer_out.set_location({1000, 0});
  const auto accepted = authority.beginContextTransaction(*original.context_id);
  if (!accepted.context_id.has_value()) {
    FAIL() << accepted.failure_reason;
  }
  ASSERT_TRUE(authority.synchronizeClockContext(*accepted.context_id, next_input).ok());
  ASSERT_TRUE(authority.commitContextTransaction(*accepted.context_id));
  EXPECT_FALSE(authority.collectClockGraph(*original.context_id).has_value());
  compare_graphs(cold_graph, authority.collectClockGraph(*accepted.context_id));

  // Resynthesis replaces the old CTS suffix while preserving every input ID.
  buffer.set_name("cts_replaced");
  buffer.set_cell_master("SLOWBUF");
  const auto replaced_cold = authority.buildContext(next_input);
  if (!replaced_cold.context_id.has_value()) {
    FAIL() << replaced_cold.failure_reason;
  }
  const auto resynthesis = authority.beginContextTransaction(*accepted.context_id);
  if (!resynthesis.context_id.has_value()) {
    FAIL() << resynthesis.failure_reason;
  }
  const auto replaced = authority.synchronizeClockContext(*resynthesis.context_id, next_input);
  ASSERT_TRUE(replaced.ok()) << replaced.failure_reason;
  compare_graphs(authority.collectClockGraph(*replaced_cold.context_id), authority.collectClockGraph(*resynthesis.context_id));
  ASSERT_TRUE(authority.discardContextTransaction(*resynthesis.context_id));
  compare_graphs(cold_graph, authority.collectClockGraph(*accepted.context_id));
  const auto failed = authority.beginContextTransaction(*accepted.context_id);
  if (!failed.context_id.has_value()) {
    FAIL() << failed.failure_reason;
  }
  buffer.set_cell_master("BADBUF");
  const auto rejected = authority.synchronizeClockContext(*failed.context_id, next_input);
  EXPECT_FALSE(rejected.ok());
  EXPECT_TRUE(rejected.failure_reason.starts_with("clock_topology_analysis_failed:")) << rejected.failure_reason;
  compare_graphs(cold_graph, authority.collectClockGraph(*failed.context_id));
  compare_graphs(cold_graph, authority.collectClockGraph(*accepted.context_id));
  ASSERT_TRUE(authority.discardContextTransaction(*failed.context_id));
  buffer.set_cell_master("SLOWBUF");
  const auto replaced_commit = authority.beginContextTransaction(*accepted.context_id);
  if (!replaced_commit.context_id.has_value()) {
    FAIL() << replaced_commit.failure_reason;
  }
  ASSERT_TRUE(authority.synchronizeClockContext(*replaced_commit.context_id, next_input).ok());
  ASSERT_TRUE(authority.commitContextTransaction(*replaced_commit.context_id));
  EXPECT_FALSE(authority.collectClockGraph(*accepted.context_id).has_value());
  compare_graphs(authority.collectClockGraph(*replaced_cold.context_id), authority.collectClockGraph(*replaced_commit.context_id));

  // DataManager's virtual-clock entry has no physical owner, but contains
  // the physical clock overlay and all cross/virtual-clock relations.
  icts::Design original_views;
  *original_views.makeClock("ROOT", "root") = original_clock;
  icts::Design next_views;
  *next_views.makeClock("ROOT", "root") = next_clock;
  auto original_virtual_input = original_input;
  original_virtual_input.clock = nullptr;
  original_virtual_input.committed_design = &original_views;
  auto next_virtual_input = next_input;
  next_virtual_input.clock = nullptr;
  next_virtual_input.committed_design = &next_views;
  const auto original_virtual = authority.buildContext(original_virtual_input);
  if (!original_virtual.context_id.has_value()) {
    FAIL() << original_virtual.failure_reason;
  }
  const auto cold_virtual = authority.buildContext(next_virtual_input);
  if (!cold_virtual.context_id.has_value()) {
    FAIL() << cold_virtual.failure_reason;
  }
  const auto pending_virtual = authority.beginContextTransaction(*original_virtual.context_id);
  if (!pending_virtual.context_id.has_value()) {
    FAIL() << pending_virtual.failure_reason;
  }
  const auto virtual_sync = authority.synchronizeClockContext(*pending_virtual.context_id, next_virtual_input);
  ASSERT_TRUE(virtual_sync.ok()) << virtual_sync.failure_reason;
  ASSERT_TRUE(authority.commitContextTransaction(*pending_virtual.context_id));
  EXPECT_FALSE(authority.queryClockElectricalScope(*original_virtual.context_id).has_value());
  EXPECT_TRUE(authority.queryClockElectricalScope(*pending_virtual.context_id).has_value());

  auto resident = icts::FastStaBuilder::buildContext(environment, original_input);
  if (!resident.context.has_value()) {
    FAIL() << resident.failure_reason;
  }
  ASSERT_TRUE(icts::FastStaTiming::update(*resident.context));
  const auto logic_id = resident.context->node_id_by_name.at("logic/Y");
  const auto data_net_id = resident.context->net_id_by_name.at("data_out");
  const auto* rc_storage = resident.context->nets.at(data_net_id).reducedSignal();
  ASSERT_NE(rc_storage, nullptr);
  auto overlay_input = next_input;
  overlay_input.timing_graph = nullptr;
  auto overlay = icts::FastStaBuilder::buildContext(environment, overlay_input);
  if (!overlay.context.has_value()) {
    FAIL() << overlay.failure_reason;
  }
  ASSERT_FALSE(icts::FastStaBuilder::spliceClockContext(*resident.context, std::move(*overlay.context), constraints).has_value());
  EXPECT_EQ(resident.context->node_id_by_name.at("logic/Y"), logic_id);
  EXPECT_EQ(resident.context->net_id_by_name.at("data_out"), data_net_id);
  EXPECT_EQ(resident.context->nets.at(data_net_id).reducedSignal(), rc_storage);
}

TEST(FastSTATest, SpliceRetiresOnlyManifestPinsAndNetsWithoutShiftingResidentIndices)
{
  const auto make_pin = [](const std::string& name, const std::string& inst_name = "") -> icts::FastStaNode {
    icts::FastStaNode pin;
    pin.setName(name);
    pin.setInstName(inst_name);
    return pin;
  };
  const auto make_net = [](const std::string& name, icts::FastStaNodeId source, icts::FastStaNodeId sink) -> icts::FastStaNet {
    icts::FastStaNet net;
    net.setName(name);
    net.setDriver(source);
    net.mutableLoads().push_back(sink);
    return net;
  };
  icts::FastStaContext resident;
  resident.nodes = {make_pin("clk"), make_pin("buffer/A", "buffer"), make_pin("buffer/Y", "buffer"), make_pin("sink")};
  resident.nodes.at(0).output_net_ids = {0};
  resident.nodes.at(1).incoming_net_id = 0;
  resident.nodes.at(2).output_net_ids = {1};
  resident.nodes.at(3).incoming_net_id = 1;
  resident.node_id_by_name = {{"clk", 0}, {"buffer/A", 1}, {"buffer/Y", 2}, {"sink", 3}};
  resident.nets = {make_net("retired", 0, 1), make_net("survivor", 2, 3)};
  resident.net_id_by_name = {{"retired", 0}, {"survivor", 1}};
  resident.editLogicGraph().arcs.push_back(
      {.from_node_id = 1, .to_node_id = 2, .cell_master = resident.intern("BUF"), .from_port = resident.intern("A"), .to_port = resident.intern("Y")});
  resident.input_node_count = 4;
  resident.input_net_count = 2;
  resident.clock_overlay_node_ids = {0, 1, 2, 3};
  resident.clock_overlay_net_ids = {0, 1};
  resident.clock_domain_initialized = true;
  icts::FastStaContext overlay;
  overlay.nodes = {make_pin("clk"), make_pin("sink")};
  overlay.node_id_by_name = {{"clk", 0}, {"sink", 1}};
  overlay.nets = {make_net("survivor", 0, 1)};
  overlay.net_id_by_name = {{"survivor", 0}};
  const icts::SdcClockData constraints;
  EXPECT_EQ(icts::FastStaBuilder::spliceClockContext(resident, overlay, constraints), "clock_topology_removed_input_pin:buffer/A");
  icts::PreexistingClockEdits receipt;
  receipt.absorbed_insts.emplace("buffer", icts::AbsorbedPreexistingInst{.inst_name = "buffer", .pin_names = {"buffer/A", "buffer/Y"}});
  EXPECT_EQ(icts::FastStaBuilder::spliceClockContext(resident, overlay, constraints, &receipt), "clock_topology_removed_input_net:retired");
  receipt.absorbed_preexisting_net_names.insert("retired");
  overlay.nodes.at(1).location.x_dbu = 100;
  EXPECT_EQ(icts::FastStaBuilder::spliceClockContext(resident, overlay, constraints, &receipt), "clock_topology_changed_input_pin:sink");
  overlay.nodes.at(1).location.x_dbu = 0;
  ASSERT_FALSE(icts::FastStaBuilder::spliceClockContext(resident, std::move(overlay), constraints, &receipt));
  EXPECT_EQ(resident.nodes.size(), 4);
  EXPECT_EQ(resident.nets.size(), 2);
  EXPECT_EQ(resident.node_id_by_name.at("sink"), 3);
  EXPECT_EQ(resident.net_id_by_name.at("survivor"), 1);
  EXPECT_EQ(resident.nets.at(0).domain, icts::FastStaNetDomain::kAbsorbed);
  EXPECT_EQ(resident.nets.at(1).driver_node_id, 0);
  EXPECT_TRUE(resident.logicGraph().arcs.empty());
  EXPECT_FALSE(resident.node_id_by_name.contains("buffer/A"));
  EXPECT_FALSE(resident.net_id_by_name.contains("retired"));
}

TEST(FastSTATest, OptionalPowerDegradesOnMixedPrimaryInputSuppliesAndRecoversAfterBuffering)
{
  const auto base_lib = (std::filesystem::path(__FILE__).parent_path() / "FastSTAContracts.lib").string();
  const auto alt_lib_path = std::filesystem::temp_directory_path() / "icts_fast_sta_alt_supply_test.lib";
  {
    std::ofstream out(alt_lib_path);
    ASSERT_TRUE(out.is_open());
    out << R"(library(FastSTAAltSupply) {
  delay_model : table_lookup;
  time_unit : "1ns";
  capacitive_load_unit(1, pf);
  voltage_unit : "1V";
  current_unit : "1mA";
  leakage_power_unit : "1nW";
  nom_voltage : 1.2;
  nom_temperature : 25;
  nom_process : 1;
  input_threshold_pct_rise : 50;
  input_threshold_pct_fall : 50;
  output_threshold_pct_rise : 50;
  output_threshold_pct_fall : 50;
  slew_lower_threshold_pct_rise : 20;
  slew_upper_threshold_pct_rise : 80;
  slew_lower_threshold_pct_fall : 20;
  slew_upper_threshold_pct_fall : 80;
  cell(ALT_SEQ) {
    area : 10;
    cell_leakage_power : 0;
    pin(CLK) { direction : input; clock : true; capacitance : 0.02; }
  }
}
)";
  }
  struct Cleanup {
    std::filesystem::path path;
    ~Cleanup() { std::error_code ec; std::filesystem::remove(path, ec); }
  } cleanup{alt_lib_path};

  dmInst->get_config().set_lib_paths({base_lib, alt_lib_path.string()});
  ASSERT_TRUE(dmInst->readLib({base_lib, alt_lib_path.string()}));

  idb::IdbLayout layout;
  layout.get_units()->set_microns_dbu(1000);
  for (const auto* name : {"GOODBUF", "SEQ", "ALT_SEQ"}) {
    auto* master = layout.get_cell_master_list()->set_cell_master(name);
    master->set_width(1000U);
    master->set_height(1000U);
  }
  icts::Wrapper wrapper;
  wrapper.set_idb_layout(&layout);

  icts::Pin source("clk", icts::PinType::kIn, {0, 0}, nullptr, nullptr, true);
  icts::Inst seq_inst("end", "SEQ", icts::InstType::kFlipFlop, {2000, 0});
  icts::Pin seq_clk("CLK", icts::PinType::kIn, {2000, 0}, &seq_inst);
  seq_inst.add_pin(&seq_clk);
  icts::Inst alt_inst("mem", "ALT_SEQ", icts::InstType::kFlipFlop, {2000, 1000});
  icts::Pin alt_clk("CLK", icts::PinType::kIn, {2000, 1000}, &alt_inst);
  alt_inst.add_pin(&alt_clk);

  icts::Net root("root");
  root.set_driver(&source);
  root.set_loads({&seq_clk, &alt_clk});
  icts::Clock mixed_clock("ROOT", "root");
  mixed_clock.set_clock_period_ns(1.0);
  mixed_clock.set_clock_source(&source);
  mixed_clock.set_clock_source_net(&root);
  mixed_clock.add_load(&seq_clk);
  mixed_clock.add_load(&alt_clk);
  mixed_clock.add_net(&root);

  const icts::FastStaClockRouteGeometry mixed_route{
      .design_dbu_per_um = 1000,
      .clock_nets = {{.net_name = "root",
                      .routed_segments = {{.begin = {0, 0}, .end = {2000, 0}, .resistance_ohm = 20, .capacitance_pf = .02, .electrical_values_valid = true},
                                          {.begin = {2000, 0}, .end = {2000, 1000}, .resistance_ohm = 10, .capacitance_pf = .01, .electrical_values_valid = true}}}}};

  icts::WrapperTimingGraph graph;
  graph.status = icts::WrapperTimingGraphStatus::kComplete;
  graph.nodes = {{.pin_name = "clk", .input = true, .top_level = true},
                 {.pin_name = "end/CLK",
                  .inst_name = "end",
                  .cell_master = "SEQ",
                  .x_dbu = 2000,
                  .input_cap_pf = .01,
                  .input_cap_pf_by_timing = {{{.01, .01}, {.01, .01}}},
                  .input = true,
                  .port_name = "CLK",
                  .clock_pin = true,
                  .input_cap_profile_available = true},
                 {.pin_name = "mem/CLK",
                  .inst_name = "mem",
                  .cell_master = "ALT_SEQ",
                  .x_dbu = 2000,
                  .y_dbu = 1000,
                  .input_cap_pf = .02,
                  .input_cap_pf_by_timing = {{{.02, .02}, {.02, .02}}},
                  .input = true,
                  .port_name = "CLK",
                  .clock_pin = true,
                  .input_cap_profile_available = true}};
  graph.nets = {{.net_name = "root",
                 .driver_pin = "clk",
                 .load_pins = {"end/CLK", "mem/CLK"},
                 .rc_segments = {{.begin_x_dbu = 0, .end_x_dbu = 2000, .resistance_ohm = 20, .capacitance_pf = .02},
                                 {.begin_x_dbu = 2000, .end_x_dbu = 2000, .end_y_dbu = 1000, .resistance_ohm = 10, .capacitance_pf = .01}}}};

  icts::SdcClockData constraints;
  constraints.clocks.push_back({.clock_name = "ROOT",
                                .targets = {{.kind = icts::SdcObjectKind::kPort, .name = "clk"}},
                                .generated_sources = {},
                                .period_ns = 1.0,
                                .period_resolved = true,
                                .waveform_ns = {0.0, 0.5},
                                .generated_edges = {},
                                .generated_edge_shifts_ns = {},
                                .waveform_resolved = true});
  constraints.propagated_clocks.push_back({.kind = icts::SdcObjectKind::kClock, .name = "ROOT"});

  const icts::FastStaEnvironment environment{.wrapper = &wrapper, .dbu_per_um = 1000, .routing_layer = 1, .root_input_slew_ns = .03, .max_cap_pf = 3.0};
  icts::FastSTA authority;
  authority.bindEnvironment(environment);

  // Strict require_power=true still fails closed on mixed primary-input supplies.
  const auto strict = authority.buildContext({.clock = &mixed_clock,
                                              .route_geometry = &mixed_route,
                                              .timing_graph = &graph,
                                              .constraints = &constraints,
                                              .require_power = true});
  EXPECT_FALSE(strict.ok());
  EXPECT_EQ(strict.failure_reason, "power_analysis_unavailable:ROOT");

  // Best-effort optional_power=true degrades cleanly to timing-only instead of aborting.
  const auto degraded = authority.buildContext({.clock = &mixed_clock,
                                                .route_geometry = &mixed_route,
                                                .timing_graph = &graph,
                                                .constraints = &constraints,
                                                .require_power = false,
                                                .optional_power = true});
  ASSERT_TRUE(degraded.ok()) << degraded.failure_reason;
  ASSERT_TRUE(degraded.context_id.has_value());
  ASSERT_TRUE(authority.collectClockGraph(*degraded.context_id).has_value());

  // Buffering the primary-input root onto a uniform-supply driver lets optional_power recover power cleanly.
  icts::Inst buffer("cts_root", "GOODBUF", icts::InstType::kBuffer, {1000, 0});
  icts::Pin buffer_in("A", icts::PinType::kIn, {1000, 0}, &buffer);
  icts::Pin buffer_out("Y", icts::PinType::kOut, {1000, 0}, &buffer);
  buffer.add_pin(&buffer_in);
  buffer.add_pin(&buffer_out);
  icts::Net buf_root("root");
  buf_root.set_driver(&source);
  buf_root.set_loads({&buffer_in});
  icts::Net buf_leaf("leaf");
  buf_leaf.set_driver(&buffer_out);
  buf_leaf.set_loads({&seq_clk, &alt_clk});
  icts::Clock buffered_clock("ROOT", "root");
  buffered_clock.set_clock_period_ns(1.0);
  buffered_clock.set_clock_source(&source);
  buffered_clock.set_clock_source_net(&buf_root);
  buffered_clock.add_load(&seq_clk);
  buffered_clock.add_load(&alt_clk);
  buffered_clock.add_net(&buf_root);
  buffered_clock.add_net(&buf_leaf);
  ASSERT_TRUE(buffered_clock.addPropagationArc({.inst = &buffer, .input_pin = &buffer_in, .output_pin = &buffer_out}).ok());
  const icts::FastStaClockRouteGeometry buffered_route{
      .design_dbu_per_um = 1000,
      .clock_nets = {{.net_name = "root",
                      .routed_segments = {{.begin = {0, 0}, .end = {1000, 0}, .resistance_ohm = 10, .capacitance_pf = .01, .electrical_values_valid = true}}},
                     {.net_name = "leaf",
                      .routed_segments = {{.begin = {1000, 0}, .end = {2000, 0}, .resistance_ohm = 10, .capacitance_pf = .01, .electrical_values_valid = true},
                                          {.begin = {2000, 0}, .end = {2000, 1000}, .resistance_ohm = 10, .capacitance_pf = .01, .electrical_values_valid = true}}}}};

  const auto pending = authority.beginContextTransaction(*degraded.context_id);
  ASSERT_TRUE(pending.ok()) << pending.failure_reason;
  const auto synced = authority.synchronizeClockContext(*pending.context_id,
                                                        {.clock = &buffered_clock,
                                                         .route_geometry = &buffered_route,
                                                         .timing_graph = &graph,
                                                         .constraints = &constraints,
                                                         .require_power = false,
                                                         .optional_power = true});
  ASSERT_TRUE(synced.ok()) << synced.failure_reason;
  ASSERT_TRUE(authority.commitContextTransaction(*pending.context_id));
  ASSERT_TRUE(authority.collectClockGraph(*pending.context_id).has_value());

  // Confirm power_valid actually recovered to true on the committed buffered context.
  const auto verify_power = authority.beginContextTransaction(*pending.context_id);
  ASSERT_TRUE(verify_power.ok()) << verify_power.failure_reason;
  const auto power_ready = authority.synchronizeClockContext(*verify_power.context_id,
                                                             {.clock = &buffered_clock,
                                                              .route_geometry = &buffered_route,
                                                              .timing_graph = &graph,
                                                              .constraints = &constraints,
                                                              .require_power = true});
  ASSERT_TRUE(power_ready.ok()) << power_ready.failure_reason;
  ASSERT_TRUE(authority.discardContextTransaction(*verify_power.context_id));

  // Uniform-supply buffered tree also passes strict require_power=true with identical timing.
  const auto strict_buffered = authority.buildContext({.clock = &buffered_clock,
                                                       .route_geometry = &buffered_route,
                                                       .timing_graph = &graph,
                                                       .constraints = &constraints,
                                                       .require_power = true});
  ASSERT_TRUE(strict_buffered.ok()) << strict_buffered.failure_reason;
}

}  // namespace
}  // namespace icts_test
