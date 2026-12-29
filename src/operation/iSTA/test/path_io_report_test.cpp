#include "ParasiticFixture.hpp"
#include "json.hpp"
// SPDX-License-Identifier: MulanPSL-2.0
#include <unistd.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <vector>

#include "DelayCalculator.hpp"
#include "PathReportWriter.hpp"
#include "TimingAnalyzer.hpp"
#include "TimingJsonWriter.hpp"
#include "json.hpp"
using namespace ista;
static void require(bool ok, const char* message)
{
  if (!ok)
    throw std::runtime_error(message);
}
static bool near(double a, double b)
{
  return std::abs(a - b) < 1e-8;
}
static void checkLine(const std::string& text, const std::string& label, double increment, double arrival)
{
  auto pos = text.find(label);
  require(pos != std::string::npos, "selected IO row missing");
  std::istringstream row(text.substr(pos + label.size()));
  double actual_increment, actual_arrival;
  require(bool(row >> actual_increment >> actual_arrival) && near(actual_increment, increment) && near(actual_arrival, arrival),
          "report row does not match the selected IO constraint");
}
static void failedReceiverPath()
{
  Database db;
  Config config;
  db.liberty().set_nom_voltage(1.2);
  const auto directory = std::filesystem::temp_directory_path() / ("ista-failed-rc-" + std::to_string(getpid()));
  std::filesystem::create_directories(directory);
  config.tr_temp_directory_path = directory.string() + "/";
  config.timing_path_limit = 100;
  for (const auto& name : {std::string("in"), std::string("out"), std::string("u:A"), std::string("u:Y")}) {
    auto& pin = db.network().pins()[name];
    pin.set_full_name(db.strings(), name);
    pin.set_is_port(name == "in" || name == "out");
    pin.set_pin_name(db.strings(), pin.get_is_port() ? name : name.substr(2));
    pin.set_instance_name(db.strings(), pin.get_is_port() ? "" : "u");
    pin.set_direction(name == "in" || name == "u:A" ? PinDirection::kInput : PinDirection::kOutput);
    pin.set_net_name(db.strings(), name == "in" || name == "u:A" ? "n1" : "n2");
  }
  auto& instance = db.network().instances()["u"];
  instance.set_cell_name("io");
  instance.set_instance_name("u");
  instance.set_pin_name_list({"u:A", "u:Y"});
  for (auto name : {"n1", "n2"}) {
    auto& net = db.network().nets()[name];
    net.set_net_name(name);
    net.set_pin_name_list(std::string(name) == "n1" ? std::vector<std::string>{"in", "u:A"} : std::vector<std::string>{"u:Y", "out"});
  }
  auto& cell = db.liberty().get_cell_map()["io"];
  cell.set_cell_name("io");
  cell.set_nom_voltage(3.3);
  cell.get_port_map()["A"].set_is_input(true);
  cell.get_port_map()["Y"].set_is_output(true);
  auto& cell_arc = cell.get_cell_arc_list().emplace_back();
  cell_arc.set_source_port("A");
  cell_arc.set_sink_port("Y");
  cell_arc.set_is_timing_graph_arc(true);
  auto& timing = cell_arc.get_timing_arc_list().emplace_back();
  timing.set_sense(TimingArcSense::kPositive);
  for (auto edge : {TransType::kRise, TransType::kFall}) {
    timing.get_delay_table_map()[edge].set_value_list({.2});
    timing.get_slew_table_map()[edge].set_value_list({.3});
  }
  auto& parasitic = db.parasitics().nets()["n1"];
  parasitic.set_net_name("n1");
  ista::fixtureNodes(parasitic)["in"].set_capacitance(.01);
  ista::fixtureNodes(parasitic)["u:A"].set_capacitance(.04);
  ParasiticResistor resistance;
  resistance.set_source_node("in");
  resistance.set_sink_node("u:A");
  resistance.set_resistance(100.);
  parasitic.resistors().push_back(ista::fixtureResistor(parasitic,resistance));
  auto& clock = db.sdc().get_clock_map()["clk"];
  clock.set_clock_name("clk");
  clock.set_period(10.);
  clock.set_fall_edge(5.);
  std::vector<TimingIoDelay> ios;
  for (auto edge : {TransType::kRise, TransType::kFall}) {
    TimingIoDelay io;
    io.set_clock_name("clk");
    io.set_trans_type(edge);
    io.set_delay(1.);
    ios.push_back(io);
  }
  db.sdc().get_port_constraint_map()["in"].set_input_delays(ios, false);
  db.sdc().get_port_constraint_map()["in"].set_input_transition(.4);
  db.sdc().get_port_constraint_map()["out"].set_output_delays(ios, false);
  DelayCalculator delay(db, config);
  TimingAnalyzer(db, delay).analyze();
  bool found = false;
  for (auto& group : db.pathGroups())
    for (auto& [endpoint, paths] : group.endpointPaths())
      for (auto& path : paths)
        if (endpoint == "out" && path.get_analysis_type() == AnalysisType::kMax) {
          found = true;
          require(near(path.get_path_delay(), 1.2), "failed crossing did not propagate the explicit zero net delay");
        }
  require(found, "RC failure must retain explicitly nonbounding endpoint paths");
  require(near(db.graph().points().at("u:A").get_data_slew_map().at(AnalysisType::kMax).at(TransType::kRise), .4),
          "failed receiver must retain source slew for downstream calculation");
  TimingJsonWriter(db, config).write();
  std::ifstream input(directory / "timing_paths.json");
  std::string json((std::istreambuf_iterator<char>(input)), {});
  input.close();
  require(json.find("\"rc_nonbounding\":true") != std::string::npos && json.find("\"rc_failed\":true") != std::string::npos,
          "reported fallback path lost failure provenance");
  std::filesystem::remove_all(directory);
}

static void clockPathJson()
{
  Database db;
  Config config;
  const auto directory = std::filesystem::temp_directory_path() / ("ista-clock-path-json-" + std::to_string(getpid()));
  std::filesystem::create_directories(directory);
  config.tr_temp_directory_path = directory.string() + "/";
  config.timing_path_limit = 100;

  auto add_pin = [&](const std::string& name, const std::string& pin_name, const std::string& instance_name, bool is_port, PinDirection direction,
                     const std::string& net_name) {
    auto& pin = db.network().pins()[name];
    pin.set_full_name(db.strings(), name);
    pin.set_pin_name(db.strings(), pin_name);
    pin.set_instance_name(db.strings(), instance_name);
    pin.set_is_port(is_port);
    pin.set_direction(direction);
    pin.set_net_name(db.strings(), net_name);
    pin.set_load_vertex_idx(static_cast<int32_t>(db.graph().vertices().size()));
    auto& vertex = db.graph().vertices().emplace_back();
    vertex.set_pin_name(db.strings(), name);
    vertex.set_timing_point(&db.graph().points()[name]);
  };
  add_pin("clk", "clk", "", true, PinDirection::kInput, "clk_root");
  add_pin("buf:A", "A", "buf", false, PinDirection::kInput, "clk_root");
  add_pin("buf:Y", "Y", "buf", false, PinDirection::kOutput, "clk_leaf");
  add_pin("ff:CK", "CK", "ff", false, PinDirection::kInput, "clk_leaf");
  auto& buffer = db.network().instances()["buf"];
  buffer.set_instance_name("buf");
  buffer.set_cell_name("BUF");
  buffer.set_pin_name_list({"buf:A", "buf:Y"});
  auto& register_instance = db.network().instances()["ff"];
  register_instance.set_instance_name("ff");
  register_instance.set_cell_name("DFF");
  register_instance.set_pin_name_list({"ff:CK"});
  for (auto [name, pins] :
       {std::pair{"clk_root", std::vector<std::string>{"clk", "buf:A"}}, std::pair{"clk_leaf", std::vector<std::string>{"buf:Y", "ff:CK"}}}) {
    auto& net = db.network().nets()[name];
    net.set_net_name(name);
    net.set_pin_name_list(pins);
  }
  for (auto [pin_name, predecessor, predecessor_vertex] : {std::tuple{"ff:CK", "buf:Y", 2}, std::tuple{"buf:Y", "buf:A", 1}, std::tuple{"buf:A", "clk", 0}}) {
    auto& state = db.graph().points()[pin_name].get_clock_state("clk");
    for (auto mode : {AnalysisType::kMin, AnalysisType::kMax}) {
      for (auto edge : {TransType::kRise, TransType::kFall}) {
        auto& waveform = state.waveforms[edge];
        waveform.predecessor_map[mode][TransType::kRise] = predecessor;
        waveform.predecessor_vertex_map[mode][TransType::kRise] = predecessor_vertex;
        waveform.predecessor_trans_type_map[mode][TransType::kRise] = TransType::kRise;
      }
    }
  }
  auto& clock = db.sdc().get_clock_map()["clk"];
  clock.set_clock_name("clk");
  clock.set_period(10.);
  clock.set_source_list({"clk"});
  clock.set_is_propagated(true);

  TimingPath path;
  path.set_start_point("ff:Q");
  path.set_end_point("ff:D");
  path.set_clock_name("clk");
  path.set_capture_clock_name("clk");
  path.set_launch_clock_pin("ff:CK");
  path.set_capture_clock_pin("ff:CK");
  path.set_launch_clock_pin_transition(TransType::kRise);
  path.set_capture_clock_pin_transition(TransType::kRise);
  path.set_launch_clock_transition(TransType::kRise);
  path.set_capture_clock_transition(TransType::kRise);
  path.set_analysis_type(AnalysisType::kMax);
  path.set_check_type(TimingCheckType::kSetup);
  path.set_slack(-0.0);
  auto& point = path.get_point_list().emplace_back();
  point.set_arc_delay(-0.0);
  point.set_arrival(-0.0);
  PathGroup group;
  group.setName("clk");
  group.endpointPaths()["ff:D"].push_back(path);
  db.pathGroups().push_back(std::move(group));

  // Force display publication to fail after the timing JSON stream has opened.
  std::filesystem::create_directory(directory / "timing_paths.gdisplay");
  TimingJsonWriter(db, config).write();
  require(!std::filesystem::exists(directory / "timing_paths.gdisplay.tmp"), "failed timing display left a temporary file");
  std::ifstream input(directory / "timing_paths.json");
  std::string json((std::istreambuf_iterator<char>(input)), {});
  input.close();
  require(json.find("\"launch_clock_source_pin\":\"clk\"") != std::string::npos && json.find("\"launch_clock_endpoint_pin\":\"ff:CK\"") != std::string::npos
              && json.find("\"capture_clock_source_pin\":\"clk\"") != std::string::npos
              && json.find("\"capture_clock_endpoint_pin\":\"ff:CK\"") != std::string::npos,
          "timing JSON did not export physical clock endpoints");
  const auto document = nlohmann::json::parse(json);
  const auto& json_path = document.at("paths").at(0);
  for (double zero : {json_path.at("slack_ns").get<double>(), json_path.at("stages")[0].at("incremental_delay_ns").get<double>(),
                      json_path.at("stages")[0].at("arrival_ns").get<double>()})
    require(zero == 0.0 && !std::signbit(zero), "timing JSON retained negative zero");
  require(json_path.at("launch_clock_path").at(0).at("kind") == "point" && json_path.at("launch_clock_path").at(0).at("pin") == "clk"
              && json_path.at("capture_clock_path").at(0).at("pin") == "clk" && json.find("\"pin\":\"buf:A\"") != std::string::npos
              && json.find("\"pin\":\"buf:Y\"") != std::string::npos,
          "timing JSON did not export the source-to-endpoint clock path");
  std::filesystem::remove_all(directory);
}

static void visiblePointIncrements()
{
  Database db;
  Config config;
  const auto directory = std::filesystem::temp_directory_path() / ("ista-incr-" + std::to_string(getpid()));
  std::filesystem::create_directories(directory);
  config.tr_temp_directory_path = directory.string() + "/";
  config.path_report_number = config.endpoint_path_report_number = 1;
  TimingPath path;
  path.set_start_point("in");
  path.set_end_point("out");
  path.set_analysis_type(AnalysisType::kMax);
  path.set_launch_time(2.);
  path.set_input_delay(1.);
  path.set_path_delay(3.13);
  path.set_launch_clock_transition(TransType::kRise);
  path.set_capture_clock_transition(TransType::kRise);
  const auto add = [&](const std::string& name, PinDirection direction, double delay, double arrival) {
    auto& pin = db.network().pins()[name];
    pin.set_full_name(db.strings(), name);
    pin.set_is_port(name == "in" || name == "out");
    pin.set_direction(direction);
    auto& point = path.get_point_list().emplace_back();
    point.set_pin_name(name);
    point.set_trans_type(TransType::kRise);
    point.set_arc_delay(delay);
    point.set_arrival(arrival);
  };
  add("in", PinDirection::kInput, 0., 3.);
  add("u:A", PinDirection::kInput, .02, 3.02);
  add("u:Y", PinDirection::kOutput, .08, 3.10);
  add("out", PinDirection::kOutput, .03, 3.13);
  PathGroup group;
  group.setName("clk");
  group.endpointPaths()["out"].push_back(path);
  db.pathGroups().push_back(std::move(group));
  PathReportWriter(db, config).write(DelayType::kMax, StartEndType::kNone);
  std::ifstream report(directory / "timing_max.rpt");
  const std::string text{std::istreambuf_iterator<char>(report), {}};
  report.close();
  require(text.find("u/A") == std::string::npos, "intermediate input pin should be hidden");
  checkLine(text, "in (in)", 0., 3.);
  checkLine(text, "u/Y", .10, 3.10);
  checkLine(text, "out (out)", .03, 3.13);

  config.input_pins = true;
  PathReportWriter(db, config).write(DelayType::kMax, StartEndType::kNone);
  std::ifstream expanded_report(directory / "timing_max.rpt");
  const std::string expanded{std::istreambuf_iterator<char>(expanded_report), {}};
  expanded_report.close();
  checkLine(expanded, "in (in)", 0., 3.);
  checkLine(expanded, "u/A", .02, 3.02);
  checkLine(expanded, "u/Y", .08, 3.10);
  checkLine(expanded, "out (out)", .03, 3.13);
  std::filesystem::remove_all(directory);
}

int main()
{
  visiblePointIncrements();
  failedReceiverPath();
  clockPathJson();
  for (int choice : {0, 1})
    for (int scenario : {0, 1, 2, 3, 4}) {
      Database db;
      Config config;
      for (const auto* name : {"in", "out"}) {
        auto& pin = db.network().pins()[name];
        pin.set_full_name(db.strings(), name);
        pin.set_pin_name(db.strings(), name);
        pin.set_is_port(true);
        pin.set_net_name(db.strings(), "wire");
        pin.set_direction(std::string(name) == "in" ? PinDirection::kInput : PinDirection::kOutput);
      }
      auto& net = db.network().nets()["wire"];
      net.set_net_name("wire");
      net.set_pin_name_list({"in", "out"});
      for (const auto* name : {"launch", "capture"}) {
        auto& clock = db.sdc().get_clock_map()[name];
        clock.set_clock_name(name);
        clock.set_period(10);
        clock.set_fall_edge(5);
        for (auto mode : {AnalysisType::kMin, AnalysisType::kMax})
          for (auto edge : {TransType::kRise, TransType::kFall}) {
            clock.set_source_latency(mode, clockVariation(mode), edge, std::string(name) == "launch" ? 2 : 1);
            clock.set_network_latency(mode, edge, std::string(name) == "launch" ? 3 : 2);
          }
      }
      if (scenario == 2)
        db.sdc().get_clock_map().at("capture").set_is_propagated(true);
      if (scenario >= 3) {
        auto& ref = db.network().pins()["ref"];
        ref.set_full_name(db.strings(), "ref");
        ref.set_pin_name(db.strings(), "ref");
        ref.set_is_port(true);
        ref.set_direction(scenario == 4 ? PinDirection::kInout : PinDirection::kInput);
        ref.set_net_name(db.strings(), "reference");
        auto& ref_net = db.network().nets()["reference"];
        ref_net.set_net_name("reference");
        ref_net.set_pin_name_list({"ref"});
        db.sdc().get_clock_map().at("capture").set_source_list({"ref"});
      }
      std::vector<TimingIoDelay> inputs, outputs;
      for (auto edge : {TransType::kRise, TransType::kFall}) {
        const bool fall = edge == TransType::kFall;
        TimingIoDelay in;
        in.set_clock_name("launch");
        in.set_clock_trans_type(edge);
        in.set_trans_type(edge);
        in.set_delay(choice == 0 ? (fall ? 1 : 9) : (fall ? 20 : 1));
        in.set_source_latency_included(scenario == 1);
        in.set_network_latency_included(scenario == 1);
        inputs.push_back(in);
        TimingIoDelay out;
        out.set_clock_name("capture");
        out.set_clock_trans_type(edge);
        out.set_trans_type(edge);
        out.set_delay(choice == 0 ? (fall ? 20 : 0) : (fall ? 1 : 9));
        out.set_source_latency_included(scenario == 1);
        out.set_network_latency_included(scenario == 1);
        if (scenario >= 3)
          out.set_reference_pin("ref");
        outputs.push_back(out);
      }
      db.sdc().get_port_constraint_map()["in"].set_input_delays(inputs, false);
      db.sdc().get_port_constraint_map()["in"].set_input_transition(0.1);
      db.sdc().get_port_constraint_map()["out"].set_output_delays(outputs, false);
      DelayCalculator delay(db, config);
      TimingAnalyzer(db, delay).analyze();
      TimingPath* chosen = nullptr;
      for (auto& group : db.pathGroups())
        for (auto& [endpoint, paths] : group.endpointPaths())
          for (auto& path : paths)
            if (endpoint == "out" && path.get_analysis_type() == AnalysisType::kMax)
              chosen = &path;
      require(chosen && chosen->get_trans_type() == TransType::kFall, "fixture did not select the falling data path");
      // A reference pin on an ideal clock includes source latency only.
      const double launch = scenario == 1 ? 5 : 10, capture = scenario == 1 ? 15 : (scenario == 2 || scenario >= 3) ? 16 : 18;
      const double in = choice == 0 ? 1 : 20, out = choice == 0 ? 20 : 1;
      require(chosen->get_input_delay() == in && chosen->get_output_delay() == out && chosen->get_launch_clock_transition() == TransType::kFall,
              "selected IO context was lost in propagation or tracing");
      require(near(chosen->get_launch_time(), launch) && near(chosen->get_capture_time(), capture) && near(chosen->get_path_delay(), launch + in)
                  && near(chosen->get_required_time(), capture - out),
              "selected clock latency changed");
      const auto directory = std::filesystem::temp_directory_path() / ("ista-io-report-" + std::to_string(getpid()));
      std::filesystem::create_directories(directory);
      config.tr_temp_directory_path = directory.string() + "/";
      config.path_report_number = config.endpoint_path_report_number = 1;
      PathReportWriter(db, config).write(DelayType::kMax, StartEndType::kNone);
      std::ifstream report(directory / "timing_max.rpt");
      std::string text{std::istreambuf_iterator<char>(report), {}};
      report.close();
      std::filesystem::remove_all(directory);
      checkLine(text, "input external delay", in, launch + in);
      checkLine(text, "output external delay", -out, capture - out);
      require(text.find("clock launch (fall edge)") != std::string::npos, "selected falling launch label lost");
      if (scenario == 2)
        require(text.find("clock network delay (ideal)") != std::string::npos && text.find("clock network delay (propagated)") != std::string::npos,
                "capture network label reused the launch clock policy");
    }
}
