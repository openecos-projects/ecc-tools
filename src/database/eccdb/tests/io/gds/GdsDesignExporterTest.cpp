// SPDX-License-Identifier: MulanPSL-2.0
#include <gtest/gtest.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <functional>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <numbers>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>

#include "../def/RoutedDefFixture.h"
#include "../../differential/And2Fixture.h"
#include "GcdFixture.h"
#include "GdsWriter.h"
#include "database/Database.h"
#include "gds/GdsDesignExporter.h"
#include "gds/GdsLibrary.h"
#include "geometry/PhysicalDesignService.h"
#include "session/ChipSession.h"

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
          user_units = real8(data.substr(0, 8));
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

  double user_units = 0;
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

std::string gdsRecord(uint16_t type, std::string_view payload = {})
{
  const auto size = payload.size() + 4;
  std::string bytes{static_cast<char>(size >> 8), static_cast<char>(size), static_cast<char>(type >> 8), static_cast<char>(type)};
  bytes += payload;
  return bytes;
}

std::string gdsInteger(int32_t value)
{
  const auto bits = std::bit_cast<uint32_t>(value);
  return {static_cast<char>(bits >> 24), static_cast<char>(bits >> 16), static_cast<char>(bits >> 8), static_cast<char>(bits)};
}

TEST(GdsDesignExporterTest, RoundsCoordinatesBeforeCheckingBothSignedLimits)
{
  using gds_detail::coordinate;
  EXPECT_EQ(coordinate(0.5), 1);
  EXPECT_EQ(coordinate(-0.5), -1);
  EXPECT_EQ(coordinate(INT32_MIN - 0.49), INT32_MIN);
  EXPECT_EQ(coordinate(INT32_MAX + 0.49), INT32_MAX);
  EXPECT_THROW(coordinate(INT32_MIN - 0.5), std::overflow_error);
  EXPECT_THROW(coordinate(INT32_MAX + 0.5), std::overflow_error);
  EXPECT_THROW(coordinate(std::numeric_limits<double>::quiet_NaN()), std::overflow_error);
  EXPECT_THROW(coordinate(std::numeric_limits<double>::infinity()), std::overflow_error);
}

TEST(GdsDesignExporterTest, RejectsMalformedRecordsBeforeWritingOrPublishingResults)
{
  test::TemporaryDirectory files;
  const LefDefInput input{{files.write("tech.lef", test::kRoutedLef)}, files.write("input.def", test::kRoutedDef)};
  const auto database = Database::open({.input = input});
  const auto& context = database.context();
  const GdsDesignExporter exporter(*context.technology(), *context.library(), context.design());
  const auto reject = [&](std::string_view reason, std::string_view bytes, std::string_view expected = "invalid GDSII library") {
    SCOPED_TRACE(reason);
    const GdsDesignExportOptions options{.lib_gds_paths = {files.write("malformed.gds", bytes)}};
    GdsDesignExportReport report{{"old"}};
    std::vector<std::string> merged{"old"};
    std::ostringstream output;
    try {
      exporter.write(output, options, &report, &merged);
      FAIL() << "accepted malformed library";
    } catch (const std::runtime_error& error) {
      EXPECT_TRUE(std::string_view(error.what()).starts_with(expected)) << error.what();
    }
    EXPECT_TRUE(output.str().empty());
    EXPECT_TRUE(report.abstract_masters.empty());
    EXPECT_TRUE(merged.empty());
  };
  std::ostringstream header;
  ecc::gds::GdsWriter writer(header, "cells", 0.001, 1e-9, {});
  const auto prefix = header.str();
  const auto begin = gdsRecord(0x0502, std::string(24, '\0'));
  const auto name = gdsRecord(0x0606, "CELL");
  const auto end = gdsRecord(0x0700);
  const auto finish = gdsRecord(0x0400);
  const auto structure = prefix + begin;
  reject("partial header", prefix + finish.substr(0, 3));
  reject("length below header size", prefix + std::string("\0\2\4\0", 4));
  reject("odd length", prefix + gdsRecord(0x0206, "odd") + finish);
  reject("truncated payload", prefix + begin.substr(0, begin.size() - 1));
  reject("short units", gdsRecord(0x0305, std::string(8, '\0')) + finish);
  reject("repeated units", prefix + prefix + finish);
  reject("zero scale", gdsRecord(0x0305, std::string(16, '\0')) + finish);
  std::ostringstream negative;
  ecc::gds::GdsWriter invalid_units(negative, "cells", 0.001, -1e-9, {});
  invalid_units.finish();
  reject("negative scale", negative.str());
  reject("missing units", finish);
  reject("structure before units", begin + name + end + prefix + finish);
  reject("nested structure", structure + begin + name + end + finish);
  reject("open structure at end of library", structure + name + finish);
  reject("empty name", structure + gdsRecord(0x0606) + end + finish);
  reject("empty reference", structure + name + gdsRecord(0x1206) + end + finish);
  reject("missing name", structure + end + finish, "missing or duplicate GDSII structure name");
  reject("misaligned XY", structure + name + gdsRecord(0x1003, "12") + end + finish);
  reject("missing library terminator", structure + name + end);
  reject("top collision", structure + gdsRecord(0x0606, std::string("top\0", 4)) + end + finish, "GDSII library contains the top");
}

TEST(GdsDesignExporterTest, MergesSignedPathWidthsExtensionsAndCoordinatesWithoutScalingProperties)
{
  test::TemporaryDirectory files;
  std::ostringstream header;
  ecc::gds::GdsWriter writer(header, "paths", 0.002, 2e-9, {});
  writer.beginStructure("INVX1");
  const auto path = [](int32_t scale) {
    return gdsRecord(0x0900) + gdsRecord(0x0d02, std::string("\0\7", 2)) + gdsRecord(0x0e02, std::string("\0\3", 2))
           + gdsRecord(0x2102, std::string("\0\4", 2)) + gdsRecord(0x0f03, gdsInteger(-17 * scale))
           + gdsRecord(0x3003, gdsInteger(-3 * scale)) + gdsRecord(0x3103, gdsInteger(9 * scale))
           + gdsRecord(0x1003, gdsInteger(-20 * scale) + gdsInteger(0) + gdsInteger(40 * scale) + gdsInteger(0))
           + gdsRecord(0x2b02, std::string("\0\1", 2)) + gdsRecord(0x2c06, "route=12") + gdsRecord(0x1100);
  };
  const auto library = files.write("path.gds", header.str() + path(1) + gdsRecord(0x0700) + gdsRecord(0x0400));
  const LefDefInput input{{files.write("tech.lef", test::kRoutedLef)}, files.write("input.def", test::kRoutedDef)};
  const auto database = Database::open({.input = input});
  const auto& context = database.context();
  const GdsDesignExporter exporter(*context.technology(), *context.library(), context.design());
  const auto output = files.path("merged.gds");
  GdsDesignExportReport report{{"old"}};
  std::vector<std::string> merged{"old"};
  exporter.write(output, {.lib_gds_paths = {library}}, &report, &merged);
  EXPECT_TRUE(report.abstract_masters.empty());
  EXPECT_EQ(merged, (std::vector<std::string>{"INVX1"}));
  gds_detail::Library restored;
  restored.load(output, 1e-9);
  EXPECT_NE(restored.structures.at("INVX1").find(path(2)), std::string::npos);
  EXPECT_EQ(restored.reachableStructures({"top"}), (std::set<std::string>{"top", "INVX1"}));
  gds_detail::Library overflowing;
  EXPECT_THROW(overflowing.load(library, std::numeric_limits<double>::denorm_min()), std::runtime_error);
  EXPECT_TRUE(overflowing.structures.empty());
}

TEST(GdsDesignExporterTest, ReportsOverflowWhileRescalingLibraryCoordinates)
{
  test::TemporaryDirectory files;
  for (const auto coordinate : {INT32_MIN, INT32_MAX}) {
    SCOPED_TRACE(coordinate);
    std::ostringstream buffer;
    ecc::gds::GdsWriter writer(buffer, "overflow", 0.002, 2e-9, {});
    writer.beginStructure("CHILD");
    writer.endStructure();
    writer.beginStructure("INVX1");
    writer.sref("CHILD", {coordinate, 0});
    writer.endStructure();
    writer.finish();
    gds_detail::Library library;
    const auto input = files.write("overflow.gds", buffer.str());
    EXPECT_THROW(library.load(input, 1e-9), std::overflow_error);
    EXPECT_TRUE(library.structures.empty());
    EXPECT_TRUE(library.structure_references.empty());
    library.load(input, 2e-9);
    EXPECT_EQ(library.structure_references.at("INVX1"), (std::set<std::string>{"CHILD"}));
  }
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

TEST(GdsDesignExporterTest, PreservesOddWireWidthsAtDefaultExplicitAndCoincidentEndpoints)
{
  test::TemporaryDirectory files;
  std::string lef = test::kRoutedLef;
  lef.replace(lef.find("WIDTH 0.1 ;"), std::string_view("WIDTH 0.1 ;").size(), "WIDTH 0.101 ;");
  const auto def = files.write("odd.def", R"def(VERSION 5.8 ;
DESIGN top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 1000 1000 ) ;
SPECIALNETS 1 ;
- supply + ROUTED M1 101 ( 200 800 ) ( 100 800 ) ;
END SPECIALNETS
NETS 1 ;
- signal + ROUTED M1 ( 200 100 ) ( 100 100 )
  NEW M1 ( 300 200 ) ( 300 100 )
  NEW M1 ( 200 300 17 ) ( 100 300 0 )
  NEW M1 ( 100 400 ) ( 200 400 0 )
  NEW M1 ( 100 500 ) ( 100 500 )
  NEW M2 ( 100 600 ) ( 200 600 ) ;
END NETS
END DESIGN
)def");
  const auto layout = exportGds({files.write("odd.lef", lef)}, def, {.layer_map = files.write("map", test::kLayerMap)});
  const Polygons expected{
      {127, 1, {{0, 0}, {0, 1000}, {1000, 1000}, {1000, 0}}},
      {81, 1, {{100, 750}, {100, 851}, {200, 851}, {200, 750}}}, {81, 7, {{50, 50}, {50, 151}, {250, 151}, {250, 50}}},
      {81, 7, {{250, 50}, {250, 250}, {351, 250}, {351, 50}}},  {81, 7, {{100, 250}, {100, 351}, {217, 351}, {217, 250}}},
      {81, 7, {{50, 350}, {50, 451}, {200, 451}, {200, 350}}},  {81, 7, {{50, 450}, {50, 551}, {151, 551}, {151, 450}}},
      {82, 1, {{40, 540}, {40, 660}, {260, 660}, {260, 540}}}};
  expectParity(layout.flattened("top"), expected);
}

TEST(GdsDesignExporterTest, UnmappedLayerPositionsStopAtTheLastUnsigned16BitValue)
{
  ChipSession session;
  auto& tech = session.technology();
  auto& design = session.design();
  design.globalStorage().setInfo({.name = "top", .database_units_per_micron = 1000});
  auto& layers = tech.techRegistry().registry().get<TechLayerSequence>(tech.techRootId().entity()).layers;
  layers.reserve(UINT16_MAX + 2u);
  for (uint32_t index = 0; index < UINT16_MAX; ++index) {
    const auto layer = tech.mastersliceLayerStorage().createLayer({.name = "BASE" + std::to_string(index)});
    layers.emplace_back(layer.entity());
  }
  const TechLayerId metal{tech.createRoutingLayer({.name = "M1"}).entity()};
  ASSERT_TRUE(design.fillStorage().createFill({.layer = metal, .geometry = {.rects = {{10, 20, 30, 40}}}}));
  const GdsDesignExporter exporter(tech, session.library(), design);
  std::ostringstream output;
  exporter.write(output);
  expectParity(Layout(output.str()).flattened("top"), {{65535, 0, {{10, 20}, {10, 40}, {30, 40}, {30, 20}}}});

  const auto extra = tech.mastersliceLayerStorage().createLayer({.name = "EXTRA"});
  layers.insert(layers.end() - 1, TechLayerId{extra.entity()});
  ASSERT_EQ(tech.layerPosition(metal), 65536u);
  std::ostringstream overflow;
  try {
    exporter.write(overflow);
    FAIL() << "Expected GDS layer position 65536 to be rejected";
  } catch (const std::runtime_error& error) {
    EXPECT_STREQ(error.what(), "GDS layer position out of range");
  }
}

TEST(GdsDesignExporterTest, ZeroWidthDesignAndTechRulesFallBackToTheDiagonalRoutingLayerWidth)
{
  ChipSession session;
  auto& tech = session.technology();
  auto& design = session.design();
  auto& routing = design.routingStorage();
  design.globalStorage().setInfo({.name = "top", .database_units_per_micron = 1000});
  const auto metal = tech.createRoutingLayer({.name = "M1"}, {.width = 100});
  const auto local = routing.createNonDefaultRule(
      {.name = "LOCAL", .layer_rules = {{.layer = TechLayerId{metal.entity()}, .width = 300}}});
  const auto global = tech.nonDefaultRuleStorage().createNonDefaultRule({.name = "GLOBAL"});
  tech.nonDefaultRuleStorage().setRoutingRule(global, {.layer = metal, .width = 200});
  const auto add_diagonal = [&](DesignNet net, int32_t start) {
    const auto wire = routing.createWire({.net = design.netlistStorage().createNet(net)});
    const DesignRouteSegment segment{.begin = {.position = {start, start}}, .end = {.position = {start + 100, start + 100}}};
    ASSERT_TRUE(routing.createShape(wire, {.layer = metal, .geometry = segment}));
  };
  add_diagonal({.name = "local", .flags = DesignNetFlag::kHasNonDefaultRule, .design_non_default_rule = local}, 2000);
  add_diagonal({.name = "global", .flags = DesignNetFlag::kHasNonDefaultRule, .non_default_rule = global}, 1000);
  const auto polygons = [&] {
    std::ostringstream output;
    GdsDesignExporter(tech, session.library(), design).write(output);
    return Layout(output.str()).flattened("top");
  };
  expectParity(polygons(), {{0, 0, {{1788, 2000}, {2000, 1788}, {2312, 2100}, {2100, 2312}}},
                            {0, 0, {{859, 1000}, {1000, 859}, {1241, 1100}, {1100, 1241}}}});
  design.designRegistry().registry().get<DesignNonDefaultRule>(local.entity()).layer_rules.at(0).width = 0;
  tech.techRegistry().registry().get<TechNdrRoutingRules>(global.entity()).values.at(0).width = 0;
  expectParity(polygons(), {{0, 0, {{1929, 2000}, {2000, 1929}, {2171, 2100}, {2100, 2171}}},
                            {0, 0, {{929, 1000}, {1000, 929}, {1171, 1100}, {1100, 1171}}}});
}

TEST(GdsDesignExporterTest, ResolvesDiagonalWidthsByNetRuleAndLayerWithExplicitOrFlushCaps)
{
  test::TemporaryDirectory files;
  std::string lef = test::kRoutedLef;
  lef.insert(lef.find("SITE CORE"), "NONDEFAULTRULE TECH_WIDE LAYER M1 WIDTH 0.2 ; END M1 END TECH_WIDE\n");
  const auto def = files.write("diagonal.def", R"def(VERSION 5.8 ;
DESIGN top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 3000 3000 ) ;
NONDEFAULTRULES 1 ;
- LOCAL_WIDE + LAYER M1 WIDTH 300 ;
END NONDEFAULTRULES
SPECIALNETS 1 ;
- supply + ROUTED M1 100 ( 100 500 ) ( 200 600 ) ;
END SPECIALNETS
NETS 3 ;
- signal + ROUTED M1 ( 100 100 ) ( 200 200 ) NEW M1 ( 100 300 0 ) ( 200 400 0 ) ;
- global_rule + NONDEFAULTRULE TECH_WIDE + ROUTED M1 ( 1000 1000 ) ( 1100 1100 ) NEW M2 ( 1200 1200 ) ( 1300 1300 ) ;
- local_rule + NONDEFAULTRULE LOCAL_WIDE + ROUTED M1 ( 2000 2000 ) ( 2100 2100 ) NEW M2 ( 2200 2200 ) ( 2300 2300 ) ;
END NETS
END DESIGN
)def");
  const auto layout = exportGds({files.write("wide.lef", lef)}, def, {.layer_map = files.write("map", test::kLayerMap)});
  const Polygons expected{
      {127, 1, {{0, 0}, {0, 3000}, {3000, 3000}, {3000, 0}}},
      {81, 1, {{65, 535}, {135, 465}, {235, 565}, {165, 635}}},
      {81, 7, {{29, 100}, {100, 29}, {271, 200}, {200, 271}}},
      {81, 7, {{65, 335}, {135, 265}, {235, 365}, {165, 435}}},
      {81, 7, {{859, 1000}, {1000, 859}, {1241, 1100}, {1100, 1241}}},
      {82, 1, {{1115, 1200}, {1200, 1115}, {1385, 1300}, {1300, 1385}}},
      {81, 7, {{1788, 2000}, {2000, 1788}, {2312, 2100}, {2100, 2312}}},
      {82, 1, {{2115, 2200}, {2200, 2115}, {2385, 2300}, {2300, 2385}}}};
  expectParity(layout.flattened("top"), expected);
}

TEST(GdsDesignExporterTest, SelectsVirtualLayerMappingsForConcaveDieAndPlacementBlockages)
{
  test::TemporaryDirectory files;
  const std::vector lefs{files.write("tech.lef", test::kRoutedLef)};
  const auto def = files.write("die.def", R"def(VERSION 5.8 ;
DESIGN top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 100 0 ) ( 100 50 ) ( 50 50 ) ( 50 100 ) ( 0 100 ) ;
BLOCKAGES 1 ;
- PLACEMENT RECT ( 10 10 ) ( 20 20 ) ;
END BLOCKAGES
END DESIGN
)def");
  const auto check = [&](std::string_view mapping, uint32_t die_layer, uint32_t die_type, uint32_t component_layer, uint32_t component_type) {
    SCOPED_TRACE(mapping);
    const auto layout = exportGds(lefs, def, {.layer_map = files.write("virtual.map", mapping)});
    const Polygons expected{{die_layer, die_type, {{0, 0}, {0, 100}, {50, 100}, {50, 50}, {100, 50}, {100, 0}}},
                            {component_layer, component_type, {{10, 10}, {10, 20}, {20, 20}, {20, 10}}}};
    expectParity(layout.flattened("top"), expected);
  };
  check("DIEAREA ALL 65535 65534\nCOMP ALL 21 13\nCHIPBLK mark 12 2\n", 65535, 65534, 21, 13);
  check("CHIPBLK mark 12 2\n", 12, 2, 12, 2);
  check("M1 drawing 1 0\n", 0, 2, 0, 0);
  EXPECT_THROW(exportGds(lefs, def, {.layer_map = files.path("missing.map")}), std::runtime_error);
  EXPECT_THROW(exportGds(lefs, def, {.layer_map = files.write("invalid.map", "COMP ALL 65536 0\n")}), std::runtime_error);
  EXPECT_THROW(exportGds(lefs, def, {.layer_map = files.write("conflict.map", "COMP ALL 1 0\ncomp all 1 1\n")}), std::runtime_error);
}

TEST(GdsDesignExporterTest, MapsOverlapObstructionsOnlyWithAnExplicitLayerMap)
{
  test::TemporaryDirectory files;
  std::string lef = test::kRoutedLef;
  lef.insert(lef.find("SITE CORE"), "LAYER OUTLINE TYPE OVERLAP ; END OUTLINE\n");
  lef.replace(lef.find("LAYER M1", lef.find(" OBS")), std::string_view("LAYER M1").size(), "LAYER OUTLINE");
  const std::vector lefs{files.write("overlap.lef", lef)};
  const auto def = files.write("source.def", test::kRoutedDef);
  EXPECT_THROW(exportGds(lefs, def, {}), std::runtime_error);
  EXPECT_THROW(exportGds(lefs, def, {.layer_map = files.write("incomplete.map", test::kLayerMap)}), std::runtime_error);
  const auto mapping = files.write("complete.map", std::string(test::kLayerMap) + "OUTLINE LEFOBS 67 8\n");
  const auto actual = exportGds(lefs, def, {.layer_map = mapping}).flattened("top");
  EXPECT_EQ(actual.count({67, 8, {{1100, 1500}, {1100, 2900}, {1500, 2900}, {1500, 1500}}}), 1u);
}

TEST(GdsDesignExporterTest, EmitsSpecialNetRectanglesAndConcavePolygonsWithTheirOwnLayerPurpose)
{
  test::TemporaryDirectory files;
  const auto def = files.write("shapes.def", R"def(VERSION 5.8 ;
DESIGN top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 1000 1000 ) ;
SPECIALNETS 1 ;
- supply + USE POWER
  + FIXED + SHAPE RING + POLYGON M1 ( 10 20 ) ( 60 20 ) ( 60 40 ) ( 30 40 ) ( 30 80 ) ( 10 80 )
  + FIXED + SHAPE STRIPE + RECT M2 ( 100 200 ) ( 400 250 ) ;
END SPECIALNETS
END DESIGN
)def");
  const auto mapping = files.write("layers.map", std::string(test::kLayerMap) + "M1 SPNET 71 2\nM2 SPNET 72 3\n");
  const auto layout = exportGds({files.write("tech.lef", test::kRoutedLef)}, def, {.layer_map = mapping});
  const Polygons expected{{127, 1, {{0, 0}, {0, 1000}, {1000, 1000}, {1000, 0}}},
                          {71, 2, {{10, 20}, {10, 80}, {30, 80}, {30, 40}, {60, 40}, {60, 20}}},
                          {72, 3, {{100, 200}, {100, 250}, {400, 250}, {400, 200}}}};
  expectParity(layout.flattened("top"), expected);
}

TEST(GdsDesignExporterTest, ExpandsSpecialNetLocalViasAndKeepsBlockageAndSlotPurposes)
{
  test::TemporaryDirectory files;
  const auto def = files.write("local.def", R"def(VERSION 5.8 ;
DESIGN top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 1000 1000 ) ;
VIAS 1 ;
- LOCAL + RECT M1 ( -2 -4 ) ( 2 4 ) + RECT V1 ( -1 -1 ) ( 1 1 ) + RECT M2 ( -6 -3 ) ( 6 3 ) ;
END VIAS
BLOCKAGES 1 ;
- LAYER M1 POLYGON ( 10 10 ) ( 20 10 ) ( 20 20 ) ( 10 20 ) ;
END BLOCKAGES
SLOTS 1 ;
- LAYER M1 RECT ( 40 40 ) ( 60 60 ) ;
END SLOTS
SPECIALNETS 1 ;
- supply + USE POWER + FIXED + VIA LOCAL W ( 100 200 ) ( 700 800 ) ;
END SPECIALNETS
END DESIGN
)def");
  const auto mapping = files.write("layers.map", std::string(test::kLayerMap) + "M1 LEFOBS 81 5\nV1 VIA 91 9\n");
  const auto actual = exportGds({files.write("tech.lef", test::kRoutedLef)}, def, {.layer_map = mapping}).flattened("top");
  EXPECT_EQ(actual.size(), 9u);
  EXPECT_EQ(actual.count({81, 5, {{10, 10}, {10, 20}, {20, 20}, {20, 10}}}), 1u);
  EXPECT_EQ(actual.count({81, 8, {{40, 40}, {40, 60}, {60, 60}, {60, 40}}}), 1u);
  EXPECT_EQ(actual.count({81, 1, {{96, 198}, {96, 202}, {104, 202}, {104, 198}}}), 1u);
  EXPECT_EQ(actual.count({91, 9, {{699, 799}, {699, 801}, {701, 801}, {701, 799}}}), 1u);
  EXPECT_EQ(actual.count({82, 1, {{697, 794}, {697, 806}, {703, 806}, {703, 794}}}), 1u);
}

TEST(GdsDesignExporterTest, ClearsResultsOnStreamFailureAndRetriesWithoutADieOutline)
{
  ChipSession session;
  session.design().globalStorage().setInfo({.name = "empty", .database_units_per_micron = 1000});
  const GdsDesignExporter exporter(session.technology(), session.library(), session.design());
  GdsDesignExportReport report{{"old"}};
  std::vector<std::string> merged{"old"};
  struct RejectWrites : std::streambuf
  {
  } buffer;
  std::ostream output(&buffer);
  ASSERT_TRUE(output.good());
  EXPECT_THROW(exporter.write(output, {}, &report, &merged), std::runtime_error);
  EXPECT_TRUE(output.fail());
  EXPECT_TRUE(report.abstract_masters.empty());
  EXPECT_TRUE(merged.empty());
  EXPECT_THROW(exporter.write(output), std::invalid_argument);
  std::ostringstream retry;
  exporter.write(retry, {}, &report, &merged);
  const Layout layout(retry.str());
  EXPECT_TRUE(layout.cells.at("empty").polygons.empty());
  EXPECT_TRUE(layout.cells.at("empty").references.empty());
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
  const auto repeated = exportGds(lefs, def, {.layer_map = mapping, .lib_gds_paths = {library, library}});
  expectParity(repeated.flattened("top"), flattened);
}

TEST(GdsDesignExporterTest, MergesSharedStandardCellFromHardenedChildMacros)
{
  test::TemporaryDirectory files;
  const auto stdcell = files.path("stdcell.gds");
  {
    std::ofstream stream(stdcell, std::ios::binary);
    ecc::gds::GdsWriter writer(stream, "stdcell", 0.002, 2e-9, {});
    writer.beginStructure("INVX1");
    writer.boundary(17, 3, std::array{ecc::gds::Point{0, 0}, ecc::gds::Point{10, 0}, ecc::gds::Point{0, 20}});
    writer.endStructure();
    writer.finish();
  }

  std::string lef = test::kRoutedLef;
  for (const std::string name : {"child_macro_a", "child_macro_b"}) {
    lef.insert(lef.find("END LIBRARY"), "MACRO " + name + "\n CLASS BLOCK ;\n SIZE 4 BY 4 ;\nEND " + name + "\n");
  }
  const auto tech = files.write("tech.lef", lef);
  const auto write_design = [&](const std::string& name, const std::string& body, const GdsDesignExportOptions& options) {
    const auto def = files.write(
        name + ".def", "VERSION 5.8 ;\nDESIGN " + name + " ;\nUNITS DISTANCE MICRONS 1000 ;\n" + body + "END COMPONENTS\nEND DESIGN\n");
    const auto db = Database::open({.input = LefDefInput{{tech}, def}});
    const auto& context = db.context();
    const auto output = files.path(name + ".gds");
    GdsDesignExporter(*context.technology(), *context.library(), context.design()).write(output, options);
    return output;
  };
  const std::string child = "DIEAREA ( 0 0 ) ( 4000 4000 ) ;\nCOMPONENTS 1 ;\n- i INVX1 + PLACED ";
  const auto a = write_design("child_macro_a", child + "( 100 200 ) N ;\n", {.lib_gds_paths = {stdcell}});
  const auto b = write_design("child_macro_b", child + "( 300 400 ) N ;\n", {.lib_gds_paths = {stdcell}});
  for (const auto& path : {a, b}) {
    const Layout macro(test::read(path));
    ASSERT_EQ(macro.cells.size(), 2);
    ASSERT_TRUE(macro.cells.contains("INVX1"));
    const auto& references = macro.cells.at(path.stem().string()).references;
    ASSERT_EQ(references.size(), 1);
    EXPECT_EQ(references.front().cell, "INVX1");
  }

  const auto top = R"(DIEAREA ( 0 0 ) ( 12000 4000 ) ;
COMPONENTS 3 ;
- i INVX1 + PLACED ( 1000 1000 ) N ;
- a child_macro_a + PLACED ( 4000 0 ) N ;
- b child_macro_b + PLACED ( 8000 0 ) N ;
)";
  // Include all three die outlines and the three placements of the 2 nm library triangle in 1 nm DBUs.
  const Polygons expected{{0, 2, {{0, 0}, {0, 4000}, {12000, 4000}, {12000, 0}}},
                          {0, 2, {{4000, 0}, {4000, 4000}, {8000, 4000}, {8000, 0}}},
                          {0, 2, {{8000, 0}, {8000, 4000}, {12000, 4000}, {12000, 0}}},
                          {17, 3, {{1000, 1000}, {1000, 1040}, {1020, 1000}}},
                          {17, 3, {{4100, 200}, {4100, 240}, {4120, 200}}},
                          {17, 3, {{8300, 400}, {8300, 440}, {8320, 400}}}};
  for (const auto& paths : {std::vector{stdcell, a, b}, std::vector{a, stdcell, b}}) {
    SCOPED_TRACE(paths.front().string());
    const Layout layout(test::read(write_design("top_chip", top, {.lib_gds_paths = paths})));
    ASSERT_EQ(layout.cells.size(), 4);
    for (const auto* name : {"top_chip", "child_macro_a", "child_macro_b", "INVX1"}) {
      ASSERT_TRUE(layout.cells.contains(name)) << name;
    }
    EXPECT_EQ(layout.cells.at("top_chip").references.size(), 3);
    expectParity(layout.flattened("top_chip"), expected);
  }
}

TEST(GdsDesignExporterTest, KeepsFirstStructureWhenOnlyTimestampsDiffer)
{
  test::TemporaryDirectory files;
  const auto write_cell = [&](std::string_view path, int second) {
    std::ostringstream stream;
    std::tm timestamp{};
    timestamp.tm_sec = second;
    ecc::gds::GdsWriter writer(stream, "cells", 0.001, 1e-9, timestamp);
    writer.beginStructure("CELL");
    writer.sref("INVX1", {10, 20});
    writer.endStructure();
    writer.finish();
    return files.write(path, stream.str());
  };
  gds_detail::Library library;
  library.load(write_cell("first.gds", 1), 1e-9);
  const auto original = library;
  library.load(write_cell("second.gds", 2), 1e-9);
  EXPECT_EQ(library.structures, original.structures);
  EXPECT_EQ(library.structure_references, original.structure_references);
}

TEST(GdsDesignExporterTest, RejectsDuplicateOrConflictingStructuresWithoutChangingLibrary)
{
  test::TemporaryDirectory files;
  std::ostringstream stream;
  ecc::gds::GdsWriter writer(stream, "cells", 0.001, 1e-9, {});
  const auto prefix = stream.str();
  const auto end = gdsRecord(0x0400);
  const auto cell = [](std::string_view name, std::string_view target, int32_t x) {
    return gdsRecord(0x0502, std::string(24, '\0')) + gdsRecord(0x0606, name) + gdsRecord(0x0a00) + gdsRecord(0x1206, target)
           + gdsRecord(0x1003, gdsInteger(x) + gdsInteger(0)) + gdsRecord(0x1100) + gdsRecord(0x0700);
  };
  gds_detail::Library library;
  library.load(files.write("existing.gds", prefix + cell("CELL", "X1", 10) + end), 1e-9);
  const auto original = library;
  // This new cell precedes CELL in both stream and map order, exposing any partial commit.
  const auto added = cell("AA", "CELL", 0);
  const auto reject = [&](const std::string& tail, std::string_view expected) {
    const auto path = files.write("rejected.gds", prefix + added + tail);
    try {
      library.load(path, 1e-9);
      FAIL() << "accepted invalid library";
    } catch (const std::runtime_error& error) {
      EXPECT_EQ(error.what(), expected);
    }
    EXPECT_EQ(library.structures, original.structures);
    EXPECT_EQ(library.structure_references, original.structure_references);
  };
  reject(added + end, "missing or duplicate GDSII structure name: AA");
  reject(cell("CELL", "X1", 11) + end, "conflicting duplicate GDSII structure name: CELL");
  reject(cell("CELL", "X2", 10) + end, "conflicting duplicate GDSII structure name: CELL");
  const auto invalid = "invalid GDSII library: " + files.path("rejected.gds").string();
  reject("", invalid);
  reject(gdsRecord(0x0206, "odd") + end, invalid);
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

void expectBundledAnd2Gds(const test::And2Fixture& sample, int mirrored_placement_x, const Rect& link)
{
  test::TemporaryDirectory files;
  const auto& local = sample.rules.front().layer;
  std::ostringstream mapping;
  mapping << "DIEAREA ALL 60 1\nCOMP ALL 61 2\n"
          << local << " NET 62 3\n"
          << local << " LEFPIN 63 4\n"
          << local << " LEFOBS 64 5\n";
  for (const auto& layer : sample.supply_layers) {
    if (layer != local)
      mapping << layer << " drawing 65 6\n";
  }
  const auto layout
      = exportGds(sample.lefs(), sample.root / "input/and2.def", {.layer_map = files.write("layers.layermap", mapping.str())});
  EXPECT_DOUBLE_EQ(layout.user_units, 0.001);
  EXPECT_DOUBLE_EQ(layout.meters, 1e-9);
  ASSERT_EQ(layout.cells.size(), 2u);
  const std::string master = "Master_" + sample.master;
  ASSERT_TRUE(layout.cells.contains(master));
  ASSERT_TRUE(layout.cells.contains("and2_pair"));
  const auto& references = layout.cells.at("and2_pair").references;
  ASSERT_EQ(references.size(), 2u);
  EXPECT_TRUE(std::ranges::all_of(references, [&](const auto& reference) { return reference.cell == master; }));
  EXPECT_TRUE(layout.cells.at(master).references.empty());

  const auto rectangle = [](uint32_t layer, uint32_t datatype, const Rect& rect) -> Polygon {
    return {layer, datatype, {{rect.ll_x, rect.ll_y}, {rect.ll_x, rect.ur_y}, {rect.ur_x, rect.ur_y}, {rect.ur_x, rect.ll_y}}};
  };
  Polygons expected_master;
  Polygons expected_top{rectangle(60, 1, {0, 0, 9600, 4800}), rectangle(62, 3, link)};
  const auto add_master_rect = [&](uint32_t layer, uint32_t datatype, const Rect& rect) {
    const auto reflection_origin = mirrored_placement_x + static_cast<int>(sample.width);
    const auto unreflected = rectangle(layer, datatype, rect);
    expected_master.insert(unreflected);
    expected_top.insert(unreflected);
    expected_top.insert(rectangle(layer, datatype, {reflection_origin - rect.ur_x, rect.ll_y, reflection_origin - rect.ll_x, rect.ur_y}));
  };
  add_master_rect(61, 2, {0, 0, static_cast<int>(sample.width), static_cast<int>(sample.height)});

  std::istringstream golden(test::read(sample.root / "golden/and2.geometry.txt"));
  std::string row;
  while (std::getline(golden, row)) {
    SCOPED_TRACE(row);
    std::istringstream fields(row);
    std::string owner, layer;
    Rect bounds{};
    ASSERT_TRUE(fields >> owner);
    if (owner == "PIN") {
      std::string terminal;
      unsigned port = 0;
      ASSERT_TRUE(fields >> terminal >> port);
    } else {
      ASSERT_EQ(owner, "OBS");
    }
    ASSERT_TRUE(fields >> layer >> bounds.ll_x >> bounds.ll_y >> bounds.ur_x >> bounds.ur_y);
    if (owner == "OBS") {
      ASSERT_EQ(layer, local);
      add_master_rect(64, 5, bounds);
    } else if (layer == local) {
      add_master_rect(63, 4, bounds);
    } else {
      ASSERT_NE(std::ranges::find(sample.supply_layers, layer), sample.supply_layers.end());
      add_master_rect(65, 6, bounds);
    }
  }
  expectParity(layout.flattened(master), expected_master);
  expectParity(layout.flattened("and2_pair"), expected_top);
}

TEST(BundledGdsTest, Sky130HdAnd2Geometry)
{
  expectBundledAnd2Gds(test::kSky130And2, 4600, {1880, 1030, 6770, 1370});
}

TEST(BundledGdsTest, IhpSg13g2And2Geometry)
{
  expectBundledAnd2Gds(test::kIhpAnd2, 4800, {1940, 740, 6860, 1060});
}

TEST(GdsDesignExporterTest, Ics55V2Gcd)
{
  if (test::kIcsRoot.empty()) {
    GTEST_SKIP() << "set ECCDB_ICS55_V2_ROOT to the ICS55 v2 PDK";
  }
  const auto lefs = test::gcdLefs();
  const auto map = test::kIcsRoot / "techfile/icsprout55.layermap";
  ASSERT_TRUE(std::filesystem::is_regular_file(test::kGcdDef)) << test::kGcdDef;
  ASSERT_TRUE(std::filesystem::is_regular_file(map)) << map;
  for (const auto& lef : lefs) {
    ASSERT_TRUE(std::filesystem::is_regular_file(lef)) << lef;
  }

  test::TemporaryDirectory temporary;
  const auto def = unzipDef(test::kGcdDef, temporary.path("gcd.def"));
  const auto actual = exportGds(lefs, def, {.layer_map = map}).flattened("gcd");
  EXPECT_GT(actual.size(), 1000);
  RecordProperty("polygon_count", std::to_string(actual.size()));
}

}  // namespace
}  // namespace eccdb
