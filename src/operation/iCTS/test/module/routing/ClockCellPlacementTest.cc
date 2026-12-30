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
#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include "EccdbFixture.hh"
#include "service/geometry/PhysicalDesignService.h"
#include "session/ChipSession.h"
#include "data_manager/constraints/TimingConstraints.hh"
#include "data_manager/design/Clock.hh"
#include "data_manager/design/Design.hh"
#include "data_manager/design/Inst.hh"
#include "data_manager/design/Net.hh"
#include "data_manager/design/Pin.hh"
#include "data_manager/io/Wrapper.hh"
#include "routing/legalization/ClockCellPlacement.hh"

namespace icts_test {
namespace {
class ClockCellPlacementFixtureInterface : public testing::Test
{
 protected:
  auto SetUp() -> void override
  {
    _db.setDbUnit(1000);
    _site = _db.library().siteStorage().createSite({.name = "S", .width = 10, .height = 10, .site_class = eccdb::LibrarySiteClass::kCore});
    for (const int y : {0, 10}) {
      const auto row = _db.design().floorplanStorage().createRow({.name = y ? "FS" : "N",
                                                                  .site = _site,
                                                                  .origin = {0, y},
                                                                  .orientation = y ? eccdb::DesignOrientation::kFS : eccdb::DesignOrientation::kN,
                                                                  .repeat_count_x = 10,
                                                                  .repeat_count_y = 1,
                                                                  .step_x = 10,
                                                                  .flags = eccdb::DesignRowFlag::kHasDo | eccdb::DesignRowFlag::kHasStep});
      ASSERT_TRUE(row);
    }
    _layer
        = eccdb::TechLayerId{_db.technology().createRoutingLayer({.name = "M1"}, {.direction = eccdb::TechRoutingDirection::kHorizontal, .width = 2}).entity()};
    ASSERT_TRUE(_layer);
    _wrapper.init(_db.source());
    addMaster("BUF", 20);
    _clock = _design.makeClock("clk", "root");
    auto* source = _design.commitPin(std::make_unique<icts::Pin>("clk", icts::PinType::kIn, icts::Point<int>(0, 0), nullptr));
    source->set_io(true);
    _root = _design.makeNet("root");
    _root->set_driver(source);
    source->set_net(_root);
    _clock->set_clock_source(source);
    _clock->set_clock_source_net(_root);
    _clock->set_clock_period_ns(1.0);
    _clock->add_net(_root);
  }

  auto addMaster(const std::string& name, int width, bool symmetry_y = false) -> eccdb::LibraryCellMasterId
  {
    auto& lib = _db.library();
    const auto master = lib.cellMasterStorage().createCellMaster({.name = name,
                                                                  .type = eccdb::LibraryCellMasterType::kCore,
                                                                  .symmetry_x = true,
                                                                  .symmetry_y = symmetry_y,
                                                                  .site = _site,
                                                                  .width = static_cast<std::uint32_t>(width),
                                                                  .height = 10});
    for (bool input : {true, false}) {
      const int x = input ? 2 : width - 2;
      const int y = input ? 3 : 7;
      using Direction = eccdb::LibraryMasterTermDirection;
      const auto pin = lib.masterTermStorage().createMasterTerm(
          master, {.name = input ? "A" : "Y", .direction = input ? Direction::kInput : Direction::kOutput, .use = eccdb::LibraryMasterTermUse::kSignal});
      static_cast<void>(
          lib.masterPortStorage().createMasterPort(pin, {.layer_clauses = {{.layer = _layer, .geometry = {.rects = {{x - 1, y - 1, x + 1, y + 1}}}}}}));
    }
    return master;
  }

  auto addOriginal(const std::string& name, int x, int y, const std::string& master = "BUF") -> eccdb::DesignInstanceId
  {
    const auto instance = _nets.createInstance({.name = name,
                                                .master = _db.library().cellMasterStorage().findCellMaster(master),
                                                .origin = {x, y},
                                                .orientation = y == 10 ? eccdb::DesignOrientation::kFS : eccdb::DesignOrientation::kN,
                                                .placement_status = eccdb::DesignPlacementStatus::kFixed});
    EXPECT_TRUE(instance);
    return instance;
  }

  void setStatus(eccdb::DesignInstanceId id, eccdb::DesignPlacementStatus status)
  {
    auto value = _nets.instance(id);
    value.placement_status = status;
    _nets.updateInstance(id, value);
  }

  void makeBlock(eccdb::LibraryCellMasterId id)
  {
    auto& masters = _db.library().cellMasterStorage();
    auto value = masters.cellMaster(id);
    value.type = eccdb::LibraryCellMasterType::kBlock;
    masters.updateCellMaster(id, value);
  }

  auto bounds(eccdb::DesignInstanceId id) const -> eccdb::Rect
  {
    const eccdb::PhysicalDesignService physical(_db.context());
    const auto& master = physical.master(_nets.instance(id).master);
    const auto a = physical.placeInstanceMasterPoint(id, {0, 0});
    const auto b = physical.placeInstanceMasterPoint(id, {static_cast<int>(master.width), static_cast<int>(master.height)});
    return eccdb::Rect{a.x, a.y, b.x, b.y}.normalized();
  }

  auto addMovable(const std::string& master = "BUF") -> eccdb::DesignInstanceId
  {
    const auto neighbor = addOriginal("ordinary", 40, 0, master);
    setStatus(neighbor, eccdb::DesignPlacementStatus::kPlaced);
    for (auto pin : _nets.instanceTerms(neighbor)) {
      const auto& term = _db.library().masterTermStorage().masterTerm(_nets.instanceTerm(pin).master_term);
      _nets.connect(pin, _nets.createNet({.name = "data_" + term.name, .use = eccdb::DesignSignalUse::kSignal}));
    }
    return neighbor;
  }

  auto addGenerated(const std::string& name, icts::Point<int> origin, icts::InstType type = icts::InstType::kBuffer,
                    icts::ClockPropagationKind propagation_kind = icts::ClockPropagationKind::kBuffer) -> icts::Inst*
  {
    auto* inst = _design.commitInst(std::make_unique<icts::Inst>(name, "BUF", type, origin));
    inst->set_placement_status(icts::PlacementStatus::kUnplaced);
    auto* input = _design.commitPin(std::make_unique<icts::Pin>("A", icts::PinType::kIn, origin, inst));
    auto* output = _design.commitPin(std::make_unique<icts::Pin>("Y", icts::PinType::kOut, origin, inst));
    inst->add_pin(input);
    inst->add_pin(output);
    _root->add_load(input);
    input->set_net(_root);
    auto* leaf = _design.makeNet(name + "_leaf");
    leaf->set_driver(output);
    output->set_net(leaf);
    _clock->add_net(leaf);
    EXPECT_TRUE(
        _clock
            ->addPropagationArc(
                {.inst = inst, .input_pin = input, .output_pin = output, .kind = propagation_kind, .origin = icts::ClockPropagationOrigin::kSynthesized})
            .ok());
    return inst;
  }

  auto makeCanonical(icts::Inst& inst) -> void
  {
    inst.set_master_pin_geometry(icts::CellOrientation::kN);
    const auto origin = inst.get_location();
    _design.findPin(inst.get_name() + "/A")->set_location({origin.get_x() + 2, origin.get_y() + 3});
    _design.findPin(inst.get_name() + "/Y")->set_location({origin.get_x() + 18, origin.get_y() + 7});
  }

  icts::test::EccdbFixture _db;
  eccdb::DesignNetlistStorage& _nets = _db.design().netlistStorage();
  eccdb::LibrarySiteId _site;
  eccdb::TechLayerId _layer;
  icts::Wrapper _wrapper;
  icts::Design _design;
  icts::Clock* _clock = nullptr;
  icts::Net* _root = nullptr;
};

TEST_F(ClockCellPlacementFixtureInterface, PlacementHaloIsReservedAsAClockCellBlockage)
{
  makeBlock(addMaster("MACRO", 20));
  const auto id = addOriginal("macro", 40, 0, "MACRO");
  auto macro = _nets.instance(id);
  macro.flags |= eccdb::DesignInstanceFlag::kHasHalo;
  macro.halo = {.left = 5, .bottom = 3, .right = 7, .top = 9};
  _nets.updateInstance(id, macro);

  for (bool footprints_only : {true, false}) {
    const auto environment = _wrapper.queryClockPlacementEnvironment(footprints_only);
    ASSERT_TRUE(environment.has_value());
    ASSERT_EQ(environment->blockages.size(), 1U);
    EXPECT_EQ(environment->blockages.front().bounds, icts::Rect<int>(35, -3, 67, 19));
    EXPECT_FALSE(environment->blockages.front().soft);
  }

  macro.flags |= eccdb::DesignInstanceFlag::kHaloSoft;
  _nets.updateInstance(id, macro);
  auto environment = _wrapper.queryClockPlacementEnvironment();
  ASSERT_TRUE(environment);
  EXPECT_TRUE(environment->blockages.empty());

  macro.flags &= ~eccdb::DesignInstanceFlag::kHaloSoft;
  macro.halo = {};
  _nets.updateInstance(id, macro);
  environment = _wrapper.queryClockPlacementEnvironment();
  ASSERT_TRUE(environment);
  EXPECT_TRUE(environment->blockages.empty());

  macro.halo.right = std::numeric_limits<int32_t>::max();
  _nets.updateInstance(id, macro);
  EXPECT_FALSE(_wrapper.queryClockPlacementEnvironment());
}

TEST_F(ClockCellPlacementFixtureInterface, SynthesizedInverterIsAcceptedByGeneratedCellPlacement)
{
  auto* inverter = addGenerated("inv", {18, 7}, icts::InstType::kInverter, icts::ClockPropagationKind::kInverter);
  const auto plan = icts::PlanClockCellPlacements(_design, _wrapper, {{.inst_name = inverter->get_name()}});
  ASSERT_TRUE(plan.success) << plan.failure_reason;
  ASSERT_EQ(plan.updates.size(), 1U);
}

TEST_F(ClockCellPlacementFixtureInterface, DesiredAnchorAndDeclaredFacingArePlannedWithoutChangingTheLiveDesign)
{
  auto* inst = addGenerated("new", {78, 7});
  const auto plan = icts::PlanClockCellPlacements(
      _design, _wrapper, {{.inst_name = "new", .desired_output = icts::Point<int>(18, 13), .required_orientation = icts::CellOrientation::kFS}});
  ASSERT_TRUE(plan.success) << plan.failure_reason;
  ASSERT_EQ(plan.updates.size(), 1U);
  EXPECT_EQ(plan.updates[0].placement.origin, (icts::Point<int>(0, 10)));
  EXPECT_EQ(plan.updates[0].placement.orientation, icts::CellOrientation::kFS);
  EXPECT_EQ(inst->get_location(), (icts::Point<int>(78, 7)));
  EXPECT_EQ(inst->get_pin_geometry(), icts::InstPinGeometry::kStored);
}

TEST_F(ClockCellPlacementFixtureInterface, FeasibilityDefersMovableOverlapButKeepsTheFullMacroFootprint)
{
  const auto original = addOriginal("movable", 0, 0);
  setStatus(original, eccdb::DesignPlacementStatus::kPlaced);
  auto* inst = addGenerated("new", {0, 0});
  makeCanonical(*inst);
  EXPECT_TRUE(icts::ValidateClockCellPlacements(_design, _wrapper, {"new"}).valid);
  const auto planned = icts::PlanClockCellPlacements(_design, _wrapper, {{"new"}});
  ASSERT_TRUE(planned.success) << planned.failure_reason;
  EXPECT_NE(planned.updates.front().placement.origin, (icts::Point<int>(0, 0)));
  makeBlock(_nets.instance(original).master);
  EXPECT_FALSE(icts::ValidateClockCellPlacements(_design, _wrapper, {"new"}).valid);
  EXPECT_EQ(_nets.instance(original).origin.x, 0);
  EXPECT_EQ(_nets.instance(original).placement_status, eccdb::DesignPlacementStatus::kPlaced);
  EXPECT_EQ(inst->get_location(), (icts::Point<int>(0, 0)));
}

TEST_F(ClockCellPlacementFixtureInterface, ProvisionalClockOverlapIsNotAFinalPlacementCertificate)
{
  auto* first = addGenerated("first", {0, 0});
  auto* second = addGenerated("second", {0, 0});
  makeCanonical(*first);
  makeCanonical(*second);
  const auto feasible = icts::ValidateClockCellPlacements(_design, _wrapper, {"first", "second"});
  EXPECT_TRUE(feasible.valid) << feasible.failure_reason;
  // Planning still separates simultaneous initial anchors; feasibility does
  // not reject a later resize merely because external overlap removal is due.
  const auto planned = icts::PlanClockCellPlacements(_design, _wrapper, {{"first"}, {"second"}});
  ASSERT_TRUE(planned.success) << planned.failure_reason;
  EXPECT_NE(planned.updates[0].placement.origin, planned.updates[1].placement.origin);
}

TEST_F(ClockCellPlacementFixtureInterface, MovablePinMetalIsNotAnImmutablePreLegalizationObstacle)
{
  const auto original = addOriginal("movable", 0, 0);
  setStatus(original, eccdb::DesignPlacementStatus::kPlaced);
  const auto movable = _wrapper.queryPlacedPinRoutingMetal();
  if (!movable.has_value()) {
    FAIL() << "Expected owned pin metal for movable placement.";
    return;
  }
  ASSERT_FALSE(movable->empty());
  for (const auto& piece : *movable) {
    if (piece.inst_name == "movable") {
      EXPECT_FALSE(piece.hard_obstacle);
    }
  }
  std::unordered_set<std::string> movable_names;
  const auto obstacles = _wrapper.queryPlacedPinRoutingMetal(&movable_names);
  if (!obstacles.has_value()) {
    FAIL() << "Expected obstacles from queryPlacedPinRoutingMetal.";
  }
  EXPECT_TRUE(movable_names.contains("movable"));
  EXPECT_TRUE(std::ranges::none_of(*obstacles, [](const auto& piece) -> bool { return !piece.hard_obstacle; }));
  EXPECT_EQ(std::ranges::count_if(*movable, [](const auto& piece) -> bool { return piece.hard_obstacle; }), obstacles->size());
  setStatus(original, eccdb::DesignPlacementStatus::kFixed);
  const auto fixed = _wrapper.queryPlacedPinRoutingMetal(&movable_names);
  EXPECT_TRUE(movable_names.empty());
  if (!fixed.has_value()) {
    FAIL() << "Expected owned pin metal for fixed placement.";
    return;
  }
  for (const auto& piece : *fixed)
    EXPECT_TRUE(piece.hard_obstacle);
  setStatus(original, eccdb::DesignPlacementStatus::kPlaced);
  makeBlock(_nets.instance(original).master);
  const auto macro = _wrapper.queryPlacedPinRoutingMetal();
  if (!macro.has_value()) {
    FAIL() << "Expected owned pin metal for macro placement.";
    return;
  }
  for (const auto& piece : *macro)
    EXPECT_TRUE(piece.hard_obstacle);
}

TEST_F(ClockCellPlacementFixtureInterface, MacroRoutingObstructionsRetainPlacedOrientationAndHaveNoElectricalNet)
{
  const auto master = addMaster("MACRO", 20);
  makeBlock(master);
  _db.library().cellMasterStorage().setObs(master, {.layer_clauses = {{.layer = _layer, .geometry = {.rects = {{4, 2, 16, 6}}}}}});
  const auto inst = addOriginal("macro", 40, 10, "MACRO");
  ASSERT_EQ(_nets.instance(inst).orientation, eccdb::DesignOrientation::kFS);
  const auto metal = _wrapper.queryPlacedPinRoutingMetal();
  if (!metal.has_value()) {
    FAIL() << "Expected placed pin routing metal.";
  }
  std::size_t obstructions = 0U;
  for (const auto& piece : *metal) {
    if (piece.inst_name != "macro" || !piece.pin_name.empty())
      continue;
    ++obstructions;
    EXPECT_TRUE(piece.net_name.empty());
    EXPECT_TRUE(piece.hard_obstacle);
    EXPECT_EQ(piece.metal.layer_id,
              static_cast<int32_t>(eccdb::PhysicalDesignService(_db.context()).routingLevel(eccdb::TechRoutingLayerId{_layer.entity()}).value() - 1U));
    EXPECT_EQ(piece.metal.rect.xmin, 44);
    EXPECT_EQ(piece.metal.rect.ymin, 14);
    EXPECT_EQ(piece.metal.rect.xmax, 56);
    EXPECT_EQ(piece.metal.rect.ymax, 18);
  }
  EXPECT_EQ(obstructions, 1U);
}

TEST_F(ClockCellPlacementFixtureInterface, BlockedAnchorMovesOnlyAnAuthorizedNeighbourAndPublishesBothIndexesTogether)
{
  addMaster("WALL", 100);
  addOriginal("wall", 0, 10, "WALL");
  const auto neighbor = addMovable();
  makeCanonical(*addGenerated("new", {40, 0}));
  icts::SdcClockData constraints;
  constraints.edit_constraints_resolved = true;
  _design.applyEditConstraints(constraints);
  icts::ClockPlacementCache cache;
  const auto initial = cache.preparedOccupied(_wrapper);
  const auto trial = icts::PlanClockCellPlacements(_design, _wrapper, {{"new"}}, true, &cache);
  ASSERT_TRUE(trial.success) << trial.failure_reason;
  ASSERT_TRUE(trial.shifts);
  EXPECT_EQ(trial.updates.front().placement.origin, icts::Point<int>(40, 0));
  EXPECT_EQ(cache.preparedOccupied(_wrapper), initial);
  EXPECT_TRUE(_design.preexisting_clock_edits().inst_edits.empty());
  constraints.dont_touch_insts.insert("ordinary");
  _design.applyEditConstraints(constraints);
  EXPECT_FALSE(icts::ApplyClockCellPlacementPlan(_design, trial, &cache).valid);
  EXPECT_EQ(cache.preparedOccupied(_wrapper), initial);
  EXPECT_TRUE(_design.preexisting_clock_edits().inst_edits.empty());
  const auto protected_cell = icts::PlanClockCellPlacements(_design, _wrapper, {{"new"}}, true, &cache);
  ASSERT_TRUE(protected_cell.success);
  EXPECT_FALSE(protected_cell.shifts);
  EXPECT_NE(protected_cell.updates.front().placement.origin, icts::Point<int>(40, 0));
  constraints.dont_touch_insts.clear();
  _design.applyEditConstraints(constraints);
  const auto placed = icts::ApplyClockCellPlacementPlan(_design, trial, &cache);
  ASSERT_TRUE(placed.valid) << placed.failure_reason;
  EXPECT_NE(cache.preparedOccupied(_wrapper), initial);
  const auto& moves = _design.preexisting_clock_edits().inst_edits;
  ASSERT_EQ(moves.size(), 1U);
  const auto& move = moves.at("ordinary");
  EXPECT_TRUE(move.placement_only);
  EXPECT_EQ(move.new_location.get_y(), 0);
  EXPECT_EQ(move.new_orientation, move.original_orientation);
  EXPECT_EQ(std::abs(move.new_location.get_x() - 40), 20);
  EXPECT_EQ(move.slot_width_dbu, 20);
  EXPECT_EQ(_nets.instance(neighbor).origin.x, 40);
  EXPECT_FALSE(icts::ApplyClockCellPlacementPlan(_design, trial, &cache).valid);
}

TEST_F(ClockCellPlacementFixtureInterface, RepairCommitsOnlyRetainedSlotsAndRollsBackRejectedBatches)
{
  using Legal = icts::LocalLegalization;
  addMaster("WALL", 100);
  addOriginal("wall", 0, 10, "WALL");
  addMovable();
  icts::SdcClockData constraints;
  constraints.edit_constraints_resolved = true;
  _design.applyEditConstraints(constraints);
  icts::ClockPlacementCache cache;
  const auto initial = cache.preparedOccupied(_wrapper);
  const auto geometry = _wrapper.queryClockBufferGeometry("BUF", "A", "Y");
  ASSERT_TRUE(geometry);
  Legal::CellProblem request{
      .cells = {{.name = "driver", .desired_output = {58, 7}, .geometry = *geometry}}, .prepared_environment = initial, .additional_reserved_rects = {}};
  Legal::OccupiedRows clocks;
  const auto vacancy = clocks.plan(request);
  ASSERT_TRUE(vacancy.success);
  ASSERT_GT(vacancy.total_displacement, 10);
  {
    icts::ClockRowRepair trial(_design, _wrapper, {});
    const auto offer = trial.plan(clocks, request, {});
    ASSERT_TRUE(offer.success);
    EXPECT_EQ(offer.total_displacement, 0);
    EXPECT_TRUE(trial.stage(_design, vacancy.placements));
    EXPECT_TRUE(_design.preexisting_clock_edits().inst_edits.empty());
  }
  {
    icts::ClockRowRepair trial(_design, _wrapper, {});
    const auto offer = trial.plan(clocks, request, {});
    ASSERT_TRUE(trial.stage(_design, offer.placements));
    EXPECT_EQ(_design.preexisting_clock_edits().inst_edits.size(), 1U);
    EXPECT_EQ(cache.preparedOccupied(_wrapper), initial);
  }
  EXPECT_TRUE(_design.preexisting_clock_edits().inst_edits.empty());
  {
    icts::ClockRowRepair trial(_design, _wrapper, {});
    auto offer = trial.plan(clocks, request, {});
    offer.placements.push_back({{20, 0}, icts::CellOrientation::kN, *geometry});
    offer.placements.push_back({{60, 0}, icts::CellOrientation::kN, *geometry});
    EXPECT_FALSE(trial.stage(_design, offer.placements));
  }
  EXPECT_TRUE(_design.preexisting_clock_edits().inst_edits.empty());
  {
    icts::ClockRowRepair trial(_design, _wrapper, {});
    const auto offer = trial.plan(clocks, request, {});
    ASSERT_TRUE(trial.stage(_design, offer.placements));
    trial.commit(cache);
  }
  ASSERT_EQ(_design.preexisting_clock_edits().inst_edits.size(), 1U);
  request.prepared_environment = cache.preparedOccupied(_wrapper);
  EXPECT_NE(request.prepared_environment, initial);
  EXPECT_EQ(clocks.plan(request).total_displacement, 0);
  request.cells.front().desired_output = _design.preexisting_clock_edits().inst_edits.at("ordinary").new_location + geometry->output_offset_dbu;
  EXPECT_GT(clocks.plan(request).total_displacement, 0);
}

TEST_F(ClockCellPlacementFixtureInterface, RechecksShiftedMirrorsOnTheirOriginalRowWithoutAllowingOverlaps)
{
  addMaster("MIRROR", 20, true);
  icts::ClockPlacementCache cache;
  icts::PreexistingInstEdit edit{.inst_name = "left",
                                 .original_master = "MIRROR",
                                 .new_master = "MIRROR",
                                 .original_location = {0, 0},
                                 .new_location = {20, 0},
                                 .original_orientation = icts::CellOrientation::kFN,
                                 .new_orientation = icts::CellOrientation::kFN,
                                 .placement_only = true,
                                 .slot_width_dbu = 20};
  auto second = edit;
  second.inst_name = "right";
  second.original_location = {50, 0};
  second.new_location = {40, 0};
  EXPECT_TRUE(icts::ValidateClockGateResizePlacements(_design, _wrapper, {edit, second}, nullptr, &cache).valid);
  second.new_location = {30, 0};
  EXPECT_FALSE(icts::ValidateClockGateResizePlacements(_design, _wrapper, {edit, second}, nullptr, &cache).valid);
  second.new_location = {40, 10};
  EXPECT_FALSE(icts::ValidateClockGateResizePlacements(_design, _wrapper, {edit, second}, nullptr, &cache).valid);
}

TEST_F(ClockCellPlacementFixtureInterface, NearbyContiguousVacancyTakesPrecedenceOverMovingExistingCells)
{
  addMaster("SMALL", 10);
  addMovable("SMALL");
  makeCanonical(*addGenerated("new", {40, 0}));
  icts::SdcClockData constraints;
  constraints.edit_constraints_resolved = true;
  _design.applyEditConstraints(constraints);
  icts::ClockPlacementCache cache;
  const auto plan = icts::PlanClockCellPlacements(_design, _wrapper, {{"new"}}, true, &cache);
  ASSERT_TRUE(plan.success) << plan.failure_reason;
  EXPECT_FALSE(plan.shifts);
  EXPECT_NE(plan.updates.front().placement.origin, icts::Point<int>(40, 0));
}

TEST_F(ClockCellPlacementFixtureInterface, FullPlacementFindsSpaceBeyondOccupiedLocalWindow)
{
  addMaster("FILL", 80);
  for (const int y : {0, 10}) {
    const auto original = addOriginal(y == 0 ? "lower" : "upper", 0, y, "FILL");
    setStatus(original, eccdb::DesignPlacementStatus::kPlaced);
  }
  addGenerated("first", {0, 0});
  addGenerated("second", {0, 0});
  icts::ClockPlacementCache cache;
  const auto plan = icts::PlanClockCellPlacements(_design, _wrapper, {{"first"}, {"second"}}, true, &cache);
  ASSERT_TRUE(plan.success) << plan.failure_reason;
  ASSERT_EQ(plan.updates.size(), 2U);
  EXPECT_EQ(plan.updates[0].placement.origin.get_x(), 80);
  EXPECT_EQ(plan.updates[1].placement.origin.get_x(), 80);
  EXPECT_NE(plan.updates[0].placement.origin.get_y(), plan.updates[1].placement.origin.get_y());
}

TEST_F(ClockCellPlacementFixtureInterface, FreeGeneratedPlanNormalizesPinsAndPreservesEveryOriginalObject)
{
  addMaster("BLOCKER", 100);
  const auto bottom = addOriginal("bottom", 0, 0, "BLOCKER");
  const auto original = addOriginal("original", 0, 10);
  ASSERT_EQ(bounds(original).ll_y, 10);
  ASSERT_EQ(bounds(original).ur_y, 20);
  ASSERT_EQ(bounds(bottom).ur_x, 100);
  auto* inst = addGenerated("new", {18, 13});
  const auto plan = icts::PlanClockCellPlacements(_design, _wrapper, {{"new"}});
  ASSERT_TRUE(plan.success) << plan.failure_reason;
  ASSERT_EQ(plan.updates.size(), 1U);
  const auto applied = icts::ApplyClockCellPlacementPlan(_design, plan);
  ASSERT_TRUE(applied.valid) << applied.failure_reason;
  EXPECT_EQ(inst->get_location(), (icts::Point<int>(20, 10)));
  EXPECT_EQ(inst->get_orientation(), icts::CellOrientation::kFS);
  EXPECT_EQ(inst->get_pin_geometry(), icts::InstPinGeometry::kMaster);
  EXPECT_EQ(_design.findPin("new/A")->get_location(), (icts::Point<int>(22, 17)));
  EXPECT_EQ(_design.findPin("new/Y")->get_location(), (icts::Point<int>(38, 13)));
  EXPECT_EQ(_nets.instance(original).origin.x, 0);
  EXPECT_EQ(_nets.instance(original).origin.y, 10);
  EXPECT_EQ(_nets.instance(original).placement_status, eccdb::DesignPlacementStatus::kFixed);
  EXPECT_EQ(_nets.instance(bottom).origin.x, 0);
  EXPECT_TRUE(icts::ValidateClockCellPlacements(_design, _wrapper, {"new"}).valid);
}

TEST_F(ClockCellPlacementFixtureInterface, FreePlanCannotInferMovementAuthorityForAFixedGeneratedCell)
{
  auto* inst = addGenerated("new", {0, 0});
  inst->set_placement_status(icts::PlacementStatus::kFixed);
  const auto plan = icts::PlanClockCellPlacements(_design, _wrapper, {{"new"}});
  EXPECT_FALSE(plan.success);
  EXPECT_TRUE(plan.updates.empty());
  EXPECT_NE(plan.failure_reason.find("clock_cell_move_forbidden:"), std::string::npos);
}

TEST_F(ClockCellPlacementFixtureInterface, GeneratedNameCannotRemoveAnOriginalObstacle)
{
  const auto original = addOriginal("new", 0, 0);
  addGenerated("new", {0, 0});
  const auto plan = icts::PlanClockCellPlacements(_design, _wrapper, {{"new"}});
  EXPECT_FALSE(plan.success);
  EXPECT_TRUE(plan.updates.empty());
  EXPECT_EQ(plan.failure_reason, "clock_cell_input_object_collision:new");
  const auto collision = icts::ValidateClockCellPlacements(_design, _wrapper, {"new", "missing"});
  EXPECT_FALSE(collision.valid);
  EXPECT_EQ(collision.failure_reason, "clock_cell_input_object_collision:new");
  const auto missing = icts::ValidateClockCellPlacements(_design, _wrapper, {"missing", "new"});
  EXPECT_FALSE(missing.valid);
  EXPECT_EQ(missing.failure_reason, "clock_cell_target_pose_unavailable:missing");
  EXPECT_EQ(_nets.instance(original).origin.x, 0);
}

TEST_F(ClockCellPlacementFixtureInterface, GeneratedNameCannotClaimAnUnplacedOriginalIdentity)
{
  const auto original = addOriginal("new", 0, 0);
  setStatus(original, eccdb::DesignPlacementStatus::kUnplaced);
  addGenerated("new", {18, 7});
  const auto plan = icts::PlanClockCellPlacements(_design, _wrapper, {{"new"}});
  EXPECT_FALSE(plan.success);
  EXPECT_TRUE(plan.updates.empty());
  EXPECT_EQ(plan.failure_reason, "clock_cell_input_object_collision:new");
  const auto validation = icts::ValidateClockCellPlacements(_design, _wrapper, {"new"});
  EXPECT_FALSE(validation.valid);
  EXPECT_EQ(validation.failure_reason, "clock_cell_input_object_collision:new");
  EXPECT_EQ(_nets.instance(original).placement_status, eccdb::DesignPlacementStatus::kUnplaced);
}

TEST_F(ClockCellPlacementFixtureInterface, ExactValidationDoesNotLegalizeAnOffSitePoseAsASideEffect)
{
  auto* inst = addGenerated("new", {3, 0});
  makeCanonical(*inst);
  const auto status = icts::ValidateClockCellPlacements(_design, _wrapper, {"new"});
  EXPECT_FALSE(status.valid);
  EXPECT_EQ(status.failure_reason, "cell_placement_no_available_compatible_site:new");
  EXPECT_EQ(inst->get_location(), (icts::Point<int>(3, 0)));
}

TEST_F(ClockCellPlacementFixtureInterface, CurrentUntouchedGeneratedGeometryRemainsAnObstacle)
{
  auto* existing = addGenerated("existing", {0, 0});
  makeCanonical(*existing);
  auto* inst = addGenerated("new", {18, 7});
  const auto plan = icts::PlanClockCellPlacements(_design, _wrapper, {{"new"}});
  ASSERT_TRUE(plan.success) << plan.failure_reason;
  ASSERT_TRUE(icts::ApplyClockCellPlacementPlan(_design, plan).valid);
  EXPECT_EQ(existing->get_location(), (icts::Point<int>(0, 0)));
  EXPECT_NE(inst->get_location(), existing->get_location());
  EXPECT_TRUE(icts::ValidateClockCellPlacements(_design, _wrapper, {"existing", "new"}).valid);
}

TEST_F(ClockCellPlacementFixtureInterface, StalePlanRejectsBeforeApplyingAnyTarget)
{
  auto* first = addGenerated("first", {18, 7});
  auto* second = addGenerated("second", {58, 7});
  const auto plan = icts::PlanClockCellPlacements(_design, _wrapper, {{"first"}, {"second"}});
  ASSERT_TRUE(plan.success) << plan.failure_reason;
  second->set_location({3, 0});
  const auto status = icts::ApplyClockCellPlacementPlan(_design, plan);
  EXPECT_FALSE(status.valid);
  EXPECT_EQ(status.failure_reason, "clock_cell_plan_binding_changed:second");
  EXPECT_EQ(first->get_location(), (icts::Point<int>(18, 7)));
  EXPECT_EQ(first->get_pin_geometry(), icts::InstPinGeometry::kStored);
}

TEST_F(ClockCellPlacementFixtureInterface, MasterFootprintGrowthCannotOverlapAnOriginalAtTheSameFixedPose)
{
  addOriginal("original", 20, 0);
  addMaster("BIG", 40);
  auto* inst = addGenerated("new", {0, 0});
  makeCanonical(*inst);
  inst->set_cell_master("BIG");
  _design.findPin("new/Y")->set_location({38, 7});
  const auto status = icts::ValidateClockCellPlacements(_design, _wrapper, {"new"});
  EXPECT_FALSE(status.valid);
  EXPECT_EQ(status.failure_reason, "cell_placement_no_available_compatible_site:new");
  EXPECT_EQ(inst->get_location(), (icts::Point<int>(0, 0)));
  EXPECT_EQ(inst->get_cell_master(), "BIG");
}

TEST(ClockCellPlacementEmptyTest, EmptyScopeDoesNotInventAPhysicalContextRequirement)
{
  icts::Design design;
  icts::Wrapper wrapper;
  const auto plan = icts::PlanClockCellPlacements(design, wrapper, {});
  ASSERT_TRUE(plan.success) << plan.failure_reason;
  EXPECT_TRUE(plan.updates.empty());
  EXPECT_TRUE(icts::ApplyClockCellPlacementPlan(design, plan).valid);
  EXPECT_TRUE(icts::ValidateClockCellPlacements(design, wrapper, {}).valid);
}
}  // namespace
}  // namespace icts_test
