#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "DesignTestFixture.h"
#include "design/constraint/model/ConstraintComponents.h"
#include "index/LibraryMasterTermNameIndex.h"
#include "index/SpatialQuery.h"

namespace eccdb {
namespace {

TEST_F(DesignStorageTest, ValidatesInstanceMetadataBeforeReservingANameOrPins)
{
  auto& netlist = design.netlistStorage();
  const auto reject = [&](auto edit) {
    auto invalid = createInstance("invalid");
    edit(invalid);
    EXPECT_THROW((void) netlist.createInstance(invalid), std::invalid_argument);
    EXPECT_FALSE(netlist.findInstance("invalid"));
    EXPECT_EQ(netlist.instanceTermCount(), 0u);
  };
  reject([](DesignInstance& value) { value.name.clear(); });
  reject([](DesignInstance& value) { value.orientation = static_cast<DesignOrientation>(255); });
  reject([](DesignInstance& value) { value.placement_status = static_cast<DesignPlacementStatus>(255); });
  reject([](DesignInstance& value) { value.source = static_cast<DesignInstanceSource>(255); });
  reject([](DesignInstance& value) { value.flags = 1u << 31; });
  reject([](DesignInstance& value) { value.weight = 1; });
  reject([](DesignInstance& value) {
    value.flags = DesignInstanceFlag::kHasWeight;
    value.weight = -1;
  });
  auto& registry = library.libraryRegistry().registry();
  const LibraryCellMasterId stale{registry.create()};
  registry.destroy(stale.entity());
  for (const auto invalid : {LibraryCellMasterId{}, stale, LibraryCellMasterId{site.entity()}}) {
    reject([&](DesignInstance& value) { value.master = invalid; });
  }
  auto value = createInstance("valid");
  value.flags = DesignInstanceFlag::kHasWeight;
  value.weight = 1;
  const auto id = netlist.createInstance(value);
  EXPECT_THROW((void) netlist.createInstance(value), std::invalid_argument);
  for (const auto source : {DesignInstanceSource::kNetlist, DesignInstanceSource::kDist, DesignInstanceSource::kUser,
                            DesignInstanceSource::kTiming, DesignInstanceSource::kNone}) {
    value.source = source;
    netlist.updateInstance(id, value);
    EXPECT_EQ(netlist.instance(id).source, source);
  }
  EXPECT_EQ(netlist.instanceCount(), 1u);
  EXPECT_EQ(netlist.instances(), (std::vector<DesignInstanceId>{id}));
  EXPECT_EQ(netlist.instanceTermCount(), 2u);
}

void rejectInstanceChange()
{
  throw std::runtime_error("injected instance callback failure");
}

TEST_F(DesignStorageTest, RollsBackInstanceAndNameWhenConstructionObserversFailOrRebuildIndexes)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto original = netlist.createInstance(createInstance("original"));
  const auto live = registry.storage<DesignEntity>().free_list();
  const auto epoch = design.designRegistry().instancesEpoch();
  const auto check_rollback = [&] {
    EXPECT_EQ(registry.storage<DesignEntity>().free_list(), live);
    EXPECT_EQ(netlist.instances(), (std::vector<DesignInstanceId>{original}));
    EXPECT_EQ(netlist.findInstance("original"), original);
    EXPECT_FALSE(netlist.findInstance("pending"));
    EXPECT_EQ(netlist.instanceCount(), 1u);
    EXPECT_EQ(netlist.instanceTermCount(), 2u);
    EXPECT_EQ(design.designRegistry().instancesEpoch(), epoch);
    EXPECT_NO_THROW(netlist.validateRestoredInstanceTerms());
  };
  {
    entt::scoped_connection failure{registry.on_construct<DesignInstance>().connect<&rejectInstanceChange>()};
    EXPECT_THROW((void) netlist.createInstance(createInstance("pending")), std::runtime_error);
    check_rollback();
  }
  {
    entt::scoped_connection rebuild{registry.on_construct<DesignInstance>().connect<&DesignNetlistStorage::rebuildNameIndexes>(netlist)};
    EXPECT_THROW((void) netlist.createInstance(createInstance("pending")), std::logic_error);
    check_rollback();
  }
  const auto pending = netlist.createInstance(createInstance("pending"));
  EXPECT_EQ(netlist.findInstance("pending"), pending);
  EXPECT_EQ(netlist.instanceTermCount(), 4u);
}

void claimPendingInstanceName(DesignNetlistStorage& netlist)
{
  const auto existing = netlist.findInstance("existing");
  auto renamed = netlist.instance(existing);
  renamed.name = "pending";
  netlist.updateInstance(existing, std::move(renamed));
}

TEST_F(DesignStorageTest, FailedInstanceCreationKeepsExistingPinsWhenObserverClaimsPendingName)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto existing = netlist.createInstance(createInstance("existing"));
  const auto pin = netlist.findInstanceTerm(existing, input_term);
  const auto live = registry.storage<DesignEntity>().free_list();
  {
    entt::scoped_connection claim{registry.on_construct<DesignInstanceTerms>().connect<&claimPendingInstanceName>(netlist)};
    EXPECT_THROW((void) netlist.createInstance(createInstance("pending")), std::logic_error);
  }
  EXPECT_EQ(registry.storage<DesignEntity>().free_list(), live);
  EXPECT_FALSE(netlist.findInstance("existing"));
  EXPECT_EQ(netlist.findInstance("pending"), existing);
  EXPECT_EQ(netlist.instance(existing).name, "pending");
  EXPECT_EQ(netlist.findInstanceTerm(existing, input_term), pin);
  EXPECT_EQ(netlist.instanceCount(), 1u);
  EXPECT_EQ(netlist.instanceTermCount(), 2u);
  EXPECT_NO_THROW(netlist.validateRestoredInstanceTerms());
}

void retirePendingOwner(DesignNetlistStorage& netlist, DesignRegistry::registry_type&, DesignEntity entity)
{
  EXPECT_TRUE(netlist.destroyInstance(DesignInstanceId{entity}));
  rejectInstanceChange();
}

void retirePreviousPin(DesignRegistry::registry_type& registry, DesignEntity entity)
{
  const auto owner = registry.get<DesignInstanceTerm>(entity).instance;
  const auto& siblings = registry.get<DesignInstanceTerms>(owner.entity()).values;
  if (siblings.size() == 2u) {
    registry.destroy(siblings.front().entity());
    rejectInstanceChange();
  }
}

TEST_F(DesignStorageTest, FailedInstanceConstructionSkipsOwnerOrSiblingAlreadyRetiredByObserver)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto live = registry.storage<DesignEntity>().free_list();
  const auto reject = [&] {
    EXPECT_THROW((void) netlist.createInstance(createInstance("pending")), std::runtime_error);
    EXPECT_EQ(registry.storage<DesignEntity>().free_list(), live);
    EXPECT_FALSE(netlist.findInstance("pending"));
    EXPECT_EQ(netlist.instanceCount(), 0u);
    EXPECT_EQ(netlist.instanceTermCount(), 0u);
    EXPECT_NO_THROW(netlist.validateRestoredInstanceTerms());
  };
  {
    entt::scoped_connection abort{registry.on_construct<DesignInstanceTerms>().connect<&retirePendingOwner>(netlist)};
    reject();
  }
  {
    entt::scoped_connection abort{registry.on_construct<DesignInstanceTerm>().connect<&retirePreviousPin>()};
    reject();
  }
  const auto retry = netlist.createInstance(createInstance("pending"));
  EXPECT_EQ(netlist.findInstance("pending"), retry);
  EXPECT_EQ(netlist.instanceTerms(retry).size(), 2u);
}

void restoreUpdatedInstance(DesignInstance& original, DesignRegistry::registry_type& registry, DesignEntity entity)
{
  registry.get<DesignInstance>(entity) = original;
  rejectInstanceChange();
}

TEST_F(DesignStorageTest, ObserverRestoredInstanceReleasesOnlyItsProvisionalName)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  auto original = createInstance("first", {10, 20});
  const auto owner = netlist.createInstance(original);
  {
    entt::scoped_connection failure{registry.on_update<DesignInstance>().connect<&restoreUpdatedInstance>(original)};
    for (const auto* name : {"first", "second"}) {
      EXPECT_THROW(netlist.updateInstance(owner, createInstance(name, {30, 40})), std::runtime_error);
      EXPECT_EQ(netlist.findInstance("first"), owner);
      EXPECT_FALSE(netlist.findInstance("second"));
      EXPECT_EQ(netlist.instance(owner).origin, original.origin);
    }
  }
  const auto retry = netlist.createInstance(createInstance("second"));
  EXPECT_NE(retry, owner);
  EXPECT_EQ(netlist.findInstance("second"), retry);
}

TEST_F(DesignStorageTest, FailedInstanceUpdateRestoresMetadataBoundsAndBothNameLookups)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  auto original = createInstance("original", {10, 20});
  original.flags = DesignInstanceFlag::kHasRegionBounds | DesignInstanceFlag::kDefNameEscapes;
  original.region_bounds = {{10, 20, 30, 40}};
  const auto id = netlist.createInstance(original);
  const auto pin = netlist.findInstanceTerm(id, input_term);
  const auto epoch = design.designRegistry().geometryEpoch();
  const auto revision = design.designRegistry().instancesEpoch();
  auto edited = original;
  edited.origin = {40, 50};
  edited.region_bounds = {{40, 50, 60, 70}};
  {
    entt::scoped_connection failure{registry.on_update<DesignInstance>().connect<&rejectInstanceChange>()};
    for (const auto* name : {"original", "pending"}) {
      edited.name = name;
      EXPECT_THROW(netlist.updateInstance(id, edited), std::runtime_error);
      EXPECT_EQ(netlist.instance(id).name, original.name);
      EXPECT_EQ(netlist.instance(id).origin, original.origin);
      EXPECT_EQ(netlist.instance(id).flags, original.flags);
      EXPECT_EQ(netlist.instance(id).region_bounds, original.region_bounds);
      EXPECT_EQ(netlist.findInstance("original"), id);
      EXPECT_FALSE(netlist.findInstance("pending"));
      EXPECT_EQ(netlist.findInstanceTerm(id, input_term), pin);
      EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch);
      EXPECT_EQ(design.designRegistry().instancesEpoch(), revision);
    }
  }
  netlist.updateInstance(id, edited);
  EXPECT_EQ(netlist.findInstance("pending"), id);
  EXPECT_FALSE(netlist.findInstance("original"));
  EXPECT_EQ(netlist.instance(id).region_bounds, edited.region_bounds);
  EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch + 1);
}

TEST_F(DesignStorageTest, InstanceIndexRebuildsAfterOverflowAndResumesIncrementalUpdates)
{
  auto& netlist = design.netlistStorage();
  const auto& index = design.instanceIndex();
  const auto moving = netlist.createInstance(createInstance("moving"));
  const auto retired = netlist.createInstance(createInstance("retired", {100, 0}));
  auto hidden = createInstance("hidden", {200, 0});
  hidden.placement_status = DesignPlacementStatus::kUnplaced;
  const auto skipped = netlist.createInstance(hidden);
  index.prepare();
  EXPECT_TRUE(index.queryInstances({200, 0, 220, 40}).empty());
  for (int32_t offset = 1; offset <= 256; ++offset) {
    netlist.updateInstance(moving, createInstance("moving", {offset * 40, 0}));
  }
  const auto late = netlist.createInstance(createInstance("late", {300, 0}));
  ASSERT_TRUE(netlist.destroyInstance(retired));
  EXPECT_TRUE(index.queryInstances({0, 0, 220, 40}).empty());
  EXPECT_EQ(index.queryInstances({300, 0, 320, 40}), (std::vector<DesignInstanceId>{late}));
  EXPECT_EQ(index.queryInstances({10'240, 0, 10'260, 40}), (std::vector<DesignInstanceId>{moving}));

  hidden.placement_status = DesignPlacementStatus::kCover;
  netlist.updateInstance(skipped, hidden);
  EXPECT_EQ(index.queryInstances({200, 0, 220, 40}), (std::vector<DesignInstanceId>{skipped}));
  hidden.placement_status = DesignPlacementStatus::kUnplaced;
  netlist.updateInstance(skipped, hidden);
  EXPECT_TRUE(index.queryInstances({200, 0, 220, 40}).empty());
  EXPECT_EQ(index.queryInstances({300, 0, 320, 40}), (std::vector<DesignInstanceId>{late}));
}

TEST_F(DesignStorageTest, InstanceIndexSkipsIncompleteRestoresUntilInstanceAndMasterAreAvailable)
{
  auto& storage = design.designRegistry();
  auto& registry = storage.registry();
  const auto& index = design.instanceIndex();
  const Rect viewport{0, 0, 50, 50};
  index.prepare();
  const DesignInstanceId staged{registry.create()};
  storage.markInstanceChanged(staged);
  EXPECT_TRUE(index.queryInstances(viewport).empty());
  auto& restored = registry.emplace<DesignInstance>(staged.entity(), createInstance("restored"));
  restored.master = LibraryCellMasterId{site.entity()};
  storage.markInstanceChanged(staged);
  EXPECT_TRUE(index.queryInstances(viewport).empty());
  restored.master = master;
  storage.markInstanceChanged(staged);
  EXPECT_EQ(index.queryInstances(viewport), (std::vector<DesignInstanceId>{staged}));
  registry.destroy(staged.entity());
  storage.markInstanceChanged(staged);
  EXPECT_TRUE(index.queryInstances(viewport).empty());
}

TEST_F(DesignStorageTest, InstancePrefixSeparatesInvalidBoundsCancellationAndExhaustedBudget)
{
  auto& netlist = design.netlistStorage();
  const auto& index = design.instanceIndex();
  const auto id = netlist.createInstance(createInstance("visible"));
  std::atomic<bool> cancel{false};
  for (const auto invalid : {Rect{5, 0, 4, 10}, Rect{0, 5, 10, 4}}) {
    const auto page = index.queryInstancesPrefix(invalid, 1, &cancel);
    EXPECT_TRUE(page.handles.empty());
    EXPECT_FALSE(page.cancelled);
    EXPECT_FALSE(page.truncated);
  }
  const Rect corner{20, 40, 20, 40};
  cancel = true;
  const auto cancelled = index.queryInstancesPrefix(corner, 1, &cancel);
  EXPECT_TRUE(cancelled.handles.empty());
  EXPECT_TRUE(cancelled.cancelled);
  EXPECT_FALSE(cancelled.truncated);
  cancel = false;
  const auto limited = index.queryInstancesPrefix(corner, 0, &cancel);
  EXPECT_TRUE(limited.handles.empty());
  EXPECT_TRUE(limited.truncated);
  EXPECT_FALSE(limited.cancelled);
  EXPECT_FALSE(index.queryInstancesPrefix({21, 40, 21, 40}, 0).truncated);
  EXPECT_EQ(index.queryInstances(corner), (std::vector<DesignInstanceId>{id}));
}

TEST_F(DesignStorageTest, InstancePrefixBeyondCancellationIntervalReturnsSortedUniqueCandidates)
{
  auto& netlist = design.netlistStorage();
  const auto& index = design.instanceIndex();
  const auto cell = library.cellMasterStorage().createCellMaster({.name = "LEAF", .site = site, .width = 20, .height = 40});
  constexpr auto count = detail::kSpatialCancelInterval + 2;
  std::vector<DesignInstanceId> expected;
  expected.reserve(count);
  for (std::size_t ordinal = 0; ordinal < count; ++ordinal) {
    auto instance = createInstance("cell" + std::to_string(ordinal), {static_cast<int32_t>(ordinal * 40), 0});
    instance.master = cell;
    expected.push_back(netlist.createInstance(std::move(instance)));
  }
  const auto by_id = [](DesignInstanceId left, DesignInstanceId right) { return left.packed() < right.packed(); };
  std::sort(expected.begin(), expected.end(), by_id);
  const Rect viewport{0, 0, static_cast<int32_t>(count * 40), 40};
  const std::atomic<bool> cancel{false};
  const auto limited = index.queryInstancesPrefix(viewport, count - 1, &cancel);
  EXPECT_FALSE(limited.cancelled);
  EXPECT_TRUE(limited.truncated);
  ASSERT_EQ(limited.handles.size(), count - 1);
  EXPECT_TRUE(std::is_sorted(limited.handles.begin(), limited.handles.end(), by_id));
  EXPECT_TRUE(std::includes(expected.begin(), expected.end(), limited.handles.begin(), limited.handles.end(), by_id));
  const auto full = index.queryInstancesPrefix(viewport, count, &cancel);
  EXPECT_FALSE(full.cancelled);
  EXPECT_FALSE(full.truncated);
  EXPECT_EQ(full.handles, expected);
}

TEST_F(DesignStorageTest, ValidatesNamedRegionsAndReplacesInlineBoundsWithoutChangingPinIdentity)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto region = design.constraintStorage().createRegion({.name = "R", .rectangles = {{0, 0, 20, 20}}});
  const DesignRegionId stale{registry.create()};
  registry.destroy(stale.entity());
  auto value = createInstance("bounded");
  value.region = region;
  EXPECT_THROW((void) netlist.createInstance(value), std::invalid_argument);
  value.flags = DesignInstanceFlag::kHasRegion;
  for (const auto invalid : {DesignRegionId{}, stale, DesignRegionId{design.rootId().entity()}}) {
    value.region = invalid;
    EXPECT_THROW((void) netlist.createInstance(value), std::invalid_argument);
  }
  value.region = region;
  value.flags |= DesignInstanceFlag::kHasRegionBounds;
  value.region_bounds = {{0, 0, 20, 20}};
  EXPECT_THROW((void) netlist.createInstance(value), std::invalid_argument);
  value.region = {};
  value.flags = DesignInstanceFlag::kHasRegionBounds | DesignInstanceFlag::kDefNameEscapes;
  const std::array replacement{Rect{10, 20, 30, 40}, Rect{40, 50, 60, 70}};
  EXPECT_THROW((void) netlist.createInstance(value, replacement), std::invalid_argument);
  const auto id = netlist.createInstance(value);
  const auto pin = netlist.findInstanceTerm(id, input_term);
  const auto epoch = design.designRegistry().geometryEpoch();
  auto edited = value;
  edited.region_bounds = {{10, 10, 50, 50}};
  EXPECT_THROW(netlist.updateInstance(id, edited, replacement), std::invalid_argument);
  EXPECT_EQ(netlist.instance(id).region_bounds, value.region_bounds);
  EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch);
  netlist.updateInstance(id, value, replacement);
  EXPECT_EQ(netlist.instance(id).region_bounds, (std::vector<Rect>{replacement.begin(), replacement.end()}));
  EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch + 1);
  edited.flags = DesignInstanceFlag::kHasRegionBounds;
  netlist.updateInstance(id, edited);
  EXPECT_EQ(netlist.instance(id).region_bounds, edited.region_bounds);
  EXPECT_NE(netlist.instance(id).flags & DesignInstanceFlag::kDefNameEscapes, 0u);
  edited.name = "renamed";
  edited.region_bounds.clear();
  netlist.updateInstance(id, edited, replacement);
  EXPECT_EQ(netlist.instance(id).flags & DesignInstanceFlag::kDefNameEscapes, 0u);
  EXPECT_EQ(netlist.findInstanceTerm(id, input_term), pin);
  EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch + 3);
  EXPECT_NO_THROW(netlist.validateRestoredInstances());
}

TEST_F(DesignStorageTest, ChecksEveryHaloSideAndBothRoutingLayerReferences)
{
  auto& netlist = design.netlistStorage();
  const auto id = netlist.createInstance(createInstance("halo"));
  const auto epoch = design.designRegistry().geometryEpoch();
  for (const auto side : {&DesignInstanceHalo::left, &DesignInstanceHalo::bottom, &DesignInstanceHalo::right, &DesignInstanceHalo::top}) {
    auto value = createInstance("halo");
    value.halo.*side = 1;
    EXPECT_THROW(netlist.updateInstance(id, value), std::invalid_argument);
    value.flags = DesignInstanceFlag::kHasHalo;
    value.halo.*side = -1;
    EXPECT_THROW(netlist.updateInstance(id, value), std::invalid_argument);
    value.halo.*side = 1;
    netlist.updateInstance(id, value);
    EXPECT_EQ(netlist.instance(id).halo.*side, 1);
  }
  auto value = createInstance("halo");
  value.route_halo.distance = 1;
  EXPECT_THROW(netlist.updateInstance(id, value), std::invalid_argument);
  value.route_halo = {.distance = 0, .min_layer = routing_layer, .max_layer = routing_layer};
  EXPECT_THROW(netlist.updateInstance(id, value), std::invalid_argument);
  value.flags = DesignInstanceFlag::kHasRouteHalo;
  const TechRoutingLayerId stale{tech.registry().create()};
  tech.registry().destroy(stale.entity());
  for (const auto invalid : {TechRoutingLayerId{}, stale, TechRoutingLayerId{tech_via.entity()}}) {
    value.route_halo = {.min_layer = routing_layer, .max_layer = invalid};
    EXPECT_THROW(netlist.updateInstance(id, value), std::invalid_argument);
    value.route_halo = {.min_layer = invalid, .max_layer = routing_layer};
    EXPECT_THROW(netlist.updateInstance(id, value), std::invalid_argument);
  }
  EXPECT_EQ(netlist.instance(id).flags, DesignInstanceFlag::kHasHalo);
  EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch);
}

TEST_F(DesignStorageTest, RollsBackCreatedPinsForBrokenMasterRelationsAndNameIndexes)
{
  auto& netlist = design.netlistStorage();
  auto& registry = library.libraryRegistry().registry();
  auto& terms = registry.get<LibraryCellMaster>(master.entity()).terms;
  ASSERT_EQ(terms.size(), 2u);
  auto& names = registry.get<LibraryMasterTermNameIndex>(master.entity());
  const auto& entities = design.designRegistry().registry().storage<DesignEntity>();
  const auto live = entities.free_list();
  const auto reject = [&] {
    EXPECT_THROW((void) netlist.createInstance(createInstance("attempt")), std::logic_error);
    EXPECT_FALSE(netlist.findInstance("attempt"));
    EXPECT_EQ(netlist.instanceCount(), 0u);
    EXPECT_EQ(netlist.instanceTermCount(), 0u);
    EXPECT_EQ(entities.free_list(), live);
    EXPECT_NO_THROW(netlist.validateRestoredInstanceTerms());
  };
  const LibraryMasterTermId stale{registry.create()};
  registry.destroy(stale.entity());
  for (const auto invalid : {LibraryMasterTermId{}, stale, LibraryMasterTermId{site.entity()}}) {
    terms.back() = invalid;
    reject();
  }
  terms.back() = output_term;
  auto& owner = registry.get<LibraryMasterTerm>(output_term.entity()).master;
  owner = {};
  reject();
  owner = master;
  names.at("Y").term = input_term;
  reject();
  names.at("Y") = {.term = output_term, .ordinal = 0};
  reject();
  names.erase("Y");
  reject();
  registry.remove<LibraryMasterTermNameIndex>(master.entity());
  reject();
  library.masterTermStorage().rebuildNameIndexes();
  const auto id = netlist.createInstance(createInstance("attempt"));
  EXPECT_EQ(netlist.findInstance("attempt"), id);
  EXPECT_EQ(netlist.instanceTerms(id).size(), 2u);
  EXPECT_NO_THROW(netlist.validateRestoredInstanceTerms());
}

TEST_F(DesignStorageTest, RejectsOversizedMasterAndRestoredPinListsBeforeTraversingThem)
{
  auto& netlist = design.netlistStorage();
  const auto id = netlist.createInstance(createInstance("normal"));
  const auto oversized = static_cast<std::size_t>(std::numeric_limits<uint16_t>::max()) + 2;
  auto& terms = library.libraryRegistry().registry().get<LibraryCellMaster>(master.entity()).terms;
  terms.resize(oversized);
  EXPECT_THROW((void) netlist.createInstance(createInstance("excess")), std::length_error);
  EXPECT_FALSE(netlist.findInstance("excess"));
  terms.resize(2);
  auto& pins = design.designRegistry().registry().get<DesignInstanceTerms>(id.entity()).values;
  pins.resize(oversized);
  EXPECT_THROW(netlist.rebuildInstanceTerms(), std::logic_error);
  EXPECT_EQ(netlist.instanceTermCount(), 2u);
  pins.resize(2);
  EXPECT_NO_THROW(netlist.validateRestoredInstanceTerms());
}

TEST_F(DesignStorageTest, TermLookupRejectsStaleForeignAndMismatchedMasterIndexEntries)
{
  auto& netlist = design.netlistStorage();
  auto& registry = library.libraryRegistry().registry();
  const auto other = library.cellMasterStorage().createCellMaster({.name = "other"});
  const auto foreign = library.masterTermStorage().createMasterTerm(other, {.name = "A"});
  const auto id = netlist.createInstance(createInstance("lookup"));
  const auto input = netlist.findInstanceTerm(id, input_term);
  const auto output = netlist.findInstanceTerm(id, output_term);
  ASSERT_TRUE(input);
  ASSERT_TRUE(output);
  EXPECT_TRUE(netlist.referencesMaster(master));
  EXPECT_TRUE(netlist.referencesMasterTerm(output_term));
  EXPECT_FALSE(netlist.referencesMaster(other));
  EXPECT_FALSE(netlist.referencesMasterTerm(foreign));
  EXPECT_FALSE(netlist.findInstanceTerm(id, foreign));
  EXPECT_EQ(netlist.findInstanceTermData(id, "missing"), nullptr);
  auto& indexed = registry.get<LibraryMasterTermNameIndex>(master.entity()).at("A");
  const LibraryMasterTermId stale{registry.create()};
  registry.destroy(stale.entity());
  for (const auto invalid : {LibraryMasterTermId{}, stale, LibraryMasterTermId{site.entity()}}) {
    EXPECT_FALSE(netlist.findInstanceTerm(id, invalid));
    indexed.term = invalid;
    EXPECT_FALSE(netlist.findInstanceTerm(id, "A"));
    EXPECT_FALSE(netlist.findInstanceTerm(id, input_term));
  }
  indexed = {.term = output_term, .ordinal = 1};
  EXPECT_FALSE(netlist.findInstanceTerm(id, input_term));
  indexed = {.term = input_term, .ordinal = 2};
  EXPECT_EQ(netlist.findInstanceTerm(id, input_term), input);
  indexed.ordinal = 1;
  EXPECT_EQ(netlist.findInstanceTerm(id, "A"), input);
  indexed.ordinal = 0;
  EXPECT_EQ(netlist.findInstanceTermData(id, "A"), &netlist.instanceTerm(input));
}

TEST_F(DesignStorageTest, RestoredPinValidationChecksOrdinalOwnerMasterMembershipAndUniqueness)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto other = library.cellMasterStorage().createCellMaster({.name = "other"});
  const auto foreign = library.masterTermStorage().createMasterTerm(other, {.name = "A"});
  const auto id = netlist.createInstance(createInstance("restored"));
  const auto input = netlist.findInstanceTerm(id, input_term);
  auto& record = registry.get<DesignInstanceTerm>(input.entity());
  record.term_ordinal = 1;
  EXPECT_THROW(netlist.validateRestoredInstanceTerms(), std::logic_error);
  netlist.rebuildInstanceTerms();
  EXPECT_EQ(record.term_ordinal, 0u);
  record.instance = {};
  EXPECT_THROW(netlist.validateRestoredInstanceTerms(), std::logic_error);
  record.instance = id;
  for (const auto invalid : {LibraryMasterTermId{}, LibraryMasterTermId{site.entity()}, foreign, output_term}) {
    record.master_term = invalid;
    EXPECT_THROW(netlist.validateRestoredInstanceTerms(), std::logic_error);
  }
  record.master_term = input_term;
  auto& pins = registry.get<DesignInstanceTerms>(id.entity()).values;
  ASSERT_EQ(pins.size(), 2u);
  pins.front() = {};
  EXPECT_THROW(netlist.validateRestoredInstanceTerms(), std::logic_error);
  EXPECT_THROW(netlist.rebuildInstanceTerms(), std::logic_error);
  EXPECT_FALSE(netlist.destroyInstance(id));
  pins.front() = input;
  const auto last = pins.back();
  pins.pop_back();
  EXPECT_THROW(netlist.validateRestoredInstanceTerms(), std::logic_error);
  netlist.rebuildInstanceTerms();
  EXPECT_EQ(netlist.instanceTermCount(), 1u);
  EXPECT_THROW(netlist.validateRestoredInstanceTerms(), std::logic_error);
  pins.push_back(last);
  netlist.rebuildInstanceTerms();
  EXPECT_EQ(netlist.instanceTermCount(), 2u);
  EXPECT_NO_THROW(netlist.validateRestoredInstanceTerms());
}

TEST_F(DesignStorageTest, DeletionRequiresLiveDetachedPinsAndEmptyConstraintReferences)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto id = netlist.createInstance(createInstance("attached"));
  const auto pin = netlist.findInstanceTerm(id, input_term);
  const auto special = netlist.createSpecialNet({.name = "VDD", .use = DesignSignalUse::kPower});
  EXPECT_FALSE(netlist.contains(DesignInstanceId{pin.entity()}));
  EXPECT_FALSE(netlist.contains(DesignInstanceTermId{id.entity()}));
  EXPECT_FALSE(netlist.contains(DesignInstanceTermId{}));
  EXPECT_THROW((void) netlist.instanceTerm(DesignInstanceTermId{id.entity()}), std::out_of_range);
  netlist.connect(pin, special);
  EXPECT_FALSE(netlist.destroyInstance(id));
  EXPECT_EQ(netlist.instanceTerm(pin).special_net, special);
  netlist.disconnect(pin);
  const auto group = design.constraintStorage().createGroup({.name = "g", .instances = {id}});
  EXPECT_FALSE(netlist.destroyInstance(id));
  ASSERT_TRUE(design.constraintStorage().destroyGroup(group));
  ASSERT_TRUE(registry.get_or_emplace<DesignInstanceConstraintReferences>(id.entity()).values.empty());
  EXPECT_TRUE(netlist.destroyInstance(id));
  EXPECT_FALSE(netlist.destroyInstance(id));
  EXPECT_FALSE(netlist.contains(pin));
  EXPECT_THROW((void) netlist.instance(id), std::out_of_range);
  EXPECT_THROW((void) netlist.instanceTerm(pin), std::out_of_range);
  EXPECT_FALSE(netlist.referencesMasterTerm(input_term));
  EXPECT_FALSE(netlist.referencesMaster(master));
}

}
}
