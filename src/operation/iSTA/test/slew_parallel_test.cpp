#include "ParasiticFixture.hpp"
// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include "ArrivalLevelPlan.hpp"
#include "DataSlewPropagator.hpp"
#include "GraphBuilder.hpp"

namespace {
using namespace ista;
void require(bool value, const char* message)
{
  if (!value)
    throw std::runtime_error(message);
}
void same(double a, double b)
{
  require(std::bit_cast<std::uint64_t>(a) == std::bit_cast<std::uint64_t>(b), "slew/delay changed bits");
}
template <typename A, typename B> requires requires (const A& a, const B& b) { a.begin(); b.begin(); }
void same(const A& a, const B& b)
{
  require(a.size() == b.size(), "timing map size changed");
  for (const auto& [key, value] : a)
    same(value, b.at(key));
}

Database fixture(int width, int depth, bool rc)
{
  Database db;
  auto& cell = db.liberty().get_cell_map()["gate"];
  cell.set_cell_name("gate");
  cell.set_library_name("test");
  cell.set_slew_derate_from_library(1.);
  for (const std::string port : {"A", "B", "Y"}) {
    auto& liberty_port = cell.get_port_map()[port];
    liberty_port.set_is_output(port == "Y");
    liberty_port.set_is_input(port != "Y");
    liberty_port.set_capacitance(.005);
  }
  for (const std::string input : {"A", "B"}) {
    TimingCellArc family;
    family.set_source_port(input);
    family.set_sink_port("Y");
    family.set_is_timing_graph_arc(true);
    for (int variant = 0; variant < 2; ++variant) {
      TimingArc timing;
      timing.set_arc_idx(variant);
      timing.set_library_name("test");
      timing.set_slew_derate(1.);
      timing.set_sense(input == "A" ? TimingArcSense::kPositive : TimingArcSense::kNegative);
      for (auto edge : {TransType::kRise, TransType::kFall}) {
        for (auto* table : {&timing.get_delay_table_map()[edge], &timing.get_slew_table_map()[edge]}) {
          table->set_variable_type1(TimingTableVariableType::kInputTransition);
          table->set_variable_type2(TimingTableVariableType::kOutputCapacitance);
          table->set_axis_list({{0., 1.}, {0., 1.}});
          const double offset = variant * .75e-6 + (edge == TransType::kFall ? .001 : 0.);
          table->set_value_list({.02 + offset, 2.02 + offset, .52 + offset, 2.52 + offset});
        }
      }
      family.get_timing_arc_list().push_back(timing);
    }
    cell.get_cell_arc_list().push_back(family);
  }
  const auto pin = [&](const std::string& name, const std::string& instance, const std::string& port, bool output) {
    auto& value = db.network().pins()[name];
    value.set_full_name(db.strings(), name);
    value.set_pin_name(db.strings(), port);
    value.set_instance_name(db.strings(), instance);
    value.set_is_port(instance.empty());
    value.set_direction(output ? PinDirection::kOutput : PinDirection::kInput);
  };
  const auto instance = [](int layer, int lane) { return "g" + std::to_string(layer) + "_" + std::to_string(lane); };
  for (int lane = 0; lane < width; ++lane) {
    pin("in" + std::to_string(lane), "", "in" + std::to_string(lane), false);
    pin("out" + std::to_string(lane), "", "out" + std::to_string(lane), true);
    for (int layer = 0; layer < depth; ++layer) {
      const auto name = instance(layer, lane);
      auto& value = db.network().instances()[name];
      value.set_instance_name(name);
      value.set_cell_name("gate");
      value.set_pin_name_list({name + ":A", name + ":B", name + ":Y"});
      for (const std::string port : {"A", "B", "Y"})
        pin(name + ":" + port, name, port, port == "Y");
    }
  }
  for (int layer = -1; layer < depth; ++layer)
    for (int lane = 0; lane < width; ++lane) {
      const auto name = "n" + std::to_string(layer) + "_" + std::to_string(lane);
      const auto source = layer == -1 ? "in" + std::to_string(lane) : instance(layer, lane) + ":Y";
      std::vector<std::string> pins{source};
      if (layer + 1 == depth)
        pins.push_back("out" + std::to_string(lane));
      else {
        pins.push_back(instance(layer + 1, lane) + ":A");
        pins.push_back(instance(layer + 1, (lane + 1) % width) + ":B");
      }
      auto& net = db.network().nets()[name];
      net.set_net_name(name);
      net.set_pin_name_list(pins);
      for (const auto& member : pins)
        db.network().pins().at(member).set_net_name(db.strings(), name);
      // Include actual RC work among a wide level without spending minutes in
      // thousands of small full-waveform fits in a functional regression.
      if (rc && lane % 32 == 0) {
        auto& parasitic = db.parasitics().nets()[name];
        parasitic.set_net_name(name);
        for (std::size_t index = 0; index < pins.size(); ++index) {
          ista::fixtureNodes(parasitic)[pins[index]].set_capacitance(.001 * (index + 1));
          if (index) {
            ParasiticResistor resistor;
            resistor.set_source_node(source);
            resistor.set_sink_node(pins[index]);
            resistor.set_resistance(40. + index * 20.);
            parasitic.resistors().push_back(ista::fixtureResistor(parasitic,resistor));
          }
        }
      }
    }
  GraphBuilder(db).build();
  for (int lane = 0; lane < width; ++lane)
    for (auto mode : {AnalysisType::kMin, AnalysisType::kMax})
      for (auto edge : {TransType::kRise, TransType::kFall})
        db.graph().points().at("in" + std::to_string(lane)).get_data_slew_map()[mode][edge]
            = .1 + (lane % 3) * .75e-6 + (mode == AnalysisType::kMin ? .01 : 0.);
  return db;
}

void compare(Database& a, Database& b)
{
  require(a.network().pins().size() == b.network().pins().size(), "parallel lookup inserted a pin");
  for (const auto& [name, point] : a.graph().points())
    same(point.get_data_slew_map(), b.graph().points().at(name).get_data_slew_map());
  require(a.graph().arcs().size() == b.graph().arcs().size(), "arc count changed");
  for (std::size_t index = 0; index < a.graph().arcs().size(); ++index) {
    auto& x = a.graph().arcs()[index];
    auto& y = b.graph().arcs()[index];
    same(x.get_delay_max(), y.get_delay_max());
    same(x.get_delay_min(), y.get_delay_min());
    same(x.get_graph_delay_map(), y.get_graph_delay_map());
    same(x.get_timing_arc_delay_map(), y.get_timing_arc_delay_map());
    same(x.get_input_output_delay_map(), y.get_input_output_delay_map());
    same(x.get_trans_delay_map(), y.get_trans_delay_map());
    for (auto mode : {AnalysisType::kMin, AnalysisType::kMax})
      for (auto edge : {TransType::kRise, TransType::kFall})
        require(x.rcFailed(mode, edge) == y.rcFailed(mode, edge), "RC failure flag changed");
  }
}

double run(Database& db, int threads)
{
  Config config;
  config.thread_number = threads;
  config.small_net_limit_ps = 0.; // Exercise full Arnoldi on the RC fixture.
  DelayCalculator delay(db, config);
  delay.initialize(db.graph());
  const auto begin = std::chrono::steady_clock::now();
  DataSlewPropagator(db, delay, threads).propagate();
  require(delay.responseCount() == 0, "Slew retained consumed driver response workspace");
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
}

void benchmark(int width, int depth, bool rc)
{
  require(width > 0 && width <= 4096 && depth > 0 && depth <= 64, "benchmark bounds exceeded");
  auto original = fixture(width, depth, rc);
  auto reference = original;
  const auto serial = run(reference, 1);
  std::cout << "vertices,arcs,rc,threads,worker_cap,seconds,speedup,different_bits\n";
  std::cout << original.graph().vertices().size() << ',' << original.graph().arcs().size() << ',' << rc << ",1,1," << serial << ",1,0\n";
  for (int threads : {2, 4, 8, 16, 32}) {
    auto parallel = original;
    const auto elapsed = run(parallel, threads);
    compare(reference, parallel);
    const detail::ArrivalLevelPlan plan(parallel, detail::ArrivalLevelPlan::Purpose::kSlew);
    std::cout << original.graph().vertices().size() << ',' << original.graph().arcs().size() << ',' << rc << ',' << threads << ','
              << plan.workers(threads) << ',' << elapsed << ',' << serial / elapsed << ",0\n" << std::flush;
  }
}

void waveformRegression()
{
  auto original = fixture(256, 2, true);
  // A real step and a missing waveform must not share a sentinel.
  original.graph().points().at("in0").get_data_slew_map()[AnalysisType::kMin][TransType::kRise] = 0.;
  original.graph().points().at("in1").get_data_slew_map().clear();
  auto reference = original;
  run(reference, 1);
  for (int threads : {1, 8}) {
    auto actual = original;
    Config config;
    config.small_net_limit_ps = 0.;
    config.thread_number = threads;
    DelayCalculator delay(actual, config);
    for (int pass = 0; pass < 2; ++pass) {
      if (pass) {
        actual.graph().clearTiming();
        for (auto& [name, point] : actual.graph().points())
          point.get_data_slew_map() = original.graph().points().at(name).get_data_slew_map();
      }
      delay.initialize(actual.graph());
      require(delay.responseCount() == 0, "initialization retained responses");
      for (auto& arc : actual.graph().arcs()) {
        require(arc.get_input_output_delay_map().empty() && arc.get_graph_delay_map().empty() && arc.get_timing_arc_delay_map().empty(),
                "preparation materialized or retained an old delay");
        require(!arc.outputTransitions(AnalysisType::kMin, TransType::kRise).empty(), "legal transition lost during preparation");
      }
      DataSlewPropagator(actual, delay, threads).propagate();
      require(delay.responseCount() == 0, "driver response survived propagation");
      bool step = false, missing = false;
      for (auto& arc : actual.graph().arcs()) {
        require(arc.get_input_output_delay_map().empty(), "unexpected synthetic delay");
        if (arc.get_source_pin(actual.strings()) == "in0")
          step |= arc.laneDelay(AnalysisType::kMin, TransType::kRise, TransType::kRise).has_value();
        if (arc.get_source_pin(actual.strings()) == "in1") {
          require(arc.get_graph_delay_map().empty(), "missing waveform propagated");
          missing = true;
        }
      }
      require(step && missing, "expected both a real step and a missing waveform");
      compare(reference, actual);
    }
  }
}

void regression()
{
  waveformRegression();
  for (bool rc : {false, true}) {
    auto original = fixture(256, 2, rc);
    require(detail::ArrivalLevelPlan(original, detail::ArrivalLevelPlan::Purpose::kSlew).workers(8) > 1,
            "fixture did not exercise parallel slew");
    auto reference = original;
    run(reference, 1);
    if (rc) {
      bool observed_rc = false;
      for (auto& arc : reference.graph().arcs())
        if (arc.get_type() == ArcType::kNet && reference.parasitics().nets().contains(arc.get_owner_name(reference.strings()))) {
          require(!arc.rcFailed(AnalysisType::kMax, TransType::kRise), "RC fixture silently used failure fallback");
          const auto mode = arc.get_graph_delay_map().find(AnalysisType::kMax);
          if (mode != arc.get_graph_delay_map().end() && mode->second.contains(TransType::kRise)
              && mode->second.at(TransType::kRise).contains(TransType::kRise)
              && mode->second.at(TransType::kRise).at(TransType::kRise) > 0.)
            observed_rc = true;
        }
      require(observed_rc, "RC fixture did not calculate positive wire delay");
    }
    for (int threads : {2, 8}) {
      auto parallel = original;
      run(parallel, threads);
      compare(reference, parallel);
      require(!parallel.graph().points().at("out0").get_data_slew_map().empty(), "slew did not reach output");
    }
  }
  auto narrow = fixture(8, 4, false);
  auto serial = narrow;
  run(serial, 1);
  run(narrow, 8);
  compare(serial, narrow);
  require(detail::ArrivalLevelPlan(narrow, detail::ArrivalLevelPlan::Purpose::kSlew).workers(8) == 1, "narrow fallback missing");

  auto rich = fixture(256, 3, false);
  // Reverse stored fanin and deliberately repeat an arc; the prepared plan
  // must use the original source traversal order rather than incoming order.
  for (auto& vertex : rich.graph().vertices())
    std::reverse(vertex.get_incoming_arc_list().begin(), vertex.get_incoming_arc_list().end());
  auto repeated = rich.graph().arcs().front();
  const auto source = repeated.get_source_vertex_idx(), sink = repeated.get_sink_vertex_idx();
  rich.graph().vertices()[source].get_outgoing_arc_list().push_back(rich.graph().arcs().size());
  rich.graph().vertices()[sink].get_incoming_arc_list().push_back(rich.graph().arcs().size());
  rich.graph().arcs().push_back(repeated);
  auto disabled = repeated;
  disabled.set_is_loop_disable(true);
  disabled.set_source_vertex_idx(sink);
  disabled.set_sink_vertex_idx(source);
  disabled.set_source_pin(rich.strings(), repeated.get_sink_pin(rich.strings()));
  disabled.set_sink_pin(rich.strings(), repeated.get_source_pin(rich.strings()));
  rich.graph().vertices()[sink].get_outgoing_arc_list().push_back(rich.graph().arcs().size());
  rich.graph().arcs().push_back(disabled);
  auto ordered = rich;
  run(ordered, 1);
  run(rich, 8);
  compare(ordered, rich);
  auto partial = fixture(256, 2, false);
  partial.graph().vertexOrder().pop_back();
  auto partial_serial = partial;
  run(partial_serial, 1);
  run(partial, 8);
  compare(partial_serial, partial);
  require(detail::ArrivalLevelPlan(partial, detail::ArrivalLevelPlan::Purpose::kSlew).workers(8) == 1,
          "incomplete topology did not fall back");

  auto clock_sink = fixture(256, 2, false);
  clock_sink.network().instances().at("g0_0").set_is_sequential(true);
  clock_sink.network().instances().at("g0_0").set_clock_pin_name("g0_0:A");
  for (bool is_clock : {false, true}) {
    auto clock_case = clock_sink;
    clock_case.graph().points().at("g0_0:A").set_is_clock_point(is_clock);
    auto expected = clock_case;
    run(expected, 1);
    run(clock_case, 8);
    compare(expected, clock_case);
    require(clock_case.graph().points().at("g0_0:A").get_data_slew_map().empty() == is_clock,
            "sequential clock sink stopping changed");
  }
  auto multiple_drivers = fixture(256, 2, true);
  // Add a real multi-driver parasitic RC net (two active drivers feeding a
  // shared RC tree and downstream receivers, as on INOUT/tri-state nets).
  const auto md_net_name = "n0_0";
  auto& md_net = multiple_drivers.network().nets().at(md_net_name);
  const auto extra_driver = std::string("g0_1:Y");
  md_net.get_driver_pin_list().push_back(extra_driver);
  auto& md_parasitic = multiple_drivers.parasitics().nets().at(md_net_name);
  ista::fixtureNodes(md_parasitic)[extra_driver].set_capacitance(.0015);
  {
    ParasiticResistor r;
    r.set_source_node(extra_driver);
    r.set_sink_node("g1_0:A");
    r.set_resistance(55.);
    md_parasitic.resistors().push_back(ista::fixtureResistor(md_parasitic, r));
  }
  // Connect extra_driver -> g1_0:A as a second net arc on md_net_name.
  int32_t extra_src_v = -1, md_sink_v = -1;
  for (std::size_t v = 0; v < multiple_drivers.graph().vertices().size(); ++v) {
    if (multiple_drivers.graph().vertices()[v].get_pin_name() == extra_driver)
      extra_src_v = static_cast<int32_t>(v);
    if (multiple_drivers.graph().vertices()[v].get_pin_name() == "g1_0:A")
      md_sink_v = static_cast<int32_t>(v);
  }
  require(extra_src_v >= 0 && md_sink_v >= 0, "failed to locate multi-driver RC vertices");
  {
    Arc md_arc;
    md_arc.set_type(ArcType::kNet);
    md_arc.set_owner_name(multiple_drivers.strings(), md_net_name);
    md_arc.set_source_pin(multiple_drivers.strings(), extra_driver);
    md_arc.set_sink_pin(multiple_drivers.strings(), "g1_0:A");
    md_arc.set_source_vertex_idx(extra_src_v);
    md_arc.set_sink_vertex_idx(md_sink_v);
    const auto idx = multiple_drivers.graph().arcs().size();
    multiple_drivers.graph().vertices()[extra_src_v].get_outgoing_arc_list().push_back(idx);
    multiple_drivers.graph().vertices()[md_sink_v].get_incoming_arc_list().push_back(idx);
    multiple_drivers.graph().arcs().push_back(std::move(md_arc));
  }
  const detail::ArrivalLevelPlan md_plan(multiple_drivers, detail::ArrivalLevelPlan::Purpose::kSlew);
  require(md_plan.workers(8) > 1, "multi-driver RC net disabled parallel slew globally");
  require(!md_plan.ownsFanout(static_cast<std::size_t>(extra_src_v)), "multi-driver RC driver must not claim exclusive fanout");
  auto md_serial = multiple_drivers;
  run(md_serial, 1);
  // Confirm both drivers on the multi-driver parasitic net computed positive RC wire delay.
  bool saw_driver0 = false, saw_driver1 = false;
  for (auto& arc : md_serial.graph().arcs()) {
    if (arc.get_type() == ArcType::kNet && arc.get_owner_name(md_serial.strings()) == md_net_name
        && arc.get_sink_pin(md_serial.strings()) == "g1_0:A") {
      const auto delay = arc.laneDelay(AnalysisType::kMax, TransType::kRise, TransType::kRise);
      require(delay.has_value() && *delay > 0., "multi-driver RC arc missing positive wire delay");
      if (arc.get_source_pin(md_serial.strings()) == "g0_0:Y")
        saw_driver0 = true;
      if (arc.get_source_pin(md_serial.strings()) == extra_driver)
        saw_driver1 = true;
    }
  }
  require(saw_driver0 && saw_driver1, "multi-driver RC fixture did not exercise both drivers");
  for (int threads : {2, 8}) {
    auto md_parallel = multiple_drivers;
    run(md_parallel, threads);
    compare(md_serial, md_parallel);
  }
  // Verify bidirectional INOUT-style multi-driver net (two exclusive-sink
  // drivers on the same parasitic net) also retains parallelism and bit parity.
  auto inout_md = fixture(256, 2, true);
  const auto inout_name = inout_md.network().nets().begin()->first;
  inout_md.network().nets().begin()->second.get_driver_pin_list().push_back("other");
  inout_md.parasitics().nets()[inout_name].set_net_name(inout_name);
  require(detail::ArrivalLevelPlan(inout_md, detail::ArrivalLevelPlan::Purpose::kSlew).workers(8) > 1,
          "INOUT multi-driver RC net disabled parallel slew globally");
  auto inout_serial = inout_md;
  run(inout_serial, 1);
  run(inout_md, 8);
  compare(inout_serial, inout_md);
}
} // namespace

int main(int argc, char** argv)
{
  try {
    if (argc == 5 && std::string(argv[1]) == "--bench")
      benchmark(std::stoi(argv[2]), std::stoi(argv[3]), std::stoi(argv[4]) != 0);
    else
      regression();
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
