// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <array>
#include <memory>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "DesignTestFixture.h"
#include "design/constraint/storage/DesignConstraintStorage.h"
#include "design/pin_access/storage/DesignPinAccessStorage.h"
#include "index/LibraryMasterTermNameIndex.h"
#include "service/context/DatabaseContext.h"
#include "service/instance/InstanceService.h"

namespace eccdb {
namespace {

class RecordingObserver final : public DatabaseObserver
{
 public:
  struct Event
  {
    DatabaseChangeDomain domains = DatabaseChangeDomain::kNone;
    std::vector<DesignInstanceId> instances;
    std::vector<DesignNetId> nets;
    std::vector<GeometryOwner> replacements;
  };

  void beforeChange(const DatabaseChange& change) noexcept override
  {
    before = Event{.domains = change.domains,
                   .instances = std::vector<DesignInstanceId>{change.instances.begin(), change.instances.end()},
                   .nets = std::vector<DesignNetId>{change.nets.begin(), change.nets.end()}};
  }

  void afterChange(const DatabaseChange& change) noexcept override
  {
    after = Event{.domains = change.domains,
                  .instances = std::vector<DesignInstanceId>{change.instances.begin(), change.instances.end()},
                  .nets = std::vector<DesignNetId>{change.nets.begin(), change.nets.end()},
                  .replacements = std::vector<GeometryOwner>{change.geometry_replacements.begin(), change.geometry_replacements.end()}};
  }

  std::optional<Event> before;
  std::optional<Event> after;
};

struct InstanceTermServiceMarker
{
  int value = 0;
};

class InstanceServiceTest : public DesignStorageTest
{
 protected:
  void SetUp() override
  {
    DesignStorageTest::SetUp();
    context = std::make_unique<DatabaseContext>(design);
    service = std::make_unique<InstanceService>(*context);
  }

  [[nodiscard]] LibraryCellMasterId createCompatibleMaster(std::string name, bool reverse_order = false)
  {
    const auto replacement = library.cellMasterStorage().createCellMaster(
        LibraryCellMaster{.name = std::move(name), .site = site, .width = 20, .height = 40});
    const auto add_input = [&] {
      return library.masterTermStorage().createMasterTerm(
          replacement, LibraryMasterTerm{.name = "A", .direction = LibraryMasterTermDirection::kInput});
    };
    const auto add_output = [&] {
      return library.masterTermStorage().createMasterTerm(
          replacement, LibraryMasterTerm{.name = "Y", .direction = LibraryMasterTermDirection::kOutput});
    };
    if (reverse_order) {
      replacement_output = add_output();
      replacement_input = add_input();
    } else {
      replacement_input = add_input();
      replacement_output = add_output();
    }
    return replacement;
  }

  [[nodiscard]] LibraryCellMasterId createIncompatibleMaster()
  {
    const auto replacement = library.cellMasterStorage().createCellMaster(
        LibraryCellMaster{.name = "NANDX1", .site = site, .width = 20, .height = 40});
    static_cast<void>(library.masterTermStorage().createMasterTerm(
        replacement, LibraryMasterTerm{.name = "B", .direction = LibraryMasterTermDirection::kInput}));
    static_cast<void>(library.masterTermStorage().createMasterTerm(
        replacement, LibraryMasterTerm{.name = "Y", .direction = LibraryMasterTermDirection::kOutput}));
    return replacement;
  }

  void configurePinAccess(DesignInstanceId instance, DesignInstanceTermId term)
  {
    master_port = library.masterPortStorage().createMasterPort(input_term);
    design.pinAccessStorage().setMasterPortCandidateGroup(
        master_port, 3u,
        {DesignPinAccessPoint{.point = {10, 20}, .layer = routing_layer,
                              .access_directions = DesignPinAccessDirection::kNorth}});
    design.pinAccessStorage().setInstancePinAccessGroup(instance, 3u);
    design.pinAccessStorage().setPreferredInstancePinAccess(
        term, {{.master_port = master_port, .group_index = 3u, .point_index = 0u}});
  }

  std::unique_ptr<DatabaseContext> context;
  std::unique_ptr<InstanceService> service;
  LibraryMasterTermId replacement_input;
  LibraryMasterTermId replacement_output;
  LibraryMasterPortId master_port;
};

TEST_F(InstanceServiceTest, DestroyDetachesBothNetKindsAndCleansOwnedConstraints)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto instance = netlist.createInstance(createInstance("u1", {100, 200}));
  const auto term = netlist.findInstanceTerm(instance, input_term);
  const auto other_term = netlist.findInstanceTerm(instance, output_term);
  ASSERT_TRUE(term);
  ASSERT_TRUE(other_term);
  const auto neighbor = netlist.createInstance(createInstance("u2", {300, 200}));
  const auto neighbor_term = netlist.findInstanceTerm(neighbor, input_term);
  const auto regular = netlist.createNet(DesignNet{.name = "signal"});
  const auto special = netlist.createSpecialNet(DesignNet{.name = "VDD", .use = DesignSignalUse::kPower});
  netlist.connect(term, regular);
  netlist.connect(term, special);
  netlist.connect(neighbor_term, regular);
  netlist.connect(neighbor_term, special);
  configurePinAccess(instance, term);
  registry.emplace<InstanceTermServiceMarker>(term.entity(), InstanceTermServiceMarker{.value = 9});
  ASSERT_TRUE(registry.all_of<InstanceTermServiceMarker>(term.entity()));

  const auto group = design.constraintStorage().createGroup(DesignGroup{.name = "group", .instances = {instance}});
  const auto blockage = design.constraintStorage().createBlockage(
      DesignBlockage{.kind = DesignBlockageKind::kPlacement,
                          .flags = DesignBlockageFlag::kHasComponent,
                          .component = instance,
                          .geometry = {.rects = {{10, 20, 30, 40}}}});
  RecordingObserver observer;
  context->addObserver(observer);

  EXPECT_TRUE(service->destroy(instance));
  EXPECT_FALSE(netlist.contains(instance));
  EXPECT_FALSE(netlist.contains(term));
  EXPECT_FALSE(netlist.contains(other_term));
  EXPECT_FALSE(registry.valid(term.entity()));
  EXPECT_FALSE(registry.valid(other_term.entity()));
  EXPECT_FALSE(registry.all_of<DesignInstanceTerm>(term.entity()));
  EXPECT_FALSE(registry.all_of<InstanceTermServiceMarker>(term.entity()));
  EXPECT_TRUE(netlist.contains(neighbor));
  ASSERT_EQ(netlist.instanceTerms(regular).size(), 1u);
  ASSERT_EQ(netlist.instanceTerms(special).size(), 1u);
  EXPECT_EQ(netlist.instanceTerms(regular).front(), neighbor_term);
  EXPECT_EQ(netlist.instanceTerms(special).front(), neighbor_term);
  EXPECT_TRUE(design.constraintStorage().group(group).instances.empty());
  EXPECT_FALSE(design.constraintStorage().contains(blockage));
  ASSERT_TRUE(observer.before.has_value());
  ASSERT_TRUE(observer.after.has_value());
  EXPECT_TRUE(includes(observer.before->domains, DatabaseChangeDomain::kInstances));
  EXPECT_TRUE(includes(observer.before->domains, DatabaseChangeDomain::kConnectivity));
  EXPECT_TRUE(includes(observer.before->domains, DatabaseChangeDomain::kGeometry));
  EXPECT_TRUE(includes(observer.before->domains, DatabaseChangeDomain::kConstraints));
  EXPECT_EQ(observer.before->instances, (std::vector<DesignInstanceId>{instance}));
  EXPECT_EQ(observer.before->nets, (std::vector<DesignNetId>{regular, special}));
  EXPECT_EQ(observer.after->nets, observer.before->nets);
}

TEST_F(InstanceServiceTest, MoveAdvancesGeometryAndClearsPinAccess)
{
  const auto instance = design.netlistStorage().createInstance(createInstance("u1", {100, 200}));
  const auto term = design.netlistStorage().findInstanceTerm(instance, input_term);
  configurePinAccess(instance, term);
  const auto epoch = design.designRegistry().geometryEpoch();

  service->move(instance, 30, -40);

  EXPECT_EQ(design.netlistStorage().instance(instance).origin, (Point{130, 160}));
  EXPECT_GT(design.designRegistry().geometryEpoch(), epoch);
  EXPECT_FALSE(design.pinAccessStorage().instancePinAccessGroup(instance).has_value());
  EXPECT_TRUE(design.pinAccessStorage().preferredInstancePinAccess(term).empty());
}

TEST_F(InstanceServiceTest, CompatibleMasterSwapPreservesTermIdsAndConnections)
{
  auto& netlist = design.netlistStorage();
  const auto& registry = design.designRegistry().registry();
  // DesignInstanceTerm caches LibraryMasterTerm addresses. Create alternate
  // masters before materializing the instance so later EnTT growth cannot
  // invalidate the fixture master-term pointers under test.
  const auto replacement = createCompatibleMaster("INVX2", true);
  const auto instance = netlist.createInstance(createInstance("u1"));
  const auto input = netlist.findInstanceTerm(instance, input_term);
  const auto output = netlist.findInstanceTerm(instance, output_term);
  ASSERT_TRUE(input);
  ASSERT_TRUE(output);
  const auto* const input_payload = &registry.get<const DesignInstanceTerm>(input.entity());
  const auto* const output_payload = &registry.get<const DesignInstanceTerm>(output.entity());
  const auto regular = netlist.createNet(DesignNet{.name = "signal"});
  const auto special = netlist.createSpecialNet(DesignNet{.name = "VDD", .use = DesignSignalUse::kPower});
  netlist.connect(input, regular);
  netlist.connect(output, special);
  configurePinAccess(instance, input);

  service->swapMasterCompatible(instance, replacement);

  EXPECT_EQ(netlist.findInstanceTerm(instance, "A"), input);
  EXPECT_EQ(netlist.findInstanceTerm(instance, "Y"), output);
  EXPECT_EQ(&registry.get<const DesignInstanceTerm>(input.entity()), input_payload);
  EXPECT_EQ(&registry.get<const DesignInstanceTerm>(output.entity()), output_payload);
  EXPECT_EQ(netlist.instanceTerm(input).master_term, replacement_input);
  EXPECT_EQ(netlist.instanceTerm(output).master_term, replacement_output);
  EXPECT_EQ(netlist.instanceTerm(input).net, regular);
  EXPECT_EQ(netlist.instanceTerm(output).special_net, special);
  ASSERT_EQ(netlist.instanceTerms(instance).size(), 2u);
  EXPECT_EQ(netlist.instanceTerms(instance).front(), output);
  EXPECT_FALSE(design.pinAccessStorage().instancePinAccessGroup(instance).has_value());
  EXPECT_TRUE(design.pinAccessStorage().preferredInstancePinAccess(input).empty());
}

TEST_F(InstanceServiceTest, IncompatibleMasterSwapFailsWithoutChangingScope)
{
  auto& netlist = design.netlistStorage();
  const auto incompatible = createIncompatibleMaster();
  const auto instance = netlist.createInstance(createInstance("u1"));
  const auto input = netlist.findInstanceTerm(instance, input_term);
  const auto regular = netlist.createNet(DesignNet{.name = "signal"});
  netlist.connect(input, regular);
  configurePinAccess(instance, input);
  const auto old_master = netlist.instance(instance).master;
  const auto revision = context->revision();

  EXPECT_THROW(service->swapMasterCompatible(instance, incompatible), std::invalid_argument);

  EXPECT_EQ(netlist.instance(instance).master, old_master);
  EXPECT_EQ(netlist.findInstanceTerm(instance, "A"), input);
  EXPECT_EQ(netlist.instanceTerm(input).net, regular);
  EXPECT_EQ(design.pinAccessStorage().instancePinAccessGroup(instance), std::optional<uint32_t>{3u});
  EXPECT_EQ(design.pinAccessStorage().preferredInstancePinAccess(input).size(), 1u);
  EXPECT_EQ(context->revision(), revision);
}

TEST_F(InstanceServiceTest, RejectsMalformedReplacementTermRelationsWithoutMutatingInstance)
{
  auto& netlist = design.netlistStorage();
  const auto& registry = design.designRegistry().registry();
  const auto replacement = createCompatibleMaster("INVX2");
  const auto instance = netlist.createInstance(createInstance("u1"));
  const auto input = netlist.findInstanceTerm(instance, input_term);
  const auto output = netlist.findInstanceTerm(instance, output_term);
  ASSERT_TRUE(input);
  ASSERT_TRUE(output);
  const auto* const input_payload = &registry.get<const DesignInstanceTerm>(input.entity());
  const auto* const output_payload = &registry.get<const DesignInstanceTerm>(output.entity());
  const auto regular = netlist.createNet(DesignNet{.name = "signal"});
  const auto special = netlist.createSpecialNet(DesignNet{.name = "VDD", .use = DesignSignalUse::kPower});
  netlist.connect(input, regular);
  netlist.connect(output, special);

  const auto original_master = netlist.instance(instance).master;
  const auto input_master_term = netlist.instanceTerm(input).master_term;
  const auto output_master_term = netlist.instanceTerm(output).master_term;
  const std::array original_terms{input, output};
  const auto revision = context->revision();
  const auto assert_unchanged = [&] {
    EXPECT_EQ(netlist.instance(instance).master, original_master);
    const auto terms = netlist.instanceTerms(instance);
    ASSERT_EQ(terms.size(), original_terms.size());
    EXPECT_EQ(terms[0], original_terms[0]);
    EXPECT_EQ(terms[1], original_terms[1]);
    EXPECT_EQ(netlist.findInstanceTerm(instance, "A"), input);
    EXPECT_EQ(netlist.findInstanceTerm(instance, "Y"), output);
    EXPECT_EQ(&registry.get<const DesignInstanceTerm>(input.entity()), input_payload);
    EXPECT_EQ(&registry.get<const DesignInstanceTerm>(output.entity()), output_payload);
    EXPECT_EQ(netlist.instanceTerm(input).master_term, input_master_term);
    EXPECT_EQ(netlist.instanceTerm(output).master_term, output_master_term);
    EXPECT_EQ(netlist.instanceTerm(input).net, regular);
    EXPECT_EQ(netlist.instanceTerm(input).special_net, DesignNetId{});
    EXPECT_EQ(netlist.instanceTerm(output).net, DesignNetId{});
    EXPECT_EQ(netlist.instanceTerm(output).special_net, special);
    ASSERT_EQ(netlist.instanceTerms(regular).size(), 1u);
    EXPECT_EQ(netlist.instanceTerms(regular).front(), input);
    ASSERT_EQ(netlist.instanceTerms(special).size(), 1u);
    EXPECT_EQ(netlist.instanceTerms(special).front(), output);
    EXPECT_EQ(context->revision(), revision);
  };

  auto& replacement_terms = library.libraryRegistry().registry().get<LibraryCellMaster>(replacement.entity()).terms;
  const auto valid_terms = replacement_terms;

  replacement_terms = {replacement_input, replacement_input};
  EXPECT_ANY_THROW(service->swapMasterCompatible(instance, replacement));
  assert_unchanged();

  replacement_terms = {input_term, replacement_output};
  EXPECT_ANY_THROW(service->swapMasterCompatible(instance, replacement));
  assert_unchanged();

  replacement_terms = {replacement_input, LibraryMasterTermId{}};
  EXPECT_ANY_THROW(service->swapMasterCompatible(instance, replacement));
  assert_unchanged();

  replacement_terms = valid_terms;
  auto& libraries = library.libraryRegistry().registry();
  const LibraryMasterTermId stale{libraries.create()};
  libraries.destroy(stale.entity());
  for (const auto invalid : {stale, LibraryMasterTermId{site.entity()}}) {
    replacement_terms.back() = invalid;
    EXPECT_THROW(service->swapMasterCompatible(instance, replacement), std::invalid_argument);
    assert_unchanged();
  }
  replacement_terms = valid_terms;
  auto& names = libraries.get<LibraryMasterTermNameIndex>(replacement.entity());
  names.at("Y").term = replacement_input;
  EXPECT_THROW(service->swapMasterCompatible(instance, replacement), std::invalid_argument);
  assert_unchanged();
  names.erase("Y");
  EXPECT_THROW(service->swapMasterCompatible(instance, replacement), std::invalid_argument);
  assert_unchanged();
}

TEST_F(InstanceServiceTest, RejectsDestroyOfMustJoinEndpointBeforeChangingAnything)
{
  auto& netlist = design.netlistStorage();
  const auto instance = netlist.createInstance(createInstance("joined"));
  const auto term = netlist.findInstanceTerm(instance, input_term);
  const auto net = netlist.createNet(DesignNet{.name = "joined_net", .flags = DesignNetFlag::kMustJoin});
  netlist.connect(term, net);
  const auto revision = context->revision();
  EXPECT_THROW((void) service->destroy(instance), std::invalid_argument);
  EXPECT_TRUE(netlist.contains(instance));
  ASSERT_EQ(netlist.instanceTerms(net).size(), 1u);
  EXPECT_EQ(netlist.instanceTerms(net).front(), term);
  EXPECT_EQ(context->revision(), revision);
}

TEST_F(InstanceServiceTest, TranslationOverflowIsRejectedWithoutMutation)
{
  const auto instance = design.netlistStorage().createInstance(
      createInstance("edge", {std::numeric_limits<int32_t>::max(), 0}));
  const auto revision = context->revision();
  EXPECT_THROW(service->move(instance, 1, 0), std::overflow_error);
  EXPECT_EQ(design.netlistStorage().instance(instance).origin.x, std::numeric_limits<int32_t>::max());
  EXPECT_EQ(context->revision(), revision);
}

TEST_F(InstanceServiceTest, FullValueUpdateClassifiesConstraintAndHaloChanges)
{
  const auto instance = design.netlistStorage().createInstance(createInstance("u1"));
  const auto region = design.constraintStorage().createRegion(
      DesignRegion{.name = "region", .rectangles = {{0, 0, 100, 100}}});
  RecordingObserver observer;
  context->addObserver(observer);
  auto value = design.netlistStorage().instance(instance);
  value.flags |= DesignInstanceFlag::kHasRegion | DesignInstanceFlag::kHasHalo;
  value.region = region;
  value.halo = {.left = 1, .bottom = 2, .right = 3, .top = 4};
  const auto epoch = design.routingStorage().geometryEpoch();
  service->update(instance, std::move(value));
  ASSERT_TRUE(observer.after.has_value());
  EXPECT_TRUE(includes(observer.after->domains, DatabaseChangeDomain::kConstraints));
  EXPECT_TRUE(includes(observer.after->domains, DatabaseChangeDomain::kFloorplan));
  EXPECT_TRUE(includes(observer.after->domains, DatabaseChangeDomain::kGeometry));
  EXPECT_GT(design.routingStorage().geometryEpoch(), epoch);
}

TEST_F(InstanceServiceTest, CreationAndDeletionAdvanceGeometryOnceWithEitherFormOfInlineBounds)
{
  RecordingObserver observer;
  context->addObserver(observer);
  const auto epoch = design.designRegistry().geometryEpoch();
  const auto plain = service->create(createInstance("plain"));
  ASSERT_TRUE(observer.after);
  EXPECT_EQ(observer.after->domains, DatabaseChangeDomain::kInstances | DatabaseChangeDomain::kGeometry);
  EXPECT_EQ(observer.after->instances, (std::vector<DesignInstanceId>{plain}));
  const std::array bounds{Rect{0, 0, 20, 20}};
  auto value = createInstance("span");
  value.flags = DesignInstanceFlag::kHasRegionBounds;
  const auto span = service->create(value, bounds);
  value.name = "owner";
  value.region_bounds = {bounds.front()};
  const auto owner = service->create(value);
  EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch + 3);
  EXPECT_EQ(design.netlistStorage().instance(span).region_bounds, value.region_bounds);
  EXPECT_EQ(design.netlistStorage().instance(owner).region_bounds, value.region_bounds);
  EXPECT_TRUE(service->destroy(span));
  EXPECT_TRUE(service->destroy(owner));
  EXPECT_TRUE(service->destroy(plain));
  EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch + 6);
  const auto revision = context->revision();
  EXPECT_FALSE(service->destroy(plain));
  EXPECT_THROW(service->move(plain, 0, 0), std::invalid_argument);
  EXPECT_EQ(context->revision(), revision);
}

TEST_F(InstanceServiceTest, DestroyReportsUnresolvedRestoredConstraintWithoutPublishingDeletion)
{
  auto& netlist = design.netlistStorage();
  const auto instance = netlist.createInstance(createInstance("bad_reference"));
  auto& registry = design.designRegistry().registry();
  registry.emplace<DesignInstanceConstraintReferences>(instance.entity(),
                                                       DesignInstanceConstraintReferences{.values = {design.rootId().entity()}});
  const auto revision = context->revision();
  EXPECT_THROW((void) service->destroy(instance), std::logic_error);
  EXPECT_TRUE(netlist.contains(instance));
  EXPECT_EQ(context->revision(), revision);
  registry.remove<DesignInstanceConstraintReferences>(instance.entity());
  EXPECT_TRUE(service->destroy(instance));
}

TEST_F(InstanceServiceTest, InlineReplacementPublishesOnlyTheReplacedOwnerAndPreservesBoundsOnMetadataEdits)
{
  auto& netlist = design.netlistStorage();
  const auto instance = netlist.createInstance(createInstance("original"));
  const auto input = netlist.findInstanceTerm(instance, input_term);
  configurePinAccess(instance, input);
  RecordingObserver observer;
  context->addObserver(observer);
  const auto epoch = design.designRegistry().geometryEpoch();
  auto value = netlist.instance(instance);
  value.flags |= DesignInstanceFlag::kHasRegionBounds;
  value.region_bounds = {{0, 0, 15, 20}};
  service->update(instance, value);
  const auto owner = GeometryOwner::from(GeometryOwnerDomain::kDesignInstance, instance);
  ASSERT_TRUE(observer.after);
  EXPECT_EQ(observer.after->replacements, (std::vector<GeometryOwner>{owner}));
  EXPECT_EQ(observer.after->domains, DatabaseChangeDomain::kInstances | DatabaseChangeDomain::kGeometry);
  EXPECT_EQ(design.pinAccessStorage().instancePinAccessGroup(instance), 3u);
  EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch + 1);
  const auto revision = context->revision();
  service->update(instance, value);
  service->rename(instance, "original");
  service->swapMasterCompatible(instance, master);
  service->replaceMaster(instance, master);
  EXPECT_EQ(context->revision(), revision);
  value.origin = {5, 7};
  const std::array replacement{Rect{0, 0, 100, 110}};
  service->update(instance, value, replacement);
  EXPECT_EQ(observer.after->replacements, (std::vector<GeometryOwner>{owner}));
  EXPECT_TRUE(includes(observer.after->domains, DatabaseChangeDomain::kPinAccess));
  EXPECT_FALSE(design.pinAccessStorage().instancePinAccessGroup(instance));
  EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch + 2);
  value = netlist.instance(instance);
  value.region_bounds.clear();
  service->update(instance, value);
  EXPECT_EQ(netlist.instance(instance).region_bounds, (std::vector<Rect>{replacement.front()}));
  EXPECT_TRUE(observer.after->replacements.empty());
  service->rename(instance, "renamed");
  EXPECT_FALSE(netlist.findInstance("original"));
  EXPECT_EQ(netlist.findInstance("renamed"), instance);
  EXPECT_EQ(observer.after->domains, DatabaseChangeDomain::kInstances);
  EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch + 2);
}

TEST_F(InstanceServiceTest, MetadataUpdatesDistinguishWeightNameSourceAndNamedRegion)
{
  auto& netlist = design.netlistStorage();
  auto value = createInstance("start");
  const auto instance = netlist.createInstance(value);
  const auto west = design.constraintStorage().createRegion({.name = "west", .rectangles = {{0, 0, 10, 10}}});
  const auto east = design.constraintStorage().createRegion({.name = "east", .rectangles = {{20, 0, 30, 10}}});
  RecordingObserver observer;
  context->addObserver(observer);
  const auto epoch = design.designRegistry().geometryEpoch();
  const auto revision = context->revision();
  value.master = {};
  EXPECT_THROW(service->update(instance, value), std::invalid_argument);
  value.master = master;
  value.flags = DesignInstanceFlag::kHasRegion;
  EXPECT_THROW(service->update(instance, value), std::invalid_argument);
  EXPECT_FALSE(observer.after);
  value.flags = DesignInstanceFlag::kHasWeight;
  service->update(instance, value);
  value.weight = 12;
  service->update(instance, value);
  value.source = DesignInstanceSource::kTiming;
  service->update(instance, value);
  value.name = "finish";
  service->update(instance, value);
  ASSERT_TRUE(observer.after);
  EXPECT_EQ(observer.after->domains, DatabaseChangeDomain::kInstances);
  EXPECT_EQ(context->revision(), revision + 4);
  EXPECT_EQ(netlist.findInstance("finish"), instance);
  EXPECT_EQ(netlist.instance(instance).weight, 12);
  EXPECT_EQ(netlist.instance(instance).source, DesignInstanceSource::kTiming);
  value.flags |= DesignInstanceFlag::kHasRegion;
  value.region = west;
  service->update(instance, value);
  value.region = east;
  service->update(instance, value);
  EXPECT_EQ(netlist.instance(instance).region, value.region);
  EXPECT_EQ(observer.after->domains, DatabaseChangeDomain::kInstances | DatabaseChangeDomain::kConstraints);
  EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch);
}

TEST_F(InstanceServiceTest, EachHaloSideAndRouteHaloFieldPublishesItsOwnChangeDomains)
{
  auto& netlist = design.netlistStorage();
  auto value = createInstance("halo");
  const auto instance = netlist.createInstance(value);
  const auto layer_entity = tech.registry().create();
  tech.registry().emplace<TechLayerInfo>(layer_entity, TechLayerInfo{.name = "M2"});
  tech.registry().emplace<TechRoutingLayer>(layer_entity, TechRoutingLayer{});
  const TechRoutingLayerId second{layer_entity};
  RecordingObserver observer;
  context->addObserver(observer);
  const auto epoch = design.designRegistry().geometryEpoch();
  value.flags = DesignInstanceFlag::kHasHalo;
  service->update(instance, value);
  for (const auto side : {&DesignInstanceHalo::left, &DesignInstanceHalo::bottom, &DesignInstanceHalo::right, &DesignInstanceHalo::top}) {
    value.halo.*side = 3;
    observer.after.reset();
    service->update(instance, value);
    ASSERT_TRUE(observer.after);
    EXPECT_EQ(observer.after->domains,
              DatabaseChangeDomain::kInstances | DatabaseChangeDomain::kFloorplan | DatabaseChangeDomain::kGeometry);
    EXPECT_EQ(netlist.instance(instance).halo.*side, 3);
  }
  EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch + 5);
  value.flags |= DesignInstanceFlag::kHasRouteHalo;
  const std::array<DesignInstanceRouteHalo, 4> routes{{{0, routing_layer, routing_layer}, {10, routing_layer, routing_layer},
                                                      {10, routing_layer, second}, {10, second, second}}};
  for (const auto route : routes) {
    value.route_halo = route;
    observer.after.reset();
    service->update(instance, value);
    ASSERT_TRUE(observer.after);
    EXPECT_EQ(observer.after->domains,
              DatabaseChangeDomain::kInstances | DatabaseChangeDomain::kFloorplan | DatabaseChangeDomain::kRouting);
    EXPECT_EQ(netlist.instance(instance).route_halo.distance, route.distance);
    EXPECT_EQ(netlist.instance(instance).route_halo.min_layer, route.min_layer);
    EXPECT_EQ(netlist.instance(instance).route_halo.max_layer, route.max_layer);
  }
  EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch + 5);
}

TEST_F(InstanceServiceTest, PlacementBatchValidatesAllEntriesAndCoalescesInstancesAndNets)
{
  auto& netlist = design.netlistStorage();
  const auto first = netlist.createInstance(createInstance("first"));
  const auto second = netlist.createInstance(createInstance("second"));
  const auto pin = netlist.findInstanceTerm(first, input_term);
  configurePinAccess(first, pin);
  const auto regular = netlist.createNet({.name = "signal"});
  const auto special = netlist.createSpecialNet({.name = "VDD"});
  netlist.connect(pin, regular);
  netlist.connect(netlist.findInstanceTerm(first, output_term), regular);
  netlist.connect(netlist.findInstanceTerm(second, input_term), regular);
  netlist.connect(netlist.findInstanceTerm(second, output_term), special);
  RecordingObserver observer;
  context->addObserver(observer);
  const auto epoch = design.designRegistry().geometryEpoch();
  const auto revision = context->revision();
  const InstancePlacement moved{first, {1, 2}, DesignOrientation::kN, DesignPlacementStatus::kPlaced};
  const InstancePlacement rotated{second, {}, DesignOrientation::kE, DesignPlacementStatus::kPlaced};
  const InstancePlacement fixed{first, {1, 2}, DesignOrientation::kN, DesignPlacementStatus::kFixed};
  auto invalid = rotated;
  invalid.orientation = static_cast<DesignOrientation>(255);
  EXPECT_THROW(service->placeBatch(std::array{moved, invalid}), std::invalid_argument);
  invalid = rotated;
  invalid.status = static_cast<DesignPlacementStatus>(255);
  EXPECT_THROW(service->placeBatch(std::array{moved, invalid}), std::invalid_argument);
  EXPECT_THROW(service->placeBatch(std::array{moved, InstancePlacement{}}), std::invalid_argument);
  service->placeBatch({});
  EXPECT_EQ(netlist.instance(first).origin, Point{});
  EXPECT_EQ(design.pinAccessStorage().instancePinAccessGroup(first), 3u);
  EXPECT_FALSE(observer.after);
  service->placeBatch(std::array{rotated, moved, fixed, rotated});
  ASSERT_TRUE(observer.after);
  EXPECT_EQ(observer.after->instances, (std::vector<DesignInstanceId>{first, second}));
  EXPECT_EQ(observer.after->nets, (std::vector<DesignNetId>{regular, special}));
  EXPECT_EQ(observer.after->domains, DatabaseChangeDomain::kInstances | DatabaseChangeDomain::kGeometry | DatabaseChangeDomain::kPinAccess);
  EXPECT_EQ(netlist.instance(first).origin, moved.origin);
  EXPECT_EQ(netlist.instance(first).placement_status, DesignPlacementStatus::kFixed);
  EXPECT_EQ(netlist.instance(second).orientation, DesignOrientation::kE);
  EXPECT_FALSE(design.pinAccessStorage().instancePinAccessGroup(first));
  service->placeBatch(std::array{rotated, fixed});
  EXPECT_EQ(context->revision(), revision + 1);
  EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch + 1);
}

TEST_F(InstanceServiceTest, PlaceAndMoveCheckBothCoordinateLimitsAndSingleFieldPlacementChanges)
{
  constexpr auto lower = std::numeric_limits<int32_t>::min();
  constexpr auto upper = std::numeric_limits<int32_t>::max();
  auto& netlist = design.netlistStorage();
  const auto instance = netlist.createInstance(createInstance("boundary"));
  service->move(instance, lower, upper);
  EXPECT_THROW(service->move(instance, -1, 0), std::overflow_error);
  EXPECT_THROW(service->move(instance, 0, 1), std::overflow_error);
  EXPECT_EQ(netlist.instance(instance).origin, (Point{lower, upper}));
  const Point edge{upper, lower};
  service->place(instance, edge, DesignOrientation::kN, DesignPlacementStatus::kPlaced);
  EXPECT_THROW(service->move(instance, 1, 0), std::overflow_error);
  EXPECT_THROW(service->move(instance, 0, -1), std::overflow_error);
  EXPECT_EQ(netlist.instance(instance).origin, edge);
  const auto epoch = design.designRegistry().geometryEpoch();
  service->place(instance, edge, DesignOrientation::kW, DesignPlacementStatus::kPlaced);
  service->place(instance, edge, DesignOrientation::kW, DesignPlacementStatus::kCover);
  EXPECT_EQ(netlist.instance(instance).orientation, DesignOrientation::kW);
  EXPECT_EQ(netlist.instance(instance).placement_status, DesignPlacementStatus::kCover);
  EXPECT_EQ(design.designRegistry().geometryEpoch(), epoch + 2);
}

TEST_F(InstanceServiceTest, MasterReplacementChecksHandlesCapacityAndTerminalCompatibility)
{
  auto& netlist = design.netlistStorage();
  auto& libraries = library.libraryRegistry().registry();
  const auto replacement = createCompatibleMaster("ALT");
  const auto instance = netlist.createInstance(createInstance("check"));
  const auto pin = netlist.findInstanceTerm(instance, input_term);
  const auto revision = context->revision();
  const LibraryCellMasterId stale{libraries.create()};
  libraries.destroy(stale.entity());
  for (const auto invalid : {LibraryCellMasterId{}, stale, LibraryCellMasterId{site.entity()}}) {
    EXPECT_THROW(service->replaceMaster(instance, invalid), std::invalid_argument);
    EXPECT_THROW(service->replaceMaster(instance, invalid, false), std::invalid_argument);
  }
  netlist.swapMasterCompatible(instance, master);
  auto& alternative = libraries.get<LibraryMasterTerm>(replacement_input.entity());
  alternative.direction = LibraryMasterTermDirection::kInOut;
  EXPECT_THROW(service->swapMasterCompatible(instance, replacement), std::invalid_argument);
  alternative.direction = LibraryMasterTermDirection::kInput;
  alternative.use = LibraryMasterTermUse::kClock;
  EXPECT_THROW(service->swapMasterCompatible(instance, replacement), std::invalid_argument);
  auto& terms = libraries.get<LibraryCellMaster>(replacement.entity()).terms;
  terms.resize(static_cast<std::size_t>(std::numeric_limits<uint16_t>::max()) + 2);
  EXPECT_THROW(service->replaceMaster(instance, replacement), std::length_error);
  EXPECT_EQ(netlist.instance(instance).master, master);
  EXPECT_EQ(netlist.findInstanceTerm(instance, input_term), pin);
  EXPECT_EQ(context->revision(), revision);
}

TEST_F(InstanceServiceTest, MasterReplacementRejectsRestoredPinListExceedingTheDesignCountBeforeRetirement)
{
  auto& netlist = design.netlistStorage();
  auto& registry = design.designRegistry().registry();
  const auto replacement = createCompatibleMaster("ALT");
  const auto instance = netlist.createInstance(createInstance("restored"));
  const auto input = netlist.findInstanceTerm(instance, input_term);
  const auto output = netlist.findInstanceTerm(instance, output_term);
  const auto signal = netlist.createNet({.name = "signal"});
  netlist.connect(input, signal);
  auto& pins = registry.get<DesignInstanceTerms>(instance.entity()).values;
  ASSERT_EQ(netlist.instanceTermCount(), 2u);
  ASSERT_EQ(pins, (std::vector<DesignInstanceTermId>{input, output}));
  pins.push_back(input);
  const auto revision = context->revision();
  RecordingObserver observer;
  context->addObserver(observer);
  EXPECT_THROW(service->replaceMaster(instance, replacement, false), std::length_error);
  context->removeObserver(observer);
  EXPECT_FALSE(observer.before);
  EXPECT_FALSE(observer.after);
  EXPECT_EQ(context->revision(), revision);
  EXPECT_EQ(netlist.instance(instance).master, master);
  EXPECT_EQ(netlist.instanceTermCount(), 2u);
  EXPECT_EQ(netlist.instanceTerm(input).net, signal);
  ASSERT_EQ(pins, (std::vector<DesignInstanceTermId>{input, output, input}));

  pins.pop_back();
  ASSERT_NO_THROW(netlist.validateRestoredInstanceTerms());
  service->replaceMaster(instance, replacement, false);
  EXPECT_EQ(netlist.instance(instance).master, replacement);
  EXPECT_EQ(netlist.instanceTermCount(), 2u);
  EXPECT_TRUE(netlist.instanceTerms(signal).empty());
  EXPECT_EQ(context->revision(), revision + 1);
  EXPECT_NO_THROW(netlist.validateRestoredInstanceTerms());
}

TEST_F(InstanceServiceTest, ReplacementRetainsCompatibleIdsOrRebuildsAndDisconnectsOnRequest)
{
  auto& netlist = design.netlistStorage();
  const auto replacement = createCompatibleMaster("ALT", true);
  const auto instance = netlist.createInstance(createInstance("retarget"));
  const auto pin = netlist.findInstanceTerm(instance, input_term);
  configurePinAccess(instance, pin);
  const auto regular = netlist.createNet({.name = "signal"});
  const auto special = netlist.createSpecialNet({.name = "VDD"});
  netlist.connect(pin, regular);
  netlist.connect(pin, special);
  service->replaceMaster(instance, replacement);
  EXPECT_EQ(netlist.findInstanceTerm(instance, replacement_input), pin);
  EXPECT_EQ(netlist.instanceTerm(pin).net, regular);
  EXPECT_EQ(netlist.instanceTerm(pin).special_net, special);
  EXPECT_FALSE(design.pinAccessStorage().instancePinAccessGroup(instance));
  service->replaceMaster(instance, replacement, false);
  EXPECT_FALSE(netlist.contains(pin));
  const auto rebuilt = netlist.findInstanceTerm(instance, replacement_input);
  ASSERT_TRUE(rebuilt);
  EXPECT_FALSE(netlist.instanceTerm(rebuilt).net);
  EXPECT_FALSE(netlist.instanceTerm(rebuilt).special_net);
  EXPECT_TRUE(netlist.instanceTerms(regular).empty());
  EXPECT_TRUE(netlist.instanceTerms(special).empty());
  const auto partial = createIncompatibleMaster();
  service->replaceMaster(instance, partial);
  const auto matching = netlist.findInstanceTerm(instance, "Y");
  ASSERT_TRUE(matching);
  EXPECT_FALSE(netlist.instanceTerm(matching).net);
  EXPECT_FALSE(netlist.instanceTerm(matching).special_net);
  EXPECT_NO_THROW(netlist.validateRestoredInstanceTerms());
}

TEST_F(InstanceServiceTest, ReplacementReconnectsByNameAndPublishesNewWildcardMatches)
{
  auto& netlist = design.netlistStorage();
  const auto replacement = createIncompatibleMaster();
  const auto instance = netlist.createInstance(createInstance("retarget", {10, 20}));
  const auto input = netlist.findInstanceTerm(instance, input_term);
  const auto output = netlist.findInstanceTerm(instance, output_term);
  const auto regular = netlist.createNet({.name = "signal"});
  const auto special = netlist.createSpecialNet({.name = "VDD"});
  const auto wildcard = netlist.createSpecialNet({.name = "VSS"});
  netlist.addSpecialNetWildcard(wildcard, "B");
  netlist.connect(output, regular);
  netlist.connect(output, special);
  configurePinAccess(instance, input);
  RecordingObserver observer;
  context->addObserver(observer);
  service->replaceMaster(instance, replacement);
  ASSERT_TRUE(observer.before);
  ASSERT_TRUE(observer.after);
  EXPECT_EQ(observer.before->nets, (std::vector<DesignNetId>{regular, special}));
  EXPECT_EQ(observer.after->nets, (std::vector<DesignNetId>{regular, special, wildcard}));
  EXPECT_FALSE(netlist.contains(input));
  EXPECT_FALSE(netlist.contains(output));
  EXPECT_EQ(netlist.instance(instance).origin, (Point{10, 20}));
  EXPECT_FALSE(design.pinAccessStorage().instancePinAccessGroup(instance));
  const auto new_output = netlist.findInstanceTerm(instance, "Y");
  ASSERT_TRUE(new_output);
  EXPECT_EQ(netlist.instanceTerm(new_output).net, regular);
  EXPECT_EQ(netlist.instanceTerm(new_output).special_net, special);
  EXPECT_EQ(netlist.specialNetForInstanceTerm(netlist.findInstanceTerm(instance, "B")), wildcard);
  EXPECT_NO_THROW(netlist.validateRestoredInstanceTerms());
}

TEST_F(InstanceServiceTest, MissingMustJoinPinRollsBackStagedConnectionsAndKeepsPinAccess)
{
  auto& netlist = design.netlistStorage();
  const auto replacement = library.cellMasterStorage().createCellMaster({.name = "A_ONLY"});
  (void) library.masterTermStorage().createMasterTerm(replacement, {.name = "A", .direction = LibraryMasterTermDirection::kInput});
  const auto instance = netlist.createInstance(createInstance("joined"));
  const auto input = netlist.findInstanceTerm(instance, input_term);
  const auto output = netlist.findInstanceTerm(instance, output_term);
  configurePinAccess(instance, input);
  const auto regular = netlist.createNet({.name = "signal"});
  const auto special = netlist.createSpecialNet({.name = "VDD"});
  const auto joined = netlist.createNet({.name = "joined", .flags = DesignNetFlag::kMustJoin});
  netlist.connect(input, regular);
  netlist.connect(input, special);
  netlist.connect(output, joined);
  const auto revision = context->revision();
  EXPECT_THROW(service->replaceMaster(instance, replacement), std::invalid_argument);
  EXPECT_EQ(netlist.instance(instance).master, master);
  EXPECT_EQ(netlist.findInstanceTerm(instance, input_term), input);
  EXPECT_EQ(netlist.findInstanceTerm(instance, output_term), output);
  for (const auto net : {regular, special}) {
    ASSERT_EQ(netlist.instanceTerms(net).size(), 1u);
    EXPECT_EQ(netlist.instanceTerms(net).front(), input);
  }
  EXPECT_EQ(netlist.instanceTerm(output).net, joined);
  EXPECT_EQ(design.pinAccessStorage().instancePinAccessGroup(instance), 3u);
  EXPECT_EQ(design.pinAccessStorage().preferredInstancePinAccess(input).size(), 1u);
  EXPECT_EQ(context->revision(), revision);
  EXPECT_NO_THROW(netlist.validateRestoredInstanceTerms());
}

}  // namespace
}  // namespace eccdb
