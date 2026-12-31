// SPDX-License-Identifier: MulanPSL-2.0
#include "ParasiticFixture.hpp"
#include <bit>
#include <cmath>
#include <cstdint>
#include <sstream>
#include <stdexcept>
#include <string>

#include "SdfValueExtractor.hpp"
#include "DelayCalculator.hpp"
#include "SdfWriter.hpp"
#include "graph/TimingStateQuery.hpp"

static void storedWireDelay()
{
  using namespace ista;
  Database db;
  Config config;
  db.network().setName("independent");
  auto& arc = db.graph().arcs().emplace_back();
  arc.set_type(ArcType::kNet);
  arc.set_source_pin(db.strings(), "in");
  arc.set_sink_pin(db.strings(), "out");
  for (const auto* name : {"in", "out"}) {
    auto& pin = db.network().pins()[name];
    pin.set_is_port(true);
    pin.set_pin_name(db.strings(), name);
  }
  arc.get_graph_delay_map()[AnalysisType::kMax][TransType::kRise][TransType::kRise] = 0.25;
  arc.get_input_output_delay_map()[AnalysisType::kMax][TransType::kRise][TransType::kRise] = 9.0;
  SdfValueExtractor values(db);
  if (values.arcDelay(arc).get_rise_max_delay() != 0.25)
    throw std::runtime_error("stored graph delay lost priority");
  arc.setRcFailed(AnalysisType::kMax, TransType::kRise);
  if (TimingStateQuery(db).getOutputTransTypeList(arc, AnalysisType::kMax, TransType::kRise).empty()
      || TimingStateQuery(db).getArcDelay(arc, AnalysisType::kMax, TransType::kRise, TransType::kRise) != 0.)
    throw std::runtime_error("failed RC must retain an explicit zero-delay nonbounding path");
  if (values.arcDelay(arc).get_rise_max_delay() != 0.)
    throw std::runtime_error("failed RC SDF did not emit the explicit placeholder");
  arc.setRcFailed(AnalysisType::kMax, TransType::kFall);
  if (TimingStateQuery(db).maxDataArcDelay(arc) != 0.)
    throw std::runtime_error("failed RC scalar query reused a stale calculated delay");
  arc.clearRcFailures();
  SdfWriter writer(db, config);
  std::ostringstream first;
  writer.write(first);
  if (first.str().find("(DESIGN \"independent\")") == std::string::npos
      || first.str().find("(INTERCONNECT in out (0.2500000000::0.2500000000))") == std::string::npos)
    throw std::runtime_error("independent SDF stream output changed");
  arc.get_graph_delay_map().clear();
  if (values.arcDelay(arc).get_rise_max_delay() != 9.0)
    throw std::runtime_error("stored delay fallback lost");
  std::ostringstream second;
  writer.write(second);
  if (second.str().find("(INTERCONNECT in out (9.0000000000::9.0000000000))") == std::string::npos)
    throw std::runtime_error("repeated write retained an old value");
  arc.set_is_loop_disable(true);
  std::ostringstream cut;
  writer.write(cut);
  if (cut.str().find("(INTERCONNECT in out") != std::string::npos)
    throw std::runtime_error("loop-cut net arc was exported");
}

static void require(bool value, const char* message)
{
  if (!value)
    throw std::runtime_error(message);
}

static void cellArcAndCheckValues()
{
  using namespace ista;
  Database db;
  Config config;
  auto& instance = db.network().instances()["u"];
  instance.set_instance_name("u");
  instance.set_cell_name("gate");
  for (const auto* port : {"A", "Y", "CK", "D"}) {
    auto& pin = db.network().pins()[std::string("u:") + port];
    pin.set_pin_name(db.strings(), port);
    pin.set_instance_name(db.strings(), "u");
  }
  auto& cell = db.liberty().get_cell_map()["gate"];
  auto& cell_arc = cell.get_cell_arc_list().emplace_back();
  cell_arc.set_source_port("A");
  cell_arc.set_sink_port("Y");
  cell_arc.set_is_timing_graph_arc(true);
  for (int index : {0, 1}) {
    auto& timing = cell_arc.get_timing_arc_list().emplace_back();
    timing.set_arc_idx(index);
    timing.set_sdf_cond("A == 1'b1");
    timing.set_sense(TimingArcSense::kNonUnate);
  }
  auto& arc = db.graph().arcs().emplace_back();
  arc.set_type(ArcType::kCell);
  arc.set_owner_name(db.strings(), "u");
  arc.set_source_pin(db.strings(), "u:A");
  arc.set_sink_pin(db.strings(), "u:Y");
  arc.setLibertyArcId(db.strings(), LibertyArcId{"gate", 0});
  for (int index : {0, 1}) {
    auto& values = arc.get_timing_arc_delay_map()[index];
    values[AnalysisType::kMin][TransType::kRise][TransType::kRise] = 3.0 - index;
    values[AnalysisType::kMax][TransType::kRise][TransType::kRise] = 4.0 + index;
    values[AnalysisType::kMin][TransType::kFall][TransType::kFall] = 6.0 - index;
    values[AnalysisType::kMax][TransType::kFall][TransType::kFall] = 7.0 + index;
  }
  SdfValueExtractor extractor(db);
  auto records = extractor.graphCellArcDelays(arc);
  require(records.size() == 2, "non-unate input edges or same-condition reduction changed");
  auto& rise = records.at({"A == 1'b1", TransType::kRise});
  auto& fall = records.at({"A == 1'b1", TransType::kFall});
  require(rise.get_rise_min_delay() == 2.0 && rise.get_rise_max_delay() == 5.0 && !rise.get_fall_min_delay(), "rise reduction changed");
  require(fall.get_fall_min_delay() == 5.0 && fall.get_fall_max_delay() == 8.0 && !fall.get_rise_max_delay(), "fall reduction changed");

  TimingCheckArc setup;
  setup.set_data_port("D");
  setup.set_clock_port("CK");
  setup.set_clock_trans_type(TransType::kRise);
  setup.set_check_type(TimingCheckType::kSetup);
  setup.set_check_time(2.0);
  cell.get_sdf_check_arc_list().push_back(setup);
  auto hold = setup;
  hold.set_check_type(TimingCheckType::kHold);
  hold.set_check_time(-3.0);
  cell.get_sdf_check_arc_list().push_back(hold);
  TimingArc default_arc;
  const auto hold_values = extractor.checkValues(instance, hold, default_arc, TransType::kRise);
  require(hold_values.minimum == -2.0 && hold_values.maximum == -2.0, "HOLD/SETUP adjustment changed");

  auto width = setup;
  width.set_data_port("CK");
  width.set_check_type(TimingCheckType::kWidth);
  TimingArc table_arc;
  TimingTable table;
  table.set_variable_type1(TimingTableVariableType::kInputTransition);
  table.set_axis_list({{0.0, 1.0}});
  table.set_value_list({4.0, 2.0});
  table_arc.get_check_table_map()[TransType::kRise] = table;
  width.get_timing_arc_list().push_back(table_arc);
  auto& clock = db.graph().points()["u:CK"];
  clock.setLaunchClock(db.strings(), "clock");
  clock.setDefaultClock(db.strings(), "clock");
  clock.get_clock_state("clock").slew_map[AnalysisType::kMin][TransType::kRise] = 0.0;
  clock.get_clock_state("clock").slew_map[AnalysisType::kMax][TransType::kRise] = 1.0;
  auto width_values = extractor.checkValues(instance, width, table_arc, TransType::kRise);
  require(width_values.minimum == 2.0 && width_values.maximum == 4.0, "WIDTH reversed corners were not ordered");
  cell.get_sdf_check_arc_list().push_back(width);
  auto period = width;
  period.set_check_type(TimingCheckType::kPeriod);
  auto period_values = extractor.checkValues(instance, period, table_arc, TransType::kRise);
  require(period_values.minimum == 4.0 && period_values.maximum == 2.0, "PERIOD corner order changed");
  cell.get_sdf_check_arc_list().push_back(period);

  std::ostringstream out;
  SdfWriter(db, config).write(out);
  for (const auto* expected :
       {"(COND A == 1'b1 (IOPATH (posedge A) Y (2.0000000000::5.0000000000)))", "(COND A == 1'b1 (IOPATH (negedge A) Y () (5.0000000000::8.0000000000)))",
        "(HOLD (posedge D) (posedge CK) (-2.0000000000::-2.0000000000))", "(WIDTH (posedge CK) (2.0000000000::4.0000000000))",
        "(PERIOD CK (4.0000000000::2.0000000000))"})
    require(out.str().find(expected) != std::string::npos, expected);
  arc.set_is_loop_disable(true);
  std::ostringstream cut;
  SdfWriter(db, config).write(cut);
  require(cut.str().find("(IOPATH") == std::string::npos, "loop-cut cell arc was exported");
}

// A condition that was not traversed must retain its own delay identity.
static void conditionalArcValues()
{
  using namespace ista;
  Database db;
  Config config;
  auto& family = db.liberty().get_cell_map()["gate"].get_cell_arc_list().emplace_back();
  family.set_source_port("A");
  family.set_sink_port("Y");
  for (int index : {0, 1}) {
    auto& variant = family.get_timing_arc_list().emplace_back();
    variant.set_arc_idx(index);
    variant.set_sense(TimingArcSense::kPositive);
    variant.set_sdf_cond(index ? "S == 1'b1" : "S == 1'b0");
    for (auto edge : {TransType::kRise, TransType::kFall}) {
      auto& table = variant.get_delay_table_map()[edge];
      table.set_variable_type1(TimingTableVariableType::kInputTransition);
      table.set_axis_list({{0., 1.}});
      table.set_value_list({10. * index, 10. * index + 1.});
    }
  }
  auto& arc = db.graph().arcs().emplace_back();
  arc.set_type(ArcType::kCell);
  arc.set_source_pin(db.strings(), "u:A");
  arc.set_sink_pin(db.strings(), "u:Y");
  arc.setLibertyArcId(db.strings(), LibertyArcId{"gate", 0});
  auto& point = db.graph().points()["u:A"];
  for (auto mode : {AnalysisType::kMin, AnalysisType::kMax}) {
    for (auto edge : {TransType::kRise, TransType::kFall}) {
      arc.get_timing_arc_delay_map()[0][mode][edge][edge] = .25;
      arc.get_graph_delay_map()[mode][edge][edge] = .25;
      auto& wave = point.get_clock_state("M").waveforms[edge];
      wave.physical_slew_map[mode][edge] = mode == AnalysisType::kMin ? .2 : .6;
      wave.slew_map[mode][edge] = .01; // Published ideal slew is not the physical waveform.
    }
  }
  const auto aggregate = arc.get_graph_delay_map();
  DelayCalculator calculator(db, config);
  calculator.completeCellArcDelays(db.graph());
  auto records = SdfValueExtractor(db).graphCellArcDelays(arc);
  auto& inactive = records.at({"S == 1'b1", TransType::kNone});
  require(std::abs(inactive.get_rise_min_delay().value_or(-1.) - 10.2) < 1e-12,
          "inactive conditional arc borrowed an active delay");
  require(std::abs(inactive.get_fall_max_delay().value_or(-1.) - 10.6) < 1e-12,
          "inactive conditional arc lost physical input slew");
  require(arc.get_graph_delay_map() == aggregate, "export completion changed propagated delay");
  const auto cached = arc.get_timing_arc_delay_map();
  calculator.completeCellArcDelays(db.graph());
  require(arc.get_timing_arc_delay_map() == cached, "repeated export changed completed delays");
  arc.get_timing_arc_delay_map().erase(1);
  records = SdfValueExtractor(db).graphCellArcDelays(arc);
  require(records.size() == 1 && records.begin()->first.condition == "S == 1'b0",
          "writer relabelled an aggregate as an unevaluated condition");
}

class FailingBuffer : public std::streambuf
{
  std::size_t remaining = 32;
  int_type overflow(int_type character) override
  {
    if (!remaining--)
      return traits_type::eof();
    return character;
  }
};

static void writeFailures()
{
  ista::Database db;
  ista::Config config;
  ista::SdfWriter writer(db, config);
  for (bool initially_bad : {false, true}) {
    FailingBuffer buffer;
    std::ostream stream(&buffer);
    if (initially_bad)
      stream.setstate(std::ios::badbit);
    bool failed = false;
    try {
      writer.write(stream);
    } catch (const std::exception&) {
      failed = true;
    }
    require(failed, "SDF writer reported success on a failed stream");
  }
}

static void parallelConditionalCompletion()
{
  using namespace ista;
  // Default config disables SDF generation unless explicitly requested.
  require(!Config{}.output_sdf, "Config::output_sdf must default to false");

  Database original;
  original.network().setName("parallel_sdf_cond");
  auto& cell = original.liberty().get_cell_map()["mux4"];
  cell.set_cell_name("mux4");
  cell.set_library_name("test");
  cell.set_slew_derate_from_library(1.);
  for (const std::string port : {"A", "B", "C", "D", "Y"}) {
    auto& p = cell.get_port_map()[port];
    p.set_is_output(port == "Y");
    p.set_is_input(port != "Y");
    p.set_capacitance(0.004);
  }
  int arc_family_idx = 0;
  for (const std::string input : {"A", "B", "C", "D"}) {
    auto& family = cell.get_cell_arc_list().emplace_back();
    family.set_source_port(input);
    family.set_sink_port("Y");
    family.set_is_timing_graph_arc(true);
    for (int v = 0; v < 2; ++v) {
      auto& variant = family.get_timing_arc_list().emplace_back();
      variant.set_arc_idx(v);
      variant.set_library_name("test");
      variant.set_slew_derate(1.);
      variant.set_sense(TimingArcSense::kPositive);
      variant.set_sdf_cond(v == 0 ? "S == 1'b0" : "S == 1'b1");
      for (auto edge : {TransType::kRise, TransType::kFall}) {
        for (auto* table : {&variant.get_delay_table_map()[edge], &variant.get_slew_table_map()[edge]}) {
          table->set_variable_type1(TimingTableVariableType::kInputTransition);
          table->set_variable_type2(TimingTableVariableType::kOutputCapacitance);
          table->set_axis_list({{0., 1.}, {0., 1.}});
          const double base = 0.05 + 0.01 * arc_family_idx + 0.02 * v + (edge == TransType::kFall ? 0.003 : 0.);
          table->set_value_list({base, base + 1.5, base + 0.4, base + 1.9});
        }
      }
    }
    ++arc_family_idx;
  }

  constexpr int kGates = 32;
  for (int i = 0; i < kGates; ++i) {
    const std::string inst_name = "u" + std::to_string(i);
    auto& inst = original.network().instances()[inst_name];
    inst.set_instance_name(inst_name);
    inst.set_cell_name("mux4");
    const std::string out_pin = inst_name + ":Y";
    const std::string load_pin = "out" + std::to_string(i);
    const std::string net_name = "net" + std::to_string(i);
    for (const std::string port : {"A", "B", "C", "D", "Y"}) {
      const std::string full = inst_name + ":" + port;
      auto& pin = original.network().pins()[full];
      pin.set_full_name(original.strings(), full);
      pin.set_pin_name(original.strings(), port);
      pin.set_instance_name(original.strings(), inst_name);
      pin.set_direction(port == "Y" ? PinDirection::kOutput : PinDirection::kInput);
      if (port == "Y")
        pin.set_net_name(original.strings(), net_name);
      inst.get_pin_name_list().push_back(full);
    }
    auto& lpin = original.network().pins()[load_pin];
    lpin.set_full_name(original.strings(), load_pin);
    lpin.set_pin_name(original.strings(), load_pin);
    lpin.set_is_port(true);
    lpin.set_direction(PinDirection::kOutput);
    lpin.set_net_name(original.strings(), net_name);
    auto& net = original.network().nets()[net_name];
    net.set_net_name(net_name);
    net.set_driver_pin(out_pin);
    net.set_driver_pin_list({out_pin});
    net.set_load_pin_list({load_pin});
    net.set_pin_name_list({out_pin, load_pin});

    auto& parasitic = original.parasitics().nets()[net_name];
    parasitic.set_net_name(net_name);
    ista::fixtureNodes(parasitic)[out_pin].set_capacitance(0.002);
    ista::fixtureNodes(parasitic)[load_pin].set_capacitance(0.003 + 0.0001 * i);
    ParasiticResistor r;
    r.set_source_node(out_pin);
    r.set_sink_node(load_pin);
    r.set_resistance(45. + i);
    parasitic.resistors().push_back(ista::fixtureResistor(parasitic, r));

    int fam = 0;
    for (const std::string input : {"A", "B", "C", "D"}) {
      const std::string in_pin = inst_name + ":" + input;
      auto& pt = original.graph().points()[in_pin];
      for (auto mode : {AnalysisType::kMin, AnalysisType::kMax})
        for (auto edge : {TransType::kRise, TransType::kFall})
          pt.get_data_slew_map()[mode][edge] = 0.08 + 0.002 * fam + (mode == AnalysisType::kMax ? 0.02 : 0.);
      auto& arc = original.graph().arcs().emplace_back();
      arc.set_type(ArcType::kCell);
      arc.set_owner_name(original.strings(), inst_name);
      arc.set_source_pin(original.strings(), in_pin);
      arc.set_sink_pin(original.strings(), out_pin);
      arc.setLibertyArcId(original.strings(), LibertyArcId{"mux4", static_cast<std::uint32_t>(fam)});
      // Mark variant 0 already evaluated; variant 1 must be completed.
      for (auto mode : {AnalysisType::kMin, AnalysisType::kMax})
        for (auto edge : {TransType::kRise, TransType::kFall})
          arc.get_timing_arc_delay_map()[0][mode][edge][edge] = 0.1;
      ++fam;
    }
  }

  auto serial_db = original;
  Config serial_cfg;
  serial_cfg.thread_number = 1;
  serial_cfg.small_net_limit_ps = 0.;
  DelayCalculator serial_dc(serial_db, serial_cfg);
  serial_dc.completeCellArcDelays(serial_db.graph());
  require(serial_dc.responseCount() == 0, "serial completeCellArcDelays leaked cached driver responses");

  auto parallel_db = original;
  Config parallel_cfg;
  parallel_cfg.thread_number = 8;
  parallel_cfg.small_net_limit_ps = 0.;
  DelayCalculator parallel_dc(parallel_db, parallel_cfg);
  parallel_dc.completeCellArcDelays(parallel_db.graph());
  require(parallel_dc.responseCount() == 0, "parallel completeCellArcDelays leaked cached driver responses");

  require(serial_db.graph().arcs().size() == parallel_db.graph().arcs().size(), "arc count mismatch");
  for (std::size_t idx = 0; idx < serial_db.graph().arcs().size(); ++idx) {
    const auto& a = serial_db.graph().arcs()[idx].get_timing_arc_delay_map();
    const auto& b = parallel_db.graph().arcs()[idx].get_timing_arc_delay_map();
    require(a.size() == 2 && b.size() == 2, "conditional SDF completion missed a variant");
    for (const auto& [v, modes] : a)
      for (const auto& [m, ins] : modes)
        for (const auto& [in_e, outs] : ins)
          for (const auto& [out_e, val] : outs) {
            const double other = b.at(v).at(m).at(in_e).at(out_e);
            require(std::bit_cast<std::uint64_t>(val) == std::bit_cast<std::uint64_t>(other),
                    "parallel SDF conditional completion differed in bits");
          }
  }
  std::ostringstream serial_sdf, parallel_sdf;
  SdfWriter(serial_db, serial_cfg).write(serial_sdf);
  SdfWriter(parallel_db, parallel_cfg).write(parallel_sdf);
  require(serial_sdf.str() == parallel_sdf.str(), "parallel SDF text output differed from serial");
}

int main()
{
  conditionalArcValues();
  parallelConditionalCompletion();
  writeFailures();
  storedWireDelay();
  cellArcAndCheckValues();
}
