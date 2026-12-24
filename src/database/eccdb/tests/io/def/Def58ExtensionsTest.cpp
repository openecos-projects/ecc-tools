// SPDX-License-Identifier: MulanPSL-2.0
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <sstream>
#include <string>

#include "RoutedDefFixture.h"
#include "antenna/AntennaService.h"
#include "database/Database.h"
#include "def/DefDesignExporter.h"
#include "def/DefDesignImporter.h"
#include "def/detail/DefExportWriter.h"

namespace eccdb {
namespace {

constexpr auto kExtendedDef = R"(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN top ;
UNITS DISTANCE MICRONS 1000 ;
PROPERTYDEFINITIONS
 DESIGN owner STRING "floor plan" ;
 COMPONENT count INTEGER RANGE -5 5 0 ;
 NET raw REAL RANGE -1.1 2.2 0.123456789 ;
 SPECIALNET hint STRING ;
 COMPONENTPIN tag STRING ;
 REGION label STRING ;
 GROUP kind STRING ;
 ROW row_kind STRING ;
 NONDEFAULTRULE scale REAL ;
END PROPERTYDEFINITIONS
DIEAREA ( 0 0 ) ( 6000 4000 ) ;
ROW row CORE 0 0 N DO 6 BY 1 STEP 1000 0 + PROPERTY row_kind "row zero" ;
NONDEFAULTRULES 1 ;
- wide + LAYER M1 WIDTH 200 + PROPERTY scale 1.23456789 ;
END NONDEFAULTRULES
REGIONS 1 ;
- region0 ( 0 0 ) ( 3000 3000 ) + TYPE FENCE + PROPERTY label "test region" ;
END REGIONS
COMPONENTS 1 ;
- x INVX1 + PLACED ( 1000 1000 ) N + PROPERTY count 0 ;
END COMPONENTS
PINS 1 ;
- IN + NET n + DIRECTION INPUT + FIXED ( 100 200 ) N ;
END PINS
SLOTS 1 ;
- LAYER M1 RECT ( 100 100 ) ( 300 300 )
  POLYGON ( 400 400 ) ( 500 400 ) ( 500 500 ) ( 400 500 ) ;
END SLOTS
FILLS 3 ;
- LAYER M1 + MASK 2 + OPC RECT ( 600 600 ) ( 650 650 )
  POLYGON ( 700 700 ) ( 800 700 ) ( 800 800 ) ( 700 800 ) ;
- LAYER M2 POLYGON ( 510 510 ) ( 550 510 ) ( 550 550 ) ( 510 550 ) ;
- VIA V12 + MASK 123 + OPC ( 1000 1200 ) ( 1700 1200 ) ;
END FILLS
SPECIALNETS 1 ;
- VDD + USE POWER + PROPERTY hint "power source" ;
END SPECIALNETS
NETS 1 ;
- n ( PIN IN ) ( x A ) + PROPERTY raw 0.123456789 ;
END NETS
GROUPS 1 ;
- logic x + REGION region0 + PROPERTY kind "logic.group" ;
END GROUPS
PINPROPERTIES 2 ;
- PIN IN + PROPERTY tag "boundary" ;
- x A + PROPERTY tag "signal" ;
END PINPROPERTIES
END DESIGN
)";

TEST(Def58ExtensionsTest, PreservesFloorplanGeometryAndProperties)
{
  test::TemporaryDirectory temporary;
  const auto lef = temporary.write("tech.lef", test::kRoutedLef);
  auto first = Database::open({.input = LefDefInput{{lef}, temporary.write("source.def", kExtendedDef)}});
  EXPECT_TRUE(first.diagnostics().empty());
  const auto& design = first.context().design();
  const auto* extensions = design.floorplanStorage().defExtensions();
  ASSERT_NE(extensions, nullptr);
  ASSERT_EQ(extensions->slots.size(), 1);
  EXPECT_EQ(extensions->slots.front().geometry.rects, (std::vector<Rect>{{100, 100, 300, 300}}));
  EXPECT_EQ(extensions->slots.front().geometry.polygons, (std::vector{Polygon{{{400, 400}, {500, 400}, {500, 500}, {400, 500}}}}));
  const auto fills = design.fillStorage().fills();
  ASSERT_EQ(fills.size(), 3u);
  const auto& fill = design.fillStorage().fill(fills.back());
  EXPECT_TRUE(fill.isVia());
  EXPECT_TRUE(fill.tech_via);
  EXPECT_TRUE(fill.flags & DesignFillFlag::kOpc);
  EXPECT_EQ(fill.mask, 123);
  EXPECT_EQ(fill.origins, (std::vector<Point>{{1000, 1200}, {1700, 1200}}));
  EXPECT_EQ(extensions->property_definitions.size(), 9);

  const auto output = DefDesignExporter(design).exportText();
  for (const auto* clause : {"DESIGN owner STRING \"floor plan\"", "+ PROPERTY count 0", "+ PROPERTY raw 0.123456789",
                             "+ PROPERTY hint \"power source\"", "+ PROPERTY tag \"boundary\"", "+ PROPERTY tag \"signal\"",
                             "+ PROPERTY label \"test region\"", "+ PROPERTY kind \"logic.group\"", "+ PROPERTY row_kind \"row zero\"",
                             "+ PROPERTY scale 1.23456789", "FILLS 3", "POLYGON ( 700 700 ) ( 800 700 ) ( 800 800 ) ( 700 800 )"}) {
    EXPECT_NE(output.find(clause), std::string::npos) << clause;
  }
  auto second = Database::open({.input = LefDefInput{{lef}, temporary.write("roundtrip.def", output)}});
  EXPECT_EQ(DefDesignExporter(second.context().design()).exportText(), output);
}

TEST(Def58ExtensionsTest, PreservesNetSourcesAndOmittedValues)
{
  constexpr auto input = R"(VERSION 5.8 ;
DESIGN top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 6000 4000 ) ;
SPECIALNETS 5 ;
- shared + USE POWER + SOURCE DIST ;
- scan_wire + SOURCE NETLIST ;
- strap + SOURCE USER ;
- tree + SOURCE TIMING ;
- unspecified ;
END SPECIALNETS
NETS 6 ;
- shared + SOURCE NETLIST ;
- distribution + SOURCE DIST ;
- manual + SOURCE USER ;
- optimized + SOURCE TIMING ;
- scan_wire + SOURCE TEST ;
- unspecified ;
END NETS
END DESIGN
)";
  test::TemporaryDirectory temporary;
  const auto lef = temporary.write("tech.lef", test::kRoutedLef);
  auto first = Database::open({.input = LefDefInput{{lef}, temporary.write("source.def", input)}});
  const auto check_sources = [](const DesignNetlistStorage& nets) {
    EXPECT_EQ(nets.net(nets.findRegularNet("shared")).source, DesignNetSource::kNetlist);
    EXPECT_EQ(nets.net(nets.findRegularNet("distribution")).source, DesignNetSource::kDist);
    EXPECT_EQ(nets.net(nets.findRegularNet("manual")).source, DesignNetSource::kUser);
    EXPECT_EQ(nets.net(nets.findRegularNet("optimized")).source, DesignNetSource::kTiming);
    EXPECT_EQ(nets.net(nets.findRegularNet("scan_wire")).source, DesignNetSource::kTest);
    EXPECT_EQ(nets.net(nets.findRegularNet("unspecified")).source, DesignNetSource::kNone);
    EXPECT_EQ(nets.net(nets.findSpecialNet("shared")).source, DesignNetSource::kDist);
    EXPECT_EQ(nets.net(nets.findSpecialNet("scan_wire")).source, DesignNetSource::kNetlist);
    EXPECT_EQ(nets.net(nets.findSpecialNet("strap")).source, DesignNetSource::kUser);
    EXPECT_EQ(nets.net(nets.findSpecialNet("tree")).source, DesignNetSource::kTiming);
    EXPECT_EQ(nets.net(nets.findSpecialNet("unspecified")).source, DesignNetSource::kNone);
  };
  check_sources(first.context().design().netlistStorage());
  const auto output = DefDesignExporter(first.context().design()).exportText();
  auto second = Database::open({.input = LefDefInput{{lef}, temporary.write("roundtrip.def", output)}});
  check_sources(second.context().design().netlistStorage());
}

TEST(Def58ExtensionsTest, PreservesPinAntennaLayersOxidesAndNameMapDefaults)
{
  constexpr auto input = R"DEF(VERSION 5.8 ;
DESIGN antenna ;
UNITS DISTANCE MICRONS 1000 ;
PROPERTYDEFINITIONS
 DESIGN reference NAMEMAPSTRING design_map ;
END PROPERTYDEFINITIONS
DIEAREA ( 0 0 ) ( 6000 4000 ) ;
PINS 1 ;
- pad + NET sig + DIRECTION INPUT
  + ANTENNAPINPARTIALMETALAREA 11 LAYER M1
  + ANTENNAPINPARTIALMETALSIDEAREA 12
  + ANTENNAPINDIFFAREA 13 LAYER M2
  + ANTENNAPINPARTIALCUTAREA 14
  + ANTENNAMODEL OXIDE1
  + ANTENNAPINGATEAREA 21
  + ANTENNAPINMAXAREACAR 22 LAYER M1
  + ANTENNAPINMAXSIDEAREACAR 23 LAYER M2
  + ANTENNAPINMAXCUTCAR 24 LAYER V1
  + ANTENNAMODEL OXIDE2
  + ANTENNAPINGATEAREA 31 LAYER M2 ;
END PINS
NETS 1 ; - sig ( PIN pad ) ; END NETS
END DESIGN
)DEF";
  const auto check = [](const DesignStore& design) {
    const auto* extensions = design.floorplanStorage().defExtensions();
    ASSERT_NE(extensions, nullptr);
    ASSERT_EQ(extensions->property_definitions.size(), 1u);
    const auto& definition = extensions->property_definitions.front();
    EXPECT_TRUE(definition.name_map_string);
    EXPECT_EQ(definition.text, "design_map");
    const auto term = design.netlistStorage().findBlockTerm("pad");
    const AntennaService service{design};
    const auto* antenna = service.blockTermAntenna(term);
    ASSERT_NE(antenna, nullptr);
    EXPECT_NE(antenna->flags & DesignBlockTermAntennaFlag::kHasLayerValues, 0u);
    EXPECT_NE(antenna->flags & DesignBlockTermAntennaFlag::kHasModels, 0u);
    const auto check_value = [](const AntennaLayerValue& actual, AntennaMetric metric, double value, std::string_view layer) {
      EXPECT_EQ(actual.metric, metric);
      EXPECT_EQ(actual.value, value);
      EXPECT_EQ(actual.layer, layer);
    };
    ASSERT_EQ(antenna->layer_values.size(), 4u);
    check_value(antenna->layer_values[0], AntennaMetric::kPartialMetalArea, 11, "M1");
    check_value(antenna->layer_values[1], AntennaMetric::kPartialMetalSideArea, 12, "");
    check_value(antenna->layer_values[2], AntennaMetric::kDiffArea, 13, "M2");
    check_value(antenna->layer_values[3], AntennaMetric::kPartialCutArea, 14, "");
    ASSERT_EQ(antenna->models.size(), 2u);
    const auto* first = service.blockTermAntennaModel(term, "OXIDE1");
    const auto* second = service.blockTermAntennaModel(term, "OXIDE2");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    ASSERT_EQ(first->layer_values.size(), 4u);
    check_value(first->layer_values[0], AntennaMetric::kGateArea, 21, "");
    check_value(first->layer_values[1], AntennaMetric::kMaxAreaCar, 22, "M1");
    check_value(first->layer_values[2], AntennaMetric::kMaxSideAreaCar, 23, "M2");
    check_value(first->layer_values[3], AntennaMetric::kMaxCutCar, 24, "V1");
    ASSERT_EQ(second->layer_values.size(), 1u);
    check_value(second->layer_values.front(), AntennaMetric::kGateArea, 31, "M2");
  };
  test::TemporaryDirectory temporary;
  const auto lef = temporary.write("tech.lef", test::kRoutedLef);
  auto first = Database::open({.input = LefDefInput{{lef}, temporary.write("source.def", input)}});
  check(first.context().design());
  const auto output = DefDesignExporter(first.context().design()).exportText();
  EXPECT_NE(output.find("DESIGN reference NAMEMAPSTRING design_map ;"), std::string::npos);
  auto second = Database::open({.input = LefDefInput{{lef}, temporary.write("roundtrip.def", output)}});
  check(second.context().design());
  EXPECT_EQ(DefDesignExporter(second.context().design()).exportText(), output);
}

TEST(Def58ExtensionsTest, WritesScalarAntennaValuesAndRejectsMissingRequiredLayers)
{
  std::ostringstream stream;
  def_detail::DefTextOutput output{stream};
  DesignBlockTermAntenna antenna;
  antenna.values = {{.metric = AntennaMetric::kPartialMetalArea, .value = 10},
                    {.metric = AntennaMetric::kPartialMetalSideArea, .value = 11},
                    {.metric = AntennaMetric::kPartialCutArea, .value = 12},
                    {.metric = AntennaMetric::kDiffArea, .value = 13}};
  antenna.models.push_back({.values = {{.metric = AntennaMetric::kGateArea, .value = 14}}});
  def_detail::writeBlockTermAntenna(output, antenna);
  output.flush();
  EXPECT_EQ(stream.str(), "\n  + ANTENNAPINPARTIALMETALAREA 10\n  + ANTENNAPINPARTIALMETALSIDEAREA 11"
                          "\n  + ANTENNAPINPARTIALCUTAREA 12\n  + ANTENNAPINDIFFAREA 13"
                          "\n  + ANTENNAMODEL OXIDE1\n  + ANTENNAPINGATEAREA 14");
  for (const auto metric : {AntennaMetric::kMaxAreaCar, AntennaMetric::kMaxSideAreaCar, AntennaMetric::kMaxCutCar}) {
    EXPECT_THROW(def_detail::writeDefAntennaModelValue(output, AntennaValue{.metric = metric, .value = 1}), std::logic_error);
  }
  constexpr auto minimum = std::numeric_limits<int32_t>::min();
  constexpr auto maximum = std::numeric_limits<int32_t>::max();
  EXPECT_EQ(def_detail::defAntennaInteger(minimum, AntennaMetric::kGateArea), minimum);
  EXPECT_EQ(def_detail::defAntennaInteger(maximum, AntennaMetric::kGateArea), maximum);
  for (const double value : {std::numeric_limits<double>::infinity(), 1.5, minimum - 1.0, maximum + 1.0}) {
    EXPECT_THROW(def_detail::defAntennaInteger(value, AntennaMetric::kGateArea), std::logic_error);
  }
}

TEST(Def58ExtensionsTest, QuotesPropertyStringsAcrossOutputBufferBoundaries)
{
  std::ostringstream stream;
  def_detail::DefTextOutput output{stream};
  const std::string prefix(65534, 'a');
  def_detail::writeDefString(output, prefix + "\"quoted\"\\path");
  output.flush();
  EXPECT_EQ(stream.str(), "\"" + prefix + "\\\"quoted\\\"\\\\path\"");
}

TEST(Def58ExtensionsTest, RoutedDefAcceptedByOpenRoad)
{
  test::TemporaryDirectory temporary;
  const auto lef = temporary.write("tech.lef", test::kRoutedLef);
  const auto input = temporary.write("source.def", test::kRoutedDef);
  const auto output = temporary.path("roundtrip.def");
  auto first = Database::open({.input = LefDefInput{{lef}, input}});
  first.writeDef(output);
  auto second = Database::open({.input = LefDefInput{{lef}, output}});
  EXPECT_EQ(DefDesignExporter(second.context().design()).exportText(), test::read(output));

#if defined(WP06B2_OPENROAD) || defined(WP06B2_SIZER)
  const auto verify_reader = [&](const char* executable, const char* arguments, const char* log_name) {
    const auto command = "cd \"" + temporary.path(".").string() + "\" && \"" + executable + "\" " + arguments + " > " + log_name + " 2>&1";
    const int status = std::system(command.c_str());
    const auto log = test::read(temporary.path(log_name));
    EXPECT_EQ(status, 0) << log;
    EXPECT_NE(log.find("WP06B2_DEF_ACCEPTED"), std::string::npos) << log;
    EXPECT_EQ(log.find("[ERROR"), std::string::npos) << log;
  };
#endif
#ifdef WP06B2_OPENROAD
  temporary.write("read.tcl", R"(read_lef tech.lef
read_def roundtrip.def
set block [ord::get_db_block]
if {[$block getName] ne "top"} {error {wrong DEF block}}
puts WP06B2_DEF_ACCEPTED
)");
  verify_reader(WP06B2_OPENROAD, "-no_init -exit read.tcl", "openroad.log");
#endif
#ifdef WP06B2_SIZER
  temporary.write("gate.env", "-lef tech.lef\n");
  temporary.write("gate.cmd", "-top top\n-def roundtrip.def\n-sdc gate.sdc\n-noSPEF\n-legalize_only\n");
  // Sizer sources the SDC immediately after OpenROAD reads the DEF.
  temporary.write("gate.sdc", "puts WP06B2_DEF_ACCEPTED\nexit 0\n");
  verify_reader(WP06B2_SIZER, "-env gate.env -f gate.cmd", "sizer.log");
#endif
}

}  // namespace
}  // namespace eccdb
