// SPDX-License-Identifier: MulanPSL-2.0
#include <gtest/gtest.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <functional>
#include <map>
#include <memory>
#include <numbers>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>

#include "../def/RoutedDefFixture.h"
#include "GdsWriter.h"
#include "database/Database.h"
#include "gds/GdsDesignExporter.h"
#include "gds/GdsLibrary.h"

#ifdef WP06B2_LEGACY_GDS
#include "builder.h"
#endif

namespace eccdb {
namespace {

using XY = std::pair<int32_t, int32_t>;
using Polygon = std::tuple<uint32_t, uint32_t, std::vector<XY>>;
using Polygons = std::multiset<Polygon>;

struct Reference
{
  std::string cell;
  std::vector<XY> points;
  uint32_t columns = 1;
  uint32_t rows = 1;
  bool reflect = false;
  double angle = 0;
  double magnification = 1;
};

struct Cell
{
  std::vector<Polygon> polygons;
  std::vector<Reference> references;
};

struct Layout
{
  explicit Layout(std::string_view bytes)
  {
    using gds_detail::bigEndian;
    using gds_detail::real8;
    if (bytes.size() < 6 || bigEndian(bytes.substr(0, 4)) != 0x00060002) {
      throw std::runtime_error("missing GDSII HEADER");
    }
    Cell* cell = nullptr;
    std::optional<Reference> reference;
    bool boundary = false;
    uint32_t layer = 0, datatype = 0;
    bool ended = false;
    std::vector<XY> xy;
    while (!bytes.empty()) {
      if (bytes.size() < 4)
        throw std::runtime_error("truncated GDSII record");
      const auto size = bigEndian(bytes.substr(0, 2));
      const auto type = bigEndian(bytes.substr(2, 2));
      if (size < 4 || size % 2 != 0 || size > bytes.size())
        throw std::runtime_error("invalid GDSII record length");
      const auto data = bytes.substr(4, size - 4);
      bytes.remove_prefix(size);
      auto name = data;
      if (!name.empty() && name.back() == '\0')
        name.remove_suffix(1);
      switch (type) {
        case 0x0305:
          if (data.size() != 16)
            throw std::runtime_error("invalid GDSII UNITS");
          meters = real8(data.substr(8));
          break;
        case 0x0400:
          if (cell || reference || boundary || !std::ranges::all_of(bytes, [](char byte) { return byte == 0; })) {
            throw std::runtime_error("misplaced GDSII ENDLIB");
          }
          bytes = {};
          ended = true;
          break;
        case 0x0606:
          if (cell || cells.contains(std::string(name)))
            throw std::runtime_error("duplicate GDSII structure");
          cell = &cells[std::string(name)];
          break;
        case 0x0700:
          if (!cell || reference || boundary)
            throw std::runtime_error("misplaced GDSII ENDSTR");
          cell = nullptr;
          break;
        case 0x0800:
          boundary = true;
          break;
        case 0x0a00:
        case 0x0b00:
          reference.emplace();
          break;
        case 0x0d02:
          layer = bigEndian(data);
          break;
        case 0x0e02:
          datatype = bigEndian(data);
          break;
        case 0x1003:
          if (data.size() % 8 != 0)
            throw std::runtime_error("invalid GDSII XY");
          xy.clear();
          for (std::size_t i = 0; i < data.size(); i += 8) {
            xy.emplace_back(std::bit_cast<int32_t>(bigEndian(data.substr(i, 4))), std::bit_cast<int32_t>(bigEndian(data.substr(i + 4, 4))));
          }
          break;
        case 0x1100:
          if (!cell)
            throw std::runtime_error("GDSII element outside structure");
          if (boundary) {
            if (xy.size() < 4 || xy.front() != xy.back())
              throw std::runtime_error("open GDSII BOUNDARY");
            xy.pop_back();
            cell->polygons.emplace_back(layer, datatype, std::move(xy));
            boundary = false;
          }
          if (reference) {
            reference->points = std::move(xy);
            if (reference->cell.empty() || (reference->points.size() != 1 && reference->points.size() != 3)) {
              throw std::runtime_error("invalid GDSII reference");
            }
            cell->references.push_back(std::move(*reference));
            reference.reset();
          }
          break;
        case 0x1206:
          reference.value().cell = name;
          break;
        case 0x1302:
          reference.value().columns = bigEndian(data.substr(0, 2));
          reference.value().rows = bigEndian(data.substr(2, 2));
          break;
        case 0x1a01:
          if (reference)
            reference->reflect = (bigEndian(data) & 0x8000) != 0;
          break;
        case 0x1b05:
          if (reference)
            reference->magnification = real8(data);
          break;
        case 0x1c05:
          if (reference)
            reference->angle = real8(data);
          break;
        default:
          break;
      }
    }
    if (!ended || !(meters > 0))
      throw std::runtime_error("incomplete GDSII library");
  }

  Polygons flattened(const std::string& top) const
  {
    Polygons result;
    std::set<std::string> active;
    const auto visit = [&](auto&& self, const std::string& name, const std::function<XY(XY)>& transform) -> void {
      if (!active.insert(name).second)
        throw std::runtime_error("cyclic GDSII structure references");
      const auto& cell = cells.at(name);
      for (const auto& [layer, datatype, source] : cell.polygons) {
        auto points = source;
        for (auto& point : points)
          point = transform(point);
        // Canonicalize start vertex and traversal direction.
        std::rotate(points.begin(), std::min_element(points.begin(), points.end()), points.end());
        auto reversed = points;
        std::reverse(reversed.begin() + 1, reversed.end());
        result.emplace(layer, datatype, std::min(points, reversed));
      }
      for (const auto& ref : cell.references) {
        const auto [x, y] = ref.points.front();
        const auto [cx, cy] = ref.points.size() == 3 ? ref.points[1] : ref.points.front();
        const auto [rx, ry] = ref.points.size() == 3 ? ref.points[2] : ref.points.front();
        const auto angle = ref.angle * std::numbers::pi / 180;
        for (uint32_t row = 0; row < ref.rows; ++row) {
          for (uint32_t col = 0; col < ref.columns; ++col) {
            self(self, ref.cell, [&](XY point) {
              const auto [px, py] = point;
              const auto delta_x = col * (static_cast<double>(cx) - x) / ref.columns + row * (static_cast<double>(rx) - x) / ref.rows;
              const auto delta_y = col * (static_cast<double>(cy) - y) / ref.columns + row * (static_cast<double>(ry) - y) / ref.rows;
              const double sx = px * ref.magnification;
              const double sy = py * ref.magnification * (ref.reflect ? -1 : 1);
              return transform({gds_detail::coordinate(x + delta_x + sx * std::cos(angle) - sy * std::sin(angle)),
                                gds_detail::coordinate(y + delta_y + sx * std::sin(angle) + sy * std::cos(angle))});
            });
          }
        }
      }
      active.erase(name);
    };
    visit(visit, top, [](XY point) { return point; });
    return result;
  }

  double meters = 0;
  std::map<std::string, Cell> cells;
};

std::filesystem::path unzipDef(const std::filesystem::path& compressed, const std::filesystem::path& plain)
{
  auto input = std::unique_ptr<gzFile_s, decltype(&gzclose)>(gzopen(compressed.c_str(), "rb"), gzclose);
  if (!input)
    throw std::runtime_error("cannot open compressed DEF");
  std::ofstream stream(plain, std::ios::binary);
  std::array<char, 16384> buffer;
  int count;
  while ((count = gzread(input.get(), buffer.data(), buffer.size())) > 0) {
    stream.write(buffer.data(), count);
  }
  stream.close();
  if (count < 0 || !stream)
    throw std::runtime_error("cannot unpack compressed DEF");
  return plain;
}

Layout exportGds(const std::vector<std::filesystem::path>& lefs, const std::filesystem::path& def, const GdsDesignExportOptions& options)
{
  auto database = Database::open({.input = LefDefInput{lefs, def}});
  const auto& context = database.context();
  std::ostringstream stream;
  GdsDesignExporter(*context.technology(), *context.library(), context.design()).write(stream, options);
  return Layout(stream.str());
}

#ifdef WP06B2_LEGACY_GDS
Layout legacyGds(const test::TemporaryDirectory& temporary, const std::vector<std::filesystem::path>& lefs,
                 const std::filesystem::path& def, const std::filesystem::path& layer_map)
{
  idb::IdbBuilder builder;
  std::vector<std::string> paths;
  for (const auto& lef : lefs)
    paths.push_back(lef.string());
  if (!builder.buildLef(paths))
    throw std::runtime_error("legacy LEF load failed");
  if (!(def.extension() == ".gz" ? builder.buildDefGzip(def.string()) : builder.buildDef(def.string()))) {
    throw std::runtime_error("legacy DEF load failed");
  }
  const auto out = temporary.path("legacy.gds");
  if (!builder.saveGDSII(out.string(), layer_map.string()))
    throw std::runtime_error("legacy stream export failed");
  return Layout(test::read(out));
}
#endif

void expectParity(const Polygons& actual, const Polygons& legacy)
{
  std::vector<Polygon> extra, missing;
  std::ranges::set_difference(actual, legacy, std::back_inserter(extra));
  std::ranges::set_difference(legacy, actual, std::back_inserter(missing));
  EXPECT_TRUE(extra.empty()) << extra.size() << " extra polygons. First " << (extra.empty() ? "" : testing::PrintToString(extra.front()));
  EXPECT_TRUE(missing.empty()) << missing.size() << " missing polygons. First "
                               << (missing.empty() ? "" : testing::PrintToString(missing.front()));
}

TEST(GdsDesignExporterTest, RoutedGeometryAndBinaryRecords)
{
  test::TemporaryDirectory temporary;
  const std::vector lefs{temporary.write("tech.lef", test::kRoutedLef)};
  const auto def = temporary.write("source.def", test::kRoutedDef);
  const auto mapping = temporary.write("layers.layermap", test::kLayerMap);
  const auto gds = exportGds(lefs, def, {.layer_map = mapping});
  EXPECT_DOUBLE_EQ(gds.meters, 1e-9);
  const auto rect = [](uint32_t layer, uint32_t type, int x0, int y0, int x1, int y1) -> Polygon {
    return {layer, type, {{x0, y0}, {x0, y1}, {x1, y1}, {x1, y0}}};
  };
  const Polygons expected{rect(127, 1, 0, 0, 6000, 4000),      rect(127, 1, 1000, 1000, 2000, 3000), rect(81, 1, 1700, 1200, 1900, 1400),
                          rect(82, 1, 1200, 2200, 1400, 2400), rect(81, 1, 1100, 1500, 1500, 2900),  rect(81, 1, 50, 1150, 150, 1250),
                          rect(81, 1, 200, 700, 5500, 900),    rect(81, 7, 100, 1150, 1150, 1250),   rect(81, 1, 1060, 1160, 1140, 1240),
                          rect(91, 1, 1080, 1180, 1120, 1220), rect(82, 1, 1050, 1150, 1150, 1250),  rect(82, 1, 1040, 1140, 1160, 2110),
                          rect(82, 1, 1030, 1980, 1180, 2135)};
  const auto actual = gds.flattened("top");
  RecordProperty("polygon_count", std::to_string(actual.size()));
  expectParity(actual, expected);
#ifdef WP06B2_LEGACY_GDS
  expectParity(actual, legacyGds(temporary, lefs, def, mapping).flattened("top"));
#endif
}

TEST(GdsDesignExporterTest, ExportsBlockagesSlotsLayerAndViaFills)
{
  test::TemporaryDirectory temporary;
  const std::vector lefs{temporary.write("tech.lef", test::kRoutedLef)};
  const auto map = temporary.write("layers.layermap", test::kLayerMap);
  auto source = std::string(test::kRoutedDef);
  source.insert(source.find("SPECIALNETS"), R"(BLOCKAGES 1 ;
- LAYER M1 RECT ( 10 20 ) ( 30 40 ) ;
END BLOCKAGES
SLOTS 1 ;
- LAYER M1 POLYGON ( 10 60 ) ( 30 60 ) ( 30 80 ) ( 10 80 ) ;
END SLOTS
FILLS 2 ;
- LAYER M1 RECT ( 30 90 ) ( 60 120 )
  POLYGON ( 10 140 ) ( 30 140 ) ( 30 160 ) ( 10 160 ) ;
- VIA V12 ( 200 300 ) ;
END FILLS
)");
  const auto gds = exportGds(lefs, temporary.write("filled.def", source), {.layer_map = map});
  const auto actual = gds.flattened("top");
  EXPECT_EQ(actual.count({81, 1, {{10, 20}, {10, 40}, {30, 40}, {30, 20}}}), 1);
  EXPECT_EQ(actual.count({81, 8, {{10, 60}, {10, 80}, {30, 80}, {30, 60}}}), 1);
  EXPECT_EQ(actual.count({81, 1, {{30, 90}, {30, 120}, {60, 120}, {60, 90}}}), 1);
  EXPECT_EQ(actual.count({81, 1, {{10, 140}, {10, 160}, {30, 160}, {30, 140}}}), 1);
  EXPECT_EQ(actual.count({91, 1, {{180, 280}, {180, 320}, {220, 320}, {220, 280}}}), 1);
}

TEST(GdsDesignExporterTest, MergesLibraryCellsAndScalesTheirCoordinates)
{
  test::TemporaryDirectory temporary;
  const std::vector lefs{temporary.write("tech.lef", test::kRoutedLef)};
  const auto mapping = temporary.write("layers.layermap", test::kLayerMap);
  const auto def = temporary.write("source.def", test::kRoutedDef);
  const auto library = temporary.path("library.gds");
  {
    std::ofstream stream(library, std::ios::binary);
    ecc::gds::GdsWriter writer(stream, "macros", 0.002, 2e-9, {});
    writer.beginStructure("INVX1");
    writer.sref("internal", {20, 30});
    writer.endStructure();
    writer.beginStructure("internal");
    writer.boundary(17, 3, std::array{ecc::gds::Point{0, 0}, ecc::gds::Point{10, 0}, ecc::gds::Point{10, 10}, ecc::gds::Point{0, 10}});
    writer.endStructure();
    writer.finish();
  }
  const auto gds = exportGds(lefs, def, {.layer_map = mapping, .lib_gds_paths = {library}});
  const auto& top = gds.cells.at("top");
  ASSERT_EQ(top.references.size(), 1);
  EXPECT_EQ(top.references.front().cell, "INVX1");
  EXPECT_EQ(gds.flattened("top").count({17, 3, {{1940, 1060}, {1940, 1080}, {1960, 1080}, {1960, 1060}}}), 1);
  EXPECT_THROW(exportGds(lefs, def, {.layer_map = mapping, .lib_gds_paths = {library, library}}), std::runtime_error);
}

TEST(GdsDesignExporterTest, Ics55V2Gcd)
{
  const auto lefs = test::gcdLefs();
  const auto map = test::kIcsRoot / "techfile/icsprout55.layermap";
  if (!std::filesystem::exists(test::kGcdDef) || !std::filesystem::exists(map)
      || !std::ranges::all_of(lefs, [](const auto& path) { return std::filesystem::exists(path); })) {
    GTEST_SKIP() << "ICS55 v2 routed gcd and LEFs are unavailable";
  }

  test::TemporaryDirectory temporary;
  const auto def = unzipDef(test::kGcdDef, temporary.path("gcd.def"));
  const auto actual = exportGds(lefs, def, {.layer_map = map}).flattened("gcd");
  EXPECT_GT(actual.size(), 1000);
  RecordProperty("polygon_count", std::to_string(actual.size()));
#ifdef WP06B2_LEGACY_GDS
  expectParity(actual, legacyGds(temporary, lefs, def, map).flattened("gcd"));
#endif
}

}  // namespace
}  // namespace eccdb
