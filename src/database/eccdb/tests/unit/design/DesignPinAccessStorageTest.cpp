// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <algorithm>
#include <stdexcept>
#include <vector>

#include "DesignTestFixture.h"
#include "design/pin_access/storage/DesignPinAccessStorage.h"
#include "design/routing/via/ViaComponents.h"

namespace eccdb {
namespace {

class PinAccessStorageTest : public DesignStorageTest
{
 protected:
  void SetUp() override
  {
    DesignStorageTest::SetUp();
    input_port = library.masterPortStorage().createMasterPort(input_term);
    second_port = library.masterPortStorage().createMasterPort(input_term);
    output_port = library.masterPortStorage().createMasterPort(output_term);
    instance = design.netlistStorage().createInstance(createInstance("u1"));
    input = design.netlistStorage().findInstanceTerm(instance, input_term);
    output = design.netlistStorage().findInstanceTerm(instance, output_term);
    ASSERT_TRUE(input);
    ASSERT_TRUE(output);
    io = design.netlistStorage().createBlockTerm({.name = "IO"}, {{.flags = DesignBlockPinFlag::kExplicit}});
    ASSERT_EQ(design.netlistStorage().blockPins(io).size(), 1u);
    block_pin = design.netlistStorage().blockPins(io).front();
    point = {.point = {10, 20}, .layer = routing_layer};
    preferred = {.master_port = input_port, .group_index = 7, .point_index = 0};
  }

  DesignInstancePinAccessUpdate selection(DesignInstanceId owner) const
  {
    const auto pin = design.netlistStorage().findInstanceTerm(owner, input_term);
    return {.instance = owner, .group_index = 7, .preferences = {.entries = {{.pin = pin, .values = {preferred}}}}};
  }

  DesignPinAccessUpdate update() const
  {
    const DesignPinAccessCandidateGroup group{.group_index = 7, .points = {point}};
    return {.master_ports = {{.master_port = input_port, .groups = {group}}},
            .block_pins = {{.pin = block_pin, .candidates = {.groups = {group}}}},
            .instances = {selection(instance)}};
  }

  DesignPinAccessStorage& access = design.pinAccessStorage();
  LibraryMasterPortId input_port;
  LibraryMasterPortId second_port;
  LibraryMasterPortId output_port;
  DesignInstanceId instance;
  DesignInstanceTermId input;
  DesignInstanceTermId output;
  DesignBlockTermId io;
  DesignBlockPinId block_pin;
  DesignPinAccessPoint point;
  DesignPreferredPinAccessRef preferred;
};

struct RejectPinAccessConstruction
{
  DesignEntity target;

  void reject(DesignRegistry::registry_type&, DesignEntity entity) const
  {
    if (entity == target) {
      throw std::runtime_error("injected pin-access construction failure");
    }
  }
};

TEST_F(PinAccessStorageTest, RollsBackEveryStagedOwnerWhenComponentConstructionThrows)
{
  auto& registry = design.designRegistry().registry();
  const auto second = design.netlistStorage().createInstance(createInstance("u2"));
  auto proposed = update();
  proposed.instances.push_back(selection(second));
  const auto check_failure = [&]<typename Component>(DesignEntity target) {
    RejectPinAccessConstruction failure{target};
    entt::scoped_connection listener{registry.on_construct<Component>().template connect<&RejectPinAccessConstruction::reject>(failure)};
    EXPECT_THROW(access.replacePinAccess(proposed), std::runtime_error);
    EXPECT_FALSE(registry.all_of<DesignBlockPinAccessGroups>(block_pin.entity()));
    for (const auto owner : {instance, second}) {
      EXPECT_FALSE(registry.all_of<DesignInstancePinAccessGroupIndex>(owner.entity()));
      EXPECT_FALSE(registry.all_of<DesignInstancePreferredPinAccess>(owner.entity()));
    }
    EXPECT_NO_THROW(access.validateRestoredState());
  };
  check_failure.operator()<DesignPinAccessCatalog>(design.rootId().entity());
  EXPECT_EQ(access.catalog(), nullptr);
  check_failure.operator()<DesignBlockPinAccessGroups>(block_pin.entity());
  EXPECT_EQ(access.catalog(), nullptr);
  check_failure.operator()<DesignInstancePinAccessGroupIndex>(second.entity());
  EXPECT_EQ(access.catalog(), nullptr);
  access.setMasterPortCandidateGroup(output_port, 3u, {point});
  check_failure.operator()<DesignInstancePreferredPinAccess>(second.entity());
  ASSERT_NE(access.catalog(), nullptr);
  ASSERT_EQ(access.catalog()->master_port_groups.size(), 1u);
  EXPECT_TRUE(access.hasMasterPortCandidateGroup(output_port, 3u));
  access.replacePinAccess(proposed);
  EXPECT_TRUE(access.hasBlockPinCandidateGroup(block_pin, 7u));
  EXPECT_EQ(access.instancePinAccessGroup(second), 7u);
  EXPECT_NO_THROW(access.validateRestoredState());
}

TEST_F(PinAccessStorageTest, RejectsNullStaleAndWrongKindHandlesAtEachOwnerBoundary)
{
  auto& registry = design.designRegistry().registry();
  const auto stale = registry.create();
  registry.destroy(stale);
  EXPECT_EQ(access.rootId(), design.rootId());
  for (const auto invalid : {DesignRootId{}, DesignRootId{stale}, DesignRootId{instance.entity()}}) {
    access.rebindRoot(invalid);
    EXPECT_THROW((void) access.catalog(), std::out_of_range);
    EXPECT_THROW(access.validateRestoredState(), std::runtime_error);
  }
  access.rebindRoot(design.rootId());
  for (const auto invalid : {DesignInstanceId{}, DesignInstanceId{stale}, DesignInstanceId{io.entity()}}) {
    EXPECT_THROW((void) access.instancePinAccessGroup(invalid), std::out_of_range);
  }
  for (const auto invalid : {DesignBlockTermId{}, DesignBlockTermId{stale}, DesignBlockTermId{block_pin.entity()}}) {
    EXPECT_THROW((void) access.ioPinPortCandidateGroups(invalid, 0), std::out_of_range);
  }
  EXPECT_THROW((void) access.preferredInstancePinAccess(DesignInstanceTermId{instance.entity()}), std::out_of_range);
  EXPECT_THROW((void) access.blockPinCandidateGroups(DesignBlockPinId{io.entity()}), std::out_of_range);

  auto& libraries = library.libraryRegistry().registry();
  const auto removed = libraries.create();
  libraries.destroy(removed);
  for (const auto invalid : {LibraryMasterPortId{}, LibraryMasterPortId{removed}, LibraryMasterPortId{input_term.entity()}}) {
    EXPECT_THROW((void) access.masterPortCandidateGroups(invalid), std::out_of_range);
  }
  auto& owner = libraries.get<LibraryMasterPort>(input_port.entity()).term;
  for (const auto invalid : {LibraryMasterTermId{}, LibraryMasterTermId{removed}, LibraryMasterTermId{master.entity()}}) {
    owner = invalid;
    EXPECT_THROW(access.setMasterPortCandidateGroup(input_port, 7, {point}), std::invalid_argument);
  }
  owner = input_term;
  EXPECT_EQ(access.catalog(), nullptr);
}

TEST_F(PinAccessStorageTest, RejectsBrokenMasterTermAndPortRelationsDuringSelection)
{
  auto& libraries = library.libraryRegistry().registry();
  const auto stale = libraries.create();
  libraries.destroy(stale);
  auto& owner = design.designRegistry().registry().get<DesignInstance>(instance.entity()).master;
  ASSERT_FALSE(libraries.get<LibraryCellMaster>(master.entity()).terms.empty());
  ASSERT_FALSE(libraries.get<LibraryMasterTerm>(input_term.entity()).ports.empty());
  auto& term = libraries.get<LibraryCellMaster>(master.entity()).terms.front();
  auto& port = libraries.get<LibraryMasterTerm>(input_term.entity()).ports.front();
  access.setMasterPortCandidateGroup(input_port, 7, {point});
  for (const auto invalid : {LibraryCellMasterId{}, LibraryCellMasterId{stale}, LibraryCellMasterId{site.entity()}}) {
    owner = invalid;
    EXPECT_THROW(access.setInstancePinAccessGroup(instance, 7), std::invalid_argument);
  }
  owner = master;
  for (const auto invalid : {LibraryMasterTermId{}, LibraryMasterTermId{stale}, LibraryMasterTermId{site.entity()}}) {
    term = invalid;
    EXPECT_THROW(access.setInstancePinAccessGroup(instance, 7), std::invalid_argument);
  }
  term = input_term;
  for (const auto invalid : {LibraryMasterPortId{}, LibraryMasterPortId{stale}, LibraryMasterPortId{site.entity()}}) {
    port = invalid;
    EXPECT_THROW(access.setInstancePinAccessGroup(instance, 7), std::invalid_argument);
  }
  port = input_port;
  EXPECT_FALSE(access.instancePinAccessGroup(instance));
  access.setInstancePinAccessGroup(instance, 7);
  EXPECT_EQ(access.instancePinAccessGroup(instance), 7u);
}

TEST_F(PinAccessStorageTest, AccessPointValidationCoversLayerTypeDirectionViaAndSegmentBoundaries)
{
  const TechRoutingLayerId stale{tech.registry().create()};
  tech.registry().destroy(stale.entity());
  const auto reject = [&](auto change) {
    auto invalid = point;
    change(invalid);
    EXPECT_THROW(access.setMasterPortCandidateGroup(input_port, 7, {point, invalid}), std::invalid_argument);
    EXPECT_EQ(access.catalog(), nullptr);
  };
  for (const auto invalid : {TechRoutingLayerId{}, stale, TechRoutingLayerId{tech_via.entity()}}) {
    reject([&](DesignPinAccessPoint& value) { value.layer = invalid; });
  }
  reject([](DesignPinAccessPoint& value) { value.access_directions = 1u << 6; });
  reject([](DesignPinAccessPoint& value) { value.low_type = static_cast<DesignPinAccessType>(255); });
  reject([](DesignPinAccessPoint& value) { value.high_type = static_cast<DesignPinAccessType>(255); });
  reject([&](DesignPinAccessPoint& value) { value.vias = {{.cut_count = 0, .tech_via = tech_via}}; });
  reject([](DesignPinAccessPoint& value) { value.vias = {{.cut_count = 1}}; });
  reject([&](DesignPinAccessPoint& value) { value.vias = {{.cut_count = 1, .tech_via = TechViaMasterId{layer.entity()}}}; });
  reject([&](DesignPinAccessPoint& value) { value.vias = {{.cut_count = 1, .design_via = DesignViaId{io.entity()}}}; });
  reject([](DesignPinAccessPoint& value) { value.path_segments = {{.rectangle = {10, 10, 5, 15}}}; });
  reject([](DesignPinAccessPoint& value) { value.path_segments = {{.rectangle = {5, 5, 5, 5}}}; });
  reject([](DesignPinAccessPoint& value) { value.path_segments = {{.rectangle = {5, 5, 5, 7}, .flags = 4u}}; });
  point.access_directions = DesignPinAccessDirection::kAll;
  point.low_type = DesignPinAccessType::kHalfGrid;
  point.high_type = DesignPinAccessType::kNearbyGrid;
  point.path_segments = {{.rectangle = {10, 10, 10, 20}, .flags = DesignPinAccessPathSegmentFlag::kEndTruncated},
                         {.rectangle = {0, 10, 10, 10}, .flags = DesignPinAccessPathSegmentFlag::kBeginTruncated}};
  auto center = point;
  center.low_type = DesignPinAccessType::kCenter;
  center.high_type = DesignPinAccessType::kEncOpt;
  access.setMasterPortCandidateGroup(input_port, 7, {point, center});
  ASSERT_EQ(access.masterPortCandidateGroup(input_port, 7).points.size(), 2u);
  EXPECT_EQ(access.masterPortCandidateGroup(input_port, 7).points.back().low_type, DesignPinAccessType::kCenter);
  EXPECT_NO_THROW(access.validateRestoredState());
}

TEST_F(PinAccessStorageTest, MasterGroupRemovalDistinguishesSelectionPreferencesAndOtherMasters)
{
  EXPECT_TRUE(access.masterPortCandidateGroups(input_port).empty());
  EXPECT_THROW(access.setInstancePinAccessGroup(instance, 7), std::invalid_argument);
  EXPECT_FALSE(access.clearMasterPortCandidateGroup(input_port, 7));
  EXPECT_FALSE(access.clearMasterPortCandidateGroups(input_port));
  EXPECT_THROW((void) access.masterPortCandidateGroup(input_port, 7), std::out_of_range);
  EXPECT_THROW(access.setPreferredInstancePinAccess(input, {preferred}), std::invalid_argument);
  access.setMasterPortCandidateGroup(input_port, 7, {point});
  EXPECT_FALSE(access.clearMasterPortCandidateGroup(second_port, 7));
  EXPECT_FALSE(access.clearMasterPortCandidateGroup(input_port, 8));
  access.setMasterPortCandidateGroup(input_port, 7, {point, point});
  access.setMasterPortCandidateGroup(input_port, 8, {point});
  access.setInstancePinAccessGroup(instance, 7);
  EXPECT_THROW(access.setMasterPortCandidateGroup(input_port, 7, {point}), std::invalid_argument);
  EXPECT_FALSE(access.clearMasterPortCandidateGroups(input_port));
  EXPECT_THROW(access.setPreferredInstancePinAccess(input, {{.master_port = input_port, .group_index = 8}}), std::invalid_argument);
  EXPECT_THROW(access.setPreferredInstancePinAccess(input, {{.master_port = second_port, .group_index = 7}}), std::invalid_argument);
  access.setPreferredInstancePinAccess(input, {preferred});
  preferred.point_index = 1;
  access.setPreferredInstancePinAccess(input, {preferred});
  access.setInstancePinAccessGroup(instance, 7);
  EXPECT_THROW(access.setInstancePinAccessGroup(instance, 8), std::invalid_argument);
  EXPECT_FALSE(access.clearMasterPortCandidateGroups(input_port));
  EXPECT_TRUE(access.preferredInstancePinAccess(output).empty());
  EXPECT_FALSE(access.clearPreferredInstancePinAccess(output));
  ASSERT_EQ(access.preferredInstancePinAccess(input).size(), 1u);
  EXPECT_EQ(access.preferredInstancePinAccess(input).front().point_index, 1u);
  EXPECT_TRUE(access.clearMasterPortCandidateGroup(input_port, 8));
  const auto other = library.cellMasterStorage().createCellMaster({.name = "other"});
  const auto term = library.masterTermStorage().createMasterTerm(other, {.name = "A"});
  const auto port = library.masterPortStorage().createMasterPort(term);
  access.setMasterPortCandidateGroup(port, 7, {point});
  EXPECT_TRUE(access.clearMasterPortCandidateGroups(port));
  EXPECT_TRUE(access.hasMasterPortCandidateGroup(input_port, 7));
  access.setPreferredInstancePinAccess(input, {});
  EXPECT_TRUE(access.preferredInstancePinAccess(input).empty());
  access.setMasterPortCandidateGroup(input_port, 8, {point});
  access.setInstancePinAccessGroup(instance, 8);
  EXPECT_TRUE(access.clearInstancePinAccessGroup(instance));
  EXPECT_TRUE(access.clearMasterPortCandidateGroups(input_port));
  EXPECT_EQ(access.catalog(), nullptr);
  access.setMasterPortCandidateGroup(input_port, 7, {point});
  EXPECT_TRUE(access.clearMasterPortCandidateGroup(input_port, 7));
  EXPECT_EQ(access.catalog(), nullptr);
}

TEST_F(PinAccessStorageTest, IoOrdinalAndBlockPinOperationsShareReplacementAndRemovalState)
{
  EXPECT_FALSE(access.clearIoPinPortCandidateGroup(io, 0, 7));
  EXPECT_FALSE(access.clearIoPinPortCandidateGroups(io, 0));
  EXPECT_THROW((void) access.ioPinPortCandidateGroup(io, 0, 7), std::out_of_range);
  access.setIoPinPortCandidateGroup(io, 0, 7, {point});
  access.setIoPinPortCandidateGroup(io, 0, 8, {point});
  point.point = {50, 60};
  access.setBlockPinCandidateGroup(block_pin, 7, {point});
  ASSERT_EQ(access.ioPinPortCandidateGroup(io, 0, 7).points.size(), 1u);
  EXPECT_EQ(access.ioPinPortCandidateGroup(io, 0, 7).points.front().point, point.point);
  EXPECT_FALSE(access.clearBlockPinCandidateGroup(block_pin, 9));
  EXPECT_TRUE(access.clearIoPinPortCandidateGroup(io, 0, 7));
  EXPECT_FALSE(access.hasBlockPinCandidateGroup(block_pin, 7));
  EXPECT_TRUE(access.hasBlockPinCandidateGroup(block_pin, 8));
  EXPECT_THROW((void) access.blockPinCandidateGroup(block_pin, 7), std::out_of_range);
  EXPECT_TRUE(access.clearIoPinPortCandidateGroups(io, 0));
  EXPECT_TRUE(access.blockPinCandidateGroups(block_pin).empty());
}

TEST_F(PinAccessStorageTest, ProposedBatchRejectsDuplicateOwnersAndInvalidPreferencesBeforePublishingAnyValues)
{
  const auto other = design.netlistStorage().createInstance(createInstance("u2"));
  const auto other_input = design.netlistStorage().findInstanceTerm(other, input_term);
  const auto reject = [&](const DesignPinAccessUpdate& proposed) {
    EXPECT_THROW(access.replacePinAccess(proposed), std::invalid_argument);
    EXPECT_EQ(access.catalog(), nullptr);
    EXPECT_TRUE(access.blockPinCandidateGroups(block_pin).empty());
    EXPECT_FALSE(access.instancePinAccessGroup(instance));
    EXPECT_TRUE(access.preferredInstancePinAccess(input).empty());
  };
  auto proposed = update();
  proposed.master_ports.push_back(proposed.master_ports.front());
  reject(proposed);
  proposed = update();
  proposed.block_pins.push_back(proposed.block_pins.front());
  reject(proposed);
  proposed = update();
  proposed.instances.push_back(proposed.instances.front());
  reject(proposed);
  proposed = update();
  proposed.instances.front().group_index.reset();
  reject(proposed);
  proposed.instances.front().group_index = 8;
  reject(proposed);
  proposed = update();
  auto& entries = proposed.instances.front().preferences.entries;
  entries.push_back(entries.front());
  reject(proposed);
  entries.pop_back();
  entries.front().pin = other_input;
  reject(proposed);
  entries.front().pin = input;
  auto& references = entries.front().values;
  references.clear();
  reject(proposed);
  references = {{.master_port = output_port, .group_index = 7}};
  reject(proposed);
  references = {{.master_port = input_port, .group_index = 8}};
  reject(proposed);
  references = {{.master_port = second_port, .group_index = 7}};
  reject(proposed);
  references = {{.master_port = input_port, .group_index = 7, .point_index = 1}};
  reject(proposed);
  references = {preferred, preferred};
  reject(proposed);
}

TEST_F(PinAccessStorageTest, BatchChecksUntouchedSelectionsAndReplacesOrClearsOnlyNamedOwners)
{
  auto proposed = update();
  access.replacePinAccess(proposed);
  const auto second = design.netlistStorage().createInstance(createInstance("u2"));
  access.setInstancePinAccessGroup(second, 7);
  const DesignPinAccessUpdate clear_port{.master_ports = {{.master_port = input_port}}};
  EXPECT_THROW(access.replacePinAccess(clear_port), std::invalid_argument);
  auto replacement = point;
  replacement.point = {50, 60};
  proposed.master_ports.front().groups.front().points = {replacement};
  proposed.block_pins.front().candidates.groups.front().points = {replacement};
  access.replacePinAccess(proposed);
  ASSERT_EQ(access.masterPortCandidateGroup(input_port, 7).points.size(), 1u);
  ASSERT_EQ(access.blockPinCandidateGroup(block_pin, 7).points.size(), 1u);
  EXPECT_EQ(access.masterPortCandidateGroup(input_port, 7).points.front().point, replacement.point);
  EXPECT_EQ(access.blockPinCandidateGroup(block_pin, 7).points.front().point, replacement.point);
  EXPECT_EQ(access.instancePinAccessGroup(second), 7u);
  EXPECT_EQ(access.preferredInstancePinAccess(input).size(), 1u);
  auto clear = clear_port;
  clear.block_pins = {{.pin = block_pin}};
  clear.instances = {{.instance = instance}};
  EXPECT_THROW(access.replacePinAccess(clear), std::invalid_argument);
  EXPECT_TRUE(access.hasBlockPinCandidateGroup(block_pin, 7));
  EXPECT_EQ(access.preferredInstancePinAccess(input).size(), 1u);
  clear.instances.push_back({.instance = second});
  access.replacePinAccess(clear);
  EXPECT_EQ(access.catalog(), nullptr);
  EXPECT_FALSE(access.instancePinAccessGroup(instance));
  EXPECT_FALSE(access.instancePinAccessGroup(second));
  EXPECT_TRUE(access.blockPinCandidateGroups(block_pin).empty());
  EXPECT_TRUE(access.preferredInstancePinAccess(input).empty());
  access.replacePinAccess({.block_pins = proposed.block_pins});
  EXPECT_TRUE(access.hasBlockPinCandidateGroup(block_pin, 7));
  EXPECT_EQ(access.catalog(), nullptr);
  EXPECT_NO_THROW(access.validateRestoredState());
}

TEST_F(PinAccessStorageTest, DetectsRestoredCatalogAndPreferenceCorruption)
{
  auto& registry = design.designRegistry().registry();
  const auto other = design.netlistStorage().createInstance(createInstance("u2"));
  const auto other_input = design.netlistStorage().findInstanceTerm(other, input_term);
  const auto proposed = update();
  access.replacePinAccess(proposed);
  registry.emplace<DesignPinAccessCatalog>(other.entity());
  EXPECT_THROW(access.validateRestoredState(), std::runtime_error);
  registry.remove<DesignPinAccessCatalog>(other.entity());
  auto& catalog = registry.get<DesignPinAccessCatalog>(design.rootId().entity());
  ASSERT_EQ(catalog.master_port_groups.size(), 1u);
  catalog.master_port_groups.push_back(catalog.master_port_groups.front());
  EXPECT_THROW(access.validateRestoredState(), std::runtime_error);
  catalog.master_port_groups.pop_back();
  auto& groups = catalog.master_port_groups.front().groups;
  ASSERT_EQ(groups.size(), 1u);
  groups.push_back(groups.front());
  EXPECT_THROW(access.validateRestoredState(), std::runtime_error);
  groups.pop_back();
  auto& entries = registry.get<DesignInstancePreferredPinAccess>(instance.entity()).entries;
  ASSERT_EQ(entries.size(), 1u);
  entries.push_back(entries.front());
  EXPECT_THROW(access.validateRestoredState(), std::runtime_error);
  entries.pop_back();
  entries.front().pin = other_input;
  EXPECT_THROW(access.validateRestoredState(), std::runtime_error);
  entries.front().pin = input;
  entries.front().values.clear();
  EXPECT_THROW(access.validateRestoredState(), std::runtime_error);
  entries.clear();
  EXPECT_THROW(access.validateRestoredState(), std::runtime_error);
  EXPECT_TRUE(access.clearInstancePinAccessGroup(instance));
  entries.push_back({.pin = input, .values = {preferred}});
  EXPECT_THROW(access.replacePinAccess({.master_ports = proposed.master_ports}), std::invalid_argument);
  access.replacePinAccess(proposed);
  EXPECT_NO_THROW(access.validateRestoredState());
}

TEST_F(PinAccessStorageTest, InvalidationDropsDerivedViaReferencesButKeepsTheOwners)
{
  access.invalidateAll();
  const auto via = design.routingStorage().createVia({.name = "local", .rectangles = {{.layer = layer, .rectangle = {-1, -1, 1, 1}}}});
  point.vias = {{.cut_count = 1, .tech_via = tech_via}, {.cut_count = 2, .design_via = via}};
  access.replacePinAccess(update());
  EXPECT_EQ(access.referencedDesignVias(), (std::vector<DesignViaId>{via}));
  EXPECT_TRUE(access.referencesDesignVia(via));
  EXPECT_FALSE(access.referencesDesignVia({}));
  EXPECT_FALSE(design.routingStorage().destroyVia(via));
  access.invalidateAll();
  EXPECT_EQ(access.catalog(), nullptr);
  EXPECT_TRUE(access.blockPinCandidateGroups(block_pin).empty());
  EXPECT_FALSE(access.instancePinAccessGroup(instance));
  EXPECT_TRUE(access.preferredInstancePinAccess(input).empty());
  EXPECT_TRUE(access.referencedDesignVias().empty());
  EXPECT_TRUE(design.routingStorage().destroyVia(via));
  EXPECT_FALSE(access.referencesDesignVia(via));
  EXPECT_NO_THROW(access.validateRestoredState());
}

TEST_F(DesignStorageTest, StoresSharedMasterCandidatesBlockPinCandidatesAndInstancePreferences)
{
  const auto input_port = library.masterPortStorage().createMasterPort(input_term);
  const auto output_port = library.masterPortStorage().createMasterPort(output_term);
  const auto design_via = design.routingStorage().createVia(
      DesignVia{.name = "DVIA", .rectangles = {{.layer = layer, .rectangle = {-2, -2, 2, 2}}}});
  const auto io_design_via = design.routingStorage().createVia(
      DesignVia{.name = "IO_DVIA", .rectangles = {{.layer = layer, .rectangle = {-2, -2, 2, 2}}}});
  const auto instance = design.netlistStorage().createInstance(createInstance("u1", {100, 200}));
  const auto input_pin = design.netlistStorage().findInstanceTerm(instance, input_term);
  const auto output_pin = design.netlistStorage().findInstanceTerm(instance, output_term);
  const auto io = design.netlistStorage().createBlockTerm(
      DesignBlockTerm{.name = "OUT"},
      {{.flags = DesignBlockPinFlag::kExplicit}, {.flags = DesignBlockPinFlag::kExplicit}});
  const auto block_pins = design.netlistStorage().blockPins(io);
  ASSERT_EQ(block_pins.size(), 2u);
  const auto first_block_pin = block_pins[0];
  const auto second_block_pin = block_pins[1];

  DesignPinAccessStorage pin_access{design.designRegistry(), tech, library.libraryRegistry(), design.netlistStorage(), design.rootId()};
  const auto candidate = [&](Point point, bool include_design_via = true) {
    auto result = DesignPinAccessPoint{.point = point,
                                       .layer = routing_layer,
                                       .access_directions = DesignPinAccessDirection::kNorth | DesignPinAccessDirection::kEast,
                                       .low_type = DesignPinAccessType::kOnGrid,
                                       .high_type = DesignPinAccessType::kEncOpt,
                                       .vias = {{.cut_count = 1u, .tech_via = tech_via}},
                                       .path_segments = {{.rectangle = {10, 20, 30, 20},
                                                          .flags = DesignPinAccessPathSegmentFlag::kBeginTruncated}}};
    if (include_design_via) {
      result.vias.push_back(DesignPinAccessVia{.cut_count = 2u, .design_via = design_via});
    }
    return result;
  };

  // Catalog candidates are master-local.  They are shared by every instance
  // of INVX1 and are not translated by the instance origin here.
  pin_access.setMasterPortCandidateGroup(input_port, 3u, {candidate({10, 20}), candidate({30, 20})});
  pin_access.setMasterPortCandidateGroup(output_port, 3u, {candidate({40, 20}, false)});
  ASSERT_NE(pin_access.catalog(), nullptr);
  ASSERT_EQ(pin_access.masterPortCandidateGroups(input_port).size(), 1u);
  EXPECT_EQ(pin_access.masterPortCandidateGroup(input_port, 3u).points[1].point, (Point{30, 20}));

  // Each BPin owns its block-absolute candidates independently. The legacy
  // BTerm + ordinal entry point resolves to this same second BPin.
  auto io_candidate = candidate({500, 900}, false);
  io_candidate.vias.push_back(DesignPinAccessVia{.cut_count = 1u, .design_via = io_design_via});
  pin_access.setBlockPinCandidateGroup(second_block_pin, 7u, {std::move(io_candidate)});
  EXPECT_FALSE(pin_access.hasBlockPinCandidateGroup(first_block_pin, 7u));
  ASSERT_EQ(pin_access.blockPinCandidateGroups(second_block_pin).size(), 1u);
  EXPECT_EQ(pin_access.blockPinCandidateGroup(second_block_pin, 7u).points.front().point, (Point{500, 900}));
  ASSERT_EQ(pin_access.ioPinPortCandidateGroups(io, 1u).size(), 1u);
  EXPECT_EQ(pin_access.ioPinPortCandidateGroup(io, 1u, 7u).points.front().point, (Point{500, 900}));
  EXPECT_FALSE(design.routingStorage().destroyVia(io_design_via));

  pin_access.setInstancePinAccessGroup(instance, 3u);
  pin_access.setPreferredInstancePinAccess(
      input_pin, {{.master_port = input_port, .group_index = 3u, .point_index = 1u}});
  pin_access.setPreferredInstancePinAccess(
      output_pin, {{.master_port = output_port, .group_index = 3u, .point_index = 0u}});
  ASSERT_TRUE(pin_access.instancePinAccessGroup(instance).has_value());
  EXPECT_EQ(*pin_access.instancePinAccessGroup(instance), 3u);
  ASSERT_EQ(pin_access.preferredInstancePinAccess(input_pin).size(), 1u);
  EXPECT_EQ(pin_access.preferredInstancePinAccess(input_pin).front().point_index, 1u);
  EXPECT_TRUE(pin_access.referencesDesignVia(design_via));
  EXPECT_TRUE(pin_access.referencesDesignVia(io_design_via));
  EXPECT_EQ(pin_access.referencedDesignVias(), (std::vector<DesignViaId>{design_via, io_design_via}));
  EXPECT_FALSE(design.routingStorage().destroyVia(design_via));
  EXPECT_NO_THROW(pin_access.validateRestoredState());

  // Candidate groups cannot be changed or removed while an instance selects
  // them or an instance pin references a candidate point.
  EXPECT_THROW(pin_access.setMasterPortCandidateGroup(input_port, 3u, {candidate({1, 1})}), std::invalid_argument);
  EXPECT_FALSE(pin_access.clearMasterPortCandidateGroup(input_port, 3u));
  EXPECT_TRUE(pin_access.clearPreferredInstancePinAccess(input_pin));
  ASSERT_EQ(pin_access.preferredInstancePinAccess(output_pin).size(), 1u);
  EXPECT_EQ(pin_access.preferredInstancePinAccess(output_pin).front().master_port, output_port);
  EXPECT_FALSE(pin_access.clearInstancePinAccessGroup(instance));
  EXPECT_TRUE(pin_access.clearPreferredInstancePinAccess(output_pin));
  EXPECT_FALSE(pin_access.clearMasterPortCandidateGroup(input_port, 3u));
  EXPECT_TRUE(pin_access.clearInstancePinAccessGroup(instance));
  EXPECT_TRUE(pin_access.clearMasterPortCandidateGroup(input_port, 3u));
  EXPECT_FALSE(pin_access.referencesDesignVia(design_via));
  EXPECT_TRUE(design.routingStorage().destroyVia(design_via));
  EXPECT_TRUE(pin_access.referencesDesignVia(io_design_via));
  EXPECT_TRUE(pin_access.clearBlockPinCandidateGroup(second_block_pin, 7u));
  EXPECT_FALSE(pin_access.referencesDesignVia(io_design_via));
  EXPECT_TRUE(design.routingStorage().destroyVia(io_design_via));
}

TEST_F(DesignStorageTest, RejectsInvalidCandidateReferencesAndPreferredIndexes)
{
  const auto input_port = library.masterPortStorage().createMasterPort(input_term);
  const auto output_port = library.masterPortStorage().createMasterPort(output_term);
  const auto instance = design.netlistStorage().createInstance(createInstance("u1"));
  const auto input_pin = design.netlistStorage().findInstanceTerm(instance, input_term);
  DesignPinAccessStorage pin_access{design.designRegistry(), tech, library.libraryRegistry(), design.netlistStorage(), design.rootId()};

  const auto point = DesignPinAccessPoint{.point = {10, 20}, .layer = routing_layer};
  pin_access.setMasterPortCandidateGroup(input_port, 1u, {point});
  pin_access.setInstancePinAccessGroup(instance, 1u);

  EXPECT_THROW(pin_access.setPreferredInstancePinAccess(
                   input_pin, {{.master_port = output_port, .group_index = 1u, .point_index = 0u}}),
               std::invalid_argument);
  EXPECT_THROW(pin_access.setPreferredInstancePinAccess(
                   input_pin, {{.master_port = input_port, .group_index = 1u, .point_index = 1u}}),
               std::invalid_argument);
  EXPECT_THROW(pin_access.setPreferredInstancePinAccess(
                   input_pin,
                   {{.master_port = input_port, .group_index = 1u, .point_index = 0u},
                    {.master_port = input_port, .group_index = 1u, .point_index = 0u}}),
               std::invalid_argument);

  auto no_layer = point;
  no_layer.layer = {};
  EXPECT_THROW(pin_access.setMasterPortCandidateGroup(input_port, 2u, {no_layer}), std::invalid_argument);

  auto both_vias = point;
  both_vias.vias = {{.cut_count = 1u, .tech_via = tech_via, .design_via = DesignViaId{input_pin.entity()}}};
  EXPECT_THROW(pin_access.setMasterPortCandidateGroup(input_port, 2u, {both_vias}), std::invalid_argument);

  auto& registry = design.designRegistry().registry();
  registry.get<DesignPinAccessCatalog>(design.rootId().entity()).master_port_groups.front().groups.front().points.front().layer = {};
  EXPECT_THROW(pin_access.validateRestoredState(), std::runtime_error);
}

TEST_F(DesignStorageTest, AppendsIoPinCandidatesWithoutPartialState)
{
  const auto io = design.netlistStorage().createBlockTerm(
      DesignBlockTerm{.name = "IO"},
      {{.flags = DesignBlockPinFlag::kExplicit}, {.flags = DesignBlockPinFlag::kExplicit}});
  DesignPinAccessStorage pin_access{design.designRegistry(), tech, library.libraryRegistry(), design.netlistStorage(), design.rootId()};
  const DesignPinAccessPoint first{.point = {100, 200}, .layer = routing_layer};
  const DesignPinAccessPoint second{.point = {300, 400}, .layer = routing_layer};

  pin_access.appendIoPinPortCandidatePoints(io, 0u, 4u, {first, second});
  pin_access.appendIoPinPortCandidatePoints(io, 0u, 4u, {first});
  pin_access.appendIoPinPortCandidatePoints(io, 1u, 9u, {second});
  pin_access.appendIoPinPortCandidatePoints(io, 1u, 10u, {});

  ASSERT_EQ(pin_access.ioPinPortCandidateGroups(io, 0u).size(), 1u);
  const auto& group = pin_access.ioPinPortCandidateGroup(io, 0u, 4u);
  ASSERT_EQ(group.points.size(), 3u);
  EXPECT_EQ(group.points[0].point, first.point);
  EXPECT_EQ(group.points[1].point, second.point);
  EXPECT_EQ(group.points[2].point, first.point);
  EXPECT_TRUE(pin_access.hasIoPinPortCandidateGroup(io, 1u, 9u));
  EXPECT_FALSE(pin_access.hasIoPinPortCandidateGroup(io, 1u, 10u));

  auto invalid = second;
  invalid.layer = {};
  EXPECT_THROW(pin_access.appendIoPinPortCandidatePoints(io, 0u, 4u, {second, invalid}), std::invalid_argument);
  ASSERT_EQ(pin_access.ioPinPortCandidateGroup(io, 0u, 4u).points.size(), 3u);
  EXPECT_THROW(pin_access.appendIoPinPortCandidatePoints(io, 1u, 10u, {second, invalid}), std::invalid_argument);
  EXPECT_FALSE(pin_access.hasIoPinPortCandidateGroup(io, 1u, 10u));
  EXPECT_THROW(pin_access.appendIoPinPortCandidatePoints(io, 2u, 1u, {second}), std::out_of_range);
}

TEST_F(DesignStorageTest, InvalidatesOnlyEditedBlockPinCandidates)
{
  auto& netlist = design.netlistStorage();
  const auto term = netlist.createBlockTerm(
      DesignBlockTerm{.name = "OUT"},
      {{.flags = DesignBlockPinFlag::kExplicit}, {.flags = DesignBlockPinFlag::kExplicit}});
  const auto pins = netlist.blockPins(term);
  ASSERT_EQ(pins.size(), 2u);
  const auto first = pins[0];
  const auto second = pins[1];
  DesignPinAccessStorage pin_access{design.designRegistry(), tech, library.libraryRegistry(), netlist, design.rootId()};
  const DesignPinAccessPoint point{.point = {100, 200}, .layer = routing_layer};
  pin_access.setBlockPinCandidateGroup(first, 1u, {point});
  pin_access.setBlockPinCandidateGroup(second, 1u, {point});

  const auto& current = netlist.blockPin(first);
  auto changed = DesignBlockPin{.flags = current.flags,
                                     .placement_status = current.placement_status,
                                     .origin = current.origin,
                                     .orientation = current.orientation,
                                     .rectangles = {{.layer = layer, .rectangle = {0, 0, 20, 20}}}};
  netlist.updateBlockPin(first, changed);
  EXPECT_TRUE(pin_access.blockPinCandidateGroups(first).empty());
  ASSERT_EQ(pin_access.blockPinCandidateGroups(second).size(), 1u);
  EXPECT_EQ(pin_access.blockPinCandidateGroup(second, 1u).points.front().point, point.point);
  EXPECT_EQ(netlist.blockPin(first).term, term);
  EXPECT_EQ(netlist.blockPins(term)[0], first);
  EXPECT_NO_THROW(pin_access.validateRestoredState());
}

TEST_F(DesignStorageTest, KeepsBlockPinCandidatesIndependentWhenOnePinIsDeleted)
{
  auto& netlist = design.netlistStorage();
  const auto term = netlist.createBlockTerm(
      DesignBlockTerm{.name = "OUT"},
      {{.flags = DesignBlockPinFlag::kExplicit}, {.flags = DesignBlockPinFlag::kExplicit}});
  const auto pins = netlist.blockPins(term);
  ASSERT_EQ(pins.size(), 2u);
  const auto first = pins[0];
  const auto second = pins[1];
  DesignPinAccessStorage pin_access{design.designRegistry(), tech, library.libraryRegistry(), netlist, design.rootId()};
  const DesignPinAccessPoint first_point{.point = {100, 200}, .layer = routing_layer};
  const DesignPinAccessPoint second_point{.point = {300, 400}, .layer = routing_layer};

  pin_access.setBlockPinCandidateGroup(first, 1u, {first_point});
  pin_access.setBlockPinCandidateGroup(second, 1u, {second_point});
  pin_access.appendBlockPinCandidatePoints(second, 1u, {first_point});
  EXPECT_EQ(pin_access.blockPinCandidateGroup(first, 1u).points.front().point, first_point.point);
  ASSERT_EQ(pin_access.blockPinCandidateGroup(second, 1u).points.size(), 2u);
  EXPECT_EQ(pin_access.blockPinCandidateGroup(second, 1u).points.front().point, second_point.point);

  ASSERT_TRUE(netlist.destroyBlockPin(first));
  EXPECT_FALSE(netlist.contains(first));
  ASSERT_EQ(netlist.blockPins(term).size(), 1u);
  EXPECT_EQ(netlist.blockPins(term).front(), second);
  EXPECT_EQ(netlist.blockPin(second).term, term);
  EXPECT_THROW((void) pin_access.blockPinCandidateGroups(first), std::out_of_range);
  ASSERT_EQ(pin_access.blockPinCandidateGroups(second).size(), 1u);
  ASSERT_EQ(pin_access.blockPinCandidateGroup(second, 1u).points.size(), 2u);
  EXPECT_EQ(pin_access.blockPinCandidateGroup(second, 1u).points.front().point, second_point.point);
  EXPECT_NO_THROW(pin_access.validateRestoredState());
}

}  // namespace
}  // namespace eccdb
