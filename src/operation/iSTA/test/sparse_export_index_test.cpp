// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <stdexcept>
#include <string>
#include <vector>

#include "DataManager.hpp"
#include "Logger.hpp"
#include "SparseTimingSnapshot.hpp"
#include "TimingDataExporter.hpp"

using namespace ista;

static void require(bool condition, const std::string& message)
{
  if (!condition)
    throw std::runtime_error(message);
}

int main()
{
  Logger::initInst();
  DataManager::initInst();
  auto& database = STADM.getDatabase();
  auto& instance = database.network().instances()["ff"];
  instance.set_instance_name("ff");
  instance.set_cell_name("FF");
  instance.set_is_sequential(true);
  instance.set_clock_pin_name("ff:CK");
  instance.set_data_pin_name("ff:D");
  auto& cell = database.liberty().get_cell_map()["FF"];
  cell.set_cell_name("FF");
  for (const auto* name : {"CK", "D"}) {
    cell.get_port_map()[name].set_is_input(true);
    auto& pin = database.network().pins()[std::string("ff:") + name];
    pin.set_instance_name(STADM.getDatabase().strings(), "ff");
    pin.set_is_port(false);
    pin.set_pin_name(STADM.getDatabase().strings(), name);
    pin.set_full_name(STADM.getDatabase().strings(), std::string("ff:") + name);
    pin.set_direction(PinDirection::kInput);
  }
  auto& input = database.network().pins()["in"];
  input.set_full_name(database.strings(), "in");
  input.set_pin_name(database.strings(), "in");
  input.set_is_port(true);
  input.set_direction(PinDirection::kInput);
  for (const auto* name : {"launch", "capture"}) {
    auto& clock = database.sdc().get_clock_map()[name];
    clock.set_clock_name(name);
    clock.set_period(10);
    clock.set_fall_edge(5);
  }
  auto& capture = database.graph().points()["ff:CK"];
  capture.set_is_clock_point(true);
  capture.setDefaultClock(database.strings(), "capture");
  capture.setLaunchClock(database.strings(), "capture");
  capture.get_clock_state("capture").waveforms[TransType::kRise].arrival_map[AnalysisType::kMin][TransType::kRise] = 0;
  for (auto edge : {TransType::kRise, TransType::kFall}) {
    auto& path = capture.get_path_state_map()[AnalysisType::kMax][PathSourceType::kRegister][edge]["clock"];
    path.set_path_state_tag(database.strings(), "clock");
    path.set_start_point(database.strings(), "ff:CK");
    path.set_clock_name(database.strings(), "capture");
    path.set_trans_type(edge);
    path.set_arrival(0);
  }

  TimingCheckArc check;
  check.set_clock_port("CK");
  check.set_data_port("D");
  check.set_clock_trans_type(TransType::kRise);
  check.set_check_type(TimingCheckType::kSetup);
  TimingArc variant;
  variant.set_arc_idx(7);
  for (auto edge : {TransType::kRise, TransType::kFall})
    variant.get_check_table_map()[edge].set_value_list({0.1});
  check.get_timing_arc_list().push_back(variant);
  cell.get_check_arc_list().push_back(check);
  check.set_clock_port("ff:CK");
  check.set_data_port("ff:D");
  instance.get_check_arc_list().push_back(check);
  database.graph().endpoints().push_back("ff:D");
  for (auto edge : {TransType::kRise, TransType::kFall}) {
    for (const auto* tag : {"first", "second"}) {
      auto& path = database.graph().points()["ff:D"].get_path_state_map()[AnalysisType::kMax][PathSourceType::kInput][edge][tag];
      path.set_path_state_tag(database.strings(), tag);
      path.set_start_point(database.strings(), "in");
      path.set_clock_name(database.strings(), "launch");
      path.set_trans_type(edge);
      path.set_arrival(3);
    }
  }
  const auto original = TimingDataExporter::exportData(database, STADM.getConfig());
  require(original.timing_check_arcs.size() == 1, "fixture lost the selected check LUT");
  for (bool prefix_duplicate : {false, true}) {
    auto snapshot = original;
    const auto exact = snapshot.timing_check_arcs.front();
    snapshot.timing_check_arcs.clear();
    // A row differing in any one key field must never shadow the exact row.
    for (int field = 0; field < 4; ++field) {
      auto decoy = exact;
      if (field == 0)
        decoy.sink_pin = "other:D";
      else if (field == 1)
        decoy.source_pin = "other:CK";
      else if (field == 2)
        ++decoy.check_type;
      else
        ++decoy.library_arc_id;
      snapshot.timing_check_arcs.push_back(decoy);
    }
    if (prefix_duplicate)
      snapshot.timing_check_arcs.insert(snapshot.timing_check_arcs.begin(), exact);
    const int32_t expected = prefix_duplicate ? 0 : 4;
    snapshot.timing_check_arcs.push_back(exact);
    snapshot.timing_check_arcs.push_back(exact);
    SparseTimingExportAdapter::compileModel(snapshot);
    require(snapshot.sparse.unsupported.empty(), snapshot.sparse.unsupported.empty() ? "" : snapshot.sparse.unsupported.front());
    std::vector<int32_t> selected;
    for (const auto& row : snapshot.sparse.checks)
      selected.push_back(row.endpoint_arc);
    require(selected == std::vector<int32_t>(4, expected), "check lookup lost exact identity or first-duplicate semantics");
  }
  auto missing = original;
  missing.timing_check_arcs.clear();
  SparseTimingExportAdapter::compileModel(missing);
  require(std::find(missing.sparse.unsupported.begin(), missing.sparse.unsupported.end(), "missing max check LUT at ff:D") != missing.sparse.unsupported.end(),
          "a missing Liberty setup LUT must still be reported");

  auto& out = database.network().pins()["out"];
  out.set_full_name(database.strings(), "out");
  out.set_pin_name(database.strings(), "out");
  out.set_is_port(true);
  out.set_direction(PinDirection::kOutput);
  database.graph().endpoints().push_back("out");
  auto& path = database.graph().points()["out"].get_path_state_map()[AnalysisType::kMax][PathSourceType::kInput][TransType::kRise]["data"];
  path.set_path_state_tag(database.strings(), "data");
  path.set_start_point(database.strings(), "in");
  path.set_clock_name(database.strings(), "launch");
  path.set_launch_clock_trans_type(TransType::kRise);
  path.set_trans_type(TransType::kRise);
  path.set_arrival(3);
  database.sdc().get_clock_map().at("capture").set_is_propagated(true);
  capture.get_clock_state("capture").waveforms[TransType::kRise].arrival_map[AnalysisType::kMin][TransType::kRise] = 1.25;
  TimingIoDelay delay;
  delay.set_clock_name("capture");
  delay.set_clock_trans_type(TransType::kRise);
  delay.set_reference_pin("ff:CK");
  delay.set_analysis_type(AnalysisType::kMax);
  delay.set_trans_type(TransType::kRise);
  for (double value : {2.0, 0.0}) {
    delay.set_delay(value);
    database.sdc().get_port_constraint_map()["out"].set_output_delays({delay}, false);
    for (auto compile : {SparseTimingExportAdapter::compile, SparseTimingExportAdapter::compileModel}) {
      auto snapshot = TimingDataExporter::exportData(database, STADM.getConfig());
      compile(snapshot);
      require(snapshot.sparse.unsupported.empty(), snapshot.sparse.unsupported.empty() ? "" : snapshot.sparse.unsupported.front());
      const auto& view = snapshot.sparse;
      const auto row = std::find_if(view.checks.begin(), view.checks.end(), [&](const auto& entry) { return view.states.at(entry.state).pin == "out"; });
      require(row != view.checks.end() && row->valid && row->endpoint_arc == -1 && row->check_coefficient == 0, "expected output delay without a Liberty LUT");
      const double expected_ps = (10 + 1.25 - value) * snapshot.time_unit_ps;
      require(row->reference_required_ps == expected_ps && row->intercept_ps == expected_ps, "lost reference pin arrival or output delay");
    }
  }
  DataManager::destroyInst();
  Logger::destroyInst();
}
