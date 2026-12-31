// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <tuple>

#include "ArrivalLevelPlan.hpp"
#include "DataArrivalPropagator.hpp"
#include "DelayCalculator.hpp"
#include "PathChecker.hpp"
#include "RequiredPropagator.hpp"
#include "TimingAnalyzer.hpp"

namespace {
using namespace ista;
using Clock = std::chrono::steady_clock;
void require(bool condition, const char* message)
{
  if (!condition)
    throw std::runtime_error(message);
}
void same(double a, double b)
{
  require(std::bit_cast<std::uint64_t>(a) == std::bit_cast<std::uint64_t>(b), "parallel timing differs in bits");
}
void same(const TimingPathState& a, const TimingPathState& b)
{
  const auto metadata = [](const auto& state) {
    return std::tuple{state.get_start_point(), state.get_predecessor(), state.get_clock_name(), state.get_crpr_clock_pin(),
      state.get_path_state_tag(), state.get_predecessor_path_state_tag(), state.get_exception_state_list(),
      state.get_predecessor_arc_idx(), state.get_trans_type(), state.get_predecessor_trans_type(), state.get_crpr_clock_trans_type(),
      state.get_launch_clock_trans_type(), state.get_launch_clock_edge_index(), state.get_is_clock_source_path(),
      std::string(state.crprPathTag()), state.exceptionStartClass(), state.get_input_delay()};
  };
  require(metadata(a) == metadata(b), "parallel path identity/predecessor/exception changed");
  same(a.get_arrival(), b.get_arrival());
  same(a.get_slew(), b.get_slew());
  same(a.get_launch_time(), b.get_launch_time());
  same(a.get_launch_source_latency(), b.get_launch_source_latency());
  same(a.get_predecessor_arc_delay(), b.get_predecessor_arc_delay());
  same(a.clockPathBound(), b.clockPathBound());
}
void compare(Database& a, Database& b)
{
  require(a.graph().pathStatesPruned() == b.graph().pathStatesPruned(), "pruning flag changed");
  require(a.graph().captureRequiredClocks() == b.graph().captureRequiredClocks(), "capture safety changed");
  for (std::size_t index = 0; index < a.graph().vertices().size(); ++index) {
    auto& x = a.graph().vertices()[index].get_timing_point();
    auto& y = b.graph().vertices()[index].get_timing_point();
    same(x.get_arrival(), y.get_arrival());
    same(x.get_required(), y.get_required());
    same(x.get_slack(), y.get_slack());
    same(x.get_setup_check_time(), y.get_setup_check_time());
    same(x.get_launch_time(), y.get_launch_time());
    require(x.get_predecessor() == y.get_predecessor() && x.get_predecessor_arc_idx() == y.get_predecessor_arc_idx()
            && x.launchClock() == y.launchClock() && x.get_data_slew_map() == y.get_data_slew_map(), "parallel point metadata changed");
    const auto& left = x.get_path_state_map();
    const auto& right = y.get_path_state_map();
    require(left.size() == right.size(), "parallel mode count changed");
    for (const auto& [mode, sources] : left) {
      require(sources.size() == right.at(mode).size(), "parallel source count changed");
      for (const auto& [source, edges] : sources) {
        require(edges.size() == right.at(mode).at(source).size(), "parallel edge count changed");
        for (const auto& [edge, states] : edges) {
          const auto& other = right.at(mode).at(source).at(edge);
          require(states.size() == other.size(), "parallel tag count changed");
          for (const auto& [tag, state] : states)
            same(state, other.at(tag));
        }
      }
    }
  }
}
Database fixture(int width, int depth, int tags, bool rich)
{
  Database db;
  auto& graph = db.graph();
  const int count = width * depth;
  for (int index = 0; index < count; ++index) {
    const auto name = "v" + std::to_string(index);
    auto& pin = db.network().pins()[name];
    pin.set_full_name(db.strings(), name);
    pin.set_pin_name(db.strings(), name);
    pin.set_is_port(true);
    pin.set_direction(index < width ? PinDirection::kInput : PinDirection::kOutput);
    auto& point = graph.points()[name];
    auto& vertex = graph.vertices().emplace_back();
    vertex.set_pin_name(db.strings(), name);
    vertex.set_timing_point(&point);
    graph.vertexOrder().push_back(index);
    point.get_data_slew_map()[AnalysisType::kMax][TransType::kRise] = .1;
    if (index < width) {
      point.set_arrival((index % 3) * .75e-6);
      for (auto mode : {AnalysisType::kMin, AnalysisType::kMax})
        for (auto source : {PathSourceType::kInput, PathSourceType::kRegister})
          for (auto edge : {TransType::kRise, TransType::kFall}) {
            if (!rich && (mode != AnalysisType::kMax || source != PathSourceType::kInput || edge != TransType::kRise))
              continue;
            for (int tag = 0; tag < tags; ++tag) {
              TimingPathState state;
              const auto clock = "clk" + std::to_string(tag);
              state.set_clock_name(db.strings(), clock);
              state.set_start_point(db.strings(), name);
              state.set_arrival(point.get_arrival() + tag * .01);
              state.set_slew(.1);
              state.set_input_delay(.01);
              state.set_launch_source_latency(.02);
              state.set_launch_time(.03);
              state.set_launch_clock_trans_type(TransType::kRise);
              state.set_trans_type(edge);
              state.set_launch_clock_edge_index(tag % 2);
              state.set_preserve_crpr_path(rich);
              state.set_crpr_clock_pin(db.strings(), "clock_pin_" + std::to_string(tag));
              state.setClockPathBound(.125);
              state.set_exception_state_list(rich ? std::vector<int32_t>{0} : std::vector<int32_t>{});
              const auto key = ExceptionMatcher(db.sdc(), db.network()).makePathStateTag(clock, TransType::kRise,
                  state.get_exception_state_list(), false, state.crprPathTag(), state.get_launch_clock_edge_index());
              state.set_path_state_tag(db.strings(), key);
              point.get_path_state_map()[mode][source][edge][key] = std::move(state);
            }
          }
    }
    if (index >= count - width)
      graph.endpoints().push_back(name);
  }
  const auto add = [&](int from, int to, bool disabled, int variant) {
    Arc arc;
    arc.set_type(ArcType::kNet);
    arc.set_source_pin(db.strings(), "v" + std::to_string(from));
    arc.set_sink_pin(db.strings(), "v" + std::to_string(to));
    arc.set_source_vertex_idx(from);
    arc.set_sink_vertex_idx(to);
    arc.set_is_loop_disable(disabled);
    arc.set_delay(.01 + variant * .75e-6);
    for (auto mode : {AnalysisType::kMin, AnalysisType::kMax})
      for (auto input : {TransType::kRise, TransType::kFall})
        for (auto output : {TransType::kRise, TransType::kFall})
          if (rich || (input == TransType::kRise && output == TransType::kRise))
            arc.get_input_output_delay_map()[mode][input][output] = .01 + variant * .75e-6;
    const auto index = graph.arcs().size();
    graph.vertices()[from].get_outgoing_arc_list().push_back(index);
    graph.vertices()[to].get_incoming_arc_list().insert(graph.vertices()[to].get_incoming_arc_list().begin(), index);
    graph.arcs().push_back(std::move(arc));
  };
  // Build arcs by sink in reverse order. Neither arc ID nor incoming order is
  // the original source-order merge sequence.
  for (int layer = depth - 1; layer > 0; --layer)
    for (int column = width - 1; column >= 0; --column) {
      const int sink = layer * width + column;
      for (int fanin = 2; fanin >= 0; --fanin)
        add((layer - 1) * width + (column + fanin) % width, sink, false, fanin);
      if (layer > 1 && column % 13 == 0)
        add((layer - 2) * width + column, sink, false, 0);
    }
  if (rich) {
    add(count - 1, 0, true, 0);  // Loop-disabled backward edge.
    add(0, width, false, 2);    // Repeated source/sink, preserve outgoing order.
    TimingException exception;
    exception.set_type(TimingExceptionType::kFalsePath);
    TimingExceptionThrough through;
    through.set_objects({{ExceptionObjectType::kPin, "v" + std::to_string(width + 1)}});
    exception.set_through_list({through});
    db.sdc().get_path_exception_list().push_back(exception);
  }
  return db;
}
void required(Database& db, int threads)
{
  Config config;
  DelayCalculator delay(db, config);
  PathChecker check(db, delay);
  RequiredPropagator(db, check, threads).propagate();
}
void regression()
{
  {
    auto wide = fixture(8192, 2, 1, false);
    require(detail::ArrivalLevelPlan(wide).workers(64) == std::min(64, omp_get_thread_limit()), "wide level capped below requested workers");
  }
  // The map key remains the predecessor identity even for imported states
  // whose redundant stored tag is missing or different.
  auto aliases = fixture(1, 2, 1, false);
  auto& launch = aliases.graph().points().at("v0");
  auto& sink = aliases.graph().points().at("v1");
  launch.setLaunchClock(aliases.strings(), "scalar_clock");
  sink.setDefaultClock(aliases.strings(), "reference_clock");
  auto& initial = aliases.graph().points().at("v0").get_path_state_map()[AnalysisType::kMax][PathSourceType::kInput][TransType::kRise];
  const auto predecessor_key = initial.begin()->first;
  initial.begin()->second.set_path_state_tag(aliases.strings(), "");
  DataArrivalPropagator(aliases, 1).propagate();
  require(sink.get_predecessor() == "v0" && sink.launchClock() == "scalar_clock"
              && sink.launchClockId() == launch.launchClockId() && sink.defaultClock() == "reference_clock",
          "arrival did not preserve the scalar winner and independent reference clock");
  bool checked = false;
  for (const auto& [tag, state] : aliases.graph().points().at("v1").get_path_state_map().at(AnalysisType::kMax).at(PathSourceType::kInput).at(TransType::kRise)) {
    require(state.get_predecessor_path_state_tag() == predecessor_key, "indexed predecessor used the stored tag instead of the map key");
    checked = true;
  }
  require(checked, "predecessor identity fixture did not propagate");
  auto original = fixture(256, 5, 2, true);
  auto serial = original;
  DataArrivalPropagator(serial, 1).propagate();
  for (int threads : {2, 4, 8}) {
    auto parallel = original;
    std::atomic<bool> used{false};
    detail::ArrivalLevelPlan plan(parallel);
    require(plan.execute(threads, [&](int) { used.store(true, std::memory_order_relaxed); }), "wide graph failed to select parallel execution");
    require(used.load(), "empty level schedule");
    DataArrivalPropagator(parallel, threads).propagate();
    compare(serial, parallel);
    auto serial_required = serial;
    required(serial_required, 1);
    required(parallel, threads);
    compare(serial_required, parallel);
  }
  auto narrow = fixture(8, 64, 1, false);
  auto reference = narrow;
  DataArrivalPropagator(reference, 1).propagate();
  DataArrivalPropagator(narrow, 8).propagate();
  compare(reference, narrow);
  auto pruning = original;
  for (const auto* name : {"clk0", "clk1"}) {
    auto& clock = pruning.sdc().get_clock_map()[name];
    clock.set_clock_name(name);
    clock.set_period(10.);
    clock.set_fall_edge(5.);
  }
  for (int index = 0; index < 256; ++index)
    for (auto& [mode, sources] : pruning.graph().vertices()[index].get_timing_point().get_path_state_map())
      for (auto& [source, edges] : sources)
        for (auto& [edge, states] : edges) {
          const auto seeded = states;
          for (auto [original_tag, state] : seeded) {
            state.set_arrival(state.get_arrival() + (mode == AnalysisType::kMax ? -1. : 1.));
            state.set_crpr_clock_pin(pruning.strings(), "alternate_" + state.get_crpr_clock_pin());
            const auto tag = ExceptionMatcher(pruning.sdc(), pruning.network()).makePathStateTag(state.get_clock_name(), state.get_launch_clock_trans_type(),
                state.get_exception_state_list(), false, state.crprPathTag(), state.get_launch_clock_edge_index());
            state.set_path_state_tag(pruning.strings(), tag);
            states.emplace(tag, std::move(state));
          }
        }
  auto pruned_serial = pruning;
  DataArrivalPropagator(pruned_serial, 1).propagate();
  DataArrivalPropagator(pruning, 4).propagate();
  require(pruning.graph().pathStatesPruned(), "fixture did not exercise pruning");
  compare(pruned_serial, pruning);
  required(pruned_serial, 1);
  required(pruning, 4);
  compare(pruned_serial, pruning);
  // Invalid/incomplete topological metadata keeps the existing serial path.
  auto partial = original;
  partial.graph().vertexOrder().pop_back();
  auto partial_serial = partial;
  DataArrivalPropagator(partial_serial, 1).propagate();
  DataArrivalPropagator(partial, 8).propagate();
  compare(partial_serial, partial);
  bool caught = false;
  try {
    detail::ArrivalLevelPlan plan(original);
    plan.execute(4, [](int vertex) {
      if (vertex == 0)
        throw std::runtime_error("worker failure");
    });
  } catch (const std::runtime_error&) { caught = true; }
  require(caught, "worker exception did not return to the caller");
  auto inout = fixture(256, 3, 1, false);
  auto& graph = inout.graph();
  const int receiver = 256, driver = graph.vertices().size();
  const auto name = graph.vertices()[receiver].get_pin_name();
  inout.network().pins().at(name).set_direction(PinDirection::kInout);
  auto& output = graph.vertices().emplace_back();
  output.set_pin_name(inout.strings(), name);
  output.set_is_driver(true);
  output.set_timing_point(&graph.driverPoints()[name]);
  output.get_outgoing_arc_list() = std::move(graph.vertices()[receiver].get_outgoing_arc_list());
  for (auto index : output.get_outgoing_arc_list())
    graph.arcs()[index].set_source_vertex_idx(driver);
  Arc pad;
  pad.set_type(ArcType::kCell);
  pad.set_source_pin(inout.strings(), name);
  pad.set_sink_pin(inout.strings(), name);
  pad.set_source_vertex_idx(receiver);
  pad.set_sink_vertex_idx(driver);
  pad.set_delay(.01);
  pad.get_input_output_delay_map()[AnalysisType::kMax][TransType::kRise][TransType::kRise] = .01;
  graph.vertices()[receiver].get_outgoing_arc_list().push_back(graph.arcs().size());
  output.get_incoming_arc_list().push_back(graph.arcs().size());
  graph.arcs().push_back(std::move(pad));
  graph.vertexOrder().insert(graph.vertexOrder().begin() + receiver + 1, driver);
  auto inout_serial = inout;
  DataArrivalPropagator(inout_serial, 1).propagate();
  require(detail::ArrivalLevelPlan(inout).workers(4) > 1, "inout fixture missed parallel execution");
  DataArrivalPropagator(inout, 4).propagate();
  compare(inout_serial, inout);
  auto latch = inout;
  auto& latch_arc = latch.graph().arcs().back();
  latch_arc.set_owner_name(latch.strings(), "latch");
  latch_arc.setLibertyArcId(latch.strings(), LibertyArcId{"LATCH", 0});
  TimingCellArc latch_data;
  latch_data.set_is_latch_data_arc(true);
  latch.liberty().get_cell_map()["LATCH"].get_cell_arc_list().push_back(latch_data);
  auto& latch_inst = latch.network().instances()["latch"];
  latch_inst.set_instance_name("latch");
  latch_inst.set_cell_name("LATCH");
  latch_inst.set_is_sequential(true);
  latch_inst.set_clock_pin_name("v0");
  auto& latch_clk_state = latch.graph().points().at("v0").get_clock_state("clk0");
  latch_clk_state.is_source_path_only = false;
  latch_clk_state.arrival_map[AnalysisType::kMax][TransType::kRise] = 0.05;
  latch_clk_state.arrival_map[AnalysisType::kMax][TransType::kFall] = 5.05;
  latch_clk_state.arrival_map[AnalysisType::kMin][TransType::kRise] = 0.04;
  latch_clk_state.arrival_map[AnalysisType::kMin][TransType::kFall] = 5.04;
  auto& latch_clock = latch.sdc().get_clock_map()["clk0"];
  latch_clock.set_clock_name("clk0");
  latch_clock.set_period(10.0);
  latch_clock.set_fall_edge(5.0);
  // Case 1: enable precedes source in vertexOrder (order_pos[enable] < order_pos[source]).
  require(detail::ArrivalLevelPlan(latch).workers(4) > 1, "dynamic latch disabled parallel arrival globally");
  {
    auto latch_serial = latch;
    auto latch_parallel = latch;
    DataArrivalPropagator(latch_serial, 1).propagate();
    DataArrivalPropagator(latch_parallel, 4).propagate();
    compare(latch_serial, latch_parallel);
  }
  // Case 2: enable appears between source and sink in vertexOrder, with a
  // seeded register launch state and an enabled clock-to-Q arc G -> Q.
  {
    auto latch_mid = latch;
    auto& g = latch_mid.graph();
    const int enable_v = static_cast<int>(g.vertices().size());
    const std::string enable_name = "latch:G";
    auto& epin = latch_mid.network().pins()[enable_name];
    epin.set_full_name(latch_mid.strings(), enable_name);
    epin.set_pin_name(latch_mid.strings(), "G");
    epin.set_instance_name(latch_mid.strings(), "latch");
    epin.set_direction(PinDirection::kInput);
    auto& epoint = g.points()[enable_name];
    auto& evertex = g.vertices().emplace_back();
    evertex.set_pin_name(latch_mid.strings(), enable_name);
    evertex.set_timing_point(&epoint);
    latch_mid.network().instances().at("latch").set_clock_pin_name(enable_name);
    auto& cs = epoint.get_clock_state("clk0");
    cs.is_source_path_only = false;
    cs.arrival_map[AnalysisType::kMax][TransType::kRise] = 0.08;
    cs.arrival_map[AnalysisType::kMax][TransType::kFall] = 5.08;
    TimingPathState seeded;
    seeded.set_clock_name(latch_mid.strings(), "clk0");
    seeded.set_start_point(latch_mid.strings(), enable_name);
    seeded.set_arrival(0.08);
    seeded.set_slew(0.1);
    seeded.set_launch_clock_trans_type(TransType::kRise);
    seeded.set_trans_type(TransType::kRise);
    seeded.set_launch_clock_edge_index(0);
    const auto tag = ExceptionMatcher(latch_mid.sdc(), latch_mid.network())
                         .makePathStateTag("clk0", TransType::kRise, {}, false, seeded.crprPathTag(), 0);
    seeded.set_path_state_tag(latch_mid.strings(), tag);
    epoint.get_path_state_map()[AnalysisType::kMax][PathSourceType::kRegister][TransType::kRise][tag] = seeded;
    Arc clk_to_q;
    clk_to_q.set_type(ArcType::kCell);
    clk_to_q.set_owner_name(latch_mid.strings(), "latch");
    clk_to_q.set_source_pin(latch_mid.strings(), enable_name);
    clk_to_q.set_sink_pin(latch_mid.strings(), name);
    clk_to_q.set_source_vertex_idx(enable_v);
    clk_to_q.set_sink_vertex_idx(driver);
    clk_to_q.set_is_clock_arc(true);
    clk_to_q.set_delay(0.02);
    clk_to_q.get_input_output_delay_map()[AnalysisType::kMax][TransType::kRise][TransType::kRise] = 0.02;
    const auto clk_arc_idx = g.arcs().size();
    g.vertices()[enable_v].get_outgoing_arc_list().push_back(clk_arc_idx);
    g.vertices()[driver].get_incoming_arc_list().push_back(clk_arc_idx);
    g.outgoingArcs()[enable_name].push_back(clk_arc_idx);
    g.arcs().push_back(std::move(clk_to_q));
    // Place enable_v strictly between receiver (source) and driver (sink).
    const auto drv_pos = std::find(g.vertexOrder().begin(), g.vertexOrder().end(), driver);
    g.vertexOrder().insert(drv_pos, enable_v);
    require(detail::ArrivalLevelPlan(latch_mid).workers(4) > 1, "mid-order dynamic latch disabled parallel arrival");
    auto s = latch_mid;
    auto p = latch_mid;
    DataArrivalPropagator(s, 1).propagate();
    DataArrivalPropagator(p, 4).propagate();
    compare(s, p);
  }
  // Case 3: enable appears after sink in vertexOrder (order_pos[sink] < order_pos[enable])
  // with zero incoming arcs on enable.
  {
    auto latch_late = latch;
    auto& g = latch_late.graph();
    const int enable_v = static_cast<int>(g.vertices().size());
    const std::string enable_name = "latch:G_late";
    auto& epin = latch_late.network().pins()[enable_name];
    epin.set_full_name(latch_late.strings(), enable_name);
    epin.set_pin_name(latch_late.strings(), "G_late");
    epin.set_instance_name(latch_late.strings(), "latch");
    epin.set_direction(PinDirection::kInput);
    auto& epoint = g.points()[enable_name];
    auto& evertex = g.vertices().emplace_back();
    evertex.set_pin_name(latch_late.strings(), enable_name);
    evertex.set_timing_point(&epoint);
    latch_late.network().instances().at("latch").set_clock_pin_name(enable_name);
    auto& cs = epoint.get_clock_state("clk0");
    cs.is_source_path_only = false;
    cs.arrival_map[AnalysisType::kMax][TransType::kRise] = 0.08;
    cs.arrival_map[AnalysisType::kMax][TransType::kFall] = 5.08;
    g.vertexOrder().push_back(enable_v);
    require(detail::ArrivalLevelPlan(latch_late).workers(4) > 1, "late-order dynamic latch disabled parallel arrival");
    auto s = latch_late;
    auto p = latch_late;
    DataArrivalPropagator(s, 1).propagate();
    DataArrivalPropagator(p, 4).propagate();
    compare(s, p);
  }
  Database full;
  auto& clock = full.sdc().get_clock_map()["virtual"];
  clock.set_clock_name("virtual");
  clock.set_period(10.);
  clock.set_fall_edge(5.);
  for (int wire = 0; wire < 512; ++wire) {
    const auto input = "input_" + std::to_string(wire), sink = "output_" + std::to_string(wire), net_name = "wire_" + std::to_string(wire);
    auto& net = full.network().nets()[net_name];
    net.set_net_name(net_name);
    net.set_pin_name_list({input, sink});
    for (const auto& pin_name : {input, sink}) {
      auto& pin = full.network().pins()[pin_name];
      pin.set_full_name(full.strings(), pin_name);
      pin.set_pin_name(full.strings(), pin_name);
      pin.set_net_name(full.strings(), net_name);
      pin.set_is_port(true);
      pin.set_direction(pin_name == input ? PinDirection::kInput : PinDirection::kOutput);
      std::vector<TimingIoDelay> delays;
      for (auto mode : {AnalysisType::kMin, AnalysisType::kMax})
        for (auto edge : {TransType::kRise, TransType::kFall}) {
          TimingIoDelay delay;
          delay.set_clock_name("virtual");
          delay.set_analysis_type(mode);
          delay.set_trans_type(edge);
          delay.set_delay(.1 + wire * 1e-5);
          delays.push_back(delay);
        }
      auto& constraints = full.sdc().get_port_constraint_map()[pin_name];
      if (pin_name == input) {
        constraints.set_input_delays(delays, false);
        constraints.set_input_transition(.1);
      } else
        constraints.set_output_delays(delays, false);
    }
  }
  auto full_serial = full;
  Config config;
  DelayCalculator serial_delay(full_serial, config), parallel_delay(full, config);
  TimingAnalyzer(full_serial, serial_delay, false, 1).analyze();
  TimingAnalyzer(full, parallel_delay, false, 4).analyze();
  require(detail::ArrivalLevelPlan(full).workers(4) == 4, "complete analyzer fixture missed parallel execution");
  compare(full_serial, full);
  auto& endpoint = full.graph().points().at("output_0");
  endpoint.setLaunchClock(full.strings(), "stale");
  required(full, 4);
  require(endpoint.launchClock() == "virtual", "slack did not restore the winning state's clock");
  require(full_serial.pathGroups().size() == full.pathGroups().size(), "full analysis changed path groups");
}
void benchmark(int width, int depth, int tags)
{
  require(width >= 128 && width <= 2048 && depth >= 2 && depth <= 128 && tags >= 1 && tags <= 8, "benchmark bounds exceeded");
  const auto original = fixture(width, depth, tags, false);
  auto reference = original;
  auto start = Clock::now();
  DataArrivalPropagator(reference, 1).propagate();
  const auto serial = std::chrono::duration<double>(Clock::now() - start).count();
  std::cout << "vertices,arcs,tags,threads,worker_cap,seconds,speedup,different_bits\n";
  std::cout << width * depth << ',' << original.graph().arcs().size() << ',' << tags << ",1,1," << serial << ",1,0\n" << std::flush;
  for (int threads : {2, 4, 8, 16, 32}) {
    auto candidate = original;
    start = Clock::now();
    DataArrivalPropagator(candidate, threads).propagate();
    const auto elapsed = std::chrono::duration<double>(Clock::now() - start).count();
    compare(reference, candidate);
    std::cout << width * depth << ',' << original.graph().arcs().size() << ',' << tags << ',' << threads << ',' << std::max(1, std::min({threads, 32, width / 128}))
              << ',' << elapsed << ',' << serial / elapsed << ",0\n" << std::flush;
  }
}
}  // namespace
int main(int argc, char** argv) try
{
  if (argc == 5 && std::string(argv[1]) == "--benchmark")
    benchmark(std::stoi(argv[2]), std::stoi(argv[3]), std::stoi(argv[4]));
  else if (argc == 1)
    regression();
  else
    throw std::invalid_argument("usage: test [--benchmark width depth tags]");
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
