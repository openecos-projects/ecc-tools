// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <queue>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "FastSTA.hh"
#include "IdbCellMaster.h"
#include "IdbLayout.h"
#include "IdbUnits.h"
#include "TimingConstraints.hh"
#include "design/Clock.hh"
#include "design/Design.hh"
#include "design/Inst.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "dm_config.h"
#include "fixture/FastSTATestModel.hh"
#include "gtest/gtest.h"
#include "idm.h"
#include "io/Wrapper.hh"
#include "state/FastSTAClockState.hh"
#include "timing/FastSTAClockPropagation.hh"
#include "timing/FastSTAConstraints.hh"

namespace icts {
struct FastSTAClockGraphTestAccess
{
  static auto prepareClockScopes(FastSTA& sta, FastStaContextId owner, bool include_declarations) -> bool
  {
    return sta.prepareClockScopes(owner, include_declarations);
  }

  static auto makeClockScopeHandle(FastSTA& sta, FastStaContextId owner, std::size_t scope) -> FastStaContextId
  {
    return sta.makeClockScopeHandle(owner, scope);
  }
};
}  // namespace icts

namespace icts_test {
namespace {

auto makeInvCell() -> icts::FastStaLibertyCell
{
  auto cell = MakeCell("INV_X1", 0.2, 1.0, 1e-6);
  cell.timing_arc.from_port = "A";
  cell.timing_arc.to_port = "Y";
  cell.timing_arc.positive_unate = false;
  cell.timing_arc.negative_unate = true;
  cell.timing_arc.delay_tables = {
      MakeTable(icts::FastStaLibertyTableKind::kCellDelay, 0.14, icts::FastStaTransition::kRise),
      MakeTable(icts::FastStaLibertyTableKind::kCellDelay, 0.16, icts::FastStaTransition::kFall),
  };
  cell.timing_arc.slew_tables = {
      MakeTable(icts::FastStaLibertyTableKind::kOutputSlew, 0.05, icts::FastStaTransition::kRise),
      MakeTable(icts::FastStaLibertyTableKind::kOutputSlew, 0.06, icts::FastStaTransition::kFall),
  };
  cell.timing_arcs = {cell.timing_arc};
  return cell;
}

auto makeMuxCell() -> icts::FastStaLibertyCell
{
  auto cell = MakeCell("MUX_X1", 0.2, 1.5, 1e-6);
  auto make_arc = [](const std::string& from_port, double rise_d, double fall_d) {
    icts::FastStaLibertyArc arc;
    arc.from_port = from_port;
    arc.to_port = "Y";
    arc.positive_unate = true;
    arc.negative_unate = false;
    arc.delay_tables = {
        MakeTable(icts::FastStaLibertyTableKind::kCellDelay, rise_d, icts::FastStaTransition::kRise),
        MakeTable(icts::FastStaLibertyTableKind::kCellDelay, fall_d, icts::FastStaTransition::kFall),
    };
    arc.slew_tables = {
        MakeTable(icts::FastStaLibertyTableKind::kOutputSlew, 0.04, icts::FastStaTransition::kRise),
        MakeTable(icts::FastStaLibertyTableKind::kOutputSlew, 0.05, icts::FastStaTransition::kFall),
    };
    return arc;
  };
  cell.timing_arcs = {make_arc("A", 0.09, 0.11), make_arc("B", 0.12, 0.13)};
  cell.timing_arc = cell.timing_arcs.front();
  return cell;
}

auto makeWideReconvergentContext(std::size_t branch_count, std::size_t workers) -> icts::FastStaContext
{
  icts::FastStaContext context;
  context.worker_count = workers;
  context.clock_name = "clk";
  context.clock_net_name = "clk";
  context.clock_period_ns = 10.0;
  context.root_input_slew_ns = 0.05;
  context.liberty_cell_by_master["INV_X1"] = makeInvCell();
  context.liberty_cell_by_master["MUX_X1"] = makeMuxCell();

  auto make_net = [](std::string name, icts::FastStaNodeId driver, std::vector<icts::FastStaNodeId> loads, double wire_delay_ns) {
    icts::FastStaNet net;
    net.setName(std::move(name));
    net.setDriver(driver);
    net.mutableLoads() = loads;
    net.editLoadRcNodes().resize(loads.size());
    for (std::size_t idx = 0U; idx < loads.size(); ++idx) {
      net.editLoadRcNodes().at(idx) = idx;
      net.editParasitic().rc_nodes.push_back(MakeRcNode("rc_" + std::to_string(idx), 0.02, 0.05, 0.07, wire_delay_ns, loads.at(idx)));
    }
    net.editParasitic().pi = icts::FastStaPiModel{.near_cap_pf = 0.02, .resistance_ohm = 50.0, .far_cap_pf = 0.05};
    net.editParasitic().editDriverPiByTiming() = {{{{net.parasitic().pi, net.parasitic().pi}}, {{net.parasitic().pi, net.parasitic().pi}}}};
    net.editParasitic().pre_reduced_pi_elmore = true;
    net.editParasitic().valid = true;
    return net;
  };

  context.source_node_id = 0U;
  context.clock_source_node_ids = {0U};
  context.nodes.push_back(MakeNode(icts::FastStaNodeKind::kSource, "clk", "", "clk", "", {}, 0.0, icts::kInvalidFastStaNetId, {0U}));
  std::vector<icts::FastStaNodeId> root_loads;
  root_loads.reserve(branch_count * 2U);
  context.nets.push_back({});  // placeholder for root net 0

  for (std::size_t i = 0U; i < branch_count; ++i) {
    const std::string tag = std::to_string(i);
    const auto inv_in_id = static_cast<icts::FastStaNodeId>(context.nodes.size());
    const auto inv_out_id = inv_in_id + 1U;
    const auto mux_a_id = inv_in_id + 2U;
    const auto mux_b_id = inv_in_id + 3U;
    const auto mux_y_id = inv_in_id + 4U;
    const auto sink_id = inv_in_id + 5U;

    const auto inv_net_id = static_cast<icts::FastStaNetId>(context.nets.size());
    const auto mux_net_id = inv_net_id + 1U;

    context.nodes.push_back(MakeNode(icts::FastStaNodeKind::kBufferInput, "u_inv_" + tag + "/A", "u_inv_" + tag, "A", "INV_X1", {}, 0.2, 0U, {}));
    context.nodes.push_back(MakeNode(icts::FastStaNodeKind::kBufferOutput, "u_inv_" + tag + "/Y", "u_inv_" + tag, "Y", "INV_X1", {}, 0.0,
                                     icts::kInvalidFastStaNetId, {inv_net_id}));
    context.nodes.push_back(MakeNode(icts::FastStaNodeKind::kBufferInput, "u_mux_" + tag + "/A", "u_mux_" + tag, "A", "MUX_X1", {}, 0.2, inv_net_id, {}));
    context.nodes.push_back(MakeNode(icts::FastStaNodeKind::kBufferInput, "u_mux_" + tag + "/B", "u_mux_" + tag, "B", "MUX_X1", {}, 0.2, 0U, {}));
    context.nodes.push_back(MakeNode(icts::FastStaNodeKind::kBufferOutput, "u_mux_" + tag + "/Y", "u_mux_" + tag, "Y", "MUX_X1", {}, 0.0,
                                     icts::kInvalidFastStaNetId, {mux_net_id}));
    context.nodes.push_back(MakeNode(icts::FastStaNodeKind::kSink, "u_sink_" + tag + "/CK", "u_sink_" + tag, "CK", "", {}, 0.1, mux_net_id, {}));

    root_loads.push_back(inv_in_id);
    root_loads.push_back(mux_b_id);

    context.nets.push_back(make_net("n_inv_" + tag, inv_out_id, {mux_a_id}, 0.01 + 0.0001 * static_cast<double>(i % 7U)));
    context.nets.push_back(make_net("n_mux_" + tag, mux_y_id, {sink_id}, 0.01));

    context.buffer_input_node_id_by_inst.emplace("u_inv_" + tag, inv_in_id);
    context.buffer_output_node_id_by_inst.emplace("u_inv_" + tag, inv_out_id);
    context.buffer_input_node_id_by_inst.emplace("u_mux_" + tag, mux_b_id);
    context.buffer_output_node_id_by_inst.emplace("u_mux_" + tag, mux_y_id);

    context.clock_cell_output_by_input.emplace(inv_in_id, inv_out_id);
    context.clock_cell_output_by_input.emplace(mux_a_id, mux_y_id);
    context.clock_cell_output_by_input.emplace(mux_b_id, mux_y_id);
    context.clock_cell_inputs_by_output[inv_out_id] = {icts::FastStaClockCellArc{.input_node_id = inv_in_id, .from_port = "A", .to_port = "Y"}};
    context.clock_cell_inputs_by_output[mux_y_id] = {
        icts::FastStaClockCellArc{.input_node_id = mux_a_id, .from_port = "A", .to_port = "Y"},
        icts::FastStaClockCellArc{.input_node_id = mux_b_id, .from_port = "B", .to_port = "Y"},
    };
  }
  context.nets.at(0U) = make_net("clk", 0U, root_loads, 0.01);

  for (icts::FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
    context.nodes.at(id).setPortName(context.nodes.at(id).pinName());
    context.nodes.at(id).editSide().clock_name = "clk";
    context.node_id_by_name.emplace(context.nodes.at(id).name(), id);
  }
  for (icts::FastStaNetId id = 0U; id < context.nets.size(); ++id) {
    context.net_id_by_name.emplace(context.nets.at(id).name(), id);
  }
  context.has_reconvergent_clock_cells = true;

  icts::SdcClockDecl clk_decl;
  clk_decl.kind = icts::SdcClockDecl::Kind::kPrimary;
  clk_decl.clock_name = "clk";
  clk_decl.period_ns = 10.0;
  clk_decl.period_resolved = true;
  clk_decl.waveform_ns = {0.0, 5.0};
  clk_decl.waveform_resolved = true;
  clk_decl.targets = {{.kind = icts::SdcObjectKind::kPort, .name = "clk"}};
  context.constraints.clocks = {std::move(clk_decl)};
  context.constraints.propagated_clocks = {{.kind = icts::SdcObjectKind::kClock, .name = "clk"}};
  return context;
}

TEST(FastSTAConcurrencyTest, ParallelMultiClockScopeQueriesAreThreadSafeAndIsolated)
{
  const auto lib_path = (std::filesystem::path(__FILE__).parent_path() / "FastSTAContracts.lib").string();
  dmInst->get_config().set_lib_paths({lib_path});
  ASSERT_TRUE(dmInst->readLib({lib_path}));

  idb::IdbLayout layout;
  layout.get_units()->set_microns_dbu(1000);
  for (const auto* name : {"GOODBUF", "SLOWBUF", "SEQ"}) {
    auto* master = layout.get_cell_master_list()->set_cell_master(name);
    master->set_width(1000U);
    master->set_height(1000U);
  }
  icts::Wrapper wrapper;
  wrapper.set_idb_layout(&layout);

  // Build 3 independent clocks in a committed Design sharing one FastSTA context with distinct clock_scopes.
  icts::Design design;
  auto add_design_clock = [&](const std::string& clk_name, const std::string& clk_port, const std::string& ff_name, const std::string& buf_name,
                              const std::string& buf_master, double period_ns, int y_dbu) -> icts::Clock* {
    auto* src = design.commitPin(std::make_unique<icts::Pin>(clk_port, icts::PinType::kIn, icts::Point<int>{0, y_dbu}, nullptr, nullptr, true));
    auto* buf = design.commitInst(std::make_unique<icts::Inst>(buf_name, buf_master, icts::InstType::kBuffer, icts::Point<int>{1000, y_dbu}));
    auto* buf_in = design.commitPin(std::make_unique<icts::Pin>("A", icts::PinType::kIn, icts::Point<int>{1000, y_dbu}, buf));
    auto* buf_out = design.commitPin(std::make_unique<icts::Pin>("Y", icts::PinType::kOut, icts::Point<int>{1000, y_dbu}, buf));
    buf->add_pin(buf_in);
    buf->add_pin(buf_out);
    auto* ff = design.commitInst(std::make_unique<icts::Inst>(ff_name, "SEQ", icts::InstType::kFlipFlop, icts::Point<int>{2000, y_dbu}));
    auto* sink = design.commitPin(std::make_unique<icts::Pin>("CLK", icts::PinType::kIn, icts::Point<int>{2000, y_dbu}, ff));
    ff->add_pin(sink);
    auto* net_root = design.commitNet(std::make_unique<icts::Net>(clk_port));
    net_root->set_driver(src);
    net_root->set_loads({buf_in});
    auto* net_leaf = design.commitNet(std::make_unique<icts::Net>(clk_port + "_leaf"));
    net_leaf->set_driver(buf_out);
    net_leaf->set_loads({sink});
    auto* clock = design.makeClock(clk_name, clk_port);
    clock->set_clock_period_ns(period_ns);
    clock->set_clock_source(src);
    clock->set_clock_source_net(net_root);
    clock->add_load(sink);
    clock->add_net(net_root);
    clock->add_net(net_leaf);
    return clock;
  };
  auto* clock_a = add_design_clock("CLK_A", "clk_a", "ff_a", "buf_a", "GOODBUF", 1.0, 0);
  (void) add_design_clock("CLK_B", "clk_b", "ff_b", "buf_b", "SLOWBUF", 2.0, 2000);
  (void) add_design_clock("CLK_C", "clk_c", "ff_c", "buf_c", "GOODBUF", 3.0, 4000);

  icts::WrapperTimingGraph graph;
  graph.status = icts::WrapperTimingGraphStatus::kComplete;
  const auto add_clock_domain = [&](const std::string& clk_port, const std::string& ff_name, const std::string& buf_name,
                                    const std::string& buf_master, int y_dbu) {
    graph.nodes.push_back({.pin_name = clk_port, .y_dbu = y_dbu, .input = true, .top_level = true});
    graph.nodes.push_back({.pin_name = buf_name + "/A",
                           .inst_name = buf_name,
                           .cell_master = buf_master,
                           .x_dbu = 1000,
                           .y_dbu = y_dbu,
                           .input_cap_pf = 0.01,
                           .input_cap_pf_by_timing = {{{0.01, 0.01}, {0.01, 0.01}}},
                           .input = true,
                           .port_name = "A",
                           .input_cap_profile_available = true});
    graph.nodes.push_back({.pin_name = buf_name + "/Y",
                           .inst_name = buf_name,
                           .cell_master = buf_master,
                           .x_dbu = 1000,
                           .y_dbu = y_dbu,
                           .output = true,
                           .port_name = "Y",
                           .logic_function = "A"});
    graph.nodes.push_back({.pin_name = ff_name + "/CLK",
                           .inst_name = ff_name,
                           .cell_master = "SEQ",
                           .x_dbu = 2000,
                           .y_dbu = y_dbu,
                           .input_cap_pf = 0.01,
                           .input_cap_pf_by_timing = {{{0.01, 0.01}, {0.01, 0.01}}},
                           .input = true,
                           .port_name = "CLK",
                           .clock_pin = true,
                           .input_cap_profile_available = true});
    graph.nodes.push_back({.pin_name = ff_name + "/Q",
                           .inst_name = ff_name,
                           .cell_master = "SEQ",
                           .x_dbu = 2000,
                           .y_dbu = y_dbu,
                           .output = true,
                           .port_name = "Q",
                           .logic_function = "IQ"});
    graph.nodes.push_back({.pin_name = ff_name + "/D",
                           .inst_name = ff_name,
                           .cell_master = "SEQ",
                           .x_dbu = 2000,
                           .y_dbu = y_dbu + 500,
                           .input_cap_pf = 0.01,
                           .input_cap_pf_by_timing = {{{0.01, 0.01}, {0.01, 0.01}}},
                           .input = true,
                           .port_name = "D",
                           .input_cap_profile_available = true});
    graph.nets.push_back({.net_name = clk_port,
                          .driver_pin = clk_port,
                          .load_pins = {buf_name + "/A"},
                          .rc_segments = {{.begin_x_dbu = 0, .begin_y_dbu = y_dbu, .end_x_dbu = 1000, .end_y_dbu = y_dbu, .resistance_ohm = 10, .capacitance_pf = 0.01}}});
    graph.nets.push_back({.net_name = clk_port + "_leaf",
                          .driver_pin = buf_name + "/Y",
                          .load_pins = {ff_name + "/CLK"},
                          .rc_segments = {{.begin_x_dbu = 1000, .begin_y_dbu = y_dbu, .end_x_dbu = 2000, .end_y_dbu = y_dbu, .resistance_ohm = 10, .capacitance_pf = 0.01}}});
    graph.nets.push_back({.net_name = ff_name + "_d",
                          .driver_pin = ff_name + "/Q",
                          .load_pins = {ff_name + "/D"},
                          .rc_segments = {{.begin_x_dbu = 2000, .begin_y_dbu = y_dbu, .end_x_dbu = 2000, .end_y_dbu = y_dbu + 500, .resistance_ohm = 5, .capacitance_pf = 0.01}}});
    graph.arcs.push_back({.inst_name = buf_name,
                          .cell_master = buf_master,
                          .input_port = "A",
                          .output_port = "Y",
                          .input_pin = buf_name + "/A",
                          .output_pin = buf_name + "/Y",
                          .positive_unate = true});
    graph.launches.push_back(
        {.inst_name = ff_name, .cell_master = "SEQ", .clock_port = "CLK", .output_port = "Q", .clock_pin = ff_name + "/CLK", .output_pin = ff_name + "/Q"});
    graph.checks.push_back({.inst_name = ff_name,
                            .cell_master = "SEQ",
                            .clock_port = "CLK",
                            .data_port = "D",
                            .clock_pin = ff_name + "/CLK",
                            .data_pin = ff_name + "/D",
                            .kind = icts::WrapperTimingCheckKind::kSetup});
    graph.checks.push_back({.inst_name = ff_name,
                            .cell_master = "SEQ",
                            .clock_port = "CLK",
                            .data_port = "D",
                            .clock_pin = ff_name + "/CLK",
                            .data_pin = ff_name + "/D",
                            .kind = icts::WrapperTimingCheckKind::kHold});
  };
  add_clock_domain("clk_a", "ff_a", "buf_a", "GOODBUF", 0);
  add_clock_domain("clk_b", "ff_b", "buf_b", "SLOWBUF", 2000);
  add_clock_domain("clk_c", "ff_c", "buf_c", "GOODBUF", 4000);

  icts::SdcClockData constraints;
  const std::vector<std::tuple<std::string, std::string, double>> clock_specs{
      {"CLK_A", "clk_a", 1.0},
      {"CLK_B", "clk_b", 2.0},
      {"CLK_C", "clk_c", 3.0},
  };
  for (const auto& [name, port, period] : clock_specs) {
    constraints.clocks.push_back({.clock_name = name,
                                  .targets = {{.kind = icts::SdcObjectKind::kPort, .name = port}},
                                  .generated_sources = {},
                                  .period_ns = period,
                                  .period_resolved = true,
                                  .waveform_ns = {0.0, period * 0.5},
                                  .generated_edges = {},
                                  .generated_edge_shifts_ns = {},
                                  .waveform_resolved = true});
    constraints.propagated_clocks.push_back({.kind = icts::SdcObjectKind::kClock, .name = name});
  }

  icts::FastSTA authority;
  authority.bindEnvironment({.wrapper = &wrapper, .dbu_per_um = 1000, .routing_layer = 1, .root_input_slew_ns = 0.03, .max_cap_pf = 3.0});
  const auto built = authority.buildContext({
      .clock = clock_a,
      .timing_graph = &graph,
      .constraints = &constraints,
      .committed_design = &design,
      .propagate_all_clocks = true,
      .defer_logic_timing = true,
      .collect_clock_scopes = true,
  });
  ASSERT_TRUE(built.ok()) << built.failure_reason;
  ASSERT_TRUE(icts::FastSTAClockGraphTestAccess::prepareClockScopes(authority, *built.context_id, false));

  const icts::FastStaContextId id_a = icts::FastSTAClockGraphTestAccess::makeClockScopeHandle(authority, *built.context_id, 0U);
  const icts::FastStaContextId id_b = icts::FastSTAClockGraphTestAccess::makeClockScopeHandle(authority, *built.context_id, 1U);
  const icts::FastStaContextId id_c = icts::FastSTAClockGraphTestAccess::makeClockScopeHandle(authority, *built.context_id, 2U);

  const std::array<icts::FastStaContextId, 3U> handles{id_a, id_b, id_c};
  const std::array<std::string, 3U> expected_names{"CLK_A", "CLK_B", "CLK_C"};
  const std::array<std::string, 3U> expected_sinks{"ff_a/CLK", "ff_b/CLK", "ff_c/CLK"};

  // Capture golden single-threaded baselines first.
  std::array<icts::FastStaClockGraph, 3U> baselines;
  for (std::size_t i = 0U; i < 3U; ++i) {
    auto g = authority.collectClockGraph(handles[i], true);
    ASSERT_TRUE(g.has_value());
    EXPECT_EQ(g->clock_name, expected_names[i]);
    baselines[i] = std::move(*g);
  }

  // Stress concurrent const queries across all 3 scope handles on the same shared FastStaContext.
  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  constexpr int kThreads = 6;
  constexpr int kIters = 80;
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t]() {
      const std::size_t idx = static_cast<std::size_t>(t % 3);
      const auto handle = handles[idx];
      const auto& expected_name = expected_names[idx];
      const auto& expected_sink = expected_sinks[idx];
      for (int iter = 0; iter < kIters; ++iter) {
        const auto graph_res = authority.collectClockGraph(handle, (iter % 2) == 0);
        if (!graph_res || graph_res->clock_name != expected_name || graph_res->nodes.size() != baselines[idx].nodes.size()) {
          ++failures;
          break;
        }
        const auto scope_res = authority.queryClockElectricalScope(handle);
        if (!scope_res || scope_res->node_ids.empty()) {
          ++failures;
          break;
        }
        const auto view_res = authority.clockTimingView(handle);
        if (!view_res || !view_res->find(expected_sink).active()) {
          ++failures;
          break;
        }
        const auto limits_res = authority.collectClockPathLimits(handle);
        if (!limits_res) {
          ++failures;
          break;
        }
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }
  EXPECT_EQ(failures.load(), 0);
}

TEST(FastSTAConcurrencyTest, ParallelPropagateReadyQueueOnReconvergentClockIsRaceFreeAndDeterministic)
{
  constexpr std::size_t kBranches = 160U;  // >= 128 parallel wave threshold in PropagateReadyQueue

  for (const bool clock_only : {false, true}) {
    auto golden = makeWideReconvergentContext(kBranches, 1U);
    icts::fast_sta::SeedClockSources(golden);
    {
      std::queue<icts::FastStaNodeId> ready;
      ready.push(0U);
      icts::fast_sta::PropagateReadyQueue(golden, ready, clock_only);
    }

    for (int run = 0; run < 10; ++run) {
      auto parallel = makeWideReconvergentContext(kBranches, 4U);
      icts::fast_sta::SeedClockSources(parallel);
      std::queue<icts::FastStaNodeId> ready;
      ready.push(0U);
      // Duplicate seed entry tests frontier deduplication as well.
      ready.push(0U);
      icts::fast_sta::PropagateReadyQueue(parallel, ready, clock_only);

      ASSERT_TRUE(TimingStatesMatch(golden, parallel)) << "mismatch on clock_only=" << clock_only << " run=" << run;
      for (std::size_t i = 0U; i < kBranches; ++i) {
        const auto sink_id = static_cast<icts::FastStaNodeId>(1U + i * 6U + 5U);
        const auto& g_sink = golden.nodes.at(sink_id);
        const auto& p_sink = parallel.nodes.at(sink_id);
        ASSERT_TRUE(p_sink.side().late_timing.at(0U).valid);
        ASSERT_TRUE(p_sink.side().late_timing.at(1U).valid);
        EXPECT_EQ(std::bit_cast<std::uint64_t>(p_sink.side().late_timing.at(0U).arrival_ns),
                  std::bit_cast<std::uint64_t>(g_sink.side().late_timing.at(0U).arrival_ns));
        EXPECT_EQ(std::bit_cast<std::uint64_t>(p_sink.side().late_timing.at(1U).arrival_ns),
                  std::bit_cast<std::uint64_t>(g_sink.side().late_timing.at(1U).arrival_ns));
      }
    }
  }

  // Also test duplicate frontier entries with has_reconvergent_clock_cells == false and >= 160 nodes in initial wave!
  auto make_wide_fanout_with_dups = [&](std::size_t workers) {
    auto ctx = makeWideReconvergentContext(kBranches, workers);
    ctx.has_reconvergent_clock_cells = false;
    // Remove the reconvergent mux_a edge so this graph is purely tree-like, then push duplicate loads into ready_nodes.
    for (std::size_t i = 0U; i < kBranches; ++i) {
      const auto mux_y_id = static_cast<icts::FastStaNodeId>(1U + i * 6U + 4U);
      const auto mux_b_id = static_cast<icts::FastStaNodeId>(1U + i * 6U + 3U);
      const auto mux_a_id = static_cast<icts::FastStaNodeId>(1U + i * 6U + 2U);
      ctx.clock_cell_output_by_input.erase(mux_a_id);
      ctx.nodes.at(mux_a_id).kind = icts::FastStaNodeKind::kSink;
      ctx.clock_cell_inputs_by_output[mux_y_id] = {icts::FastStaClockCellArc{.input_node_id = mux_b_id, .from_port = "B", .to_port = "Y"}};
    }
    return ctx;
  };

  auto golden_dup = make_wide_fanout_with_dups(1U);
  icts::fast_sta::SeedClockSources(golden_dup);
  {
    std::queue<icts::FastStaNodeId> ready;
    ready.push(0U);
    icts::fast_sta::PropagateReadyQueue(golden_dup, ready, false);
  }
  for (int run = 0; run < 10; ++run) {
    auto dup_ctx = make_wide_fanout_with_dups(4U);
    icts::fast_sta::SeedClockSources(dup_ctx);
    // Propagate root once to populate wave-1 nodes, then feed duplicated wave-1 frontier (>= 160 entries!) directly.
    std::queue<icts::FastStaNodeId> ready;
    ready.push(0U);
    icts::fast_sta::PropagateReadyQueue(dup_ctx, ready, false);
    std::queue<icts::FastStaNodeId> dup_ready;
    for (std::size_t i = 0U; i < kBranches; ++i) {
      const auto inv_in_id = static_cast<icts::FastStaNodeId>(1U + i * 6U);
      const auto mux_b_id = static_cast<icts::FastStaNodeId>(1U + i * 6U + 3U);
      dup_ready.push(inv_in_id);
      dup_ready.push(inv_in_id);  // duplicate!
      dup_ready.push(mux_b_id);
      dup_ready.push(mux_b_id);  // duplicate!
    }
    icts::fast_sta::PropagateReadyQueue(dup_ctx, dup_ready, false);
    ASSERT_TRUE(TimingStatesMatch(golden_dup, dup_ctx)) << "duplicate-frontier mismatch on run=" << run;
  }
}

}  // namespace
}  // namespace icts_test
