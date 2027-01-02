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
// SPDX-License-Identifier: MulanPSL-2.0
#include <array>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "UnifiedOptTestFixtures.hh"
#include "design/Design.hh"
#include "design/InstEditAuthority.hh"
#include "gtest/gtest.h"
#include "synthesis/optimization/ClockCheckpointDelta.hh"
#include "synthesis/optimization/ClockOptSession.hh"

namespace icts {

struct DesignClockGraphTestAccess
{
  static void recordResize(Design& design, ClockGateResizeReceipt receipt) { design._preexisting_clock_edits.gate_resizes.push_back(std::move(receipt)); }
  static auto mutableEdits(Design& design) -> PreexistingClockEdits& { return design._preexisting_clock_edits; }
  static void setConstraints(Design& design, bool resolved, std::set<std::string> dt_insts, std::set<std::string> so_insts, std::set<std::string> dt_nets,
                             std::set<std::string> c_nets)
  {
    design._edit_constraints_resolved = resolved;
    design._dont_touch_insts = std::move(dt_insts);
    design._size_only_insts = std::move(so_insts);
    design._dont_touch_nets = std::move(dt_nets);
    design._constrained_nets = std::move(c_nets);
  }
};

}  // namespace icts

namespace icts::optimization {
namespace {

auto MakeReceipt(const std::string& gate) -> ClockGateResizeReceipt
{
  ClockGateResizeReceipt receipt;
  receipt.gate = gate;
  return receipt;
}

using unified_opt_test_fixtures::OptimizationCheckpointTest;

void VerifySharedClockBufferUpgrade(Design& design, ClockLayout& layout)
{
  auto& wrapper = CTSDM.getWrapper();
  auto* inverter = wrapper.findLibertyCell("CAPTIGHTBUF");
  ASSERT_TRUE(inverter && inverter->isInverter());
  ASSERT_GT(wrapper.queryCellOutPinCapTableAxisMax("CAPTIGHTBUF"), wrapper.queryCellOutPinCapTableAxisMax("GOODBUF"));
  ASSERT_GT(wrapper.queryCellAreaUm2("CAPTIGHTBUF"), wrapper.queryCellAreaUm2("GOODBUF"));

  // A setup loss at sink shares the buffer with the resized neighbor heavy.
  auto receipt = MakeReceipt("heavy");
  receipt.resized_instances = {"heavy"};
  DesignClockGraphTestAccess::recordResize(design, std::move(receipt));
  FastStaGateBatch batch;
  batch.phase = FastStaGateBatch::Phase::kTrial;
  batch.failed_clock_pins = {"sink/CLK"};
  std::get<3>(batch.rejected) = FastStaTimingCheckKind::kSetup;
  ClockPlacementCache cache;
  const std::array<std::string, 2> candidates{"CAPTIGHTBUF", "CAPLOOSEBUF"};
  unsigned captures = 0;
  ASSERT_TRUE(RunClockGateTrial(design, layout, CTSDM.getDesign(), wrapper, &cache, nullptr, candidates, batch, [&] { return ++captures == 2; }));
  EXPECT_EQ(design.findInst("buffer")->get_cell_master(), "CAPLOOSEBUF");
}

TEST_F(OptimizationCheckpointTest, SharedClockBufferUpgradeSkipsLargerInverter)
{
  ASSERT_NO_FATAL_FAILURE(initialize(Scenario::kSharedBufferPolarity));
  const auto model = FastStaLiberty::extractBufferCell(CTSDM.getWrapper(), "CAPTIGHTBUF");
  ASSERT_TRUE(model && model->timing_arc.negative_unate);
  std::unique_ptr<Design> design;
  ClockLayout layout;
  ASSERT_NO_FATAL_FAILURE(prepare(design, layout));
  VerifySharedClockBufferUpgrade(*design, layout);
}

TEST_F(OptimizationCheckpointTest, SharedClockBufferUpgradeSkipsInverterWithOmittedTimingSense)
{
  ASSERT_NO_FATAL_FAILURE(initialize(Scenario::kSharedBufferOmittedSense));
  const auto model = FastStaLiberty::extractBufferCell(CTSDM.getWrapper(), "CAPTIGHTBUF");
  ASSERT_TRUE(model && model->timing_arc.positive_unate);
  std::unique_ptr<Design> design;
  ClockLayout layout;
  ASSERT_NO_FATAL_FAILURE(prepare(design, layout));
  VerifySharedClockBufferUpgrade(*design, layout);
}

class ClockPassTest : public ::testing::Test
{
 protected:
  std::unique_ptr<Design> design = std::make_unique<Design>();
  ClockLayout layout;
  std::optional<ClockOptContext> facts{std::in_place};
  std::optional<std::vector<ClockEvalState>> retained{std::in_place};
  ScopedFastStaContext context;
  FastStaGateBatch batch;
  EditCounts edits;
  std::vector<double> delay, area, recovered;
  std::vector<std::optional<std::size_t>> depth;
  std::vector<std::optional<double>> skew;
  std::vector<bool> reclaim, coupled, hidden, optimized;
  std::map<ClockOptKey, std::vector<ClockGateHoldCheck>> checks;
  ClockOptTrialState trial{CTSDM,   design,  layout, false,     nullptr, facts, retained, context, delay, area, depth, skew, recovered,
                           reclaim, coupled, hidden, optimized, checks,  batch, {},       {},      {},    {},   {},    {},   {}};
  ClockOptPassState pass{CTSDM, design, layout, false,     nullptr, facts, retained, context, batch, coupled, hidden, optimized, edits, delay,
                         area,  depth,  skew,   recovered, checks,  trial, {},       {},      {},    {},      {},     {},        {}};
};

TEST_F(ClockPassTest, ElectricalClosureSkipsLegalIndependentClocksWithTrackPromotion)
{
  auto tech = std::make_shared<ClockWireTechnology>();
  tech->dbu_per_um = 100;
  tech->layers.resize(2);
  tech->layers.front().preferred_pitch_dbu = 20;
  tech->layers.back().macro_bypass_eligible = true;
  tech->vias.emplace_back(ClockWireVia{});
  const std::array signals{ClockWireRect{100, 100, 200, 200}};
  const auto occupancy = ClockWireOccupancyMap::build({0, 0, 3200, 1600}, signals, *tech);
  ASSERT_TRUE(occupancy);
  const ClockRouteSegmentRc rc{.dbu_per_um = 100, .coupling_layer = DescribeClockWireCoupling(*tech, 0)};
  facts->routing = std::make_unique<RouteEstimator>(rc, ClockRouteObstructions{}, ClockRouteObstructions{},
                                                    std::make_shared<const ClockWireOccupancyMap>(*occupancy), tech);
  ASSERT_TRUE(facts->routing->hasTrackPromotion());
  for (const auto* name : {"first", "second"}) {
    design->makeClock(name, name);
    auto& clock = retained->emplace_back();
    clock.clock_name = name;
    clock.independent_routes = true;
    optimized.push_back(false);
    ASSERT_EQ(clock.violations.total(), 0U);
    EXPECT_EQ(pass.advance(Checkpoint::kElectricalClosure).physical, 0U);
    EXPECT_FALSE(optimized.back());
  }
  EXPECT_EQ(edits.physical, 0U);
}

TEST_F(ClockPassTest, FinalTimingRejectionRestoresPreResizeCheckpointAfterZeroEditClosure)
{
  using Phase = FastStaGateBatch::Phase;
  const FastStaGateBatch::Group group{"clk", "clk", FastStaLaunchRole::kRegister, FastStaTimingCheckKind::kSetup, false, false, false, 0U};
  const auto measure = [&](Phase phase, double slack) {
    batch.begin(phase, 2U);
    batch.observe(group, 1U, 1U, 0U, 0.5, 0.5, 0.5, 0.0, "sync");
    batch.observe(group, 1U, 1U, 1U, slack, slack, slack, 0.0, "sync");
    return batch.finish();
  };
  ASSERT_TRUE(measure(Phase::kInput, -0.25));
  ASSERT_TRUE(measure(Phase::kReference, -0.25));
  const auto& state = batch.groups.at(group);
  const auto original_key = state.pages.at(0U).keys.back();

  std::vector<ClockCheckpoint> history;
  std::vector<ClockOptPassState::Progress> progress;
  std::vector<ClockOptKey> resized{{"earlier", "other_net"}};
  const ClockOptKey key{"clk", "net"};
  design->makeClock("clk", "net");
  design->makeInst("gate")->set_cell_master("initial");
  layout.ensureClock("clk", "net", 0U);
  auto& clock = retained->emplace_back();
  clock.clock_name = "clk";
  optimized.push_back(false);
  facts->path_limits[key].pins.push_back("gate/CK");
  CellPlacementEnvironment rows;
  rows.core = {0, 0, 40, 4};
  rows.rows.push_back({"row", "site", {0, 0}, 10, 1, 4, 4, 4, 4});
  const auto placement = LocalLegalization::prepareCellEnvironment(rows);
  facts->environment.placement = placement;

  ASSERT_EQ(pass.advanceWithCheckpoint(Checkpoint::kElectricalClosure, history, progress).physical, 0U);
  ASSERT_TRUE(history.empty());
  ASSERT_TRUE(progress.empty());

  const auto failure = pass.runPreCp2WithCheckpoint(history, progress, resized, [&]() -> std::optional<OptimizationSummary> {
    EXPECT_EQ(history.size(), 1U);
    EXPECT_EQ(progress.size(), 1U);
    design->findInst("gate")->set_cell_master("resized");
    DesignClockGraphTestAccess::recordResize(*design, MakeReceipt("gate"));
    layout.reset();
    EXPECT_TRUE(measure(Phase::kTrial, 0.1));
    const std::array relocated{LocalLegalization::CellPlacement{{4, 0}, CellOrientation::kN, {4, 4, {1, 1}, {3, 1}, "site"}}};
    facts->environment.placement = LocalLegalization::reserveCellPlacements(placement, relocated);
    facts->path_limits[key].pins.clear();
    facts->balancing_cells.insert("new_buffer");
    checks[key].emplace_back().minimum_slack_ns.emplace("gate_hold", 0.0);
    resized.push_back(key);
    return std::nullopt;
  });
  ASSERT_FALSE(failure);
  ASSERT_EQ(history.size(), 1U);
  ASSERT_EQ(history.back().pass, 0U);
  ASSERT_EQ(progress.size(), history.size());
  ASSERT_NE(state.pages.at(0U).keys.back(), original_key);
  ASSERT_EQ(state.retained[0].worst, 0.0);
  ASSERT_FALSE(batch.recovered.empty());
  ASSERT_NE(facts->environment.placement, placement);
  ASSERT_EQ(resized.size(), 2U);

  unsigned attempts = 0;
  EXPECT_TRUE(VerifyClockCheckpoints(design, layout, history, [&] {
    ++attempts;
    if (progress.size() != history.size() && !pass.restoreProgress(progress, &resized))
      return false;
    const bool accepted = measure(Phase::kFinal, -0.25);
    if (attempts == 1U) {
      EXPECT_FALSE(accepted);
      EXPECT_EQ(batch.reason, "new_negative");
    }
    return accepted;
  }));
  EXPECT_EQ(attempts, 2U);
  EXPECT_TRUE(history.empty());
  EXPECT_TRUE(progress.empty());
  EXPECT_EQ(design->findInst("gate")->get_cell_master(), "initial");
  EXPECT_TRUE(design->preexisting_clock_edits().gate_resizes.empty());
  EXPECT_NE(layout.findClock(0U), nullptr);
  EXPECT_EQ(state.pages.at(0U).keys.back(), original_key);
  EXPECT_EQ(state.retained[0].worst, -0.25);
  EXPECT_EQ(state.retained[1].sum, -0.25);
  EXPECT_EQ(facts->environment.placement, placement);
  EXPECT_EQ(facts->path_limits.at(key).pins, std::vector<std::string>{"gate/CK"});
  EXPECT_TRUE(facts->balancing_cells.empty());
  EXPECT_TRUE(checks.empty());
  EXPECT_EQ(resized, (std::vector<ClockOptKey>{{"earlier", "other_net"}}));
}

TEST_F(ClockPassTest, UncachedResizeRollbackRebuildsClockGraphAndRestoresResizeCount)
{
  auto* clock = design->makeClock("clk", "net");
  auto* source = design->makePin("src");
  auto* net = design->makeNet("net");
  source->set_type(PinType::kOut);
  source->set_net(net);
  net->set_driver(source);
  clock->set_clock_source(source);
  clock->set_clock_source_net(net);
  ASSERT_TRUE(design->rebuildClockDAG());
  std::vector<ClockCheckpoint> history;
  std::vector<ClockOptPassState::Progress> progress;
  std::vector<ClockOptKey> resized{{"earlier", "other_net"}};
  const ClockOptKey key{"clk", "net"};
  facts.emplace().path_limits[key].pins.emplace_back("src");
  const auto resize = [&]() -> std::optional<OptimizationSummary> {
    EXPECT_FALSE(progress.back().pre_resize_paths.has_value());
    EXPECT_FALSE(history.back().design->get_clock_dag().is_built());
    DesignClockGraphTestAccess::recordResize(*design, MakeReceipt("gate"));
    resized.push_back(key);
    return std::nullopt;
  };
  ASSERT_FALSE(pass.runPreCp2WithCheckpoint(history, progress, resized, resize, false));
  ASSERT_TRUE(VerifyClockCheckpoints(design, layout, history, [&]() -> bool { return history.empty() && pass.restoreProgress(progress, &resized); }));
  EXPECT_TRUE(design->get_clock_dag().is_valid());
  EXPECT_TRUE(design->preexisting_clock_edits().gate_resizes.empty());
  EXPECT_EQ(resized, (std::vector<ClockOptKey>{{"earlier", "other_net"}}));
}

TEST_F(ClockPassTest, LaterRollbackKeepsCertifiedGateChecksAndRestoresEditCounts)
{
  std::vector<ClockCheckpoint> history;
  std::vector<ClockOptPassState::Progress> progress;
  retained->emplace_back();
  optimized.push_back(false);
  DesignClockGraphTestAccess::recordResize(*design, MakeReceipt("gate"));
  const ClockOptKey key{"clk", "net"};
  checks[key].emplace_back().minimum_slack_ns.emplace("gate_hold", 0.125);
  ASSERT_TRUE(pass.saveCheckpoint(1U, history, progress));

  edits = {2U, 1U};
  optimized.front() = true;
  checks.clear();
  EXPECT_TRUE(VerifyClockCheckpoints(design, layout, history, [&]() -> bool { return progress.size() != history.size() && pass.restoreProgress(progress); }));
  EXPECT_EQ(edits.physical, 0U);
  EXPECT_EQ(edits.sizing, 0U);
  EXPECT_FALSE(optimized.front());
  ASSERT_EQ(checks.at(key).size(), 1U);
  EXPECT_EQ(checks.at(key).front().minimum_slack_ns.at("gate_hold"), 0.125);
}

TEST_F(ClockPassTest, PreResizeCheckpointSkipsIllegalClocksAndDropsUnusedSnapshots)
{
  std::vector<ClockCheckpoint> history;
  std::vector<ClockOptPassState::Progress> progress;
  std::vector<ClockOptKey> resized;
  auto& clock = retained->emplace_back();
  clock.violations.cap = 1;
  EXPECT_FALSE(pass.saveCheckpoint(0U, history, progress));
  EXPECT_TRUE(history.empty());
  EXPECT_TRUE(progress.empty());

  clock.violations.cap = 0;
  for (bool fail : {false, true}) {
    const auto failure = pass.runPreCp2WithCheckpoint(history, progress, resized, [&]() -> std::optional<OptimizationSummary> {
      EXPECT_EQ(history.size(), 1U);
      if (fail)
        return makeFailureSummary("resize_failed");
      return std::nullopt;
    });
    EXPECT_EQ(failure.has_value(), fail);
    EXPECT_TRUE(history.empty());
    EXPECT_TRUE(progress.empty());
  }
}

auto InstEditMatches(const PreexistingInstEdit& actual, const PreexistingInstEdit& expected) -> bool
{
  return actual.inst_name == expected.inst_name && actual.original_master == expected.original_master && actual.new_master == expected.new_master
         && actual.original_location == expected.original_location && actual.new_location == expected.new_location
         && actual.original_orientation == expected.original_orientation && actual.new_orientation == expected.new_orientation
         && actual.resize_input == expected.resize_input && actual.resize_output == expected.resize_output
         && actual.resize_pin_bindings == expected.resize_pin_bindings && actual.placement_only == expected.placement_only
         && actual.slot_width_dbu == expected.slot_width_dbu;
}

auto BufferMoveMatches(const ClockGateBufferMove& actual, const ClockGateBufferMove& expected) -> bool
{
  return actual.inst_name == expected.inst_name && actual.master == expected.master && actual.original_origin == expected.original_origin
         && actual.new_origin == expected.new_origin && actual.orientation == expected.orientation && actual.pin_nets == expected.pin_nets;
}

auto PreexistingEditsMatch(const PreexistingClockEdits& actual, const PreexistingClockEdits& expected) -> bool
{
  if (actual.inst_edits.size() != expected.inst_edits.size() || actual.gate_resizes.size() != expected.gate_resizes.size()
      || actual.absorbed_insts.size() != expected.absorbed_insts.size() || actual.absorbed_preexisting_net_names != expected.absorbed_preexisting_net_names
      || actual.rewired_preexisting_net_names != expected.rewired_preexisting_net_names) {
    return false;
  }
  for (const auto& [name, e_edit] : expected.inst_edits) {
    const auto it = actual.inst_edits.find(name);
    if (it == actual.inst_edits.end() || !InstEditMatches(it->second, e_edit))
      return false;
  }
  for (std::size_t i = 0; i < expected.gate_resizes.size(); ++i) {
    const auto& a = actual.gate_resizes[i];
    const auto& e = expected.gate_resizes[i];
    if (a.gate != e.gate || a.resized_instances != e.resized_instances || a.moved_neighbors != e.moved_neighbors
        || !std::ranges::equal(a.buffer_moves, e.buffer_moves, BufferMoveMatches)) {
      return false;
    }
  }
  for (const auto& [name, e_abs] : expected.absorbed_insts) {
    const auto it = actual.absorbed_insts.find(name);
    if (it == actual.absorbed_insts.end() || it->second.inst_name != e_abs.inst_name || it->second.pin_names != e_abs.pin_names)
      return false;
  }
  return true;
}

auto InstsMatch(const Design& actual, const Design& expected) -> bool
{
  const auto a_insts = actual.get_insts();
  const auto e_insts = expected.get_insts();
  if (a_insts.size() != e_insts.size())
    return false;
  for (std::size_t i = 0; i < e_insts.size(); ++i) {
    const bool same = a_insts[i]->get_name() == e_insts[i]->get_name() && a_insts[i]->get_cell_master() == e_insts[i]->get_cell_master()
                      && a_insts[i]->get_type() == e_insts[i]->get_type() && a_insts[i]->get_location() == e_insts[i]->get_location()
                      && a_insts[i]->get_pin_geometry() == e_insts[i]->get_pin_geometry() && a_insts[i]->get_orientation() == e_insts[i]->get_orientation()
                      && a_insts[i]->is_boundary_delay() == e_insts[i]->is_boundary_delay()
                      && a_insts[i]->get_placement_status() == e_insts[i]->get_placement_status() && a_insts[i]->is_dont_touch() == e_insts[i]->is_dont_touch()
                      && a_insts[i]->is_size_only() == e_insts[i]->is_size_only() && a_insts[i]->get_pins().size() == e_insts[i]->get_pins().size();
    if (!same)
      return false;
    for (std::size_t j = 0; j < e_insts[i]->get_pins().size(); ++j) {
      if (Design::getPinFullName(a_insts[i]->get_pins()[j]) != Design::getPinFullName(e_insts[i]->get_pins()[j]))
        return false;
    }
  }
  return true;
}

auto PinsMatch(const Design& actual, const Design& expected) -> bool
{
  const auto a_pins = actual.get_pins();
  const auto e_pins = expected.get_pins();
  if (a_pins.size() != e_pins.size())
    return false;
  for (std::size_t i = 0; i < e_pins.size(); ++i) {
    const auto* a_net = a_pins[i]->get_net();
    const auto* e_net = e_pins[i]->get_net();
    const bool same_net = (a_net == nullptr) == (e_net == nullptr) && (a_net == nullptr || a_net->get_name() == e_net->get_name());
    if (Design::getPinFullName(a_pins[i]) != Design::getPinFullName(e_pins[i]) || a_pins[i]->get_type() != e_pins[i]->get_type()
        || a_pins[i]->get_location() != e_pins[i]->get_location() || a_pins[i]->is_io() != e_pins[i]->is_io() || !same_net) {
      return false;
    }
  }
  return true;
}

auto PinVectorsMatch(const std::vector<Pin*>& actual, const std::vector<Pin*>& expected) -> bool
{
  if (actual.size() != expected.size())
    return false;
  for (std::size_t i = 0; i < expected.size(); ++i) {
    if (Design::getPinFullName(actual[i]) != Design::getPinFullName(expected[i]))
      return false;
  }
  return true;
}

auto NetsMatch(const Design& actual, const Design& expected) -> bool
{
  const auto a_nets = actual.get_nets();
  const auto e_nets = expected.get_nets();
  if (a_nets.size() != e_nets.size())
    return false;
  for (std::size_t i = 0; i < e_nets.size(); ++i) {
    if (a_nets[i]->get_name() != e_nets[i]->get_name() || Design::getPinFullName(a_nets[i]->get_driver()) != Design::getPinFullName(e_nets[i]->get_driver())
        || a_nets[i]->has_external_pad_terminal_overlap() != e_nets[i]->has_external_pad_terminal_overlap()
        || !PinVectorsMatch(a_nets[i]->get_loads(), e_nets[i]->get_loads()) || !PinVectorsMatch(a_nets[i]->get_ignore_loads(), e_nets[i]->get_ignore_loads())) {
      return false;
    }
  }
  return true;
}

auto PropagationArcMatches(const ClockPropagationArc& actual, const ClockPropagationArc& expected) -> bool
{
  const bool same_inst
      = (actual.inst == nullptr) == (expected.inst == nullptr) && (actual.inst == nullptr || actual.inst->get_name() == expected.inst->get_name());
  return same_inst && Design::getPinFullName(actual.input_pin) == Design::getPinFullName(expected.input_pin)
         && Design::getPinFullName(actual.output_pin) == Design::getPinFullName(expected.output_pin) && actual.kind == expected.kind
         && actual.origin == expected.origin && actual.path_buffer_weight == expected.path_buffer_weight
         && actual.mode_selected_mux == expected.mode_selected_mux;
}

auto ClocksMatch(const Design& actual, const Design& expected) -> bool
{
  const auto a_clocks = actual.get_clocks();
  const auto e_clocks = expected.get_clocks();
  if (a_clocks.size() != e_clocks.size())
    return false;
  for (std::size_t i = 0; i < e_clocks.size(); ++i) {
    const auto* a_src = a_clocks[i]->get_clock_source();
    const auto* e_src = e_clocks[i]->get_clock_source();
    const bool same_src = (a_src == nullptr) == (e_src == nullptr) && (a_src == nullptr || Design::getPinFullName(a_src) == Design::getPinFullName(e_src));
    const auto* a_src_net = a_clocks[i]->get_clock_source_net();
    const auto* e_src_net = e_clocks[i]->get_clock_source_net();
    const bool same_src_net = (a_src_net == nullptr) == (e_src_net == nullptr) && (a_src_net == nullptr || a_src_net->get_name() == e_src_net->get_name());
    const bool same_nets = a_clocks[i]->get_nets().size() == e_clocks[i]->get_nets().size()
                           && std::ranges::equal(a_clocks[i]->get_nets(), e_clocks[i]->get_nets(),
                                                 [](const Net* a, const Net* e) -> bool { return a->get_name() == e->get_name(); });
    const bool same = a_clocks[i]->get_clock_name() == e_clocks[i]->get_clock_name() && a_clocks[i]->get_clock_net_name() == e_clocks[i]->get_clock_net_name()
                      && a_clocks[i]->get_clock_period_ns() == e_clocks[i]->get_clock_period_ns()
                      && a_clocks[i]->get_clock_period_source() == e_clocks[i]->get_clock_period_source()
                      && a_clocks[i]->get_synthesis_region_suffix() == e_clocks[i]->get_synthesis_region_suffix() && same_src && same_src_net
                      && PinVectorsMatch(a_clocks[i]->get_loads(), e_clocks[i]->get_loads()) && same_nets
                      && std::ranges::equal(a_clocks[i]->get_propagation_arcs(), e_clocks[i]->get_propagation_arcs(), PropagationArcMatches);
    if (!same)
      return false;
  }
  return true;
}

auto ExpectDesignsEqual(const Design& actual, const Design& expected) -> void
{
  const bool constraints_ok = actual.edit_constraints_resolved() == expected.edit_constraints_resolved()
                              && actual.dont_touch_insts() == expected.dont_touch_insts() && actual.size_only_insts() == expected.size_only_insts()
                              && actual.dont_touch_nets() == expected.dont_touch_nets() && actual.constrained_nets() == expected.constrained_nets();
  EXPECT_TRUE(constraints_ok);
  EXPECT_TRUE(PreexistingEditsMatch(actual.preexisting_clock_edits(), expected.preexisting_clock_edits()));
  EXPECT_TRUE(InstsMatch(actual, expected));
  EXPECT_TRUE(PinsMatch(actual, expected));
  EXPECT_TRUE(NetsMatch(actual, expected));
  EXPECT_TRUE(ClocksMatch(actual, expected));
}

auto LayoutClockMatches(const ClockLayoutClock& actual, const ClockLayoutClock& expected) -> bool
{
  if (actual.clock_name != expected.clock_name || actual.nets.size() != expected.nets.size() || actual.insts.size() != expected.insts.size())
    return false;
  for (std::size_t j = 0; j < expected.nets.size(); ++j) {
    if (actual.nets[j].net_name != expected.nets[j].net_name || actual.nets[j].routed_segments.size() != expected.nets[j].routed_segments.size()
        || actual.nets[j].flyline_segments.size() != expected.nets[j].flyline_segments.size()) {
      return false;
    }
  }
  for (std::size_t j = 0; j < expected.insts.size(); ++j) {
    if (actual.insts[j].inst_name != expected.insts[j].inst_name || actual.insts[j].cell_master != expected.insts[j].cell_master
        || actual.insts[j].origin != expected.insts[j].origin) {
      return false;
    }
  }
  return true;
}

auto ExpectLayoutsEqual(const ClockLayout& actual, const ClockLayout& expected) -> void
{
  const bool header_ok = actual.get_design_dbu_per_um() == expected.get_design_dbu_per_um() && actual.isSynthesisComplete() == expected.isSynthesisComplete()
                         && actual.isInstantiationDone() == expected.isInstantiationDone() && actual.get_clocks().size() == expected.get_clocks().size();
  ASSERT_TRUE(header_ok);
  for (std::size_t i = 0; i < expected.get_clocks().size(); ++i)
    EXPECT_TRUE(LayoutClockMatches(actual.get_clocks()[i], expected.get_clocks()[i]));
}

auto BuildRichDeltaDesign(Design& design, ClockLayout& layout) -> void
{
  DesignClockGraphTestAccess::setConstraints(design, true, {"dt_cell"}, {"so_cell"}, {"dt_net"}, {"c_net"});
  auto* src = design.makePin("clk_port");
  src->set_type(PinType::kClock);
  src->set_location({0, 0});
  src->set_io(true);
  ASSERT_TRUE(design.indexPin(src));
  auto* root_net = design.makeNet("clk_root");
  root_net->set_driver(src);
  src->set_net(root_net);
  auto* obs_port = design.makePin("clk_obs_port");
  obs_port->set_type(PinType::kOut);
  obs_port->set_location({50, 0});
  obs_port->set_io(true);
  ASSERT_TRUE(design.indexPin(obs_port));
  root_net->add_ignore_load(obs_port);
  obs_port->set_net(root_net);
  root_net->set_external_pad_terminal_overlap(true);

  auto* gate = design.commitInst(std::make_unique<Inst>("icg0", "ICGX1", InstType::kClockGate, Point<int>{100, 100}));
  gate->set_placement_status(PlacementStatus::kPlaced);
  gate->set_master_pin_geometry(CellOrientation::kN);
  auto* g_in = design.commitPin(std::make_unique<Pin>("CK", PinType::kIn, Point<int>{110, 110}, gate));
  auto* g_out = design.commitPin(std::make_unique<Pin>("ECK", PinType::kOut, Point<int>{190, 110}, gate));
  gate->set_pins({g_in, g_out});
  root_net->add_load(g_in);
  g_in->set_net(root_net);

  auto* buf1 = design.commitInst(std::make_unique<Inst>("buf1", "BUFX4", InstType::kBuffer, Point<int>{300, 100}));
  buf1->set_placement_status(PlacementStatus::kPlaced);
  buf1->set_master_pin_geometry(CellOrientation::kN);
  buf1->set_boundary_delay(true);
  auto* b1_in = design.commitPin(std::make_unique<Pin>("A", PinType::kIn, Point<int>{310, 110}, buf1));
  auto* b1_out = design.commitPin(std::make_unique<Pin>("Y", PinType::kOut, Point<int>{390, 110}, buf1));
  buf1->set_pins({b1_in, b1_out});

  auto* mid_net = design.makeNet("n_mid");
  mid_net->set_driver(g_out);
  g_out->set_net(mid_net);
  mid_net->set_loads({b1_in});
  b1_in->set_net(mid_net);
  auto* detached_pin = design.makePin("detached_port");
  detached_pin->set_type(PinType::kOther);
  detached_pin->set_location({250, 110});
  detached_pin->set_io(true);
  ASSERT_TRUE(design.indexPin(detached_pin));
  detached_pin->set_net(mid_net);

  auto* ff = design.commitInst(std::make_unique<Inst>("ff0", "DFFX1", InstType::kFlipFlop, Point<int>{600, 100}));
  ff->set_placement_status(PlacementStatus::kPlaced);
  auto* ff_ck = design.commitPin(std::make_unique<Pin>("CLK", PinType::kClock, Point<int>{610, 110}, ff));
  ff->set_pins({ff_ck});
  auto* leaf_net = design.makeNet("n_leaf");
  leaf_net->set_driver(b1_out);
  b1_out->set_net(leaf_net);
  leaf_net->set_loads({ff_ck});
  ff_ck->set_net(leaf_net);

  auto* clock = design.makeClock("clk", "clk_root");
  clock->set_clock_period_ns(2.5);
  clock->set_clock_period_source("sdc");
  clock->set_synthesis_region_suffix("_r0");
  clock->set_clock_source(src);
  clock->set_clock_source_net(root_net);
  clock->set_loads({ff_ck});
  clock->add_net(root_net);
  clock->add_net(mid_net);
  clock->add_net(leaf_net);
  ASSERT_TRUE(clock->addPropagationArc({gate, g_in, g_out, ClockPropagationKind::kClockGate, ClockPropagationOrigin::kTracedInput}).ok());
  ASSERT_TRUE(clock->addPropagationArc({buf1, b1_in, b1_out, ClockPropagationKind::kBuffer, ClockPropagationOrigin::kSynthesized}).ok());
  ASSERT_TRUE(design.rebuildClockDAG());

  auto& edits = DesignClockGraphTestAccess::mutableEdits(design);
  PreexistingInstEdit shift{
      .inst_name = "icg0",
      .original_master = "ICGX1",
      .new_master = "ICGX2",
      .original_location = {80, 100},
      .new_location = {100, 100},
      .original_orientation = CellOrientation::kN,
      .new_orientation = CellOrientation::kFS,
      .resize_input = "CK",
      .resize_output = "ECK",
      .resize_pin_bindings = {{"CK", {"clk_root", ""}}, {"ECK", {"n_mid", ""}}},
      .placement_only = true,
      .slot_width_dbu = 1200,
  };
  edits.inst_edits.emplace("icg0", shift);
  edits.absorbed_insts.emplace("old_buf", AbsorbedPreexistingInst{"old_buf", {"old_buf/A", "old_buf/Y"}});
  edits.absorbed_preexisting_net_names.insert("old_net");
  edits.rewired_preexisting_net_names.insert("clk_root");

  layout.set_design_dbu_per_um(1000);
  layout.markSynthesisComplete(true);
  layout.markInstantiationDone(true);
  auto& lc = layout.ensureClock("clk", "clk_root", 0U);
  lc.nets.push_back({.clock_name = "clk",
                     .net_name = "n_leaf",
                     .role = LayoutNetRole::kSinkTree,
                     .routed_segments = {{.begin = {390, 110}, .end = {610, 110}}},
                     .flyline_segments = {{.begin = {390, 110}, .end = {610, 110}, .routed = false}}});
  lc.insts.push_back({.clock_name = "clk", .inst_name = "dup_inst", .cell_master = "BUFX4", .origin = {300, 100}});
  lc.insts.push_back({.clock_name = "clk", .inst_name = "dup_inst", .cell_master = "BUFX8", .origin = {400, 100}});
}

auto AssertRestoredStep(std::optional<std::pair<std::unique_ptr<Design>, ClockLayout>>& restored, const Design& expected_design,
                        const ClockLayout& expected_layout) -> void
{
  if (!restored.has_value()) {
    ADD_FAILURE() << "ApplyClockCheckpointDelta unexpectedly returned nullopt";
    return;
  }
  ASSERT_TRUE(restored->first->rebuildClockDAG());
  ExpectDesignsEqual(*restored->first, expected_design);
  ExpectLayoutsEqual(restored->second, expected_layout);
}

TEST(ClockCheckpointDeltaTest, ClockCheckpointDeltaRoundTripMatchesFullClone)
{
  auto s0_design = std::make_unique<Design>();
  ClockLayout s0_layout;
  ASSERT_NO_FATAL_FAILURE(BuildRichDeltaDesign(*s0_design, s0_layout));
  auto cur_design = s0_design->clone();
  cur_design->get_clocks().front()->set_synthesis_region_suffix("_r0");
  ClockLayout cur_layout = s0_layout;

  // Step 1: insert new buffer and net.
  auto* buf2 = cur_design->commitInst(std::make_unique<Inst>("buf2", "BUFX8", InstType::kBuffer, Point<int>{500, 100}));
  buf2->set_placement_status(PlacementStatus::kPlaced);
  buf2->set_master_pin_geometry(CellOrientation::kN);
  auto* b2_in = cur_design->commitPin(std::make_unique<Pin>("A", PinType::kIn, Point<int>{510, 110}, buf2));
  auto* b2_out = cur_design->commitPin(std::make_unique<Pin>("Y", PinType::kOut, Point<int>{590, 110}, buf2));
  buf2->set_pins({b2_in, b2_out});
  auto* ff_ck = cur_design->findPin("ff0/CLK");
  auto* leaf = cur_design->findNet("n_leaf");
  leaf->set_loads({b2_in});
  b2_in->set_net(leaf);
  auto* leaf2 = cur_design->makeNet("n_leaf2");
  leaf2->set_driver(b2_out);
  b2_out->set_net(leaf2);
  leaf2->set_loads({ff_ck});
  ff_ck->set_net(leaf2);
  cur_design->get_clocks().front()->add_net(leaf2);
  ASSERT_TRUE(cur_design->get_clocks().front()->addPropagationArc({buf2, b2_in, b2_out}).ok());
  cur_layout.get_clocks().front().nets.push_back({.clock_name = "clk", .net_name = "n_leaf2"});
  auto s1_ref_design = cur_design->clone();
  s1_ref_design->get_clocks().front()->set_synthesis_region_suffix("_r0");
  ClockLayout s1_ref_layout = cur_layout;
  auto delta_1_to_0 = CaptureClockCheckpointDelta(*s0_design, s0_layout, *cur_design, cur_layout);

  // Step 2: retire intermediate buf1 (shifts vector indices), record gate buffer move, and edit layout.
  auto* mid = cur_design->findNet("n_mid");
  mid->set_loads({b2_in});
  b2_in->set_net(mid);
  leaf->set_loads({});
  ASSERT_TRUE(cur_design->retireDisconnectedClockBuffer(*cur_design->get_clocks().front(), *cur_design->findInst("buf1"), *leaf, {}).valid);
  auto moved_receipt = MakeReceipt("icg0");
  moved_receipt.resized_instances = {"icg0"};
  moved_receipt.moved_neighbors = {"ff0"};
  moved_receipt.buffer_moves.push_back({.inst_name = "buf2",
                                        .master = "BUFX8",
                                        .original_origin = {480, 100},
                                        .new_origin = {500, 100},
                                        .orientation = CellOrientation::kN,
                                        .pin_nets = {{"A", "n_mid"}, {"Y", "n_leaf2"}}});
  DesignClockGraphTestAccess::recordResize(*cur_design, std::move(moved_receipt));
  cur_layout.get_clocks().front().insts.erase(cur_layout.get_clocks().front().insts.begin());
  auto s2_ref_design = cur_design->clone();
  s2_ref_design->get_clocks().front()->set_synthesis_region_suffix("_r0");
  ClockLayout s2_ref_layout = cur_layout;
  auto delta_2_to_1 = CaptureClockCheckpointDelta(*s1_ref_design, s1_ref_layout, *cur_design, cur_layout);

  // Step 3: modify buf2 master/location/orientation and preexisting edits.
  buf2->set_cell_master("BUFX16");
  buf2->set_location({520, 120});
  buf2->set_orientation(CellOrientation::kFN);
  DesignClockGraphTestAccess::mutableEdits(*cur_design).inst_edits.at("icg0").slot_width_dbu = 2400;
  DesignClockGraphTestAccess::recordResize(*cur_design, MakeReceipt("icg1"));
  auto delta_3_to_2 = CaptureClockCheckpointDelta(*s2_ref_design, s2_ref_layout, *cur_design, cur_layout);

  auto back2 = ApplyClockCheckpointDelta(*cur_design, cur_layout, *delta_3_to_2);
  ASSERT_NO_FATAL_FAILURE(AssertRestoredStep(back2, *s2_ref_design, s2_ref_layout));
  if (!back2.has_value())
    return;
  auto back1 = ApplyClockCheckpointDelta(*back2->first, back2->second, *delta_2_to_1);
  ASSERT_NO_FATAL_FAILURE(AssertRestoredStep(back1, *s1_ref_design, s1_ref_layout));
  if (!back1.has_value())
    return;
  auto back0 = ApplyClockCheckpointDelta(*back1->first, back1->second, *delta_1_to_0);
  ASSERT_NO_FATAL_FAILURE(AssertRestoredStep(back0, *s0_design, s0_layout));
}

TEST_F(ClockPassTest, CompactCheckpointFreesFullSnapshotAndSupportsMultiStepRollback)
{
  ASSERT_NO_FATAL_FAILURE(BuildRichDeltaDesign(*design, layout));
  if (!retained.has_value()) {
    ADD_FAILURE();
    return;
  }
  retained->emplace_back().clock_name = "clk";
  optimized.push_back(false);
  std::vector<ClockCheckpoint> history;
  std::vector<ClockOptPassState::Progress> progress;

  const auto push_step = [&](unsigned pass_idx, const std::function<void()>& mutate) -> void {
    ASSERT_TRUE(pass.saveCheckpoint(pass_idx, history, progress));
    mutate();
    ASSERT_TRUE(CompactClockCheckpoint(history.back(), *design, layout));
    EXPECT_EQ(history.back().design, nullptr);
    EXPECT_TRUE(history.back().layout.get_clocks().empty());
    EXPECT_NE(history.back().delta, nullptr);
  };
  push_step(1U, [&]() -> void {
    design->findInst("buf1")->set_cell_master("BUFX8");
    edits.physical = 1U;
    optimized.front() = true;
  });
  push_step(2U, [&]() -> void {
    // Simulate CP4 0-edit + leakage recovery swap on icg0.
    design->findInst("icg0")->set_cell_master("ICGX1_HVT");
    edits.physical = 2U;
  });
  push_step(3U, [&]() -> void {
    design->findInst("buf1")->set_cell_master("BUFX16");
    edits.physical = 3U;
  });
  ASSERT_EQ(history.size(), 3U);
  const auto baseline_before_rollback = ReconstructCheckpointSnapshot(*design, layout, history, 0U);
  if (!baseline_before_rollback.has_value()) {
    ADD_FAILURE();
    return;
  }
  EXPECT_TRUE(baseline_before_rollback->first->get_clock_dag().is_valid());
  EXPECT_EQ(baseline_before_rollback->first->findInst("buf1")->get_cell_master(), "BUFX4");
  EXPECT_EQ(baseline_before_rollback->first->findInst("icg0")->get_cell_master(), "ICGX1");

  unsigned attempts = 0U;
  EXPECT_TRUE(VerifyClockCheckpoints(design, layout, history, [&]() -> bool {
    ++attempts;
    if (progress.size() != history.size() && !pass.restoreProgress(progress))
      return false;
    return attempts == 3U;
  }));
  const bool restored_ok = attempts == 3U && history.size() == 1U && progress.size() == 1U && design->get_clock_dag().is_valid()
                           && design->findInst("buf1")->get_cell_master() == "BUFX8" && design->findInst("icg0")->get_cell_master() == "ICGX1"
                           && edits.physical == 1U;
  EXPECT_TRUE(restored_ok);

  // Verify shared resize baseline reconstruction from remaining compacted delta chain.
  const auto baseline = ReconstructCheckpointSnapshot(*design, layout, history, 0U);
  if (!baseline.has_value()) {
    ADD_FAILURE();
    return;
  }
  EXPECT_TRUE(baseline->first->get_clock_dag().is_valid());
  EXPECT_EQ(baseline->first->findInst("buf1")->get_cell_master(), "BUFX4");
  EXPECT_EQ(baseline->first->findInst("icg0")->get_cell_master(), "ICGX1");
}

auto MeasureTestBatch(FastStaGateBatch& batch, const FastStaGateBatch::Group& group, FastStaGateBatch::Phase phase, double slack) -> bool
{
  batch.begin(phase, 2U);
  batch.observe(group, 1U, 1U, 0U, 0.5, 0.5, 0.5, 0.0, "sync");
  batch.observe(group, 1U, 1U, 1U, slack, slack, slack, 0.0, "sync");
  return batch.finish();
}

struct Cp2PreCp2Case
{
  ClockOptPassState* pass;
  ClockLayout* layout;
  FastStaGateBatch* batch;
  const FastStaGateBatch::Group* group;
  ClockOptContext* facts;
  const ClockOptKey* key;
  std::vector<ClockCheckpoint>* history;
  std::vector<ClockOptPassState::Progress>* progress;
  std::vector<ClockOptKey>* resized;
};

auto VerifyCp2PlusNoOpPreCp2(Cp2PreCp2Case& c) -> void
{
  ASSERT_TRUE(c.pass->saveCheckpoint(0U, *c.history, *c.progress));
  c.pass->retained_design->findInst("buf1")->set_cell_master("BUFX8");
  const auto no_op_fail = c.pass->runPreCp2WithCheckpoint(*c.history, *c.progress, *c.resized, [&]() -> std::optional<OptimizationSummary> {
    EXPECT_TRUE(MeasureTestBatch(*c.batch, *c.group, FastStaGateBatch::Phase::kTrial, 0.1));
    c.resized->push_back(*c.key);
    return std::nullopt;
  });
  const bool post_noop_ok = !no_op_fail.has_value() && c.history->size() == 1U && c.history->back().delta != nullptr
                            && !c.progress->back().pre_resize_paths.has_value() && c.batch->groups.at(*c.group).retained[0].worst == -0.25
                            && *c.resized == std::vector<ClockOptKey>{{"earlier", "other"}} && !c.facts->path_limits.at(*c.key).windows.empty()
                            && !c.facts->path_limits.at(*c.key).window_merges.empty();
  EXPECT_TRUE(post_noop_ok);
  unsigned rollback_attempts = 0U;
  EXPECT_TRUE(VerifyClockCheckpoints(c.pass->retained_design, *c.layout, *c.history, [&]() -> bool {
    ++rollback_attempts;
    return c.progress->size() != c.history->size() && c.pass->restoreProgress(*c.progress, c.resized);
  }));
  EXPECT_TRUE(rollback_attempts == 2U && c.pass->retained_design->findInst("buf1")->get_cell_master() == "BUFX4");
}

auto VerifyCp2PlusEffectivePreCp2(Cp2PreCp2Case& c) -> void
{
  ASSERT_TRUE(c.pass->saveCheckpoint(0U, *c.history, *c.progress));
  c.pass->retained_design->findInst("buf1")->set_cell_master("BUFX8");
  const auto resize_fail = c.pass->runPreCp2WithCheckpoint(*c.history, *c.progress, *c.resized, [&]() -> std::optional<OptimizationSummary> {
    c.pass->retained_design->findInst("icg0")->set_cell_master("ICGX4");
    DesignClockGraphTestAccess::recordResize(*c.pass->retained_design, MakeReceipt("icg0"));
    EXPECT_TRUE(MeasureTestBatch(*c.batch, *c.group, FastStaGateBatch::Phase::kTrial, 0.1));
    c.facts->path_limits[*c.key].pins.clear();
    c.facts->path_limits[*c.key].windows.clear();
    c.facts->path_limits[*c.key].window_merges.clear();
    c.resized->push_back(*c.key);
    return std::nullopt;
  });
  const auto& pre_paths = c.progress->back().pre_resize_paths;
  if (resize_fail.has_value() || c.history->size() != 1U || c.history->back().delta == nullptr || !pre_paths.has_value()) {
    ADD_FAILURE();
    return;
  }
  const auto& saved_limits = pre_paths->at(*c.key);
  const bool saved_ok = saved_limits.pins == std::vector<std::string>{"ff0/CLK"} && saved_limits.windows.empty() && saved_limits.window_merges.empty();
  const bool rolled_back = VerifyClockCheckpoints(c.pass->retained_design, *c.layout, *c.history, [&]() -> bool {
    return c.progress->size() != c.history->size() && c.pass->restoreProgress(*c.progress, c.resized);
  });
  const bool all_ok
      = saved_ok && rolled_back && c.pass->retained_design->findInst("buf1")->get_cell_master() == "BUFX4"
        && c.pass->retained_design->findInst("icg0")->get_cell_master() == "ICGX1" && c.pass->retained_design->preexisting_clock_edits().gate_resizes.empty()
        && c.facts->path_limits.at(*c.key).pins == std::vector<std::string>{"ff0/CLK"} && *c.resized == std::vector<ClockOptKey>{{"earlier", "other"}};
  EXPECT_TRUE(all_ok);
}

TEST_F(ClockPassTest, Cp2EditPlusNoOpPreCp2DoesNotLeakPreResizePathsOrBreakChain)
{
  const FastStaGateBatch::Group group{"clk", "clk", FastStaLaunchRole::kRegister, FastStaTimingCheckKind::kSetup, false, false, false, 0U};
  ASSERT_TRUE(MeasureTestBatch(batch, group, FastStaGateBatch::Phase::kInput, -0.25));
  ASSERT_TRUE(MeasureTestBatch(batch, group, FastStaGateBatch::Phase::kReference, -0.25));
  const ClockOptKey key{"clk", "clk_root"};
  ASSERT_NO_FATAL_FAILURE(BuildRichDeltaDesign(*design, layout));
  if (!retained.has_value() || !facts.has_value()) {
    ADD_FAILURE();
    return;
  }
  retained->emplace_back().clock_name = "clk";
  optimized.push_back(false);
  auto& pl = facts->path_limits[key];
  pl.pins = {"ff0/CLK"};
  pl.windows.push_back({.launch_ref = 0U,
                        .capture = 0U,
                        .offset_ns = 0.1,
                        .kind = FastStaTimingCheckKind::kSetup,
                        .launch_edge = FastStaTransition::kRise,
                        .capture_edge = FastStaTransition::kRise});
  pl.window_merges.push_back({0U, 0U, 0.0, 0.0});

  std::vector<ClockCheckpoint> history;
  std::vector<ClockOptPassState::Progress> progress;
  std::vector<ClockOptKey> resized{{"earlier", "other"}};
  Cp2PreCp2Case ctx{&pass, &layout, &batch, &group, &*facts, &key, &history, &progress, &resized};
  ASSERT_NO_FATAL_FAILURE(VerifyCp2PlusNoOpPreCp2(ctx));
  ASSERT_NO_FATAL_FAILURE(VerifyCp2PlusEffectivePreCp2(ctx));
}

TEST_F(OptimizationCheckpointTest, VerifyColdReleaseReconstructsRoutingAndPlacementOnRollback)
{
  ASSERT_NO_FATAL_FAILURE(initialize(Scenario::kSharedBufferPolarity));
  std::unique_ptr<Design> design;
  ClockLayout layout;
  ASSERT_NO_FATAL_FAILURE(prepare(design, layout));
  ClockPlacementCache cache;
  ASSERT_TRUE(cache.refreshOccupied(*design, CTSDM.getWrapper()));
  auto facts_opt = captureFacts(CTSDM, &cache);
  if (!facts_opt.has_value()) {
    ADD_FAILURE();
    return;
  }
  auto& facts = *facts_opt;
  facts.environment.routing = facts.routing.get();
  facts.environment.masters = facts.masters;
  facts.environment.timing = facts.timing.has_value() ? &*facts.timing : nullptr;

  ScopedFastStaContext retained_context;
  captureClockPaths(CTSDM, *design, layout, facts.path_limits, retained_context);
  ASSERT_EQ(facts.path_limits.size(), 1U);
  auto& limits = facts.path_limits.begin()->second;
  if (limits.pins.empty())
    limits.pins.emplace_back("sink/CLK");
  limits.windows.push_back({.launch_ref = 0U,
                            .capture = 0U,
                            .offset_ns = 0.05,
                            .kind = FastStaTimingCheckKind::kSetup,
                            .launch_edge = FastStaTransition::kRise,
                            .capture_edge = FastStaTransition::kRise});
  limits.window_merges.push_back({0U, 0U, 0.0, 0.0});
  auto retained = collect(CTSDM, *design, layout, facts, retained_context);
  if (!retained.has_value() || !allLegal(*retained)) {
    ADD_FAILURE();
    return;
  }
  retained->front().windows_complete = false;
  const auto original_paths_count = retained->front().clock_paths.size();

  // Save & compact checkpoint, then perform cold release before verify.
  std::vector<ClockCheckpoint> history;
  history.emplace_back(1U, design->clone(Design::ClockGraphClone::kDeferRebuild), layout, design->get_clock_dag().is_built());
  const std::vector<bool> saved_windows_complete{retained->front().windows_complete};
  design->findInst("buffer")->set_cell_master("CAPLOOSEBUF");
  ASSERT_TRUE(CompactClockCheckpoint(history.back(), *design, layout));

  retained_context.reset();
  CTSDM.getFastSTA().releaseDriverResponseLoadResponses();
  facts.routing.reset();
  facts.environment.routing = nullptr;
  facts.environment.placement.reset();
  stripPathLimitWindows(facts.path_limits);
  cache.release();
  EXPECT_TRUE(facts.routing == nullptr && facts.path_limits.begin()->second.window_merges.empty());

  unsigned attempts = 0U;
  EXPECT_TRUE(VerifyClockCheckpoints(design, layout, history, [&]() -> bool {
    ++attempts;
    if (attempts == 1U)
      return false;
    facts.routing = buildClockRouteEstimator(CTSDM);
    facts.environment.routing = facts.routing.get();
    EXPECT_TRUE(cache.refreshOccupied(*design, CTSDM.getWrapper()));
    facts.environment.placement = cache.preparedOccupied(CTSDM.getWrapper());
    retained = collect(CTSDM, *design, layout, facts, retained_context);
    if (!retained.has_value() || !allLegal(*retained))
      return false;
    retained->front().windows_complete = saved_windows_complete.front();
    decltype(facts.path_limits) final_paths;
    ScopedFastStaContext final_ctx;
    captureClockPaths(CTSDM, *design, layout, final_paths, final_ctx);
    return final_paths.size() == retained->size();
  }));
  EXPECT_TRUE(attempts == 2U && design->findInst("buffer")->get_cell_master() == "GOODBUF");
  if (!retained.has_value()) {
    ADD_FAILURE();
    return;
  }
  EXPECT_TRUE(retained->front().clock_paths.size() == original_paths_count && !retained->front().windows_complete);
}

TEST(ClockCheckpointDeltaTest, CapturePinsDeltaHandlesMultipleShortFallbackPinNamesWithoutDanglingView)
{
  constexpr std::size_t kPinCount = 10U;
  auto before_design = std::make_unique<Design>();
  auto after_design = std::make_unique<Design>();
  for (std::size_t i = 0; i < kPinCount; ++i) {
    const std::string target_name = "u" + std::to_string(i);
    auto* b_inst = before_design->commitInst(std::make_unique<Inst>(target_name, "BUFX4", InstType::kBuffer, Point<int>{static_cast<int>(i) * 100, 0}));
    auto* b_pin = before_design->commitPin(std::make_unique<Pin>("A", PinType::kIn, Point<int>{static_cast<int>(i) * 100 + (i == 4U ? 25 : 10), 10}, b_inst));
    b_inst->set_pins({b_pin});

    // Index under a different initial name, then rename via set_name() so
    // _pin_full_name_by_pin disagrees with inst_name + "/" + pin_name and
    // forces PinFullNameView onto its fallback path for short SSO names ("u0/A".."u9/A").
    auto* a_inst
        = after_design->commitInst(std::make_unique<Inst>("x" + std::to_string(i), "BUFX4", InstType::kBuffer, Point<int>{static_cast<int>(i) * 100, 0}));
    auto* a_pin = after_design->commitPin(std::make_unique<Pin>("A", PinType::kIn, Point<int>{static_cast<int>(i) * 100 + 10, 10}, a_inst));
    a_inst->set_pins({a_pin});
    a_inst->set_name(target_name);
  }
  auto* extra_inst = before_design->commitInst(std::make_unique<Inst>("u10", "BUFX4", InstType::kBuffer, Point<int>{1000, 0}));
  auto* extra_pin = before_design->commitPin(std::make_unique<Pin>("A", PinType::kIn, Point<int>{1010, 10}, extra_inst));
  extra_inst->set_pins({extra_pin});

  ClockLayout empty_layout;
  const auto delta = CaptureClockCheckpointDelta(*before_design, empty_layout, *after_design, empty_layout);
  ASSERT_NE(delta, nullptr);
  auto restored = ApplyClockCheckpointDelta(*after_design, empty_layout, *delta);
  if (!restored.has_value()) {
    ADD_FAILURE() << "ApplyClockCheckpointDelta unexpectedly returned nullopt";
    return;
  }
  ExpectDesignsEqual(*restored->first, *before_design);
  ExpectLayoutsEqual(restored->second, empty_layout);
}

TEST(ClockCheckpointDeltaTest, DeltaFingerprintMismatchFailsClosed)
{
  auto before_design = std::make_unique<Design>();
  ClockLayout before_layout;
  ASSERT_NO_FATAL_FAILURE(BuildRichDeltaDesign(*before_design, before_layout));
  auto cur_design = before_design->clone();
  cur_design->get_clocks().front()->set_synthesis_region_suffix("_r0");
  ClockLayout cur_layout = before_layout;
  cur_design->findInst("buf1")->set_cell_master("BUFX8");

  std::vector<ClockCheckpoint> history;
  history.emplace_back(1U, before_design->clone(Design::ClockGraphClone::kDeferRebuild), before_layout, true);
  ASSERT_TRUE(CompactClockCheckpoint(history.back(), *cur_design, cur_layout));

  // Unrecorded bypass mutation on layout inst origin invalidates fingerprint.
  cur_layout.get_clocks().front().insts.front().origin = {350, 100};
  EXPECT_FALSE(ApplyClockCheckpointDelta(*cur_design, cur_layout, *history.back().delta).has_value());
  cur_layout.get_clocks().front().insts.front().origin = {300, 100};
  EXPECT_TRUE(ApplyClockCheckpointDelta(*cur_design, cur_layout, *history.back().delta).has_value());

  // Unrecorded bypass mutation on inst master invalidates the delta chain base state.
  cur_design->findInst("icg0")->set_cell_master("ICGX99");
  EXPECT_FALSE(ApplyClockCheckpointDelta(*cur_design, cur_layout, *history.back().delta).has_value());
  EXPECT_FALSE(VerifyClockCheckpoints(cur_design, cur_layout, history, []() -> bool { return false; }));
}

TEST_F(ClockPassTest, RunPreCp2FailsClosedWhenCompactedCheckpointUnpackFails)
{
  ASSERT_NO_FATAL_FAILURE(BuildRichDeltaDesign(*design, layout));
  if (!retained.has_value()) {
    ADD_FAILURE();
    return;
  }
  retained->emplace_back().clock_name = "clk";
  optimized.push_back(false);
  std::vector<ClockCheckpoint> history;
  std::vector<ClockOptPassState::Progress> progress;
  std::vector<ClockOptKey> resized;
  ASSERT_TRUE(pass.saveCheckpoint(0U, history, progress));
  design->findInst("buf1")->set_cell_master("BUFX8");
  ASSERT_TRUE(CompactClockCheckpoint(history.back(), *design, layout));
  // Mutate without recording so the compacted CP2 delta fails fingerprint verification.
  design->findInst("icg0")->set_cell_master("ICGX99");
  bool resize_called = false;
  const auto failure = pass.runPreCp2WithCheckpoint(history, progress, resized, [&]() -> std::optional<OptimizationSummary> {
    resize_called = true;
    return std::nullopt;
  });
  EXPECT_FALSE(resize_called);
  if (!failure.has_value()) {
    ADD_FAILURE() << "runPreCp2WithCheckpoint unexpectedly succeeded";
    return;
  }
  EXPECT_FALSE(failure->success);
  EXPECT_EQ(failure->reason, "unified_opt_pre_cp2_checkpoint_unpack_failed");
}

TEST_F(OptimizationCheckpointTest, OptimizeClockTreeEndToEndExercisesColdReleaseWithAndWithoutCache)
{
  ASSERT_NO_FATAL_FAILURE(initialize());
  for (const bool with_cache : {true, false}) {
    SCOPED_TRACE(with_cache);
    std::unique_ptr<Design> design;
    ClockLayout layout;
    ASSERT_NO_FATAL_FAILURE(prepare(design, layout));
    ClockPlacementCache cache;
    const auto summary = OptimizeClockTree(CTSDM, design, layout, true, nullptr, with_cache ? &cache : nullptr);
    ASSERT_TRUE(summary.success) << summary.reason;
    EXPECT_EQ(design->findInst("buffer")->get_cell_master(), "CAPLOOSEBUF");
    EXPECT_EQ(summary.accepted_edit_count, 1U);
  }
}

}  // namespace

TEST(ClockGateTrialRecoveryTest, CollectsRemainingGateResizeSourcesByUniqueGate)
{
  PreexistingClockEdits edits;
  edits.gate_resizes = {MakeReceipt("gate_a"), MakeReceipt("gate_a"), MakeReceipt("gate_b")};
  const auto remaining = CollectRemainingGateResizeSources(edits);
  EXPECT_EQ(remaining, (std::unordered_set<std::string>{"gate_a", "gate_b"}));
}

}  // namespace icts::optimization
