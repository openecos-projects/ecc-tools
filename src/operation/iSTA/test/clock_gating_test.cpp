// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <cmath>
#include <optional>
#include <stdexcept>

#include "ClockGatingChecker.hpp"
#include "DataManager.hpp"
#include "DelayCalculator.hpp"
#include "MinTimingDataExporter.hpp"
#include "PathChecker.hpp"
#include "SparseTimingSnapshot.hpp"
#include "TimingAnalyzer.hpp"
#include "TimingDataExporter.hpp"
#include "sdc/ExceptionMatcher.hpp"
using namespace ista;
namespace {
void require(bool condition, const char* message)
{
  if (!condition)
    throw std::runtime_error(message);
}
void near(double actual, double expected, const char* message)
{
  require(std::abs(actual - expected) < 1e-9, message);
}
Database design(bool high, bool invert_clock, bool invert_output)
{
  Database db;
  auto& gate = db.network().instances()["gate"];
  gate.set_instance_name("gate");
  gate.set_cell_name("GATE");
  auto& ff = db.network().instances()["ff"];
  ff.set_instance_name("ff");
  ff.set_is_sequential(true);
  ff.set_clock_pin_name("ff:CK");
  for (const auto& name : {"gate:C", "gate:E", "gate:Y", "ff:CK"}) {
    const std::string full = name;
    auto& pin = db.network().pins()[full];
    pin.set_full_name(db.strings(), full);
    pin.set_instance_name(db.strings(), full.substr(0, full.find(':')));
    pin.set_pin_name(db.strings(), full.substr(full.find(':') + 1));
    db.graph().points()[full];
  }
  db.network().pins()["in"].set_is_port(true);
  auto& output = db.liberty().get_cell_map()["GATE"].get_port_map()["Y"];
  output.set_is_output(true);
  LogicExpression expression;
  auto term = [&](LogicOperationType op, const char* port = "") {
    LogicExpressionTerm value;
    value.set_operation_type(op);
    value.set_port_name(port);
    expression.get_term_list().push_back(value);
  };
  term(LogicOperationType::kPort, "C");
  if (invert_clock)
    term(LogicOperationType::kNot);
  term(LogicOperationType::kPort, "E");
  term(LogicOperationType::kNot);  // NAND2B-style inverted enable.
  term(high ? LogicOperationType::kAnd : LogicOperationType::kOr);
  if (invert_output)
    term(LogicOperationType::kNot);
  output.set_function_expression(expression);
  auto arc = [&](const char* from, const char* to, ArcType type) {
    Arc a;
    a.set_source_pin(db.strings(), from);
    a.set_sink_pin(db.strings(), to);
    a.set_type(type);
    auto i = db.graph().arcs().size();
    db.graph().arcs().push_back(a);
    db.graph().incomingArcs()[to].push_back(i);
    db.graph().outgoingArcs()[from].push_back(i);
  };
  arc("gate:C", "gate:Y", ArcType::kCell);
  arc("gate:E", "gate:Y", ArcType::kCell);
  arc("gate:Y", "ff:CK", ArcType::kNet);
  for (const auto* name : {"clk", "launch"}) {
    auto& clock = db.sdc().get_clock_map()[name];
    clock.set_clock_name(name);
    clock.set_period(10);
    clock.set_fall_edge(3);
  }
  for (const auto* pin : {"gate:C", "gate:Y", "ff:CK"}) {
    auto& point = db.graph().points()[pin];
    point.set_is_clock_point(true);
    for (auto mode : {AnalysisType::kMin, AnalysisType::kMax})
      for (auto edge : {TransType::kRise, TransType::kFall}) {
        auto& wave = point.get_clock_state("clk").waveforms[edge];
        wave.arrival_map[mode][edge] = 0.;
        wave.slew_map[mode][edge] = .03;
      }
  }
  db.graph().endpoints().push_back("ff:D");  // Existing structural endpoint must survive reset.
  return db;
}

void checkExport(const Database& source, TimingPathState path)
{
  // Test both full STA and structural preparation, including the single-clock
  // case that must select the sparse contract solely because of this gate.
  for (bool structural : {false, true}) {
    for (bool single_clock : {false, true}) {
      for (auto exception : {std::optional<TimingExceptionType>{}, std::optional{TimingExceptionType::kMinDelay}, std::optional{TimingExceptionType::kMaxDelay},
                             std::optional{TimingExceptionType::kFalsePath}}) {
        DataManager::initInst();
        auto& db = STADM.getDatabase();
        db = source;
        if (single_clock) {
          db.sdc().get_clock_map().erase("launch");
          path.set_clock_name(db.strings(), "clk");
        } else {
          path.set_clock_name(db.strings(), "launch");
        }
        if (structural)
          for (auto& [name, point] : db.graph().points())
            for (auto& [clock, state] : point.get_clock_state_map()) {
              state.waveforms.clear();
              state.is_structural = true;
            }
        if (exception) {
          TimingException budget;
          budget.set_type(*exception);
          budget.set_delay(.4);
          budget.set_to_objects({{ExceptionObjectType::kPin, "gate:E"}});
          db.sdc().get_path_exception_list().push_back(budget);
        }
        ClockGatingChecker(db).infer();
        for (auto mode : {AnalysisType::kMax, AnalysisType::kMin})
          for (auto edge : {TransType::kRise, TransType::kFall}) {
            auto& state = db.graph().points().at("gate:E").get_path_state_map()[mode][PathSourceType::kInput][edge]["gate"];
            state = path;
            state.set_trans_type(edge);
            state.set_path_state_tag(db.strings(), "gate");
            state.set_exception_state_list(ExceptionMatcher(db.sdc(), db.network()).initState("in", path.get_clock_name(), TransType::kRise, mode, edge));
            auto& launch = db.graph().points().at("ff:CK").get_path_state_map()[mode][PathSourceType::kRegister][edge]["clock"];
            launch.set_start_point(db.strings(), "ff:CK");
            launch.set_clock_name(db.strings(), "clk");
            launch.set_trans_type(edge);
            launch.set_arrival(0.);
            launch.set_path_state_tag(db.strings(), "clock");
          }
        auto snapshot = TimingDataExporter::exportData(db, STADM.getConfig());
        if (structural) {
          exportMinTimingModel(snapshot, db, STADM.getConfig());
          SparseTimingExportAdapter::compileModel(snapshot);
        } else {
          exportMinTimingData(snapshot, db, STADM.getConfig());
          SparseTimingExportAdapter::compile(snapshot);
        }
        require(snapshot.schema_version == 3 && snapshot.sparse.enabled, "gate check did not select sparse export");
        for (const auto& message : snapshot.sparse.unsupported)
          require(false, message.c_str());
        for (const auto& message : snapshot.sparse_min.unsupported)
          require(false, message.c_str());
        require(snapshot.timing_check_arcs.empty(), "inferred gate fabricated a Liberty constraint LUT");
        if (exception == TimingExceptionType::kFalsePath) {
          require(snapshot.sparse.checks.empty() && snapshot.min_contexts.empty(), "false-path gate leaked into optimization");
        } else {
          require(snapshot.sparse.checks.size() == 2 && snapshot.min_contexts.size() == 2, "gate lost a setup/hold transition");
          DelayCalculator delay(db, STADM.getConfig());
          PathChecker checker(db, delay);
          for (const auto& rule : snapshot.sparse.checks) {
            const auto edge = rule.transition == 0 ? TransType::kRise : TransType::kFall;
            const auto& state = db.graph().points().at("gate:E").get_path_state_map()[AnalysisType::kMax][PathSourceType::kInput][edge]["gate"];
            const auto expected = checker.checkPath(state, "gate:E", AnalysisType::kMax);
            require(expected && rule.valid && rule.endpoint_arc == -1, "gate opening rule lost its native context");
            near(rule.check_coefficient, 0., "gate opening rule requires a fabricated LUT");
            near(rule.intercept_ps, expected->required() * snapshot.time_unit_ps, "gate setup export changed required time");
            near(rule.reference_required_ps, rule.intercept_ps, "gate setup model disagrees with native reference");
          }
          for (const auto& context : snapshot.min_contexts) {
            const auto edge = context.data_transition == 1 ? TransType::kRise : TransType::kFall;
            const auto& state = db.graph().points().at("gate:E").get_path_state_map()[AnalysisType::kMin][PathSourceType::kInput][edge]["gate"];
            const auto expected = checker.checkPath(state, "gate:E", AnalysisType::kMin);
            require(expected && context.check_type == static_cast<int32_t>(TimingCheckType::kClockGatingHold), "gate hold lost its check class");
            require(context.capture_pin == "gate:C" && context.capture_clock == expected->captureClock(), "gate hold lost capture identity");
            near(context.required_ps, expected->required() * snapshot.time_unit_ps, "gate hold export changed required time");
            near(context.normal_required_ps, expected->check().required * snapshot.time_unit_ps, "gate hold lost the unadjusted window");
          }
          auto pin = std::find_if(snapshot.pins.begin(), snapshot.pins.end(), [](const auto& p) { return p.name == "gate:E"; });
          require(
              pin != snapshot.pins.end() && pin->max_qualification.valid == std::array{true, true} && pin->min_qualification.valid == std::array{true, true},
              "exported gate rules did not qualify both endpoint transitions");
        }
        DataManager::destroyInst();
      }
    }
  }
}

void checkGate(bool high, bool invert_clock, bool invert_output)
{
  auto db = design(high, invert_clock, invert_output);
  ClockGatingChecker(db).infer();
  require(db.graph().clockGatingChecks().at("gate:E").size() == 2, "missing inferred setup/hold pair");
  require(TimingStateQuery(db).isConstrainedEndPoint("gate:E"), "inferred gate is not a constrained endpoint");
  Config config;
  DelayCalculator delay(db, config);
  PathChecker checker(db, delay);
  TimingPathState path;
  path.set_start_point(db.strings(), "in");
  path.set_clock_name(db.strings(), "launch");
  path.set_launch_clock_trans_type(TransType::kRise);
  path.set_trans_type(TransType::kRise);
  path.set_slew(.03);
  const bool active_high = high != invert_clock;
  for (double launch : {0., 3., 7.}) {
    db.sdc().get_clock_map().at("launch").set_rise_edge(launch);
    db.sdc().get_clock_map().at("launch").set_fall_edge(launch + 2.);
    path.set_arrival(launch + .2);
    path.set_launch_time(launch);
    const auto hold = checker.checkPath(path, "gate:E", AnalysisType::kMin);
    const auto setup = checker.checkPath(path, "gate:E", AnalysisType::kMax);
    require(hold && setup, "clock gate disappeared from path checking");
    const double hold_edge = active_high ? 3. : launch < 3. ? 0. : 10.;
    const double setup_edge = active_high ? 10. : launch < 3. ? 3. : 13.;
    near(hold->required(), hold_edge, "wrong gate closing edge");
    near(setup->required(), setup_edge, "wrong gate opening edge");
    require(hold->check().type == TimingCheckType::kClockGatingHold, "gate lost its report identity");
  }
  TimingException budget;
  budget.set_type(TimingExceptionType::kMinDelay);
  budget.set_delay(.4);
  budget.set_to_objects({{ExceptionObjectType::kPin, "gate:E"}});
  db.sdc().get_path_exception_list().push_back(budget);
  path.set_exception_state_list(ExceptionMatcher(db.sdc(), db.network()).initState("in", "launch", TransType::kRise, AnalysisType::kMin, TransType::kRise));
  near(checker.checkPath(path, "gate:E", AnalysisType::kMin)->required(), 7.4, "gate min-delay margin contains an extra clock cycle");
  db.sdc().get_path_exception_list().front().set_type(TimingExceptionType::kFalsePath);
  require(!checker.checkPath(path, "gate:E", AnalysisType::kMin), "false path did not disable gate check");
  ClockGatingChecker(db).infer();
  require(std::count(db.graph().endpoints().begin(), db.graph().endpoints().end(), "gate:E") == 1, "reanalysis duplicated gate endpoint");
  Graph copied = db.graph();
  copied.clearTiming();
  require(copied.clockGatingChecks().empty() && copied.endpoints() == std::vector<std::string>{"ff:D"}, "graph copy/reset retained derived endpoint");
  require(db.graph().clockGatingChecks().size() == 1, "graph copy reset mutated source");
  db.sdc().get_path_exception_list().clear();
  path.set_exception_state_list({});
  require(checker.checkPath(path, "gate:E", AnalysisType::kMin).has_value(), "export fixture has no native gate check");
  checkExport(db, path);
  // Model preparation has clock topology but deliberately no numeric waveforms.
  for (auto& [name, point] : db.graph().points())
    for (auto& [clock, state] : point.get_clock_state_map()) {
      state.waveforms.clear();
      state.is_structural = true;
    }
  ClockGatingChecker(db).infer();
  require(db.graph().clockGatingChecks().size() == 1, "structural model silently lost gate endpoints");
  db.graph().simValues().setValue("gate:E", TimingCaseValue::kZero);
  ClockGatingChecker(db).infer();
  require(db.graph().clockGatingChecks().empty(), "constant enable kept a gate check");
  db.graph().simValues().clear();
  db.graph().arcs().back().set_is_disable_arc(true);
  ClockGatingChecker(db).infer();
  require(db.graph().clockGatingChecks().empty(), "gate with no active sequential clock fanout was checked");
}
}  // namespace
int main()
{
  for (bool high : {true, false})
    for (bool inverted_clock : {false, true})
      for (bool inverted_output : {false, true})
        checkGate(high, inverted_clock, inverted_output);
  {
    auto db = design(true, false, false);
    // Exported clocks qualify even without a generated-clock definition or a
    // downstream register. Ordinary data fanout does not qualify.
    db.network().instances().at("ff").set_is_sequential(false);
    ClockGatingChecker(db).infer();
    require(db.graph().clockGatingChecks().empty(), "ordinary data fanout enabled gate checks");
    auto& output = db.network().pins().at("ff:CK");
    output.set_is_port(true);
    output.set_direction(PinDirection::kOutput);
    ClockGatingChecker(db).infer();
    require(db.graph().clockGatingChecks().contains("gate:E"), "exported clock lost gate checks without a generated clock");
    db.graph().arcs().back().set_is_disable_arc(true);
    ClockGatingChecker(db).infer();
    require(db.graph().clockGatingChecks().empty(), "disabled output net enabled gate checks");
    db.graph().arcs().back().set_is_disable_arc(false);
    auto& root = db.sdc().get_clock_map()["independent"];
    root.set_clock_name("independent");
    root.set_source_objects({"ff:CK"});
    ClockGatingChecker(db).infer();
    require(db.graph().clockGatingChecks().empty(), "output primary-clock boundary enabled upstream gate checks");
  }
  {
    auto db = design(true, false, false);
    ClockGatingChecker(db).infer();
    Config config;
    DelayCalculator delay(db, config);
    PathChecker checker(db, delay);
    TimingPathState path;
    path.set_start_point(db.strings(), "in");
    path.set_clock_name(db.strings(), "launch");
    path.set_launch_clock_trans_type(TransType::kRise);
    path.set_trans_type(TransType::kRise);
    auto& launch = db.sdc().get_clock_map().at("launch");
    launch.set_period(6.);
    for (const auto [phase, required] : {std::pair{0., 3.}, std::pair{1., 3.}, std::pair{3., 5.}}) {
      launch.set_rise_edge(phase);
      launch.set_fall_edge(phase + 2.);
      near(checker.checkPath(path, "gate:E", AnalysisType::kMin)->required(), required, "different periods lost the worst gate hold window across cycles");
    }
    launch.set_period(10.);
    db.sdc().get_clock_map().at("clk").set_waveform({0., 2., 6., 8.});
    for (const auto [phase, required] : {std::pair{0., 2.}, std::pair{3., 2.}, std::pair{6., 8.}, std::pair{9., 8.}}) {
      launch.set_rise_edge(phase);
      launch.set_fall_edge(phase + .5);
      near(checker.checkPath(path, "gate:E", AnalysisType::kMin)->required(), required, "multi-pulse clock paired gate hold with another active window");
    }
  }
  for (bool high : {true, false}) {
    auto db = design(high, false, false);
    auto& capture = db.sdc().get_clock_map().at("clk");
    capture.set_period(6.);
    capture.set_fall_edge(2.);
    ClockGatingChecker(db).infer();
    Config config;
    DelayCalculator delay(db, config);
    PathChecker checker(db, delay);
    TimingPathState path;
    path.set_start_point(db.strings(), "in");
    path.set_clock_name(db.strings(), "launch");
    path.set_launch_clock_trans_type(TransType::kRise);
    path.set_trans_type(TransType::kRise);
    for (double phase : {0., 1., 3.}) {
      auto& launch = db.sdc().get_clock_map().at("launch");
      launch.set_rise_edge(phase);
      launch.set_fall_edge(phase + .5);
      const double required = high ? (phase < 3. ? 2. : 4.) : (phase < 3. ? 4. : 6.);
      near(checker.checkPath(path, "gate:E", AnalysisType::kMin)->required(), required, "reverse period ratio selected a wrong hold cycle");
    }
  }
  {
    auto db = design(true, false, false);
    auto& state = db.graph().points().at("gate:C").get_clock_state("clk");
    for (auto source : {TransType::kRise, TransType::kFall}) {
      auto& wave = state.waveforms[source];
      wave.arrival_map.clear();
      wave.slew_map.clear();
      for (auto mode : {AnalysisType::kMin, AnalysisType::kMax}) {
        const auto local = source == TransType::kRise ? TransType::kFall : TransType::kRise;
        wave.arrival_map[mode][local] = 0.;
        wave.slew_map[mode][local] = .03;
      }
    }
    ClockGatingChecker(db).infer();
    Config config;
    DelayCalculator delay(db, config);
    PathChecker checker(db, delay);
    TimingPathState path;
    path.set_start_point(db.strings(), "in");
    path.set_clock_name(db.strings(), "launch");
    path.set_launch_clock_trans_type(TransType::kRise);
    path.set_trans_type(TransType::kRise);
    auto check = checker.checkPath(path, "gate:E", AnalysisType::kMin);
    require(check && check->check().capture_transition == TransType::kRise && check->check().capture_pin_transition == TransType::kFall,
            "inverted clock lost local/source edge identity");
    near(check->required(), 0., "inverted clock closed on the wrong source edge");
  }
  auto db = design(true, false, false);
  auto& second = db.sdc().get_clock_map()["second"];
  second.set_clock_name("second");
  second.set_period(20);
  second.set_fall_edge(9);
  auto& input = db.graph().points().at("gate:C");
  input.get_clock_state("second") = input.get_clock_state("clk");
  ClockGatingChecker(db).infer();
  require(db.graph().clockGatingChecks().at("gate:E").size() == 2, "unreachable capture clock added a gate check");
  Config config;
  DelayCalculator delay(db, config);
  PathChecker checker(db, delay);
  TimingPathState path;
  path.set_start_point(db.strings(), "in");
  path.set_clock_name(db.strings(), "launch");
  path.set_launch_clock_trans_type(TransType::kRise);
  path.set_trans_type(TransType::kRise);
  auto checks = checker.checkPathCandidates(path, "gate:E", AnalysisType::kMin);
  require(checks.size() == 1 && checks.front().captureClock() == "clk", "gate borrowed another clock on the same input pin");
  auto old = db.graph().points().at("ff:CK").get_clock_state("clk");
  db.graph().points().at("ff:CK").clearClockStates();
  db.graph().points().at("ff:CK").get_clock_state("second") = old;
  ClockGatingChecker(db).infer();
  require(db.graph().clockGatingChecks().empty(), "gate traversed a separate primary-clock boundary");
  db.graph().points().at("gate:Y").clearClockStates();
  db.graph().points().at("gate:Y").get_clock_state("second") = old;
  input.get_clock_state_map().erase("second");
  ClockGatingChecker(db).infer();
  require(db.graph().clockGatingChecks().empty(), "gate traversed a new primary clock at its output");
  db.network().instances().at("ff").set_is_sequential(false);
  auto& generated = db.sdc().get_clock_map()["generated"];
  generated.set_clock_name("generated");
  generated.set_master_clock_name("clk");
  generated.set_source_list({"gate:Y"});
  ClockGatingChecker(db).infer();
  require(db.graph().clockGatingChecks().contains("gate:E"), "exported generated clock lost upstream gate checks without register fanout");
  {
    struct LatchTiming
    {
      double data_delay = 0.2;
      double clock_delay = 0.2;
      std::optional<double> fall_data_delay;
      std::optional<double> fall_clock_delay;
      double rise_latency = 0.0;
      double fall_latency = 0.0;
      double late_latency = 0.0;
      std::vector<double> waveform;
      bool inverted_clock = false;
      // Feed latch D from input port en_in, delayed against virtual clock vclk.
      std::optional<double> virtual_input_delay;
    };
    auto analyze_latch_gating = [&](bool ff_rise, bool latch_open_rise, double comb_delay, bool gate_high = true, LatchTiming timing = {}) {
      Database latch_db;
      latch_db.network().setName("latch_clock_gating");
      auto& clock = latch_db.sdc().get_clock_map()["clk"];
      clock.set_clock_name("clk");
      clock.set_period(10.0);
      clock.set_rise_edge(0.0);
      clock.set_fall_edge(5.0);
      clock.set_source_list({"clk"});
      if (!timing.waveform.empty()) {
        clock.set_waveform(timing.waveform);
      }

      auto add_pin = [&](const std::string& name, const std::string& instance, const std::string& port, PinDirection direction, bool is_port) {
        auto& pin = latch_db.network().pins()[name];
        pin.set_full_name(latch_db.strings(), name);
        pin.set_pin_name(latch_db.strings(), port);
        pin.set_instance_name(latch_db.strings(), instance);
        pin.set_is_port(is_port);
        pin.set_direction(direction);
        if (!instance.empty()) {
          latch_db.network().instances()[instance].get_pin_name_list().push_back(name);
        }
      };
      auto add_net = [&](const std::string& name, std::vector<std::string> pins) {
        auto& net = latch_db.network().nets()[name];
        net.set_net_name(name);
        net.set_pin_name_list(std::move(pins));
        for (const auto& pin : net.get_pin_name_list()) {
          latch_db.network().pins().at(pin).set_net_name(latch_db.strings(), name);
        }
      };
      auto make_arc = [](const std::string& src, const std::string& dst, double delay, bool is_clock, TransType trigger, bool is_latch_data) {
        TimingCellArc arc;
        arc.set_source_port(src);
        arc.set_sink_port(dst);
        arc.set_delay(delay);
        arc.set_delay_min(delay);
        arc.set_delay_max(delay);
        arc.set_is_clock_arc(is_clock);
        arc.set_is_latch_data_arc(is_latch_data);
        TimingArc variant;
        variant.set_arc_idx(0);
        variant.set_sense(is_clock ? TimingArcSense::kNonUnate : TimingArcSense::kPositive);
        if (trigger != TransType::kNone) {
          variant.set_trigger_trans_type(trigger);
        }
        for (auto edge : {TransType::kRise, TransType::kFall}) {
          variant.get_delay_table_map()[edge].set_value_list({delay});
          variant.get_slew_table_map()[edge].set_value_list({0.05});
        }
        arc.get_timing_arc_list().push_back(variant);
        return arc;
      };

      add_pin("clk", "", "clk", PinDirection::kInput, true);
      add_pin("data", "", "data", PinDirection::kInput, true);
      for (const char* port : {"CK", "D", "Q"}) {
        const auto dir = std::string(port) == "Q" ? PinDirection::kOutput : PinDirection::kInput;
        add_pin(std::string("ff_launch:") + port, "ff_launch", port, dir, false);
        add_pin(std::string("ff_end:") + port, "ff_end", port, dir, false);
      }
      add_pin("comb:A", "comb", "A", PinDirection::kInput, false);
      add_pin("comb:Y", "comb", "Y", PinDirection::kOutput, false);
      for (const char* port : {"GN", "D", "Q"}) {
        const auto dir = std::string(port) == "Q" ? PinDirection::kOutput : PinDirection::kInput;
        add_pin(std::string("latch:") + port, "latch", port, dir, false);
      }
      add_pin("gate:C", "gate", "C", PinDirection::kInput, false);
      add_pin("gate:E", "gate", "E", PinDirection::kInput, false);
      add_pin("gate:Y", "gate", "Y", PinDirection::kOutput, false);

      if (timing.inverted_clock) {
        add_pin("inv:A", "inv", "A", PinDirection::kInput, false);
        add_pin("inv:Y", "inv", "Y", PinDirection::kOutput, false);
        add_net("clk_net", {"clk", "ff_launch:CK", "inv:A", "gate:C"});
        add_net("latch_clk_net", {"inv:Y", "latch:GN"});
        auto& cell = latch_db.liberty().get_cell_map()["INV"];
        cell.set_cell_name("INV");
        cell.get_port_map()["A"].set_port_name("A");
        cell.get_port_map()["A"].set_is_input(true);
        cell.get_port_map()["Y"].set_port_name("Y");
        cell.get_port_map()["Y"].set_is_output(true);
        LogicExpressionTerm input, invert;
        input.set_operation_type(LogicOperationType::kPort);
        input.set_port_name("A");
        invert.set_operation_type(LogicOperationType::kNot);
        LogicExpression function;
        function.set_term_list({input, invert});
        cell.get_port_map()["Y"].set_function_expression(function);
        auto inverter_arc = make_arc("A", "Y", 0.0, false, TransType::kNone, false);
        inverter_arc.get_timing_arc_list().front().set_sense(TimingArcSense::kNegative);
        cell.get_cell_arc_list().push_back(inverter_arc);
        auto& inverter = latch_db.network().instances()["inv"];
        inverter.set_instance_name("inv");
        inverter.set_cell_name("INV");
      } else {
        add_net("clk_net", {"clk", "ff_launch:CK", "latch:GN", "gate:C"});
      }
      add_net("in_net", {"data", "ff_launch:D", "ff_end:D"});
      add_net("ff_q_net", {"ff_launch:Q", "comb:A"});
      if (timing.virtual_input_delay) {
        add_pin("en_in", "", "en_in", PinDirection::kInput, true);
        add_net("comb_y_net", {"comb:Y"});
        add_net("latch_d_net", {"en_in", "latch:D"});
        auto& virtual_clock = latch_db.sdc().get_clock_map()["vclk"];
        virtual_clock.set_clock_name("vclk");
        virtual_clock.set_period(clock.get_period());
        virtual_clock.set_rise_edge(clock.get_rise_edge());
        virtual_clock.set_fall_edge(clock.get_fall_edge());
        std::vector<TimingIoDelay> delays;
        for (auto mode : {AnalysisType::kMin, AnalysisType::kMax}) {
          for (auto edge : {TransType::kRise, TransType::kFall}) {
            TimingIoDelay delay;
            delay.set_clock_name("vclk");
            delay.set_analysis_type(mode);
            delay.set_trans_type(edge);
            delay.set_delay(*timing.virtual_input_delay);
            delays.push_back(delay);
          }
        }
        latch_db.sdc().get_port_constraint_map()["en_in"].set_input_delays(delays, false);
        latch_db.sdc().get_port_constraint_map()["en_in"].set_input_transition(0.05);
      } else {
        add_net("latch_d_net", {"comb:Y", "latch:D"});
      }
      add_net("enable_net", {"latch:Q", "gate:E"});
      add_net("gated_clk_net", {"gate:Y", "ff_end:CK"});
      add_net("end_q_net", {"ff_end:Q"});

      const std::string ff_cell_name = ff_rise ? "DFFP" : "DFFN";
      auto register_ff_cell = [&](const std::string& cell_name, TransType trigger) {
        auto& cell = latch_db.liberty().get_cell_map()[cell_name];
        cell.set_cell_name(cell_name);
        cell.set_is_sequential(true);
        cell.get_port_map()["CK"].set_port_name("CK");
        cell.get_port_map()["CK"].set_is_input(true);
        cell.get_port_map()["CK"].set_is_clock(true);
        cell.get_port_map()["D"].set_port_name("D");
        cell.get_port_map()["D"].set_is_input(true);
        cell.get_port_map()["Q"].set_port_name("Q");
        cell.get_port_map()["Q"].set_is_output(true);
        cell.get_cell_arc_list().push_back(make_arc("CK", "Q", 0.2, true, trigger, false));
        return cell.get_cell_arc_list().front();
      };
      const auto launch_ctq = register_ff_cell(ff_cell_name, ff_rise ? TransType::kRise : TransType::kFall);
      const auto end_ctq = ff_rise ? launch_ctq : register_ff_cell("DFFP", TransType::kRise);

      auto& comb_cell = latch_db.liberty().get_cell_map()["COMB"];
      comb_cell.set_cell_name("COMB");
      comb_cell.get_port_map()["A"].set_port_name("A");
      comb_cell.get_port_map()["A"].set_is_input(true);
      comb_cell.get_port_map()["Y"].set_port_name("Y");
      comb_cell.get_port_map()["Y"].set_is_output(true);
      comb_cell.get_cell_arc_list().push_back(make_arc("A", "Y", comb_delay, false, TransType::kNone, false));

      const std::string latch_cell_name = latch_open_rise ? "LATP" : "LATN";
      auto& latch_cell = latch_db.liberty().get_cell_map()[latch_cell_name];
      latch_cell.set_cell_name(latch_cell_name);
      latch_cell.set_is_sequential(true);
      latch_cell.get_port_map()["GN"].set_port_name("GN");
      latch_cell.get_port_map()["GN"].set_is_input(true);
      latch_cell.get_port_map()["GN"].set_is_clock(true);
      latch_cell.get_port_map()["D"].set_port_name("D");
      latch_cell.get_port_map()["D"].set_is_input(true);
      latch_cell.get_port_map()["Q"].set_port_name("Q");
      latch_cell.get_port_map()["Q"].set_is_output(true);
      latch_cell.get_cell_arc_list().push_back(make_arc("GN", "Q", timing.clock_delay, true, latch_open_rise ? TransType::kRise : TransType::kFall, false));
      latch_cell.get_cell_arc_list().push_back(make_arc("D", "Q", timing.data_delay, false, TransType::kNone, true));
      if (timing.fall_clock_delay) {
        latch_cell.get_cell_arc_list()[0].get_timing_arc_list().front().get_delay_table_map()[TransType::kFall].set_value_list({*timing.fall_clock_delay});
      }
      if (timing.fall_data_delay) {
        latch_cell.get_cell_arc_list()[1].get_timing_arc_list().front().get_delay_table_map()[TransType::kFall].set_value_list({*timing.fall_data_delay});
      }

      const std::string gate_cell_name = gate_high ? "ANDCG" : "ORCG";
      auto& gate_cell = latch_db.liberty().get_cell_map()[gate_cell_name];
      gate_cell.set_cell_name(gate_cell_name);
      gate_cell.get_port_map()["C"].set_port_name("C");
      gate_cell.get_port_map()["C"].set_is_input(true);
      gate_cell.get_port_map()["E"].set_port_name("E");
      gate_cell.get_port_map()["E"].set_is_input(true);
      gate_cell.get_port_map()["Y"].set_port_name("Y");
      gate_cell.get_port_map()["Y"].set_is_output(true);
      LogicExpressionTerm c_term;
      c_term.set_operation_type(LogicOperationType::kPort);
      c_term.set_port_name("C");
      LogicExpressionTerm e_term;
      e_term.set_operation_type(LogicOperationType::kPort);
      e_term.set_port_name("E");
      LogicExpressionTerm op_term;
      op_term.set_operation_type(gate_high ? LogicOperationType::kAnd : LogicOperationType::kOr);
      LogicExpression gate_expr;
      gate_expr.set_term_list({c_term, e_term, op_term});
      gate_cell.get_port_map()["Y"].set_function_expression(gate_expr);
      gate_cell.get_cell_arc_list().push_back(make_arc("C", "Y", 0.1, false, TransType::kNone, false));
      gate_cell.get_cell_arc_list().push_back(make_arc("E", "Y", 0.1, false, TransType::kNone, false));

      auto& ff_launch = latch_db.network().instances()["ff_launch"];
      ff_launch.set_instance_name("ff_launch");
      ff_launch.set_cell_name(ff_cell_name);
      ff_launch.set_is_sequential(true);
      ff_launch.set_clock_pin_name("ff_launch:CK");
      ff_launch.set_data_pin_name("ff_launch:D");
      ff_launch.set_output_pin_name("ff_launch:Q");
      ff_launch.set_clock_to_q_arc(launch_ctq);

      auto& comb = latch_db.network().instances()["comb"];
      comb.set_instance_name("comb");
      comb.set_cell_name("COMB");

      auto& latch = latch_db.network().instances()["latch"];
      latch.set_instance_name("latch");
      latch.set_cell_name(latch_cell_name);
      latch.set_is_sequential(true);
      latch.set_clock_pin_name("latch:GN");
      latch.set_data_pin_name("latch:D");
      latch.set_output_pin_name("latch:Q");
      latch.set_clock_to_q_arc(latch_cell.get_cell_arc_list().front());

      auto& gate = latch_db.network().instances()["gate"];
      gate.set_instance_name("gate");
      gate.set_cell_name(gate_cell_name);

      auto& ff_end = latch_db.network().instances()["ff_end"];
      ff_end.set_instance_name("ff_end");
      ff_end.set_cell_name("DFFP");
      ff_end.set_is_sequential(true);
      ff_end.set_clock_pin_name("ff_end:CK");
      ff_end.set_data_pin_name("ff_end:D");
      ff_end.set_output_pin_name("ff_end:Q");
      ff_end.set_clock_to_q_arc(end_ctq);

      if (timing.rise_latency != 0.0 || timing.fall_latency != 0.0 || timing.late_latency != 0.0) {
        for (auto mode : {AnalysisType::kMin, AnalysisType::kMax}) {
          auto latency = latch_db.sdc().clockPinConstraints()["latch:GN"]["clk"].network_latency[mode];
          const double late = mode == AnalysisType::kMax ? timing.late_latency : 0.0;
          latency[TransType::kRise] = timing.rise_latency + late;
          latency[TransType::kFall] = timing.fall_latency + late;
        }
      }
      Config config;
      DelayCalculator delay(latch_db, config);
      TimingAnalyzer(latch_db, delay).analyze();
      require(latch_db.graph().clockGatingChecks().contains("gate:E"), "latch clock-gating test did not infer gate check");
      return latch_db;
    };

    auto worst_gate_slack = [&](const Database& latch_db, AnalysisType analysis, TimingCheckType check_type) {
      std::optional<double> worst;
      for (const auto& group : latch_db.pathGroups()) {
        const auto ep = group.endpointPaths().find("gate:E");
        if (ep == group.endpointPaths().end()) {
          continue;
        }
        for (const auto& path : ep->second) {
          if (path.get_analysis_type() == analysis && path.get_check_type() == check_type) {
            if (!worst || path.get_slack() < *worst) {
              worst = path.get_slack();
            }
          }
        }
      }
      return worst;
    };

    auto max_gate_arrival = [&](const Database& latch_db, TransType output = TransType::kNone) {
      std::optional<double> max_arrival;
      const auto& reg_map = latch_db.graph().points().at("gate:E").get_path_state_map().at(AnalysisType::kMax).at(PathSourceType::kRegister);
      for (const auto& [edge, states] : reg_map) {
        if (output != TransType::kNone && output != edge) {
          continue;
        }
        for (const auto& [tag, state] : states) {
          (void) tag;
          if (!max_arrival || state.get_arrival() > *max_arrival) {
            max_arrival = state.get_arrival();
          }
        }
      }
      return max_arrival;
    };

    // 1. Glitch-free rising-FF -> LATN (opens on fall @ 5.0) -> AND clock gate.
    {
      const auto latch_db = analyze_latch_gating(true, false, 0.1);
      const auto hold_slack = worst_gate_slack(latch_db, AnalysisType::kMin, TimingCheckType::kClockGatingHold);
      const auto setup_slack = worst_gate_slack(latch_db, AnalysisType::kMax, TimingCheckType::kClockGatingSetup);
      require(hold_slack && *hold_slack >= 0.0, "closed LATN leaked early rising-FF launch to clock_gating_hold");
      require(setup_slack && *setup_slack >= 0.0, "LATN clock_gating_setup did not publish passing path");
    }

    // 1b. Input port on a virtual clock -> LATN -> AND clock gate. The input
    // changes at 3.0 while the clock is high and the LATN is closed, so Q
    // cannot change before the latch opens on the fall @ 5.0.
    {
      LatchTiming timing;
      timing.virtual_input_delay = 3.0;
      const auto latch_db = analyze_latch_gating(true, false, 0.1, true, timing);
      const auto hold_slack = worst_gate_slack(latch_db, AnalysisType::kMin, TimingCheckType::kClockGatingHold);
      require(hold_slack && *hold_slack >= 0.0, "closed LATN leaked a virtual-clock input to clock_gating_hold");
    }

    // 1c. The same input at 6.0 arrives while the LATN is open and passes through.
    {
      LatchTiming timing;
      timing.virtual_input_delay = 6.0;
      const auto latch_db = analyze_latch_gating(true, false, 0.1, true, timing);
      std::optional<double> arrival;
      const auto& sources = latch_db.graph().points().at("gate:E").get_path_state_map().at(AnalysisType::kMax);
      if (const auto input = sources.find(PathSourceType::kInput); input != sources.end()) {
        for (const auto& [edge, states] : input->second) {
          (void) edge;
          for (const auto& [tag, state] : states) {
            (void) tag;
            arrival = std::max(arrival.value_or(state.get_arrival()), state.get_arrival());
          }
        }
      }
      require(arrival && *arrival > 6.1, "open LATN did not pass a virtual-clock input through");
    }

    // 2. Mis-phased rising-FF -> LATP (opens on rise @ 0.0) -> AND clock gate.
    {
      const auto latch_db = analyze_latch_gating(true, true, 0.1);
      const auto hold_slack = worst_gate_slack(latch_db, AnalysisType::kMin, TimingCheckType::kClockGatingHold);
      require(hold_slack && *hold_slack < -4.0, "transparent LATP hid real clock_gating_hold violation");
    }

    // 3. Time borrowing through LATN (t_D = 5.7 > open @ 5.0).
    {
      const auto latch_db = analyze_latch_gating(true, false, 5.5);
      const auto hold_slack = worst_gate_slack(latch_db, AnalysisType::kMin, TimingCheckType::kClockGatingHold);
      const auto arrival = max_gate_arrival(latch_db);
      require(hold_slack && *hold_slack >= 0.0, "time-borrowing LATN path regressed clock_gating_hold");
      require(arrival && *arrival > 5.8, "time-borrowing LATN path was clamped to opening edge");
    }

    // 4. Phase wrap-around: falling-FF (@ 5.0, t_D = 5.2) -> LATP (opens on rise @ 0.0 -> wraps to 10.0) -> OR clock gate.
    {
      const auto latch_db = analyze_latch_gating(false, true, 0.0, false);
      const auto hold_slack = worst_gate_slack(latch_db, AnalysisType::kMin, TimingCheckType::kClockGatingHold);
      require(hold_slack && *hold_slack >= 0.0, "closed LATP leaked falling-FF launch after phase wrap");
      for (const auto& [analysis, sources] : latch_db.graph().points().at("latch:Q").get_path_state_map()) {
        (void) analysis;
        for (const auto& [source, edges] : sources) {
          (void) source;
          for (const auto& [edge, states] : edges) {
            (void) edge;
            for (const auto& [tag, state] : states) {
              (void) tag;
              require(state.get_start_point() != "ff_launch:CK" && state.get_start_point() != "ff_launch:Q",
                      "closed LATP propagated ff_launch state past wrapped opening edge");
            }
          }
        }
      }
    }

    // A delayed closing edge leaves the preceding transparency window open.
    for (bool negative : {true, false}) {
      const auto latch_db = analyze_latch_gating(negative, !negative, negative ? 0.1 : 0.0, negative, {.rise_latency = 1.0, .fall_latency = 1.0});
      const auto hold = worst_gate_slack(latch_db, AnalysisType::kMin, TimingCheckType::kClockGatingHold);
      require(hold.has_value(), "skewed latch lost its gate hold check");
      near(*hold, negative ? -4.5 : -4.6, "delayed closing edge hid transparent latch propagation");
    }

    // Unequal edge latencies and a late-only closing edge must also preserve hold paths.
    for (const LatchTiming& timing : {LatchTiming{.rise_latency = 1.0}, LatchTiming{.late_latency = 1.0}}) {
      const auto latch_db = analyze_latch_gating(true, false, 0.1, true, timing);
      const auto hold = worst_gate_slack(latch_db, AnalysisType::kMin, TimingCheckType::kClockGatingHold);
      require(hold.has_value(), "latch with unequal edge latencies lost its gate hold check");
      near(*hold, -4.5, "hold propagation ignored the late closing edge");
    }

    // A slower D-to-Q arc can determine Q even when D precedes opening.
    for (bool negative : {true, false}) {
      const auto latch_db = analyze_latch_gating(negative, !negative, 4.6, negative, {.data_delay = 0.6});
      const auto arrival = max_gate_arrival(latch_db);
      require(arrival.has_value(), "negative borrowing lost the gate arrival");
      near(*arrival, negative ? 5.4 : 10.4, "negative borrowing lost the late data candidate");
    }

    // Conversely, an early D candidate covered by the clock launch stays suppressed.
    {
      const auto latch_db = analyze_latch_gating(true, false, 4.6, true, {.clock_delay = 0.6});
      const auto arrival = max_gate_arrival(latch_db);
      require(arrival.has_value(), "clock-controlled latch lost the gate arrival");
      near(*arrival, 5.6, "clock-controlled latch did not retain its clock-to-Q delay");
      const auto hold = worst_gate_slack(latch_db, AnalysisType::kMin, TimingCheckType::kClockGatingHold);
      require(hold && *hold >= 0.0, "early data bypassed the clock-controlled latch");
    }

    // The preceding window is specific to each pulse, including the period boundary.
    {
      const auto latch_db = analyze_latch_gating(true, false, 0.1, true, {.rise_latency = 0.5, .fall_latency = 0.5, .waveform = {0.0, 2.0, 5.0, 7.0}});
      const auto hold = worst_gate_slack(latch_db, AnalysisType::kMin, TimingCheckType::kClockGatingHold);
      require(hold.has_value(), "multi-pulse latch lost its gate hold check");
      near(*hold, -1.5, "multi-pulse latch selected the wrong transparency window");
    }

    // The local opening transition may originate from the opposite source edge.
    for (double latency : {0.0, 1.0}) {
      const auto latch_db = analyze_latch_gating(true, true, 0.1, true, {.rise_latency = latency, .fall_latency = latency, .inverted_clock = true});
      const auto hold = worst_gate_slack(latch_db, AnalysisType::kMin, TimingCheckType::kClockGatingHold);
      require(hold.has_value(), "inverted latch clock lost its gate hold check");
      near(*hold, latency == 0.0 ? 0.2 : -4.5, "inverted latch clock selected the wrong source edges");
    }

    // Only the output transition whose D-to-Q candidate is later should borrow.
    for (bool fall_late : {false, true}) {
      const auto latch_db = analyze_latch_gating(true, false, 4.6, true, {.data_delay = fall_late ? 0.2 : 0.6, .fall_data_delay = fall_late ? 0.6 : 0.2});
      const auto rise = max_gate_arrival(latch_db, TransType::kRise);
      const auto fall = max_gate_arrival(latch_db, TransType::kFall);
      require(rise && fall, "latch lost one output transition");
      near(*rise, fall_late ? 5.2 : 5.4, "rise borrowing used the wrong data delay");
      near(*fall, fall_late ? 5.4 : 5.2, "fall borrowing used the wrong data delay");
    }
    {
      const auto latch_db = analyze_latch_gating(true, false, 4.6, true, {.data_delay = 0.6, .fall_clock_delay = 0.6});
      const auto rise = max_gate_arrival(latch_db, TransType::kRise);
      const auto fall = max_gate_arrival(latch_db, TransType::kFall);
      require(rise && fall, "asymmetric clock-to-Q lost one output transition");
      near(*rise, 5.4, "rise borrowing used the wrong clock-to-Q delay");
      near(*fall, 5.6, "fall clock launch used the wrong clock-to-Q delay");
    }

    // At closing the latch ceases to be transparent; at opening it becomes transparent.
    for (double closing : {0.3 - 1e-6, 0.3, 0.3 + 1e-6}) {
      const auto latch_db = analyze_latch_gating(true, false, 0.1, true, {.rise_latency = closing});
      const auto hold = worst_gate_slack(latch_db, AnalysisType::kMin, TimingCheckType::kClockGatingHold);
      require(hold.has_value(), "closing boundary lost the gate hold check");
      near(*hold, closing > 0.3 ? -4.5 : 0.2, "latch closing boundary changed transparency");
    }
    {
      const auto latch_db = analyze_latch_gating(true, false, 4.8);
      const auto arrival = max_gate_arrival(latch_db);
      require(arrival.has_value(), "opening boundary lost the gate arrival");
      near(*arrival, 5.2, "latch opening boundary changed the data arrival");
    }

    // Exercise the resolver against evaluated graph delays and unavailable replacement paths.
    {
      auto latch_db = analyze_latch_gating(true, false, 4.6, true, {.data_delay = 0.6});
      TimingStateQuery query(latch_db);
      auto find_arc = [&](const std::string& source) -> Arc& {
        for (auto& arc : latch_db.graph().arcs()) {
          if (arc.get_source_pin(latch_db.strings()) == source && arc.get_sink_pin(latch_db.strings()) == "latch:Q") {
            return arc;
          }
        }
        throw std::runtime_error("latch test arc is missing");
      };
      auto& dq = find_arc("latch:D");
      auto& cq = find_arc("latch:GN");
      const auto& source = latch_db.graph()
                               .points()
                               .at("latch:D")
                               .get_path_state_map()
                               .at(AnalysisType::kMax)
                               .at(PathSourceType::kRegister)
                               .at(TransType::kRise)
                               .begin()
                               ->second;
      auto resolve = [&](AnalysisType mode) { return query.resolveDataArcLaunchArrival(dq, source, mode, TransType::kRise, 0.6); };
      const auto borrowed = resolve(AnalysisType::kMax);
      require(borrowed.has_value(), "evaluated data candidate was discarded");
      near(*borrowed, 4.8, "negative borrowing retimed the original data launch");
      cq.get_graph_delay_map()[AnalysisType::kMin][TransType::kFall][TransType::kRise] = 0.8;
      require(!resolve(AnalysisType::kMin), "min analysis used the max clock-to-Q delay");
      cq.set_is_disable_arc(true);
      const auto disabled = resolve(AnalysisType::kMax);
      require(disabled.has_value(), "disabled clock-to-Q incorrectly replaced the data path");
      near(*disabled, 5.0, "uncovered data was not clamped to latch opening");
      cq.set_is_disable_arc(false);
      // An inout clock pin can retain a driver seed while its receiver blocks the opening edge.
      latch_db.network().pins().at("latch:GN").set_direction(PinDirection::kInout);
      latch_db.graph().simValues().setValue("latch:GN", TimingCaseValue::kNone, true);
      latch_db.graph().simValues().setValue("latch:GN", TimingCaseValue::kRise);
      const auto blocked = query.resolveDataArcLaunchArrival(dq, source, AnalysisType::kMax, TransType::kRise, 0.2);
      require(blocked.has_value(), "blocked clock receiver incorrectly replaced the data path");
      near(*blocked, 5.0, "blocked clock receiver did not retain the opening clamp");
      latch_db.graph().simValues().setValue("latch:GN", TimingCaseValue::kNone);
      latch_db.graph().points().at("latch:GN").get_path_state_map().clear();
      const auto unseeded = resolve(AnalysisType::kMax);
      require(unseeded.has_value(), "unseeded clock metadata incorrectly replaced the data path");
      near(*unseeded, 5.0, "unseeded latch did not retain its opening clamp");
    }
  }
}
