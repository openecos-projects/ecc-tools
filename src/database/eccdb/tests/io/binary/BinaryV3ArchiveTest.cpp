// SPDX-License-Identifier: MulanPSL-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <memory>
#include <span>
#include <sstream>
#include <string>
#include <vector>

#include "RoutedDefFixture.h"
#include "binary/BinaryDatabaseExporter.h"
#include "binary/BinaryDatabaseImporter.h"
#include "binary/v3/BinaryV3Archive.h"
#include "binary/v3/Projection.h"
#include "def/DefDesignExporter.h"
#include "def/DefDesignImporter.h"
#include "lef/LefLibraryExporter.h"
#include "lef/LefLibraryImporter.h"
#include "lef/LefTechExporter.h"
#include "lef/LefTechImporter.h"
#include "routing/RoutingService.h"
#include "session/ClockTreePack.h"
#include "session/OpaqueDomainPack.h"
#include "session/SignoffDrcPack.h"

namespace eccdb::binary_v3 {
namespace {

using enum BinaryV3ChunkType;

void importLefDef(ChipSession& session, std::span<const std::filesystem::path> lefs, const std::filesystem::path& def)
{
  LefTechImporter(session.technology()).import(lefs);
  LefLibraryImporter(session.technology(), session.library()).import(lefs);
  DefDesignImporter(session.design()).import(def);
}

struct Fixture
{
  test::TemporaryDirectory files;
  ChipSession session;

  Fixture()
  {
    std::string lef = test::kRoutedLef;
    lef.insert(lef.find("LAYER M1"), "PROPERTYDEFINITIONS\n LAYER LEF58_CORNERSPACING STRING ;\nEND PROPERTYDEFINITIONS\n");
    lef.insert(lef.find("END M1"), R"( PROPERTY LEF58_CORNERSPACING "CORNERSPACING CONVEXCORNER CORNERTOCORNER EXCEPTEOL 0.16 WIDTH 0.17 SPACING 0.18 ;" ;
)");
    const std::array lefs{files.write("fixture.lef", lef)};
    std::string def = test::kRoutedDef;
    def.insert(def.find("DIEAREA"), R"(PROPERTYDEFINITIONS
 COMPONENT count INTEGER RANGE -5 5 0 ;
 COMPONENTPIN tag STRING ;
END PROPERTYDEFINITIONS
)");
    def.insert(def.find(" ;\nEND COMPONENTS"), " + PROPERTY count 2");
    def.insert(def.find("SPECIALNETS"), R"(SLOTS 1 ;
- LAYER M1 RECT ( 100 100 ) ( 300 300 )
  POLYGON ( 400 400 ) ( 500 400 ) ( 500 500 ) ( 400 500 ) ;
END SLOTS
FILLS 3 ;
- LAYER M1 + MASK 2 + OPC POLYGON ( 700 700 ) ( 800 700 ) ( 800 800 ) ( 700 800 ) ;
- LAYER M2 RECT ( 600 600 ) ( 650 650 )
  POLYGON ( 510 510 ) ( 550 510 ) ( 550 550 ) ( 510 550 ) ;
- VIA V12 + MASK 123 + OPC ( 1000 1200 ) ( 1700 1200 ) ;
END FILLS
)");
    def.insert(def.find("END DESIGN"), R"(PINPROPERTIES 1 ;
- x A + PROPERTY tag "golden" ;
END PINPROPERTIES
)");
    importLefDef(session, lefs, files.write("fixture.def", def));
    auto& design = session.design();
    design.floorplanStorage().setCoreArea({{{200, 200}, {5700, 3700}}});
    const auto instance = design.netlistStorage().findInstance("x");
    const auto input = design.netlistStorage().findInstanceTerm(instance, "A");
    design.designRegistry().registry().get<DesignInstanceTerm>(input.entity()).flags = 3;

    const auto term = design.netlistStorage().findBlockTerm("IN");
    const auto pin = design.netlistStorage().blockPins(term).front();
    const auto layer = TechRoutingLayerId{session.technology().findLayer("M1").entity()};
    design.pinAccessStorage().setBlockPinCandidateGroup(pin, 4, {{.point = {100, 1200}, .layer = layer}});

    const auto top = session.hierarchy().addModule({.name = "top", .nets = {{"data[0]"}, {"data[1]"}},
                                                     .buses = {{"data", 1, 0, {1, 0}}}});
    session.hierarchy().setTop(top);
    auto drc = std::make_unique<SignoffDrcPack>();
    drc->violations.push_back({{10, 20, 40, 50}, session.symbols().intern("spacing"), session.symbols().intern("M1"), {-1, 0}, 20, true});
    session.attachPack(std::move(drc));

    auto clock = std::make_unique<ClockTreePack>();
    clock->meta.status = static_cast<uint16_t>(ClockTreeStatus::kTopologyOnly);
    clock->meta.dbu_per_micron = 1000;
    clock->meta.clock_count = clock->meta.root_count = clock->meta.node_count = clock->meta.edge_count = clock->meta.timing_count = 1;
    clock->meta.string_size = 3;
    clock->clocks.push_back({.root_node_count = 1, .node_count = 1, .edge_count = 1, .name_size = 3});
    clock->roots = {0};
    eccdb::ClockNodeRecord node;
    node.x = 120;
    clock->nodes.push_back(node);
    clock->edges.emplace_back();
    clock->timing.emplace_back();
    clock->strings = "clk";
    session.attachPack(std::move(clock));
    auto timing = std::make_unique<TimingPack>();
    timing->payload = {'S', '\0', 'T'};
    session.attachPack(std::move(timing));
    session.attachPack(std::make_unique<ParasiticPack>());
    auto power = std::make_unique<PowerPack>();
    power->payload = {'P'};
    session.attachPack(std::move(power));
  }

  std::filesystem::path save(BinaryCodec codec = BinaryCodec::kNone)
  {
    const auto path = files.path("bundle.edb");
    BinaryV3Archive::save(path, session, BinaryDomainKind::kBundle,
                          {codec});
    return path;
  }
};

TEST(BinaryV3ArchiveTest, SubnetRoutingSurvivesArchiveAndBlocksLossyDef)
{
  test::TemporaryDirectory files;
  ChipSession session;
  const std::array lefs{files.write("fixture.lef", test::kRoutedLef)};
  importLefDef(session, lefs, files.write("subnets.def", R"(VERSION 5.8 ;
DESIGN top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 6000 4000 ) ;
NETS 7 ;
- metadata + SUBNET sub0 NONDEFAULTRULE wide ;
- diagonal + SUBNET sub1 ROUTED M1 ( 10 10 ) ( 100 20 ) ;
- missing + SUBNET sub2 FIXED M9 ( 10 10 ) ( 100 10 ) ;
- badvia + SUBNET sub3 ROUTED M1 ( 10 10 ) ( 100 10 ) no_such_via ;
- mixed + SUBNET sub4 ROUTED M1 ( 10 10 ) ( 100 10 )
        + SUBNET sub5 ROUTED M2 ( 10 10 ) ( 20 30 ) ;
- local_rule + SUBNET sub6 NONDEFAULTRULE wide ROUTED M1 ( 10 10 ) ( 100 10 ) ;
- partial + SUBNET sub7 ROUTED M1 ( 10 10 ) ( 100 10 ) NEW M2 ( 100 10 ) ( 150 20 ) ;
END NETS
END DESIGN
)"));
  const auto path = files.path("subnets.edb");
  BinaryV3Archive::save(path, session);
  auto reread = BinaryV3Archive::load(path);
  auto& design = reread->design();
  auto& nets = design.netlistStorage();
  for (const std::string name : {"metadata", "diagonal", "missing", "badvia", "mixed", "local_rule", "partial"}) {
    SCOPED_TRACE(name);
    const auto id = nets.findRegularNet(name);
    ASSERT_TRUE(id);
    auto net = nets.net(id);
    EXPECT_EQ(bool(net.flags & DesignNetFlag::kUnmodeledRouting), name != "metadata");
    EXPECT_EQ(design.routingStorage().wireIds(id).size(), name == "mixed" ? 1U : 0U);
    if (name != "metadata") {
      net.flags &= ~DesignNetFlag::kUnmodeledRouting;
      EXPECT_THROW(nets.updateNet(id, net), std::invalid_argument);
    }
  }
  const DefDesignExporter writer(design);
  std::ostringstream output;
  EXPECT_THROW(writer.write(output), std::runtime_error);
  EXPECT_TRUE(output.str().empty());
  for (const auto* filename : {"existing.def", "existing.def.gz"}) {
    const auto out = files.write(filename, "previous");
    EXPECT_THROW(writer.write(out), std::runtime_error);
    EXPECT_EQ(test::read(out), "previous");
  }
}

TEST(BinaryV3ArchiveTest, SubnetVirtualJumpDoesNotCreateDiagonalMetal)
{
  test::TemporaryDirectory files;
  ChipSession session;
  const std::array lefs{files.write("fixture.lef", test::kRoutedLef)};
  importLefDef(session, lefs, files.write("virtual.def", R"(VERSION 5.8 ;
DESIGN top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 6000 4000 ) ;
NETS 1 ;
- jump + SUBNET s ROUTED M1 ( 10 10 ) VIRTUAL ( 100 100 ) MASK 2 ( 200 100 ) ;
END NETS
END DESIGN
)"));
  const auto path = files.path("virtual.edb");
  BinaryV3Archive::save(path, session, BinaryDomainKind::kBundle, {BinaryCodec::kNone});
  auto reread = BinaryV3Archive::load(path);
  const auto& design = reread->design();
  const auto net = design.netlistStorage().findRegularNet("jump");
  ASSERT_TRUE(net);
  EXPECT_FALSE(design.netlistStorage().net(net).flags & DesignNetFlag::kUnmodeledRouting);
  EXPECT_EQ(design.routingStorage().wireIds(net).size(), 1U);
  const auto& wire = design.routingStorage().wire(design.routingStorage().wireIds(net).front());
  ASSERT_EQ(wire.segments.size(), 1U);
  EXPECT_EQ(wire.segments.front().x0, 100);
  EXPECT_EQ(wire.segments.front().y0, 100);
  const auto snapshot = RoutingService(reread->context()).snapshot(net);
  ASSERT_EQ(snapshot.wires.size(), 1U);
  ASSERT_EQ(snapshot.wires.front().shapes.size(), 1U);
  EXPECT_EQ(std::get<RouteSegment>(snapshot.wires.front().shapes.front()).begin, (Point{100, 100}));
  EXPECT_NE(DefDesignExporter(design).exportText().find("VIRTUAL ( 100 100 ) MASK 2 ( 200 * )"), std::string::npos);

  // A packed wire bypasses createShape on restore. Never reinterpret a
  // legacy jump or malformed snapshot as a conducting segment.
  auto bytes = test::read(path);
  BinaryV3Reader reader(path);
  const auto offset = reader.find(kDesignCompactRouting)->file_offset;
  CompactRoutingHeader header{};
  std::memcpy(&header, bytes.data() + offset, sizeof(header));
  ASSERT_EQ(header.segments.count, 1U);
  bytes.at(offset + header.segments.offset + offsetof(RouteSegmentPod, flags)) |= CompactRouteSegment::kVirtualEnd;
  const auto invalid = files.write("virtual-end.edb", bytes);
  EXPECT_THROW(static_cast<void>(BinaryV3Archive::load(invalid)), std::invalid_argument);
}

TEST(BinaryV3ArchiveTest, OrthogonalSubnetWireUsesParentAndRoundTrips)
{
  test::TemporaryDirectory files;
  ChipSession session;
  const std::array lefs{files.write("fixture.lef", test::kRoutedLef)};
  std::string def = test::kRoutedDef;
  def.replace(def.find("+ ROUTED M1 ("), 1, "+ SUBNET branch ( PIN IN ) ( x A )");
  importLefDef(session, lefs, files.write("subnet.def", def));
  const auto& design = session.design();
  const auto net = design.netlistStorage().findRegularNet("n");
  ASSERT_TRUE(net);
  EXPECT_EQ(design.routingStorage().wireIds(net).size(), 1U);
  EXPECT_FALSE(design.netlistStorage().net(net).flags & DesignNetFlag::kUnmodeledRouting);
  const auto flattened = DefDesignExporter(design).exportText();
  ChipSession second;
  importLefDef(second, lefs, files.write("copy.def", flattened));
  EXPECT_EQ(DefDesignExporter(second.design()).exportText(), flattened);
}

TEST(BinaryV3ArchiveTest, RejectsCorruptedClockTreeRangesAndIndices)
{
  Fixture fixture;
  std::vector<BinaryV3Chunk> chunks;
  detail::encodePacks(chunks, fixture.session);
  const auto clock = std::ranges::find_if(chunks, [](const auto& chunk) {
    return chunk.entry.chunk_type == static_cast<uint32_t>(kPackClockTreePod);
  });
  ASSERT_NE(clock, chunks.end());
  constexpr auto clock_offset = sizeof(ClockTreeMetaRecord);
  constexpr auto root_offset = clock_offset + sizeof(ClockRecord);
  for (const auto offset : {offsetof(ClockTreeMetaRecord, rc_corner_offset),
                            clock_offset + offsetof(ClockRecord, node_first),
                            clock_offset + offsetof(ClockRecord, edge_count),
                            clock_offset + offsetof(ClockRecord, root_node_count), root_offset}) {
    auto corrupted = *clock;
    std::memset(corrupted.bytes.data() + offset, 0xff, sizeof(uint32_t));
    ChipSession restored;
    EXPECT_THROW(detail::restorePack(corrupted, restored), std::runtime_error) << offset;
  }
}

TEST(BinaryV3ArchiveTest, PreservesUnifiedFillOrderAndIdsAcrossEditsAndArchives)
{
  Fixture fixture;
  auto& design = fixture.session.design();
  auto& fills = design.fillStorage();
  const auto original = fills.fills();
  ASSERT_EQ(original.size(), 3u);
  EXPECT_TRUE(fills.fill(original[0]).geometry.rects.empty());
  EXPECT_EQ(fills.fill(original[0]).geometry.polygons.size(), 1u);
  EXPECT_EQ(fills.fill(original[1]).geometry.rects.size(), 1u);
  EXPECT_EQ(fills.fill(original[1]).geometry.polygons.size(), 1u);
  ASSERT_TRUE(fills.fill(original[2]).isVia());
  EXPECT_EQ(fills.fill(original[2]).mask, 123u);
  ASSERT_TRUE(fills.destroyFill(original[0]));
  const auto layer = fixture.session.technology().findLayer("M2");
  const auto added = fills.createFill({.layer = layer, .geometry = {.rects = {{10, 20, 30, 40}}}});
  const std::vector<DesignFillId> expected{original[1], original[2], added};
  ASSERT_EQ(fills.fills(), expected);
  const auto native = fixture.files.path("fills-native.edb");
  BinaryDatabaseExporter::saveDesign(native, design);
  auto reopened_native = BinaryDatabaseImporter::loadDesign(native, fixture.session.technology(), fixture.session.library());
  auto reopened_v3 = BinaryV3Archive::load(fixture.save());
  for (auto* reopened : {reopened_native.get(), &reopened_v3->design()}) {
    auto& reopened_fills = reopened->fillStorage();
    ASSERT_EQ(reopened_fills.fills(), expected);
    EXPECT_EQ(reopened_fills.fill(original[1]).geometry.polygons, fills.fill(original[1]).geometry.polygons);
    EXPECT_EQ(reopened_fills.fill(original[2]).origins, fills.fill(original[2]).origins);
    const auto next = reopened_fills.createFill({.layer = layer, .geometry = {.rects = {{20, 30, 40, 50}}}});
    EXPECT_EQ(reopened_fills.fills().back(), next);
  }
}

std::vector<uint32_t> kinds(const std::vector<BinaryV3Chunk>& chunks)
{
  std::vector<uint32_t> result;
  for (const auto& chunk : chunks) result.push_back(chunk.entry.chunk_type);
  std::sort(result.begin(), result.end());
  return result;
}

TEST(BinaryV3ArchiveTest, LosslessBundleWithEveryCodec)
{
  Fixture fixture;
  const auto& source = fixture.session;
  const auto expected_def = DefDesignExporter(source.design()).exportText();
  ASSERT_EQ(source.design().globalStorage().defVersion(), "5.8");
  ASSERT_NE(expected_def.find("PINPROPERTIES 1"), std::string::npos);
  ASSERT_NE(expected_def.find("SLOTS 1"), std::string::npos);
  ASSERT_NE(expected_def.find("FILLS 3"), std::string::npos);
  for (auto requested : {BinaryCodec::kNone, BinaryCodec::kZlib, BinaryCodec::kZstd}) {
    const auto path = fixture.save(requested);
    BinaryV3Reader reader(path);
    for (const auto& entry : reader.entries()) {
      EXPECT_EQ(entry.file_offset % 8, 0u);
      EXPECT_EQ(entry.codec, static_cast<uint8_t>(BinaryV3Writer::availableCodec(requested)));
    }
    for (const auto& chunk : reader.load()) {
      EXPECT_EQ(reinterpret_cast<std::uintptr_t>(chunk.bytes.data()) % 8, 0);
    }
    auto restored = BinaryV3Archive::load(path);
    EXPECT_EQ(restored->design().globalStorage().defVersion(), "5.8");
    EXPECT_EQ(DefDesignExporter(restored->design()).exportText(), expected_def);
    const auto lef = [](const ChipSession& session) {
      std::ostringstream output;
      LefTechExporter::write(output, session.technology());
      LefLibraryExporter::write(output, session.technology(), session.library());
      return std::move(output).str();
    };
    EXPECT_NE(lef(source).find("CORNERSPACING CONVEXCORNER"), std::string::npos);
    EXPECT_EQ(lef(*restored), lef(source));
    const auto instance = restored->design().netlistStorage().findInstance("x");
    const auto input = restored->design().netlistStorage().findInstanceTerm(instance, "A");
    EXPECT_EQ(restored->design().designRegistry().registry().get<DesignInstanceTerm>(input.entity()).flags, 3);
    EXPECT_EQ(restored->design().floorplanStorage().coreBounds(), source.design().floorplanStorage().coreBounds());
    const auto term = restored->design().netlistStorage().findBlockTerm("IN");
    const auto pin = restored->design().netlistStorage().blockPins(term).front();
    EXPECT_EQ(restored->design().pinAccessStorage().blockPinCandidateGroup(pin, 4).points.front().point, (Point{100, 1200}));
    ASSERT_EQ(restored->hierarchy().moduleCount(), 1);
    EXPECT_EQ(restored->hierarchy().module(0).buses.front().bits, (std::vector<std::size_t>{1, 0}));
    ASSERT_NE(restored->findPack<SignoffDrcPack>(), nullptr);
    const auto& drc = restored->findPack<SignoffDrcPack>()->violations.at(0);
    EXPECT_EQ(restored->symbols().view(drc.type), "spacing");
    EXPECT_EQ(drc.net_indices, (std::vector<int32_t>{-1, 0}));
    ASSERT_NE(restored->findPack<ClockTreePack>(), nullptr);
    const auto& clock = *restored->findPack<ClockTreePack>();
    EXPECT_EQ(clock.roots, (std::vector<uint32_t>{0}));
    EXPECT_EQ(clock.nodes.at(0).x, 120);
    EXPECT_EQ(clock.strings, "clk");
    ASSERT_NE(restored->findPack<TimingPack>(), nullptr);
    ASSERT_NE(restored->findPack<ParasiticPack>(), nullptr);
    ASSERT_NE(restored->findPack<PowerPack>(), nullptr);
    EXPECT_EQ(restored->findPack<TimingPack>()->payload, source.findPack<TimingPack>()->payload);
    EXPECT_EQ(restored->findPack<PowerPack>()->payload, source.findPack<PowerPack>()->payload);
  }
}

TEST(BinaryV3ArchiveTest, PreservesNetWireOrderAfterDeletingAndReinserting)
{
  Fixture fixture;
  auto& design = fixture.session.design();
  auto& routing = design.routingStorage();
  const auto net = design.netlistStorage().findRegularNet("n");
  ASSERT_TRUE(net);
  const auto discarded = routing.createWire({.net = net, .status = DesignWireStatus::kFixed});
  ASSERT_TRUE(routing.createWire({.net = net, .status = DesignWireStatus::kCover}));
  ASSERT_TRUE(routing.destroyWire(discarded));
  ASSERT_TRUE(routing.createWire({.net = net, .status = DesignWireStatus::kFixed}));
  const auto expected = routing.wires(net);

  const auto native = fixture.files.path("wire-order.design");
  BinaryDatabaseExporter::saveDesign(native, design);
  const auto restored_native = BinaryDatabaseImporter::loadDesign(native, fixture.session.technology(), fixture.session.library());
  EXPECT_EQ(restored_native->routingStorage().wires(net), expected);
  const auto instance = design.netlistStorage().findInstance("x");
  const auto input = design.netlistStorage().findInstanceTerm(instance, "A");
  ASSERT_TRUE(input);
  EXPECT_EQ(restored_native->netlistStorage().instanceTerm(input).flags, 3);
  const auto clone = BinaryV3Archive::clone(fixture.session);
  EXPECT_EQ(clone->design().routingStorage().wires(net), expected);
  EXPECT_EQ(clone->design().netlistStorage().instanceTerm(input).flags, 3);
  EXPECT_EQ(clone->design().globalStorage().defVersion(), design.globalStorage().defVersion());

  const auto restored_v3 = BinaryV3Archive::load(fixture.save());
  EXPECT_EQ(restored_v3->design().routingStorage().wires(net), expected);
}

TEST(BinaryV3ArchiveTest, SavesAndClonesAuthoritativeDesign)
{
  Fixture fixture;
  const auto source = BinaryV3Archive::load(fixture.save());
  const auto path = fixture.files.path("native-v3.edb");
  const auto header = BinaryV3Archive::save(path, *source);
  EXPECT_NE(header.flags & kNativeDesignOnly, 0);
  BinaryV3Reader reader(path);
  EXPECT_EQ(reader.find(kRenderLayerShapesPod), nullptr);
  EXPECT_EQ(reader.find(kOverviewTilesPod), nullptr);
  const auto reopened = BinaryV3Archive::load(reader);
  const auto clone = BinaryV3Archive::clone(*source);
  const auto expected = DefDesignExporter(source->design()).exportText();
  EXPECT_EQ(DefDesignExporter(reopened->design()).exportText(), expected);
  EXPECT_EQ(DefDesignExporter(clone->design()).exportText(), expected);
  EXPECT_NE(reopened->findPack<ClockTreePack>(), nullptr);
  EXPECT_NE(clone->findPack<ClockTreePack>(), nullptr);
  EXPECT_NE(clone->findPack<SignoffDrcPack>(), nullptr);
}

TEST(BinaryV3ArchiveTest, NativeLoadSkipsFormerViewerChunks)
{
  Fixture fixture;
  const auto path = fixture.save();
  BinaryV3Reader reader(path);
  auto chunks = reader.load();
  const auto append_unused = [&](BinaryV3ChunkType kind) {
    chunks.push_back({{.chunk_type = static_cast<uint32_t>(kind), .schema_major = 1}, {'X'}});
  };
  append_unused(kOverviewTilesPod);
  append_unused(kRenderLayerShapesPod);
  BinaryV3Writer::write(path, BinaryDomainKind::kBundle, chunks, {BinaryCodec::kNone},
                       reader.header().dep_tech_hash, reader.header().dep_lib_hash);
  const auto restored = BinaryV3Archive::load(path);
  EXPECT_EQ(DefDesignExporter(restored->design()).exportText(), DefDesignExporter(fixture.session.design()).exportText());
}

TEST(BinaryV3ArchiveTest, TimingRestoresEntityAndTerminalOrderWithoutRouting)
{
  Fixture fixture;
  auto& netlist = fixture.session.design().netlistStorage();
  const auto net = netlist.findRegularNet("n");
  const auto master = netlist.instance(netlist.findInstance("x")).master;
  const auto a = netlist.createInstance({.name = "a", .master = master, .origin = {4000, 1000}});
  const auto b = netlist.createInstance({.name = "b", .master = master, .origin = {2000, 1000}});
  netlist.connect(netlist.findInstanceTerm(b, "A"), net);
  netlist.connect(netlist.findInstanceTerm(a, "A"), net);
  BinaryV3Reader reader(fixture.save());
  const auto view = reader.load(BinaryLoadMask::kNetlistOnly);
  const auto full = BinaryV3Archive::load(reader);
  const auto& expected = full->design().netlistStorage();
  ASSERT_FALSE(full->design().routingStorage().wires(net).empty());
  bool ran = false;
  BinaryV3Archive::withTimingContext(reader, view, [&](DatabaseContext& context) {
    const auto& actual = context.design().netlistStorage();
    EXPECT_EQ(actual.instances(), expected.instances());
    EXPECT_EQ(actual.regularNets(), expected.regularNets());
    EXPECT_EQ(actual.blockTerms(), expected.blockTerms());
    EXPECT_EQ(actual.specialNets(), expected.specialNets());
    EXPECT_TRUE(std::ranges::equal(actual.blockTerms(net), expected.blockTerms(net)));
    EXPECT_TRUE(std::ranges::equal(actual.instanceTerms(net), expected.instanceTerms(net)));
    EXPECT_EQ(actual.instanceTerm(actual.findInstanceTerm(expected.findInstance("x"), "A")).flags, 3);
    EXPECT_TRUE(context.design().routingStorage().wires(net).empty());
    ran = true;
  });
  EXPECT_TRUE(ran);
  EXPECT_EQ(kinds(view), (std::vector<uint32_t>{1, 6, 8, 9}));
}

TEST(BinaryV3ArchiveTest, TimingRejectsMismatchedDependenciesBeforeCallingSTA)
{
  Fixture fixture;
  const auto path = fixture.save();
  for (const auto offset : {offsetof(BinaryV3FileHeader, dep_tech_hash), offsetof(BinaryV3FileHeader, dep_lib_hash)}) {
    auto bytes = test::read(path);
    bytes.at(offset) ^= 1;
    BinaryV3Reader reader(fixture.files.write("wrong.edb", bytes));
    const auto view = reader.load(BinaryLoadMask::kNetlistOnly);
    EXPECT_THROW(BinaryV3Archive::withTimingContext(reader, view, [](DatabaseContext&) { ADD_FAILURE(); }), std::runtime_error);
  }
}

TEST(BinaryV3ArchiveTest, TimingRejectsStandaloneDesignAndUnreadableEntities)
{
  Fixture fixture;
  const auto design = fixture.files.path("design.edb");
  BinaryV3Archive::save(design, fixture.session, BinaryDomainKind::kDesign);
  BinaryV3Reader standalone(design);
  const auto fail = [](DatabaseContext&) { ADD_FAILURE(); };
  const auto netlist = standalone.load(BinaryLoadMask::kNetlistOnly);
  EXPECT_THROW(BinaryV3Archive::withTimingContext(standalone, netlist, fail), std::runtime_error);

  const auto path = fixture.save();
  BinaryV3Reader reader(path);
  auto chunks = reader.load();
  const auto geometry = std::ranges::find_if(chunks, [](const auto& chunk) {
    return chunk.entry.chunk_type == static_cast<uint32_t>(kDesignGeometryPod);
  });
  ASSERT_NE(geometry, chunks.end());
  geometry->bytes.resize(1);
  const auto bad = fixture.files.path("bad-entities.edb");
  BinaryV3Writer::write(bad, BinaryDomainKind::kBundle, chunks, {BinaryCodec::kNone}, reader.header().dep_tech_hash,
                        reader.header().dep_lib_hash);
  BinaryV3Reader corrupt(bad);
  const auto view = corrupt.load(BinaryLoadMask::kNetlistOnly);
  EXPECT_THROW(BinaryV3Archive::withTimingContext(corrupt, view, fail), std::runtime_error);
}

TEST(BinaryV3ArchiveTest, MasksReadOnlyTheirChunks)
{
  Fixture fixture;
  const auto path = fixture.save();
  BinaryV3Reader reader(path);
  EXPECT_EQ(kinds(reader.load(BinaryLoadMask::kGlobalOnly)), (std::vector<uint32_t>{1, 6}));

  // Measure warm opens independently of scheduler and first-touch costs.
  using Clock = std::chrono::steady_clock;
  auto fastest = Clock::duration::max();
  for (int sample = 0; sample < 10; ++sample) {
    const auto start = Clock::now();
    auto global = BinaryV3Reader(path).load(BinaryLoadMask::kGlobalOnly);
    fastest = std::min(fastest, Clock::now() - start);
    ASSERT_EQ(global.size(), 2);
  }
  EXPECT_LT(fastest, std::chrono::milliseconds(1));
  EXPECT_EQ(kinds(reader.load(BinaryLoadMask::kNetlistOnly)), (std::vector<uint32_t>{1, 6, 8, 9}));
  EXPECT_EQ(kinds(reader.load(BinaryLoadMask::kViewerFirstFrame)), (std::vector<uint32_t>{1, 2, 6, 14, 15}));
  EXPECT_EQ(reader.load().size(), 19);

  auto bytes = test::read(path);
  bytes.at(reader.find(kDesignCompactRouting)->file_offset) ^= 1;
  BinaryV3Reader corrupt(fixture.files.write("bad-routing.edb", bytes));
  EXPECT_EQ(kinds(corrupt.load(BinaryLoadMask::kNetlistOnly)), (std::vector<uint32_t>{1, 6, 8, 9}));
  EXPECT_EQ(corrupt.load().size(), 19);
}

TEST(BinaryV3ArchiveTest, IgnoresLegacyChecksumFieldsAndRejectsTruncation)
{
  Fixture fixture;
  const auto path = fixture.save();
  auto bytes = test::read(path);
  BinaryV3Reader reader(path);
  bytes[offsetof(BinaryV3FileHeader, header_crc32)] ^= 1;
  bytes[offsetof(BinaryV3FileHeader, self_hash_lo)] ^= 1;
  bytes[offsetof(BinaryV3FileHeader, dep_tech_hash)] ^= 1;
  bytes[offsetof(BinaryV3FileHeader, dep_lib_hash)] ^= 1;
  bytes.at(reader.header().toc_offset + offsetof(BinaryV3ChunkEntry, crc32)) ^= 1;
  const auto bundle = fixture.files.write("legacy-checksums.edb", bytes);
  EXPECT_EQ(BinaryV3Reader(bundle).load().size(), reader.load().size());
  EXPECT_NO_THROW(static_cast<void>(BinaryV3Archive::load(bundle)));
  bytes.resize(bytes.size() - 1);
  EXPECT_THROW(BinaryV3Reader(fixture.files.write("truncated.edb", bytes)).load(), std::runtime_error);
}

TEST(BinaryV3ArchiveTest, RejectsBundleMislabeledAsSingleDomain)
{
  Fixture fixture;
  auto bytes = test::read(fixture.save());
  for (const auto domain : {BinaryDomainKind::kTech, BinaryDomainKind::kLib, BinaryDomainKind::kDesign}) {
    const auto kind = static_cast<uint16_t>(domain);
    std::memcpy(bytes.data() + offsetof(BinaryV3FileHeader, domain_kind), &kind, sizeof(kind));
    const auto path = fixture.files.write("wrong-domain.edb", bytes);
    EXPECT_THROW(static_cast<void>(BinaryV3Reader(path)), std::runtime_error);
  }
}

TEST(BinaryV3ArchiveTest, ValidatesDomainDirectoryBeforePartialReads)
{
  Fixture fixture;
  const auto path = fixture.save();
  auto chunks = BinaryV3Reader(path).load();
  std::erase_if(chunks, [](const auto& chunk) { return chunk.entry.chunk_type == static_cast<uint32_t>(kDesignCompactRouting); });
  BinaryV3Writer::write(path, BinaryDomainKind::kBundle, chunks, {BinaryCodec::kNone}, 0, 0);
  EXPECT_THROW(BinaryV3Reader(path).load(BinaryLoadMask::kNetlistOnly), std::runtime_error);

  BinaryV3Archive::save(path, fixture.session, BinaryDomainKind::kTech);
  chunks = BinaryV3Reader(path).load();
  chunks.push_back({{.chunk_type = 0x8888, .schema_major = 99, .flags = kOptional}, {'X'}});
  BinaryV3Writer::write(path, BinaryDomainKind::kTech, chunks, {BinaryCodec::kNone}, 0, 0);
  EXPECT_NO_THROW(static_cast<void>(BinaryV3Archive::load(path)));
  BinaryV3Writer::write(path, BinaryDomainKind::kBundle, chunks, {BinaryCodec::kNone}, 0, 0);
  EXPECT_THROW(BinaryV3Reader(path).load(BinaryLoadMask::kGlobalOnly), std::runtime_error);
}

TEST(BinaryV3ArchiveTest, DomainFilesCheckDependencies)
{
  Fixture fixture;
  const auto tech = fixture.files.path("tech.edb");
  const auto library = fixture.files.path("library.edb");
  const auto design = fixture.files.path("design.edb");
  BinaryV3Archive::save(tech, fixture.session, BinaryDomainKind::kTech, {BinaryCodec::kZlib});
  BinaryV3Archive::save(library, fixture.session, BinaryDomainKind::kLib);
  const auto header = BinaryV3Archive::save(design, fixture.session, BinaryDomainKind::kDesign, {BinaryCodec::kNone});
  EXPECT_EQ(BinaryV3Archive::load(tech)->technology().layerSequence(), fixture.session.technology().layerSequence());
  EXPECT_EQ(BinaryV3Archive::load(library, {tech, {}})->library().masterTermStorage().masterTermCount(), 2);
  auto restored = BinaryV3Archive::load(design, {tech, library});
  EXPECT_EQ(DefDesignExporter(restored->design()).exportText(), DefDesignExporter(fixture.session.design()).exportText());

  const auto chunks = BinaryV3Reader(design).load();
  BinaryV3Writer::write(design, BinaryDomainKind::kDesign, chunks, {BinaryCodec::kNone}, header.dep_tech_hash ^ 1, header.dep_lib_hash);
  EXPECT_THROW(static_cast<void>(BinaryV3Archive::load(design, {tech, library})), std::runtime_error);
  BinaryV3Writer::write(design, BinaryDomainKind::kDesign, chunks, {BinaryCodec::kNone}, header.dep_tech_hash, header.dep_lib_hash ^ 1);
  EXPECT_THROW(static_cast<void>(BinaryV3Archive::load(design, {tech, library})), std::runtime_error);
}

TEST(BinaryV3ArchiveTest, SkipsUnknownOptionalChunk)
{
  Fixture fixture;
  const auto file = fixture.save();
  BinaryV3Reader reader(file);
  auto chunks = reader.load();
  chunks.push_back({{.chunk_type = 0x8888, .schema_major = 99, .flags = kOptional}, {'X'}});
  const auto write = [&] {
    BinaryV3Writer::write(file, BinaryDomainKind::kBundle, chunks, {BinaryCodec::kNone},
                         reader.header().dep_tech_hash, reader.header().dep_lib_hash);
  };
  write();
  EXPECT_EQ(BinaryV3Reader(file).load().size(), chunks.size() - 1);
  chunks.back().entry.flags = 0;
  write();
  EXPECT_THROW(static_cast<void>(BinaryV3Reader(file)), std::runtime_error);
}

TEST(BinaryV3ArchiveTest, Ics55V2GcdRoundTrip)
{
  if (!std::filesystem::exists(test::kGcdDef) || !std::filesystem::is_directory(test::kIcsRoot)) {
    GTEST_SKIP() << "ICS55 v2 gcd DEF and PDK are unavailable";
  }
  test::TemporaryDirectory files;
  ChipSession source;
  importLefDef(source, test::gcdLefs(), test::kGcdDef);
  const auto expected = DefDesignExporter(source.design()).exportText();
  for (const auto codec : {BinaryCodec::kNone, BinaryCodec::kZstd, BinaryCodec::kZlib}) {
    if (BinaryV3Writer::availableCodec(codec) != codec) continue;
    SCOPED_TRACE(static_cast<int>(codec));
    const auto file = files.path("gcd.edb");
    BinaryV3Archive::save(file, source, BinaryDomainKind::kBundle, {codec});
    const auto restored = BinaryV3Archive::load(file);
    EXPECT_EQ(DefDesignExporter(restored->design()).exportText(), expected);
    BinaryV3Reader reader(file);
    EXPECT_FALSE(reader.load(BinaryLoadMask::kNetlistOnly).empty());
    EXPECT_FALSE(reader.load(BinaryLoadMask::kGlobalOnly).empty());
  }
}

}  // namespace
}  // namespace eccdb::binary_v3
