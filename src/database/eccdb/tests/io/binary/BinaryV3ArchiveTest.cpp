// SPDX-License-Identifier: MulanPSL-2.0

#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <sstream>
#include <unistd.h>

#include "BinaryV3BenchmarkSupport.h"
#include "binary/v3/Projection.h"
#include "lef/LefLibraryExporter.h"
#include "lef/LefTechExporter.h"
#include "session/ClockTreePack.h"
#include "session/OpaqueDomainPack.h"
#include "session/SignoffDrcPack.h"

namespace eccdb::binary_v3 {
namespace {

using enum BinaryV3ChunkType;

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
FILLS 2 ;
- LAYER M1 + MASK 2 + OPC POLYGON ( 700 700 ) ( 800 700 ) ( 800 800 ) ( 700 800 ) ;
- VIA V12 + MASK 123 + OPC ( 1000 1200 ) ( 1700 1200 ) ;
END FILLS
)");
    def.insert(def.find("END DESIGN"), R"(PINPROPERTIES 1 ;
- x A + PROPERTY tag "golden" ;
END PINPROPERTIES
)");
    test::importLefDef(session, lefs, files.write("fixture.def", def));
    auto& design = session.design();
    design.floorplanStorage().setCoreArea({{{200, 200}, {5700, 3700}}});
    design.geometryOverview().setBaseTileSize(1024);
    static_cast<void>(design.geometryOverview().tile({0, 0, 0}));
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
    BinaryV3Archive::save(path, session, BinaryDomainKind::kBundle, {codec});
    return path;
  }
};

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

std::vector<uint32_t> kinds(const std::vector<BinaryV3Chunk>& chunks)
{
  std::vector<uint32_t> result;
  for (const auto& chunk : chunks) result.push_back(chunk.entry.chunk_type);
  std::sort(result.begin(), result.end());
  return result;
}

template <typename T>
std::span<const T> mappedTable(std::span<const char> raw, PodTable table)
{
  if (table.stride != sizeof(T) || table.offset % 8 != 0 || table.offset > raw.size()
      || uint64_t{table.count} * table.stride > raw.size() - table.offset) {
    throw std::runtime_error("invalid mapped test table");
  }
  return {reinterpret_cast<const T*>(raw.data() + table.offset), table.count};
}

class MappedFile
{
 public:
  explicit MappedFile(const std::filesystem::path& path) : size(std::filesystem::file_size(path))
  {
    const int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) throw std::runtime_error("cannot open mapped test file");
    address = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (address == MAP_FAILED) throw std::runtime_error("cannot map test file");
  }
  ~MappedFile() { munmap(address, size); }
  MappedFile(const MappedFile&) = delete;
  MappedFile& operator=(const MappedFile&) = delete;

  std::span<const char> slice(uint64_t offset, uint64_t length) const
  {
    if (offset > size || length > size - offset) throw std::runtime_error("invalid mapped fixture range");
    return {static_cast<const char*>(address) + offset, static_cast<std::size_t>(length)};
  }

 private:
  std::size_t size;
  void* address{};
};

TEST(BinaryV3ArchiveTest, LosslessBundleWithEveryCodec)
{
  Fixture fixture;
  const auto& source = fixture.session;
  const auto expected_def = DefDesignExporter(source.design()).exportText();
  ASSERT_NE(expected_def.find("PINPROPERTIES 1"), std::string::npos);
  ASSERT_NE(expected_def.find("SLOTS 1"), std::string::npos);
  ASSERT_NE(expected_def.find("FILLS 2"), std::string::npos);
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
    EXPECT_GT(restored->design().geometryOverview().cachedTileCount(), 0);
    EXPECT_EQ(restored->design().geometryOverview().tile({0, 0, 0}).occupancy,
              source.design().geometryOverview().tile({0, 0, 0}).occupancy);
  }
}

TEST(BinaryV3ArchiveTest, GoldenFixturesMmapAndLayerDirectory)
{
  Fixture fixture;
  const auto path = fixture.save();
  BinaryV3Archive::save(fixture.files.path("duplicate.edb"), fixture.session, BinaryDomainKind::kBundle, {BinaryCodec::kNone});
  EXPECT_EQ(test::read(path), test::read(fixture.files.path("duplicate.edb")));
  const MappedFile map(path);
  BinaryV3Reader reader(path);
  const auto& header = *reinterpret_cast<const BinaryV3FileHeader*>(map.slice(0, sizeof(BinaryV3FileHeader)).data());
  EXPECT_EQ(header.flags & kViewerMmap, kViewerMmap);
  const auto toc = map.slice(header.toc_offset, uint64_t{header.chunk_count} * sizeof(BinaryV3ChunkEntry));
  const auto* entries = reinterpret_cast<const BinaryV3ChunkEntry*>(toc.data());
  EXPECT_EQ(reinterpret_cast<std::uintptr_t>(entries) % 8, 0);
  for (uint32_t i = 0; i < header.chunk_count; ++i) {
    const auto& entry = entries[i];
    EXPECT_EQ(entry.codec, 0u);
    EXPECT_EQ(entry.stored_bytes, entry.raw_bytes);
    EXPECT_EQ(reinterpret_cast<std::uintptr_t>(map.slice(entry.file_offset, entry.raw_bytes).data()) % 8, 0);
  }
  const auto* entry = reader.find(kRenderLayerShapesPod);
  ASSERT_NE(entry, nullptr);
  const auto bytes = map.slice(entry->file_offset, entry->raw_bytes);
  const auto& render = *reinterpret_cast<const RenderLayerHeader*>(bytes.data());
  const auto shapes = mappedTable<RenderShapePod>(bytes, render.shapes);
  const auto owners = mappedTable<RenderOwnerPod>(bytes, render.owners);
  const auto points = mappedTable<PointPod>(bytes, render.points);
  const auto layers = mappedTable<RenderLayerDirectoryEntry>(bytes, render.layers);
  ASSERT_GE(layers.size(), 4);
  uint32_t previous_layer = 0;
  unsigned total = 0;
  std::array<uint32_t, 32> counts{};
  for (const auto& layer : layers) {
    if (total) {
      EXPECT_LT(previous_layer, layer.layer_id);
    }
    previous_layer = layer.layer_id;
    ASSERT_EQ(layer.record_offset, total * sizeof(RenderShapePod));
    ASSERT_LE(total + layer.shape_count, shapes.size());
    const auto records = shapes.subspan(total, layer.shape_count);
    std::array<uint32_t, 32> per_layer{};
    uint64_t last = 0;
    for (const auto& row : records) {
      const auto center = detail::rect(row.bbox).center();
      const auto z = detail::morton(center.x, center.y);
      EXPECT_GE(z, last);
      last = z;
      EXPECT_LT(row.owner_index, owners.size());
      const auto kind = row.packed_meta & 7;
      if (kind == 1 || kind == 3) {
        EXPECT_LE((row.payload_or_aux & UINT32_MAX) + (row.payload_or_aux >> 32), points.size());
      }
      const auto category = (row.packed_meta >> 8) & 31;
      ++per_layer[category];
      ++counts[category];
    }
    EXPECT_TRUE(std::equal(per_layer.begin(), per_layer.end(), layer.category_counts));
    total += layer.shape_count;
  }
  EXPECT_EQ(total, shapes.size());
  const auto global = detail::ChunkView(reader.read(kDesignGlobalPod).bytes).at<DesignGlobalPod>();
  EXPECT_EQ(global.shape_count, total);
  EXPECT_TRUE(std::equal(counts.begin(), counts.end(), global.category_counts));

  // WP-10 can export the same deterministic fixture pair to a local directory.
  if (const auto* destination = std::getenv("ECCDB_V3_GOLDEN_DIR")) {
    std::filesystem::create_directories(destination);
    for (const auto& [codec, filename] : {std::pair{BinaryCodec::kNone, "golden-none.edb"},
                                        std::pair{BinaryCodec::kZlib, "golden-zlib.edb"}}) {
      BinaryV3Archive::save(std::filesystem::path(destination) / filename, fixture.session, BinaryDomainKind::kBundle, {codec});
    }
  }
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
  EXPECT_EQ(kinds(reader.load(BinaryLoadMask::kViewerFirstFrame)), (std::vector<uint32_t>{1, 2, 6, 13, 14, 15}));
  EXPECT_EQ(reader.load().size(), 21);

  auto bytes = test::read(path);
  bytes.at(reader.find(kDesignCompactRouting)->file_offset) ^= 1;
  BinaryV3Reader corrupt(fixture.files.write("bad-routing.edb", bytes));
  EXPECT_EQ(kinds(corrupt.load(BinaryLoadMask::kNetlistOnly)), (std::vector<uint32_t>{1, 6, 8, 9}));
  EXPECT_THROW(static_cast<void>(corrupt.load()), std::runtime_error);
}

TEST(BinaryV3ArchiveTest, RejectsCorruptionAndTruncatedFiles)
{
  Fixture fixture;
  const auto path = fixture.save();
  auto bytes = test::read(path);
  BinaryV3Reader reader(path);
  bytes[offsetof(BinaryV3FileHeader, header_crc32)] ^= 1;
  EXPECT_THROW(BinaryV3Reader(fixture.files.write("header-crc.edb", bytes)).load(), std::runtime_error);
  bytes = test::read(path);
  bytes.at(reader.find(kDesignGlobalPod)->file_offset) ^= 1;
  EXPECT_THROW(BinaryV3Reader(fixture.files.write("payload-crc.edb", bytes)).load(), std::runtime_error);
  bytes.resize(bytes.size() - 1);
  EXPECT_THROW(BinaryV3Reader(fixture.files.write("truncated.edb", bytes)).load(), std::runtime_error);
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

TEST(BinaryV3ArchiveTest, OptionalChunkAndLargerMinorStride)
{
  Fixture fixture;
  const auto file = fixture.save();
  BinaryV3Reader reader(file);
  auto chunks = reader.load();
  const auto it = std::find_if(chunks.begin(), chunks.end(), [](const auto& chunk) {
    return chunk.entry.chunk_type == static_cast<uint32_t>(kOverviewTilesPod);
  });
  ASSERT_NE(it, chunks.end());
  const detail::ChunkView view(it->bytes);
  auto header = view.at<OverviewHeader>();
  const auto tiles = view.table<OverviewTilePod>(header.records);
  ASSERT_FALSE(tiles.empty());
  header.records.stride += 8;
  it->bytes.resize(header.records.offset + uint64_t{header.records.count} * header.records.stride);
  std::memcpy(it->bytes.data(), &header, sizeof(header));
  for (std::size_t i = 0; i < tiles.size(); ++i) {
    std::memcpy(it->bytes.data() + header.records.offset + i * header.records.stride, &tiles[i], sizeof(OverviewTilePod));
  }
  it->entry.schema_minor = 1;
  it->entry.record_stride = header.records.stride;
  chunks.push_back({{.chunk_type = 0x8888, .schema_major = 99, .flags = kOptional}, {'X'}});
  const auto write = [&] {
    BinaryV3Writer::write(file, BinaryDomainKind::kBundle, chunks, {BinaryCodec::kNone},
                         reader.header().dep_tech_hash, reader.header().dep_lib_hash);
  };
  write();
  EXPECT_EQ(BinaryV3Reader(file).load().size(), chunks.size() - 1);
  const auto restored = BinaryV3Archive::load(file);
  EXPECT_GT(restored->design().geometryOverview().cachedTileCount(), 0);
  chunks.back().entry.flags = 0;
  write();
  EXPECT_THROW(static_cast<void>(BinaryV3Reader(file)), std::runtime_error);
}

TEST(BinaryV3ArchiveTest, Ics55V2GcdRoundTrip)
{
  if (!test::hasGcdFixture()) GTEST_SKIP() << "ICS55 v2 gcd DEF and PDK are unavailable";
  test::TemporaryDirectory files;
  const auto def = files.path("gcd.def");
  test::gunzipGcd(def);
  ChipSession source;
  test::importLefDef(source, test::gcdLefs(), def);
  test::reportV3RoundTrip("gcd-ics55-v2", source, def, files);
}

}  // namespace
}  // namespace eccdb::binary_v3
