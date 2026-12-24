// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

#include "library/LibraryStore.h"
#include "tech/TechStore.h"
#include "tech/via_master/storage/ViaMasterInput.h"

namespace eccdb {
namespace {

class LibraryOwnerGeometryTest : public testing::Test
{
 protected:
  void SetUp() override
  {
    const auto bottom = tech.createRoutingLayer({.name = "M1"});
    const auto cut = tech.createCutLayer({.name = "V1"});
    const auto top = tech.createRoutingLayer({.name = "M2"});
    layer = TechLayerId{bottom.entity()};
    via = tech.viaMasterStorage().createFixedViaMaster(
        {.name = "V12"}, {.bottom_layer = bottom,
                          .bottom_geometry = {.rects = {{-2, -2, 2, 2}}},
                          .cut_layer = cut,
                          .cut_geometry = {.rects = {{-1, -1, 1, 1}}},
                          .top_layer = top,
                          .top_geometry = {.rects = {{-3, -3, 3, 3}}}});
    master = library.cellMasterStorage().createCellMaster({.name = "CELL", .width = 100, .height = 100});
    term = library.masterTermStorage().createMasterTerm(master, {.name = "A"});
  }

  TechStore tech;
  LibraryStore library{tech.techRegistry()};
  TechLayerId layer;
  TechViaMasterId via;
  LibraryCellMasterId master;
  LibraryMasterTermId term;
};

TEST_F(LibraryOwnerGeometryTest, SitesStayLiveWhileReferencedAndRejectStaleOrMistypedIds)
{
  auto& sites = library.siteStorage();
  auto& masters = library.cellMasterStorage();
  EXPECT_THROW((void) sites.createSite({}), std::invalid_argument);
  const auto core = sites.createSite({.name = "CORE", .width = 20});
  const auto pad = sites.createSite({.name = "PAD"});
  EXPECT_THROW((void) sites.createSite({.name = "CORE"}), std::invalid_argument);
  EXPECT_EQ(sites.siteCount(), 2u);
  EXPECT_EQ(sites.findSiteById(core.packed()), core);
  EXPECT_FALSE(sites.findSiteById(master.packed()));
  EXPECT_FALSE(sites.contains(LibrarySiteId{master.entity()}));
  sites.updateSite(core, {.name = "CORE", .width = 40});
  EXPECT_THROW(sites.updateSite(core, {.name = "PAD"}), std::invalid_argument);
  EXPECT_EQ(sites.site(core).width, 40);
  EXPECT_EQ(sites.findSite("CORE"), core);
  const auto placed = masters.createCellMaster({.name = "PLACED", .site = core});
  EXPECT_FALSE(sites.destroySite(core));
  EXPECT_TRUE(sites.destroySite(pad));
  EXPECT_FALSE(sites.destroySite(pad));
  EXPECT_FALSE(sites.findSiteById(pad.packed()));
  EXPECT_THROW((void) sites.site(pad), std::out_of_range);
  EXPECT_EQ(sites.sites(), (std::vector<LibrarySiteId>{core}));
  EXPECT_THROW(masters.updateCellMaster(placed, {.name = "PLACED", .site = pad}), std::invalid_argument);
  EXPECT_THROW(masters.updateCellMaster(placed, {.name = "PLACED", .site = LibrarySiteId{master.entity()}}), std::invalid_argument);
  EXPECT_EQ(masters.cellMaster(placed).site, core);
  masters.updateCellMaster(placed, {.name = "PLACED"});
  EXPECT_TRUE(sites.destroySite(core));
  EXPECT_TRUE(sites.sites().empty());
}

TEST_F(LibraryOwnerGeometryTest, MasterAndTermEditsPreserveOwnedChildrenAndNameOrdinals)
{
  auto& masters = library.cellMasterStorage();
  auto& terms = library.masterTermStorage();
  auto& ports = library.masterPortStorage();
  const auto other = masters.createCellMaster({.name = "OTHER", .terms = {term}});
  EXPECT_TRUE(masters.cellMaster(other).terms.empty());
  EXPECT_THROW((void) masters.createCellMaster({}), std::invalid_argument);
  EXPECT_THROW(masters.updateCellMaster(master, {.name = "OTHER"}), std::invalid_argument);
  EXPECT_EQ(masters.findCellMaster("CELL"), master);
  masters.updateCellMaster(master, {.name = "RENAMED", .width = 60});
  EXPECT_EQ(masters.findCellMasterById(master.packed()), master);
  EXPECT_FALSE(masters.findCellMasterById(term.packed()));
  EXPECT_FALSE(masters.contains(LibraryCellMasterId{term.entity()}));
  EXPECT_FALSE(masters.findCellMaster("CELL"));
  EXPECT_EQ(masters.cellMasterCount(), 2u);
  EXPECT_EQ(masters.cellMaster(master).terms, (std::vector<LibraryMasterTermId>{term}));

  const auto port = ports.createMasterPort(term);
  const auto output = terms.createMasterTerm(master, {.name = "Y", .ports = {port}});
  EXPECT_EQ(terms.masterTerms(master), (std::vector<LibraryMasterTermId>{term, output}));
  EXPECT_TRUE(terms.masterTerm(output).ports.empty());
  EXPECT_EQ(terms.masterTermCount(), 2u);
  EXPECT_EQ(terms.findMasterTermById(term.packed()), term);
  EXPECT_FALSE(terms.findMasterTermById(master.packed()));
  EXPECT_FALSE(terms.contains(LibraryMasterTermId{master.entity()}));
  EXPECT_THROW((void) terms.createMasterTerm({}, {.name = "A"}), std::out_of_range);
  EXPECT_THROW((void) terms.createMasterTerm(LibraryCellMasterId{term.entity()}, {.name = "A"}), std::out_of_range);
  EXPECT_THROW((void) terms.createMasterTerm(master, {}), std::invalid_argument);
  EXPECT_THROW(terms.updateMasterTerm(term, {.name = "Y"}), std::invalid_argument);
  terms.updateMasterTerm(term, {.name = "A", .direction = LibraryMasterTermDirection::kInput, .master = other});
  EXPECT_EQ(terms.masterTerm(term).direction, LibraryMasterTermDirection::kInput);
  terms.updateMasterTerm(term, {.name = "DATA", .master = other});
  EXPECT_EQ(terms.owner(term), master);
  EXPECT_EQ(terms.masterTerm(term).ports, (std::vector<LibraryMasterPortId>{port}));
  EXPECT_FALSE(terms.findMasterTerm(master, "A"));
  EXPECT_EQ(terms.findMasterTerm(master, "DATA"), term);
  const auto& registry = std::as_const(library).libraryRegistry();
  EXPECT_NE(registry.symbols().find("DATA"), SymbolId::kInvalid);
  const auto before = findLibraryMasterTermName(registry.registry(), master, "Y");
  ASSERT_TRUE(before);
  EXPECT_EQ(before->ordinal, 1u);
  ASSERT_TRUE(terms.destroyMasterTerm(term));
  EXPECT_FALSE(terms.destroyMasterTerm(term));
  EXPECT_FALSE(terms.findMasterTermById(term.packed()));
  EXPECT_THROW((void) terms.masterTerm(term), std::out_of_range);
  const auto after = findLibraryMasterTermName(registry.registry(), master, "Y");
  ASSERT_TRUE(after);
  EXPECT_EQ(after->ordinal, 0u);
  EXPECT_EQ(terms.masterTerms(), (std::vector<LibraryMasterTermId>{output}));
  EXPECT_FALSE(ports.contains(port));
  ASSERT_TRUE(masters.destroyCellMaster(master));
  EXPECT_FALSE(masters.destroyCellMaster(master));
  EXPECT_FALSE(masters.findCellMasterById(master.packed()));
  EXPECT_THROW((void) masters.cellMaster(master), std::out_of_range);
  EXPECT_EQ(masters.cellMasters(), (std::vector<LibraryCellMasterId>{other}));
  EXPECT_FALSE(terms.contains(output));
}

TEST_F(LibraryOwnerGeometryTest, RecreatesMissingTermIndexOnRenameAndRejectsBrokenRestoredRelations)
{
  auto& registry = library.libraryRegistry().registry();
  auto& terms = library.masterTermStorage();
  const auto other = library.cellMasterStorage().createCellMaster({.name = "OTHER"});
  const auto foreign = terms.createMasterTerm(other, {.name = "A"});
  const auto removed = terms.createMasterTerm(master, {.name = "OLD"});
  ASSERT_TRUE(terms.destroyMasterTerm(removed));
  registry.remove<LibraryMasterTermNameIndex>(master.entity());
  EXPECT_FALSE(terms.findMasterTerm(master, "A"));
  terms.updateMasterTerm(term, {.name = "IN"});
  EXPECT_EQ(terms.findMasterTerm(master, "IN"), term);
  EXPECT_EQ(terms.findMasterTerm(other, "A"), foreign);
  auto& children = registry.get<LibraryCellMaster>(master.entity()).terms;
  children.clear();
  EXPECT_THROW(terms.updateMasterTerm(term, {.name = "NEW"}), std::logic_error);
  EXPECT_EQ(terms.masterTerm(term).name, "IN");
  children = {term};
  for (const auto bad : {LibraryMasterTermId{}, removed, LibraryMasterTermId{master.entity()}, foreign}) {
    SCOPED_TRACE(bad.packed());
    children.push_back(bad);
    EXPECT_THROW((void) terms.masterTerms(master), std::logic_error);
    EXPECT_THROW(terms.rebuildNameIndexes(), std::logic_error);
    EXPECT_EQ(terms.findMasterTerm(master, "IN"), term);
    EXPECT_EQ(terms.findMasterTerm(other, "A"), foreign);
    children.pop_back();
  }
  registry.remove<LibraryMasterTermNameIndex>(other.entity());
  terms.rebuildNameIndexes();
  EXPECT_EQ(terms.findMasterTerm(other, "A"), foreign);
  EXPECT_EQ(terms.findMasterTerm(master, "IN"), term);
}

TEST_F(LibraryOwnerGeometryTest, RebuildingTermIndexSkipsInactiveMasterUntilItsRestoredEntityIsLive)
{
  auto& registry = library.libraryRegistry().registry();
  auto& terms = library.masterTermStorage();
  ASSERT_EQ(terms.findMasterTerm(master, "A"), term);
  auto& entities = registry.storage<LibraryEntity>();
  const auto live = entities.free_list();
  {
    struct RestoreActiveCount
    {
      decltype(entities) pool;
      decltype(live) count;
      ~RestoreActiveCount() { pool.free_list(count); }
    } restore{entities, live};
    entities.free_list(entities.index(master.entity()));
    ASSERT_FALSE(registry.valid(master.entity()));
    ASSERT_TRUE((registry.all_of<LibraryCellMaster, LibraryMasterTermNameIndex>(master.entity())));
    ASSERT_NO_THROW(terms.rebuildNameIndexes());
  }

  ASSERT_TRUE(registry.valid(master.entity()));
  EXPECT_FALSE(terms.findMasterTerm(master, "A"));
  EXPECT_EQ(terms.masterTerms(master), (std::vector<LibraryMasterTermId>{term}));
  terms.rebuildNameIndexes();
  const auto entry = findLibraryMasterTermName(registry, master, "A");
  ASSERT_TRUE(entry);
  EXPECT_EQ(entry->term, term);
  EXPECT_EQ(entry->ordinal, 0u);
}

TEST_F(LibraryOwnerGeometryTest, TrustedAppendKeepsFirstNameAndReplacesStaleIndexEntries)
{
  auto& registry = library.libraryRegistry().registry();
  auto& terms = library.masterTermStorage();
  const auto duplicate = terms.createMasterTermTrusted(master, {.name = "A"});
  EXPECT_EQ(terms.findMasterTerm(master, "A"), term);
  ASSERT_TRUE(terms.destroyMasterTerm(duplicate));
  EXPECT_EQ(terms.findMasterTerm(master, "A"), term);
  auto& index = registry.get<LibraryMasterTermNameIndex>(master.entity());
  index.emplace("OUT", LibraryMasterTermNameIndexEntry{.term = duplicate, .ordinal = 12});
  const auto output = terms.createMasterTermTrusted(master, {.name = "OUT"});
  EXPECT_EQ(terms.findMasterTerm(master, "OUT"), output);
  index.emplace("IN", LibraryMasterTermNameIndexEntry{.term = term, .ordinal = 1});
  const auto input = terms.createMasterTermTrusted(master, {.name = "IN"});
  EXPECT_EQ(terms.findMasterTerm(master, "IN"), input);
  index.emplace("CLK", LibraryMasterTermNameIndexEntry{.term = term, .ordinal = 0});
  const auto clock = terms.createMasterTermTrusted(master, {.name = "CLK"});
  EXPECT_EQ(terms.findMasterTerm(master, "CLK"), clock);
  EXPECT_EQ(terms.masterTerms(master), (std::vector<LibraryMasterTermId>{term, output, input, clock}));
}

TEST_F(LibraryOwnerGeometryTest, TrustedAppendReplacesIndexWhenRestoredOrdinalAndIdAgreeButOwnerIsInvalid)
{
  auto& registry = library.libraryRegistry().registry();
  auto& terms = library.masterTermStorage();
  const auto other = library.cellMasterStorage().createCellMaster({.name = "OTHER"});
  const auto foreign = terms.createMasterTerm(other, {.name = "B"});
  const auto stale = terms.createMasterTerm(master, {.name = "OLD"});
  ASSERT_TRUE(terms.destroyMasterTerm(stale));
  auto& children = registry.get<LibraryCellMaster>(master.entity()).terms;
  auto& index = registry.get<LibraryMasterTermNameIndex>(master.entity());
  for (const auto bad : {LibraryMasterTermId{}, stale, LibraryMasterTermId{master.entity()}, foreign}) {
    SCOPED_TRACE(bad.packed());
    children.push_back(bad);
    index.emplace("B", LibraryMasterTermNameIndexEntry{.term = bad, .ordinal = 1});
    const auto appended = terms.createMasterTermTrusted(master, {.name = "B"});
    const auto found = findLibraryMasterTermName(registry, master, "B");
    ASSERT_TRUE(found);
    EXPECT_EQ(found->term, appended);
    EXPECT_EQ(found->ordinal, 2u);
    children.erase(children.begin() + 1);
    ASSERT_TRUE(terms.destroyMasterTerm(appended));
  }
  EXPECT_EQ(terms.findMasterTerm(other, "B"), foreign);
  EXPECT_EQ(terms.masterTerms(master), (std::vector<LibraryMasterTermId>{term}));
}

TEST_F(LibraryOwnerGeometryTest, RenameResolvesDuplicateAndMissingEntriesBeforeRebuild)
{
  auto& registry = library.libraryRegistry().registry();
  auto& terms = library.masterTermStorage();
  const auto duplicate = terms.createMasterTermTrusted(master, {.name = "A"});
  terms.updateMasterTerm(duplicate, {.name = "OUT"});
  EXPECT_EQ(terms.findMasterTerm(master, "A"), term);
  EXPECT_EQ(terms.findMasterTerm(master, "OUT"), duplicate);
  auto& index = registry.get<LibraryMasterTermNameIndex>(master.entity());
  index.erase("OUT");
  index.emplace("Y", LibraryMasterTermNameIndexEntry{});
  terms.updateMasterTerm(duplicate, {.name = "Y"});
  EXPECT_EQ(terms.findMasterTerm(master, "Y"), duplicate);
  EXPECT_EQ(terms.masterTerm(duplicate).name, "Y");

  const auto second = terms.createMasterTermTrusted(master, {.name = "A"});
  const auto third = terms.createMasterTerm(master, {.name = "B"});
  index.erase("Y");
  index.erase("B");
  ASSERT_TRUE(terms.destroyMasterTerm(duplicate));
  EXPECT_EQ(terms.findMasterTerm(master, "A"), term);
  registry.remove<LibraryMasterTermNameIndex>(master.entity());
  ASSERT_TRUE(terms.destroyMasterTerm(second));
  terms.rebuildNameIndexes();
  EXPECT_EQ(terms.masterTerms(master), (std::vector<LibraryMasterTermId>{term, third}));
  const auto remaining = findLibraryMasterTermName(registry, master, "B");
  ASSERT_TRUE(remaining);
  EXPECT_EQ(remaining->term, third);
  EXPECT_EQ(remaining->ordinal, 1u);
}

TEST_F(LibraryOwnerGeometryTest, PortLookupRejectsWrongTypesAndRestoredLinksToForeignChildren)
{
  auto& registry = library.libraryRegistry().registry();
  auto& ports = library.masterPortStorage();
  const auto empty = ports.createMasterPort(term);
  const auto placed = ports.createMasterPort(term, {.vias = {{.via = via, .origin = {-8, 11}}}});
  EXPECT_FALSE(ports.boundingBox(empty));
  EXPECT_EQ(ports.boundingBox(placed), (Rect{-11, 8, -5, 14}));
  EXPECT_EQ(ports.masterPortCount(), 2u);
  EXPECT_EQ(ports.masterPorts(term), (std::vector<LibraryMasterPortId>{empty, placed}));
  EXPECT_EQ(ports.findMasterPortById(placed.packed()), placed);
  EXPECT_FALSE(ports.findMasterPortById(term.packed()));
  EXPECT_FALSE(ports.contains(LibraryMasterPortId{term.entity()}));
  EXPECT_THROW((void) ports.createMasterPort({}), std::out_of_range);
  EXPECT_THROW((void) ports.createMasterPort(LibraryMasterTermId{master.entity()}), std::out_of_range);
  ASSERT_TRUE(ports.destroyMasterPort(empty));
  EXPECT_FALSE(ports.destroyMasterPort(empty));
  EXPECT_FALSE(ports.findMasterPortById(empty.packed()));
  EXPECT_THROW((void) ports.masterPort(empty), std::out_of_range);
  EXPECT_EQ(ports.masterPorts(), (std::vector<LibraryMasterPortId>{placed}));
  const auto other = library.masterTermStorage().createMasterTerm(master, {.name = "Y"});
  auto& children = registry.get<LibraryMasterTerm>(other.entity()).ports;
  for (const auto bad : {LibraryMasterPortId{}, empty, LibraryMasterPortId{term.entity()}, placed}) {
    SCOPED_TRACE(bad.packed());
    children = {bad};
    EXPECT_THROW((void) ports.masterPorts(other), std::logic_error);
    EXPECT_THROW(library.validateRestoredGeometry(), std::runtime_error);
  }
  children.clear();
  EXPECT_EQ(ports.masterPorts(term), (std::vector<LibraryMasterPortId>{placed}));
  EXPECT_NO_THROW(library.validateRestoredGeometry());
}

TEST_F(LibraryOwnerGeometryTest, RestoredPortRequiresExactlyOneBackReferenceAndValidGeometry)
{
  auto& registry = library.libraryRegistry().registry();
  const auto stale = library.masterTermStorage().createMasterTerm(master, {.name = "REMOVED"});
  ASSERT_TRUE(library.masterTermStorage().destroyMasterTerm(stale));
  const auto port = library.masterPortStorage().createMasterPort(term, {.vias = {{.via = via}}});
  auto& value = registry.get<LibraryMasterPort>(port.entity());
  for (const auto bad : {LibraryMasterTermId{}, stale, LibraryMasterTermId{master.entity()}}) {
    SCOPED_TRACE(bad.packed());
    value.term = bad;
    EXPECT_THROW(library.validateRestoredGeometry(), std::runtime_error);
  }
  value.term = term;
  auto& references = registry.get<LibraryMasterTerm>(term.entity()).ports;
  references.clear();
  EXPECT_THROW(library.validateRestoredGeometry(), std::runtime_error);
  references = {port, port};
  EXPECT_THROW(library.validateRestoredGeometry(), std::runtime_error);
  references = {port};
  value.vias.front().via = {};
  EXPECT_THROW(library.validateRestoredGeometry(), std::runtime_error);
  value.vias.front().via = via;
  EXPECT_NO_THROW(library.validateRestoredGeometry());
}

TEST_F(LibraryOwnerGeometryTest, CascadingDeletionIgnoresStaleWrongTypeAndForeignLinks)
{
  auto& registry = library.libraryRegistry().registry();
  auto& masters = library.cellMasterStorage();
  auto& terms = library.masterTermStorage();
  auto& ports = library.masterPortStorage();
  const auto other = masters.createCellMaster({.name = "OTHER"});
  const auto foreign = terms.createMasterTerm(other, {.name = "Y"});
  const auto keep = ports.createMasterPort(foreign);
  const auto removed = ports.createMasterPort(term);
  const auto sibling = terms.createMasterTerm(master, {.name = "B"});
  const auto sibling_port = ports.createMasterPort(sibling);
  for (const auto owner : {term, sibling}) {
    auto& children = registry.get<LibraryMasterTerm>(owner.entity()).ports;
    children.insert(children.end(), {LibraryMasterPortId{}, LibraryMasterPortId{master.entity()}, keep});
  }
  ASSERT_TRUE(terms.destroyMasterTerm(sibling));
  EXPECT_FALSE(ports.contains(sibling_port));
  EXPECT_TRUE(ports.contains(keep));
  auto& children = registry.get<LibraryCellMaster>(master.entity()).terms;
  children.insert(children.end(), {sibling, LibraryMasterTermId{other.entity()}, foreign});
  ASSERT_TRUE(masters.destroyCellMaster(master));
  EXPECT_FALSE(terms.contains(term));
  EXPECT_FALSE(ports.contains(removed));
  EXPECT_EQ(terms.masterTerms(other), (std::vector<LibraryMasterTermId>{foreign}));
  EXPECT_EQ(ports.masterPorts(foreign), (std::vector<LibraryMasterPortId>{keep}));
  EXPECT_NO_THROW(library.validateRestoredGeometry());
}

TEST_F(LibraryOwnerGeometryTest, OrphanDeletionDoesNotRequireLiveOrCorrectlyTypedParents)
{
  auto& registry = library.libraryRegistry().registry();
  auto& ports = library.masterPortStorage();
  auto& terms = library.masterTermStorage();
  for (const auto owner : {LibraryMasterTermId{}, LibraryMasterTermId{master.entity()}}) {
    const auto orphan = registry.create();
    registry.emplace<LibraryMasterPort>(orphan, LibraryMasterPort{.term = owner});
    EXPECT_TRUE(ports.destroyMasterPort(LibraryMasterPortId{orphan}));
    EXPECT_FALSE(registry.valid(orphan));
  }
  for (const auto owner : {LibraryCellMasterId{}, LibraryCellMasterId{term.entity()}}) {
    const auto orphan = registry.create();
    registry.emplace<LibraryMasterTerm>(orphan, LibraryMasterTerm{.name = "ORPHAN", .master = owner});
    EXPECT_TRUE(terms.destroyMasterTerm(LibraryMasterTermId{orphan}));
    EXPECT_FALSE(registry.valid(orphan));
  }
  EXPECT_EQ(terms.masterTerms(master), (std::vector<LibraryMasterTermId>{term}));
  EXPECT_NO_THROW(library.validateRestoredGeometry());
}

TEST_F(LibraryOwnerGeometryTest, RejectsMissingDegenerateAndWrongDomainLayerOrViaGeometry)
{
  auto& registry = tech.techRegistry().registry();
  const auto removed = registry.create();
  registry.destroy(removed);
  auto& ports = library.masterPortStorage();
  for (const auto bad : {TechLayerId{}, TechLayerId{removed}, TechLayerId{via.entity()}}) {
    SCOPED_TRACE(bad.packed());
    EXPECT_THROW((void) ports.createMasterPort(term, {.layer_clauses = {{.layer = bad, .geometry = {.rects = {{0, 0, 1, 1}}}}}}),
                 std::invalid_argument);
  }
  EXPECT_THROW((void) ports.createMasterPort(term, {.layer_clauses = {{.layer = layer}}}), std::invalid_argument);
  EXPECT_THROW((void) ports.createMasterPort(term, {.layer_clauses = {{.layer = layer, .geometry = {.rects = {{1, 2, 1, 5}}}}}}),
               std::invalid_argument);
  for (const auto bad : {TechViaMasterId{}, TechViaMasterId{removed}, TechViaMasterId{layer.entity()}}) {
    SCOPED_TRACE(bad.packed());
    EXPECT_THROW((void) ports.createMasterPort(term, {.vias = {{.via = via}, {.via = bad}}}), std::invalid_argument);
  }
  registry.get<TechViaGeometry>(via.entity()).bounding_box = {};
  EXPECT_THROW((void) ports.createMasterPort(term, {.vias = {{.via = via}}}), std::invalid_argument);
  EXPECT_TRUE(ports.masterPorts(term).empty());
  EXPECT_EQ(ports.masterPortCount(), 0u);
}

TEST_F(LibraryOwnerGeometryTest, ObsFlagsRequireExactlyTheirPositivePayloads)
{
  auto& masters = library.cellMasterStorage();
  EXPECT_FALSE(masters.hasObs(master));
  EXPECT_THROW((void) masters.obs(master), std::out_of_range);
  EXPECT_THROW(masters.setObs(master, {}), std::invalid_argument);
  masters.appendObs(master, {.vias = {{.via = via}}});
  ASSERT_TRUE(masters.hasObs(master));
  const LibraryObsLayerClause invalid[] = {
      {.flags = 1u << 31},
      {.flags = LibraryObsLayerFlag::kHasSpacing | LibraryObsLayerFlag::kHasDesignRuleWidth, .spacing = 1, .design_rule_width = 1},
      {.flags = LibraryObsLayerFlag::kHasSpacing},
      {.spacing = 2},
      {.flags = LibraryObsLayerFlag::kHasDesignRuleWidth, .design_rule_width = -1},
      {.design_rule_width = 3},
      {.flags = LibraryObsLayerFlag::kHasPathWidth},
      {.path_width = 4}};
  for (auto clause : invalid) {
    SCOPED_TRACE(testing::Message() << clause.flags << "/" << clause.spacing << "/" << clause.design_rule_width << "/" << clause.path_width);
    clause.layer = layer;
    clause.geometry.rects.push_back({0, 0, 2, 3});
    EXPECT_THROW(masters.appendObs(master, {.layer_clauses = {clause}}), std::invalid_argument);
  }
  EXPECT_TRUE(masters.obs(master).layer_clauses.empty());
  ASSERT_EQ(masters.obs(master).vias.size(), 1u);
  EXPECT_EQ(masters.obs(master).vias.front().via, via);
  EXPECT_NO_THROW(library.validateRestoredGeometry());
  auto& registry = library.libraryRegistry().registry();
  registry.get<LibraryMasterObs>(master.entity()).vias.clear();
  EXPECT_THROW(library.validateRestoredGeometry(), std::runtime_error);
  masters.clearObs(master);
  EXPECT_FALSE(masters.hasObs(master));
  registry.emplace<LibraryMasterObs>(term.entity(), LibraryMasterObs{.vias = {{.via = via}}});
  EXPECT_THROW(library.validateRestoredGeometry(), std::runtime_error);
}

void failLibraryWrite()
{
  throw std::runtime_error("injected library write failure");
}

TEST_F(LibraryOwnerGeometryTest, FailedConstructionRollsBackEntitiesRelationsAndProvisionalIndex)
{
  auto& registry = library.libraryRegistry().registry();
  auto& sites = library.siteStorage();
  auto& masters = library.cellMasterStorage();
  auto& terms = library.masterTermStorage();
  auto& ports = library.masterPortStorage();
  const auto other = masters.createCellMaster({.name = "OTHER"});
  const auto live = registry.storage<LibraryEntity>().free_list();
  {
    entt::scoped_connection site_failure{registry.on_construct<LibrarySite>().connect<&failLibraryWrite>()};
    entt::scoped_connection master_failure{registry.on_construct<LibraryCellMaster>().connect<&failLibraryWrite>()};
    entt::scoped_connection term_failure{registry.on_construct<LibraryMasterTerm>().connect<&failLibraryWrite>()};
    entt::scoped_connection port_failure{registry.on_construct<LibraryMasterPort>().connect<&failLibraryWrite>()};
    EXPECT_THROW((void) sites.createSite({.name = "CORE"}), std::runtime_error);
    EXPECT_THROW((void) masters.createCellMaster({.name = "BUF"}), std::runtime_error);
    EXPECT_THROW((void) terms.createMasterTerm(master, {.name = "Y"}), std::runtime_error);
    EXPECT_THROW((void) terms.createMasterTermTrusted(master, {.name = "A"}), std::runtime_error);
    EXPECT_THROW((void) terms.createMasterTerm(other, {.name = "Y"}), std::runtime_error);
    EXPECT_THROW((void) ports.createMasterPort(term), std::runtime_error);
  }
  EXPECT_EQ(registry.storage<LibraryEntity>().free_list(), live);
  EXPECT_FALSE(sites.findSite("CORE"));
  EXPECT_FALSE(masters.findCellMaster("BUF"));
  EXPECT_EQ(terms.masterTerms(master), (std::vector<LibraryMasterTermId>{term}));
  EXPECT_EQ(terms.findMasterTerm(master, "A"), term);
  EXPECT_FALSE(terms.findMasterTerm(master, "Y"));
  EXPECT_FALSE(registry.all_of<LibraryMasterTermNameIndex>(other.entity()));
  EXPECT_TRUE(ports.masterPorts(term).empty());
  EXPECT_TRUE(terms.createMasterTerm(other, {.name = "Y"}));
  EXPECT_TRUE(ports.createMasterPort(term));
  EXPECT_NO_THROW(library.validateRestoredGeometry());
}

TEST_F(LibraryOwnerGeometryTest, FailedTermIndexPublicationPreservesExistingIndexesAndSupportsRetry)
{
  auto& registry = library.libraryRegistry().registry();
  auto& terms = library.masterTermStorage();
  const auto missing = library.cellMasterStorage().createCellMaster({.name = "MISSING"});
  const auto other = library.cellMasterStorage().createCellMaster({.name = "OTHER"});
  const auto output = terms.createMasterTerm(other, {.name = "Y"});
  registry.remove<LibraryMasterTermNameIndex>(master.entity());
  {
    entt::scoped_connection failure{registry.on_construct<LibraryMasterTermNameIndex>().connect<&failLibraryWrite>()};
    EXPECT_THROW((void) terms.createMasterTerm(master, {.name = "B"}), std::runtime_error);
    EXPECT_FALSE(registry.all_of<LibraryMasterTermNameIndex>(master.entity()));
    EXPECT_THROW(terms.updateMasterTerm(term, {.name = "B"}), std::runtime_error);
    EXPECT_FALSE(registry.all_of<LibraryMasterTermNameIndex>(master.entity()));
    EXPECT_THROW(terms.rebuildNameIndexes(), std::runtime_error);
  }
  EXPECT_EQ(terms.masterTerm(term).name, "A");
  EXPECT_FALSE(registry.all_of<LibraryMasterTermNameIndex>(master.entity()));
  EXPECT_FALSE(registry.all_of<LibraryMasterTermNameIndex>(missing.entity()));
  EXPECT_EQ(terms.findMasterTerm(other, "Y"), output);
  terms.rebuildNameIndexes();
  EXPECT_TRUE(registry.all_of<LibraryMasterTermNameIndex>(missing.entity()));
  EXPECT_EQ(terms.findMasterTerm(master, "A"), term);
  EXPECT_FALSE(terms.findMasterTerm(master, "B"));
  EXPECT_EQ(terms.findMasterTerm(other, "Y"), output);
}

void captureLibraryEntityAndFail(std::optional<LibraryEntity>& pending, LibraryRegistry::registry_type&, LibraryEntity entity)
{
  pending = entity;
  failLibraryWrite();
}

TEST_F(LibraryOwnerGeometryTest, FailedEntityCreationPreservesIndexedMasterTermsAndLiveCountBeforeRetry)
{
  auto& registry = library.libraryRegistry().registry();
  auto& terms = library.masterTermStorage();
  const auto port = library.masterPortStorage().createMasterPort(term);
  const auto live = registry.storage<LibraryEntity>().free_list();
  ASSERT_TRUE(registry.all_of<LibraryMasterTermNameIndex>(master.entity()));
  std::optional<LibraryEntity> pending;
  {
    entt::scoped_connection failure{registry.on_construct<LibraryEntity>().connect<&captureLibraryEntityAndFail>(pending)};
    EXPECT_THROW((void) terms.createMasterTerm(master, {.name = "Y"}), std::runtime_error);
  }

  ASSERT_TRUE(pending);
  EXPECT_EQ(registry.storage<LibraryEntity>().free_list(), live);
  EXPECT_EQ(terms.masterTermCount(), 1u);
  EXPECT_EQ(terms.masterTerms(master), (std::vector<LibraryMasterTermId>{term}));
  EXPECT_EQ(terms.owner(term), master);
  EXPECT_EQ(terms.masterTerm(term).ports, (std::vector<LibraryMasterPortId>{port}));
  const auto original = findLibraryMasterTermName(registry, master, "A");
  ASSERT_TRUE(original);
  EXPECT_EQ(original->term, term);
  EXPECT_EQ(original->ordinal, 0u);
  EXPECT_FALSE(findLibraryMasterTermName(registry, master, "Y"));

  if (registry.valid(*pending)) {
    ASSERT_TRUE(registry.orphan(*pending));
    registry.destroy(*pending);
  }
  const auto retry = terms.createMasterTerm(master, {.name = "Y"});
  EXPECT_EQ(registry.storage<LibraryEntity>().free_list(), live + 1);
  EXPECT_EQ(terms.masterTermCount(), 2u);
  EXPECT_EQ(terms.masterTerms(master), (std::vector<LibraryMasterTermId>{term, retry}));
  EXPECT_EQ(terms.findMasterTerm(master, "A"), term);
  EXPECT_EQ(terms.findMasterTerm(master, "Y"), retry);
  EXPECT_EQ(terms.owner(retry), master);
  EXPECT_NO_THROW(library.validateRestoredGeometry());
}

void publishPendingTermAndFail(SymbolTable& symbols, LibraryRegistry::registry_type& registry, LibraryEntity entity)
{
  const auto& pending = registry.get<LibraryMasterTerm>(entity);
  auto& index = registry.get<LibraryMasterTermNameIndex>(pending.master.entity());
  const auto ordinal = registry.get<LibraryCellMaster>(pending.master.entity()).terms.size();
  const auto name = symbols.view(symbols.find(pending.name));
  EXPECT_EQ(name, pending.name);
  EXPECT_TRUE(index.emplace(name, LibraryMasterTermNameIndexEntry{.term = LibraryMasterTermId{entity}, .ordinal = ordinal}).second);
  failLibraryWrite();
}

TEST_F(LibraryOwnerGeometryTest, FailedTermAppendRemovesOnlyItsOwnProvisionalName)
{
  auto& registry = library.libraryRegistry().registry();
  auto& terms = library.masterTermStorage();
  const auto other = library.cellMasterStorage().createCellMaster({.name = "OTHER"});
  const auto foreign = terms.createMasterTerm(other, {.name = "Y"});
  const auto sibling = terms.createMasterTerm(master, {.name = "B"});
  const auto live = registry.storage<LibraryEntity>().free_list();
  const auto check_rollback = [&] {
    EXPECT_EQ(registry.storage<LibraryEntity>().free_list(), live);
    EXPECT_EQ(terms.masterTermCount(), 3u);
    EXPECT_EQ(terms.masterTerms(master), (std::vector<LibraryMasterTermId>{term, sibling}));
    EXPECT_EQ(terms.findMasterTerm(master, "A"), term);
    EXPECT_EQ(terms.findMasterTerm(master, "B"), sibling);
    EXPECT_FALSE(findLibraryMasterTermName(registry, master, "Y"));
    EXPECT_EQ(terms.findMasterTerm(other, "Y"), foreign);
  };
  {
    entt::scoped_connection failure{registry.on_construct<LibraryMasterTerm>().connect<&failLibraryWrite>()};
    EXPECT_THROW((void) terms.createMasterTerm(master, {.name = "Y"}), std::runtime_error);
    check_rollback();
  }
  {
    auto& symbols = library.libraryRegistry().symbols();
    entt::scoped_connection failure{registry.on_construct<LibraryMasterTerm>().connect<&publishPendingTermAndFail>(symbols)};
    EXPECT_THROW((void) terms.createMasterTerm(master, {.name = "Y"}), std::runtime_error);
    check_rollback();
  }
  const auto retry = terms.createMasterTerm(master, {.name = "Y"});
  const auto entry = findLibraryMasterTermName(registry, master, "Y");
  ASSERT_TRUE(entry);
  EXPECT_EQ(entry->term, retry);
  EXPECT_EQ(entry->ordinal, 2u);
  EXPECT_EQ(terms.findMasterTerm(other, "Y"), foreign);
}

void claimPendingTermAndFail(LibraryMasterTermStorage& terms, LibraryRegistry::registry_type& registry, LibraryEntity entity)
{
  const auto& pending = registry.get<LibraryMasterTerm>(entity);
  const auto sibling = terms.findMasterTerm(pending.master, "B");
  terms.updateMasterTerm(sibling, {.name = pending.name});
  failLibraryWrite();
}

TEST_F(LibraryOwnerGeometryTest, FailedTermAppendPreservesNameClaimedBySiblingDuringConstruction)
{
  auto& registry = library.libraryRegistry().registry();
  auto& terms = library.masterTermStorage();
  const auto sibling = terms.createMasterTerm(master, {.name = "B"});
  const auto live = registry.storage<LibraryEntity>().free_list();
  {
    entt::scoped_connection failure{registry.on_construct<LibraryMasterTerm>().connect<&claimPendingTermAndFail>(terms)};
    EXPECT_THROW((void) terms.createMasterTerm(master, {.name = "Y"}), std::runtime_error);
  }
  EXPECT_EQ(registry.storage<LibraryEntity>().free_list(), live);
  EXPECT_EQ(terms.masterTerms(master), (std::vector<LibraryMasterTermId>{term, sibling}));
  EXPECT_EQ(terms.findMasterTerm(master, "A"), term);
  EXPECT_FALSE(terms.findMasterTerm(master, "B"));
  EXPECT_EQ(terms.masterTerm(sibling).name, "Y");
  const auto claimed = findLibraryMasterTermName(registry, master, "Y");
  ASSERT_TRUE(claimed);
  EXPECT_EQ(claimed->term, sibling);
  EXPECT_EQ(claimed->ordinal, 1u);
  EXPECT_THROW((void) terms.createMasterTerm(master, {.name = "Y"}), std::invalid_argument);
  terms.updateMasterTerm(sibling, {.name = "B"});
  const auto retry = terms.createMasterTerm(master, {.name = "Y"});
  EXPECT_EQ(terms.findMasterTerm(master, "Y"), retry);
  EXPECT_EQ(terms.findMasterTerm(master, "B"), sibling);
}

void withdrawOwnerIndexAndFail(LibraryRegistry::registry_type& registry, LibraryEntity entity)
{
  const auto owner = registry.get<LibraryMasterTerm>(entity).master;
  EXPECT_EQ(registry.remove<LibraryMasterTermNameIndex>(owner.entity()), 1u);
  failLibraryWrite();
}

TEST_F(LibraryOwnerGeometryTest, FirstTermFailureToleratesAlreadyWithdrawnOwnerIndex)
{
  auto& registry = library.libraryRegistry().registry();
  auto& terms = library.masterTermStorage();
  const auto empty = library.cellMasterStorage().createCellMaster({.name = "EMPTY"});
  ASSERT_FALSE(registry.all_of<LibraryMasterTermNameIndex>(empty.entity()));
  const auto live = registry.storage<LibraryEntity>().free_list();
  {
    entt::scoped_connection failure{registry.on_construct<LibraryMasterTerm>().connect<&withdrawOwnerIndexAndFail>()};
    EXPECT_THROW((void) terms.createMasterTerm(empty, {.name = "A"}), std::runtime_error);
  }
  EXPECT_EQ(registry.storage<LibraryEntity>().free_list(), live);
  EXPECT_TRUE(terms.masterTerms(empty).empty());
  EXPECT_FALSE(registry.all_of<LibraryMasterTermNameIndex>(empty.entity()));
  EXPECT_EQ(terms.findMasterTerm(master, "A"), term);
  const auto retry = terms.createMasterTerm(empty, {.name = "A"});
  EXPECT_EQ(terms.findMasterTerm(empty, "A"), retry);
  EXPECT_NO_THROW(library.validateRestoredGeometry());
}

TEST_F(LibraryOwnerGeometryTest, FailedRebuildRollsBackPublishedIndexesAndLeavesUnvisitedOwnersUntouched)
{
  auto& registry = library.libraryRegistry().registry();
  auto& terms = library.masterTermStorage();
  for (const auto* name : {"BUF", "INV", "MUX"}) {
    const auto owner = library.cellMasterStorage().createCellMaster({.name = name});
    ASSERT_TRUE(terms.createMasterTerm(owner, {.name = "A"}));
  }
  std::vector<LibraryCellMasterId> owners;
  for (const auto entity : registry.view<const LibraryCellMaster>()) {
    owners.emplace_back(entity);
  }
  ASSERT_EQ(owners.size(), 4u);
  for (const auto owner : {owners.front(), owners.back()}) {
    registry.get<LibraryMasterTermNameIndex>(owner.entity()).erase("A");
  }
  for (const auto owner : {owners[1], owners[2]}) {
    registry.remove<LibraryMasterTermNameIndex>(owner.entity());
  }
  {
    entt::scoped_connection failure{registry.on_construct<LibraryMasterTermNameIndex>().connect<&failLibraryWrite>()};
    EXPECT_THROW(terms.rebuildNameIndexes(), std::runtime_error);
  }
  for (const auto owner : owners) {
    EXPECT_EQ(registry.all_of<LibraryMasterTermNameIndex>(owner.entity()), owner == owners.front() || owner == owners.back());
    EXPECT_FALSE(terms.findMasterTerm(owner, "A"));
  }
  terms.rebuildNameIndexes();
  for (const auto owner : owners) {
    const auto pins = terms.masterTerms(owner);
    ASSERT_EQ(pins.size(), 1u);
    EXPECT_EQ(terms.findMasterTerm(owner, "A"), pins.front());
    EXPECT_EQ(terms.masterTerm(pins.front()).master, owner);
  }
}

TEST_F(LibraryOwnerGeometryTest, FailedTermUpdatesRestoreValuesAndOriginalIndexPresenceBeforeRetry)
{
  auto& registry = library.libraryRegistry().registry();
  auto& masters = library.cellMasterStorage();
  auto& terms = library.masterTermStorage();
  for (const bool indexed : {true, false}) {
    SCOPED_TRACE(indexed);
    for (const auto* name : {"A", "RENAMED_OUTPUT_PIN"}) {
      SCOPED_TRACE(name);
      const auto owner = masters.createCellMaster({.name = "TARGET"});
      const auto pin = terms.createMasterTerm(owner, {.name = "A"});
      const auto port = library.masterPortStorage().createMasterPort(pin);
      if (!indexed) {
        registry.remove<LibraryMasterTermNameIndex>(owner.entity());
      }
      {
        entt::scoped_connection failure{registry.on_update<LibraryMasterTerm>().connect<&failLibraryWrite>()};
        EXPECT_THROW(terms.updateMasterTerm(pin, {.name = name, .direction = LibraryMasterTermDirection::kOutput,
                                                  .use = LibraryMasterTermUse::kClock}), std::runtime_error);
      }
      const auto& stored = terms.masterTerm(pin);
      EXPECT_EQ(stored.name, "A");
      EXPECT_EQ(stored.direction, LibraryMasterTermDirection::kNone);
      EXPECT_EQ(stored.use, LibraryMasterTermUse::kNone);
      EXPECT_EQ(stored.master, owner);
      EXPECT_EQ(stored.ports, (std::vector<LibraryMasterPortId>{port}));
      EXPECT_EQ(registry.all_of<LibraryMasterTermNameIndex>(owner.entity()), indexed);
      EXPECT_EQ(terms.findMasterTerm(owner, "A"), indexed ? pin : LibraryMasterTermId{});
      EXPECT_FALSE(terms.findMasterTerm(owner, "RENAMED_OUTPUT_PIN"));
      terms.updateMasterTerm(pin, {.name = "RENAMED_OUTPUT_PIN", .direction = LibraryMasterTermDirection::kOutput});
      EXPECT_EQ(terms.findMasterTerm(owner, "RENAMED_OUTPUT_PIN"), pin);
      EXPECT_FALSE(terms.findMasterTerm(owner, "A"));
      EXPECT_EQ(terms.masterTerm(pin).direction, LibraryMasterTermDirection::kOutput);
      EXPECT_EQ(terms.masterTerm(pin).ports, (std::vector<LibraryMasterPortId>{port}));
      ASSERT_TRUE(masters.destroyCellMaster(owner));
    }
  }
}

TEST_F(LibraryOwnerGeometryTest, RejectsSelfIntersectingPolygonWithoutReplacingPort)
{
  auto& ports = library.masterPortStorage();
  const auto port = ports.createMasterPort(
      term, {.port_class = LibraryMasterPortClass::kCore,
             .layer_clauses = {{.layer = layer, .geometry = {.rects = {{1, 2, 5, 6}}}}},
             .vias = {{.via = via, .origin = {2, 3}}}});
  EXPECT_THROW(ports.updateMasterPort(
                   port, {.layer_clauses = {{.layer = layer,
                                            .geometry = {.polygons = {{.points = {{0, 0}, {10, 10}, {0, 10}, {10, 0}}}}}}}}),
               std::invalid_argument);
  EXPECT_EQ(ports.boundingBox(port), (std::optional<Rect>{Rect{-1, 0, 5, 6}}));
  EXPECT_EQ(ports.masterPort(port).port_class, LibraryMasterPortClass::kCore);
  ASSERT_EQ(ports.masterPort(port).layer_clauses.size(), 1u);
  EXPECT_EQ(ports.masterPort(port).layer_clauses.front().geometry.rects, (std::vector<Rect>{{1, 2, 5, 6}}));
  ASSERT_EQ(ports.masterPort(port).vias.size(), 1u);
  EXPECT_EQ(ports.masterPort(port).vias.front().via, via);
  EXPECT_EQ(ports.masterPort(port).vias.front().origin, (Point{2, 3}));
  EXPECT_EQ(ports.owner(port), term);
  EXPECT_EQ(library.masterTermStorage().masterTerm(term).ports, (std::vector<LibraryMasterPortId>{port}));
}

TEST_F(LibraryOwnerGeometryTest, InvalidPortCreationDoesNotPublishOwnerOrParentLinks)
{
  auto& ports = library.masterPortStorage();
  EXPECT_THROW(static_cast<void>(ports.createMasterPort(
                   term, {.layer_clauses = {{.layer = layer, .geometry = {.polygons = {{.points = {{0, 0}, {10, 10}, {0, 10}, {10, 0}}}}}}}})),
               std::invalid_argument);
  EXPECT_TRUE(ports.masterPorts().empty());
  EXPECT_TRUE(library.masterTermStorage().masterTerm(term).ports.empty());
}

TEST_F(LibraryOwnerGeometryTest, PortReplacementPreservesIdentityAndSourcePointOrder)
{
  auto& ports = library.masterPortStorage();
  const auto port = ports.createMasterPort(term, {.layer_clauses = {{.layer = layer, .geometry = {.rects = {{1, 2, 5, 6}}}}}});
  const auto other = library.masterTermStorage().createMasterTerm(master, LibraryMasterTerm{.name = "OTHER"});
  ports.updateMasterPort(port, {.port_class = LibraryMasterPortClass::kBump,
                                .layer_clauses = {{.layer = layer,
                                                   .geometry = {.rects = {{20, 30, 25, 40}},
                                                   .polygons = {{.points = {{8, 1}, {8, 5}, {12, 5}, {12, 1}}}}}},
                                                  {.layer = layer, .geometry = {.rects = {{30, 50, 40, 60}}}}},
                                .vias = {{.via = via, .origin = {50, 60}}}, .term = other});
  EXPECT_TRUE(ports.masterPorts(other).empty());
  const auto& stored = ports.masterPort(port);
  EXPECT_EQ(stored.port_class, LibraryMasterPortClass::kBump);
  EXPECT_EQ(stored.term, term);
  ASSERT_EQ(stored.layer_clauses.size(), 2u);
  EXPECT_EQ(stored.layer_clauses[0].geometry.rects, (std::vector<Rect>{{20, 30, 25, 40}}));
  ASSERT_EQ(stored.layer_clauses[0].geometry.polygons.size(), 1u);
  EXPECT_EQ(stored.layer_clauses[0].geometry.polygons.front().points, (std::vector<Point>{{8, 1}, {8, 5}, {12, 5}, {12, 1}}));
  EXPECT_EQ(stored.layer_clauses[1].geometry.rects, (std::vector<Rect>{{30, 50, 40, 60}}));
  ASSERT_EQ(stored.vias.size(), 1u);
  EXPECT_EQ(stored.vias.front().via, via);
  EXPECT_EQ(stored.vias.front().origin, (Point{50, 60}));
  EXPECT_EQ(ports.boundingBox(port), (std::optional<Rect>{Rect{8, 1, 53, 63}}));
  EXPECT_EQ(library.masterTermStorage().masterTerm(term).ports, (std::vector<LibraryMasterPortId>{port}));
}

TEST_F(LibraryOwnerGeometryTest, ObsAppendPreservesRepeatedLayerRulesSourceOrderAndVias)
{
  auto& masters = library.cellMasterStorage();
  masters.setObs(master, {.layer_clauses = {{.layer = layer,
                                           .flags = LibraryObsLayerFlag::kExceptPgNet | LibraryObsLayerFlag::kHasSpacing,
                                           .spacing = 7,
                                           .geometry = {.rects = {{1, 2, 5, 6}}}}},
                          .vias = {{.via = via, .origin = {10, 20}}}});
  masters.appendObs(master, {.layer_clauses = {{.layer = layer,
                                              .flags = LibraryObsLayerFlag::kHasDesignRuleWidth | LibraryObsLayerFlag::kHasPathWidth,
                                              .design_rule_width = 9,
                                              .path_width = 11,
                                              .geometry = {.polygons = {{.points = {{2, 1}, {4, 1}, {4, 3}, {2, 3}}}}}}},
                             .vias = {{.via = via, .origin = {30, 40}}}});
  const auto& obs = masters.obs(master);
  ASSERT_EQ(obs.layer_clauses.size(), 2u);
  EXPECT_EQ(obs.layer_clauses[0].layer, layer);
  EXPECT_EQ(obs.layer_clauses[0].flags, LibraryObsLayerFlag::kExceptPgNet | LibraryObsLayerFlag::kHasSpacing);
  EXPECT_EQ(obs.layer_clauses[0].spacing, 7);
  EXPECT_EQ(obs.layer_clauses[0].geometry.rects, (std::vector<Rect>{{1, 2, 5, 6}}));
  EXPECT_EQ(obs.layer_clauses[1].layer, layer);
  EXPECT_EQ(obs.layer_clauses[1].flags, LibraryObsLayerFlag::kHasDesignRuleWidth | LibraryObsLayerFlag::kHasPathWidth);
  EXPECT_EQ(obs.layer_clauses[1].design_rule_width, 9);
  EXPECT_EQ(obs.layer_clauses[1].path_width, 11);
  ASSERT_EQ(obs.layer_clauses[1].geometry.polygons.size(), 1u);
  EXPECT_EQ(obs.layer_clauses[1].geometry.polygons.front().points, (std::vector<Point>{{2, 1}, {4, 1}, {4, 3}, {2, 3}}));
  ASSERT_EQ(obs.vias.size(), 2u);
  EXPECT_EQ(obs.vias[0].via, via);
  EXPECT_EQ(obs.vias[0].origin, (Point{10, 20}));
  EXPECT_EQ(obs.vias[1].via, via);
  EXPECT_EQ(obs.vias[1].origin, (Point{30, 40}));
}

TEST_F(LibraryOwnerGeometryTest, InvalidObsReplacementOrAppendPreservesExistingValues)
{
  auto& masters = library.cellMasterStorage();
  masters.setObs(master, {.layer_clauses = {{.layer = layer,
                                           .flags = LibraryObsLayerFlag::kHasSpacing,
                                           .spacing = 7,
                                           .geometry = {.rects = {{1, 2, 5, 6}}}}},
                          .vias = {{.via = via, .origin = {10, 20}}}});
  const LibraryMasterObs invalid{
      .layer_clauses = {{.layer = layer, .geometry = {.polygons = {{.points = {{0, 0}, {10, 10}, {0, 10}, {10, 0}}}}}}}};
  EXPECT_THROW(masters.setObs(master, invalid), std::invalid_argument);
  EXPECT_THROW(masters.appendObs(master, invalid), std::invalid_argument);
  const auto& obs = masters.obs(master);
  ASSERT_EQ(obs.layer_clauses.size(), 1u);
  EXPECT_EQ(obs.layer_clauses.front().spacing, 7);
  EXPECT_EQ(obs.layer_clauses.front().geometry.rects, (std::vector<Rect>{{1, 2, 5, 6}}));
  ASSERT_EQ(obs.vias.size(), 1u);
  EXPECT_EQ(obs.vias.front().via, via);
  EXPECT_EQ(obs.vias.front().origin, (Point{10, 20}));
}

TEST_F(LibraryOwnerGeometryTest, DeletingTermCascadesMultiplePortsWithoutAffectingOtherOwners)
{
  auto& ports = library.masterPortStorage();
  const auto first = ports.createMasterPort(term, {.layer_clauses = {{.layer = layer, .geometry = {.rects = {{1, 2, 5, 6}}}}}});
  const auto second = ports.createMasterPort(term, {.vias = {{.via = via, .origin = {10, 20}}}});
  const auto other_term = library.masterTermStorage().createMasterTerm(master, {.name = "Y"});
  const auto other_port = ports.createMasterPort(other_term, {.layer_clauses = {{.layer = layer, .geometry = {.rects = {{20, 30, 25, 40}}}}}});
  library.cellMasterStorage().setObs(master, {.layer_clauses = {{.layer = layer, .geometry = {.rects = {{50, 60, 70, 80}}}}}});

  ASSERT_TRUE(library.masterTermStorage().destroyMasterTerm(term));
  EXPECT_FALSE(ports.contains(first));
  EXPECT_FALSE(ports.contains(second));
  EXPECT_FALSE(library.masterTermStorage().contains(term));
  EXPECT_FALSE(library.masterTermStorage().findMasterTerm(master, "A"));
  EXPECT_EQ(library.cellMasterStorage().cellMaster(master).terms, (std::vector<LibraryMasterTermId>{other_term}));
  EXPECT_EQ(library.masterTermStorage().masterTerm(other_term).ports, (std::vector<LibraryMasterPortId>{other_port}));
  EXPECT_EQ(ports.boundingBox(other_port), (std::optional<Rect>{Rect{20, 30, 25, 40}}));
  EXPECT_EQ(library.cellMasterStorage().obs(master).layer_clauses.front().geometry.rects, (std::vector<Rect>{{50, 60, 70, 80}}));
}

}  // namespace
}  // namespace eccdb
