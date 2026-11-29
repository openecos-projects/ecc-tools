// SPDX-License-Identifier: MulanPSL-2.0

#include <gtest/gtest.h>

#include <array>
#include <fstream>
#include <map>

#include "GeometrySnapshotSchema.h"
#include "RoutedDefFixture.h"
#include "geometry/PhysicalDesignService.h"
#include "legacy_view/EccdbLegacyViewExporter.h"
#include "session/ChipSession.h"
#include "session/ClockTreePack.h"
#include "session/SignoffDrcPack.h"

#ifdef ECCDB_LEGACY_VIEW_HAS_LEF_DEF
#include "BinaryV3BenchmarkSupport.h"
#endif

namespace eccdb {
namespace {

using ecc::geometry::GeometryFileHeader;
using ecc::geometry::GeometryFileKind;

std::map<std::string, std::string> readManifest(const std::filesystem::path& path)
{
  std::map<std::string, std::string> result;
  std::ifstream input(path);
  for (std::string line; std::getline(input, line);) {
    const auto separator = line.find('=');
    EXPECT_NE(separator, std::string::npos);
    result.emplace(line.substr(0, separator), line.substr(separator + 1));
  }
  return result;
}

void expectSnapshot(const std::filesystem::path& path, const PhysicalDesignService& design)
{
  const auto manifest = readManifest(path);
  ASSERT_EQ(manifest.at("schema_version"), "1");
  EXPECT_EQ(manifest.at("dbu_per_micron"), std::to_string(design.databaseUnitsPerMicron()));
  const auto root = path.parent_path();
  const std::map<std::string, GeometryFileKind> binary_files{{"meta", GeometryFileKind::kMeta},
                                                             {"shapes", GeometryFileKind::kShapes},
                                                             {"owners", GeometryFileKind::kOwners},
                                                             {"payload", GeometryFileKind::kPayload},
                                                             {"name_index", GeometryFileKind::kNameIndex},
                                                             {"names", GeometryFileKind::kNames},
                                                             {"sidmap", GeometryFileKind::kSidMap},
                                                             {"view", GeometryFileKind::kView},
                                                             {"delta", GeometryFileKind::kDelta},
                                                             {"clock_tree_meta", GeometryFileKind::kClockTreeMeta},
                                                             {"clock_tree_nodes", GeometryFileKind::kClockTreeNodes},
                                                             {"clock_tree_edges", GeometryFileKind::kClockTreeEdges},
                                                             {"clock_tree_timing", GeometryFileKind::kClockTreeTiming},
                                                             {"clock_tree_strings", GeometryFileKind::kClockTreeStrings}};
  for (const auto& [key, kind] : binary_files) {
    SCOPED_TRACE(key);
    const auto file = root / manifest.at(key);
    GeometryFileHeader header;
    std::ifstream input(file, std::ios::binary);
    ASSERT_TRUE(input.read(reinterpret_cast<char*>(&header), sizeof(header)));
    EXPECT_EQ(header.magic, ecc::geometry::kGeometryFileMagic);
    EXPECT_EQ(header.schema_version, 1);
    EXPECT_EQ(header.file_kind, kind);
    EXPECT_EQ(std::filesystem::file_size(file), sizeof(header) + header.payload_size);
  }
  for (const auto key : {"layers", "sites", "masters", "vias", "grids", "connectivity", "nets", "buses", "groups", "drc"}) {
    EXPECT_GT(std::filesystem::file_size(root / manifest.at(key)), 0) << key;
  }
  const auto png = root / "thumbnail.png";
  ASSERT_GT(std::filesystem::file_size(png), 24);
  std::array<unsigned char, 24> bytes{};
  std::ifstream file(png, std::ios::binary);
  ASSERT_TRUE(file.read(reinterpret_cast<char*>(bytes.data()), bytes.size()));
  const std::array<unsigned char, 24> expected{137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 73, 72, 68, 82, 0, 0, 4, 0, 0, 0, 4, 0};
  EXPECT_EQ(bytes, expected);

  std::ifstream shapes(root / manifest.at("shapes"), std::ios::binary);
  std::ifstream owners(root / manifest.at("owners"), std::ios::binary);
  shapes.seekg(sizeof(GeometryFileHeader));
  bool found_die = false;
  bool found_core = false;
  bool found_wire = false;
  for (ecc::geometry::ShapeRecord record; shapes.read(reinterpret_cast<char*>(&record), sizeof(record));) {
    owners.seekg(sizeof(GeometryFileHeader) + record.owner_index * sizeof(ecc::geometry::OwnerRef));
    ecc::geometry::OwnerRef owner;
    ASSERT_TRUE(owners.read(reinterpret_cast<char*>(&owner), sizeof(owner)));
    using enum ecc::geometry::OwnerType;
    if (owner.type == kNetWireSegment)
      found_wire = true;
    if (owner.type == kDie || owner.type == kCore) {
      const auto box = owner.type == kDie ? design.dieBounds() : design.coreBounds();
      EXPECT_EQ((Rect{record.bbox.lx, record.bbox.ly, record.bbox.hx, record.bbox.hy}), box);
      if (owner.type == kDie)
        found_die = true;
      if (owner.type == kCore)
        found_core = true;
    }
  }
  EXPECT_TRUE(found_die);
  EXPECT_TRUE(found_core);
  EXPECT_TRUE(found_wire);
}

TEST(EccdbLegacyViewExporterTest, ExportsRoutedDesignAndPacks)
{
  test::TemporaryDirectory files;
  ChipSession session;
  auto& design = session.design();
  const auto layer = session.technology().createRoutingLayer({.name = "M1"}, {.width = 20});
  design.globalStorage().setInfo({.name = "routed", .database_units_per_micron = 1000});
  design.globalStorage().setDieArea({{{0, 0}, {5000, 4000}}});
  design.floorplanStorage().setCoreArea({{{100, 200}, {4900, 3800}}});
  const auto net = design.netlistStorage().createNet({.name = "clk", .use = DesignSignalUse::kClock});
  DesignWire wire{.net = net};
  design.routingStorage().appendShape(wire, {.layer = layer, .geometry = DesignRouteSegment{{{150, 200}}, {{250, 200}}}});
  static_cast<void>(design.routingStorage().createWire(std::move(wire)));
  auto drc = std::make_unique<SignoffDrcPack>();
  drc->violations.push_back({{10, 20, 30, 40}, session.symbols().intern("spacing"), session.symbols().intern("M1"), {0, -1}, 25});
  session.attachPack(std::move(drc));
  auto clock = std::make_unique<ClockTreePack>();
  clock->meta.dbu_per_micron = 1000;
  clock->meta.status = static_cast<uint16_t>(ClockTreeStatus::kTopologyOnly);
  clock->meta.clock_count = clock->meta.root_count = 1;
  clock->meta.node_count = 2;
  clock->meta.edge_count = 1;
  clock->meta.string_size = 3;
  clock->clocks.push_back({.root_node_count = 1, .node_count = 2, .edge_count = 1, .name_size = 3});
  clock->roots = {0};
  clock->nodes = {{.x = 150, .y = 200}, {.node_id = 1, .x = 250, .y = 200}};
  clock->edges = {{.from_node = 0, .to_node = 1, .kind = static_cast<uint8_t>(ClockEdgeKind::kNet)}};
  clock->strings = "clk";
  session.attachPack(std::move(clock));
  const auto output = files.path("view");
  const auto manifest = EccdbLegacyViewExporter::write(session, output);
  expectSnapshot(manifest, PhysicalDesignService(session.context()));
  const auto fields = readManifest(manifest);
  EXPECT_EQ(std::filesystem::file_size(output / fields.at("clock_tree_nodes")), sizeof(GeometryFileHeader) + 2 * sizeof(ClockNodeRecord));
  std::ifstream drc_input(output / fields.at("drc"));
  const std::string json{std::istreambuf_iterator<char>(drc_input), {}};
  EXPECT_NE(json.find("\"net\":[\"clk\",\"obs\"]"), std::string::npos);
  EXPECT_NE(json.find("\"required_size\":25"), std::string::npos);
}

TEST(EccdbLegacyViewExporterTest, RejectsMissingDie)
{
  ChipSession session;
  EXPECT_THROW(EccdbLegacyViewExporter::write(session, "unused"), std::invalid_argument);
}

#ifdef ECCDB_LEGACY_VIEW_HAS_LEF_DEF
TEST(EccdbLegacyViewExporterTest, ExportsIcs55Gcd)
{
  if (!test::hasGcdFixture())
    GTEST_SKIP() << "ICS55 v2 fixture unavailable";
  test::TemporaryDirectory files;
  const auto def = files.path("gcd.def");
  test::gunzipGcd(def);
  ChipSession session;
  test::importLefDef(session, test::gcdLefs(), def);
  const auto manifest = EccdbLegacyViewExporter::write(session, files.path("view"));
  expectSnapshot(manifest, PhysicalDesignService(session.context()));
  EXPECT_EQ(readManifest(manifest).at("design_name"), "gcd");
}
#endif

}  // namespace
}  // namespace eccdb
