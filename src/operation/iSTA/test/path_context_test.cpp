// SPDX-License-Identifier: MulanPSL-2.0
#include <unistd.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <stdexcept>

#include "CheckArcExtractor.hpp"
#include "DelayCalculator.hpp"
#include "PathChecker.hpp"
#include "PathReportWriter.hpp"
#include "PathSearcher.hpp"
#include "QorSummaryBuilder.hpp"
#include "ReportPathContext.hpp"
#include "TimingTolerance.hpp"
using namespace ista;
static void require(bool ok, const char* message)
{
  if (!ok)
    throw std::runtime_error(message);
}

static void checkFrequencyEligibility(Database& db)
{
  QorSummaryBuilder qor(db);
  auto& clocks = db.sdc().get_clock_map();
  clocks["virtual"].set_period(10);
  clocks["other_virtual"].set_period(10);
  db.network().pins()["out"].set_is_port(true);
  TimingPath path;
  path.set_analysis_type(AnalysisType::kMax);
  path.set_capture_time(10);
  path.set_slack(-2);
  const double expected = 1000.0 / 12;
  auto rejected = [&] { return !qor.getQorFrequency(path) && !qor.getQorReg2RegFrequency(path); };

  path.set_start_point("in");
  path.set_end_point("ff:D");
  path.set_source_type(PathSourceType::kInput);
  path.set_clock_name("virtual");
  path.set_capture_clock_name("capture");
  require(qor.getQorFrequency(path) == expected && !qor.getQorReg2RegFrequency(path), "virtual input clock");
  path.set_start_point("ff:Q");
  path.set_end_point("out");
  path.set_source_type(PathSourceType::kRegister);
  path.set_clock_name("launch");
  path.set_capture_clock_name("virtual");
  require(qor.getQorFrequency(path) == expected && !qor.getQorReg2RegFrequency(path), "virtual output clock");
  clocks.at("virtual").set_period(10 + kTimingTolerance / 2);
  require(qor.getQorFrequency(path) == expected, "period mismatch within tolerance");
  clocks.at("virtual").set_period(10 + 2 * kTimingTolerance);
  require(rejected(), "period mismatch outside tolerance");
  clocks.at("virtual").set_period(std::numeric_limits<double>::quiet_NaN());
  require(rejected(), "nonfinite capture period");
  clocks.at("launch").set_period(1.5 * kTimingTolerance);
  clocks.at("virtual").set_period(0.75 * kTimingTolerance);
  path.set_capture_time(0.75 * kTimingTolerance);
  require(rejected(), "sub-tolerance capture period");
  clocks.at("launch").set_period(10);
  clocks.at("virtual").set_period(10);
  path.set_capture_time(10);
  clocks.at("launch").set_period(20);
  path.set_capture_time(20);
  require(rejected(), "20 ns core to 10 ns virtual clock");
  clocks.at("launch").set_period(10);
  path.set_capture_time(10);

  path.set_end_point("ff:D");
  path.set_capture_clock_name("capture");
  require(rejected(), "distinct physical clocks");
  path.set_clock_name("virtual");
  path.set_capture_clock_name("other_virtual");
  require(rejected(), "distinct virtual clocks");
  path.set_capture_clock_name("virtual");
  require(qor.getQorFrequency(path) == expected && !qor.getQorReg2RegFrequency(path), "virtual clock classified as physical");

  path.set_clock_name("launch");
  path.set_capture_clock_name("launch");
  path.set_start_point("ff:QN");
  require(qor.getQorReg2RegFrequency(path) == expected, "secondary sequential output excluded");
  for (double interval : {0., 5., 20.}) {
    path.set_capture_time(interval);
    require(rejected(), "non-single-cycle register path");
  }
  path.set_capture_time(10);
  path.set_analysis_type(AnalysisType::kMin);
  require(rejected(), "hold path");
  path.set_analysis_type(AnalysisType::kMax);
  for (double adjustment : {1., -1., std::numeric_limits<double>::quiet_NaN()}) {
    path.set_required_time_adjustment(adjustment);
    require(rejected(), "invalid required time adjustment");
  }
  path.set_required_time_adjustment(0);
  for (double slack : {10., 11., std::numeric_limits<double>::infinity()}) {
    path.set_slack(slack);
    require(rejected(), "invalid effective period");
  }
  path.set_slack(-2);
  path.set_input_delay(0);
  require(!qor.getQorReg2RegFrequency(path), "input delay classified as reg2reg");
  path.set_input_delay(std::nullopt);
  path.set_output_delay(0);
  require(!qor.getQorReg2RegFrequency(path), "output delay classified as reg2reg");
  path.set_output_delay(std::nullopt);
  path.set_source_type(PathSourceType::kInput);
  require(!qor.getQorReg2RegFrequency(path), "input source classified as reg2reg");
  path.set_source_type(PathSourceType::kRegister);
  path.set_start_point("in");
  require(!qor.getQorReg2RegFrequency(path), "input port classified as reg2reg");
  path.set_start_point("launch");
  require(!qor.getQorReg2RegFrequency(path), "clock source classified as reg2reg");
  path.set_start_point("ff:Q");
  path.set_end_point("out");
  require(!qor.getQorReg2RegFrequency(path), "output port classified as reg2reg");
}

int main(int argc, char** argv)
{
  const std::string mode = argc > 1 ? argv[1] : "query";
  Database db;
  Config config;
  auto& reg = db.network().instances()["ff"];
  reg.set_instance_name("ff");
  reg.set_is_sequential(true);
  reg.set_output_pin_name("ff:Q");
  reg.set_clock_pin_name("ff:CK");
  reg.set_data_pin_name("ff:D");
  TimingArc trigger;
  trigger.set_trigger_trans_type(TransType::kFall);
  reg.get_clock_to_q_arc().get_timing_arc_list().push_back(trigger);
  for (const auto* port : {"Q", "CK", "D"}) {
    auto& pin = db.network().pins()[std::string("ff:") + port];
    pin.set_instance_name(db.strings(), "ff");
    pin.set_pin_name(db.strings(), port);
    pin.set_full_name(db.strings(), std::string("ff:") + port);
  }
  TimingPath path;
  path.set_start_point("ff:Q");
  path.set_launch_clock_pin_transition(TransType::kFall);
  path.set_clock_name("launch");
  ReportPathContext context(db);
  if (mode == "constant_cell" || mode == "misleading_cell_name") {
    const std::string master = mode == "constant_cell" ? "vendor_constant" : "TIEHI_buffer";
    auto& source = db.network().instances()["source"];
    source.set_instance_name("source");
    source.set_cell_name(master);
    auto& output = db.network().pins()["source:Z"];
    output.set_instance_name(db.strings(), "source");
    output.set_pin_name(db.strings(), "Z");
    output.set_net_name(db.strings(), "data_net");
    db.network().pins()["ff:D"].set_net_name(db.strings(), "data_net");
    db.network().nets()["data_net"].get_driver_pin_list().push_back("source:Z");
    auto& liberty_port = db.liberty().get_cell_map()[master].get_port_map()["Z"];
    liberty_port.set_is_output(true);
    LogicExpressionTerm term;
    term.set_operation_type(mode == "constant_cell" ? LogicOperationType::kOne : LogicOperationType::kPort);
    term.set_port_name("A");
    liberty_port.get_function_expression().get_term_list().push_back(term);
    const bool internal = context.startPoint(path).description.find("internal path startpoint") != std::string::npos;
    require(internal == (mode == "constant_cell"), "constant recognition must follow the output function, not the cell name");
    return 0;
  }
  if (mode == "query" || mode == "edge") {
    const auto pins = db.network().pins().size(), nets = db.network().nets().size(), instances = db.network().instances().size();
    const auto description = context.startPoint(path).description;
    if (mode == "query")
      require(db.network().pins().size() == pins && db.network().nets().size() == nets && db.network().instances().size() == instances,
              "report query inserted missing model objects");
    else
      require(description.find("falling edge-triggered") != std::string::npos, "falling launch described as rising");
    return 0;
  }
  for (const auto* name : {"launch", "capture", "in"}) {
    auto& pin = db.network().pins()[name];
    pin.set_is_port(true);
    pin.set_pin_name(db.strings(), name);
    pin.set_direction(PinDirection::kInput);
  }
  for (const auto* name : {"launch", "capture"}) {
    auto& clock = db.sdc().get_clock_map()[name];
    clock.set_clock_name(name);
    clock.set_period(10);
    clock.set_fall_edge(5);
    clock.set_source_list({name});
  }
  TimingCheckArc check;
  check.set_data_port("ff:D");
  check.set_clock_port("ff:CK");
  check.set_clock_trans_type(TransType::kRise);
  check.set_check_type(TimingCheckType::kSetup);
  check.set_check_time(0.1);
  reg.get_check_arc_list().push_back(check);
  path.set_start_point("in");
  path.set_end_point("ff:D");
  path.set_capture_clock_name("capture");
  path.set_analysis_type(AnalysisType::kMax);
  path.set_source_type(PathSourceType::kInput);
  path.set_check_type(TimingCheckType::kSetup);
  path.set_check_time(0.1);
  path.set_trans_type(TransType::kRise);
  if (mode == "frequency") {
    QorSummaryBuilder qor(db);
    path.set_launch_clock_transition(TransType::kRise);
    path.set_capture_time(10);
    path.set_slack(-2);
    require(!qor.getQorFrequency(path), "cross-clock frequency");
    path.set_clock_name("");
    require(!qor.getQorFrequency(path) && context.startPoint(path).description == "(input port)", "invented launch clock");
    path.set_clock_name("missing");
    path.set_capture_clock_name("missing");
    require(!qor.getQorFrequency(path), "borrowed period for unresolved clock");
    path.set_clock_name("launch");
    path.set_capture_clock_name("launch");
    path.set_capture_time(20);
    require(!qor.getQorFrequency(path), "multicycle frequency");
    path.set_capture_time(5);
    require(!qor.getQorFrequency(path), "half-cycle frequency");
    path.set_launch_time(1);
    path.set_launch_clock_network_delay(1);
    path.set_capture_time(12.5);
    path.set_capture_clock_source_latency(2);
    path.set_clock_reconvergence_pessimism(0.5);
    require(qor.getQorFrequency(path) == 1000.0 / 12, "single-cycle frequency ignored clock latencies");
    checkFrequencyEligibility(db);
    return 0;
  }
  if (mode == "model") {
    PathGroup group;
    group.setName("capture");
    group.endpointPaths()["ff:D"].push_back(path);
    db.pathGroups().push_back(group);
    for (bool virtual_launch : {false, true}) {
      if (virtual_launch)
        db.sdc().get_clock_map().at("launch").set_source_list({});
      for (auto edge : {TransType::kRise, TransType::kFall}) {
        db.pathGroups().front().endpointPaths().at("ff:D").front().set_capture_clock_transition(edge);
        CharacterizedLibrary model;
        CheckArcExtractor(db).extract(model, AnalysisType::kMax);
        require(model.get_timing_arc_list().size() == 1 && model.get_timing_arc_list().front().get_source_port() == "capture",
                "extracted input check used the launch clock or vanished with a virtual launch");
        require(model.get_timing_arc_list().front().get_timing_type() == (edge == TransType::kFall ? "setup_falling" : "setup_rising"),
                "model extraction reselected the first check arc instead of the path's capture edge");
      }
    }
    return 0;
  }
  auto& clock_point = db.graph().points()["ff:CK"];
  clock_point.set_is_clock_point(true);
  clock_point.setDefaultClock(db.strings(), "capture");
  clock_point.setLaunchClock(db.strings(), "capture");
  clock_point.get_clock_state("capture").waveforms[TransType::kRise].arrival_map[AnalysisType::kMin][TransType::kRise] = 0.;
  TimingClockUncertainty uncertainty;
  uncertainty.set_from_clocks({"launch"});
  uncertainty.set_to_clocks({"capture"});
  uncertainty.set_value(0.7);
  uncertainty.set_setup(true);
  uncertainty.set_hold(false);
  db.sdc().get_clock_uncertainty_list().push_back(uncertainty);
  auto& state = db.graph().points()["ff:D"].get_path_state_map()[AnalysisType::kMax][PathSourceType::kInput][TransType::kRise]["path"];
  state.set_path_state_tag(db.strings(), "path");
  state.set_start_point(db.strings(), "in");
  state.set_clock_name(db.strings(), "launch");
  state.set_trans_type(TransType::kRise);
  state.set_arrival(3);
  DelayCalculator delay(db, config);
  PathChecker checker(db, delay);
  const ExceptionThroughIndex index(db.sdc(), db.network());
  auto paths = PathSearcher(db, checker, index).findPathEnds("ff:D");
  require(paths.size() == 1 && std::abs(paths[0].get_required_time() - 9.2) < 1e-9 && std::abs(paths[0].get_slack() - 6.2) < 1e-9,
          "pair uncertainty check fixture changed");
  PathGroup group;
  group.setName("capture");
  group.endpointPaths()["ff:D"] = paths;
  db.pathGroups().push_back(group);
  const auto directory = std::filesystem::temp_directory_path() / ("ista-path-context-" + std::to_string(getpid()));
  std::filesystem::create_directories(directory);
  config.tr_temp_directory_path = directory.string() + "/";
  config.path_report_number = config.endpoint_path_report_number = 1;
  PathReportWriter(db, config).write(DelayType::kMax, StartEndType::kNone);
  std::ifstream report(directory / "timing_max.rpt");
  std::string text{std::istreambuf_iterator<char>(report), {}};
  std::filesystem::remove_all(directory);
  require(text.find("clock uncertainty") != std::string::npos && text.find("-0.700") != std::string::npos, "report omitted the selected pair uncertainty");
}
