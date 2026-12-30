// SPDX-License-Identifier: MulanPSL-2.0
#include <gtest/gtest.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <functional>
#include <initializer_list>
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
#include "geometry/PhysicalDesignService.h"

namespace eccdb {
namespace {

using XY = std::pair<int32_t, int32_t>;
using Polygon = std::tuple<uint32_t, uint32_t, std::vector<XY>>;
using Polygons = std::multiset<Polygon>;

void canonicalize(std::vector<XY>& points)
{
  std::rotate(points.begin(), std::min_element(points.begin(), points.end()), points.end());
  auto reversed = points;
  std::reverse(reversed.begin() + 1, reversed.end());
  if (reversed < points)
    points = std::move(reversed);
}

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
        canonicalize(points);
        result.emplace(layer, datatype, std::move(points));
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

void expectGdsExportFailureBeforeWriting(const std::vector<std::filesystem::path>& lefs, const std::filesystem::path& def,
                                         const GdsDesignExportOptions& options, std::string_view expected_error = {})
{
  SCOPED_TRACE(def.string());
  const auto database = Database::open({.input = LefDefInput{lefs, def}});
  const auto& context = database.context();
  const GdsDesignExporter exporter(*context.technology(), *context.library(), context.design());
  std::ostringstream stream;
  try {
    exporter.write(stream, options);
    ADD_FAILURE() << "Expected std::runtime_error";
  } catch (const std::runtime_error& error) {
    EXPECT_TRUE(std::string_view(error.what()).starts_with(expected_error)) << error.what();
  }
  EXPECT_TRUE(stream.str().empty());
}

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
}

TEST(GdsDesignExporterTest, VirtualJumpsEmitNoMetalAndIncompleteSubnetsCannotOverwriteGds)
{
  test::TemporaryDirectory files;
  const std::vector lefs{files.write("cells.lef", test::kRoutedLef)};
  const GdsDesignExportOptions options{.layer_map = files.write("layers.layermap", test::kLayerMap)};
  const auto fixture = [&](const std::string& route) {
    std::string def = test::kRoutedDef;
    const auto offset = def.find("+ ROUTED M1 (");
    def.replace(offset, def.find(';', offset) - offset, route);
    return files.write("route.def", def);
  };
  const auto reference = exportGds(lefs, fixture("+ ROUTED M1 ( 500 800 ) ( 1500 800 ) "), options);
  const auto jumped = fixture("+ SUBNET branch ROUTED M1 ( 10 10 ) VIRTUAL ( 30 60 ) VIRTUAL ( 500 800 ) ( 1500 800 ) ");
  expectParity(exportGds(lefs, jumped, options).flattened("top"), reference.flattened("top"));

  const auto incomplete = fixture("+ SUBNET branch ROUTED M1 ( 10 10 ) ( 30 60 ) ");
  auto db = Database::open({.input = LefDefInput{lefs, incomplete}});
  const auto& context = db.context();
  GdsDesignExporter exporter(*context.technology(), *context.library(), context.design());
  const auto output = files.write("existing.gds", "previous");
  EXPECT_THROW(exporter.write(output, options), std::runtime_error);
  EXPECT_EQ(test::read(output), "previous");
  std::ostringstream stream;
  EXPECT_THROW(exporter.write(stream, options), std::runtime_error);
  EXPECT_TRUE(stream.str().empty());
}

TEST(GdsDesignExporterTest, ReusesAbstractMasterAcrossOrientations)
{
  test::TemporaryDirectory temporary;
  std::string lef = test::kRoutedLef;
  lef.replace(lef.find("ORIGIN 0 0"), std::string_view("ORIGIN 0 0").size(), "ORIGIN 0.37 -0.21");
  lef.insert(lef.find("  END\n END A"), "   VIA 0.4 0.6 V12 ;\n");
  lef.insert(lef.find(" END\nEND INVX1"), "  POLYGON 0.1 0.6 0.3 0.6 0.2 0.9 ;\n  VIA 0.2 0.8 V12 ;\n");
  const auto def = temporary.write("orientations.def", R"(VERSION 5.8 ;
DESIGN top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 30000 4000 ) ;
COMPONENTS 9 ;
- i0 INVX1 + PLACED ( 1000 1000 ) N ;
- i1 INVX1 + PLACED ( 4000 1000 ) S ;
- i2 INVX1 + PLACED ( 7000 1000 ) E ;
- i3 INVX1 + PLACED ( 10000 1000 ) W ;
- i4 INVX1 + PLACED ( 13000 1000 ) FN ;
- i5 INVX1 + PLACED ( 16000 1000 ) FS ;
- i6 INVX1 + PLACED ( 19000 1000 ) FE ;
- i7 INVX1 + PLACED ( 22000 1000 ) FW ;
- i8 INVX1 + UNPLACED ;
END COMPONENTS
END DESIGN
)");
  const auto database = Database::open({.input = LefDefInput{{temporary.write("tech.lef", lef)}, def}});
  const auto& context = database.context();
  const PhysicalDesignService physical(context);
  std::ostringstream stream;
  GdsDesignExporter(*context.technology(), *context.library(), context.design()).write(stream);
  const Layout gds(stream.str());
  ASSERT_EQ(gds.cells.size(), 2);
  const auto& top = gds.cells.at("top");
  EXPECT_EQ(top.polygons.size(), 1);
  ASSERT_EQ(top.references.size(), 8);
  EXPECT_TRUE(std::ranges::all_of(top.references, [](const auto& ref) { return ref.cell == "Master_INVX1"; }));
  EXPECT_EQ(gds.cells.at("Master_INVX1").polygons.size(), 11);

  // Compare with the flat export's placement and via expansion queries.
  Polygons expected;
  const auto add_rectangle = [&](uint32_t layer, uint32_t datatype, Rect rect) {
    expected.emplace(layer, datatype,
                     std::vector<XY>{{rect.ll_x, rect.ll_y}, {rect.ll_x, rect.ur_y}, {rect.ur_x, rect.ur_y}, {rect.ur_x, rect.ll_y}});
  };
  const PhysicalGeometryVisitor shapes{
      .rectangle = [&](const PhysicalLayerRect& shape) { add_rectangle(physical.layerPosition(shape.layer).value(), 0, shape.rectangle); },
      .polygon =
          [&](const PhysicalLayerPolygon& shape) {
            std::vector<XY> points;
            for (const auto point : shape.points)
              points.emplace_back(point.x, point.y);
            canonicalize(points);
            expected.emplace(physical.layerPosition(shape.layer).value(), 0, std::move(points));
          },
      .via = {}};
  auto geometry = shapes;
  geometry.via
      = [&](const PhysicalViaPlacement& via) { physical.forEachTechViaGeometry(via.tech_via, via.origin, via.orientation, shapes); };
  add_rectangle(0, 2, physical.dieBounds());
  physical.forEachInstance([&](DesignInstanceId id, const DesignInstance& instance, auto terms) {
    if (!physical.isPlaced(id))
      return;
    const auto& master = physical.master(instance.master);
    EXPECT_NE(master.origin_x, 0);
    EXPECT_NE(master.origin_y, 0);
    const auto origin = physical.placeInstanceMasterPoint(id, {});
    const auto opposite
        = physical.placeInstanceMasterPoint(id, {gds_detail::coordinate(master.width), gds_detail::coordinate(master.height)});
    add_rectangle(0, 0, Rect{origin.x, origin.y, opposite.x, opposite.y}.normalized());
    for (const auto term : terms)
      physical.forEachPlacedInstancePinGeometry(term, geometry);
    physical.forEachPlacedMasterObstructionGeometry(id, geometry);
  });
  expectParity(gds.flattened("top"), expected);
}

TEST(GdsDesignExporterTest, ExportsBlockagesSlotsLayerAndViaFills)
{
  test::TemporaryDirectory temporary;
  const std::vector lefs{temporary.write("tech.lef", test::kRoutedLef)};
  const auto map = temporary.write("layers.layermap", std::string(test::kLayerMap) + "V1 VIA 91 6\nV1 VIAFILL 91 9\n");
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
  EXPECT_EQ(actual.count({91, 6, {{1080, 1180}, {1080, 1220}, {1120, 1220}, {1120, 1180}}}), 1);
  EXPECT_EQ(actual.count({91, 9, {{180, 280}, {180, 320}, {220, 320}, {220, 280}}}), 1);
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
    writer.aref("internal", {40, 60}, {80, 60}, {40, 80}, 2, 1);
    writer.endStructure();
    writer.beginStructure("internal");
    writer.boundary(17, 3, std::array{ecc::gds::Point{0, 0}, ecc::gds::Point{10, 0}, ecc::gds::Point{10, 10}, ecc::gds::Point{0, 10}});
    writer.sref("A", {});
    writer.sref("B", {});
    writer.endStructure();
    for (const auto* name : {"A", "B"}) {
      writer.beginStructure(name);
      writer.sref("C", {});
      writer.endStructure();
    }
    writer.beginStructure("C");
    writer.endStructure();
    writer.beginStructure("UNUSED_CELL");
    writer.sref("UNUSED_CHILD", {});
    writer.endStructure();
    writer.beginStructure("UNUSED_CHILD");
    writer.sref("UNUSED_CELL", {});
    writer.sref("UNLOADED_MACRO", {});
    writer.endStructure();
    writer.finish();
  }
  const auto gds = exportGds(lefs, def, {.layer_map = mapping, .lib_gds_paths = {library}});
  ASSERT_EQ(gds.cells.size(), 6);
  EXPECT_TRUE(gds.cells.contains("C"));
  EXPECT_EQ(gds.cells.at("INVX1").references.size(), 2);
  for (const auto* name : {"A", "B"}) {
    const auto& references = gds.cells.at(name).references;
    ASSERT_EQ(references.size(), 1);
    EXPECT_EQ(references.front().cell, "C");
  }
  const auto& top = gds.cells.at("top");
  ASSERT_EQ(top.references.size(), 1);
  EXPECT_EQ(top.references.front().cell, "INVX1");
  const auto flattened = gds.flattened("top");
  EXPECT_EQ(flattened.count({17, 3, {{1940, 1060}, {1940, 1080}, {1960, 1080}, {1960, 1060}}}), 1);
  EXPECT_EQ(flattened.count({17, 3, {{1860, 1120}, {1860, 1140}, {1880, 1140}, {1880, 1120}}}), 1);
  EXPECT_THROW(exportGds(lefs, def, {.layer_map = mapping, .lib_gds_paths = {library, library}}), std::runtime_error);
}

TEST(GdsDesignExporterTest, ExportsEveryViaArrayOriginWithNegativeAndPositiveSteps)
{
  test::TemporaryDirectory temporary;
  const std::vector lefs{temporary.write("tech.lef", test::kRoutedLef)};
  const auto mapping = temporary.write("layers.layermap", test::kLayerMap);
  auto source = std::string(test::kRoutedDef);
  const std::string anchor = "( 5500 800 )";
  const auto position = source.find(anchor);
  ASSERT_NE(position, std::string::npos);
  source.insert(position + anchor.size(), " V12 W DO 2 BY 2 STEP -200 300");
  const auto layout = exportGds(lefs, temporary.write("array.def", source), {.layer_map = mapping});
  const auto polygons = layout.flattened("top");
  for (const auto [x, y] : std::array<XY, 4>{{{5500, 800}, {5300, 800}, {5500, 1100}, {5300, 1100}}}) {
    const auto rectangle = [&](uint32_t layer, int half) -> Polygon {
      return {layer, 1, {{x - half, y - half}, {x - half, y + half}, {x + half, y + half}, {x + half, y - half}}};
    };
    EXPECT_EQ(polygons.count(rectangle(81, 40)), 1u);
    EXPECT_EQ(polygons.count(rectangle(91, 20)), 1u);
    EXPECT_EQ(polygons.count(rectangle(82, 50)), 1u);
  }
}

TEST(GdsDesignExporterTest, RejectsUnresolvedAndCyclicReachableLibraryReferencesBeforeWriting)
{
  test::TemporaryDirectory temporary;
  const std::vector lefs{temporary.write("tech.lef", test::kRoutedLef)};
  const auto def = temporary.write("source.def", test::kRoutedDef);
  const auto library = temporary.path("library.gds");
  const auto write_library = [&](std::string_view reference) {
    std::ofstream stream(library, std::ios::binary);
    ecc::gds::GdsWriter writer(stream, "macros", 0.001, 1e-9, {});
    writer.beginStructure("INVX1");
    writer.sref("A", {});
    writer.endStructure();
    writer.beginStructure("A");
    writer.aref(reference, {}, {20, 0}, {0, 10}, 2, 1);
    writer.endStructure();
    writer.beginStructure("B");
    writer.sref("A", {});
    writer.endStructure();
    writer.finish();
  };
  const GdsDesignExportOptions options{.layer_map = {}, .lib_gds_paths = {library}};
  write_library("missing");
  expectGdsExportFailureBeforeWriting(lefs, def, options, "unresolved GDSII library reference: missing");
  write_library("B");
  expectGdsExportFailureBeforeWriting(lefs, def, options, "cyclic GDSII library reference: A");
  write_library("A");
  expectGdsExportFailureBeforeWriting(lefs, def, options, "cyclic GDSII library reference: A");
}

TEST(GdsDesignExporterTest, ChecksAbstractMasterNamesAgainstEmittedStructures)
{
  test::TemporaryDirectory temporary;
  std::string lef = test::kRoutedLef;
  lef.insert(lef.find("END LIBRARY"), "MACRO FILLER\n CLASS CORE ;\n SIZE 1 BY 2 ;\nEND FILLER\n");
  const std::vector lefs{temporary.write("tech.lef", lef)};
  std::string def = test::kRoutedDef;
  def.replace(def.find("COMPONENTS 1"), std::string_view("COMPONENTS 1").size(), "COMPONENTS 2");
  def.insert(def.find("END COMPONENTS"), "- filler FILLER + PLACED ( 3000 1000 ) N ;\n");
  const auto input = temporary.write("source.def", def);
  const auto library = temporary.path("library.gds");
  const auto write_library = [&](bool reference_abstract_name) {
    std::ofstream stream(library, std::ios::binary);
    ecc::gds::GdsWriter writer(stream, "macros", 0.001, 1e-9, {});
    writer.beginStructure("FILLER");
    if (reference_abstract_name)
      writer.sref("Master_INVX1", {});
    writer.endStructure();
    writer.beginStructure("Master_INVX1");
    writer.endStructure();
    writer.finish();
  };
  const GdsDesignExportOptions options{.layer_map = {}, .lib_gds_paths = {library}};
  write_library(false);
  const auto gds = exportGds(lefs, input, options);
  EXPECT_EQ(gds.cells.at("Master_INVX1").polygons.size(), 4);
  EXPECT_TRUE(gds.cells.contains("FILLER"));
  write_library(true);
  expectGdsExportFailureBeforeWriting(lefs, input, options);

  def.replace(def.find("DESIGN top"), std::string_view("DESIGN top").size(), "DESIGN Master_INVX1");
  expectGdsExportFailureBeforeWriting(lefs, temporary.write("collision.def", def), {});
}

TEST(GdsDesignExporterTest, ReportsAbstractMastersForPartialLibraryCoverage)
{
  test::TemporaryDirectory temporary;
  std::string lef = test::kRoutedLef;
  for (const std::string name : {"ZZ", "AA", "UNPLACED"}) {
    lef.insert(lef.find("END LIBRARY"), "MACRO " + name + "\n CLASS CORE ;\n SIZE 1 BY 2 ;\nEND " + name + "\n");
  }
  std::string def = test::kRoutedDef;
  def.replace(def.find("COMPONENTS 1"), std::string_view("COMPONENTS 1").size(), "COMPONENTS 5");
  def.insert(def.find("END COMPONENTS"),
             "- z ZZ + PLACED ( 3000 1000 ) N ;\n"
             "- a1 AA + PLACED ( 4000 1000 ) N ;\n"
             "- a2 AA + PLACED ( 5000 1000 ) N ;\n"
             "- unplaced UNPLACED + UNPLACED ;\n");
  const auto database = Database::open({.input = LefDefInput{{temporary.write("tech.lef", lef)}, temporary.write("source.def", def)}});
  const auto& context = database.context();
  const GdsDesignExporter exporter(*context.technology(), *context.library(), context.design());
  const auto library = temporary.path("library.gds");
  const auto write_library = [&](std::initializer_list<const char*> cells) {
    std::ofstream stream(library, std::ios::binary);
    ecc::gds::GdsWriter writer(stream, "macros", 0.001, 1e-9, {});
    for (const auto* name : cells) {
      writer.beginStructure(name);
      writer.endStructure();
    }
    writer.finish();
  };
  const GdsDesignExportOptions options{.lib_gds_paths = {library}};
  GdsDesignExportReport report{{"stale"}};
  write_library({"INVX1"});
  std::ostringstream stream;
  std::vector<std::string> merged;
  exporter.write(stream, options, &report, &merged);
  EXPECT_EQ(merged, (std::vector<std::string>{"INVX1"}));
  EXPECT_EQ(report.abstract_masters, (std::vector<std::string>{"AA", "ZZ"}));

  const auto output = temporary.path("output.gds");
  write_library({"INVX1", "ZZ", "AA"});
  exporter.write(output, options, &report);
  EXPECT_TRUE(report.abstract_masters.empty());

  report.abstract_masters = {"stale"};
  EXPECT_THROW(exporter.write(temporary.path("missing") / "out.gds", options, &report), std::invalid_argument);
  EXPECT_TRUE(report.abstract_masters.empty());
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
}

}  // namespace
}  // namespace eccdb
