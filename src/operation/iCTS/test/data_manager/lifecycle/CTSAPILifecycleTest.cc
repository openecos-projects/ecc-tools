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
 * @file CTSAPILifecycleTest.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-08-10
 * @brief Public CTS destruction lifecycle and session-ownership tests.
 */

#include <stdint.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "CTSAPI.hh"
#include "CTSStatus.hh"
#include "ClockDAG.hh"
#include "ClockLayout.hh"
#include "Config.hh"
#include "ConstraintBudgets.hh"
#include "FastSTA.hh"
#include "IdbDesign.h"
#include "IdbEnum.h"
#include "IdbGeometry.h"
#include "IdbInstance.h"
#include "IdbLayer.h"
#include "IdbLayout.h"
#include "IdbNet.h"
#include "IdbPins.h"
#include "IdbRow.h"
#include "Logger.hh"
#include "QOR.hh"
#include "ReplayCapture.h"
#include "data_manager/DataManager.hh"
#include "data_manager/adapter/fast_sta/state/FastSTAClockState.hh"
#include "data_manager/io/Wrapper.hh"
#include "design/CellPlacement.hh"
#include "design/Clock.hh"
#include "design/Design.hh"
#include "design/Inst.hh"
#include "design/InstEditAuthority.hh"
#include "design/Net.hh"
#include "design/Pin.hh"
#include "dm_config.h"
#include "evaluation/Evaluation.hh"
#include "evaluation/metrics/ClockQORMetricCollector.hh"
#include "gtest/gtest.h"
#include "idm.h"
#include "instantiation/Instantiation.hh"
#include "module/synthesis/Synthesis.hh"
#include "module/synthesis/realization/ClockNetlistOps.hh"
#include "output/Output.hh"
#include "routing/Router.hh"
#include "routing/legalization/ClockCellPlacement.hh"
#include "routing/route_geometry/ClockRouteObstacles.hh"
#include "summary/StageSummary.hh"
#include "synthesis/realization/ClockLayoutProjection.hh"

namespace icts {
struct DesignClockGraphTestAccess
{
  static auto appendNullClock(Design& design) -> void { design._clocks.push_back(nullptr); }
};

struct FastSTAClockGraphTestAccess
{
  static auto sharesLiveGraph(const FastSTA& sta, FastStaContextId first, FastStaContextId second) -> bool
  {
    const auto* lhs = sta.queryContext(first);
    const auto* rhs = sta.queryContext(second);
    return lhs != nullptr && rhs != nullptr && lhs->live_pins && lhs->live_pins == rhs->live_pins && &lhs->logicGraph() == &rhs->logicGraph()
           && lhs->clock_wire_occupancy == rhs->clock_wire_occupancy;
  }

  static auto context(const FastSTA& sta, FastStaContextId id) -> const FastStaContext* { return sta.queryContext(id); }

  static auto markTimingUnavailable(FastSTA& sta, FastStaContextId id) -> bool
  {
    auto* context = sta.mutableContext(id);
    if (context == nullptr) {
      return false;
    }
    context->clock_timing_valid = false;
    return true;
  }
};

struct DataManagerTestAccess
{
  static auto commitFailureCleansPending(DataManager& dm, const Design& design, const ClockLayout& layout) -> DataManagerStatus
  {
    DataManager::TimingContextSet pending;
    const auto prep = dm.prepareTimingContexts(design, layout, pending);
    if (!prep.ok()) {
      return prep;
    }
    if (pending.clocks.size() < 2U) {
      return DataManager::failureStatus(DataManagerStatusCode::kCommitError, "missing_pending_clocks");
    }
    (void) dm.getFastSTA().discardContextTransaction(pending.clocks.begin()->second);
    return dm.commitPreparedTimingContexts(pending);
  }
};
}  // namespace icts

namespace icts_test {
namespace {

struct FixtureClockElectricalStatus
{
  bool valid = false;
  bool legal = false;
  std::size_t unconstrained_caps = 0U;
  std::size_t unconstrained_slews = 0U;
  std::size_t unconstrained_fanouts = 0U;
  std::size_t cap_violations = 0U;
  std::size_t slew_violations = 0U;
  std::size_t fanout_violations = 0U;
  std::size_t external_pad_cap_violations = 0U;
  std::size_t external_pad_fanout_violations = 0U;
  std::string failure_reason;
};

// Absolute-electrical oracle the retained lifecycle fixtures assert against.
auto CheckFixtureClockElectrical(const icts::FastSTA& fast_sta, icts::FastStaContextId context_id) -> FixtureClockElectricalStatus
{
  const auto graph = fast_sta.collectClockGraph(context_id);
  const auto scope = fast_sta.queryClockElectricalScope(context_id);
  if (!graph.has_value() || !graph->timing_available || !scope.has_value() || scope->net_ids.empty() || scope->node_ids.empty()) {
    return {.failure_reason = "absolute_clock_scope_unavailable"};
  }
  FixtureClockElectricalStatus result{.valid = true, .legal = true, .failure_reason = {}};
  std::size_t cap_violations = 0U, fanout_violations = 0U, slew_violations = 0U;
  std::ostringstream details;
  details.precision(std::numeric_limits<double>::max_digits10);
  for (const auto id : scope->external_pad_boundary_net_ids) {
    const auto cap = fast_sta.queryCapStatus(context_id, id);
    const auto fanout = fast_sta.queryFanoutStatus(context_id, id);
    if (!cap.has_value() || !fanout.has_value() || !std::isfinite(cap->load_cap_pf) || cap->load_cap_pf < 0.0 || !std::isfinite(cap->max_cap_pf)
        || cap->max_cap_pf < 0.0 || !std::isfinite(fanout->max_fanout) || fanout->max_fanout < 0.0) {
      return {.failure_reason = "external_pad_electrical_facts_unavailable_or_invalid"};
    }
    result.external_pad_cap_violations += cap->violated ? 1U : 0U;
    result.external_pad_fanout_violations += fanout->violated ? 1U : 0U;
  }
  for (const auto id : scope->net_ids) {
    const auto cap = fast_sta.queryCapStatus(context_id, id);
    const auto fanout = fast_sta.queryFanoutStatus(context_id, id);
    if (!cap.has_value() || !fanout.has_value() || !std::isfinite(cap->load_cap_pf) || cap->load_cap_pf < 0.0 || !std::isfinite(cap->max_cap_pf)
        || cap->max_cap_pf < 0.0 || !std::isfinite(fanout->max_fanout) || fanout->max_fanout < 0.0) {
      return {.failure_reason = "absolute_clock_net_facts_unavailable_or_invalid"};
    }
    result.unconstrained_caps += cap->constraint_available ? 0U : 1U;
    result.unconstrained_fanouts += fanout->constraint_available ? 0U : 1U;
    result.cap_violations += cap->violated ? 1U : 0U;
    result.fanout_violations += fanout->violated ? 1U : 0U;
    result.legal = result.legal && !cap->violated && !fanout->violated;
    if (cap->violated && cap_violations++ == 0U) {
      details << ";cap_net=" << cap->net_name << ",load_pf=" << cap->load_cap_pf << ",limit_pf=" << cap->max_cap_pf
              << ",limit_from_master=" << cap->limit_from_master;
    }
    if (fanout->violated && fanout_violations++ == 0U) {
      details << ";fanout_net=" << fanout->net_name << ",loads=" << fanout->fanout << ",limit=" << fanout->max_fanout;
    }
  }
  for (const auto id : scope->node_ids) {
    const auto slew = fast_sta.querySlewStatus(context_id, id);
    if (!slew.has_value() || !std::isfinite(slew->slew_ns) || slew->slew_ns < 0.0 || !std::isfinite(slew->max_slew_ns) || slew->max_slew_ns < 0.0) {
      return {.failure_reason = "absolute_clock_node_facts_unavailable_or_invalid"};
    }
    result.unconstrained_slews += slew->constraint_available ? 0U : 1U;
    result.slew_violations += slew->violated ? 1U : 0U;
    result.legal = result.legal && !slew->violated;
    if (slew->violated && slew_violations++ == 0U) {
      details << ";slew_node=" << slew->node_name << ",slew_ns=" << slew->slew_ns << ",limit_ns=" << slew->max_slew_ns
              << ",limit_from_master=" << slew->limit_from_master;
    }
  }
  if (!result.legal) {
    result.failure_reason = "absolute_clock_cap_slew_or_fanout_violation:cap_count=" + std::to_string(cap_violations)
                            + ",slew_count=" + std::to_string(slew_violations) + ",fanout_count=" + std::to_string(fanout_violations) + details.str();
  }
  return result;
}

auto MakeUniqueOutputDir(const std::string& label) -> std::filesystem::path
{
  const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
  return std::filesystem::temp_directory_path() / ("icts_lifecycle_" + label + "_" + std::to_string(suffix));
}

void RemoveOutputDir(const std::filesystem::path& output_dir)
{
  std::error_code error_code;
  std::filesystem::remove_all(output_dir, error_code);
}

auto WriteTextFile(const std::filesystem::path& path, const std::string& content) -> bool
{
  std::ofstream stream(path);
  stream << content;
  return stream.good();
}

class ScopedReplayCapture
{
 public:
  explicit ScopedReplayCapture(const char* directory)
  {
    if (const auto* previous = std::getenv(kCaptureDir)) {
      _previous_dir = previous;
    }
    EXPECT_EQ(directory ? setenv(kCaptureDir, directory, 1) : unsetenv(kCaptureDir), 0);
    ecc::replay::reset();
  }

  ~ScopedReplayCapture()
  {
    EXPECT_EQ(_previous_dir ? setenv(kCaptureDir, _previous_dir->c_str(), 1) : unsetenv(kCaptureDir), 0);
    ecc::replay::reset();
  }

  ScopedReplayCapture(const ScopedReplayCapture&) = delete;
  auto operator=(const ScopedReplayCapture&) -> ScopedReplayCapture& = delete;

 private:
  static constexpr auto kCaptureDir = "ECC_REPLAY_CAPTURE_DIR";
  std::optional<std::string> _previous_dir;
};

void ExpectReplayPhases(const std::filesystem::path& directory, std::initializer_list<const char*> phases)
{
  ASSERT_TRUE(std::filesystem::is_directory(directory));
  std::map<std::size_t, nlohmann::json> frames;
  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    SCOPED_TRACE(entry.path().string());
    ASSERT_EQ(entry.path().extension(), ".json");
    ASSERT_NE(entry.path().filename(), "error.json");
    auto frame = nlohmann::json::parse(std::ifstream(entry.path()));
    const auto sequence = frame.at("sequence").get<std::size_t>();
    ASSERT_TRUE(frames.emplace(sequence, std::move(frame)).second);
  }
  ASSERT_EQ(frames.size(), phases.size());

  std::size_t sequence = 0;
  for (const auto* phase : phases) {
    SCOPED_TRACE(phase);
    ASSERT_TRUE(frames.contains(sequence));
    const auto& frame = frames.at(sequence++);
    const bool committed = std::string_view(phase) == "clock_instantiation_committed";
    EXPECT_EQ(frame.at("phase"), phase);
    EXPECT_EQ(frame.at("subflow"), "run CTS");
    EXPECT_EQ(frame.at("scope"), committed ? "full" : "patch");
    EXPECT_EQ(frame.at("state_domain"), committed ? "native_committed" : "analysis_state");
    if (std::string_view(phase) == "optimization_complete") {
      const auto& optimization = CTSDM.getOptimizationSummary();
      ASSERT_TRUE(optimization.accepted_sizing_edit_count.has_value());
      EXPECT_EQ(frame.at("metrics").at("accepted_sizing_edits"), *optimization.accepted_sizing_edit_count);
      EXPECT_EQ(frame.at("metrics").at("accepted_physical_edits"), optimization.accepted_edit_count);
    }
  }
}

class ScopedMinimalExternalIdb
{
 public:
  explicit ScopedMinimalExternalIdb(const std::string& label) : _output_dir(MakeUniqueOutputDir(label))
  {
    std::filesystem::create_directories(_output_dir);
    _config_path = _output_dir / "cts_config.json";
    const auto tech_lef_path = _output_dir / "minimal.lef";
    const auto def_path = _output_dir / "minimal.def";
    _work_dir = _output_dir / "cts_work";

    constexpr auto tech_lef = R"lef(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
MANUFACTURINGGRID 0.001 ;
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.10 ;
  WIDTH 0.05 ;
  RESISTANCE RPERSQ 0.10 ;
  CAPACITANCE CPERSQDIST 0.001 ;
END M1
END LIBRARY
)lef";
    constexpr auto design_def = R"def(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN icts_lifecycle ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 1000 1000 ) ;
COMPONENTS 0 ;
END COMPONENTS
PINS 0 ;
END PINS
NETS 0 ;
END NETS
END DESIGN
)def";

    dmInst->reset();
    _ready = WriteTextFile(_config_path, "{}") && WriteTextFile(tech_lef_path, tech_lef) && WriteTextFile(def_path, design_def)
             && dmInst->readLef(std::vector<std::string>{tech_lef_path.string()}, true) && dmInst->readDef(def_path.string());
    if (_ready) {
      dmInst->get_config().set_sdc_path("");
    }
  }

  ~ScopedMinimalExternalIdb()
  {
    (void) icts::CTSAPI::destroyCTS();
    dmInst->reset();
    RemoveOutputDir(_output_dir);
  }

  ScopedMinimalExternalIdb(const ScopedMinimalExternalIdb& rhs) = delete;
  ScopedMinimalExternalIdb(ScopedMinimalExternalIdb&& rhs) = delete;
  auto operator=(const ScopedMinimalExternalIdb& rhs) -> ScopedMinimalExternalIdb& = delete;
  auto operator=(ScopedMinimalExternalIdb&& rhs) -> ScopedMinimalExternalIdb& = delete;

  auto ready() const -> bool { return _ready; }
  auto configPath() const -> const std::filesystem::path& { return _config_path; }
  auto workDir() const -> const std::filesystem::path& { return _work_dir; }

 private:
  std::filesystem::path _output_dir;
  std::filesystem::path _config_path;
  std::filesystem::path _work_dir;
  bool _ready = false;
};

class ScopedNativeClockExternalIdb
{
 public:
  explicit ScopedNativeClockExternalIdb(const std::string& label, bool sizing_alternative = false, const std::vector<icts::Point<int>>& sink_positions = {},
                                        std::size_t cascaded_gate_count = 0U)
      : _output_dir(MakeUniqueOutputDir(label))
  {
    std::filesystem::create_directories(_output_dir);
    _config_path = _output_dir / "cts_config.json";
    const auto tech_lef_path = _output_dir / "native_tech.lef";
    const auto cell_lef_path = _output_dir / "native_cells.lef";
    const auto liberty_path = _output_dir / "native.lib";
    const auto def_path = _output_dir / "native.def";
    const auto sdc_path = _output_dir / "native.sdc";
    _work_dir = _output_dir / "cts_work";

    constexpr auto config_default_fanout = R"json({
  "root_input_slew": 0.02,
  "max_cap": 1.0,
  "max_sink_tran": 1.0,
  "max_fanout": 8,
  "routing_layer": [1],
  "buffer_type": ["BUF_X1"]
})json";
    // The partial-traced-frontier fixture keeps its 13-load traced leaf under the fanout
    // limit, so the explicit-frontier semantics are exercised without the fanout gate.
    constexpr auto config_wide_fanout = R"json({
  "root_input_slew": 0.02,
  "max_cap": 1.0,
  "max_sink_tran": 1.0,
  "max_fanout": 32,
  "routing_layer": [1],
  "buffer_type": ["BUF_X1"]
})json";
    const std::string config = label == "partial_traced_frontier" ? config_wide_fanout : config_default_fanout;
    constexpr auto tech_lef = R"lef(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
MANUFACTURINGGRID 0.001 ;
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.10 ;
  WIDTH 0.05 ;
  RESISTANCE RPERSQ 0.10 ;
  CAPACITANCE CPERSQDIST 0.001 ;
END M1
LAYER V1
  TYPE CUT ;
  RESISTANCE 12.0 ;
END V1
LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.10 ;
  WIDTH 0.05 ;
  RESISTANCE RPERSQ 0.10 ;
  CAPACITANCE CPERSQDIST 0.001 ;
END M2
VIA M1_M2 DEFAULT
  RESISTANCE 1.0 ;
  LAYER M1 ;
    RECT -0.025 -0.025 0.025 0.025 ;
  LAYER V1 ;
    RECT -0.010 -0.010 0.010 0.010 ;
  LAYER M2 ;
    RECT -0.025 -0.025 0.025 0.025 ;
END M1_M2
SITE LIFECYCLE_SITE
  CLASS CORE ;
  SIZE 0.1 BY 1 ;
  SYMMETRY X Y ;
END LIFECYCLE_SITE
END LIBRARY
)lef";
    constexpr auto cell_lef = R"lef(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
MACRO BUF_X1
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 1 BY 1 ;
  SYMMETRY X Y ;
  SITE LIFECYCLE_SITE ;
  PIN A
    DIRECTION INPUT ;
    USE SIGNAL ;
    PORT
      LAYER M1 ;
      RECT 0.05 0.45 0.15 0.55 ;
    END
  END A
  PIN Y
    DIRECTION OUTPUT ;
    USE SIGNAL ;
    PORT
      LAYER M1 ;
      RECT 0.85 0.45 0.95 0.55 ;
    END
  END Y
END BUF_X1
MACRO INV_X1
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 1 BY 1 ;
  SYMMETRY X Y ;
  SITE LIFECYCLE_SITE ;
  PIN A
    DIRECTION INPUT ;
    USE SIGNAL ;
    PORT
      LAYER M1 ;
      RECT 0.05 0.45 0.15 0.55 ;
    END
  END A
  PIN Y
    DIRECTION OUTPUT ;
    USE SIGNAL ;
    PORT
      LAYER M1 ;
      RECT 0.85 0.45 0.95 0.55 ;
    END
  END Y
END INV_X1
MACRO DFF_X1
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 1 BY 1 ;
  SYMMETRY X Y ;
  SITE LIFECYCLE_SITE ;
  PIN CLK
    DIRECTION INPUT ;
    USE CLOCK ;
    PORT
      LAYER M1 ;
      RECT 0.05 0.45 0.15 0.55 ;
    END
  END CLK
END DFF_X1
END LIBRARY
)lef";
    constexpr auto liberty = R"lib(library (native) {
  time_unit : "1ns";
  capacitive_load_unit (1, pf);
  voltage_unit : "1V";
  current_unit : "1mA";
  pulling_resistance_unit : "1kohm";
  leakage_power_unit : "1nW";
  nom_voltage : 1.0;
  lu_table_template (delay_template) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1 ("0.01, 1.0");
    index_2 ("0.01, 1.0");
  }
  power_lut_template (power_template) {
    variable_1 : input_transition_time;
    variable_2 : total_output_net_capacitance;
    index_1 ("0.01, 1.0");
    index_2 ("0.01, 1.0");
  }
  cell (BUF_X1) {
    area : 1.0;
    cell_leakage_power : 0.001;
    pin (A) {
      direction : input;
      capacitance : 0.01;
      max_transition : 1.0;
    }
    pin (Y) {
      direction : output;
      function : "A";
      max_capacitance : 1.0;
      timing () {
        related_pin : "A";
        timing_sense : positive_unate;
        timing_type : combinational;
        cell_rise (delay_template) {
          index_1 ("0.01, 1.0");
          index_2 ("0.01, 1.0");
          values ("0.01, 0.02", "0.02, 0.03");
        }
        cell_fall (delay_template) {
          index_1 ("0.01, 1.0");
          index_2 ("0.01, 1.0");
          values ("0.01, 0.02", "0.02, 0.03");
        }
        rise_transition (delay_template) {
          index_1 ("0.01, 1.0");
          index_2 ("0.01, 1.0");
          values ("0.02, 0.03", "0.03, 0.04");
        }
        fall_transition (delay_template) {
          index_1 ("0.01, 1.0");
          index_2 ("0.01, 1.0");
          values ("0.02, 0.03", "0.03, 0.04");
        }
      }
      internal_power () {
        related_pin : "A";
        rise_power (power_template) {
          index_1 ("0.01, 1.0");
          index_2 ("0.01, 1.0");
          values ("0.001, 0.002", "0.002, 0.003");
        }
        fall_power (power_template) {
          index_1 ("0.01, 1.0");
          index_2 ("0.01, 1.0");
          values ("0.001, 0.002", "0.002, 0.003");
        }
      }
    }
  }
  cell (INV_X1) {
    area : 1.0;
    pin (A) {
      direction : input;
      capacitance : 0.01;
    }
    pin (Y) {
      direction : output;
      function : "!A";
      max_capacitance : 1.0;
    }
  }
  cell (DFF_X1) {
    area : 1.0;
    pin (CLK) {
      direction : input;
      clock : true;
      capacitance : 0.01;
    }
  }
})lib";
    constexpr auto design_def = R"def(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN icts_native_clock ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 2000 2000 ) ;
COMPONENTS 3 ;
- sink DFF_X1 + PLACED ( 500 500 ) N ;
- boundary_buf BUF_X1 + PLACED ( 500 500 ) N ;
- boundary_inv INV_X1 + PLACED ( 500 500 ) N ;
END COMPONENTS
PINS 1 ;
- clk_in + NET clk_net + DIRECTION INPUT + USE CLOCK
  + LAYER M1 ( 0 0 ) ( 10 10 )
  + PLACED ( 595 995 ) N ;
END PINS
NETS 1 ;
- clk_net ( PIN clk_in ) ( sink CLK ) ( boundary_buf A ) ( boundary_inv A ) + USE CLOCK ;
END NETS
END DESIGN
)def";
    constexpr auto partial_trace_design_def = R"def(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN icts_native_partial_trace ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 2000 2000 ) ;
COMPONENTS 15 ;
- sink DFF_X1 + PLACED ( 500 500 ) N ;
- traced_sink_1 DFF_X1 + PLACED ( 500 500 ) N ;
- traced_sink_2 DFF_X1 + PLACED ( 500 500 ) N ;
- traced_sink_3 DFF_X1 + PLACED ( 500 500 ) N ;
- traced_sink_4 DFF_X1 + PLACED ( 500 500 ) N ;
- traced_sink_5 DFF_X1 + PLACED ( 500 500 ) N ;
- traced_sink_6 DFF_X1 + PLACED ( 500 500 ) N ;
- traced_sink_7 DFF_X1 + PLACED ( 500 500 ) N ;
- traced_sink_8 DFF_X1 + PLACED ( 500 500 ) N ;
- traced_sink_9 DFF_X1 + PLACED ( 500 500 ) N ;
- traced_sink_10 DFF_X1 + PLACED ( 500 500 ) N ;
- traced_sink_11 DFF_X1 + PLACED ( 500 500 ) N ;
- traced_sink_12 DFF_X1 + PLACED ( 500 500 ) N ;
- boundary_buf BUF_X1 + PLACED ( 500 500 ) N ;
- boundary_inv INV_X1 + PLACED ( 500 500 ) N ;
END COMPONENTS
PINS 1 ;
- clk_in + NET clk_net + DIRECTION INPUT + USE CLOCK
  + LAYER M1 ( 0 0 ) ( 10 10 )
  + PLACED ( 595 995 ) N ;
END PINS
NETS 2 ;
- clk_net ( PIN clk_in ) ( boundary_buf A ) ( boundary_inv A ) + USE CLOCK ;
- traced_leaf ( boundary_buf Y )
  ( sink CLK )
  ( traced_sink_1 CLK )
  ( traced_sink_2 CLK )
  ( traced_sink_3 CLK )
  ( traced_sink_4 CLK )
  ( traced_sink_5 CLK )
  ( traced_sink_6 CLK )
  ( traced_sink_7 CLK )
  ( traced_sink_8 CLK )
  ( traced_sink_9 CLK )
  ( traced_sink_10 CLK )
  ( traced_sink_11 CLK )
  ( traced_sink_12 CLK ) + USE CLOCK ;
END NETS
END DESIGN
)def";
    constexpr auto fully_traced_design_def = R"def(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN icts_native_fully_traced ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 2000 2000 ) ;
COMPONENTS 2 ;
- sink DFF_X1 + PLACED ( 500 500 ) N ;
- boundary_buf BUF_X1 + PLACED ( 500 500 ) N ;
END COMPONENTS
PINS 1 ;
- clk_in + NET clk_net + DIRECTION INPUT + USE CLOCK
  + LAYER M1 ( 0 0 ) ( 10 10 )
  + PLACED ( 595 995 ) N ;
END PINS
NETS 2 ;
- clk_net ( PIN clk_in ) ( boundary_buf A ) + USE CLOCK ;
- fully_covered_leaf ( boundary_buf Y ) ( sink CLK ) + USE CLOCK ;
END NETS
END DESIGN
)def";
    constexpr auto load_counterexample_design_def = R"def(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN icts_native_load_counterexample ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 2000 2000 ) ;
COMPONENTS 4 ;
- sink DFF_X1 + PLACED ( 500 500 ) N ;
- auxiliary_sink DFF_X1 + PLACED ( 500 500 ) N ;
- boundary_buf BUF_X1 + PLACED ( 500 500 ) N ;
- boundary_inv INV_X1 + PLACED ( 500 500 ) N ;
END COMPONENTS
PINS 1 ;
- clk_in + NET clk_net + DIRECTION INPUT + USE CLOCK
  + LAYER M1 ( 0 0 ) ( 10 10 ) + PLACED ( 595 995 ) N ;
END PINS
NETS 1 ;
- clk_net ( PIN clk_in ) ( sink CLK ) ( auxiliary_sink CLK ) ( boundary_buf A ) ( boundary_inv A ) + USE CLOCK ;
END NETS
END DESIGN
)def";
    constexpr auto multi_clock_design_def = R"def(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN icts_native_two_clocks ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 2000 2000 ) ;
COMPONENTS 4 ;
- sink DFF_X1 + PLACED ( 500 500 ) N ;
- auxiliary_sink DFF_X1 + PLACED ( 500 500 ) N ;
- boundary_buf BUF_X1 + PLACED ( 500 500 ) N ;
- boundary_inv INV_X1 + PLACED ( 500 500 ) N ;
END COMPONENTS
PINS 2 ;
- clk_in + NET clk_net + DIRECTION INPUT + USE CLOCK
  + LAYER M1 ( 0 0 ) ( 10 10 ) + PLACED ( 595 995 ) N ;
- aux_in + NET aux_net + DIRECTION INPUT + USE CLOCK
  + LAYER M1 ( 0 0 ) ( 10 10 ) + PLACED ( 595 995 ) N ;
END PINS
NETS 2 ;
- clk_net ( PIN clk_in ) ( sink CLK ) ( boundary_buf A ) + USE CLOCK ;
- aux_net ( PIN aux_in ) ( auxiliary_sink CLK ) ( boundary_inv A ) + USE CLOCK ;
END NETS
END DESIGN
)def";
    constexpr auto multi_clock_sdc
        = "create_clock -name native_clk -period 10 [get_nets clk_net]\n"
          "create_clock -name aux_clk -period 20 [get_nets aux_net]\n";
    const bool shared_mux_fixture = label == "two_clock_fixed_mux";
    const bool logic_paths_fixture = label == "two_clock_logic_paths";
    const bool divided_clock_fixture = label.starts_with("divided_clock");
    const bool multi_clock_fixture = label == "two_clock_structural" || label == "two_clock_declaration_only" || shared_mux_fixture || logic_paths_fixture;
    const bool load_counterexample_fixture = label == "physical_stage_counterexamples";
    const bool configured_fanout_fixture = label == "configured_fanout";
    std::string configured_fanout_def;
    if (configured_fanout_fixture) {
      std::ostringstream text;
      text << "VERSION 5.8 ;\nDIVIDERCHAR \"/\" ;\nBUSBITCHARS \"[]\" ;\nDESIGN icts_configured_fanout ;\n"
              "UNITS DISTANCE MICRONS 1000 ;\nDIEAREA ( 0 0 ) ( 2000 2000 ) ;\nCOMPONENTS 8 ;\n";
      for (unsigned i = 0U; i < 8U; ++i)
        text << "- " << (i == 0U ? "sink" : "fanout_sink_" + std::to_string(i)) << " DFF_X1 + PLACED ( " << (i < 4U ? 200 : 800) << " 500 ) N ;\n";
      text << "END COMPONENTS\nPINS 1 ;\n- clk_in + NET clk_net + DIRECTION INPUT + USE CLOCK\n"
              "  + LAYER M1 ( 0 0 ) ( 10 10 ) + PLACED ( 595 995 ) N ;\nEND PINS\nNETS 1 ;\n- clk_net ( PIN clk_in )";
      for (unsigned i = 0U; i < 8U; ++i)
        text << " ( " << (i == 0U ? "sink" : "fanout_sink_" + std::to_string(i)) << " CLK )";
      text << " + USE CLOCK ;\nEND NETS\nEND DESIGN\n";
      configured_fanout_def = text.str();
    }
    constexpr auto split_net_design_def = R"def(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN icts_native_split_frontier ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 2000 2000 ) ;
COMPONENTS 7 ;
- split_buf_b BUF_X1 + FIXED ( 3000 1000 ) N ;
- sink_b0 DFF_X1 + PLACED ( 3200 1000 ) N ;
- sink_b1 DFF_X1 + PLACED ( 3400 1000 ) N ;
- sink_b2 DFF_X1 + PLACED ( 3600 1000 ) N ;
- sink_a0 DFF_X1 + PLACED ( 1200 1000 ) N ;
- sink_a1 DFF_X1 + PLACED ( 1400 1000 ) N ;
- sink_a2 DFF_X1 + PLACED ( 1600 1000 ) N ;
END COMPONENTS
PINS 1 ;
- clk_in + NET clk_net + DIRECTION INPUT + USE CLOCK
  + LAYER M1 ( 0 0 ) ( 10 10 )
  + PLACED ( 595 995 ) N ;
END PINS
NETS 2 ;
- clk_net ( PIN clk_in ) ( split_buf_b A ) ( sink_a0 CLK ) ( sink_a1 CLK ) ( sink_a2 CLK ) + USE CLOCK ;
- branch_b ( split_buf_b Y ) ( sink_b0 CLK ) ( sink_b1 CLK ) ( sink_b2 CLK ) + USE CLOCK ;
END NETS
END DESIGN
)def";
    constexpr auto split_net_symmetric_def = R"def(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN icts_native_split_symmetric ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 2000 2000 ) ;
COMPONENTS 8 ;
- split_buf_b BUF_X1 + FIXED ( 3000 1000 ) N ;
- split_buf_a BUF_X1 + FIXED ( 1000 1000 ) N ;
- sink_b0 DFF_X1 + PLACED ( 3200 1000 ) N ;
- sink_b1 DFF_X1 + PLACED ( 3400 1000 ) N ;
- sink_b2 DFF_X1 + PLACED ( 3600 1000 ) N ;
- sink_a0 DFF_X1 + PLACED ( 1200 1000 ) N ;
- sink_a1 DFF_X1 + PLACED ( 1400 1000 ) N ;
- sink_a2 DFF_X1 + PLACED ( 1600 1000 ) N ;
END COMPONENTS
PINS 1 ;
- clk_in + NET clk_net + DIRECTION INPUT + USE CLOCK
  + LAYER M1 ( 0 0 ) ( 10 10 )
  + PLACED ( 595 995 ) N ;
END PINS
NETS 3 ;
- clk_net ( PIN clk_in ) ( split_buf_b A ) ( split_buf_a A ) + USE CLOCK ;
- branch_b ( split_buf_b Y ) ( sink_b0 CLK ) ( sink_b1 CLK ) ( sink_b2 CLK ) + USE CLOCK ;
- branch_a ( split_buf_a Y ) ( sink_a0 CLK ) ( sink_a1 CLK ) ( sink_a2 CLK ) + USE CLOCK ;
END NETS
END DESIGN
)def";
    constexpr auto sdc = "create_clock -name native_clk -period 10 [get_nets clk_net]\n";
    const bool overloaded_inv_fixture = label == "overloaded_traced_inv";
    const bool partial_trace_fixture = label == "partial_traced_frontier" || overloaded_inv_fixture;
    const auto* selected_def = design_def;
    const auto* selected_sdc = multi_clock_fixture ? multi_clock_sdc : sdc;
    constexpr auto declaration_sdc
        = "create_clock -name native_clk -period 10 [get_nets clk_net]\n"
          "create_clock -name declared_only -period 20\n";
    if (label == "topology_mixed_repair_declaration_only")
      selected_sdc = declaration_sdc;
    if (divided_clock_fixture)
      selected_sdc
          = "create_clock -name native_clk -period 10 [get_ports clk_in]\n"
            "create_generated_clock -name divided_clk -source [get_ports clk_in] -divide_by 2 [get_pins sink/Q]\n";
    if (multi_clock_fixture)
      selected_def = multi_clock_design_def;
    if (load_counterexample_fixture)
      selected_def = load_counterexample_design_def;
    if (shared_mux_fixture) {
      selected_def = R"def(VERSION 5.8 ;
DIVIDERCHAR "/" ; BUSBITCHARS "[]" ; DESIGN fixed_mux ; UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 20000 20000 ) ;
COMPONENTS 3 ;
- mux MUX_X1 + FIXED ( 4000 4000 ) N ;
- sink DFF_X1 + PLACED ( 5000 4000 ) N ;
- auxiliary_sink DFF_X1 + PLACED ( 5000 6000 ) N ;
END COMPONENTS
PINS 3 ;
- clk_in + NET clk_net + DIRECTION INPUT + USE CLOCK + LAYER M1 ( -50 -50 ) ( 50 50 ) + PLACED ( 500 1500 ) N ;
- aux_in + NET aux_net + DIRECTION INPUT + USE CLOCK + LAYER M1 ( -50 -50 ) ( 50 50 ) + PLACED ( 500 2500 ) N ;
- mux_sel + NET select_net + DIRECTION INPUT + LAYER M1 ( -50 -50 ) ( 50 50 ) + PLACED ( 500 3500 ) N ;
END PINS
NETS 4 ;
- clk_net ( PIN clk_in ) ( mux A ) + USE CLOCK ;
- aux_net ( PIN aux_in ) ( mux B ) ( auxiliary_sink CLK ) + USE CLOCK ;
- select_net ( PIN mux_sel ) ( mux SEL ) ;
- mux_out ( mux Y ) ( sink CLK ) + USE CLOCK ;
END NETS
END DESIGN
)def";
      selected_sdc
          = "create_clock -name native_clk -period 10 [get_ports clk_in]\n"
            "create_clock -name aux_clk -period 20 [get_ports aux_in]\n"
            "set_case_analysis 0 [get_ports mux_sel]\n";
    }
    if (configured_fanout_fixture)
      selected_def = configured_fanout_def.c_str();
    if (partial_trace_fixture) {
      selected_def = partial_trace_design_def;
    } else if (label == "split_net_preserved_buffers") {
      selected_def = split_net_design_def;
    } else if (label == "split_net_symmetric_buffers") {
      selected_def = split_net_symmetric_def;
    } else if (label == "fully_covered_traced" || label == "unshaped_external_pad" || label == "located_external_pad"
               || label == "overlapping_fixed_external_pad") {
      selected_def = fully_traced_design_def;
    }

    // These are synthetic API/transaction fixtures, not acceptance data. Supply
    // real single-row sites and enough free floorplan for generated cells; do not
    // make the production path treat missing physical facts as a legal placement.
    std::string physical_def = selected_def;
    if (!sink_positions.empty()) {
      std::ostringstream generated;
      generated << "VERSION 5.8 ;\nDIVIDERCHAR \"/\" ;\nBUSBITCHARS \"[]\" ;\nDESIGN timing_construction ;\n"
                   "UNITS DISTANCE MICRONS 1000 ;\nDIEAREA ( 0 0 ) ( 20000 20000 ) ;\nCOMPONENTS "
                << sink_positions.size() << " ;\n";
      for (std::size_t index = 0U; index < sink_positions.size(); ++index) {
        const auto name = index == 0U ? std::string{"sink"} : "timing_sink_" + std::to_string(index);
        generated << "- " << name << " DFF_X1 + PLACED ( " << sink_positions[index].get_x() << ' ' << sink_positions[index].get_y() << " ) N ;\n";
      }
      generated << "END COMPONENTS\nPINS 1 ;\n- clk_in + NET clk_net + DIRECTION INPUT + USE CLOCK\n"
                   " + LAYER M1 ( 0 0 ) ( 10 10 ) + PLACED ( 595 995 ) N ;\nEND PINS\nNETS "
                << (divided_clock_fixture ? "2 ;\n- divided_net ( sink Q ) ( sink D )" : "1 ;\n- clk_net ( PIN clk_in )");
      for (std::size_t index = divided_clock_fixture ? 1U : 0U; index < sink_positions.size(); ++index)
        generated << " ( " << (index == 0U ? std::string{"sink"} : "timing_sink_" + std::to_string(index)) << " CLK )";
      if (divided_clock_fixture)
        generated << " ;\n- clk_net ( PIN clk_in ) ( sink CLK )";
      generated << " + USE CLOCK ;\nEND NETS\nEND DESIGN\n";
      physical_def = generated.str();
    }
    const auto die_begin = physical_def.find("DIEAREA");
    const auto die_end = physical_def.find(';', die_begin);
    if (die_begin == std::string::npos || die_end == std::string::npos)
      return;
    // Unconstrained pre-existing clock buffers are dissolved by source normalization;
    // this fixture models a preserved (edit-forbidden) traced stage.
    if (label == "partial_traced_frontier" || label == "fully_covered_traced") {
      const std::string target = "- boundary_buf BUF_X1 + PLACED";
      const std::string replacement = "- boundary_buf BUF_X1 + FIXED";
      const auto pos = physical_def.find(target);
      if (pos == std::string::npos)
        return;
      physical_def.replace(pos, target.size(), replacement);
    }
    int extent = 20000;
    for (const auto& position : sink_positions)
      extent = std::max(extent, std::max(position.get_x(), position.get_y()) + 2000);
    std::ostringstream rows;
    rows << "DIEAREA ( 0 0 ) ( " << extent << ' ' << extent << " ) ;\n";
    for (int y = 0; y < extent; y += 1000)
      rows << "ROW lifecycle_row_" << y << " LIFECYCLE_SITE 0 " << y << " N DO " << extent / 100 << " BY 1 STEP 100 0 ;\n";
    physical_def.replace(die_begin, die_end - die_begin + 1U, rows.str());

    dmInst->reset();
    std::string cells = cell_lef, models = liberty;
    if (logic_paths_fixture) {
      const auto replace = [&](const std::string& from, const std::string& to) { physical_def.replace(physical_def.find(from), from.size(), to); };
      replace("COMPONENTS 4 ;",
              "COMPONENTS 6 ;\n- capture DFF_X1 + PLACED ( 1800 1500 ) N ;\n"
              "- auxiliary_capture DFF_X1 + PLACED ( 4000 3500 ) N ;");
      replace("NETS 2 ;",
              "NETS 4 ;\n- data ( sink Q ) ( capture D ) ;\n"
              "- auxiliary_data ( auxiliary_sink Q ) ( auxiliary_capture D ) ;");
      replace("( sink CLK )", "( sink CLK ) ( capture CLK )");
      replace("( auxiliary_sink CLK )", "( auxiliary_sink CLK ) ( auxiliary_capture CLK )");
    }
    if (logic_paths_fixture || divided_clock_fixture) {
      cells.insert(cells.find("END DFF_X1"), R"lef(
  PIN D
    DIRECTION INPUT ; USE SIGNAL ;
    PORT LAYER M1 ; RECT 0.25 0.45 0.35 0.55 ; END
  END D
  PIN Q
    DIRECTION OUTPUT ; USE SIGNAL ;
    PORT LAYER M1 ; RECT 0.85 0.45 0.95 0.55 ; END
  END Q
)lef");
      models.insert(models.find("  cell (DFF_X1)"), R"lib(
  lu_table_template (data_constraint) {
    variable_1 : related_pin_transition;
    variable_2 : constrained_pin_transition;
    index_1 ("0.01, 1.0");
    index_2 ("0.01, 1.0");
  }
)lib");
      models.insert(models.find("    area", models.find("  cell (DFF_X1)")), R"lib(
    ff(IQ, IQN) { clocked_on : "CLK"; next_state : "D"; }
    pin(D) {
      direction : input; capacitance : 0.01; max_transition : 1;
      timing() {
        related_pin : "CLK"; timing_type : setup_rising;
        rise_constraint(data_constraint) { values("0.02, 0.04", "0.06, 0.08"); }
        fall_constraint(data_constraint) { values("0.03, 0.05", "0.07, 0.09"); }
      }
      timing() {
        related_pin : "CLK"; timing_type : hold_rising;
        rise_constraint(data_constraint) { values("0.01, 0.02", "0.03, 0.04"); }
        fall_constraint(data_constraint) { values("0.02, 0.03", "0.04, 0.05"); }
      }
    }
    pin(Q) {
      direction : output; function : "IQ"; max_capacitance : 1;
      timing() {
        related_pin : "CLK"; timing_type : rising_edge;
        cell_rise(delay_template) { values("0.1, 0.2", "0.3, 0.4"); }
        cell_fall(delay_template) { values("0.2, 0.3", "0.4, 0.5"); }
        rise_transition(delay_template) { values("0.03, 0.05", "0.06, 0.08"); }
        fall_transition(delay_template) { values("0.05, 0.07", "0.08, 0.10"); }
      }
    }
)lib");
    }
    if (divided_clock_fixture) {
      // The flop drives a few buffers within the slew limit, but not every sink.
      const auto replace = [&](const std::string& from, const std::string& to) { models.replace(models.find(from), from.size(), to); };
      replace(R"(values("0.03, 0.05", "0.06, 0.08"))", R"(values("0.03, 2.00", "0.06, 2.03"))");
      replace(R"(values("0.05, 0.07", "0.08, 0.10"))", R"(values("0.05, 2.02", "0.08, 2.05"))");
      replace("ff(IQ, IQN)", "cell_leakage_power : 0.001;\n    ff(IQ, IQN)");
      replace(R"(function : "IQ"; max_capacitance : 1;)", R"(function : "IQ"; max_capacitance : 1;
      internal_power() {
        related_pin : "CLK";
        rise_power(power_template) { values("0.001, 0.002", "0.002, 0.003"); }
        fall_power(power_template) { values("0.001, 0.002", "0.002, 0.003"); }
      })");
      if (label == "divided_clock_falling")
        replace("timing_type : rising_edge;", "timing_type : falling_edge;");
    }
    if (shared_mux_fixture) {
      std::ostringstream lef;
      lef << "MACRO MUX_X1\n CLASS CORE ; SIZE 1 BY 1 ; SITE LIFECYCLE_SITE ; SYMMETRY X Y ;\n";
      for (const auto& [pin, direction, x] : {std::tuple{"A", "INPUT", 0.05}, {"B", "INPUT", 0.25}, {"SEL", "INPUT", 0.45}, {"Y", "OUTPUT", 0.85}}) {
        lef << " PIN " << pin << " DIRECTION " << direction << " ; USE SIGNAL ; PORT LAYER M1 ; RECT " << x << " 0.45 " << x + 0.1 << " 0.55 ; END END " << pin
            << '\n';
      }
      lef << "END MUX_X1\n";
      cells.insert(cells.find("END LIBRARY"), lef.str());
      std::ostringstream lib;
      lib << R"lib(
  cell (MUX_X1) {
    area : 1.0;
    cell_leakage_power : 0.001;
    pin (A) { direction : input; capacitance : 0.01; }
    pin (B) { direction : input; capacitance : 0.01; }
    pin (SEL) { direction : input; capacitance : 0.01; }
    pin (Y) { direction : output; function : "(A & !SEL) | (B & SEL)";
      max_capacitance : 0.2;
)lib";
      for (const auto& [pin, condition] : {std::pair{"A", "!SEL"}, {"B", "SEL"}}) {
        lib << "      internal_power () { related_pin : \"" << pin << "\";\n"
            << "        rise_power (power_template) { values (\"0.001, 0.002\", \"0.002, 0.003\"); }\n"
            << "        fall_power (power_template) { values (\"0.001, 0.002\", \"0.002, 0.003\"); } }\n"
            << "      timing () { related_pin : \"" << pin << "\"; when : \"" << condition << "\"; timing_sense : positive_unate;\n";
        for (const auto* table : {"cell_rise", "cell_fall", "rise_transition", "fall_transition"}) {
          lib << "        " << table << " (delay_template) { values (\"0.01, 0.03\", \"0.03, 0.05\"); }\n";
        }
        lib << "      }\n";
      }
      lib << "    }\n  }\n";
      models.insert(models.rfind('}'), lib.str());
    }
    if (sizing_alternative) {
      // Synthetic library/LEF alternative for a real pricing/commit fixture,
      // not benchmark data or a requirement on production cell ordering.
      const std::string macro = R"lef(MACRO BUF_X2
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 1.2 BY 1 ;
  SYMMETRY X Y ;
  SITE LIFECYCLE_SITE ;
  PIN A
    DIRECTION INPUT ;
    USE SIGNAL ;
    PORT
      LAYER M1 ;
      RECT 0.15 0.45 0.25 0.55 ;
    END
  END A
  PIN Y
    DIRECTION OUTPUT ;
    USE SIGNAL ;
    PORT
      LAYER M1 ;
      RECT 0.85 0.45 0.95 0.55 ;
    END
  END Y
END BUF_X2
)lef";
      const auto insertion = cells.rfind("END LIBRARY");
      const auto begin = models.find("  cell (BUF_X1)");
      const auto end = models.find("  cell (INV_X1)", begin);
      if (insertion == std::string::npos || begin == std::string::npos || end == std::string::npos)
        return;
      cells.insert(insertion, macro);
      auto variant = models.substr(begin, end - begin);
      const auto replace_all = [&](const std::string& from, const std::string& to) -> void {
        std::size_t at = 0;
        while ((at = variant.find(from, at)) != std::string::npos) {
          variant.replace(at, from.size(), to);
          at += to.size();
        }
      };
      replace_all("BUF_X1", "BUF_X2");
      replace_all("area : 1.0;", "area : 1.2;");
      replace_all("capacitance : 0.01;", "capacitance : 0.02;");
      replace_all(R"(values ("0.01, 0.02", "0.02, 0.03");)", R"(values ("0.001, 0.001", "0.001, 0.001");)");
      models.insert(end, variant);
    }
    // This fixture exercises actual physical expansion. Supply the routing
    // pair's tracks and via rather than asking the product to invent them.
    const auto components = physical_def.find("COMPONENTS ");
    if (components == std::string::npos)
      return;
    const auto tracks = std::to_string(extent / 100 + 1);
    physical_def.insert(components, "TRACKS X 0 DO " + tracks + " STEP 100 LAYER M1 M2 ;\nTRACKS Y 0 DO " + tracks + " STEP 100 LAYER M1 M2 ;\n");
    const std::string old_port = "+ LAYER M1 ( 0 0 ) ( 10 10 )";
    for (auto position = physical_def.find(old_port); position != std::string::npos; position = physical_def.find(old_port, position))
      physical_def.replace(position, old_port.size(), "+ LAYER M1 ( -45 -45 ) ( 55 55 )");
    const std::string old_source = "PLACED ( 595 995 )";
    for (auto position = physical_def.find(old_source); position != std::string::npos; position = physical_def.find(old_source, position))
      physical_def.replace(position, old_source.size(), "PLACED ( -5 995 )");
    if (multi_clock_fixture && !shared_mux_fixture) {
      for (const auto& name : {"auxiliary_sink", "boundary_inv"}) {
        const auto entry = physical_def.find(std::string("- ") + name + ' ');
        const auto placed = physical_def.find("PLACED ( 500 500 )", entry);
        if (entry == std::string::npos || placed == std::string::npos)
          return;
        physical_def.replace(placed, std::string("PLACED ( 500 500 )").size(), "PLACED ( 500 3500 )");
      }
      const auto auxiliary = physical_def.find("- aux_in ");
      const auto placed = physical_def.find("PLACED ( -5 995 )", auxiliary);
      if (auxiliary == std::string::npos || placed == std::string::npos)
        return;
      physical_def.replace(placed, std::string("PLACED ( -5 995 )").size(), "PLACED ( -5 3995 )");
    }
    // Transaction fixtures still need disjoint real fixed pin metal once
    // their receivers are assigned to different synthesized nets.
    if (sink_positions.empty() && !multi_clock_fixture && label != "progressive_physical_pricing" && label != "real_exact_continuous_bypass"
        && label != "real_scalable_continuous_bypass") {
      auto at = physical_def.find("- ", physical_def.find("COMPONENTS "));
      unsigned index = 0U;
      while (at != std::string::npos && at < physical_def.find("END COMPONENTS")) {
        const auto placed = physical_def.find("PLACED (", at);
        const auto close = physical_def.find(')', placed);
        if (placed == std::string::npos || close == std::string::npos)
          return;
        const auto coordinates = "PLACED ( " + std::to_string(2000U + (index % 4U) * 3000U) + " " + std::to_string((index / 4U) * 3000U) + " )";
        physical_def.replace(placed, close - placed + 1U, coordinates);
        ++index;
        at = physical_def.find("- ", placed + coordinates.size());
      }
    }
    if (label == "unshaped_external_pad" || label == "located_external_pad" || label == "overlapping_fixed_external_pad") {
      const auto master = cells.find("MACRO BUF_X1\n");
      const auto master_end = cells.find("END BUF_X1", master);
      const auto library_end = cells.rfind("END LIBRARY");
      const auto model = models.find("  cell (BUF_X1)");
      const auto model_end = models.find("  cell (INV_X1)", model);
      const auto pad = physical_def.find("- boundary_buf BUF_X1 + PLACED");
      if (master == std::string::npos || master_end == std::string::npos || library_end == std::string::npos || model == std::string::npos
          || model_end == std::string::npos || pad == std::string::npos)
        return;
      auto pad_master = cells.substr(master, master_end - master + std::string("END BUF_X1").size());
      auto pad_model = models.substr(model, model_end - model);
      const auto rename = [](std::string& text) -> void {
        for (auto at = text.find("BUF_X1"); at != std::string::npos; at = text.find("BUF_X1", at))
          text.replace(at, std::string("BUF_X1").size(), "INPUT_PAD");
      };
      rename(pad_master);
      rename(pad_model);
      const auto cap = pad_model.find("capacitance : 0.01;");
      if (cap == std::string::npos)
        return;
      // A pad's off-chip load can exceed the in-chip CTS buffer budget.
      pad_model.replace(cap, std::string("capacitance : 0.01;").size(), "capacitance : 2.0;");
      const auto core = pad_master.find("CLASS CORE");
      if (core == std::string::npos)
        return;
      pad_master.replace(core, std::string("CLASS CORE").size(), "CLASS PAD INPUT");
      cells.insert(library_end, pad_master + '\n');
      models.insert(model_end, pad_model);
      physical_def.replace(pad, std::string("- boundary_buf BUF_X1 + PLACED").size(), "- boundary_buf INPUT_PAD + FIXED");
      if (label == "unshaped_external_pad") {
        const auto port = physical_def.find("- clk_in + NET clk_net");
        const auto port_end = physical_def.find(';', port);
        if (port == std::string::npos || port_end == std::string::npos)
          return;
        physical_def.replace(port, port_end - port + 1U, "- clk_in + NET clk_net + DIRECTION INPUT + USE CLOCK ;");
      } else if (label == "overlapping_fixed_external_pad") {
        const auto port = physical_def.find("- clk_in + NET clk_net");
        const auto port_end = physical_def.find(';', port);
        if (port == std::string::npos || port_end == std::string::npos)
          return;
        physical_def.replace(port, port_end - port + 1U,
                             "- clk_in + NET clk_net + DIRECTION INPUT + USE CLOCK + LAYER M1 ( -20 -20 ) ( 20 20 ) + FIXED ( 5100 499 ) N ;");
      }
    }
    if (label == "two_clock_declaration_only") {
      const std::string sink_connection = "( auxiliary_sink CLK )";
      const auto sink = physical_def.find(sink_connection);
      const auto inverter = models.find("  cell (INV_X1)");
      const auto cap = models.find("capacitance : 0.01;", inverter);
      if (sink == std::string::npos || inverter == std::string::npos || cap == std::string::npos)
        return;
      physical_def.erase(sink, sink_connection.size());
      models.replace(cap, std::string("capacitance : 0.01;").size(), "capacitance : 2.0;");
    }
    if (cascaded_gate_count != 0U) {
      const bool stress_slew = cascaded_gate_count == 2U;
      const std::size_t child_sinks = stress_slew ? 600U : 1U;
      const std::size_t terminal_count = child_sinks * cascaded_gate_count;
      const auto gate_master = [](const std::string& name) {
        std::ostringstream lef;
        lef << "MACRO " << name << "\n CLASS CORE ; SIZE 1 BY 1 ; SITE LIFECYCLE_SITE ; SYMMETRY X Y ;\n";
        for (const auto& [pin, direction, x] : {std::tuple{"A", "INPUT", 0.05}, {"E", "INPUT", 0.35}, {"Y", "OUTPUT", 0.85}}) {
          lef << " PIN " << pin << " DIRECTION " << direction << " ; USE SIGNAL ; PORT LAYER M1 ; RECT " << x << " 0.45 " << x + 0.1 << " 0.55 ; END END "
              << pin << '\n';
        }
        lef << "END " << name << '\n';
        return lef.str();
      };
      const auto gate_liberty = [](const std::string& name, bool steep_slew, double cap) {
        std::ostringstream lib;
        lib << "  cell (" << name << ") {\n"
            << R"lib(
    area : 1.0;
    cell_leakage_power : 0.001;
    clock_gating_integrated_cell : latch_posedge_precontrol;
    latch (IQ, IQN) { enable : "!A"; data_in : "E"; }
    pin (A) {
      direction : input; clock : true; clock_gate_clock_pin : true;
      capacitance : 0.003; max_transition : 0.5;
    }
    pin (E) { direction : input; clock_gate_enable_pin : true; capacitance : 0.003; }
    pin (Y) {
      direction : output; clock_gate_out_pin : true; function : "A & IQ";
      max_transition : 0.5;
)lib"
            << "      max_capacitance : " << cap << ";\n"
            << R"lib(
      internal_power () {
        related_pin : "A";
        rise_power (power_template) { values ("0.001, 0.002", "0.002, 0.003"); }
        fall_power (power_template) { values ("0.001, 0.002", "0.002, 0.003"); }
      }
      timing () {
        related_pin : "A"; timing_sense : positive_unate; timing_type : combinational;
)lib";
        for (const auto* table : {"cell_rise", "cell_fall", "rise_transition", "fall_transition"}) {
          lib << table << " (delay_template) { index_1 (\"0.01, 0.8\"); index_2 (\"0.001, 0.04, 0.041\"); values (";
          if (steep_slew) {
            lib << "\"0.01, 0.02, 0.52\", \"0.02, 0.03, 0.53\"";
          } else {
            lib << "\"0.01, 0.02, 0.03\", \"0.31, 0.32, 0.33\"";
          }
          lib << "); }\n";
        }
        lib << "} } }\n";
        return lib.str();
      };
      cells.insert(cells.find("END LIBRARY"), gate_master("PARENT_GATE") + gate_master("CHILD_GATE"));
      models.insert(models.rfind('}'), gate_liberty("PARENT_GATE", stress_slew, 0.04) + gate_liberty("CHILD_GATE", false, stress_slew ? 0.04 : 0.008));
      if (!stress_slew) {
        const auto cap = models.find("capacitance : 0.01;", models.find("cell (BUF_X1)"));
        models.replace(cap, std::string_view("capacitance : 0.01;").size(), "capacitance : 0.003;");
      }
      constexpr int columns = 80;
      // Interleave empty rows for the inserted gate feeders in the scale fixture.
      const int row_pitch = stress_slew ? 1 : 2;
      const int rows = 32 * row_pitch;
      std::ostringstream def;
      def << "VERSION 5.8 ; DIVIDERCHAR \"/\" ; BUSBITCHARS \"[]\" ; DESIGN cascade ; UNITS DISTANCE MICRONS 1000 ;\n"
          << "DIEAREA ( 0 0 ) ( " << columns * 1000 << ' ' << rows * 1000 << " ) ;\n";
      for (int row = 0; row < rows; ++row) {
        def << "ROW row" << row << " LIFECYCLE_SITE 0 " << row * 1000 << " N DO " << columns * 10 << " BY 1 STEP 100 0 ;\n";
      }
      def << "TRACKS X 0 DO " << columns * 10 + 1 << " STEP 100 LAYER M1 M2 ; TRACKS Y 0 DO " << rows * 10 + 1 << " STEP 100 LAYER M1 M2 ;\n"
          << "COMPONENTS " << cascaded_gate_count + terminal_count + 1U << " ;\n"
          << "- parent PARENT_GATE + FIXED ( 1000 1000 ) N ;\n"
          << "- sink DFF_X1 + PLACED ( 4000 1000 ) N ;\n";
      for (std::size_t gate = 1U; gate < cascaded_gate_count; ++gate) {
        def << "- child" << gate << " CHILD_GATE + " << (stress_slew ? "FIXED" : "PLACED") << " ( " << (gate % columns) * 1000 << ' '
            << (gate / columns + 2) * row_pitch * 1000 << " ) N ;\n";
      }
      for (std::size_t load = 0; load < terminal_count; ++load) {
        def << "- sink" << load << " DFF_X1 + PLACED ( " << (load % columns) * 1000 << ' ' << (load / columns + 15) * row_pitch * 1000 << " ) N ;\n";
      }
      def << "END COMPONENTS\nPINS 2 ;\n"
          << "- clk_in + NET clk_net + DIRECTION INPUT + USE CLOCK + LAYER M1 ( -30 -30 ) ( 30 30 ) + PLACED ( 500 1500 ) N ;\n"
          << "- gate_en + NET en + DIRECTION INPUT + LAYER M1 ( -30 -30 ) ( 30 30 ) + PLACED ( 500 2500 ) N ;\n"
          << "END PINS\nNETS " << cascaded_gate_count + 2U << " ;\n"
          << "- clk_net ( PIN clk_in ) ( parent A ) ( sink CLK ) ";
      if (!stress_slew) {
        for (std::size_t gate = 1U; gate < cascaded_gate_count; ++gate) {
          def << "( child" << gate << " A ) ";
        }
      }
      def << "+ USE CLOCK ;\n- en ( PIN gate_en ) ( parent E ) ";
      for (std::size_t gate = 1U; gate < cascaded_gate_count; ++gate) {
        def << "( child" << gate << " E ) ";
      }
      def << ";\n- parent_out ( parent Y ) ";
      if (stress_slew) {
        def << "( child1 A ) ";
      }
      for (std::size_t load = 0U; load < child_sinks; ++load) {
        def << "( sink" << load << " CLK ) ";
      }
      def << "+ USE CLOCK ;\n";
      for (std::size_t gate = 1U; gate < cascaded_gate_count; ++gate) {
        def << "- child_out" << gate << " ( child" << gate << " Y ) ";
        for (std::size_t load = 0U; load < child_sinks; ++load) {
          def << "( sink" << gate * child_sinks + load << " CLK ) ";
        }
        def << "+ USE CLOCK ;\n";
      }
      def << "END NETS\nEND DESIGN\n";
      physical_def = def.str();
      selected_sdc = "create_clock -name native_clk -period 10.0 [get_ports clk_in]\nset_case_analysis 1 [get_ports gate_en]\n";
    }
    if (overloaded_inv_fixture) {
      const auto buf_pos = physical_def.find("- boundary_buf BUF_X1");
      if (buf_pos == std::string::npos) {
        return;
      }
      physical_def.replace(buf_pos, std::string_view("- boundary_buf BUF_X1").size(), "- boundary_buf INV_X1");
    }
    _ready = WriteTextFile(_config_path, config) && WriteTextFile(tech_lef_path, tech_lef) && WriteTextFile(cell_lef_path, cells)
             && WriteTextFile(liberty_path, models) && WriteTextFile(def_path, physical_def) && WriteTextFile(sdc_path, selected_sdc)
             && dmInst->readLef(std::vector<std::string>{tech_lef_path.string()}, true)
             && dmInst->readLef(std::vector<std::string>{cell_lef_path.string()}, false) && dmInst->readDef(def_path.string());
    if (!_ready) {
      return;
    }
    auto* idb_layout = dmInst->get_idb_layout();
    for (const auto* layer_name : {"M1", "M2"}) {
      auto* routing_layer = idb_layout == nullptr ? nullptr : dynamic_cast<idb::IdbLayerRouting*>(idb_layout->get_layers()->find_layer(layer_name));
      if (routing_layer == nullptr) {
        _ready = false;
        return;
      }
      routing_layer->set_edge_capacitance(0.00004);
    }

    auto* idb_design = dmInst->get_idb_design();
    std::vector<std::string> flip_flop_names;
    if (label == "split_net_preserved_buffers" || label == "split_net_symmetric_buffers") {
      flip_flop_names = {"sink_b0", "sink_b1", "sink_b2", "sink_a0", "sink_a1", "sink_a2"};
    } else {
      flip_flop_names.emplace_back("sink");
    }
    for (std::size_t index = 1U; index < sink_positions.size(); ++index)
      flip_flop_names.push_back("timing_sink_" + std::to_string(index));
    if (configured_fanout_fixture)
      for (unsigned i = 1U; i < 8U; ++i)
        flip_flop_names.push_back("fanout_sink_" + std::to_string(i));
    if (logic_paths_fixture) {
      flip_flop_names.push_back("capture");
      flip_flop_names.push_back("auxiliary_capture");
    }
    if (multi_clock_fixture || load_counterexample_fixture)
      flip_flop_names.emplace_back("auxiliary_sink");
    if (partial_trace_fixture) {
      for (std::size_t sink_index = 1U; sink_index < 13U; ++sink_index) {
        flip_flop_names.push_back("traced_sink_" + std::to_string(sink_index));
      }
    }
    for (std::size_t load = 0U; load < cascaded_gate_count * (cascaded_gate_count == 2U ? 600U : 1U); ++load) {
      flip_flop_names.push_back("sink" + std::to_string(load));
    }
    for (const auto& flip_flop_name : flip_flop_names) {
      auto* sink = idb_design == nullptr ? nullptr : idb_design->get_instance_list()->find_instance(flip_flop_name);
      if (sink == nullptr) {
        _ready = false;
        return;
      }
      sink->set_as_flip_flop_flag();
    }
    dmInst->get_config().set_routing_layer_1st("M1");
    dmInst->get_config().set_lib_paths({liberty_path.string()});
    dmInst->get_config().set_sdc_path(sdc_path.string());
  }

  ~ScopedNativeClockExternalIdb()
  {
    (void) icts::CTSAPI::destroyCTS();
    dmInst->reset();
    if (::testing::Test::HasFailure())
      CTSLOG.warn(icts::Loc::current(), "Failed lifecycle fixture retained at ", _output_dir.string(), ".");
    else
      RemoveOutputDir(_output_dir);
  }

  ScopedNativeClockExternalIdb(const ScopedNativeClockExternalIdb& rhs) = delete;
  ScopedNativeClockExternalIdb(ScopedNativeClockExternalIdb&& rhs) = delete;
  auto operator=(const ScopedNativeClockExternalIdb& rhs) -> ScopedNativeClockExternalIdb& = delete;
  auto operator=(ScopedNativeClockExternalIdb&& rhs) -> ScopedNativeClockExternalIdb& = delete;

  auto ready() const -> bool { return _ready; }
  auto configPath() const -> const std::filesystem::path& { return _config_path; }
  auto workDir() const -> const std::filesystem::path& { return _work_dir; }
  auto reportDir() const -> std::filesystem::path { return _output_dir / "report"; }

 private:
  std::filesystem::path _output_dir;
  std::filesystem::path _config_path;
  std::filesystem::path _work_dir;
  bool _ready = false;
};

// Test-only reader for the two approved immutable real-structure fixtures.
// Keep the original placed timing input; generated cells belong to the imported
// synthesized overlay, never the immutable input graph. No CTS construction runs.
class ScopedDeliveredClockFixture
{
 public:
  explicit ScopedDeliveredClockFixture(std::filesystem::path fixture) : _fixture(std::move(fixture))
  {
    _output = _fixture.parent_path() / "executions" / MakeUniqueOutputDir("delivered_joint_region").filename();
    std::filesystem::create_directories(_output);
    (void) icts::CTSAPI::destroyCTS();
    dmInst->reset();
    auto& config = dmInst->get_config();
    if (!config.initConfig((_fixture / "db_config.json").string()))
      return;
    config.set_output_path((_output / "idb").string());
    auto lefs = config.get_lef_paths();
    const auto tech = config.get_tech_lef_path();
    std::erase(lefs, tech);
    _ready = dmInst->readLef({tech}, true) && dmInst->readLef(lefs, false) && dmInst->readDef(config.get_def_path());
  }
  ~ScopedDeliveredClockFixture()
  {
    (void) icts::CTSAPI::destroyCTS();
    dmInst->reset();
    CTSLOG.info(icts::Loc::current(), "Controlled delivered fixture retained at ", _output.string(), ".");
  }
  auto ready() const -> bool { return _ready; }
  auto configPath() const -> std::filesystem::path { return _fixture / "cts_config.json"; }
  auto workDir() const -> std::filesystem::path { return _output / "cts_work"; }
  auto outputDir() const -> const std::filesystem::path& { return _output; }
  auto fixtureDir() const -> const std::filesystem::path& { return _fixture; }

 private:
  std::filesystem::path _fixture, _output;
  bool _ready = false;
};

struct ExternalDesignFingerprint
{
  std::vector<std::string> insts;
  std::vector<std::string> nets;
  std::vector<std::string> pins;

  auto operator==(const ExternalDesignFingerprint& rhs) const -> bool = default;
};

auto Fingerprint(idb::IdbDesign& design) -> ExternalDesignFingerprint
{
  ExternalDesignFingerprint fingerprint;
  for (auto* inst : design.get_instance_list()->get_instance_list()) {
    if (inst == nullptr) {
      continue;
    }
    auto* coordinate = inst->get_coordinate();
    fingerprint.insts.push_back(inst->get_name() + "@" + std::to_string(coordinate == nullptr ? 0 : coordinate->get_x()) + ","
                                + std::to_string(coordinate == nullptr ? 0 : coordinate->get_y()));
    for (auto* pin : inst->get_pin_list()->get_pin_list()) {
      if (pin == nullptr) {
        continue;
      }
      auto* location = pin->get_location();
      fingerprint.pins.push_back(inst->get_name() + "/" + pin->get_pin_name() + "->" + pin->get_net_name() + "@"
                                 + std::to_string(location == nullptr ? 0 : location->get_x()) + ","
                                 + std::to_string(location == nullptr ? 0 : location->get_y()));
    }
  }
  for (auto* net : design.get_net_list()->get_net_list()) {
    if (net == nullptr) {
      continue;
    }
    std::vector<std::string> connections;
    for (auto* pin : net->get_instance_pin_list()->get_pin_list()) {
      if (pin != nullptr && pin->get_instance() != nullptr) {
        connections.push_back(pin->get_instance()->get_name() + "/" + pin->get_pin_name());
      }
    }
    std::ranges::sort(connections);
    std::string record = net->get_net_name();
    for (const auto& connection : connections) {
      record.append("|").append(connection);
    }
    fingerprint.nets.push_back(std::move(record));
  }
  std::ranges::sort(fingerprint.insts);
  std::ranges::sort(fingerprint.nets);
  std::ranges::sort(fingerprint.pins);
  return fingerprint;
}

void PopulateRepresentativeSession(std::size_t inst_count)
{
  for (std::size_t index = 0U; index < inst_count; ++index) {
    ASSERT_NE(CTSDM.getDesign().makeInst("session_inst_" + std::to_string(index)), nullptr);
  }
}

void ExpectCTSSummary(const ecc_feature::CTSSummary& actual, const ecc_feature::CTSSummary& expected)
{
  EXPECT_EQ(actual.buffer_num, expected.buffer_num);
  EXPECT_EQ(actual.buffer_area, expected.buffer_area);
  EXPECT_EQ(actual.clock_path_min_buffer, expected.clock_path_min_buffer);
  EXPECT_EQ(actual.clock_path_max_buffer, expected.clock_path_max_buffer);
  EXPECT_EQ(actual.max_level_of_clock_tree, expected.max_level_of_clock_tree);
  EXPECT_EQ(actual.max_clock_wirelength, expected.max_clock_wirelength);
  EXPECT_EQ(actual.total_clock_wirelength, expected.total_clock_wirelength);
}

void ExpectEmptyCTSTimingExport()
{
  const auto exported = icts::CTSAPI::outputClockTimingResult();
  EXPECT_TRUE(exported.ok()) << exported.status.message;
  EXPECT_TRUE(exported.clocks.empty());
}

void ExpectEmptyCTSSummaryExport()
{
  const auto exported = icts::CTSAPI::outputSummaryResult();
  EXPECT_TRUE(exported.ok()) << exported.status.message;
  ExpectCTSSummary(exported.summary, {});
}

TEST(CTSAPILifecycleTest, DestroyIsSuccessfulBeforeInitializationAndWhenRepeated)
{
  const auto first = icts::CTSAPI::destroyCTS();
  const auto second = icts::CTSAPI::destroyCTS();

  EXPECT_EQ(first.code, icts::CTSStatusCode::kOk);
  EXPECT_EQ(second.code, icts::CTSStatusCode::kOk);
  EXPECT_TRUE(icts::CTSAPI::lastStatus().ok());
  ExpectEmptyCTSTimingExport();
  ExpectEmptyCTSSummaryExport();
}

TEST(CTSAPILifecycleTest, FailedInitializationUsesCanonicalCleanupAndLeavesAPIUninitialized)
{
  const auto output_dir = MakeUniqueOutputDir("failed_init");
  const auto status = icts::CTSAPI::init((output_dir / "missing_config.json").string(), output_dir.string());

  EXPECT_EQ(status.code, icts::CTSStatusCode::kConfigError);
  EXPECT_EQ(icts::CTSAPI::runCTS().code, icts::CTSStatusCode::kNotInitialized);
  EXPECT_EQ(icts::CTSAPI::report(output_dir.string()).code, icts::CTSStatusCode::kNotInitialized);
  ExpectEmptyCTSTimingExport();
  EXPECT_TRUE(icts::CTSAPI::destroyCTS().ok());
  EXPECT_TRUE(icts::CTSAPI::destroyCTS().ok());

  RemoveOutputDir(output_dir);
}

TEST(CTSAPILifecycleTest, FailedInitializationRetainsMigrationDiagnosticsUntilReinitOrDestroy)
{
  const auto output_dir = MakeUniqueOutputDir("failed_init_migration");
  ASSERT_TRUE(std::filesystem::create_directories(output_dir));
  const auto config_path = (output_dir / "cts_config.json").string();
  const auto work_dir = output_dir.string();
  const std::string retired_config = R"({"max_length": 12})";
  const std::vector<std::string> warnings{"retired config key \"max_length\" in " + config_path
                                          + " has no effect in this iCTS version; remove the override to acknowledge migration."};
  dmInst->reset();

  ASSERT_TRUE(WriteTextFile(config_path, retired_config));
  const auto status = icts::CTSAPI::init(config_path, work_dir);
  EXPECT_EQ(status.code, icts::CTSStatusCode::kConfigError);
  EXPECT_EQ(status.message, "iDB builder is unavailable.");
  EXPECT_EQ(status.diagnostics, warnings);
  EXPECT_EQ(icts::CTSAPI::initDiagnostics(), warnings);

  EXPECT_EQ(icts::CTSAPI::report(work_dir).code, icts::CTSStatusCode::kNotInitialized);
  EXPECT_EQ(icts::CTSAPI::initDiagnostics(), warnings);
  const auto after_report = icts::CTSAPI::lastStatusSnapshot();
  EXPECT_EQ(after_report.status.code, icts::CTSStatusCode::kNotInitialized);
  EXPECT_TRUE(after_report.status.diagnostics.empty());
  EXPECT_EQ(after_report.init_diagnostics, warnings);

  ASSERT_TRUE(WriteTextFile(config_path, "{}"));
  const auto next_init = icts::CTSAPI::init(config_path, work_dir);
  EXPECT_EQ(next_init.message, "iDB builder is unavailable.");
  EXPECT_TRUE(next_init.diagnostics.empty());
  EXPECT_TRUE(icts::CTSAPI::initDiagnostics().empty());

  ASSERT_TRUE(WriteTextFile(config_path, retired_config));
  EXPECT_EQ(icts::CTSAPI::init(config_path, work_dir).diagnostics, warnings);
  const auto destroy_status = icts::CTSAPI::destroyCTS();
  EXPECT_TRUE(destroy_status.ok());
  const auto after_destroy = icts::CTSAPI::lastStatusSnapshot();
  EXPECT_EQ(after_destroy.status.message, destroy_status.message);
  EXPECT_TRUE(after_destroy.init_diagnostics.empty());
  EXPECT_TRUE(icts::CTSAPI::initDiagnostics().empty());

  RemoveOutputDir(output_dir);
}

TEST(CTSAPILifecycleTest, DestroyReleasesRepresentativeSessionAndFreshOwnerStartsEmpty)
{
  icts::DataManager::initInst();
  PopulateRepresentativeSession(256U);
  ASSERT_NE(CTSDM.getDesign().findInst("session_inst_255"), nullptr);

  EXPECT_TRUE(icts::CTSAPI::destroyCTS().ok());
  ExpectEmptyCTSTimingExport();

  icts::DataManager::initInst();
  EXPECT_EQ(CTSDM.getState(), icts::CTSRunState::kEmpty);
  EXPECT_TRUE(CTSDM.getDesign().get_insts().empty());
  EXPECT_EQ(CTSDM.getDesign().findInst("session_inst_255"), nullptr);
}

TEST(CTSAPILifecycleTest, PublicInitializedSessionCanDestroyAndReinitialize)
{
  const ScopedMinimalExternalIdb external_idb("public_reinit");
  ASSERT_TRUE(external_idb.ready());

  const auto first_init = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_EQ(first_init.code, icts::CTSStatusCode::kOk) << first_init.message;
  EXPECT_TRUE(first_init.diagnostics.empty());
  EXPECT_TRUE(icts::CTSAPI::initDiagnostics().empty());
  ExpectEmptyCTSTimingExport();
  ExpectEmptyCTSSummaryExport();
  {
    const auto capture_dir = external_idb.workDir() / "replay";
    const ScopedReplayCapture capture(capture_dir.c_str());
    ASSERT_TRUE(CTSDM.getDesign().get_clocks().empty());
    EXPECT_EQ(icts::CTSAPI::runCTS().code, icts::CTSStatusCode::kNoOp);
    ExpectReplayPhases(capture_dir, {"cts_start"});
  }
  ExpectEmptyCTSTimingExport();
  ExpectEmptyCTSSummaryExport();

  EXPECT_TRUE(icts::CTSAPI::destroyCTS().ok());
  EXPECT_EQ(icts::CTSAPI::runCTS().code, icts::CTSStatusCode::kNotInitialized);
  EXPECT_EQ(icts::CTSAPI::report(external_idb.workDir().string()).code, icts::CTSStatusCode::kNotInitialized);

  const auto second_init = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_EQ(second_init.code, icts::CTSStatusCode::kOk) << second_init.message;
  EXPECT_EQ(icts::CTSAPI::runCTS().code, icts::CTSStatusCode::kNoOp);
  EXPECT_TRUE(icts::CTSAPI::destroyCTS().ok());
  EXPECT_TRUE(icts::CTSAPI::destroyCTS().ok());
}

TEST(CTSAPILifecycleTest, MigrationDiagnosticsSurviveRunAndReportUntilDestroy)
{
  const ScopedNativeClockExternalIdb external_idb("migration_diagnostics");
  ASSERT_TRUE(external_idb.ready());
  const auto config_path = external_idb.configPath().string();
  const auto work_dir = external_idb.workDir().string();
  auto config = nlohmann::json::parse(std::ifstream(config_path));
  config["enable_analytical_htree"] = false;
  ASSERT_TRUE(WriteTextFile(config_path, config.dump()));
  const std::vector<std::string> warnings{"retired config key \"enable_analytical_htree\" in " + config_path
                                          + " has no effect in this iCTS version; remove the override to acknowledge migration."};

  const auto run_status = icts::CTSAPI::runCTS(config_path, work_dir);
  ASSERT_EQ(run_status.code, icts::CTSStatusCode::kOk) << run_status.message;
  EXPECT_TRUE(run_status.diagnostics.empty());
  EXPECT_EQ(icts::CTSAPI::initDiagnostics(), warnings);

  const auto report_status = icts::CTSAPI::report(external_idb.reportDir().string());
  ASSERT_EQ(report_status.code, icts::CTSStatusCode::kOk) << report_status.message;
  EXPECT_EQ(icts::CTSAPI::lastStatus().message, report_status.message);
  EXPECT_TRUE(icts::CTSAPI::lastStatus().diagnostics.empty());
  EXPECT_EQ(icts::CTSAPI::initDiagnostics(), warnings);

  EXPECT_TRUE(icts::CTSAPI::destroyCTS().ok());
  EXPECT_TRUE(icts::CTSAPI::initDiagnostics().empty());
}

TEST(CTSAPILifecycleTest, InvalidGraphCommitPreservesCanonicalStateAndStoredSummary)
{
  const ScopedMinimalExternalIdb external_idb("invalid_graph_commit");
  ASSERT_TRUE(external_idb.ready());
  const auto init_status = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_EQ(init_status.code, icts::CTSStatusCode::kOk) << init_status.message;
  ASSERT_EQ(CTSDM.getState(), icts::CTSRunState::kInputReady);

  const auto stored_summary_before = CTSDM.getSynthesisSummary();
  auto candidate = CTSDM.cloneDesign();
  ASSERT_NE(candidate, nullptr);
  ASSERT_NE(candidate->makeClock("invalid", "missing_source_net"), nullptr);
  icts::SynthesisTraceSummary candidate_summary;
  candidate_summary.success = true;
  candidate_summary.outcome = icts::SynthesisOutcome::kFinished;
  candidate_summary.total_clocks = 1U;
  candidate_summary.successful_clocks = 1U;
  icts::DataManagerStatus commit_status;

  const auto returned_summary = icts::CommitSynthesisCandidate(CTSDM, std::move(candidate), icts::ClockLayout{}, std::move(candidate_summary), commit_status);

  EXPECT_EQ(commit_status.code, icts::DataManagerStatusCode::kCommitError);
  ASSERT_FALSE(commit_status.graph_issues.empty());
  EXPECT_EQ(commit_status.graph_issues.front().code, icts::ClockGraphIssueCode::kMissingClockSource);
  EXPECT_FALSE(returned_summary.success);
  EXPECT_EQ(returned_summary.outcome, icts::SynthesisOutcome::kFailed);
  EXPECT_EQ(returned_summary.commit_status, "rejected");
  EXPECT_EQ(CTSDM.getState(), icts::CTSRunState::kInputReady);
  EXPECT_EQ(CTSDM.getDesign().findClock("invalid", "missing_source_net"), nullptr);
  const auto& stored_summary_after = CTSDM.getSynthesisSummary();
  EXPECT_EQ(stored_summary_after.commit_status, stored_summary_before.commit_status);
  EXPECT_EQ(stored_summary_after.outcome, stored_summary_before.outcome);
  EXPECT_EQ(stored_summary_after.total_clocks, stored_summary_before.total_clocks);
  EXPECT_EQ(stored_summary_after.inserted_inst_count, stored_summary_before.inserted_inst_count);
  EXPECT_EQ(stored_summary_after.inserted_net_count, stored_summary_before.inserted_net_count);
}

TEST(CTSAPILifecycleTest, PropagatedCellSourceClosesDistantResidualPartitionOnce)
{
  const ScopedNativeClockExternalIdb external_idb("residual_partition_closure");
  ASSERT_TRUE(external_idb.ready());
  // Three distant leaves cannot share a bounded net. Exercise the real merge
  // residual closure behind an existing cell output, including its first-hop
  // budget, rather than assuming every synthesis boundary is a top-level port.
  std::ostringstream def;
  def << "VERSION 5.8 ;\nDIVIDERCHAR \"/\" ;\nBUSBITCHARS \"[]\" ;\nDESIGN residual_clock ;\n"
         "UNITS DISTANCE MICRONS 1000 ;\nDIEAREA ( 0 0 ) ( 2000000 2000000 ) ;\n";
  for (unsigned row = 0U; row < 2000U; ++row)
    def << "ROW R" << row << " LIFECYCLE_SITE 0 " << row * 1000U << " N DO 20000 BY 1 STEP 100 0 ;\n";
  def << "TRACKS X 0 DO 20001 STEP 100 LAYER M1 M2 ;\nTRACKS Y 0 DO 20001 STEP 100 LAYER M1 M2 ;\n"
         "COMPONENTS 4 ;\n- boundary_buf BUF_X1 + FIXED ( 100000 100000 ) N ;\n"
         "- sink DFF_X1 + PLACED ( 300000 200000 ) N ;\n"
         "- far_sink DFF_X1 + PLACED ( 1000000 1500000 ) N ;\n"
         "- last_sink DFF_X1 + PLACED ( 1900000 200000 ) N ;\nEND COMPONENTS\n"
         "PINS 1 ;\n- clk_in + NET input_net + DIRECTION INPUT + USE CLOCK\n"
         "+ LAYER M1 ( -45 -45 ) ( 55 55 ) + PLACED ( 100100 99500 ) N ;\nEND PINS\n"
         "NETS 2 ;\n- input_net ( PIN clk_in ) ( boundary_buf A ) + USE CLOCK ;\n"
         "- clk_net ( boundary_buf Y ) ( sink CLK ) ( far_sink CLK ) ( last_sink CLK ) + USE CLOCK ;\nEND NETS\nEND DESIGN\n";
  const auto def_path = external_idb.workDir().parent_path() / "residual.def";
  ASSERT_TRUE(WriteTextFile(def_path, def.str()));
  ASSERT_TRUE(dmInst->readDef(def_path.string()));
  for (const auto* name : {"sink", "far_sink", "last_sink"}) {
    auto* inst = dmInst->get_idb_design()->get_instance_list()->find_instance(name);
    ASSERT_NE(inst, nullptr);
    inst->set_as_flip_flop_flag();
  }
  ASSERT_EQ(icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string()).code, icts::CTSStatusCode::kOk);
  CTSDM.getConfig().set_max_cap(0.04);
  const auto synthesis = icts::Synthesis::run();
  ASSERT_TRUE(synthesis.success) << synthesis.failure_reason;
  EXPECT_EQ(synthesis.commit_status, "committed");
  EXPECT_GT(synthesis.inserted_inst_count, 3U);
  EXPECT_TRUE(CTSDM.getDesign().rebuildClockDAG());
  auto* clock = CTSDM.getDesign().findClock("native_clk", "clk_net");
  ASSERT_NE(clock, nullptr);
  EXPECT_EQ(clock->get_loads().size(), 3U);
  const auto timing = CTSDM.getClockTimingContext("native_clk", "clk_net");
  if (!timing.has_value()) {
    FAIL() << "Expected the residual tree's complete timing context.";
  }
  const auto graph = CTSDM.getFastSTA().collectClockGraph(*timing);
  if (!graph.has_value()) {
    FAIL() << "Expected the residual tree's complete clock graph.";
  }
  EXPECT_TRUE(graph->timing_available);
}

TEST(CTSAPILifecycleTest, NativeNonNoOpFlowConvergesPlannedCommittedWrittenAndEvaluatedCounts)
{
  const ScopedNativeClockExternalIdb external_idb("native_non_no_op");
  ASSERT_TRUE(external_idb.ready());
  const auto init_status = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_EQ(init_status.code, icts::CTSStatusCode::kOk) << init_status.message;
  ASSERT_EQ(CTSDM.getState(), icts::CTSRunState::kInputReady);
  ASSERT_EQ(CTSDM.getDesign().get_clocks().size(), 1U);
  auto& fast_sta = CTSDM.getFastSTA();
  const auto initial_timing = CTSDM.getClockTimingContext("native_clk", "clk_net");
  if (!initial_timing.has_value()) {
    FAIL() << "Expected initial_timing to have a value.";
  }
  const auto initial_graph = fast_sta.collectClockGraph(*initial_timing);
  if (!initial_graph.has_value()) {
    FAIL() << "Expected initial clock graph.";
  }
  EXPECT_TRUE(initial_graph->timing_available);

  auto* input_clock = CTSDM.getDesign().get_clocks().front();
  ASSERT_NE(input_clock, nullptr);
  EXPECT_EQ(input_clock->get_clock_name(), "native_clk");
  ASSERT_EQ(input_clock->get_loads().size(), 3U);
  EXPECT_TRUE(input_clock->get_propagation_arcs().empty());
  auto* boundary_buf = CTSDM.getDesign().findInst("boundary_buf");
  auto* boundary_inv = CTSDM.getDesign().findInst("boundary_inv");
  ASSERT_NE(boundary_buf, nullptr);
  ASSERT_NE(boundary_inv, nullptr);
  EXPECT_TRUE(boundary_buf->is_buffer());
  EXPECT_TRUE(boundary_inv->is_inverter());
  EXPECT_EQ(input_clock->findPropagationArc(boundary_buf), nullptr);
  EXPECT_EQ(input_clock->findPropagationArc(boundary_inv), nullptr);
  ASSERT_NE(input_clock->get_clock_source(), nullptr);
  const std::size_t input_inst_count = CTSDM.getDesign().get_insts().size();
  const std::size_t input_net_count = CTSDM.getDesign().get_nets().size();

  const auto synthesis = icts::Synthesis::run();
  ASSERT_TRUE(synthesis.success) << synthesis.failure_reason;
  EXPECT_EQ(synthesis.outcome, icts::SynthesisOutcome::kFinished);
  EXPECT_EQ(synthesis.commit_status, "committed");
  ASSERT_EQ(CTSDM.getState(), icts::CTSRunState::kSynthesisCommitted);
  EXPECT_GT(synthesis.inserted_inst_count, 0U);
  EXPECT_GT(synthesis.inserted_net_count, 0U);
  EXPECT_EQ(CTSDM.getDesign().get_insts().size(), input_inst_count + synthesis.inserted_inst_count);
  EXPECT_EQ(CTSDM.getDesign().get_nets().size(), input_net_count + synthesis.inserted_net_count);
  auto* committed_clock = CTSDM.getDesign().findClock("native_clk", "clk_net");
  ASSERT_NE(committed_clock, nullptr);
  EXPECT_EQ(committed_clock->findPropagationArc(CTSDM.getDesign().findInst("boundary_buf")), nullptr);
  EXPECT_EQ(committed_clock->findPropagationArc(CTSDM.getDesign().findInst("boundary_inv")), nullptr);
  EXPECT_TRUE(CTSDM.getDesign().rebuildClockDAG());

  const auto synthesized_timing = CTSDM.getClockTimingContext("native_clk", "clk_net");
  if (!synthesized_timing.has_value()) {
    FAIL() << "Expected synthesized_timing to have a value.";
  }
  EXPECT_NE(synthesized_timing, initial_timing);
  EXPECT_FALSE(fast_sta.collectClockGraph(*initial_timing).has_value());
  const auto synthesized_graph = fast_sta.collectClockGraph(*synthesized_timing);
  if (!synthesized_graph.has_value()) {
    FAIL() << "Expected synthesized_graph to have a value.";
    return;
  }
  EXPECT_TRUE(synthesized_graph->timing_available);
  EXPECT_FALSE(synthesized_graph->nodes.empty());

  // The CTS wrapper retains the builder-owned layout. Detach the data
  // manager's layout service for replay at the commit boundary.
  const auto capture_dir = external_idb.workDir() / "replay";
  std::filesystem::create_directories(capture_dir);
  const auto instantiation = [&] {
    const ScopedReplayCapture capture(capture_dir.c_str());
    auto* lef_service = dmInst->get_idb_lef_service();
    dmInst->set_idb_lef_service(nullptr);
    const auto result = icts::Instantiation::run();
    dmInst->set_idb_lef_service(lef_service);
    return result;
  }();
  EXPECT_TRUE(std::filesystem::exists(capture_dir / "error.json"));
  ASSERT_TRUE(instantiation.success) << instantiation.failure_reason;
  EXPECT_EQ(instantiation.inserted_inst_count, synthesis.inserted_inst_count);
  EXPECT_EQ(instantiation.inserted_net_count, synthesis.inserted_net_count);
  ASSERT_EQ(CTSDM.getState(), icts::CTSRunState::kInstantiationCommitted);

  const auto evaluation = icts::Evaluation::run();
  ASSERT_TRUE(evaluation.summary.evaluation_ready);
  ASSERT_EQ(CTSDM.getState(), icts::CTSRunState::kEvaluationCommitted);
  EXPECT_EQ(static_cast<std::size_t>(evaluation.output.state.summary.final_clock_buffer_count), synthesis.inserted_inst_count);
  EXPECT_EQ(static_cast<std::size_t>(evaluation.output.state.summary.clock_member_buffer_count), synthesis.inserted_inst_count);

  const auto report_status = icts::CTSAPI::report(external_idb.reportDir().string());
  EXPECT_EQ(report_status.code, icts::CTSStatusCode::kOk) << report_status.message;
  EXPECT_TRUE(std::filesystem::exists(external_idb.reportDir() / "statistics" / "wirelength.rpt"));
}

TEST(CTSAPILifecycleTest, MissingPhysicalRowsRejectSynthesisDraftWithoutPublishingOrReplacingInputTiming)
{
  const ScopedNativeClockExternalIdb external_idb("missing_physical_rows");
  ASSERT_TRUE(external_idb.ready());
  const auto initialized = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_EQ(initialized.code, icts::CTSStatusCode::kOk) << initialized.message;
  const auto* original_design = &CTSDM.getDesign();
  const auto original_context = CTSDM.getClockTimingContext("native_clk", "clk_net");
  const auto original_objects = dmInst->get_idb_design()->get_instance_list()->get_instance_list();
  ASSERT_EQ(CTSDM.getState(), icts::CTSRunState::kInputReady);
  dmInst->get_idb_layout()->get_rows()->reset();
  const auto capture_dir = external_idb.workDir() / "replay";
  const ScopedReplayCapture capture(capture_dir.c_str());
  const auto status = icts::CTSAPI::runCTS();
  EXPECT_EQ(status.code, icts::CTSStatusCode::kFlowError);
  // Merge construction now validates placement before a draft reaches commit.
  EXPECT_TRUE(status.message.starts_with("CTS synthesis failed: no_clock_tree_built (")) << status.message;
  ExpectReplayPhases(capture_dir, {"cts_start"});
  EXPECT_EQ(CTSDM.getState(), icts::CTSRunState::kInputReady);
  EXPECT_EQ(&CTSDM.getDesign(), original_design);
  EXPECT_EQ(CTSDM.getClockTimingContext("native_clk", "clk_net"), original_context);
  EXPECT_FALSE(CTSDM.getClockLayout().isSynthesisComplete());
  EXPECT_EQ(dmInst->get_idb_design()->get_instance_list()->get_instance_list(), original_objects);
}

TEST(CTSAPILifecycleTest, TimingDrivenConstructionRetainsNecessaryRepeatersWithinElectricalLimits)
{
  // Equal pin loads at unequal physical distances, with the ordinary fixture
  // technology unchanged. The long source runs need electrical re-driving.
  // Stage counts of different branches are not compared: buffer depth is not
  // a timing quantity, and neither equal nor unequal depth is a requirement.
  const std::vector<icts::Point<int>> positions{{1000, 1000}, {500000, 300000}, {1700000, 1600000}};
  const ScopedNativeClockExternalIdb external_idb("unequal_physical_clock", false, positions);
  ASSERT_TRUE(external_idb.ready());
  const auto initialized = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_EQ(initialized.code, icts::CTSStatusCode::kOk) << initialized.message;
  auto& config = CTSDM.getConfig();
  config.set_max_fanout(3U);
  config.set_max_cap(0.04);
  const auto synthesis = icts::Synthesis::run();
  ASSERT_TRUE(synthesis.success) << synthesis.failure_reason;
  const auto& design = CTSDM.getDesign();
  const auto* clock = design.findClock("native_clk", "clk_net");
  ASSERT_NE(clock, nullptr);
  std::vector<std::size_t> stages;
  for (std::size_t index = 0U; index < positions.size(); ++index) {
    const auto name = index == 0U ? std::string{"sink"} : "timing_sink_" + std::to_string(index);
    const auto* pin = design.findPin(name + "/CLK");
    ASSERT_NE(pin, nullptr);
    const auto* net = pin->get_net();
    std::unordered_set<const icts::Net*> visited;
    std::size_t count = 0U;
    while (net != clock->get_clock_source_net()) {
      ASSERT_NE(net, nullptr);
      ASSERT_TRUE(visited.insert(net).second);
      const auto* driver = net->get_driver();
      ASSERT_NE(driver, nullptr);
      const auto* arc = clock->findPropagationArc(driver->get_inst());
      ASSERT_NE(arc, nullptr);
      ASSERT_NE(arc->input_pin, nullptr);
      ++count;
      net = arc->input_pin->get_net();
    }
    stages.push_back(count);
  }
  EXPECT_GT(std::ranges::max(stages), 1U);
  auto& sta = CTSDM.getFastSTA();
  const auto context = CTSDM.getClockTimingContext("native_clk", "clk_net");
  if (!context.has_value()) {
    ADD_FAILURE() << "Expected the committed clock context";
    return;
  }
  const auto id = *context;
  const auto scope = sta.queryClockElectricalScope(id);
  if (!scope.has_value()) {
    ADD_FAILURE() << "Expected the complete clock electrical scope";
    return;
  }
  for (const auto net : scope->net_ids) {
    const auto cap = sta.queryCapStatus(id, net);
    const auto fanout = sta.queryFanoutStatus(id, net);
    if (!cap.has_value() || !fanout.has_value()) {
      ADD_FAILURE() << "Expected cap and fanout status for every physical clock net";
      return;
    }
    EXPECT_FALSE(cap->violated) << cap->net_name;
    EXPECT_FALSE(fanout->violated);
  }
  for (const auto node : scope->node_ids) {
    const auto slew = sta.querySlewStatus(id, node);
    if (!slew.has_value()) {
      ADD_FAILURE() << "Expected slew status for every physical clock node";
      return;
    }
    EXPECT_FALSE(slew->violated);
  }
}

namespace {

auto queryClockNetCapStatus(std::string_view clock_name, std::string_view net_name) -> std::optional<icts::FastStaCapStatus>
{
  const auto context = CTSDM.getClockTimingContext(std::string(clock_name), std::string(net_name));
  if (!context.has_value()) {
    return std::nullopt;
  }
  const auto& sta = CTSDM.getFastSTA();
  const auto scope = sta.queryClockElectricalScope(*context);
  if (!scope.has_value()) {
    return std::nullopt;
  }
  for (const auto net_id : scope->net_ids) {
    if (const auto cap = sta.queryCapStatus(*context, net_id); cap.has_value() && cap->net_name == net_name) {
      return cap;
    }
  }
  return std::nullopt;
}

}  // namespace

TEST(CTSAPILifecycleTest, PrimaryClockPortAllowsLightMultiEntryWithinCalibratedCapBudget)
{
  const std::vector<icts::Point<int>> positions{{2000, 2000}, {2500, 2000}, {3000, 2000}, {8000, 2000}, {8500, 2000}, {9000, 2000}};
  const ScopedNativeClockExternalIdb external_idb("primary_clock_entry", false, positions);
  ASSERT_TRUE(external_idb.ready());
  const auto init = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_TRUE(init.ok()) << init.message;
  CTSDM.getConfig().set_max_fanout(3U);

  const auto status = icts::CTSAPI::runCTS();
  ASSERT_TRUE(status.ok()) << status.message;
  ASSERT_TRUE(CTSDM.getOptimizationSummary().success);
  const auto* clock = CTSDM.getDesign().findClock("native_clk", "clk_net");
  ASSERT_NE(clock, nullptr);
  EXPECT_EQ(clock->get_loads().size(), positions.size());
  const auto* root = clock->get_clock_source_net();
  ASSERT_NE(root, nullptr);
  ASSERT_NE(root->get_driver(), nullptr);
  EXPECT_TRUE(root->get_driver()->is_io());
  EXPECT_EQ(root->get_driver()->get_inst(), nullptr);
  ASSERT_FALSE(root->get_loads().empty());
  EXPECT_LE(root->get_loads().size(), 3U);
  for (const auto* load : root->get_loads()) {
    const auto* entry = clock->findPropagationArc(load);
    ASSERT_NE(entry, nullptr);
    EXPECT_EQ(entry->input_pin, load);
    EXPECT_EQ(entry->origin, icts::ClockPropagationOrigin::kSynthesized);
    EXPECT_EQ(entry->kind, icts::ClockPropagationKind::kBuffer);
  }
  const auto root_cap = queryClockNetCapStatus("native_clk", "clk_net");
  if (!root_cap.has_value()) {
    FAIL() << "Expected root_cap to be available";
  }
  EXPECT_LE(root_cap->load_cap_pf, 1.0 / 3.0 + 1e-6);

  auto* committed_root = dmInst->get_idb_design()->get_net_list()->find_net("clk_net");
  ASSERT_NE(committed_root, nullptr);
  EXPECT_EQ(committed_root->get_instance_pin_list()->get_pin_list().size(), root->get_loads().size());
}

TEST(CTSAPILifecycleTest, PrimaryClockPortEnforcesCalibratedCapBudgetThroughOptimization)
{
  const std::vector<icts::Point<int>> positions{
      {2000, 2000},  {2500, 2000},  {3000, 2000},  {6000, 2000},  {6500, 2000},  {7000, 2000},
      {10000, 2000}, {10500, 2000}, {11000, 2000}, {14000, 2000}, {14500, 2000}, {15000, 2000},
  };
  {
    const ScopedNativeClockExternalIdb external_idb("primary_clock_budget", false, positions);
    ASSERT_TRUE(external_idb.ready());
    const auto init = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
    ASSERT_TRUE(init.ok()) << init.message;
    CTSDM.getConfig().set_max_fanout(4U);
    CTSDM.getConfig().set_max_cap(0.06);

    const auto status = icts::CTSAPI::runCTS();
    ASSERT_TRUE(status.ok()) << status.message;
    ASSERT_TRUE(CTSDM.getOptimizationSummary().success);
    const auto* clock = CTSDM.getDesign().findClock("native_clk", "clk_net");
    ASSERT_NE(clock, nullptr);
    const auto* root = clock->get_clock_source_net();
    ASSERT_NE(root, nullptr);
    // 4 leaf clusters would be >= 0.04 pF (> 0.02 pF port budget, though < 0.06 max_cap);
    // both synthesis and optimization must preserve a bounded entry capacitance <= 0.02 pF.
    EXPECT_LE(root->get_loads().size(), 2U);
    const auto root_cap = queryClockNetCapStatus("native_clk", "clk_net");
    if (!root_cap.has_value()) {
      FAIL() << "Expected root_cap to be available";
    }
    EXPECT_LE(root_cap->load_cap_pf, 0.02 + 1e-6);
  }
  {
    const ScopedNativeClockExternalIdb external_idb("primary_clock_explicit_sdc_cap", false, positions);
    ASSERT_TRUE(external_idb.ready());
    {
      std::ofstream sdc_append(external_idb.configPath().parent_path() / "native.sdc", std::ios::app);
      ASSERT_TRUE(sdc_append.is_open());
      sdc_append << "set_max_capacitance 0.05 [get_ports clk_in]\n";
    }
    const auto init = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
    ASSERT_TRUE(init.ok()) << init.message;
    CTSDM.getConfig().set_max_fanout(4U);
    CTSDM.getConfig().set_max_cap(0.06);

    const auto status = icts::CTSAPI::runCTS();
    ASSERT_TRUE(status.ok()) << status.message;
    ASSERT_TRUE(CTSDM.getOptimizationSummary().success);
    const auto* clock = CTSDM.getDesign().findClock("native_clk", "clk_net");
    ASSERT_NE(clock, nullptr);
    const auto* root = clock->get_clock_source_net();
    ASSERT_NE(root, nullptr);
    const auto root_cap = queryClockNetCapStatus("native_clk", "clk_net");
    if (!root_cap.has_value()) {
      FAIL() << "Expected root_cap to be available";
    }
    EXPECT_GT(root->get_loads().size(), 2U);
    EXPECT_GT(root_cap->load_cap_pf, 0.02);
    EXPECT_LE(root_cap->load_cap_pf, 0.05 + 1e-6);
  }
}

TEST(CTSAPILifecycleTest, SameClockPartialTracedTopologySynthesizesOnlyExplicitFrontierAndRepeatsSafely)
{
  const ScopedNativeClockExternalIdb external_idb("partial_traced_frontier");
  ASSERT_TRUE(external_idb.ready());
  const auto init_status = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_EQ(init_status.code, icts::CTSStatusCode::kOk) << init_status.message;

  auto& input_design = CTSDM.getDesign();
  auto* input_clock = input_design.findClock("native_clk", "clk_net");
  auto* input_buffer = input_design.findInst("boundary_buf");
  auto* input_pin = input_design.findPin("boundary_buf/A");
  auto* output_pin = input_design.findPin("boundary_buf/Y");
  auto* boundary_pin = input_design.findPin("boundary_inv/A");
  auto* sink_pin = input_design.findPin("sink/CLK");
  auto* leaf_net = input_design.findNet("traced_leaf");
  ASSERT_NE(input_clock, nullptr);
  ASSERT_NE(input_buffer, nullptr);
  ASSERT_NE(input_pin, nullptr);
  ASSERT_NE(output_pin, nullptr);
  ASSERT_NE(boundary_pin, nullptr);
  ASSERT_NE(sink_pin, nullptr);
  ASSERT_NE(leaf_net, nullptr);
  auto* source_net = input_clock->get_clock_source_net();
  ASSERT_NE(source_net, nullptr);
  ASSERT_NE(input_clock->get_clock_source(), nullptr);
  const auto* input_arc = input_clock->findPropagationArc(input_buffer);
  ASSERT_NE(input_arc, nullptr);
  EXPECT_EQ(input_arc->input_pin, input_pin);
  EXPECT_EQ(input_arc->output_pin, output_pin);
  EXPECT_EQ(input_arc->origin, icts::ClockPropagationOrigin::kTracedInput);
  EXPECT_EQ(input_clock->findPropagationArc(boundary_pin->get_inst()), nullptr);
  ASSERT_EQ(source_net->get_loads().size(), 2U);
  ASSERT_EQ(leaf_net->get_loads().size(), 13U);
  ASSERT_EQ(input_clock->get_loads().size(), 14U);
  const auto input_inst_count = input_design.get_insts().size();
  const auto input_net_count = input_design.get_nets().size();
  const auto input_frontier = icts::ClockNetlistOps::deriveSynthesisFrontier(*input_clock, 0U);
  ASSERT_TRUE(input_frontier.hasTracedTopology());
  ASSERT_EQ(input_frontier.top_level_traced_inputs, std::vector<icts::Pin*>({input_pin}));
  ASSERT_EQ(input_frontier.uncovered_terminal_loads, std::vector<icts::Pin*>({boundary_pin}));
  EXPECT_EQ(input_frontier.pins.size(), 2U);
  ASSERT_TRUE(input_design.rebuildClockDAG());

  const auto synthesis = icts::Synthesis::run();
  ASSERT_TRUE(synthesis.success) << synthesis.failure_reason;
  EXPECT_EQ(synthesis.outcome, icts::SynthesisOutcome::kFinished);
  EXPECT_EQ(synthesis.commit_status, "committed");
  EXPECT_EQ(synthesis.total_clocks, 1U);
  EXPECT_EQ(synthesis.successful_clocks, 1U);
  EXPECT_EQ(synthesis.regular_sinks, 14U);
  EXPECT_EQ(synthesis.hard_macro_sinks, 0U);
  EXPECT_EQ(synthesis.total_sink_domains, 1U);
  EXPECT_GT(synthesis.inserted_inst_count, 0U);
  EXPECT_GT(synthesis.inserted_net_count, 0U);

  auto& committed_design = CTSDM.getDesign();
  auto* committed_clock = committed_design.findClock("native_clk", "clk_net");
  auto* committed_buffer = committed_design.findInst("boundary_buf");
  auto* committed_leaf_net = committed_design.findNet("traced_leaf");
  auto* committed_sink_pin = committed_design.findPin("sink/CLK");
  auto* committed_boundary_pin = committed_design.findPin("boundary_inv/A");
  ASSERT_NE(committed_clock, nullptr);
  ASSERT_NE(committed_buffer, nullptr);
  ASSERT_NE(committed_leaf_net, nullptr);
  ASSERT_NE(committed_sink_pin, nullptr);
  ASSERT_NE(committed_boundary_pin, nullptr);
  const auto* committed_arc = committed_clock->findPropagationArc(committed_buffer);
  ASSERT_NE(committed_arc, nullptr);
  EXPECT_EQ(committed_arc->origin, icts::ClockPropagationOrigin::kTracedInput);
  EXPECT_EQ(committed_arc->path_buffer_weight, 1);
  EXPECT_EQ(committed_arc->input_pin->get_name(), "A");
  EXPECT_EQ(committed_arc->output_pin->get_name(), "Y");
  const auto* committed_root = committed_clock->get_clock_source_net();
  ASSERT_NE(committed_root, nullptr);
  EXPECT_EQ(committed_root->get_loads().size(), 2U);
  EXPECT_EQ(committed_arc->input_pin->get_net(), committed_root);
  EXPECT_EQ(committed_leaf_net->get_driver(), committed_arc->output_pin);
  ASSERT_EQ(committed_leaf_net->get_loads().size(), 13U);
  EXPECT_NE(std::ranges::find(committed_leaf_net->get_loads(), committed_sink_pin), committed_leaf_net->get_loads().end());
  EXPECT_EQ(committed_sink_pin->get_net(), committed_leaf_net);
  for (std::size_t sink_index = 1U; sink_index < 13U; ++sink_index) {
    auto* traced_sink_pin = committed_design.findPin("traced_sink_" + std::to_string(sink_index) + "/CLK");
    ASSERT_NE(traced_sink_pin, nullptr);
    EXPECT_EQ(traced_sink_pin->get_net(), committed_leaf_net);
    EXPECT_NE(std::ranges::find(committed_clock->get_loads(), traced_sink_pin), committed_clock->get_loads().end());
  }
  std::size_t synthesized_arc_count = 0U;
  for (const auto& arc : committed_clock->get_propagation_arcs()) {
    synthesized_arc_count += static_cast<std::size_t>(arc.origin == icts::ClockPropagationOrigin::kSynthesized);
  }
  EXPECT_EQ(synthesized_arc_count, synthesis.inserted_inst_count);
  EXPECT_EQ(committed_clock->get_loads().size(), 14U);
  EXPECT_NE(std::ranges::find(committed_clock->get_loads(), committed_sink_pin), committed_clock->get_loads().end());
  EXPECT_NE(std::ranges::find(committed_clock->get_loads(), committed_boundary_pin), committed_clock->get_loads().end());
  EXPECT_EQ(std::ranges::find(committed_clock->get_loads(), committed_arc->input_pin), committed_clock->get_loads().end());
  ASSERT_TRUE(committed_design.rebuildClockDAG());
  EXPECT_GT(committed_design.get_clock_dag().reachableNets(committed_clock).size(), 2U);
  const auto path_stats = committed_design.get_clock_dag().pathBufferStats(committed_clock);
  EXPECT_TRUE(path_stats.available);
  // Both branches carry a single buffer: the traced leaf keeps its pre-existing buffer,
  // and the single-sink domain adds only its root buffer (a direct-wire segment).
  EXPECT_EQ(path_stats.min_buffer_count, 1);
  EXPECT_EQ(path_stats.max_buffer_count, 1);
  EXPECT_EQ(path_stats.ff_sink_terminal_count, 13U);
  EXPECT_EQ(committed_clock->findPropagationArc(committed_design.findInst("boundary_inv")), nullptr);
  EXPECT_EQ(CTSDM.getClockLayout().findInst(0U, "boundary_buf"), nullptr);
  const auto* boundary_layout = CTSDM.getClockLayout().findInst(0U, "boundary_inv");
  const auto* traced_sink_layout = CTSDM.getClockLayout().findInst(0U, "traced_sink_1");
  ASSERT_NE(boundary_layout, nullptr);
  ASSERT_NE(traced_sink_layout, nullptr);
  EXPECT_EQ(boundary_layout->role, icts::LayoutInstRole::kClockLoad);
  EXPECT_EQ(traced_sink_layout->role, icts::LayoutInstRole::kClockLoad);
  EXPECT_EQ(committed_design.get_insts().size(), input_inst_count + synthesis.inserted_inst_count);
  EXPECT_EQ(committed_design.get_nets().size(), input_net_count + synthesis.inserted_net_count);

  const auto first_inst_count = committed_design.get_insts().size();
  const auto first_net_count = committed_design.get_nets().size();
  const auto repeated_synthesis = icts::Synthesis::run();
  ASSERT_TRUE(repeated_synthesis.success) << repeated_synthesis.failure_reason;
  EXPECT_EQ(repeated_synthesis.commit_status, "committed");
  EXPECT_EQ(CTSDM.getState(), icts::CTSRunState::kSynthesisCommitted);
  EXPECT_EQ(repeated_synthesis.inserted_inst_count, synthesis.inserted_inst_count);
  EXPECT_EQ(repeated_synthesis.inserted_net_count, synthesis.inserted_net_count);
  EXPECT_EQ(CTSDM.getDesign().get_insts().size(), first_inst_count);
  EXPECT_EQ(CTSDM.getDesign().get_nets().size(), first_net_count);
  auto* repeated_clock = CTSDM.getDesign().findClock("native_clk", "clk_net");
  ASSERT_NE(repeated_clock, nullptr);
  ASSERT_TRUE(CTSDM.getDesign().rebuildClockDAG());
  const auto* repeated_traced_arc = repeated_clock->findPropagationArc(CTSDM.getDesign().findInst("boundary_buf"));
  ASSERT_NE(repeated_traced_arc, nullptr);
  EXPECT_EQ(repeated_traced_arc->origin, icts::ClockPropagationOrigin::kTracedInput);
  EXPECT_EQ(repeated_traced_arc->path_buffer_weight, 1);
  const auto exact_input_cap_pf = CTSDM.getWrapper().queryPinCapacitance(repeated_traced_arc->input_pin);
  if (!exact_input_cap_pf.has_value()) {
    FAIL() << "Expected exact_input_cap_pf to have a value.";
  }
  EXPECT_DOUBLE_EQ(exact_input_cap_pf.value_or(-1.0), 0.01);
  EXPECT_FALSE(CTSDM.getWrapper().queryPinCapacitance(repeated_traced_arc->output_pin).has_value());
  icts::Qor exact_arc_statistics;
  const auto exact_arc_metric_status
      = icts::qor_evaluation::AccumulateInstStatistics(CTSDM.getWrapper(), *repeated_traced_arc->inst, repeated_traced_arc, exact_arc_statistics);
  EXPECT_TRUE(exact_arc_metric_status.ok());
  const auto exact_buffer_stats = exact_arc_statistics.cell_stats.find("Buffer");
  ASSERT_NE(exact_buffer_stats, exact_arc_statistics.cell_stats.end());
  if (!exact_buffer_stats->second.total_cap_pf.has_value()) {
    FAIL() << "Expected exact_buffer_stats->second.total_cap_pf to have a value.";
  }
  EXPECT_DOUBLE_EQ(exact_buffer_stats->second.total_cap_pf.value_or(-1.0), 0.01);
  icts::Qor rejected_arc_statistics;
  const auto missing_arc_metric_status
      = icts::qor_evaluation::AccumulateInstStatistics(CTSDM.getWrapper(), *repeated_traced_arc->inst, nullptr, rejected_arc_statistics);
  EXPECT_EQ(missing_arc_metric_status.issue, icts::qor_evaluation::ClockCellMetricIssue::kMissingPropagationArc);
  auto mismatched_arc = *repeated_traced_arc;
  mismatched_arc.inst = CTSDM.getDesign().findInst("boundary_inv");
  const auto mismatched_arc_metric_status
      = icts::qor_evaluation::AccumulateInstStatistics(CTSDM.getWrapper(), *repeated_traced_arc->inst, &mismatched_arc, rejected_arc_statistics);
  EXPECT_EQ(mismatched_arc_metric_status.issue, icts::qor_evaluation::ClockCellMetricIssue::kPropagationInstMismatch);
  auto* repeated_leaf_net = CTSDM.getDesign().findNet("traced_leaf");
  auto* repeated_sink_pin = CTSDM.getDesign().findPin("sink/CLK");
  ASSERT_NE(repeated_leaf_net, nullptr);
  ASSERT_NE(repeated_sink_pin, nullptr);
  EXPECT_EQ(repeated_leaf_net->get_driver(), repeated_traced_arc->output_pin);
  ASSERT_EQ(repeated_leaf_net->get_loads().size(), 13U);
  EXPECT_NE(std::ranges::find(repeated_leaf_net->get_loads(), repeated_sink_pin), repeated_leaf_net->get_loads().end());
  for (std::size_t sink_index = 1U; sink_index < 13U; ++sink_index) {
    auto* traced_sink_pin = CTSDM.getDesign().findPin("traced_sink_" + std::to_string(sink_index) + "/CLK");
    ASSERT_NE(traced_sink_pin, nullptr);
    EXPECT_EQ(traced_sink_pin->get_net(), repeated_leaf_net);
  }

  const auto instantiation = icts::Instantiation::run();
  ASSERT_TRUE(instantiation.success) << instantiation.failure_reason;
  EXPECT_EQ(instantiation.inserted_inst_count, repeated_synthesis.inserted_inst_count);
  EXPECT_EQ(instantiation.inserted_net_count, repeated_synthesis.inserted_net_count);
  EXPECT_EQ(CTSDM.getState(), icts::CTSRunState::kInstantiationCommitted);
  const auto evaluation = icts::Evaluation::run();
  ASSERT_TRUE(evaluation.summary.evaluation_ready);
  EXPECT_EQ(CTSDM.getState(), icts::CTSRunState::kEvaluationCommitted);
  const auto expected_buffer_count = static_cast<int32_t>(repeated_synthesis.inserted_inst_count + 1U);
  EXPECT_EQ(evaluation.output.state.summary.qor_metric_status, "available");
  EXPECT_EQ(evaluation.output.state.summary.final_clock_buffer_count, expected_buffer_count);
  EXPECT_EQ(evaluation.output.state.summary.clock_member_buffer_count, expected_buffer_count);
  const auto buffer_stats = evaluation.output.state.statistics.cell_stats.find("Buffer");
  ASSERT_NE(buffer_stats, evaluation.output.state.statistics.cell_stats.end());
  EXPECT_EQ(buffer_stats->second.count, static_cast<std::size_t>(expected_buffer_count));
  if (!buffer_stats->second.total_cap_pf.has_value()) {
    FAIL() << "Expected buffer_stats->second.total_cap_pf to have a value.";
  }
  EXPECT_NEAR(buffer_stats->second.total_cap_pf.value_or(-1.0), 0.01 * static_cast<double>(expected_buffer_count), 1e-12);
  EXPECT_EQ(evaluation.output.state.summary.path_depth_metric_status, "available");
  EXPECT_EQ(evaluation.output.state.summary.clock_path_min_buffer, 1);
  EXPECT_EQ(evaluation.output.state.summary.clock_path_max_buffer, 1);
}

TEST(CTSAPILifecycleTest, PreservedTracedGeometrySupportsOptimizationAndCannotHideMissingGeneratedNets)
{
  const ScopedNativeClockExternalIdb external_idb("partial_traced_frontier");
  ASSERT_TRUE(external_idb.ready());
  ASSERT_EQ(icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string()).code, icts::CTSStatusCode::kOk);
  const auto input = CTSDM.cloneDesign();
  const auto synthesis = icts::Synthesis::run();
  ASSERT_TRUE(synthesis.success) << synthesis.failure_reason;
  const auto& design = CTSDM.getDesign();
  auto incomplete = CTSDM.getClockLayout();
  bool removed = false;
  for (auto& clock : incomplete.get_clocks()) {
    const auto missing = std::ranges::find_if(clock.nets, [&](const auto& net) -> bool { return input->findNet(net.net_name) == nullptr; });
    if (missing != clock.nets.end()) {
      clock.nets.erase(missing);
      removed = true;
      break;
    }
  }
  ASSERT_TRUE(removed);
  std::size_t missing_count = 0U;
  for (const auto& clock : incomplete.get_clocks())
    missing_count += clock.nets.size();
  const auto rejected = icts::ClockLayoutProjection::appendPreservedInputNets(incomplete, design, *input, CTSDM.getWrapper());
  EXPECT_FALSE(rejected.ok());
  EXPECT_TRUE(rejected.failure_reason.starts_with("clock_layout_generated_net_missing:"));
  std::size_t after_count = 0U;
  for (const auto& clock : incomplete.get_clocks())
    after_count += clock.nets.size();
  EXPECT_EQ(after_count, missing_count);
}

TEST(CTSAPILifecycleTest, UnshapedExternalPadBoundaryPreservesPhysicalDownstreamGeometryThroughOptimization)
{
  const ScopedNativeClockExternalIdb external_idb("unshaped_external_pad");
  ASSERT_TRUE(external_idb.ready());
  const auto initialized = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_TRUE(initialized.ok()) << initialized.message;
  const auto* source = CTSDM.getDesign().findPin("clk_in");
  const auto* pad = CTSDM.getDesign().findInst("boundary_buf");
  ASSERT_NE(source, nullptr);
  ASSERT_NE(pad, nullptr);
  const auto source_location = source->get_location();
  EXPECT_LT(source->get_location().get_x(), 0);
  EXPECT_TRUE(pad->is_io_pad());
  EXPECT_EQ(pad->get_placement_status(), icts::PlacementStatus::kFixed);
  const auto input_context = CTSDM.getClockTimingContext("native_clk", "clk_net");
  if (!input_context.has_value()) {
    FAIL() << "Expected input_context to be available";
  }
  const auto input_id = input_context.value_or(icts::kInvalidFastStaContextId);
  const auto scope = CTSDM.getFastSTA().queryClockElectricalScope(input_id);
  if (!scope.has_value()) {
    FAIL() << "Expected scope to be available";
  }
  const auto boundaries = scope.value_or(icts::FastStaClockElectricalScope{}).external_pad_boundary_net_ids;
  ASSERT_EQ(boundaries.size(), 1U);
  const auto external_cap = CTSDM.getFastSTA().queryCapStatus(input_id, boundaries.front());
  if (!external_cap.has_value()) {
    FAIL() << "Expected external_cap to be available";
  }
  const auto cap = external_cap.value_or(icts::FastStaCapStatus{});
  EXPECT_DOUBLE_EQ(cap.load_cap_pf, 2.0);
  EXPECT_DOUBLE_EQ(cap.max_cap_pf, 1.0);
  EXPECT_TRUE(cap.violated);
  const auto synthesis = icts::Synthesis::run();
  ASSERT_TRUE(synthesis.success) << synthesis.failure_reason;
  const auto synchronized = CTSDM.getClockTimingContext("native_clk", "clk_net");
  if (!synchronized.has_value()) {
    FAIL() << "Expected synchronized to be available";
  }
  const auto absolute = CheckFixtureClockElectrical(CTSDM.getFastSTA(), synchronized.value_or(icts::kInvalidFastStaContextId));
  EXPECT_TRUE(absolute.valid) << absolute.failure_reason;
  EXPECT_TRUE(absolute.legal) << absolute.failure_reason;
  EXPECT_EQ(absolute.external_pad_cap_violations, 1U);
  const auto* preserved_source = CTSDM.getDesign().findPin("clk_in");
  ASSERT_NE(preserved_source, nullptr);
  EXPECT_EQ(preserved_source->get_location(), source_location);
}

TEST(CTSAPILifecycleTest, OverlappingFixedExternalPadBoundaryPreservesPhysicalDownstreamGeometryThroughOptimization)
{
  const ScopedNativeClockExternalIdb external_idb("overlapping_fixed_external_pad");
  ASSERT_TRUE(external_idb.ready());
  const auto initialized = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_TRUE(initialized.ok()) << initialized.message;
  const auto* source = CTSDM.getDesign().findPin("clk_in");
  const auto* pad = CTSDM.getDesign().findInst("boundary_buf");
  ASSERT_NE(source, nullptr);
  ASSERT_NE(pad, nullptr);
  EXPECT_GE(source->get_location().get_x(), 0);
  EXPECT_GE(source->get_location().get_y(), 0);
  EXPECT_TRUE(pad->is_io_pad());
  EXPECT_EQ(pad->get_placement_status(), icts::PlacementStatus::kFixed);
  const auto input_context = CTSDM.getClockTimingContext("native_clk", "clk_net");
  if (!input_context.has_value()) {
    FAIL() << "Expected input_context to be available";
  }
  const auto input_id = input_context.value_or(icts::kInvalidFastStaContextId);
  const auto scope = CTSDM.getFastSTA().queryClockElectricalScope(input_id);
  if (!scope.has_value()) {
    FAIL() << "Expected scope to be available";
  }
  const auto boundaries = scope.value_or(icts::FastStaClockElectricalScope{}).external_pad_boundary_net_ids;
  ASSERT_EQ(boundaries.size(), 1U);
  const auto external_cap = CTSDM.getFastSTA().queryCapStatus(input_id, boundaries.front());
  if (!external_cap.has_value()) {
    FAIL() << "Expected external_cap to be available";
  }
  const auto cap = external_cap.value_or(icts::FastStaCapStatus{});
  EXPECT_DOUBLE_EQ(cap.load_cap_pf, 2.0);
  EXPECT_DOUBLE_EQ(cap.max_cap_pf, 1.0);
  EXPECT_TRUE(cap.violated);
  const auto synthesis = icts::Synthesis::run();
  ASSERT_TRUE(synthesis.success) << synthesis.failure_reason;
  const auto synchronized = CTSDM.getClockTimingContext("native_clk", "clk_net");
  if (!synchronized.has_value()) {
    FAIL() << "Expected synchronized to be available";
  }
  const auto absolute = CheckFixtureClockElectrical(CTSDM.getFastSTA(), synchronized.value_or(icts::kInvalidFastStaContextId));
  EXPECT_TRUE(absolute.valid) << absolute.failure_reason;
  EXPECT_TRUE(absolute.legal) << absolute.failure_reason;
  EXPECT_EQ(absolute.external_pad_cap_violations, 1U);
}

TEST(CTSAPILifecycleTest, LocatedSourcePadConnectionRemainsSubjectToStrictElectricalLimits)
{
  const ScopedNativeClockExternalIdb external_idb("located_external_pad");
  ASSERT_TRUE(external_idb.ready());
  const auto initialized = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_TRUE(initialized.ok()) << initialized.message;
  const auto context = CTSDM.getClockTimingContext("native_clk", "clk_net");
  if (!context.has_value()) {
    FAIL() << "Expected context to be available";
  }
  const auto id = context.value_or(icts::kInvalidFastStaContextId);
  const auto scope = CTSDM.getFastSTA().queryClockElectricalScope(id);
  if (!scope.has_value()) {
    FAIL() << "Expected scope to be available";
  }
  EXPECT_TRUE(scope.value_or(icts::FastStaClockElectricalScope{}).external_pad_boundary_net_ids.empty());
  const auto absolute = CheckFixtureClockElectrical(CTSDM.getFastSTA(), id);
  EXPECT_TRUE(absolute.valid) << absolute.failure_reason;
  EXPECT_FALSE(absolute.legal);
  EXPECT_EQ(absolute.external_pad_cap_violations, 0U);
  EXPECT_TRUE(absolute.failure_reason.starts_with("absolute_clock_cap_slew_or_fanout_violation:"));
  EXPECT_NE(absolute.failure_reason.find("cap_net=clk_net"), std::string::npos);
}

TEST(CTSAPILifecycleTest, DeclarationOnlyClockRetainsElectricalFactsWithoutTakingOwnershipOfTheMaterializedTree)
{
  const ScopedNativeClockExternalIdb external_idb("two_clock_declaration_only");
  ASSERT_TRUE(external_idb.ready());
  const auto initialized = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_TRUE(initialized.ok()) << initialized.message;
  ASSERT_EQ(CTSDM.getDesign().get_clocks().size(), 1U);
  const auto declaration = CTSDM.getClockTimingContext("aux_clk", "");
  if (!declaration.has_value()) {
    FAIL() << "Expected declaration to be available";
  }
  const auto context = declaration.value_or(icts::kInvalidFastStaContextId);
  const auto scope = CTSDM.getFastSTA().queryClockElectricalScope(context);
  if (!scope.has_value()) {
    FAIL() << "Expected scope to be available";
  }
  const auto facts = scope.value_or(icts::FastStaClockElectricalScope{});
  EXPECT_TRUE(facts.net_ids.empty());
  EXPECT_TRUE(facts.node_ids.empty());
  EXPECT_FALSE(CTSDM.getFastSTA().collectClockGraph(context).has_value());
  ASSERT_EQ(facts.declaration_only_net_ids.size(), 1U);
  const auto cap = CTSDM.getFastSTA().queryCapStatus(context, facts.declaration_only_net_ids.front());
  if (!cap.has_value()) {
    FAIL() << "Expected cap to be available";
  }
  const auto load = cap.value_or(icts::FastStaCapStatus{});
  EXPECT_EQ(load.net_name, "aux_net");
  EXPECT_GT(load.load_cap_pf, 2.0);
  EXPECT_DOUBLE_EQ(load.max_cap_pf, 1.0);
  EXPECT_TRUE(load.violated);
  const auto unclaimed = CheckFixtureClockElectrical(CTSDM.getFastSTA(), context);
  EXPECT_FALSE(unclaimed.valid);
  EXPECT_FALSE(unclaimed.legal);
  const auto synthesis = icts::Synthesis::run();
  ASSERT_TRUE(synthesis.success) << synthesis.failure_reason;
}

TEST(CTSAPILifecycleTest, FullyCoveredTracedTopologyRemainsZeroInsertionAcrossRepeatedSynthesis)
{
  const ScopedNativeClockExternalIdb external_idb("fully_covered_traced");
  ASSERT_TRUE(external_idb.ready());
  const auto init_status = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_EQ(init_status.code, icts::CTSStatusCode::kOk) << init_status.message;

  auto& input_design = CTSDM.getDesign();
  auto* input_clock = input_design.findClock("native_clk", "clk_net");
  auto* input_buffer = input_design.findInst("boundary_buf");
  auto* input_pin = input_design.findPin("boundary_buf/A");
  auto* sink_pin = input_design.findPin("sink/CLK");
  ASSERT_NE(input_clock, nullptr);
  ASSERT_NE(input_buffer, nullptr);
  ASSERT_NE(input_pin, nullptr);
  ASSERT_NE(sink_pin, nullptr);
  auto* source_net = input_clock->get_clock_source_net();
  ASSERT_NE(source_net, nullptr);
  auto* output_pin = input_design.findPin("boundary_buf/Y");
  ASSERT_NE(output_pin, nullptr);
  auto* leaf_net = input_design.findNet("fully_covered_leaf");
  ASSERT_NE(leaf_net, nullptr);
  EXPECT_EQ(source_net->get_loads(), std::vector<icts::Pin*>({input_pin}));
  EXPECT_EQ(leaf_net->get_driver(), output_pin);
  EXPECT_EQ(leaf_net->get_loads(), std::vector<icts::Pin*>({sink_pin}));
  ASSERT_NE(input_clock->findPropagationArc(input_buffer), nullptr);
  ASSERT_TRUE(input_design.rebuildClockDAG());
  const auto input_inst_count = input_design.get_insts().size();
  const auto input_net_count = input_design.get_nets().size();

  const auto capture_dir = external_idb.workDir() / "replay";
  const ScopedReplayCapture capture(capture_dir.c_str());
  const auto first = icts::Synthesis::run();
  ASSERT_TRUE(first.success) << first.failure_reason;
  EXPECT_EQ(first.inserted_inst_count, 0U);
  EXPECT_EQ(first.inserted_net_count, 0U);
  EXPECT_EQ(first.commit_status, "committed");
  const auto second = icts::Synthesis::run();
  ASSERT_TRUE(second.success) << second.failure_reason;
  EXPECT_EQ(second.inserted_inst_count, 0U);
  EXPECT_EQ(second.inserted_net_count, 0U);
  EXPECT_EQ(second.commit_status, "committed");
  EXPECT_EQ(CTSDM.getDesign().get_insts().size(), input_inst_count);
  EXPECT_EQ(CTSDM.getDesign().get_nets().size(), input_net_count);
  auto* committed_clock = CTSDM.getDesign().findClock("native_clk", "clk_net");
  ASSERT_NE(committed_clock, nullptr);
  ASSERT_EQ(committed_clock->get_propagation_arcs().size(), 1U);
  EXPECT_EQ(committed_clock->get_propagation_arcs().front().origin, icts::ClockPropagationOrigin::kTracedInput);
  EXPECT_NE(CTSDM.getDesign().findNet("fully_covered_leaf"), nullptr);
  ASSERT_TRUE(CTSDM.getDesign().rebuildClockDAG());
  EXPECT_FALSE(std::filesystem::exists(capture_dir));
}

TEST(CTSAPILifecycleTest, SynthesisCallbackRunsAfterLegalizationBeforeOptimizationAndPublication)
{
  const ScopedNativeClockExternalIdb external_idb("fully_covered_traced");
  ASSERT_TRUE(external_idb.ready());
  const auto init = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_TRUE(init.ok()) << init.message;
  const auto log_path = external_idb.workDir() / "synthesis_boundary.log";
  CTSLOG.openLogFileStream(log_path.string());
  const auto optimizer_report = std::filesystem::path(CTSDM.getConfig().get_statistics_dir()) / "clock_initial_capacitance.tsv";
  unsigned int callbacks = 0;
  const auto synthesis = icts::Synthesis::run([&] {
    ++callbacks;
    std::ifstream stream(log_path);
    const std::string log((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    EXPECT_NE(log.find("CTS synthesis legalization:"), std::string::npos);
    EXPECT_EQ(log.find("Unified optimization library margins:"), std::string::npos);
    EXPECT_FALSE(std::filesystem::exists(optimizer_report));
    EXPECT_EQ(CTSDM.getState(), icts::CTSRunState::kInputReady);
  });
  ASSERT_TRUE(synthesis.success) << synthesis.failure_reason;
  EXPECT_EQ(callbacks, 1U);
  EXPECT_TRUE(std::filesystem::exists(optimizer_report));
  EXPECT_EQ(CTSDM.getState(), icts::CTSRunState::kSynthesisCommitted);
}

TEST(CTSAPILifecycleTest, ReplayCapturesPublishedZeroEditOptimization)
{
  const ScopedNativeClockExternalIdb external_idb("fully_covered_traced");
  ASSERT_TRUE(external_idb.ready());
  const auto init = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_TRUE(init.ok()) << init.message;
  const auto capture_dir = external_idb.workDir() / "replay";
  const ScopedReplayCapture capture(capture_dir.c_str());
  const auto status = icts::CTSAPI::runCTS();
  ASSERT_EQ(status.code, icts::CTSStatusCode::kOk) << status.message;
  ASSERT_TRUE(CTSDM.getOptimizationSummary().success);
  EXPECT_EQ(CTSDM.getOptimizationSummary().accepted_edit_count, 0U);
  EXPECT_EQ(CTSDM.getOptimizationSummary().accepted_sizing_edit_count, 0U);
  ExpectReplayPhases(capture_dir, {"cts_start", "synthesis_complete", "optimization_complete", "clock_instantiation_committed"});
}

TEST(CTSAPILifecycleTest, ReplayDistinguishesPhysicalEditsFromSizingEdits)
{
  const ScopedNativeClockExternalIdb external_idb("split_net_preserved_buffers");
  ASSERT_TRUE(external_idb.ready());
  const auto init = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_TRUE(init.ok()) << init.message;
  CTSDM.getConfig().set_max_fanout(2U);
  const auto capture_dir = external_idb.workDir() / "replay";
  const ScopedReplayCapture capture(capture_dir.c_str());

  const auto status = icts::CTSAPI::runCTS();

  ASSERT_EQ(status.code, icts::CTSStatusCode::kOk) << status.message;
  const auto& optimization = CTSDM.getOptimizationSummary();
  EXPECT_GT(optimization.accepted_edit_count, 0U);
  EXPECT_EQ(optimization.accepted_sizing_edit_count, 0U);
  ExpectReplayPhases(capture_dir, {"cts_start", "synthesis_complete", "optimization_complete", "clock_instantiation_committed"});
}

TEST(CTSAPILifecycleTest, ReplayStopsAtSynthesisWhenCommitIsRejected)
{
  const ScopedNativeClockExternalIdb external_idb("fully_covered_traced");
  ASSERT_TRUE(external_idb.ready());
  ASSERT_TRUE(WriteTextFile(external_idb.configPath().parent_path() / "native.sdc",
                            "create_clock -name native_clk -period 10 [get_nets clk_net]\n"
                            "create_clock -name virtual_clk -period 20\n"));
  const auto init = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_TRUE(init.ok()) << init.message;
  ASSERT_EQ(CTSDM.getState(), icts::CTSRunState::kInputReady);
  const auto* input_design = &CTSDM.getDesign();
  ASSERT_EQ(input_design->get_clocks().size(), 1U);

  // Optimization uses the materialized clock. Commit synchronizes the virtual clock's context too.
  const auto virtual_context = CTSDM.getClockTimingContext("virtual_clk", "");
  ASSERT_TRUE(virtual_context.has_value());
  auto& fast_sta = CTSDM.getFastSTA();
  const auto pending = fast_sta.beginContextTransaction(*virtual_context);
  ASSERT_TRUE(pending.context_id.has_value()) << pending.failure_reason;

  const auto capture_dir = external_idb.workDir() / "replay";
  const ScopedReplayCapture capture(capture_dir.c_str());
  const auto status = icts::CTSAPI::runCTS();
  EXPECT_TRUE(fast_sta.discardContextTransaction(*pending.context_id));

  EXPECT_EQ(status.code, icts::CTSStatusCode::kFlowError);
  EXPECT_TRUE(status.message.starts_with("CTS synthesis failed: fast_sta_synthesis_sync_failed:virtual_clk:complete_context_transaction_unavailable ("))
      << status.message;
  EXPECT_TRUE(std::filesystem::exists(std::filesystem::path(CTSDM.getConfig().get_statistics_dir()) / "clock_final_capacitance.tsv"));
  EXPECT_EQ(CTSDM.getState(), icts::CTSRunState::kInputReady);
  EXPECT_EQ(&CTSDM.getDesign(), input_design);
  ExpectReplayPhases(capture_dir, {"cts_start", "synthesis_complete"});
}

TEST(CTSAPILifecycleTest, DisabledReplayCreatesNoCaptureFiles)
{
  const ScopedNativeClockExternalIdb external_idb("fully_covered_traced");
  ASSERT_TRUE(external_idb.ready());
  const auto capture_dir = external_idb.workDir() / "replay";
  const ScopedReplayCapture enabled(capture_dir.c_str());
  ecc::replay::analysisPhase("capture_before_disable", "run CTS");
  {
    const ScopedReplayCapture disabled(nullptr);
    const auto status = icts::CTSAPI::runCTS(external_idb.configPath().string(), external_idb.workDir().string());
    ASSERT_EQ(status.code, icts::CTSStatusCode::kOk) << status.message;
    EXPECT_EQ(CTSDM.getOptimizationSummary().accepted_sizing_edit_count, std::nullopt);
  }
  ExpectReplayPhases(capture_dir, {"capture_before_disable"});
}

TEST(CTSAPILifecycleTest, DestroyPreservesBorrowedExternalIdbObjectsAndConnectivity)
{
  icts::DataManager::initInst();
  idb::IdbDesign external_design;
  auto* driver_inst = external_design.get_instance_list()->add_instance("cts_driver");
  auto* load_inst = external_design.get_instance_list()->add_instance("cts_load");
  ASSERT_NE(driver_inst, nullptr);
  ASSERT_NE(load_inst, nullptr);
  driver_inst->set_coodinate(100, 200, false);
  load_inst->set_coodinate(300, 400, false);
  auto* driver_pin = driver_inst->addPin("Y");
  auto* load_pin = load_inst->addPin("A");
  ASSERT_NE(driver_pin, nullptr);
  ASSERT_NE(load_pin, nullptr);
  driver_pin->set_location(110, 210);
  load_pin->set_location(310, 410);

  auto* clock_net = external_design.get_net_list()->add_net("cts_clock_net", idb::IdbConnectType::kClock);
  ASSERT_NE(clock_net, nullptr);
  clock_net->add_instance_pin(driver_pin);
  clock_net->add_instance_pin(load_pin);
  driver_pin->set_net(clock_net);
  driver_pin->set_net_name(clock_net->get_net_name());
  load_pin->set_net(clock_net);
  load_pin->set_net_name(clock_net->get_net_name());

  CTSDM.getWrapper().set_idb_design(&external_design);
  const auto before = Fingerprint(external_design);

  EXPECT_TRUE(icts::CTSAPI::destroyCTS().ok());

  const auto after = Fingerprint(external_design);
  EXPECT_EQ(after, before);
  ASSERT_EQ(after.insts.size(), 2U);
  ASSERT_EQ(after.nets.size(), 1U);
  ASSERT_EQ(after.pins.size(), 2U);
}

TEST(CTSAPILifecycleTest, CompletionIsLoggedBeforeLoggerDestruction)
{
  icts::Logger::initInst();
  icts::DataManager::initInst();
  const auto output_dir = MakeUniqueOutputDir("log_order");
  std::filesystem::create_directories(output_dir);
  const auto log_path = output_dir / "cts.log";
  CTSLOG.openLogFileStream(log_path.string());
  PopulateRepresentativeSession(32U);

  ASSERT_TRUE(icts::CTSAPI::destroyCTS().ok());

  std::ifstream log_file(log_path);
  const std::string log_text((std::istreambuf_iterator<char>(log_file)), std::istreambuf_iterator<char>());
  const auto start_pos = log_text.find("Starting CTS destruction");
  const auto completion_pos = log_text.find("Completed CTS destruction");
  EXPECT_NE(start_pos, std::string::npos);
  EXPECT_NE(completion_pos, std::string::npos);
  EXPECT_LT(start_pos, completion_pos);

  RemoveOutputDir(output_dir);
}

TEST(CTSAPILifecycleTest, SplitFrontierSinksBuildMultipleUnifiedDomainsWithDeterministicNetPrefixes)
{
  const ScopedNativeClockExternalIdb external_idb("split_net_preserved_buffers");
  ASSERT_TRUE(external_idb.ready());
  const auto init_status = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_EQ(init_status.code, icts::CTSStatusCode::kOk) << init_status.message;

  CTSDM.getConfig().set_max_fanout(2U);
  const auto synthesis = icts::Synthesis::run();
  ASSERT_TRUE(synthesis.success) << synthesis.failure_reason;
  EXPECT_EQ(synthesis.outcome, icts::SynthesisOutcome::kFinished);
  EXPECT_EQ(synthesis.commit_status, "committed");
  EXPECT_EQ(synthesis.total_sink_domains, 2U);

  std::size_t finished_unified = 0U;
  for (const auto& status : synthesis.domain_status) {
    if (status.status == "finished" && status.detail == "unified_cluster") {
      ++finished_unified;
      EXPECT_EQ(status.sink_domain_sink_count, 3U);
    }
  }
  EXPECT_EQ(finished_unified, 2U);

  const auto& design = CTSDM.getDesign();
  ASSERT_NE(design.findInst("split_buf_b"), nullptr);
  const auto* net_branch = design.findNet("branch_b");
  const auto* net_root = design.findNet("clk_net");
  ASSERT_NE(net_branch, nullptr);
  ASSERT_NE(net_root, nullptr);
  bool has_n0 = false;
  bool has_n1 = false;
  for (const auto* inst : design.get_insts()) {
    if (inst->get_name().find("_n0_unified_buf_") != std::string::npos) {
      has_n0 = true;
    }
    if (inst->get_name().find("_n1_unified_buf_") != std::string::npos) {
      has_n1 = true;
    }
  }
  EXPECT_TRUE(has_n0);
  EXPECT_TRUE(has_n1);
  const auto has_load_token = [](const icts::Net* net, const std::string& token) -> bool {
    return std::ranges::any_of(net->get_loads(), [&](const icts::Pin* pin) -> bool {
      return pin != nullptr && pin->get_inst() != nullptr && pin->get_inst()->get_name().find(token) != std::string::npos;
    });
  };
  EXPECT_TRUE(has_load_token(net_branch, "_n0_"));
  EXPECT_FALSE(has_load_token(net_branch, "_n1_"));
  EXPECT_TRUE(has_load_token(net_root, "_n1_"));
  EXPECT_FALSE(has_load_token(net_root, "_n0_"));
}

TEST(CTSAPILifecycleTest, SplitFrontierSymmetricFixedBuffersBuildTwoUnifiedDomains)
{
  const ScopedNativeClockExternalIdb external_idb("split_net_symmetric_buffers");
  ASSERT_TRUE(external_idb.ready());
  const auto init_status = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_EQ(init_status.code, icts::CTSStatusCode::kOk) << init_status.message;

  CTSDM.getConfig().set_max_fanout(2U);
  const auto synthesis = icts::Synthesis::run();
  ASSERT_TRUE(synthesis.success) << synthesis.failure_reason;
  EXPECT_EQ(synthesis.outcome, icts::SynthesisOutcome::kFinished);
  EXPECT_EQ(synthesis.commit_status, "committed");
  EXPECT_EQ(synthesis.total_sink_domains, 2U);

  std::size_t finished_unified = 0U;
  for (const auto& status : synthesis.domain_status) {
    if (status.status == "finished" && status.detail == "unified_cluster") {
      ++finished_unified;
      EXPECT_EQ(status.sink_domain_sink_count, 3U);
    }
  }
  EXPECT_EQ(finished_unified, 2U);

  const auto& design = CTSDM.getDesign();
  ASSERT_NE(design.findInst("split_buf_a"), nullptr);
  ASSERT_NE(design.findInst("split_buf_b"), nullptr);
  const auto* net_a = design.findNet("branch_a");
  const auto* net_b = design.findNet("branch_b");
  ASSERT_NE(net_a, nullptr);
  ASSERT_NE(net_b, nullptr);
  const auto has_load_token = [](const icts::Net* net, const std::string& token) -> bool {
    return std::ranges::any_of(net->get_loads(), [&](const icts::Pin* pin) -> bool {
      return pin != nullptr && pin->get_inst() != nullptr && pin->get_inst()->get_name().find(token) != std::string::npos;
    });
  };
  EXPECT_TRUE(has_load_token(net_a, "_n0_"));
  EXPECT_FALSE(has_load_token(net_a, "_n1_"));
  EXPECT_TRUE(has_load_token(net_b, "_n1_"));
  EXPECT_FALSE(has_load_token(net_b, "_n0_"));
}

TEST(CTSAPILifecycleTest, OutputClockTimingReflectsRunCTSAndRemainsEmptyOnFailure)
{
  {
    const ScopedNativeClockExternalIdb failing_idb("clock_timing_failure");
    ASSERT_TRUE(failing_idb.ready());
    const auto init_status = icts::CTSAPI::init(failing_idb.configPath().string(), failing_idb.workDir().string());
    ASSERT_EQ(init_status.code, icts::CTSStatusCode::kOk) << init_status.message;
    ExpectEmptyCTSTimingExport();
    dmInst->get_idb_layout()->get_rows()->reset();
    const auto run_status = icts::CTSAPI::runCTS();
    EXPECT_EQ(run_status.code, icts::CTSStatusCode::kFlowError);
    ExpectEmptyCTSTimingExport();
    ExpectEmptyCTSSummaryExport();
    EXPECT_EQ(icts::CTSAPI::lastStatus().code, icts::CTSStatusCode::kFlowError);
    EXPECT_TRUE(icts::CTSAPI::destroyCTS().ok());
  }

  {
    const ScopedNativeClockExternalIdb passing_idb("clock_timing_success");
    ASSERT_TRUE(passing_idb.ready());
    const auto init_status = icts::CTSAPI::init(passing_idb.configPath().string(), passing_idb.workDir().string());
    ASSERT_EQ(init_status.code, icts::CTSStatusCode::kOk) << init_status.message;
    ExpectEmptyCTSTimingExport();
    ExpectEmptyCTSSummaryExport();

    const auto run_status = icts::CTSAPI::runCTS();
    ASSERT_EQ(run_status.code, icts::CTSStatusCode::kOk) << run_status.message;
    const auto timing_result = icts::CTSAPI::outputClockTimingResult();
    ASSERT_TRUE(timing_result.ok()) << timing_result.status.message;
    const auto& source_timings = CTSDM.getOptimizationSummary().clock_timing;
    const auto& timings = timing_result.clocks;
    ASSERT_FALSE(timings.empty());
    ASSERT_EQ(timings.size(), source_timings.size());
    constexpr double timing_epsilon_ns = 1e-6;
    for (std::size_t index = 0; index < timings.size(); ++index) {
      const auto& entry = timings[index];
      const auto& source = source_timings[index];
      EXPECT_EQ(entry.clock, source.clock);
      EXPECT_EQ(entry.sink_count, source.sink_count);
      EXPECT_EQ(entry.target_skew_ns, source.target_skew_ns);
      EXPECT_EQ(entry.initial_skew_ns, source.initial_skew_ns);
      EXPECT_EQ(entry.optimized_skew_ns, source.optimized_skew_ns);
      EXPECT_EQ(entry.min_insertion_latency_ns, source.min_insertion_latency_ns);
      EXPECT_EQ(entry.max_insertion_latency_ns, source.max_insertion_latency_ns);
      EXPECT_EQ(entry.mean_insertion_latency_ns, source.mean_insertion_latency_ns);
      EXPECT_EQ(entry.target_met, source.target_met);
      EXPECT_GT(entry.sink_count, 0U);
      EXPECT_LE(entry.min_insertion_latency_ns, entry.mean_insertion_latency_ns);
      EXPECT_LE(entry.mean_insertion_latency_ns, entry.max_insertion_latency_ns);
      EXPECT_EQ(entry.target_met, entry.optimized_skew_ns <= entry.target_skew_ns + timing_epsilon_ns);
    }

    const auto summary_result = icts::CTSAPI::outputSummaryResult();
    ASSERT_TRUE(summary_result.ok()) << summary_result.status.message;
    const auto& qor = CTSDM.getEvaluationState().summary;
    ASSERT_TRUE(qor.has_evaluation_result);
    ExpectCTSSummary(summary_result.summary, {.buffer_num = qor.final_clock_buffer_count,
                                              .buffer_area = qor.final_buffer_area_um2,
                                              .clock_path_min_buffer = qor.clock_path_min_buffer,
                                              .clock_path_max_buffer = qor.clock_path_max_buffer,
                                              .max_level_of_clock_tree = qor.max_clock_network_level,
                                              .max_clock_wirelength = qor.max_clock_net_wirelength_dbu,
                                              .total_clock_wirelength = qor.total_clock_network_wirelength_dbu});

    const auto exported = icts::CTSAPI::outputClockGraph();
    ASSERT_TRUE(exported.ok()) << exported.status.message;
    ASSERT_EQ(exported.graph.clocks.size(), 1U);
    const auto& network = exported.graph.clocks.front();
    EXPECT_EQ(network.name, "native_clk");
    EXPECT_EQ(network.net_name, "clk_net");
    EXPECT_TRUE(network.timing_available);
    EXPECT_FALSE(network.roots.empty());
    EXPECT_FALSE(network.nodes.empty());
    EXPECT_FALSE(network.edges.empty());
    EXPECT_TRUE(std::ranges::any_of(network.nodes, [](const auto& node) {
      return node.sink && std::ranges::any_of(node.timing_states, [](const auto& state) { return state.arrival_valid && state.slew_valid; });
    }));
    EXPECT_TRUE(icts::CTSAPI::destroyCTS().ok());
  }
}

TEST(CTSAPILifecycleTest, OutputClockGraphRequiresInitialization)
{
  ASSERT_TRUE(icts::CTSAPI::destroyCTS().ok());
  const auto exported = icts::CTSAPI::outputClockGraph();
  EXPECT_FALSE(exported.ok());
  EXPECT_EQ(exported.status.code, icts::CTSStatusCode::kNotInitialized);
  EXPECT_FALSE(exported.status.message.empty());
  EXPECT_TRUE(exported.graph.clocks.empty());
}

TEST(CTSAPILifecycleTest, OutputClockGraphSucceedsForAnInitializedDesignWithoutClocks)
{
  const ScopedMinimalExternalIdb external_idb("clock_graph_no_clocks");
  ASSERT_TRUE(external_idb.ready());
  const auto init = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_TRUE(init.ok()) << init.message;
  ASSERT_TRUE(CTSDM.getDesign().get_clocks().empty());

  const auto exported = icts::CTSAPI::outputClockGraph();
  EXPECT_TRUE(exported.ok()) << exported.status.message;
  EXPECT_EQ(exported.status.code, icts::CTSStatusCode::kOk);
  EXPECT_TRUE(exported.graph.clocks.empty());
}

TEST(CTSAPILifecycleTest, OutputClockGraphRejectsNullClockAfterValidClock)
{
  const ScopedNativeClockExternalIdb external_idb("clock_graph_null_clock");
  ASSERT_TRUE(external_idb.ready());
  const auto init = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_TRUE(init.ok()) << init.message;
  const auto before = icts::CTSAPI::outputClockGraph();
  ASSERT_TRUE(before.ok()) << before.status.message;
  ASSERT_EQ(before.graph.clocks.size(), 1U);
  icts::DesignClockGraphTestAccess::appendNullClock(CTSDM.getDesign());

  const auto exported = icts::CTSAPI::outputClockGraph();
  EXPECT_FALSE(exported.ok());
  EXPECT_EQ(exported.status.code, icts::CTSStatusCode::kFlowError);
  EXPECT_TRUE(exported.graph.clocks.empty());
  const auto last = icts::CTSAPI::lastStatus();
  EXPECT_EQ(last.code, exported.status.code);
  EXPECT_EQ(last.message, exported.status.message);
}

TEST(CTSAPILifecycleTest, OutputClockGraphDiscardsEarlierClocksWhenTimingContextIsMissing)
{
  const ScopedNativeClockExternalIdb external_idb("clock_graph_missing_context");
  ASSERT_TRUE(external_idb.ready());
  const auto init = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_TRUE(init.ok()) << init.message;
  const auto before = icts::CTSAPI::outputClockGraph();
  ASSERT_TRUE(before.ok()) << before.status.message;
  ASSERT_EQ(before.graph.clocks.size(), 1U);
  ASSERT_NE(CTSDM.getDesign().makeClock("missing_clock", "missing_net"), nullptr);
  ASSERT_FALSE(CTSDM.getClockTimingContext("missing_clock", "missing_net").has_value());

  const auto exported = icts::CTSAPI::outputClockGraph();
  EXPECT_FALSE(exported.ok());
  EXPECT_EQ(exported.status.code, icts::CTSStatusCode::kFlowError);
  EXPECT_NE(exported.status.message.find("missing_clock"), std::string::npos);
  EXPECT_NE(exported.status.message.find("missing_net"), std::string::npos);
  EXPECT_TRUE(exported.graph.clocks.empty());
}

TEST(CTSAPILifecycleTest, OutputClockGraphDiscardsEarlierClocksWhenCollectionFails)
{
  const ScopedNativeClockExternalIdb external_idb("two_clock_structural");
  ASSERT_TRUE(external_idb.ready());
  const auto init = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_TRUE(init.ok()) << init.message;
  const auto before = icts::CTSAPI::outputClockGraph();
  ASSERT_TRUE(before.ok()) << before.status.message;
  ASSERT_EQ(before.graph.clocks.size(), 2U);
  const auto& first_clock = before.graph.clocks.front();
  const auto& last_clock = before.graph.clocks.back();
  const auto first_context = CTSDM.getClockTimingContext(first_clock.name, first_clock.net_name);
  const auto context = CTSDM.getClockTimingContext(last_clock.name, last_clock.net_name);
  ASSERT_TRUE(first_context.has_value());
  ASSERT_TRUE(context.has_value());
  auto& fast_sta = CTSDM.getFastSTA();
  ASSERT_TRUE(fast_sta.eraseContext(*context));
  ASSERT_EQ(CTSDM.getClockTimingContext(last_clock.name, last_clock.net_name), context);
  ASSERT_FALSE(fast_sta.collectClockGraph(*context).has_value());
  ASSERT_TRUE(fast_sta.collectClockGraph(*first_context).has_value());

  const auto exported = icts::CTSAPI::outputClockGraph();
  EXPECT_FALSE(exported.ok());
  EXPECT_EQ(exported.status.code, icts::CTSStatusCode::kFlowError);
  EXPECT_NE(exported.status.message.find(last_clock.name), std::string::npos);
  EXPECT_NE(exported.status.message.find(last_clock.net_name), std::string::npos);
  EXPECT_TRUE(exported.graph.clocks.empty());
}

TEST(CTSAPILifecycleTest, OutputClockGraphRetainsTopologyWhenTimingIsUnavailable)
{
  const ScopedNativeClockExternalIdb external_idb("clock_graph_without_timing");
  ASSERT_TRUE(external_idb.ready());
  const auto init = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_TRUE(init.ok()) << init.message;
  const auto context = CTSDM.getClockTimingContext("native_clk", "clk_net");
  ASSERT_TRUE(context.has_value());
  auto& fast_sta = CTSDM.getFastSTA();
  ASSERT_TRUE(icts::FastSTAClockGraphTestAccess::markTimingUnavailable(fast_sta, *context));
  const auto topology = fast_sta.collectClockGraph(*context);
  ASSERT_TRUE(topology.has_value());
  ASSERT_FALSE(topology->nodes.empty());
  ASSERT_FALSE(topology->edges.empty());
  ASSERT_FALSE(topology->diagnostic.empty());

  const auto exported = icts::CTSAPI::outputClockGraph();
  ASSERT_TRUE(exported.ok()) << exported.status.message;
  ASSERT_EQ(exported.graph.clocks.size(), 1U);
  const auto& network = exported.graph.clocks.front();
  EXPECT_FALSE(network.timing_available);
  EXPECT_EQ(network.diagnostic, topology->diagnostic);
  EXPECT_EQ(network.roots, topology->root_node_ids);
  EXPECT_EQ(network.nodes.size(), topology->nodes.size());
  EXPECT_EQ(network.edges.size(), topology->edges.size());
  EXPECT_TRUE(std::ranges::all_of(network.nodes, [](const auto& node) { return node.timing_states.empty(); }));
}

TEST(CTSAPILifecycleTest, CtsErrorAtInitAndRunCTSReturnsStatusWithoutProcessExit)
{
  const auto missing_dir = MakeUniqueOutputDir("cts_error_init");
  const auto init_status = icts::CTSAPI::init((missing_dir / "missing.json").string(), missing_dir.string());
  EXPECT_EQ(init_status.code, icts::CTSStatusCode::kConfigError);
  EXPECT_EQ(icts::CTSAPI::lastStatus().code, icts::CTSStatusCode::kConfigError);
  RemoveOutputDir(missing_dir);

  const ScopedNativeClockExternalIdb external_idb("cts_error_run");
  ASSERT_TRUE(external_idb.ready());
  const auto ok_init = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_EQ(ok_init.code, icts::CTSStatusCode::kOk) << ok_init.message;

  // Trigger a CtsError from uninitialized DataManager singleton while CTSAPI stays initialized.
  icts::DataManager::destroyInst();
  EXPECT_EQ(icts::CTSAPI::runCTS().code, icts::CTSStatusCode::kFlowError);
  const auto timing_result = icts::CTSAPI::outputClockTimingResult();
  EXPECT_FALSE(timing_result.ok());
  EXPECT_EQ(timing_result.status.code, icts::CTSStatusCode::kFlowError);
  EXPECT_FALSE(timing_result.status.message.empty());
  EXPECT_TRUE(timing_result.clocks.empty());
  EXPECT_EQ(icts::CTSAPI::lastStatus().code, icts::CTSStatusCode::kFlowError);
  EXPECT_EQ(icts::CTSAPI::lastStatus().message, timing_result.status.message);
  EXPECT_EQ(icts::CTSAPI::report(external_idb.reportDir().string()).code, icts::CTSStatusCode::kReportError);
  const auto summary_result = icts::CTSAPI::outputSummaryResult();
  EXPECT_FALSE(summary_result.ok());
  EXPECT_EQ(summary_result.status.code, icts::CTSStatusCode::kFlowError);
  EXPECT_FALSE(summary_result.status.message.empty());
  EXPECT_EQ(icts::CTSAPI::lastStatus().code, icts::CTSStatusCode::kFlowError);
  EXPECT_EQ(icts::CTSAPI::lastStatus().message, summary_result.status.message);
  const auto graph_result = icts::CTSAPI::outputClockGraph();
  EXPECT_FALSE(graph_result.ok());
  EXPECT_EQ(graph_result.status.code, icts::CTSStatusCode::kFlowError);
  EXPECT_TRUE(graph_result.graph.clocks.empty());
  EXPECT_EQ(icts::CTSAPI::lastStatus().code, icts::CTSStatusCode::kFlowError);
  EXPECT_EQ(icts::CTSAPI::lastStatus().message, graph_result.status.message);
  EXPECT_TRUE(icts::CTSAPI::destroyCTS().ok());
}

TEST(CTSAPILifecycleTest, DestroyClearsSessionClockRouteObstructions)
{
  EXPECT_EQ(icts::ClockRouteObstacles::installed(), nullptr);
  const icts::ClockWireRect rect{.xmin = 0, .ymin = 0, .xmax = 100, .ymax = 100};
  icts::Router::installClockRouteObstructions({rect}, {rect});
  EXPECT_NE(icts::ClockRouteObstacles::installed(), nullptr);

  const auto destroyed = icts::CTSAPI::destroyCTS();
  EXPECT_EQ(destroyed.code, icts::CTSStatusCode::kOk);
  EXPECT_EQ(icts::ClockRouteObstacles::installed(), nullptr);
}

TEST(CTSAPILifecycleTest, FailedElectricalCommitVerificationPreservesPreviousFastSTAContext)
{
  const ScopedNativeClockExternalIdb external_idb("electrical_reject_preserves_sta");
  ASSERT_TRUE(external_idb.ready());
  const auto init_status = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_EQ(init_status.code, icts::CTSStatusCode::kOk) << init_status.message;

  const auto original_context = CTSDM.getClockTimingContext("native_clk", "clk_net");
  ASSERT_TRUE(original_context.has_value());
  ASSERT_TRUE(CTSDM.getFastSTA().collectClockGraph(*original_context).has_value());
  ASSERT_TRUE(CheckFixtureClockElectrical(CTSDM.getFastSTA(), *original_context).legal);

  auto candidate = CTSDM.cloneDesign();
  ASSERT_NE(candidate, nullptr);
  ASSERT_TRUE(candidate->rebuildClockDAG());
  icts::ClockLayout violating_layout = CTSDM.getClockLayout();
  violating_layout.get_clocks().clear();
  violating_layout.ensureClock("native_clk", "clk_net", 0U);
  auto* clk_net = candidate->findNet("clk_net");
  ASSERT_NE(clk_net, nullptr);
  ASSERT_NE(clk_net->get_driver(), nullptr);
  ASSERT_FALSE(clk_net->get_loads().empty());
  const auto p0 = clk_net->get_driver()->get_location();
  const auto p1 = clk_net->get_loads().front()->get_location();
  const icts::Point<int> detour(p0.get_x() + 100000000, p0.get_y());
  // Force an electrical violation (cap/slew) during FastSTA verification via an extreme route segment.
  const icts::ClockLayoutNet bad_net{
      .clock_name = "native_clk",
      .net_name = "clk_net",
      .role = icts::LayoutNetRole::kClockSource,
      .sink_domain = icts::SinkDomainKind::kRegular,
      .synthesis_phase = icts::ClockLayoutPhase::kDownstreamTopology,
      .clock_index = 0U,
      .routed_segments =
          {
              icts::ClockLayoutSegment{.begin = p0,
                                         .end = detour,
                                         .net_role = icts::LayoutNetRole::kClockSource,
                                         .sink_domain = icts::SinkDomainKind::kRegular,
                                         .synthesis_phase = icts::ClockLayoutPhase::kDownstreamTopology,
                                         .clock_index = 0U,
                                         .routed = true,
                                         .degraded = false},
              icts::ClockLayoutSegment{.begin = detour,
                                         .end = p1,
                                         .net_role = icts::LayoutNetRole::kClockSource,
                                         .sink_domain = icts::SinkDomainKind::kRegular,
                                         .synthesis_phase = icts::ClockLayoutPhase::kDownstreamTopology,
                                         .clock_index = 0U,
                                         .routed = true,
                                         .degraded = false},
          },
      .flyline_segments = {},
  };
  violating_layout.addNet(bad_net);
  icts::SynthesisTraceSummary summary;
  summary.success = true;
  summary.outcome = icts::SynthesisOutcome::kFinished;
  const auto rejected = CTSDM.commitSynthesis(std::move(candidate), std::move(violating_layout), summary, true);
  EXPECT_EQ(rejected.code, icts::DataManagerStatusCode::kCommitError);
  EXPECT_EQ(CTSDM.getState(), icts::CTSRunState::kInputReady);
  EXPECT_EQ(CTSDM.getClockTimingContext("native_clk", "clk_net"), original_context);
  EXPECT_TRUE(CTSDM.getFastSTA().collectClockGraph(*original_context).has_value());
  EXPECT_TRUE(CheckFixtureClockElectrical(CTSDM.getFastSTA(), *original_context).legal);

  const auto retry = icts::Synthesis::run();
  EXPECT_TRUE(retry.success) << retry.failure_reason;
  EXPECT_EQ(CTSDM.getState(), icts::CTSRunState::kSynthesisCommitted);
}

TEST(CTSAPILifecycleTest, SetClockTransitionDoesNotTriggerFalseInternalPinSlewViolations)
{
  const ScopedNativeClockExternalIdb external_idb("clock_transition_slew_budget");
  ASSERT_TRUE(external_idb.ready());
  const auto output_dir = external_idb.configPath().parent_path();
  {
    std::ofstream config_out(external_idb.configPath());
    config_out << R"json({
  "root_input_slew": 0.02,
  "max_cap": 1.0,
  "max_buf_tran": 0.10,
  "max_sink_tran": 0.10,
  "max_fanout": 8,
  "routing_layer": [1],
  "buffer_type": ["BUF_X1"]
})json";
  }
  {
    std::ofstream sdc_out(output_dir / "native.sdc");
    sdc_out << "create_clock -name native_clk -period 2.0 [get_ports clk_in]\n"
            << "set_clock_transition 0.015 [get_clocks native_clk]\n";
  }

  const auto init_status = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_EQ(init_status.code, icts::CTSStatusCode::kOk) << init_status.message;

  const auto synthesis = icts::Synthesis::run();
  ASSERT_TRUE(synthesis.success) << synthesis.failure_reason;
  EXPECT_EQ(CTSDM.getState(), icts::CTSRunState::kSynthesisCommitted);

  const auto context = CTSDM.getClockTimingContext("native_clk", "clk_net");
  ASSERT_TRUE(context.has_value());
  const auto scope = CTSDM.getFastSTA().queryClockElectricalScope(*context);
  ASSERT_TRUE(scope.has_value());
  ASSERT_FALSE(scope->node_ids.empty());
  const auto graph = CTSDM.getFastSTA().collectClockGraph(*context);
  ASSERT_TRUE(graph.has_value());
  ASSERT_FALSE(graph->nodes.empty());

  const auto& sta = CTSDM.getFastSTA();
  bool saw_source = false;
  for (const auto& point : graph->nodes) {
    if (point.kind == icts::FastStaClockPointKind::kSource) {
      saw_source = true;
      ASSERT_FALSE(point.timing_states.empty());
      for (const auto& state : point.timing_states) {
        EXPECT_DOUBLE_EQ(state.slew_ns, 0.015);
      }
    }
  }
  EXPECT_TRUE(saw_source);

  bool saw_internal_or_sink = false;
  for (const auto node_id : scope->node_ids) {
    const auto slew = sta.querySlewStatus(*context, node_id);
    ASSERT_TRUE(slew.has_value());
    if (slew->role == icts::FastStaSlewRole::kUnknown) {
      continue;
    }
    saw_internal_or_sink = true;
    EXPECT_DOUBLE_EQ(slew->max_slew_ns, 0.10);
    EXPECT_DOUBLE_EQ(slew->clock_slew_budget_ns, 0.015);
    EXPECT_FALSE(slew->violated) << slew->node_name << " slew=" << slew->slew_ns;
  }
  EXPECT_TRUE(saw_internal_or_sink);
}

TEST(CTSAPILifecycleTest, DontTouchClockNetPreservesTopologyAndReportsResidualDrvThroughExport)
{
  {
    const ScopedNativeClockExternalIdb external_idb("dont_touch_clock_net_violating");
    ASSERT_TRUE(external_idb.ready());
    const auto output_dir = external_idb.configPath().parent_path();
    {
      std::ofstream config_out(external_idb.configPath());
      config_out << R"json({
  "root_input_slew": 0.02,
  "max_cap": 1.0,
  "max_sink_tran": 1.0,
  "max_fanout": 2,
  "routing_layer": [1],
  "buffer_type": ["BUF_X1"]
})json";
    }
    {
      std::ofstream sdc_out(output_dir / "native.sdc");
      sdc_out << "create_clock -name native_clk -period 2.0 [get_ports clk_in]\n"
              << "set_dont_touch [get_nets clk_net]\n";
    }
    ASSERT_EQ(icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string()).code, icts::CTSStatusCode::kOk);
    ASSERT_TRUE(CTSDM.getDesign().dont_touch_nets().contains("clk_net"));
    const auto original_loads = CTSDM.getDesign().findNet("clk_net")->get_loads().size();
    ASSERT_GT(original_loads, 2U);

    const auto capture_dir = external_idb.workDir() / "replay";
    const ScopedReplayCapture capture(capture_dir.c_str());
    const auto status = icts::CTSAPI::runCTS();
    ASSERT_EQ(status.code, icts::CTSStatusCode::kOk) << status.message;
    ExpectReplayPhases(capture_dir, {"cts_start", "synthesis_complete", "optimization_complete", "clock_instantiation_committed"});
    EXPECT_EQ(CTSDM.getState(), icts::CTSRunState::kEvaluationCommitted);
    EXPECT_EQ(CTSDM.getDesign().findNet("clk_net")->get_loads().size(), original_loads);
    const auto context = CTSDM.getClockTimingContext("native_clk", "clk_net");
    ASSERT_TRUE(context);
    const auto electrical = CheckFixtureClockElectrical(CTSDM.getFastSTA(), *context);
    ASSERT_TRUE(electrical.valid);
    EXPECT_FALSE(electrical.legal);
    EXPECT_GT(electrical.fanout_violations, 0U);
    const auto& optimization = CTSDM.getOptimizationSummary();
    EXPECT_EQ(optimization.status, "optimized_with_residual_drv");
    ASSERT_TRUE(optimization.committed_electrical_violations);
    EXPECT_EQ(optimization.committed_electrical_violations->cap, electrical.cap_violations);
    EXPECT_EQ(optimization.committed_electrical_violations->slew, electrical.slew_violations);
    EXPECT_EQ(optimization.committed_electrical_violations->fanout, electrical.fanout_violations);
    std::ifstream log_stream(CTSDM.getLogPath());
    const std::string log((std::istreambuf_iterator<char>(log_stream)), {});
    EXPECT_NE(log.find("Error reportResidualViolations] ERROR: Unresolved materialized clock DRV"), std::string::npos);
    EXPECT_NE(log.find("Materialized Clock Electrical Legal | no"), std::string::npos);
    EXPECT_NE(log.find("ERROR: Committed clock DRVs"), std::string::npos);
    const auto def_path = output_dir / "cts.def";
    const auto verilog_path = output_dir / "cts.v";
    ASSERT_TRUE(dmInst->saveDef(def_path.string()));
    dmInst->saveVerilog(verilog_path.string());
    std::ifstream def_stream(def_path);
    const std::string def((std::istreambuf_iterator<char>(def_stream)), {});
    EXPECT_NE(def.find("DESIGN "), std::string::npos);
    EXPECT_NE(def.find("END DESIGN"), std::string::npos);
    std::ifstream verilog_stream(verilog_path);
    const std::string verilog((std::istreambuf_iterator<char>(verilog_stream)), {});
    EXPECT_NE(verilog.find("module "), std::string::npos);
    EXPECT_NE(verilog.find("endmodule"), std::string::npos);
  }

  {
    const ScopedNativeClockExternalIdb external_idb("dont_touch_clock_net_legal");
    ASSERT_TRUE(external_idb.ready());
    const auto output_dir = external_idb.configPath().parent_path();
    {
      std::ofstream sdc_out(output_dir / "native.sdc");
      sdc_out << "create_clock -name native_clk -period 2.0 [get_ports clk_in]\n"
              << "set_dont_touch [get_nets clk_net]\n";
    }
    ASSERT_EQ(icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string()).code, icts::CTSStatusCode::kOk);
    const auto* clk_net_before = CTSDM.getDesign().findNet("clk_net");
    ASSERT_NE(clk_net_before, nullptr);
    const auto original_loads = clk_net_before->get_loads().size();
    std::vector<std::string> original_load_names;
    for (const auto* pin : clk_net_before->get_loads()) {
      original_load_names.push_back(icts::Design::getPinFullName(pin));
    }

    const auto synthesis = icts::Synthesis::run();
    ASSERT_TRUE(synthesis.success) << synthesis.failure_reason;
    EXPECT_EQ(CTSDM.getState(), icts::CTSRunState::kSynthesisCommitted);
    EXPECT_EQ(CTSDM.getSynthesisSummary().inserted_inst_count, 0U);
    EXPECT_EQ(CTSDM.getSynthesisSummary().inserted_net_count, 0U);
    const auto* clk_net_after = CTSDM.getDesign().findNet("clk_net");
    ASSERT_NE(clk_net_after, nullptr);
    EXPECT_EQ(clk_net_after->get_loads().size(), original_loads);
    std::vector<std::string> after_load_names;
    for (const auto* pin : clk_net_after->get_loads()) {
      after_load_names.push_back(icts::Design::getPinFullName(pin));
    }
    EXPECT_EQ(after_load_names, original_load_names);
  }
}

TEST(CTSAPILifecycleTest, DontTouchNetworkProtectsDownstreamTracedBuffersThroughFullFlow)
{
  const ScopedNativeClockExternalIdb external_idb("dont_touch_network_chain");
  ASSERT_TRUE(external_idb.ready());
  const auto output_dir = external_idb.configPath().parent_path();
  {
    std::ofstream def_out(output_dir / "native.def");
    def_out << R"def(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN icts_native_chain ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 20000 20000 ) ;
ROW ROW_0 LIFECYCLE_SITE 0 0 N DO 20 BY 1 STEP 1000 0 ;
ROW ROW_1 LIFECYCLE_SITE 0 1000 N DO 20 BY 1 STEP 1000 0 ;
ROW ROW_2 LIFECYCLE_SITE 0 2000 N DO 20 BY 1 STEP 1000 0 ;
ROW ROW_3 LIFECYCLE_SITE 0 3000 N DO 20 BY 1 STEP 1000 0 ;
TRACKS X 0 DO 201 STEP 100 LAYER M1 M2 ;
TRACKS Y 0 DO 201 STEP 100 LAYER M1 M2 ;
COMPONENTS 4 ;
- chain_b1 BUF_X1 + PLACED ( 2000 1000 ) N ;
- chain_b2 BUF_X1 + PLACED ( 4000 1000 ) N ;
- ff0 DFF_X1 + PLACED ( 8000 1000 ) N ;
- ff1 DFF_X1 + PLACED ( 8000 3000 ) N ;
END COMPONENTS
PINS 1 ;
- clk_in + NET clk_net + DIRECTION INPUT + USE CLOCK
  + LAYER M1 ( -45 -45 ) ( 55 55 ) + PLACED ( -5 995 ) N ;
END PINS
NETS 3 ;
- clk_net ( PIN clk_in ) ( chain_b1 A ) + USE CLOCK ;
- chain_n1 ( chain_b1 Y ) ( chain_b2 A ) + USE CLOCK ;
- chain_n2 ( chain_b2 Y ) ( ff0 CLK ) ( ff1 CLK ) + USE CLOCK ;
END NETS
END DESIGN
)def";
  }
  {
    std::ofstream sdc_out(output_dir / "native.sdc");
    sdc_out << "create_clock -name native_clk -period 2.0 [get_ports clk_in]\n"
            << "set_dont_touch_network [get_clocks native_clk]\n";
  }
  ASSERT_TRUE(dmInst->readDef((output_dir / "native.def").string()));

  ASSERT_EQ(icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string()).code, icts::CTSStatusCode::kOk);
  EXPECT_TRUE(CTSDM.getDesign().dont_touch_nets().contains("clk_net"));
  EXPECT_TRUE(CTSDM.getDesign().dont_touch_nets().contains("chain_n1"));
  EXPECT_TRUE(CTSDM.getDesign().dont_touch_nets().contains("chain_n2"));
  EXPECT_TRUE(CTSDM.getDesign().dont_touch_insts().contains("chain_b1"));
  EXPECT_TRUE(CTSDM.getDesign().dont_touch_insts().contains("chain_b2"));

  const auto synthesis = icts::Synthesis::run();
  ASSERT_TRUE(synthesis.success) << synthesis.failure_reason;
  EXPECT_NE(CTSDM.getDesign().findInst("chain_b1"), nullptr);
  EXPECT_NE(CTSDM.getDesign().findInst("chain_b2"), nullptr);
  EXPECT_NE(CTSDM.getDesign().findNet("chain_n1"), nullptr);
  ASSERT_NE(CTSDM.getDesign().findNet("chain_n2"), nullptr);
  EXPECT_EQ(CTSDM.getDesign().findNet("chain_n2")->get_loads().size(), 2U);
}

TEST(CTSAPILifecycleTest, CascadedClockGatesBuildFromTheLeaves)
{
  const ScopedNativeClockExternalIdb fixture("cascaded_gate_slew", false, {}, 2U);
  ASSERT_TRUE(fixture.ready());
  ASSERT_TRUE(icts::CTSAPI::init(fixture.configPath().string(), fixture.workDir().string()).ok());
  const auto source = CTSDM.getClockTimingContext("native_clk", "clk_net");
  ASSERT_TRUE(source);
  const auto graph = CTSDM.getFastSTA().collectClockGraph(*source);
  ASSERT_TRUE(graph);
  const auto pin = std::ranges::find(graph->nodes, "child1/A", &icts::FastStaClockGraphNode::name);
  ASSERT_NE(pin, graph->nodes.end());
  EXPECT_TRUE(std::ranges::any_of(pin->timing_states, [](const auto& timing) { return timing.slew_ns > 500.0; }));
  const auto sink = std::ranges::find(graph->nodes, "sink600/CLK", &icts::FastStaClockGraphNode::name);
  ASSERT_NE(sink, graph->nodes.end());
  ASSERT_FALSE(sink->timing_states.empty());
  ASSERT_FALSE(pin->timing_states.empty());
  const double stale_downstream = std::ranges::max(sink->timing_states, {}, [](const auto& timing) { return timing.arrival_ns; }).arrival_ns
                                  - std::ranges::max(pin->timing_states, {}, [](const auto& timing) { return timing.arrival_ns; }).arrival_ns;
  const auto* fixed = CTSDM.getDesign().findInst("child1");
  ASSERT_NE(fixed, nullptr);
  EXPECT_EQ(fixed->get_placement_status(), icts::PlacementStatus::kFixed);
  const auto fixed_location = fixed->get_location();

  const auto result = icts::Synthesis::run();
  ASSERT_TRUE(result.success) << result.failure_reason;
  std::ifstream log(fixture.workDir() / "cts.log");
  const std::string entries{std::istreambuf_iterator<char>(log), {}};
  const auto child = entries.find("root=child1/Y, loads=600");
  const auto parent = entries.find("root=parent/Y, loads=601");
  ASSERT_NE(child, std::string::npos);
  ASSERT_NE(parent, std::string::npos);
  EXPECT_LT(child, parent);
  const auto line = entries.substr(parent, entries.find('\n', parent) - parent);
  EXPECT_NE(line.find("rebuilt_boundary_loads=1"), std::string::npos);
  EXPECT_NE(line.find("success=1"), std::string::npos);
  constexpr std::string_view window_field = "downstream_window_max_ns=";
  const auto window = line.find(window_field);
  ASSERT_NE(window, std::string::npos);
  const double rebuilt_downstream = std::stod(line.substr(window + window_field.size()));
  EXPECT_GT(rebuilt_downstream, 0.0);
  EXPECT_LT(rebuilt_downstream, stale_downstream);
  const auto port = entries.find("root=clk_in, loads=");
  ASSERT_NE(port, std::string::npos);
  EXPECT_LT(parent, port);
  const auto* committed_fixed = CTSDM.getDesign().findInst("child1");
  ASSERT_NE(committed_fixed, nullptr);
  EXPECT_EQ(committed_fixed->get_placement_status(), icts::PlacementStatus::kFixed);
  EXPECT_EQ(committed_fixed->get_location(), fixed_location);
  EXPECT_NE(entries.find("DRVs=0/0/0"), std::string::npos);
  EXPECT_LT(result.topology_depth, 10U);
  const auto committed = CTSDM.getClockTimingContext("native_clk", "clk_net");
  ASSERT_TRUE(committed);
  const auto& sta = CTSDM.getFastSTA();
  const auto electrical = sta.queryClockElectricalScope(*committed);
  ASSERT_TRUE(electrical);
  for (const auto net : electrical->net_ids) {
    const auto cap = sta.queryCapStatus(*committed, net);
    const auto fanout = sta.queryFanoutStatus(*committed, net);
    ASSERT_TRUE(cap && fanout);
    EXPECT_FALSE(cap->violated) << cap->net_name;
    EXPECT_FALSE(fanout->violated) << fanout->net_name;
  }
  const auto slews = sta.collectSlewStatuses(*committed, electrical->node_ids);
  ASSERT_TRUE(slews);
  EXPECT_TRUE(std::ranges::none_of(*slews, &icts::FastStaSlewStatus::violated));
}

TEST(CTSAPILifecycleTest, CascadedClockGateCapsUnbuiltInputSlewToConfiguredBufferLimitWithLooseLibertyAndClockPathSdc)
{
  const ScopedNativeClockExternalIdb fixture("cascaded_gate_loose_lib_slew", false, {}, 2U);
  ASSERT_TRUE(fixture.ready());
  const auto dir = fixture.configPath().parent_path();
  const auto liberty_path = dir / "native.lib";
  {
    std::ifstream lib_in(liberty_path);
    std::string liberty((std::istreambuf_iterator<char>(lib_in)), std::istreambuf_iterator<char>());
    const auto child_pos = liberty.find("cell (CHILD_GATE)");
    ASSERT_NE(child_pos, std::string::npos);
    const auto pin_a_pos = liberty.find("pin (A)", child_pos);
    ASSERT_NE(pin_a_pos, std::string::npos);
    const auto max_tran_pos = liberty.find("max_transition : 0.5;", pin_a_pos);
    ASSERT_NE(max_tran_pos, std::string::npos);
    liberty.replace(max_tran_pos, std::string_view("max_transition : 0.5;").size(), "max_transition : 2.2;");
    ASSERT_TRUE(WriteTextFile(liberty_path, liberty));
  }
  ASSERT_TRUE(WriteTextFile(dir / "native.sdc",
                            "create_clock -name native_clk -period 10.0 [get_ports clk_in]\n"
                            "set_max_transition 1.7 -clock_path [get_clocks native_clk]\n"));
  ASSERT_TRUE(WriteTextFile(fixture.configPath(), R"json({
  "root_input_slew": 0.02,
  "max_cap": 0.5,
  "max_buf_tran": 0.5,
  "max_sink_tran": 0.5,
  "max_fanout": 8,
  "routing_layer": [1],
  "buffer_type": ["BUF_X1"]
})json"));

  ASSERT_TRUE(icts::CTSAPI::init(fixture.configPath().string(), fixture.workDir().string()).ok());
  const auto source = CTSDM.getClockTimingContext("native_clk", "clk_net");
  ASSERT_TRUE(source);
  const auto graph = CTSDM.getFastSTA().collectClockGraph(*source);
  ASSERT_TRUE(graph);
  const auto pin = std::ranges::find(graph->nodes, "child1/A", &icts::FastStaClockGraphNode::name);
  ASSERT_NE(pin, graph->nodes.end());
  EXPECT_TRUE(std::ranges::any_of(pin->timing_states, [](const auto& timing) { return timing.slew_ns > 100.0; }));

  const auto result = icts::Synthesis::run();
  ASSERT_TRUE(result.success) << result.failure_reason;
  const auto committed = CTSDM.getClockTimingContext("native_clk", "clk_net");
  ASSERT_TRUE(committed);
  const auto& sta = CTSDM.getFastSTA();
  const auto electrical = sta.queryClockElectricalScope(*committed);
  ASSERT_TRUE(electrical);
  for (const auto net : electrical->net_ids) {
    const auto cap = sta.queryCapStatus(*committed, net);
    const auto fanout = sta.queryFanoutStatus(*committed, net);
    ASSERT_TRUE(cap && fanout);
    EXPECT_FALSE(cap->violated) << cap->net_name;
    EXPECT_FALSE(fanout->violated) << fanout->net_name;
  }
  const auto slews = sta.collectSlewStatuses(*committed, electrical->node_ids);
  ASSERT_TRUE(slews);
  EXPECT_TRUE(std::ranges::none_of(*slews, &icts::FastStaSlewStatus::violated));
}

TEST(CTSAPILifecycleTest, OverloadedPreexistingClockInverterSynthesizesDownstreamRegionWithoutSlewDrv)
{
  const ScopedNativeClockExternalIdb fixture("overloaded_traced_inv");
  ASSERT_TRUE(fixture.ready());
  const auto dir = fixture.configPath().parent_path();
  {
    const auto liberty_path = dir / "native.lib";
    std::ifstream lib_in(liberty_path);
    std::string liberty((std::istreambuf_iterator<char>(lib_in)), std::istreambuf_iterator<char>());
    const std::string inv_old = R"lib(  cell (INV_X1) {
    area : 1.0;
    pin (A) {
      direction : input;
      capacitance : 0.01;
    }
    pin (Y) {
      direction : output;
      function : "!A";
      max_capacitance : 1.0;
    }
  })lib";
    const std::string inv_new = R"lib(  cell (INV_X1) {
    area : 1.0;
    pin (A) {
      direction : input;
      capacitance : 0.01;
      max_transition : 1.0;
    }
    pin (Y) {
      direction : output;
      function : "!A";
      max_capacitance : 1.0;
      timing () {
        related_pin : "A";
        timing_sense : negative_unate;
        timing_type : combinational;
        cell_rise (delay_template) {
          index_1 ("0.01, 1.0");
          index_2 ("0.01, 0.10");
          values ("0.02, 0.12", "0.04, 0.16");
        }
        cell_fall (delay_template) {
          index_1 ("0.01, 1.0");
          index_2 ("0.01, 0.10");
          values ("0.02, 0.12", "0.04, 0.16");
        }
        rise_transition (delay_template) {
          index_1 ("0.01, 1.0");
          index_2 ("0.01, 0.10");
          values ("0.04, 0.70", "0.06, 0.80");
        }
        fall_transition (delay_template) {
          index_1 ("0.01, 1.0");
          index_2 ("0.01, 0.10");
          values ("0.04, 0.70", "0.06, 0.80");
        }
      }
    }
  })lib";
    const auto inv_pos = liberty.find(inv_old);
    ASSERT_NE(inv_pos, std::string::npos);
    liberty.replace(inv_pos, inv_old.size(), inv_new);
    ASSERT_TRUE(WriteTextFile(liberty_path, liberty));
  }
  ASSERT_TRUE(WriteTextFile(fixture.configPath(), R"json({
  "root_input_slew": 0.02,
  "max_cap": 1.0,
  "max_buf_tran": 0.5,
  "max_sink_tran": 0.5,
  "max_fanout": 32,
  "routing_layer": [1],
  "buffer_type": ["BUF_X1"]
})json"));

  ASSERT_TRUE(icts::CTSAPI::init(fixture.configPath().string(), fixture.workDir().string()).ok());
  const auto* pre_leaf = CTSDM.getDesign().findNet("traced_leaf");
  ASSERT_NE(pre_leaf, nullptr);
  EXPECT_EQ(pre_leaf->get_loads().size(), 13U);

  const auto result = icts::Synthesis::run();
  ASSERT_TRUE(result.success) << result.failure_reason;
  const auto* post_leaf = CTSDM.getDesign().findNet("traced_leaf");
  ASSERT_NE(post_leaf, nullptr);
  EXPECT_LT(post_leaf->get_loads().size(), 13U);

  const auto committed = CTSDM.getClockTimingContext("native_clk", "clk_net");
  ASSERT_TRUE(committed);
  const auto& sta = CTSDM.getFastSTA();
  const auto electrical = sta.queryClockElectricalScope(*committed);
  ASSERT_TRUE(electrical);
  for (const auto net : electrical->net_ids) {
    const auto cap = sta.queryCapStatus(*committed, net);
    const auto fanout = sta.queryFanoutStatus(*committed, net);
    ASSERT_TRUE(cap && fanout);
    EXPECT_FALSE(cap->violated) << cap->net_name;
    EXPECT_FALSE(fanout->violated) << fanout->net_name;
  }
  const auto slews = sta.collectSlewStatuses(*committed, electrical->node_ids);
  ASSERT_TRUE(slews);
  EXPECT_TRUE(std::ranges::none_of(*slews, &icts::FastStaSlewStatus::violated));
}

TEST(CTSAPILifecycleTest, DividedClockTreeIsPricedFromItsFlop)
{
  std::vector<icts::Point<int>> positions{{2000, 2000}};
  for (int index = 0; index < 160; ++index) {
    positions.push_back({4000 + (index % 16) * 1000, 4000 + (index / 16) * 1000});
  }
  for (const auto* label : {"divided_clock_rising", "divided_clock_falling"}) {
    SCOPED_TRACE(label);
    const ScopedNativeClockExternalIdb fixture(label, false, positions);
    ASSERT_TRUE(fixture.ready());
    const auto init = icts::CTSAPI::init(fixture.configPath().string(), fixture.workDir().string());
    ASSERT_TRUE(init.ok()) << init.message;
    const auto& sta = CTSDM.getFastSTA();
    const auto worst_slew = [&](const std::string& pin_name) -> double {
      const auto context = CTSDM.getClockTimingContext("divided_clk", "divided_net");
      const auto graph = context ? sta.collectClockGraph(*context) : std::nullopt;
      if (!graph) {
        return -1.0;
      }
      const auto node = std::ranges::find(graph->nodes, pin_name, &icts::FastStaClockGraphNode::name);
      double worst = -1.0;
      if (node != graph->nodes.end()) {
        for (const auto& timing : node->timing_states) {
          worst = std::max(worst, timing.slew_ns);
        }
      }
      return worst;
    };
    // The propagated slew before CTS belongs to the unbuffered net.
    EXPECT_GT(worst_slew("sink/Q"), 1.0);

    const auto result = icts::Synthesis::run();
    ASSERT_TRUE(result.success) << result.failure_reason;
    const auto* clock = CTSDM.getDesign().findClock("divided_clk", "divided_net");
    ASSERT_NE(clock, nullptr);
    // The divider also loads its own output through its D pin.
    EXPECT_EQ(clock->get_loads().size(), positions.size());
    const auto context = CTSDM.getClockTimingContext("divided_clk", "divided_net");
    ASSERT_TRUE(context);
    const auto root = worst_slew("sink/Q");
    EXPECT_GT(root, 0.0);
    EXPECT_LT(root, 1.0);
    const auto scope = sta.queryClockElectricalScope(*context);
    ASSERT_TRUE(scope);
    const auto slews = sta.collectSlewStatuses(*context, scope->node_ids);
    ASSERT_TRUE(slews);
    EXPECT_TRUE(std::ranges::none_of(*slews, &icts::FastStaSlewStatus::violated));
  }
}

TEST(CTSAPILifecycleTest, CaseSelectedSharedMuxRetainsItsFixedBoundaryAndBothClockInputs)
{
  const ScopedNativeClockExternalIdb fixture("two_clock_fixed_mux");
  ASSERT_TRUE(fixture.ready());
  ASSERT_TRUE(icts::CTSAPI::init(fixture.configPath().string(), fixture.workDir().string()).ok());
  const auto* original = CTSDM.getDesign().findInst("mux");
  ASSERT_NE(original, nullptr);
  const auto location = original->get_location();
  ASSERT_EQ(original->get_placement_status(), icts::PlacementStatus::kFixed);

  const auto synthesis = icts::Synthesis::run();
  ASSERT_TRUE(synthesis.success) << synthesis.failure_reason;
  const auto& design = CTSDM.getDesign();
  const auto* mux = design.findInst("mux");
  ASSERT_NE(mux, nullptr);
  EXPECT_EQ(mux->get_cell_master(), "MUX_X1");
  EXPECT_EQ(mux->get_location(), location);
  EXPECT_EQ(mux->get_placement_status(), icts::PlacementStatus::kFixed);
  const auto* native = design.findClock("native_clk", "clk_net");
  const auto* auxiliary = design.findClock("aux_clk", "aux_net");
  ASSERT_NE(native, nullptr);
  ASSERT_NE(auxiliary, nullptr);
  const auto* arc = native->findPropagationArc(mux);
  ASSERT_NE(arc, nullptr);
  EXPECT_EQ(arc->kind, icts::ClockPropagationKind::kClockMux);
  EXPECT_EQ(arc->input_pin, design.findPin("mux/A"));
  EXPECT_EQ(arc->output_pin, design.findPin("mux/Y"));
  EXPECT_EQ(auxiliary->findPropagationArc(mux), nullptr);
  auto* physical_mux = dmInst->get_idb_design()->get_instance_list()->find_instance("mux");
  ASSERT_NE(physical_mux, nullptr);
  for (const auto& [pin, net] : {std::pair{"B", "aux_net"}, {"SEL", "select_net"}, {"Y", "mux_out"}}) {
    auto* idb_pin = physical_mux->get_pin(pin);
    ASSERT_NE(idb_pin, nullptr);
    ASSERT_NE(idb_pin->get_net(), nullptr);
    EXPECT_EQ(idb_pin->get_net()->get_net_name(), net);
  }
  const auto* sink = design.findPin("sink/CLK");
  const auto* auxiliary_sink = design.findPin("auxiliary_sink/CLK");
  ASSERT_NE(sink, nullptr);
  ASSERT_NE(auxiliary_sink, nullptr);
  EXPECT_TRUE(native->containsLoad(sink));
  EXPECT_TRUE(auxiliary->containsLoad(auxiliary_sink));
  EXPECT_FALSE(auxiliary->containsLoad(sink));
}

TEST(CTSAPILifecycleTest, CascadedClockGateRegionsScale)
{
  const ScopedNativeClockExternalIdb fixture("cascaded_gate_scale", false, {}, 1024U);
  ASSERT_TRUE(fixture.ready());
  ASSERT_TRUE(icts::CTSAPI::init(fixture.configPath().string(), fixture.workDir().string()).ok());
  const auto start = std::chrono::steady_clock::now();
  auto built = start;
  const auto result = icts::Synthesis::run([&] { built = std::chrono::steady_clock::now(); });
  ASSERT_TRUE(result.success) << result.failure_reason;
  EXPECT_GT(built, start);
  EXPECT_LT(std::chrono::duration<double>(built - start).count(), 2.0);
  const auto* clock = CTSDM.getDesign().findClock("native_clk", "clk_net");
  ASSERT_NE(clock, nullptr);
  EXPECT_EQ(std::ranges::count(clock->get_propagation_arcs(), icts::ClockPropagationKind::kClockGate, &icts::ClockPropagationArc::kind), 1024);
  EXPECT_GE(result.inserted_inst_count, 1023U);
}

TEST(CTSAPILifecycleTest, BoundaryWavefrontIsIdenticalWithOneAndFourWorkers)
{
  std::vector<std::pair<std::string, std::string>> outputs;
  for (const int workers : {1, 4}) {
    const ScopedNativeClockExternalIdb fixture("parallel_wavefront", false, {}, 32U);
    ASSERT_TRUE(fixture.ready());
    dmInst->get_config().set_thread_number(workers);
    const auto result = icts::CTSAPI::runCTS(fixture.configPath().string(), fixture.workDir().string());
    ASSERT_TRUE(result.ok()) << result.message;
    const auto def_path = fixture.workDir() / "wavefront.def";
    const auto verilog_path = fixture.workDir() / "wavefront.v";
    ASSERT_TRUE(dmInst->saveDef(def_path.string()));
    dmInst->saveVerilog(verilog_path.string());
    std::ifstream def(def_path), verilog(verilog_path);
    ASSERT_TRUE(def && verilog);
    outputs.emplace_back(std::string(std::istreambuf_iterator<char>(def), {}), std::string(std::istreambuf_iterator<char>(verilog), {}));
    ASSERT_FALSE(outputs.back().first.empty());
    ASSERT_FALSE(outputs.back().second.empty());
    EXPECT_GE(CTSDM.getSynthesisSummary().inserted_inst_count, 31U);
  }
  EXPECT_EQ(outputs[0], outputs[1]);
}

TEST(CTSAPILifecycleTest, LiveGraphResolvesSignalPinAndNetByIdbIdentity)
{
  const ScopedNativeClockExternalIdb fixture("two_clock_logic_paths");
  ASSERT_TRUE(fixture.ready());
  const auto init = icts::CTSAPI::init(fixture.configPath().string(), fixture.workDir().string());
  ASSERT_TRUE(init.ok()) << init.message;
  const auto* clock = CTSDM.getDesign().get_clocks().front();
  const auto id = CTSDM.getClockTimingContext(clock->get_clock_name(), clock->get_clock_net_name());
  ASSERT_TRUE(id);
  const auto* context = icts::FastSTAClockGraphTestAccess::context(CTSDM.getFastSTA(), *id);
  ASSERT_TRUE(context && context->live_pins);
  EXPECT_FALSE(context->node_id_by_name.contains("capture/D"));
  EXPECT_FALSE(context->net_id_by_name.contains("data"));
  const auto load = context->findNodeId("capture/D");
  const auto driver = context->findNodeId("sink/Q");
  const auto net = context->findNetId("data");
  ASSERT_LT(load, context->nodes.size());
  ASSERT_LT(driver, context->nodes.size());
  ASSERT_LT(net, context->nets.size());
  EXPECT_EQ(context->nodes[load].source_pin, context->wrapper->findTimingPin("capture/D"));
  EXPECT_EQ(context->nets[net].source_net, context->wrapper->findTimingNet("data"));
  EXPECT_EQ(context->nodes[load].incoming_net_id, net);
  EXPECT_EQ(context->nets[net].driver_node_id, driver);
  EXPECT_EQ(context->findNodeId("missing/D"), icts::kInvalidFastStaNodeId);
  EXPECT_EQ(context->findNetId("missing"), icts::kInvalidFastStaNetId);
}

TEST(CTSAPILifecycleTest, MulticlockPathCaptureAndCommitMatchIndividualTransactions)
{
  const ScopedNativeClockExternalIdb fixture("two_clock_logic_paths");
  ASSERT_TRUE(fixture.ready());
  const auto init = icts::CTSAPI::init(fixture.configPath().string(), fixture.workDir().string());
  ASSERT_TRUE(init.ok()) << init.message;
  auto& sta = CTSDM.getFastSTA();
  const auto& constraints = CTSDM.getTimingConstraints();
  auto original = CTSDM.getDesign().clone();
  const auto clocks = original->get_clocks();
  ASSERT_EQ(clocks.size(), 2U);
  const auto initial_first = CTSDM.getClockTimingContext(clocks.front()->get_clock_name(), clocks.front()->get_clock_net_name());
  const auto initial_second = CTSDM.getClockTimingContext(clocks.back()->get_clock_name(), clocks.back()->get_clock_net_name());
  ASSERT_TRUE(initial_first && initial_second);
  EXPECT_NE(initial_first, initial_second);
  EXPECT_EQ(icts::FastSTAClockGraphTestAccess::context(sta, *initial_first), icts::FastSTAClockGraphTestAccess::context(sta, *initial_second));
  std::vector<icts::ScopedFastStaContext> reference;
  for (auto* clock : clocks) {
    const auto built = sta.buildContext({.clock = clock,
                                         .constraints = &constraints,
                                         .committed_design = original.get(),
                                         .propagate_all_clocks = true,
                                         .read_live_timing_graph = true,
                                         .defer_logic_timing = true});
    ASSERT_TRUE(built.ok()) << built.failure_reason;
    reference.emplace_back(&sta, *built.context_id);
  }
  const auto synthesis = icts::Synthesis::run();
  ASSERT_TRUE(synthesis.success) << synthesis.failure_reason;
  const auto& design = CTSDM.getDesign();
  const auto& layout = CTSDM.getClockLayout();
  const auto input = [&](const icts::Clock* owner) {
    return icts::FastStaBuildInput{
        .clock = owner, .constraints = &constraints, .committed_design = &design, .committed_layout = &layout, .propagate_all_clocks = true};
  };

  std::vector<icts::FastStaClockPathCapture> batch;
  for (auto* clock : design.get_clocks()) {
    batch.push_back({.clock_name = clock->get_clock_name(), .limits = {}});
  }
  const auto captured = sta.captureAllClockPathLimits(*reference.front().id(), input(design.get_clocks().front()), std::nullopt, batch);
  ASSERT_TRUE(captured.ok()) << captured.failure_reason;
  const icts::FastStaContext* first_committed = nullptr;
  for (std::size_t i = 0; i < batch.size(); ++i) {
    const auto* clock = design.get_clocks()[i];
    icts::FastStaClockPathLimits limits;
    const auto one = sta.captureClockPathLimits(*reference[i].id(), input(clock), std::nullopt, limits);
    ASSERT_TRUE(one.ok()) << one.failure_reason;
    ASSERT_FALSE(limits.checks.empty());
    EXPECT_EQ(limits.pins, batch[i].limits.pins);
    ASSERT_EQ(limits.checks.size(), batch[i].limits.checks.size());
    for (std::size_t j = 0; j < limits.checks.size(); ++j) {
      const auto& a = limits.checks[j];
      const auto& b = batch[i].limits.checks[j];
      EXPECT_EQ(std::tie(a.late_pin, a.early_pin, a.late_edge, a.early_edge), std::tie(b.late_pin, b.early_pin, b.late_edge, b.early_edge));
      EXPECT_EQ(a.slack_at_zero_skew_ns, b.slack_at_zero_skew_ns);
    }

    const auto pending = sta.beginContextTransaction(*reference[i].id());
    ASSERT_TRUE(pending.ok()) << pending.failure_reason;
    icts::ScopedFastStaContext sequential(&sta, *pending.context_id);
    const auto synced = sta.synchronizeClockContext(*pending.context_id, input(clock));
    ASSERT_TRUE(synced.ok()) << synced.failure_reason;
    ASSERT_TRUE(sta.commitContextTransaction(*pending.context_id));
    const auto id = CTSDM.getClockTimingContext(clock->get_clock_name(), clock->get_clock_net_name());
    ASSERT_TRUE(id);
    const auto* actual = icts::FastSTAClockGraphTestAccess::context(sta, *id);
    const auto* expected = icts::FastSTAClockGraphTestAccess::context(sta, *pending.context_id);
    ASSERT_TRUE(actual && expected && actual->power_valid && expected->power_valid);
    const auto power = [](const auto& p) {
      return std::tie(p.switching_power_w, p.internal_power_w, p.leakage_power_w, p.total_power_w, p.area_um2, p.unknown_gate_activity_count);
    };
    EXPECT_EQ(power(actual->power), power(expected->power));
    EXPECT_EQ(actual->timing_summary.setup_wns_ns, expected->timing_summary.setup_wns_ns);
    EXPECT_EQ(actual->timing_summary.hold_wns_ns, expected->timing_summary.hold_wns_ns);
    for (const auto* name : {"capture/D", "auxiliary_capture/D"}) {
      const auto a = actual->nodeTiming(actual->findNodeId(name), false);
      const auto b = expected->nodeTiming(expected->findNodeId(name), false);
      for (std::size_t edge = 0; edge < a.size(); ++edge) {
        ASSERT_TRUE(a[edge].valid && b[edge].valid);
        EXPECT_EQ(a[edge].arrival_ns, b[edge].arrival_ns);
        EXPECT_EQ(a[edge].slew_ns, b[edge].slew_ns);
        EXPECT_EQ(a[edge].clockName(), b[edge].clockName());
      }
    }
    if (first_committed != nullptr) {
      ASSERT_TRUE(first_committed->compact_logic_timing);
      EXPECT_EQ(first_committed->compact_logic_timing, actual->compact_logic_timing);
      EXPECT_EQ(first_committed, actual);
    } else {
      first_committed = actual;
    }
  }
}

TEST(CTSAPILifecycleTest, SingleEdgeMaxTransitionDoesNotConstrainOppositeEdge)
{
  // Design-scoped single-edge limit alone must not collapse the shared scalar fallback.
  {
    icts::Config budget_check;
    budget_check.set_max_buf_tran(0.10);
    budget_check.set_max_sink_tran(0.10);
    const std::vector<icts::SdcElectricalLimit> single_edge_only = {{
        .rule = icts::SdcElectricalRule::kTransition,
        .scope = icts::SdcElectricalScope::kDesign,
        .object_name = "top",
        .value = 0.03,
        .clock_path = false,
        .transition = icts::SdcTransition::kRise,
        .force = false,
    }};
    const auto budgets = icts::ApplyConstraintBudgets(single_edge_only, budget_check);
    ASSERT_GE(budgets.size(), 2U);
    EXPECT_FALSE(budget_check.has_sdc_max_transition());
    EXPECT_DOUBLE_EQ(budget_check.get_max_buf_tran(), 0.10);
  }

  {
    const ScopedNativeClockExternalIdb external_idb("single_edge_max_transition");
    ASSERT_TRUE(external_idb.ready());
    const auto output_dir = external_idb.configPath().parent_path();
    {
      std::ofstream config_out(external_idb.configPath());
      config_out << R"json({
  "root_input_slew": 0.02,
  "max_cap": 1.0,
  "max_buf_tran": 0.10,
  "max_sink_tran": 0.10,
  "max_fanout": 8,
  "routing_layer": [1],
  "buffer_type": ["BUF_X1"]
})json";
    }
    {
      std::ofstream sdc_out(output_dir / "native.sdc");
      sdc_out << "create_clock -name native_clk -period 2.0 [get_ports clk_in]\n"
              << "set_clock_transition -rise 0.015 [get_clocks native_clk]\n"
              << "set_clock_transition -fall 0.06 [get_clocks native_clk]\n"
              << "set_max_transition -rise -clock_path 0.03 [get_clocks native_clk]\n";
    }

    ASSERT_EQ(icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string()).code, icts::CTSStatusCode::kOk);
    // Single-edge design transition must not collapse the scalar fallback to the opposite edge.
    EXPECT_FALSE(CTSDM.getConfig().has_sdc_max_transition());
    EXPECT_DOUBLE_EQ(CTSDM.getConfig().get_max_buf_tran(), 0.10);

    const auto synthesis = icts::Synthesis::run();
    ASSERT_TRUE(synthesis.success) << synthesis.failure_reason;
    const auto context = CTSDM.getClockTimingContext("native_clk", "clk_net");
    ASSERT_TRUE(context.has_value());
    const auto scope = CTSDM.getFastSTA().queryClockElectricalScope(*context);
    ASSERT_TRUE(scope.has_value());
    bool saw_checked_node = false;
    bool saw_fall_above_rise_limit = false;
    for (const auto node_id : scope->node_ids) {
      const auto slew = CTSDM.getFastSTA().querySlewStatus(*context, node_id);
      ASSERT_TRUE(slew.has_value());
      if (slew->role == icts::FastStaSlewRole::kUnknown) {
        continue;
      }
      saw_checked_node = true;
      EXPECT_DOUBLE_EQ(slew->max_slew_by_edge_ns[0], 0.03);
      EXPECT_DOUBLE_EQ(slew->max_slew_by_edge_ns[1], 0.10);
      ASSERT_TRUE(slew->slew_by_edge_ns[0].has_value());
      ASSERT_TRUE(slew->slew_by_edge_ns[1].has_value());
      EXPECT_LE(slew->slew_ns, slew->max_slew_ns);
      if (slew->max_slew_ns == 0.03) {
        EXPECT_DOUBLE_EQ(slew->slew_ns, *slew->slew_by_edge_ns[0]);
      } else {
        EXPECT_DOUBLE_EQ(slew->slew_ns, *slew->slew_by_edge_ns[1]);
      }
      if (*slew->slew_by_edge_ns[1] > 0.03) {
        saw_fall_above_rise_limit = true;
      }
      EXPECT_FALSE(slew->violated) << slew->node_name;
    }
    EXPECT_TRUE(saw_checked_node);
    EXPECT_TRUE(saw_fall_above_rise_limit);

    ASSERT_TRUE(icts::Instantiation::run().success);
    ASSERT_TRUE(icts::Evaluation::isEvaluationReady(icts::Evaluation::run().output.state));
    const auto out_dir = output_dir / "out_reports";
    const auto out_summary = icts::Output::run(out_dir.string());
    EXPECT_TRUE(out_summary.success);
    std::ifstream electrical_in(out_dir / "statistics" / "clock_electrical.tsv");
    ASSERT_TRUE(electrical_in.is_open());
    const std::string tsv((std::istreambuf_iterator<char>(electrical_in)), std::istreambuf_iterator<char>());
    EXPECT_NE(tsv.find("\tslew_rise\t"), std::string::npos);
    EXPECT_NE(tsv.find("\tslew_fall\t"), std::string::npos);
  }

  // Tightening only -rise below the realized rise slew must trigger a slew violation and reject synthesis.
  {
    const ScopedNativeClockExternalIdb external_idb("single_edge_max_transition_violated");
    ASSERT_TRUE(external_idb.ready());
    const auto output_dir = external_idb.configPath().parent_path();
    {
      std::ofstream config_out(external_idb.configPath());
      config_out << R"json({
  "root_input_slew": 0.02,
  "max_cap": 1.0,
  "max_buf_tran": 0.10,
  "max_sink_tran": 0.10,
  "max_fanout": 8,
  "routing_layer": [1],
  "buffer_type": ["BUF_X1"]
})json";
    }
    {
      std::ofstream sdc_out(output_dir / "native.sdc");
      sdc_out << "create_clock -name native_clk -period 2.0 [get_ports clk_in]\n"
              << "set_clock_transition -rise 0.015 [get_clocks native_clk]\n"
              << "set_clock_transition -fall 0.06 [get_clocks native_clk]\n"
              << "set_max_transition -rise -clock_path 0.005 [get_clocks native_clk]\n";
    }

    ASSERT_EQ(icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string()).code, icts::CTSStatusCode::kOk);
    const auto synthesis = icts::Synthesis::run();
    EXPECT_FALSE(synthesis.success);
    EXPECT_EQ(synthesis.failure_reason, "no_clock_tree_built");
  }
}

TEST(CTSAPILifecycleTest, TopLevelPortUsesResolvedClockTransitionOverLargerConfigDefault)
{
  const ScopedNativeClockExternalIdb external_idb("top_port_resolved_clock_transition");
  ASSERT_TRUE(external_idb.ready());
  const auto output_dir = external_idb.configPath().parent_path();
  {
    std::ofstream config_out(external_idb.configPath());
    config_out << R"json({
  "root_input_slew": 0.12,
  "max_cap": 1.0,
  "max_buf_tran": 0.10,
  "max_sink_tran": 0.10,
  "max_fanout": 8,
  "routing_layer": [1],
  "buffer_type": ["BUF_X1"]
})json";
  }
  {
    std::ofstream sdc_out(output_dir / "native.sdc");
    sdc_out << "create_clock -name native_clk -period 2.0 [get_ports clk_in]\n"
            << "set_clock_transition 0.02 [get_clocks native_clk]\n";
  }

  ASSERT_EQ(icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string()).code, icts::CTSStatusCode::kOk);
  const auto synthesis = icts::Synthesis::run();
  ASSERT_TRUE(synthesis.success) << synthesis.failure_reason;
  EXPECT_EQ(CTSDM.getState(), icts::CTSRunState::kSynthesisCommitted);
}

TEST(CTSAPILifecycleTest, FailedBatchContextCommitReleasesPendingTransactionsWithoutThrowing)
{
  const ScopedNativeClockExternalIdb external_idb("two_clock_structural");
  ASSERT_TRUE(external_idb.ready());
  ASSERT_EQ(icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string()).code, icts::CTSStatusCode::kOk);
  const auto aux_context = CTSDM.getClockTimingContext("aux_clk", "aux_net");
  const auto native_context = CTSDM.getClockTimingContext("native_clk", "clk_net");
  ASSERT_TRUE(aux_context.has_value());
  ASSERT_TRUE(native_context.has_value());

  icts::DataManagerStatus status;
  EXPECT_NO_THROW(status = icts::DataManagerTestAccess::commitFailureCleansPending(CTSDM, CTSDM.getDesign(), CTSDM.getClockLayout()));
  EXPECT_EQ(status.code, icts::DataManagerStatusCode::kCommitError);
  EXPECT_EQ(status.message, "fast_sta_synthesis_transaction_commit_failed");
  EXPECT_EQ(CTSDM.getState(), icts::CTSRunState::kInputReady);
  EXPECT_TRUE(CTSDM.getFastSTA().collectClockGraph(*native_context).has_value());

  // Verify the second clock's pending transaction was released and no longer blocks new transactions or retries.
  const auto probe_tx = CTSDM.getFastSTA().beginContextTransaction(*native_context);
  ASSERT_TRUE(probe_tx.ok()) << probe_tx.failure_reason;
  EXPECT_TRUE(CTSDM.getFastSTA().discardContextTransaction(*probe_tx.context_id));

  const auto retry = icts::Synthesis::run();
  EXPECT_TRUE(retry.success) << retry.failure_reason;
  EXPECT_EQ(CTSDM.getState(), icts::CTSRunState::kSynthesisCommitted);
}

TEST(CTSAPILifecycleTest, VirtualClocksShareTimingThroughRollbackOptimizationAndReset)
{
  const ScopedNativeClockExternalIdb external_idb("two_clock_structural");
  ASSERT_TRUE(external_idb.ready());
  ASSERT_TRUE(WriteTextFile(external_idb.configPath().parent_path() / "native.sdc",
                            "create_clock -name native_clk -period 10 [get_nets clk_net]\n"
                            "create_clock -name aux_clk -period 20 [get_nets aux_net]\n"
                            "create_clock -name reference_a -period 10\n"
                            "create_clock -name reference_b -period 20\n"
                            "create_clock -name reference_c -period 30\n"));
  const auto init = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_TRUE(init.ok()) << init.message;
  ASSERT_EQ(CTSDM.getDesign().get_clocks().size(), 2U);
  auto& sta = CTSDM.getFastSTA();
  const auto initial = CTSDM.getClockTimingContext("reference_a", "");
  ASSERT_TRUE(initial.has_value());
  EXPECT_EQ(CTSDM.getClockTimingContext("reference_b", ""), initial);
  EXPECT_EQ(CTSDM.getClockTimingContext("reference_c", ""), initial);
  EXPECT_NE(CTSDM.getClockTimingContext("native_clk", "clk_net"), initial);
  EXPECT_NE(CTSDM.getClockTimingContext("aux_clk", "aux_net"), initial);
  const auto native = CTSDM.getClockTimingContext("native_clk", "clk_net");
  const auto aux = CTSDM.getClockTimingContext("aux_clk", "aux_net");
  ASSERT_TRUE(native.has_value());
  ASSERT_TRUE(aux.has_value());
  EXPECT_TRUE(icts::FastSTAClockGraphTestAccess::sharesLiveGraph(sta, *native, *aux));
  EXPECT_TRUE(icts::FastSTAClockGraphTestAccess::sharesLiveGraph(sta, *native, *initial));
  EXPECT_TRUE(sta.collectClockPathLimits(*initial).has_value());

  const auto rejected = icts::DataManagerTestAccess::commitFailureCleansPending(CTSDM, CTSDM.getDesign(), CTSDM.getClockLayout());
  EXPECT_EQ(rejected.message, "fast_sta_synthesis_transaction_commit_failed");
  EXPECT_EQ(CTSDM.getClockTimingContext("reference_c", ""), initial);
  EXPECT_TRUE(sta.collectClockPathLimits(*initial).has_value());

  const auto status = icts::CTSAPI::runCTS();
  ASSERT_TRUE(status.ok()) << status.message;
  EXPECT_TRUE(CTSDM.getOptimizationSummary().success);
  const auto committed = CTSDM.getClockTimingContext("reference_a", "");
  ASSERT_TRUE(committed.has_value());
  EXPECT_NE(*committed, *initial);
  EXPECT_EQ(CTSDM.getClockTimingContext("reference_b", ""), committed);
  EXPECT_EQ(CTSDM.getClockTimingContext("reference_c", ""), committed);
  EXPECT_TRUE(sta.collectClockPathLimits(*committed).has_value());
  EXPECT_FALSE(sta.eraseContext(*initial));

  CTSDM.reset();
  EXPECT_FALSE(CTSDM.getClockTimingContext("reference_a", "").has_value());
  EXPECT_FALSE(sta.eraseContext(*committed));
}

TEST(CTSAPILifecycleTest, RepeatSynthesisWithDontTouchRootPreservesDownstreamEndpoints)
{
  const ScopedNativeClockExternalIdb external_idb("split_net_symmetric_buffers");
  ASSERT_TRUE(external_idb.ready());
  const auto output_dir = external_idb.configPath().parent_path();
  {
    std::ofstream config_out(external_idb.configPath());
    config_out << R"json({
  "root_input_slew": 0.02,
  "max_cap": 1.0,
  "max_buf_tran": 0.30,
  "max_sink_tran": 0.30,
  "max_fanout": 3,
  "routing_layer": [1],
  "buffer_type": ["BUF_X1"]
})json";
  }
  {
    std::ofstream sdc_out(output_dir / "native.sdc");
    sdc_out << "create_clock -name native_clk -period 10 [get_ports clk_in]\n"
            << "set_dont_touch [get_nets clk_net]\n";
  }
  ASSERT_EQ(icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string()).code, icts::CTSStatusCode::kOk);
  CTSDM.getConfig().set_max_fanout(2U);

  const auto first = icts::Synthesis::run();
  ASSERT_TRUE(first.success) << first.failure_reason;
  EXPECT_GT(first.inserted_inst_count, 0U);
  const auto collect_loads = [&]() -> std::set<std::string> {
    std::set<std::string> names;
    const auto* clock = CTSDM.getDesign().findClock("native_clk", "clk_net");
    if (clock == nullptr) {
      return names;
    }
    for (const auto* pin : clock->get_loads()) {
      names.insert(icts::Design::getPinFullName(pin));
    }
    return names;
  };
  const auto first_loads = collect_loads();
  EXPECT_EQ(first_loads.size(), 6U);

  std::set<std::string> generated_nets;
  const auto* clock = CTSDM.getDesign().findClock("native_clk", "clk_net");
  ASSERT_NE(clock, nullptr);
  for (const auto& arc : clock->get_propagation_arcs()) {
    if (arc.origin == icts::ClockPropagationOrigin::kSynthesized) {
      ASSERT_NE(arc.output_pin->get_net(), nullptr);
      generated_nets.insert(arc.output_pin->get_net()->get_name());
    }
  }
  ASSERT_FALSE(generated_nets.empty());
  CTSDM.getConfig().set_max_fanout(3U);
  const auto second = icts::Synthesis::run();
  ASSERT_TRUE(second.success) << second.failure_reason;
  EXPECT_EQ(second.inserted_net_count, 0U);
  EXPECT_EQ(collect_loads(), first_loads);
  for (const auto& name : generated_nets) {
    EXPECT_EQ(CTSDM.getDesign().findNet(name), nullptr);
  }
  const auto* clk_net = CTSDM.getDesign().findNet("clk_net");
  ASSERT_NE(clk_net, nullptr);
  std::set<std::string> clk_net_loads;
  for (const auto* pin : clk_net->get_loads()) {
    clk_net_loads.insert(icts::Design::getPinFullName(pin));
  }
  EXPECT_EQ(clk_net_loads, (std::set<std::string>{"split_buf_a/A", "split_buf_b/A"}));
}

TEST(CTSAPILifecycleTest, RejectsPreexistingRoutedClockNetsAndAllowsUnrelatedRoutedSignalNets)
{
  // Case 1: Parent-net + ROUTED clock net fails closed at init.
  {
    const ScopedNativeClockExternalIdb external_idb("routed_clock_parent");
    ASSERT_TRUE(external_idb.ready());
    const auto output_dir = external_idb.configPath().parent_path();
    ASSERT_TRUE(WriteTextFile(external_idb.configPath(), R"json({
  "root_input_slew": 0.02,
  "max_cap": 1.0,
  "max_buf_tran": 0.30,
  "max_sink_tran": 0.30,
  "max_fanout": 8,
  "routing_layer": [1],
  "buffer_type": ["BUF_X1"]
})json"));
    ASSERT_TRUE(WriteTextFile(output_dir / "native.def", R"def(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN icts_routed_clock_parent ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 20000 20000 ) ;
ROW ROW_0 LIFECYCLE_SITE 0 0 N DO 20 BY 1 STEP 1000 0 ;
ROW ROW_1 LIFECYCLE_SITE 0 1000 N DO 20 BY 1 STEP 1000 0 ;
TRACKS X 0 DO 201 STEP 100 LAYER M1 M2 ;
TRACKS Y 0 DO 201 STEP 100 LAYER M1 M2 ;
COMPONENTS 2 ;
- ff0 DFF_X1 + PLACED ( 2000 1000 ) N ;
- ff1 DFF_X1 + PLACED ( 4000 1000 ) N ;
END COMPONENTS
PINS 1 ;
- clk_in + NET clk_net + DIRECTION INPUT + USE CLOCK
  + LAYER M1 ( -45 -45 ) ( 55 55 ) + PLACED ( -5 995 ) N ;
END PINS
NETS 1 ;
- clk_net ( PIN clk_in ) ( ff0 CLK ) ( ff1 CLK ) + USE CLOCK
  + ROUTED M1 ( 0 1000 ) ( 0 1500 ) ( 4100 1500 ) ;
END NETS
END DESIGN
)def"));
    ASSERT_TRUE(dmInst->readDef((output_dir / "native.def").string()));
    const auto init = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
    EXPECT_FALSE(init.ok());
    EXPECT_NE(init.message.find("preexisting_routed_clock_net_unsupported:clk_net"), std::string::npos) << init.message;
  }

  // Case 2: Clock net routed only in a DEF SUBNET must also fail closed instead of bypassing detection.
  {
    const ScopedNativeClockExternalIdb external_idb("routed_clock_subnet");
    ASSERT_TRUE(external_idb.ready());
    const auto output_dir = external_idb.configPath().parent_path();
    ASSERT_TRUE(WriteTextFile(external_idb.configPath(), R"json({
  "root_input_slew": 0.02,
  "max_cap": 1.0,
  "max_buf_tran": 0.30,
  "max_sink_tran": 0.30,
  "max_fanout": 8,
  "routing_layer": [1],
  "buffer_type": ["BUF_X1"]
})json"));
    ASSERT_TRUE(WriteTextFile(output_dir / "native.def", R"def(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN icts_routed_clock_subnet ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 20000 20000 ) ;
ROW ROW_0 LIFECYCLE_SITE 0 0 N DO 20 BY 1 STEP 1000 0 ;
ROW ROW_1 LIFECYCLE_SITE 0 1000 N DO 20 BY 1 STEP 1000 0 ;
TRACKS X 0 DO 201 STEP 100 LAYER M1 M2 ;
TRACKS Y 0 DO 201 STEP 100 LAYER M1 M2 ;
COMPONENTS 2 ;
- ff0 DFF_X1 + PLACED ( 2000 1000 ) N ;
- ff1 DFF_X1 + PLACED ( 4000 1000 ) N ;
END COMPONENTS
PINS 1 ;
- clk_in + NET clk_net + DIRECTION INPUT + USE CLOCK
  + LAYER M1 ( -45 -45 ) ( 55 55 ) + PLACED ( -5 995 ) N ;
END PINS
NETS 1 ;
- clk_net ( PIN clk_in ) ( ff0 CLK ) ( ff1 CLK ) + USE CLOCK
  + SUBNET sub_clk ( PIN clk_in ) ( ff0 CLK ) ROUTED M1 ( 0 1000 ) ( 2100 1500 ) ;
END NETS
END DESIGN
)def"));
    ASSERT_TRUE(dmInst->readDef((output_dir / "native.def").string()));
    auto* subnet_idb_net = dmInst->get_idb_def_service()->get_design()->get_net_list()->find_net("clk_net");
    ASSERT_NE(subnet_idb_net, nullptr);
    ASSERT_TRUE(subnet_idb_net->get_wire_list()->get_wire_list().empty());
    ASSERT_TRUE(subnet_idb_net->has_unmodeled_def_routing());
    const auto init = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
    EXPECT_FALSE(init.ok());
    EXPECT_NE(init.message.find("preexisting_routed_clock_net_unsupported:clk_net"), std::string::npos) << init.message;
  }

  // Case 3: Unrouted clock net + SPECIALNETS PG + unrelated preexisting routed signal net succeeds cleanly.
  {
    const ScopedNativeClockExternalIdb external_idb("unrouted_clock_with_routed_signal");
    ASSERT_TRUE(external_idb.ready());
    const auto output_dir = external_idb.configPath().parent_path();
    const auto def_path = output_dir / "native.def";
    std::ifstream def_stream(def_path);
    std::string def((std::istreambuf_iterator<char>(def_stream)), std::istreambuf_iterator<char>());
    ASSERT_NE(def.find("PINS 1 ;"), std::string::npos);
    ASSERT_NE(def.find("NETS 1 ;"), std::string::npos);
    def.replace(def.find("PINS 1 ;"), 8U, "PINS 2 ;");
    def.insert(def.find("END PINS"), "- sig_in + NET sig_net + DIRECTION INPUT + USE SIGNAL + LAYER M1 ( -25 -25 ) ( 25 25 ) + PLACED ( 100 1500 ) N ;\n");
    const auto nets_pos = def.find("NETS 1 ;");
    def.insert(nets_pos,
               "SPECIALNETS 1 ;\n"
               "- VDD ( * VDD ) + USE POWER + ROUTED M1 100 ( 0 500 ) ( 20000 500 ) ;\n"
               "END SPECIALNETS\n");
    def.replace(def.find("NETS 1 ;"), 8U, "NETS 2 ;");
    def.insert(def.find("END NETS"), "- sig_net ( PIN sig_in ) + USE SIGNAL + ROUTED M1 ( 100 1500 ) ( 1000 1500 ) ;\n");
    ASSERT_TRUE(WriteTextFile(def_path, def));
    ASSERT_TRUE(dmInst->readDef(def_path.string()));
    ASSERT_EQ(icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string()).code, icts::CTSStatusCode::kOk);
    const auto synthesis = icts::Synthesis::run();
    ASSERT_TRUE(synthesis.success) << synthesis.failure_reason;
    const auto instantiation = icts::Instantiation::run();
    ASSERT_TRUE(instantiation.success) << instantiation.failure_reason;
    auto* sig_net = dmInst->get_idb_def_service()->get_design()->get_net_list()->find_net("sig_net");
    ASSERT_NE(sig_net, nullptr);
    EXPECT_FALSE(sig_net->get_wire_list()->get_wire_list().empty());
  }
}

TEST(CTSAPILifecycleTest, PreexistingClockStageInputUsesBufferSlewLimitInClustering)
{
  const ScopedNativeClockExternalIdb external_idb("fully_covered_traced");
  ASSERT_TRUE(external_idb.ready());
  const auto dir = external_idb.configPath().parent_path();
  const auto liberty_path = dir / "native.lib";
  std::ifstream lib_in(liberty_path);
  std::string liberty((std::istreambuf_iterator<char>(lib_in)), std::istreambuf_iterator<char>());
  const auto replace_all = [&](std::string_view from, std::string_view to) -> void {
    for (auto pos = liberty.find(from); pos != std::string::npos; pos = liberty.find(from, pos + to.size())) {
      liberty.replace(pos, from.size(), to);
    }
  };
  replace_all("max_transition : 0.08;", "max_transition : 0.25;");
  ASSERT_TRUE(WriteTextFile(liberty_path, liberty));
  // With max_sink_tran=0.03 and max_buf_tran=0.12, the root input slew of 0.06 exceeds
  // max_sink_tran but is legal under max_buf_tran for preexisting stage input boundary_buf/A.
  ASSERT_TRUE(WriteTextFile(external_idb.configPath(), R"json({
  "root_input_slew": 0.06,
  "max_cap": 1.0,
  "max_buf_tran": 0.12,
  "max_sink_tran": 0.03,
  "max_fanout": 8,
  "routing_layer": [1],
  "buffer_type": ["BUF_X1"]
})json"));
  ASSERT_TRUE(WriteTextFile(dir / "native.sdc", "create_clock -name native_clk -period 10 [get_ports clk_in]\n"));
  const auto init = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_TRUE(init.ok()) << init.message;

  const auto synthesis = icts::Synthesis::run();
  ASSERT_TRUE(synthesis.success) << synthesis.failure_reason;
}

TEST(CTSAPILifecycleTest, MultiArcIntermediateSlewViolationIsCaughtAtCommit)
{
  const ScopedNativeClockExternalIdb external_idb("fully_covered_traced");
  ASSERT_TRUE(external_idb.ready());
  const auto dir = external_idb.configPath().parent_path();
  const auto liberty_path = dir / "native.lib";
  std::ifstream lib_in(liberty_path);
  std::string liberty((std::istreambuf_iterator<char>(lib_in)), std::istreambuf_iterator<char>());
  const auto timing_pos = liberty.find("timing () {");
  ASSERT_NE(timing_pos, std::string::npos);
  const std::string end_marker = "      }\n      internal_power () {";
  const auto timing_end = liberty.find(end_marker, timing_pos);
  ASSERT_NE(timing_end, std::string::npos);
  const std::string multi_timing = R"lib(timing () {
        related_pin : "A";
        timing_sense : positive_unate;
        cell_rise (delay_template) { index_1 ("0.01, 1.0"); index_2 ("0.01, 1.0"); values ("0.030, 0.030", "0.030, 0.030"); }
        rise_transition (delay_template) { index_1 ("0.01, 1.0"); index_2 ("0.01, 1.0"); values ("0.020, 0.020", "0.020, 0.020"); }
        cell_fall (delay_template) { index_1 ("0.01, 1.0"); index_2 ("0.01, 1.0"); values ("0.030, 0.030", "0.030, 0.030"); }
        fall_transition (delay_template) { index_1 ("0.01, 1.0"); index_2 ("0.01, 1.0"); values ("0.020, 0.020", "0.020, 0.020"); }
      }
      timing () {
        related_pin : "A";
        timing_sense : positive_unate;
        cell_rise (delay_template) { index_1 ("0.01, 1.0"); index_2 ("0.01, 1.0"); values ("0.050, 0.050", "0.050, 0.050"); }
        rise_transition (delay_template) { index_1 ("0.01, 1.0"); index_2 ("0.01, 1.0"); values ("0.090, 0.090", "0.090, 0.090"); }
        cell_fall (delay_template) { index_1 ("0.01, 1.0"); index_2 ("0.01, 1.0"); values ("0.050, 0.050", "0.050, 0.050"); }
        fall_transition (delay_template) { index_1 ("0.01, 1.0"); index_2 ("0.01, 1.0"); values ("0.090, 0.090", "0.090, 0.090"); }
      }
      timing () {
        related_pin : "A";
        timing_sense : positive_unate;
        cell_rise (delay_template) { index_1 ("0.01, 1.0"); index_2 ("0.01, 1.0"); values ("0.080, 0.080", "0.080, 0.080"); }
        rise_transition (delay_template) { index_1 ("0.01, 1.0"); index_2 ("0.01, 1.0"); values ("0.030, 0.030", "0.030, 0.030"); }
        cell_fall (delay_template) { index_1 ("0.01, 1.0"); index_2 ("0.01, 1.0"); values ("0.080, 0.080", "0.080, 0.080"); }
        fall_transition (delay_template) { index_1 ("0.01, 1.0"); index_2 ("0.01, 1.0"); values ("0.030, 0.030", "0.030, 0.030"); }
      })lib";
  liberty.replace(timing_pos, timing_end - timing_pos + std::string("      }").size(), multi_timing);
  ASSERT_TRUE(WriteTextFile(liberty_path, liberty));
  ASSERT_TRUE(WriteTextFile(dir / "native.sdc",
                            "create_clock -name native_clk -period 10 [get_ports clk_in]\n"
                            "set_max_transition 0.06 [current_design]\n"));
  const auto init = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_TRUE(init.ok()) << init.message;

  const auto id = CTSDM.getClockTimingContext("native_clk", "clk_net");
  ASSERT_TRUE(id.has_value());
  const auto& sta = CTSDM.getFastSTA();
  const auto scope = sta.queryClockElectricalScope(*id);
  ASSERT_TRUE(scope.has_value());
  bool saw_output_violated = false;
  bool saw_sink_violated = false;
  for (const auto node : scope->node_ids) {
    const auto status = sta.querySlewStatus(*id, node);
    ASSERT_TRUE(status.has_value());
    if (status->node_name == "boundary_buf/Y") {
      saw_output_violated = status->violated && status->slew_ns >= 0.090 - 1e-6;
    } else if (status->node_name == "sink/CLK") {
      saw_sink_violated = status->violated && status->slew_ns >= 0.090 - 1e-6;
    }
  }
  EXPECT_TRUE(saw_output_violated);
  EXPECT_TRUE(saw_sink_violated);

  icts::SynthesisTraceSummary summary;
  summary.success = true;
  summary.outcome = icts::SynthesisOutcome::kFinished;
  const auto commit = CTSDM.commitSynthesis(CTSDM.cloneDesign(), CTSDM.getClockLayout(), summary, true);
  EXPECT_FALSE(commit.ok());
  EXPECT_NE(commit.message.find("fast_sta_synthesis_electrical_failed"), std::string::npos) << commit.message;
}

TEST(CTSAPILifecycleTest, NativeScopedElectricalLimitsBindDriverAndLoadPinsAtCommit)
{
  const ScopedNativeClockExternalIdb external_idb("fully_covered_traced");
  ASSERT_TRUE(external_idb.ready());
  const auto dir = external_idb.configPath().parent_path();
  const auto liberty_path = dir / "native.lib";
  std::ifstream source(liberty_path);
  std::string liberty((std::istreambuf_iterator<char>(source)), std::istreambuf_iterator<char>());
  const std::string slew = R"(values ("0.02, 0.03", "0.03, 0.04"))";
  for (auto at = liberty.find(slew); at != std::string::npos; at = liberty.find(slew, at)) {
    liberty.replace(at, slew.size(), R"(values ("0.06, 0.06", "0.06, 0.06"))");
  }
  ASSERT_TRUE(WriteTextFile(liberty_path, liberty));
  ASSERT_TRUE(WriteTextFile(dir / "native.sdc",
                            "create_clock -name native_clk -period 10 [get_ports clk_in]\n"
                            "set_max_transition 0.10 [current_design]\n"
                            "set_max_transition 0.03 [get_lib_pins */BUF_X1/Y]\n"
                            "set_max_capacitance 0.009 [get_lib_pins */BUF_X1/Y]\n"
                            "set_max_capacitance 0.008 [get_pins boundary_buf/A]\n"));
  const auto init = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_TRUE(init.ok()) << init.message;
  const auto id = CTSDM.getClockTimingContext("native_clk", "clk_net");
  ASSERT_TRUE(id);
  const auto& sta = CTSDM.getFastSTA();
  const auto scope = sta.queryClockElectricalScope(*id);
  ASSERT_TRUE(scope);
  std::map<std::string, double> caps;
  for (const auto net : scope->net_ids) {
    const auto cap = sta.queryCapStatus(*id, net);
    ASSERT_TRUE(cap);
    EXPECT_TRUE(cap->violated);
    caps.emplace(cap->net_name, cap->max_cap_pf);
  }
  EXPECT_EQ(caps, (std::map<std::string, double>{{"clk_net", 0.008}, {"fully_covered_leaf", 0.009}}));
  bool checked_output = false;
  for (const auto pin : scope->node_ids) {
    const auto slew_status = sta.querySlewStatus(*id, pin);
    ASSERT_TRUE(slew_status);
    if (slew_status->node_name == "boundary_buf/Y") {
      checked_output = true;
      EXPECT_DOUBLE_EQ(slew_status->max_slew_ns, 0.03);
      EXPECT_TRUE(slew_status->violated);
    }
  }
  EXPECT_TRUE(checked_output);
  icts::SynthesisTraceSummary summary;
  summary.success = true;
  summary.outcome = icts::SynthesisOutcome::kFinished;
  const auto commit = CTSDM.commitSynthesis(CTSDM.cloneDesign(), CTSDM.getClockLayout(), summary, true);
  EXPECT_FALSE(commit.ok());
  EXPECT_NE(commit.message.find("fast_sta_synthesis_electrical_failed"), std::string::npos) << commit.message;
}

TEST(CTSAPILifecycleTest, NativeTristateEnableNetworkProtectsClockOutputThroughSynthesis)
{
  const ScopedNativeClockExternalIdb external_idb("fully_covered_traced", true);
  ASSERT_TRUE(external_idb.ready());
  const auto dir = external_idb.configPath().parent_path();
  ASSERT_TRUE(WriteTextFile(external_idb.configPath(), R"json({
  "root_input_slew": 0.02, "max_cap": 1.0, "max_sink_tran": 1.0,
  "max_fanout": 8, "routing_layer": [1], "buffer_type": ["BUF_X2"]
})json"));
  auto* layout = dmInst->get_idb_layout();
  auto* master = layout->get_cell_master_list()->find_cell_master("BUF_X1");
  ASSERT_NE(master, nullptr);
  auto* enable = master->add_term("OE");
  enable->set_direction(idb::IdbConnectDirection::kInput);
  auto* shape = enable->add_port()->add_layer_shape();
  shape->set_layer(layout->get_layers()->find_layer("M1"));
  shape->add_rect(450, 450, 550, 550);
  const auto liberty_path = dir / "native.lib";
  std::ifstream liberty_stream(liberty_path);
  std::string liberty((std::istreambuf_iterator<char>(liberty_stream)), std::istreambuf_iterator<char>());
  const auto cell = liberty.find("cell (BUF_X1)");
  const auto output = liberty.find("pin (Y)", cell);
  const auto function = liberty.find("function : \"A\";", output);
  ASSERT_NE(function, std::string::npos);
  liberty.insert(function, "three_state : \"!OE\";\n      ");
  liberty.insert(output, "pin (OE) { direction : input; capacitance : 0.01; }\n    ");
  ASSERT_TRUE(WriteTextFile(liberty_path, liberty));
  const auto def_path = dir / "native.def";
  std::ifstream def_stream(def_path);
  std::string def((std::istreambuf_iterator<char>(def_stream)), std::istreambuf_iterator<char>());
  ASSERT_NE(def.find("PINS 1 ;"), std::string::npos);
  ASSERT_NE(def.find("NETS 2 ;"), std::string::npos);
  def.replace(def.find("PINS 1 ;"), 8U, "PINS 2 ;");
  def.insert(def.find("END PINS"), "- gate_enable + NET enable_net + DIRECTION INPUT + LAYER M1 ( -25 -25 ) ( 25 25 ) + PLACED ( 100 500 ) N ;\n");
  def.replace(def.find("NETS 2 ;"), 8U, "NETS 3 ;");
  def.insert(def.find("END NETS"), "- enable_net ( PIN gate_enable ) ( boundary_buf OE ) + USE SIGNAL ;\n");
  ASSERT_TRUE(WriteTextFile(def_path, def));
  ASSERT_TRUE(dmInst->readDef(def_path.string()));
  dmInst->get_idb_design()->get_instance_list()->find_instance("sink")->set_as_flip_flop_flag();
  ASSERT_TRUE(WriteTextFile(dir / "native.sdc",
                            "create_clock -name native_clk -period 10 [get_pins boundary_buf/Y]\n"
                            "set_case_analysis 1 [get_ports gate_enable]\n"
                            "set_dont_touch_network [get_ports gate_enable]\n"));
  const auto init = icts::CTSAPI::init(external_idb.configPath().string(), external_idb.workDir().string());
  ASSERT_TRUE(init.ok()) << init.message;
  EXPECT_TRUE(CTSDM.getDesign().dont_touch_nets().contains("fully_covered_leaf"));
  EXPECT_TRUE(CTSDM.getDesign().dont_touch_insts().contains("boundary_buf"));
  const auto synthesis = icts::Synthesis::run();
  ASSERT_TRUE(synthesis.success) << synthesis.failure_reason;
  EXPECT_EQ(synthesis.inserted_inst_count, 0U);
  EXPECT_TRUE(std::ranges::any_of(synthesis.domain_status, [](const auto& domain) -> bool { return domain.detail == "dont_touch_net_preserved"; }));
  const auto* net = CTSDM.getDesign().findNet("fully_covered_leaf");
  ASSERT_NE(net, nullptr);
  EXPECT_EQ(icts::Design::getPinFullName(net->get_driver()), "boundary_buf/Y");
  ASSERT_EQ(net->get_loads().size(), 1U);
  EXPECT_EQ(icts::Design::getPinFullName(net->get_loads().front()), "sink/CLK");
}

}  // namespace
}  // namespace icts_test
