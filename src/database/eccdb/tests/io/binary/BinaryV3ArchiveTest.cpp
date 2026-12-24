// SPDX-License-Identifier: MulanPSL-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "And2Fixture.h"
#include "GcdFixture.h"
#include "RoutedDefFixture.h"
#include "binary/BinaryDatabaseExporter.h"
#include "binary/BinaryDatabaseImporter.h"
#include "binary/v3/BinaryV3Archive.h"
#include "binary/v3/ContainerDetail.h"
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
#include "tech/TechRuleRelations.h"

namespace eccdb::binary_v3 {
namespace {

using enum BinaryV3ChunkType;

void importLefDef(ChipSession& session, std::span<const std::filesystem::path> lefs, const std::filesystem::path& def)
{
  LefTechImporter(session.technology()).import(lefs);
  LefLibraryImporter(session.technology(), session.library()).import(lefs);
  DefDesignImporter(session.design()).import(def);
}

std::string exportLef(const ChipSession& session)
{
  std::ostringstream output;
  LefTechExporter::write(output, session.technology());
  LefLibraryExporter::write(output, session.technology(), session.library());
  return std::move(output).str();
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
    EXPECT_NE(exportLef(source).find("CORNERSPACING CONVEXCORNER"), std::string::npos);
    EXPECT_EQ(exportLef(*restored), exportLef(source));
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

TEST(BinaryV3ArchiveTest, ValidatesWireOrderIdentitySlicesAndColdRangesDuringFullRestore)
{
  Fixture fixture;
  const auto path = fixture.save();
  const auto original = test::read(path);
  BinaryV3Reader reader(path);
  const auto routing = reader.read(kDesignCompactRouting);
  const detail::ChunkView view{routing.bytes};
  const auto header = view.at<CompactRoutingHeader>();
  const auto wires = view.table<WirePod>(header.wires);
  ASSERT_GE(wires.size(), 2u);
  ASSERT_EQ(routing.entry.codec, static_cast<uint8_t>(BinaryCodec::kNone));
  const auto reject = [&](const CompactRoutingHeader& changed, const WirePod& wire, std::string_view message) {
    auto bytes = original;
    const auto offset = routing.entry.file_offset;
    ASSERT_LE(offset + sizeof(changed), bytes.size());
    ASSERT_LE(offset + header.wires.offset + sizeof(wire), bytes.size());
    std::memcpy(bytes.data() + offset, &changed, sizeof(changed));
    std::memcpy(bytes.data() + offset + header.wires.offset, &wire, sizeof(wire));
    BinaryV3Reader damaged(fixture.files.write("damaged-routing.edb", bytes));
    EXPECT_EQ(kinds(damaged.load(BinaryLoadMask::kNetlistOnly)), (std::vector<uint32_t>{1, 6, 8, 9}));
    try {
      static_cast<void>(BinaryV3Archive::load(damaged));
      FAIL() << "Accepted damaged routing";
    } catch (const std::runtime_error& error) {
      EXPECT_EQ(error.what(), message);
    }
  };
  constexpr auto order_error = "invalid Binary v3 wire restore index";
  constexpr auto identity_error = "invalid Binary v3 wire identity, status or relation";
  constexpr auto range_error = "invalid Binary v3 wire cold data range";
  constexpr auto slice_error = "invalid Binary v3 wire table slice";
  auto row = wires.front();
  row.restore_index = header.wires.count;
  reject(header, row, order_error);
  row.restore_index = wires[1].restore_index;
  reject(header, row, order_error);
  row = wires.front();
  row.id = entt::entt_traits<DesignEntity>::entity_mask;
  reject(header, row, identity_error);
  row.id = UINT64_MAX;
  reject(header, row, identity_error);
  row.id = wires[1].id;
  reject(header, row, identity_error);
  row = wires.front();
  row.net_index = kNoIndex;
  reject(header, row, identity_error);
  row = wires.front();
  row.status = static_cast<uint32_t>(DesignWireStatus::kNoShield) + 1u;
  reject(header, row, identity_error);
  row = wires.front();
  row.cold = {header.archive.size + 1, 1};
  reject(header, row, range_error);
  row.cold = {header.archive.size, 1};
  reject(header, row, range_error);

  struct WireSlice
  {
    PodTable CompactRoutingHeader::*table;
    uint32_t WirePod::*first;
    uint32_t WirePod::*count;
  };
  constexpr WireSlice slices[]{
      {&CompactRoutingHeader::order, &WirePod::order_first, &WirePod::order_count},
      {&CompactRoutingHeader::segments, &WirePod::segment_first, &WirePod::segment_count},
      {&CompactRoutingHeader::vias, &WirePod::via_first, &WirePod::via_count},
      {&CompactRoutingHeader::patches, &WirePod::patch_first, &WirePod::patch_count},
      {&CompactRoutingHeader::points, &WirePod::point_first, &WirePod::point_count},
  };
  for (const auto& slice : slices) {
    const auto& table = header.*slice.table;
    SCOPED_TRACE(table.offset);
    row = wires.front();
    row.*slice.first = table.count + 1;
    reject(header, row, slice_error);
    row.*slice.first = table.count;
    row.*slice.count = 1;
    reject(header, row, slice_error);
    auto changed = header;
    auto& invalid = changed.*slice.table;
    ++invalid.offset;
    reject(changed, wires.front(), slice_error);
    invalid.offset = UINT64_MAX - 7;
    invalid.count = std::max(3u, table.count);
    reject(changed, wires.front(), slice_error);
  }
  const auto restored = BinaryV3Archive::load(reader);
  EXPECT_EQ(DefDesignExporter(restored->design()).exportText(), DefDesignExporter(fixture.session.design()).exportText());
}

TEST(BinaryV3ArchiveTest, ReadsCompatibleRecordPrefixesAndRejectsInvalidTableBounds)
{
  const std::array<uint32_t, 4> data{10, 0, 20, 0};
  const detail::ChunkView view{detail::bytes(data)};
  EXPECT_EQ(view.table<uint32_t>({0, 2, 8}), (std::vector<uint32_t>{10, 20}));
  EXPECT_TRUE(view.table<uint32_t>({sizeof(data), 0, 4}).empty());
  EXPECT_THROW(static_cast<void>(view.table<uint32_t>({0, 1, 2})), std::runtime_error);
  EXPECT_THROW(static_cast<void>(view.table<uint32_t>({0, 1, 5})), std::runtime_error);
  EXPECT_THROW(static_cast<void>(view.slice({1, 4})), std::runtime_error);
  EXPECT_THROW(static_cast<void>(view.slice({sizeof(data) + 8, 0})), std::runtime_error);
  EXPECT_THROW(static_cast<void>(view.slice({sizeof(data), 1})), std::runtime_error);
  if constexpr (sizeof(std::size_t) > sizeof(uint32_t)) {
    EXPECT_THROW(detail::count32(std::size_t{UINT32_MAX} + 1), std::length_error);
  }
}

TEST(BinaryV3ArchiveTest, RejectsInvalidDesignSymbolCountsAndArenaRanges)
{
  Fixture fixture;
  const auto symbols = BinaryV3Reader(fixture.save()).read(kSymbolTable);
  const detail::ChunkView view{symbols.bytes};
  const auto header = view.at<SymbolTableHeader>();
  const auto ranges = view.table<SymbolRange>(header.ranges);
  ASSERT_GT(header.design_symbol_count, 0u);
  ASSERT_LE(header.design_symbol_count, ranges.size());
  SymbolTable destination;
  for (const auto count : {0u, header.ranges.count + 1}) {
    auto invalid = symbols;
    auto changed = header;
    changed.design_symbol_count = count;
    std::memcpy(invalid.bytes.data(), &changed, sizeof(changed));
    EXPECT_THROW(detail::decodeDesignSymbols(invalid, destination), std::runtime_error);
  }
  const auto last = header.ranges.offset + uint64_t{header.design_symbol_count - 1} * header.ranges.stride;
  for (const auto offset : {header.arena.size + 1, header.arena.size}) {
    auto invalid = symbols;
    const SymbolRange range{.offset = offset, .length = 1};
    std::memcpy(invalid.bytes.data() + last, &range, sizeof(range));
    EXPECT_THROW(detail::decodeDesignSymbols(invalid, destination), std::runtime_error);
  }
  detail::decodeDesignSymbols(symbols, destination);
  EXPECT_EQ(destination.exportBulk().ranges.size(), header.design_symbol_count);
}

void expectArchiveFailure(const std::filesystem::path& path, std::string_view message, const BinaryDependencies& dependencies = {})
{
  try {
    static_cast<void>(BinaryV3Archive::load(path, dependencies));
    FAIL() << "Accepted invalid archive: " << message;
  } catch (const std::runtime_error& error) {
    EXPECT_EQ(error.what(), message);
  }
}

TEST(BinaryV3ArchiveTest, RejectsInvalidProjectedDefVersionSymbolsOutsideTheNativePrefix)
{
  test::TemporaryDirectory files;
  ChipSession session;
  session.design().globalStorage().setInfo({.name = "top", .database_units_per_micron = 1000});
  session.design().globalStorage().setDefVersion("5.8");
  const auto path = files.path("version.edb");
  BinaryV3Archive::save(path, session, BinaryDomainKind::kBundle, {BinaryCodec::kNone});
  BinaryV3Reader reader(path);
  const auto global = reader.read(kDesignGlobalPod);
  const auto symbols = reader.read(kSymbolTable);
  const auto version = detail::ChunkView(global.bytes).at<DesignGlobalPod>().version_sym;
  const auto header = detail::ChunkView(symbols.bytes).at<SymbolTableHeader>();
  ASSERT_GE(version, header.design_symbol_count);
  ASSERT_LT(version, header.ranges.count);
  const auto original = test::read(path);
  const auto reject = [&](uint64_t offset, const auto& record, std::string_view message) {
    auto bytes = original;
    ASSERT_LE(offset + sizeof(record), bytes.size());
    std::memcpy(bytes.data() + offset, &record, sizeof(record));
    expectArchiveFailure(files.write("bad-version.edb", bytes), message);
  };
  reject(global.entry.file_offset + offsetof(DesignGlobalPod, version_sym), header.ranges.count, "invalid DEF version symbol");
  const auto location = symbols.entry.file_offset + header.ranges.offset + uint64_t{version} * header.ranges.stride;
  for (const auto offset : {header.arena.size + 1, header.arena.size}) {
    reject(location, SymbolRange{.offset = offset, .length = 1}, "invalid DEF version symbol range");
  }
  const auto restored = BinaryV3Archive::load(reader);
  EXPECT_EQ(restored->design().globalStorage().defVersion(), "5.8");
}

TEST(BinaryV3ArchiveTest, RejectsIncompatibleEntityWidthsAndSnapshotRevisions)
{
  test::TemporaryDirectory files;
  const ChipSession session;
  const auto path = files.path("empty.edb");
  auto header = BinaryV3Archive::save(path, session, BinaryDomainKind::kBundle, {BinaryCodec::kNone});
  BinaryV3Reader reader(path);
  const auto original = test::read(path);
  auto bytes = original;
  header.flags ^= kEntity64;
  std::memcpy(bytes.data(), &header, sizeof(header));
  expectArchiveFailure(files.write("wrong-width.edb", bytes), "Binary v3 design entity mode does not match this build");
  const auto reject = [&](BinaryV3ChunkType type, std::string_view message) {
    const auto* entry = reader.find(type);
    ASSERT_NE(entry, nullptr);
    const auto index = entry - reader.entries().data();
    const auto offset = header.toc_offset + index * sizeof(*entry);
    auto changed = *entry;
    ++changed.schema_minor;
    bytes = original;
    ASSERT_LE(offset + sizeof(changed), bytes.size());
    std::memcpy(bytes.data() + offset, &changed, sizeof(changed));
    expectArchiveFailure(files.write("wrong-revision.edb", bytes), message);
  };
  reject(kTechRulesOpaque, "unsupported Binary v3 Tech rules chunk revision");
  reject(kLibMastersPod, "unsupported Binary v3 Library masters chunk revision");
  reject(kDesignGeometryPod, "unsupported Binary v3 geometry chunk revision");
  reject(kDesignInstancesPod, "unsupported Binary v3 instances chunk revision");
  reject(kDesignNetlistCsrPod, "unsupported Binary v3 netlist chunk revision");
  reject(kDesignFloorplanPod, "unsupported Binary v3 floorplan chunk revision");
  const auto restored = BinaryV3Archive::load(reader);
  EXPECT_FALSE(restored->design().globalStorage().hasInfo());
}

TEST(BinaryV3ArchiveTest, TimingRequiresNetlistChunksButSkipsTheHierarchyRoot)
{
  test::TemporaryDirectory files;
  ChipSession session;
  const auto top = session.hierarchy().addModule({.name = "top"});
  session.hierarchy().setTop(top);
  const auto path = files.path("hierarchy.edb");
  BinaryV3Archive::save(path, session, BinaryDomainKind::kBundle, {BinaryCodec::kNone});
  BinaryV3Reader reader(path);
  const auto global = reader.load(BinaryLoadMask::kGlobalOnly);
  EXPECT_THROW(BinaryV3Archive::withTimingContext(reader, global, [](DatabaseContext&) { ADD_FAILURE(); }), std::runtime_error);

  const auto hierarchy = reader.read(kDesignHierOpaque);
  const uint64_t invalid_top = std::numeric_limits<uint64_t>::max();
  ASSERT_GE(hierarchy.bytes.size(), sizeof(invalid_top));
  auto bytes = test::read(path);
  const auto end = hierarchy.entry.file_offset + hierarchy.bytes.size();
  ASSERT_LE(end, bytes.size());
  std::memcpy(bytes.data() + end - sizeof(invalid_top), &invalid_top, sizeof(invalid_top));
  const auto damaged = files.write("invalid-top.edb", bytes);
  expectArchiveFailure(damaged, "invalid Binary v3 hierarchy root");
  BinaryV3Reader timing(damaged);
  const auto netlist = timing.load(BinaryLoadMask::kNetlistOnly);
  bool ran = false;
  BinaryV3Archive::withTimingContext(timing, netlist, [&](DatabaseContext&) { ran = true; });
  EXPECT_TRUE(ran);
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

TEST(BinaryV3ArchiveTest, RebuildsExplicitAndWildcardSupplyBindingsAfterReusingNames)
{
  test::TemporaryDirectory files;
  ChipSession session;
  auto& library = session.library();
  const auto master = library.cellMasterStorage().createCellMaster({.name = "CELL"});
  ASSERT_TRUE(library.masterTermStorage().createMasterTerm(master, {.name = "A"}));
  const auto supply = library.masterTermStorage().createMasterTerm(master, {.name = "VPWR", .use = LibraryMasterTermUse::kPower});
  auto& source = session.design().netlistStorage();
  const auto retired = source.createInstance({.name = "cell", .master = master});
  const auto retired_pin = source.findInstanceTerm(retired, supply);
  const auto retained = source.createInstance({.name = "neighbor", .master = master});
  const auto previous = source.createNet({.name = "VDD"});
  ASSERT_TRUE(source.destroyInstance(retired));
  ASSERT_TRUE(source.destroyNet(previous));
  const auto regular = source.createNet({.name = "VDD"});
  const auto cell = source.createInstance({.name = "cell", .master = master});
  const auto explicit_pin = source.findInstanceTerm(cell, supply);
  const auto implicit_pin = source.findInstanceTerm(retained, supply);
  ASSERT_TRUE(explicit_pin);
  ASSERT_TRUE(implicit_pin);
  const auto rail = source.createSpecialNet({.name = "VDD"});
  const auto switched = source.createSpecialNet({.name = "VDD_SW"});
  source.addSpecialNetWildcard(rail, "VPWR");
  source.addSpecialNetWildcard(switched, "VPWR");
  source.connect(explicit_pin, regular);
  source.connect(explicit_pin, rail);
  ASSERT_EQ(source.resolvedInstanceTerms(rail), std::vector{explicit_pin});
  ASSERT_EQ(source.resolvedInstanceTerms(switched), std::vector{implicit_pin});

  const auto check = [&](const DesignStore& design) {
    const auto& restored = design.netlistStorage();
    EXPECT_FALSE(restored.contains(retired));
    EXPECT_FALSE(restored.contains(retired_pin));
    EXPECT_FALSE(restored.contains(previous));
    ASSERT_EQ(restored.findInstance("cell"), cell);
    ASSERT_EQ(restored.findInstanceTerm(cell, "VPWR"), explicit_pin);
    EXPECT_EQ(restored.instanceTerm(explicit_pin).term_ordinal, 1u);
    EXPECT_EQ(restored.instanceTerm(explicit_pin).net, regular);
    EXPECT_EQ(restored.findRegularNet("VDD"), regular);
    EXPECT_EQ(restored.findSpecialNet("VDD"), rail);
    for (const auto net : {regular, rail, switched}) {
      EXPECT_TRUE(std::ranges::equal(restored.instanceTerms(net), source.instanceTerms(net)));
      EXPECT_EQ(restored.resolvedInstanceTerms(net), source.resolvedInstanceTerms(net));
    }
    EXPECT_NO_THROW(design.validate());
  };
  const auto bundle = files.path("bundle.edb");
  BinaryV3Archive::save(bundle, session);
  BinaryV3Reader reader(bundle);
  const auto netlist = reader.load(BinaryLoadMask::kNetlistOnly);
  bool ran = false;
  BinaryV3Archive::withTimingContext(reader, netlist, [&](DatabaseContext& context) {
    ran = true;
    check(context.design());
  });
  EXPECT_TRUE(ran);
  check(BinaryV3Archive::load(reader)->design());

  const BinaryDependencies dependencies{files.path("tech.edb"), files.path("library.edb")};
  const auto design = files.path("design.edb");
  BinaryV3Archive::save(dependencies.tech, session, BinaryDomainKind::kTech, {BinaryCodec::kNone});
  BinaryV3Archive::save(dependencies.library, session, BinaryDomainKind::kLib, {BinaryCodec::kZlib});
  BinaryV3Archive::save(design, session, BinaryDomainKind::kDesign);
  check(BinaryV3Archive::load(design, dependencies)->design());
}

TEST(BinaryV3ArchiveTest, ProjectsZeroOrMinimumSpacingForRoutingAndCutLayers)
{
  test::TemporaryDirectory files;
  ChipSession session;
  auto& tech = session.technology();
  const auto routing = tech.createRoutingLayer({.name = "M1"});
  const auto cut = tech.createCutLayer({.name = "V1"});
  const auto path = files.path("spacing.edb");
  const auto check = [&](int32_t routing_spacing, int32_t cut_spacing) {
    BinaryV3Archive::save(path, session, BinaryDomainKind::kTech);
    const auto chunk = BinaryV3Reader(path).read(kTechLayersPod);
    const auto stride = chunk.entry.record_stride;
    ASSERT_EQ(chunk.bytes.size(), 2u * stride);
    const auto layers = detail::ChunkView{chunk.bytes}.table<TechLayerPod>({0, 2, stride});
    ASSERT_EQ(layers[0].id, routing.packed());
    ASSERT_EQ(layers[1].id, cut.packed());
    EXPECT_EQ(layers[0].min_spacing, routing_spacing);
    EXPECT_EQ(layers[1].min_spacing, cut_spacing);
  };
  check(0, 0);

  auto& registry = tech.techRegistry().registry();
  registry.emplace<TechRuleRefs<TechRoutingSpacingRuleId>>(routing.entity());
  registry.emplace<TechRuleRefs<TechCutSpacingRuleId>>(cut.entity());
  check(0, 0);

  ASSERT_TRUE(tech.routingLayerStorage().addSpacingRule(routing, {.min_spacing = 24}));
  ASSERT_TRUE(tech.routingLayerStorage().addSpacingRule(routing, {.min_spacing = 12}));
  ASSERT_TRUE(tech.cutLayerStorage().addSpacingRule(cut, {.spacing = 9}));
  ASSERT_TRUE(tech.cutLayerStorage().addSpacingRule(cut, {.spacing = 18}));
  check(12, 9);
}

TEST(BinaryV3ArchiveTest, ProjectsDualConnectedBlockTermsIntoBothNetRows)
{
  test::TemporaryDirectory files;
  ChipSession session;
  auto& source = session.design().netlistStorage();
  const auto regular = source.createNet({.name = "VDD"});
  ASSERT_TRUE(source.createNet({.name = "unused"}));
  const auto special = source.createSpecialNet({.name = "VDD"});
  const auto shared = source.createBlockTerm({.name = "shared"});
  source.connect(shared, regular);
  source.connect(shared, special);
  source.connect(source.createBlockTerm({.name = "regular"}), regular);
  source.connect(source.createBlockTerm({.name = "special"}), special);

  const auto path = files.path("ports.edb");
  BinaryV3Archive::save(path, session);
  const auto chunk = BinaryV3Reader(path).read(kDesignNetlistCsrPod);
  const detail::ChunkView view{chunk.bytes};
  const auto header = view.at<NetlistCsrHeader>();
  const auto nets = view.table<NetPod>(header.nets);
  const auto terms = view.table<BlockTermPod>(header.block_terms);
  const auto pins = view.table<NetPinPod>(header.pins);
  const auto offsets = view.table<uint32_t>(header.net_pin_offsets);
  const auto indices = view.table<uint32_t>(header.net_pin_indices);
  ASSERT_EQ(nets.size(), source.netCount());
  ASSERT_EQ(pins.size(), source.blockTermCount());
  ASSERT_EQ(offsets.size(), nets.size() + 1);
  EXPECT_EQ(offsets.front(), 0u);
  EXPECT_EQ(offsets.back(), indices.size());
  for (const auto net : source.nets()) {
    const auto row = std::ranges::find(nets, net.packed(), &NetPod::id);
    ASSERT_NE(row, nets.end());
    const auto index = row - nets.begin();
    const bool is_special = source.isSpecialNet(net);
    EXPECT_EQ(row->special, is_special);
    std::vector<uint64_t> projected;
    for (auto pos = offsets[index]; pos < offsets[index + 1]; ++pos) {
      const auto& pin = pins.at(indices.at(pos));
      EXPECT_EQ(pin.instance_index, kNoIndex);
      EXPECT_EQ(terms.at(pin.terminal_index).id, pin.id);
      EXPECT_EQ(is_special ? pin.special_net_index : pin.net_index, index);
      projected.push_back(pin.id);
    }
    std::vector<uint64_t> expected;
    for (const auto term : source.blockTerms(net)) expected.push_back(term.packed());
    EXPECT_TRUE(std::ranges::is_permutation(projected, expected));
  }
}

TEST(BinaryV3ArchiveTest, ProjectsOneCsrEntryForIdenticalRegularAndSpecialNetIds)
{
  ChipSession session;
  auto& netlist = session.design().netlistStorage();
  const auto net = netlist.createNet({.name = "shared"});
  ASSERT_TRUE(net);
  const auto term = netlist.createBlockTerm({.name = "port"});
  auto& stored_term = session.design().designRegistry().registry().get<DesignBlockTerm>(term.entity());
  stored_term.net = net;
  stored_term.special_net = net;

  detail::DesignIndices indices;
  SymbolTable symbols;
  const auto chunk = detail::encodeNetlist(session.design(), session.hierarchy(), {}, indices, symbols, {});
  const detail::ChunkView view{chunk.bytes};
  const auto header = view.at<NetlistCsrHeader>();
  const auto offsets = view.table<uint32_t>(header.net_pin_offsets);
  const auto pin_indices = view.table<uint32_t>(header.net_pin_indices);
  ASSERT_EQ(offsets.size(), 2u);
  ASSERT_EQ(pin_indices.size(), 1u);
  EXPECT_EQ(offsets[0], 0u);
  EXPECT_EQ(offsets[1], 1u);
  EXPECT_EQ(pin_indices.front(), 0u);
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

TEST(BinaryV3ArchiveTest, ValidatesHeaderAndDirectoryBeforeReadingAnyPayload)
{
  Fixture fixture;
  const auto path = fixture.save();
  const BinaryV3Reader reader(path);
  const auto original = test::read(path);
  const auto& header = reader.header();
  const auto entries = reader.entries();
  ASSERT_GE(entries.size(), 2u);
  const auto reject = [&](const auto& record, std::size_t offset, std::string_view message) {
    auto bytes = original;
    ASSERT_LE(offset + sizeof(record), bytes.size());
    std::memcpy(bytes.data() + offset, &record, sizeof(record));
    const auto damaged = fixture.files.write("directory.edb", bytes);
    try {
      static_cast<void>(BinaryV3Reader(damaged));
      FAIL() << "Accepted malformed directory";
    } catch (const std::runtime_error& error) {
      EXPECT_EQ(error.what(), message);
    }
  };
  constexpr auto format_error = "invalid Binary v3 magic or format major";
  constexpr auto toc_error = "invalid Binary v3 TOC alignment or length";
  constexpr auto chunk_error = "invalid Binary v3 chunk alignment, overlap or length";
  constexpr auto codec_error = "invalid Binary v3 chunk codec or raw length";
  auto invalid = header;
  invalid.magic[0] ^= 1;
  reject(invalid, 0, format_error);
  invalid = header;
  invalid.format_major = 4;
  reject(invalid, 0, format_error);
  for (const uint16_t domain : {0, 5}) {
    invalid = header;
    invalid.domain_kind = domain;
    reject(invalid, 0, "invalid Binary v3 domain kind");
  }
  for (const uint64_t offset : {uint64_t{0}, header.toc_offset - 1, detail::align8(original.size()) + 8, header.toc_offset - 8}) {
    SCOPED_TRACE(offset);
    invalid = header;
    invalid.toc_offset = offset;
    reject(invalid, 0, toc_error);
  }
  auto entry = entries[1];
  const auto second = header.toc_offset + sizeof(BinaryV3ChunkEntry);
  entry.chunk_type = entries[0].chunk_type;
  reject(entry, second, "duplicate Binary v3 chunk type");
  ASSERT_GT(entries[0].stored_bytes, 0u);
  for (const auto offset : {entries[1].file_offset + 1, entries[0].file_offset, header.toc_offset + 8}) {
    SCOPED_TRACE(offset);
    entry = entries[1];
    entry.file_offset = offset;
    reject(entry, second, chunk_error);
  }
  entry = entries[1];
  entry.stored_bytes = header.toc_offset - entry.file_offset + 1;
  reject(entry, second, chunk_error);
  entry = entries[1];
  entry.codec = 255;
  reject(entry, second, codec_error);
  entry = entries[1];
  ++entry.raw_bytes;
  reject(entry, second, codec_error);
  entry.codec = static_cast<uint8_t>(BinaryCodec::kZlib);
  entry.raw_bytes = std::numeric_limits<uint64_t>::max();
  reject(entry, second, codec_error);
  const auto short_file = fixture.files.write("header.edb", original.substr(0, sizeof(header) - 1));
  EXPECT_THROW(static_cast<void>(BinaryV3Reader(short_file)), std::runtime_error);
}

TEST(BinaryV3ArchiveTest, HandlesFutureOptionalSchemasAndViewerOnlyPayloads)
{
  Fixture fixture;
  const auto path = fixture.save();
  auto chunks = BinaryV3Reader(path).load();
  chunks.push_back({{.chunk_type = static_cast<uint32_t>(kOverviewTilesPod), .schema_major = 1, .flags = kOptional}, {'V'}});
  chunks.push_back({{.chunk_type = static_cast<uint32_t>(kRenderLayerShapesPod), .schema_major = 2, .flags = kOptional}, {'R'}});
  BinaryV3Writer::write(path, BinaryDomainKind::kBundle, chunks, {BinaryCodec::kNone});
  BinaryV3Reader reader(path);
  EXPECT_EQ(kinds(reader.load(BinaryLoadMask::kViewerFirstFrame)), (std::vector<uint32_t>{1, 2, 6, 13, 14, 15}));
  EXPECT_EQ(reader.read(kOverviewTilesPod).bytes, (std::vector<char>{'V'}));
  EXPECT_EQ(reader.find(kRenderLayerShapesPod), nullptr);
  EXPECT_THROW(static_cast<void>(reader.read(kRenderLayerShapesPod)), std::runtime_error);
  EXPECT_EQ(reader.load().size(), chunks.size() - 1u);
  EXPECT_EQ(reader.load(BinaryLoadMask::kNativeDesign).size(), chunks.size() - 2u);
  chunks.back().entry.flags = 0;
  const auto required = fixture.files.path("required.edb");
  BinaryV3Writer::write(required, BinaryDomainKind::kBundle, chunks, {BinaryCodec::kNone});
  EXPECT_THROW(static_cast<void>(BinaryV3Reader(required)), std::runtime_error);
}

TEST(BinaryV3ArchiveTest, RejectsMappedCompressionAndPostOpenTruncation)
{
  Fixture fixture;
  const auto path = fixture.save(BinaryCodec::kZlib);
  BinaryV3Reader reader(path);
  auto header = reader.header();
  header.flags |= kViewerMmap;
  auto bytes = test::read(path);
  std::memcpy(bytes.data(), &header, sizeof(header));
  const auto mapped = fixture.files.write("mapped.edb", bytes);
  EXPECT_THROW(static_cast<void>(BinaryV3Reader(mapped)), std::runtime_error);
  std::filesystem::resize_file(path, sizeof(header));
  EXPECT_THROW(static_cast<void>(reader.read(kSymbolTable)), std::runtime_error);
}

TEST(BinaryV3ArchiveTest, FailedWritesPreserveDestinationAndCleanTemporaryFiles)
{
  test::TemporaryDirectory files;
  const ChipSession session;
  const auto path = files.write("existing.edb", "previous archive");
  const BinaryV3Chunk symbols{{.chunk_type = static_cast<uint32_t>(kSymbolTable), .schema_major = 1}, {'a'}};
  const std::array duplicate{symbols, symbols};
  for (const auto domain : {static_cast<BinaryDomainKind>(0), static_cast<BinaryDomainKind>(5)}) {
    EXPECT_THROW(BinaryV3Archive::save(path, session, domain), std::invalid_argument);
    EXPECT_THROW(BinaryV3Writer::write(path, domain, {}), std::invalid_argument);
  }
  EXPECT_THROW(BinaryV3Writer::write(path, BinaryDomainKind::kLib, {}, {static_cast<BinaryCodec>(255)}), std::invalid_argument);
  EXPECT_THROW(BinaryV3Writer::write(path, BinaryDomainKind::kTech, duplicate), std::invalid_argument);
  EXPECT_EQ(test::read(path), "previous archive");
  const auto destination = files.path("existing-directory");
  ASSERT_TRUE(std::filesystem::create_directory(destination));
  const std::array single{symbols};
  EXPECT_THROW(BinaryV3Writer::write(destination, BinaryDomainKind::kTech, single, {BinaryCodec::kZlib}), std::filesystem::filesystem_error);
  EXPECT_TRUE(std::filesystem::is_directory(destination));
  for (const auto& entry : std::filesystem::directory_iterator(files.path("."))) {
    EXPECT_EQ(entry.path().filename().string().find(".partial-"), std::string::npos);
  }
}

TEST(BinaryV3ArchiveTest, ReplacingBundleKeepsOpenReaderConsistentAndDropsRemovedPacksOnReopen)
{
  test::TemporaryDirectory files;
  const auto path = files.path("snapshot.edb");
  ChipSession source;
  const auto net = source.design().netlistStorage().createNet({.name = "before"});
  auto timing = std::make_unique<TimingPack>();
  timing->payload.assign(65537, 't');
  source.attachPack(std::move(timing));
  auto drc = std::make_unique<SignoffDrcPack>();
  drc->violations.push_back({{1, 2, 3, 4}, source.symbols().intern("width"), source.symbols().intern("M1")});
  source.attachPack(std::move(drc));
  BinaryV3Archive::save(path, source, BinaryDomainKind::kBundle, {BinaryCodec::kZlib, 2});
  BinaryV3Reader original(path);

  const auto edited = BinaryV3Archive::load(path);
  edited->design().netlistStorage().updateNet(net, {.name = "after"});
  ASSERT_NE(edited->removePack(SignoffDrcPack::kKind), nullptr);
  ASSERT_NE(edited->findPack<TimingPack>(), nullptr);
  edited->findPack<TimingPack>()->payload = {'n', '\0', 'w'};
  BinaryV3Archive::save(path, *edited, BinaryDomainKind::kBundle, {BinaryCodec::kZstd, 1});

  BinaryV3Reader current(path);
  EXPECT_EQ(kinds(current.load(BinaryLoadMask::kViewerFirstFrame)), (std::vector<uint32_t>{1, 2, 6}));
  EXPECT_EQ(current.find(kPackDrcPod), nullptr);
  const auto reopened = BinaryV3Archive::load(current);
  EXPECT_EQ(reopened->design().netlistStorage().findRegularNet("after"), net);
  EXPECT_FALSE(reopened->design().netlistStorage().findRegularNet("before"));
  EXPECT_FALSE(reopened->hasPack(SignoffDrcPack::kKind));
  ASSERT_NE(reopened->findPack<TimingPack>(), nullptr);
  EXPECT_EQ(reopened->findPack<TimingPack>()->payload, edited->findPack<TimingPack>()->payload);

  EXPECT_EQ(kinds(original.load(BinaryLoadMask::kViewerFirstFrame)), (std::vector<uint32_t>{1, 2, 6, 14}));
  const auto snapshot = BinaryV3Archive::load(original);
  EXPECT_EQ(snapshot->design().netlistStorage().findRegularNet("before"), net);
  ASSERT_NE(snapshot->findPack<SignoffDrcPack>(), nullptr);
  EXPECT_EQ(snapshot->findPack<SignoffDrcPack>()->violations.size(), 1u);
  ASSERT_NE(snapshot->findPack<TimingPack>(), nullptr);
  EXPECT_EQ(snapshot->findPack<TimingPack>()->payload, source.findPack<TimingPack>()->payload);
}

TEST(BinaryV3ArchiveTest, SerialAndParallelCompressionKeepTheSameChunksAndPadding)
{
  test::TemporaryDirectory files;
  const std::array<BinaryV3Chunk, 4> chunks{{
      {{.chunk_type = static_cast<uint32_t>(kSymbolTable), .schema_major = 1}, std::vector<char>(131073, 'a')},
      {{.chunk_type = static_cast<uint32_t>(kTechLayersPod), .schema_major = 1}, {}},
      {{.chunk_type = static_cast<uint32_t>(kTechViasPod), .schema_major = 1}, {'a', '\0', 'b'}},
      {{.chunk_type = static_cast<uint32_t>(kTechRulesOpaque), .schema_major = 1}, std::vector<char>(65536, 'z')},
  }};
  for (const auto codec : {BinaryCodec::kZlib, BinaryCodec::kZstd}) {
    if (BinaryV3Writer::availableCodec(codec) != codec) continue;
    const auto serial = files.path("serial.edb");
    const auto parallel = files.path("parallel.edb");
    BinaryV3Writer::write(serial, BinaryDomainKind::kTech, chunks, {codec, 1});
    BinaryV3Writer::write(parallel, BinaryDomainKind::kTech, chunks, {codec, 2});
    EXPECT_EQ(test::read(serial), test::read(parallel));
    BinaryV3Reader reader(parallel);
    const auto decoded = reader.load();
    ASSERT_EQ(decoded.size(), chunks.size());
    uint64_t offset = sizeof(BinaryV3FileHeader);
    for (std::size_t index = 0; index < chunks.size(); ++index) {
      const auto& entry = decoded[index].entry;
      EXPECT_EQ(entry.file_offset, offset);
      EXPECT_EQ(entry.chunk_type, chunks[index].entry.chunk_type);
      EXPECT_EQ(entry.raw_bytes, chunks[index].bytes.size());
      EXPECT_EQ(decoded[index].bytes, chunks[index].bytes);
      offset = detail::align8(offset + entry.stored_bytes);
    }
    EXPECT_EQ(offset, reader.header().toc_offset);
  }
}

TEST(BinaryV3ArchiveTest, RejectsInvalidCodecsAndDamagedCompressedFrames)
{
  for (const auto kind : {1u, 15u, 0x1001u, 0x1006u}) EXPECT_TRUE(detail::known(kind));
  for (const auto kind : {0u, 16u, 0x1000u, 0x1007u}) EXPECT_FALSE(detail::known(kind));
  const std::vector<char> raw(65537, 'x');
  EXPECT_THROW(static_cast<void>(detail::compress(static_cast<BinaryCodec>(255), raw)), std::runtime_error);
  BinaryV3ChunkEntry entry{.codec = 255, .raw_bytes = raw.size()};
  EXPECT_THROW(static_cast<void>(detail::decompress(entry, raw)), std::runtime_error);
  for (const auto codec : {BinaryCodec::kZlib, BinaryCodec::kZstd}) {
    if (BinaryV3Writer::availableCodec(codec) != codec) continue;
    SCOPED_TRACE(static_cast<int>(codec));
    entry.codec = static_cast<uint8_t>(codec);
    const auto compressed = detail::compress(codec, raw);
    entry.raw_bytes = raw.size() - 1;
    EXPECT_THROW(static_cast<void>(detail::decompress(entry, compressed)), std::runtime_error);
    entry.raw_bytes = raw.size() + 1;
    EXPECT_THROW(static_cast<void>(detail::decompress(entry, compressed)), std::runtime_error);
    entry.raw_bytes = raw.size();
    EXPECT_THROW(static_cast<void>(detail::decompress(entry, {})), std::runtime_error);
    auto truncated = compressed;
    truncated.pop_back();
    EXPECT_THROW(static_cast<void>(detail::decompress(entry, truncated)), std::runtime_error);
    auto trailing = compressed;
    trailing.push_back('X');
    EXPECT_THROW(static_cast<void>(detail::decompress(entry, trailing)), std::runtime_error);
    EXPECT_EQ(detail::decompress(entry, compressed), raw);
  }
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

TEST(BinaryV3ArchiveTest, RejectsALibraryBoundToAnotherTechnologyBeforeRestoringDesign)
{
  test::TemporaryDirectory files;
  const ChipSession session;
  const auto tech = files.path("tech.edb");
  const auto library = files.path("library.edb");
  const auto design = files.path("design.edb");
  BinaryV3Archive::save(tech, session, BinaryDomainKind::kTech);
  const auto library_header = BinaryV3Archive::save(library, session, BinaryDomainKind::kLib);
  const auto design_header = BinaryV3Archive::save(design, session, BinaryDomainKind::kDesign);
  ASSERT_EQ(library_header.dep_tech_hash, design_header.dep_tech_hash);
  auto bytes = test::read(library);
  bytes.at(offsetof(BinaryV3FileHeader, dep_tech_hash)) ^= 1;
  const auto mismatched = files.write("mismatched-library.edb", bytes);
  expectArchiveFailure(design, "wrong Binary v3 dependency domain kind", {library, tech});
  expectArchiveFailure(design, "wrong Binary v3 dependency domain kind", {tech, tech});
  expectArchiveFailure(design, "Binary v3 Library dependency fingerprint mismatch", {tech, mismatched});
  EXPECT_NO_THROW(static_cast<void>(BinaryV3Archive::load(design, {tech, library})));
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

class And2V3ArchiveTest : public testing::TestWithParam<test::And2Fixture>
{
};

TEST_P(And2V3ArchiveTest, BundleRoundTripWithAvailableCodecs)
{
  const auto& sample = GetParam();
  test::TemporaryDirectory files;
  ChipSession source;
  importLefDef(source, sample.lefs(), sample.root / "input/and2.def");
  ASSERT_EQ(source.design().routingStorage().wireCount(), 1u);
  const auto geometry = test::read(sample.root / "golden/and2.geometry.txt");
  ASSERT_FALSE(geometry.empty()) << sample.root;
  const auto expected_lef = exportLef(source);
  const auto expected_design = test::makeDesignSemanticSnapshot(source.design());

  for (const auto codec : {BinaryCodec::kNone, BinaryCodec::kZlib, BinaryCodec::kZstd}) {
    if (BinaryV3Writer::availableCodec(codec) != codec) continue;
    SCOPED_TRACE(static_cast<int>(codec));
    const auto file = files.path("and2.edb");
    BinaryV3Archive::save(file, source, BinaryDomainKind::kBundle, {codec});
    const BinaryV3Reader reader(file);
    ASSERT_FALSE(reader.entries().empty());
    for (const auto& entry : reader.entries()) {
      EXPECT_EQ(entry.codec, static_cast<uint8_t>(codec));
    }

    const auto restored = BinaryV3Archive::load(file);
    EXPECT_EQ(exportLef(*restored), expected_lef);
    test::expectAnd2Library(restored->technology(), restored->library(), sample, geometry);
    test::expectAnd2Design(restored->design(), sample);
    EXPECT_EQ(test::makeDesignSemanticSnapshot(restored->design()), expected_design);
  }
}

INSTANTIATE_TEST_SUITE_P(BundledArchive, And2V3ArchiveTest, testing::Values(test::kSky130And2, test::kIhpAnd2),
                         [](const testing::TestParamInfo<test::And2Fixture>& info) { return info.param.name; });

TEST(BinaryV3ArchiveTest, Ics55V2GcdRoundTrip)
{
  if (test::kIcsRoot.empty()) {
    GTEST_SKIP() << "set ECCDB_ICS55_V2_ROOT to the ICS55 v2 PDK";
  }
  ASSERT_TRUE(std::filesystem::is_regular_file(test::kGcdDef)) << test::kGcdDef;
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
