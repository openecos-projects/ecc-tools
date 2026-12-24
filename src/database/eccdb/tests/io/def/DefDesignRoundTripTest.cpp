// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <algorithm>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <streambuf>
#include <string>
#include <string_view>
#include <utility>

#include "def/DefDesignExporter.h"
#include "def/DefDesignImporter.h"
#include "def/detail/DefExportWriter.h"
#include "def/detail/DefImportContext.h"
#include "defrData.hpp"
#include "design/floorplan/model/DefFloorplanComponents.h"
#include "library/LibraryStore.h"
#include "tech/layer/TechLayerTypes.h"
#include "tech/cut_layer/model/CutLayerComponents.h"
#include "tech/non_default_rule/model/NonDefaultRuleComponents.h"
#include "tech/routing_layer/model/RoutingLayerComponents.h"
#include "tech/via_master/model/ViaMasterComponents.h"
#include "tech/via_rule_generate/model/ViaRuleGenerateComponents.h"

#include "ComplexDefFixture.h"

namespace eccdb {
namespace def_detail {
void appendDefPinAntennaLayerValue(DesignBlockTermAntenna& target, AntennaMetric metric, int value, bool has_layer,
                                   const char* layer);
void directParsePinAntenna(const LefDefParser::defiPin& source, DesignBlockTermAntenna& target);
}

namespace {

class RejectingStreamBuffer : public std::streambuf
{
 protected:
  std::streamsize xsputn(const char*, std::streamsize) override { return 0; }
  int_type overflow(int_type) override { return traits_type::eof(); }
};

using DefDesignRoundTripTest = test::ComplexDefFixture;
using test::kComplexDef;
using test::expectComplexRouting;

constexpr std::string_view kLocalVia12 = R"DEF(VIAS 1 ;
- LOCAL12
  + RECT M1 ( -5 -5 ) ( 5 5 )
  + RECT V1 ( -2 -2 ) ( 2 2 )
  + RECT M2 ( -5 -5 ) ( 5 5 )
  ;
END VIAS
)DEF";

std::string routingDef(std::string_view sections, std::string_view version = "5.8")
{
  std::string text = "VERSION ";
  text += version;
  text += " ;\nDESIGN route_semantics ;\n"
          "UNITS DISTANCE MICRONS 1000 ;\n"
          "DIEAREA ( 0 0 ) ( 1000 1000 ) ;\n";
  text += sections;
  text += "\nEND DESIGN\n";
  return text;
}

std::string singleRouteDef(std::string_view route, std::string_view via_section = {})
{
  std::string text{via_section};
  text += "NETS 1 ;\n- signal + ROUTED ";
  text += route;
  text += " ;\nEND NETS";
  return routingDef(text);
}

TEST_F(DefDesignRoundTripTest, PreservesPinOrderAcrossReloadAndTerminalReplacement)
{
  constexpr std::string_view input = R"DEF(VERSION 5.8 ;
DESIGN ordered ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 1000 1000 ) ;
PINS 3 ;
- z + NET z + DIRECTION INPUT + LAYER M1 ( -5 -5 ) ( 5 5 ) + FIXED ( 5 40 ) N ;
- a + NET a + DIRECTION OUTPUT ;
- b + NET b + DIRECTION INPUT ;
END PINS
NETS 3 ;
- z ( PIN z ) ;
- a ( PIN a ) ;
- b ( PIN b ) ;
END NETS
END DESIGN
)DEF";
  DesignStore first(tech, library.libraryRegistry());
  DefDesignImporter(first).import(writeInput(input, "eccdb_pin_order.def"));
  const auto pins = [](const DesignStore& design) {
    const auto text = DefDesignExporter(design).exportText();
    const auto start = text.find("PINS ");
    return text.substr(start, text.find("END PINS", start) - start);
  };
  const auto original = pins(first);
  ASSERT_NE(original.find("- b\n"), std::string::npos);
  EXPECT_LT(original.find("- z\n"), original.find("- a\n"));
  EXPECT_LT(original.find("- a\n"), original.find("- b\n"));
  EXPECT_NE(original.find("FIXED ( 5 40 ) N"), std::string::npos);

  auto& netlist = first.netlistStorage();
  const auto old = netlist.findBlockTerm("a");
  const auto net = netlist.blockTerm(old).net;
  netlist.disconnect(old);
  ASSERT_TRUE(netlist.destroyBlockTerm(old));
  netlist.connect(netlist.createBlockTerm({.name = "a", .direction = DesignBlockTermDirection::kOutput}), net);
  DesignStore second(tech, library.libraryRegistry());
  DefDesignImporter(second).import(writeInput(DefDesignExporter(first).exportText(), "eccdb_pin_order_reloaded.def"));
  EXPECT_EQ(pins(second), pins(first));
}

TEST_F(DefDesignRoundTripTest, RollbackPreservesRootEntityWithBlockPinComponent)
{
  DesignStore design{tech, library.libraryRegistry()};
  auto& registry = design.designRegistry().registry();
  const auto root = design.rootId().entity();
  registry.emplace<DesignBlockPin>(root);

  DefDesignImporter importer(design);
  EXPECT_THROW(importer.import({}), std::invalid_argument);

  EXPECT_TRUE(registry.valid(root));
  EXPECT_TRUE((registry.all_of<DesignRoot, DesignBlockPin>(root)));
}

TEST_F(DefDesignRoundTripTest, RollbackSkipsStaleBlockPinEntityReferences)
{
  DesignStore design{tech, library.libraryRegistry()};
  auto& registry = design.designRegistry().registry();
  const auto root = design.rootId().entity();
  const auto stale = registry.create();
  registry.emplace<DesignBlockPin>(stale);
  registry.storage<DesignEntity>().erase(stale);
  ASSERT_FALSE(registry.valid(stale));

  DefDesignImporter importer(design);
  EXPECT_THROW(importer.import({}), std::invalid_argument);

  EXPECT_TRUE(registry.valid(root));
  EXPECT_TRUE(registry.all_of<DesignRoot>(root));
  EXPECT_TRUE(registry.all_of<DesignBlockPin>(stale));
}

TEST_F(DefDesignRoundTripTest, PreservesComponentAndRegularNetOrderAcrossReloads)
{
  constexpr std::string_view input = R"DEF(VERSION 5.8 ;
DESIGN ordered ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 1000 1000 ) ;
COMPONENTS 3 ;
- z INVX1 + PLACED ( 30 40 ) N ;
- a INVX1 ;
- b INVX1 ;
END COMPONENTS
PINS 1 ;
- out + NET last + DIRECTION OUTPUT ;
END PINS
NETS 3 ;
- mid ( z Y ) ( a A ) ;
- last ( b Y ) ( PIN out ) ;
- next ( a Y ) ( b A ) ;
END NETS
END DESIGN
)DEF";
  std::string source(input);
  for (int round = 0; round < 2; ++round) {
    SCOPED_TRACE(round);
    DesignStore design(tech, library.libraryRegistry());
    DefDesignImporter(design).import(writeInput(source, "eccdb_placement_order.def"));
    source = DefDesignExporter(design).exportText();
    const auto z = source.find("- z INVX1");
    const auto a = source.find("- a INVX1");
    const auto b = source.find("- b INVX1");
    ASSERT_NE(b, std::string::npos);
    EXPECT_LT(z, a);
    EXPECT_LT(a, b);
    const auto mid = source.find("- mid");
    const auto last = source.find("- last");
    const auto next = source.find("- next");
    ASSERT_NE(next, std::string::npos);
    EXPECT_LT(mid, last);
    EXPECT_LT(last, next);
  }
}

TEST_F(DefDesignRoundTripTest, WritesRegularNetPortsFirstAndKeepsOrderWithinEachGroup)
{
  std::string source = R"DEF(VERSION 5.8 ;
DESIGN endpoint_order ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 1000 1000 ) ;
COMPONENTS 2 ;
- a INVX1 ;
- z INVX1 ;
END COMPONENTS
PINS 2 ;
- out_a + NET fanout + DIRECTION OUTPUT ;
- out_z + NET fanout + DIRECTION OUTPUT ;
END PINS
NETS 1 ;
- fanout ( z Y ) ( PIN out_z ) ( a A ) ( PIN out_a ) ;
END NETS
END DESIGN
)DEF";
  for (int round = 0; round < 2; ++round) {
    SCOPED_TRACE(round);
    DesignStore design(tech, library.libraryRegistry());
    DefDesignImporter(design).import(writeInput(source, "eccdb_endpoint_order.def"));
    source = DefDesignExporter(design).exportText();
    EXPECT_NE(source.find("- fanout\n  ( PIN out_z )\n  ( PIN out_a )\n  ( z Y )\n  ( a A )"), std::string::npos);
  }
}

TEST_F(DefDesignRoundTripTest, PreservesExportedOrderAfterRemovingMiddleRecords)
{
  constexpr std::string_view input = R"DEF(VERSION 5.8 ;
DESIGN edited ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 1000 1000 ) ;
COMPONENTS 3 ;
- z INVX1 ;
- spare INVX1 ;
- a INVX1 ;
END COMPONENTS
NETS 3 ;
- first ( z Y ) ;
- unused ;
- second ( a A ) ;
END NETS
END DESIGN
)DEF";
  DesignStore first(tech, library.libraryRegistry());
  DefDesignImporter(first).import(writeInput(input, "eccdb_edited_before.def"));
  auto& netlist = first.netlistStorage();
  ASSERT_TRUE(netlist.destroyNet(netlist.findRegularNet("unused")));
  ASSERT_TRUE(netlist.destroyInstance(netlist.findInstance("spare")));
  const auto edited = DefDesignExporter(first).exportText();
  EXPECT_EQ(edited.find("spare"), std::string::npos);
  EXPECT_EQ(edited.find("unused"), std::string::npos);

  DesignStore second(tech, library.libraryRegistry());
  DefDesignImporter(second).import(writeInput(edited, "eccdb_edited_after.def"));
  const auto reloaded = DefDesignExporter(second).exportText();
  EXPECT_EQ(reloaded, edited);
}

TEST_F(DefDesignRoundTripTest, PreservesCompactSpecialNetWildcardConnections)
{
  constexpr std::string_view input = R"DEF(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN wildcard ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 1000 1000 ) ;
COMPONENTS 2 ;
- u1 INVX1 ;
- u2 INVX1 ;
END COMPONENTS
SPECIALNETS 2 ;
- VDD ( * A ) ( u1 Y ) + USE POWER ;
- VSS ( u2 A ) + USE GROUND ;
END SPECIALNETS
END DESIGN
)DEF";
  DesignStore first(tech, library.libraryRegistry());
  DefDesignImporter(first).import(writeInput(input, "eccdb_wildcard_source.def"));
  const auto verify = [](const DesignStore& design) {
    const auto& netlist = design.netlistStorage();
    const auto vdd = netlist.findSpecialNet("VDD");
    const auto vss = netlist.findSpecialNet("VSS");
    ASSERT_TRUE(vdd);
    ASSERT_TRUE(vss);
    const auto* wildcard = netlist.specialNetWildcard(vdd);
    ASSERT_NE(wildcard, nullptr);
    ASSERT_EQ(wildcard->selectors.size(), 1u);
    EXPECT_EQ(wildcard->selectors.front().term_name, "A");
    EXPECT_EQ(netlist.instanceTerms(vdd).size(), 1u);
    EXPECT_EQ(netlist.resolvedInstanceTerms(vdd).size(), 2u);
    const auto u1 = netlist.findInstance("u1");
    const auto u2 = netlist.findInstance("u2");
    EXPECT_EQ(netlist.specialNetForInstanceTerm(netlist.findInstanceTerm(u1, "A")), vdd);
    EXPECT_EQ(netlist.specialNetForInstanceTerm(netlist.findInstanceTerm(u2, "A")), vss);
  };
  verify(first);
  const auto output = DefDesignExporter(first).exportText();
  EXPECT_NE(output.find("( * A )"), std::string::npos);
  EXPECT_EQ(output.find("( u1 A )"), std::string::npos);
  DesignStore second(tech, library.libraryRegistry());
  DefDesignImporter(second).import(writeInput(output, "eccdb_wildcard_roundtrip.def"));
  verify(second);
}

TEST_F(DefDesignRoundTripTest, RoundTripsCutLayerBlockageWithSpacing)
{
  const auto input = writeInput(R"DEF(VERSION 5.8 ;
DESIGN cuts ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 1000 1000 ) ;
BLOCKAGES 1 ;
- LAYER V1 + SPACING 17 RECT ( 10 20 ) ( 30 40 ) ;
END BLOCKAGES
END DESIGN
)DEF", "eccdb_cut_blockage.def");
  DesignStore first{tech, library.libraryRegistry()};
  DefDesignImporter(first).import(input);
  const auto output = DefDesignExporter(first).exportText();
  EXPECT_NE(output.find("LAYER V1"), std::string::npos);
  DesignStore second{tech, library.libraryRegistry()};
  DefDesignImporter(second).import(writeInput(output, "eccdb_cut_blockage_roundtrip.def"));
  for (const auto* design : {&first, &second}) {
    const auto& storage = design->constraintStorage();
    ASSERT_EQ(storage.blockageCount(), 1u);
    const auto& blockage = storage.blockage(storage.blockages().front());
    EXPECT_TRUE(tech.registry().all_of<TechCutLayer>(blockage.layer.entity()));
    EXPECT_EQ(blockage.spacing, 17);
    EXPECT_EQ(blockage.geometry.rects, (std::vector<Rect>{{10, 20, 30, 40}}));
  }
}

TEST_F(DefDesignRoundTripTest, ImportsAndExportsComplexNewVirtualFlushAndViaPathTokens)
{
  const auto input = writeInput(kComplexDef, "eccdb_complex_input.def");
  DesignStore first{tech, library.libraryRegistry()};
  DefDesignImporter importer(first);
  importer.import(input);
  EXPECT_TRUE(importer.diagnostics().empty());

  EXPECT_EQ(first.globalStorage().info().name, "top");
  EXPECT_EQ(first.floorplanStorage().rowCount(), 1u);
  EXPECT_EQ(first.floorplanStorage().trackGridCount(), 1u);
  EXPECT_EQ(first.floorplanStorage().gcellGridCount(), 1u);
  const auto& first_row = first.floorplanStorage().row(first.floorplanStorage().rows().front());
  EXPECT_EQ(first_row.step_x, 20);
  EXPECT_NE(first_row.flags & DesignRowFlag::kHasDo, 0u);
  EXPECT_EQ(first_row.flags & DesignRowFlag::kHasStep, 0u);
  ASSERT_EQ(first_row.properties.size(), 2u);
  EXPECT_EQ(first_row.properties[0].name, "ROW_KIND");
  EXPECT_EQ(first_row.properties[0].value, "logic");
  EXPECT_EQ(first_row.properties[0].type, DesignPropertyType::kString);
  EXPECT_EQ(first_row.properties[1].type, DesignPropertyType::kInteger);
  EXPECT_EQ(first.netlistStorage().instanceCount(), 1u);
  EXPECT_EQ(first.netlistStorage().blockTermCount(), 1u);
  EXPECT_EQ(first.netlistStorage().netCount(), 2u);
  EXPECT_EQ(first.routingStorage().viaCount(), 1u);
  EXPECT_EQ(first.constraintStorage().regionCount(), 1u);
  EXPECT_EQ(first.constraintStorage().groupCount(), 1u);
  EXPECT_EQ(first.constraintStorage().blockageCount(), 1u);
  const auto& blockage = first.constraintStorage().blockage(first.constraintStorage().blockages().front());
  EXPECT_NE(blockage.flags & DesignBlockageFlag::kSlots, 0u);
  EXPECT_NE(blockage.flags & DesignBlockageFlag::kExceptPgNet, 0u);
  EXPECT_EQ(blockage.spacing, 5);
  EXPECT_EQ(blockage.mask, 2u);
  ASSERT_EQ(blockage.geometry.polygons.size(), 1u);
  const auto io_pin_id = first.netlistStorage().findBlockTerm("IN");
  ASSERT_TRUE(io_pin_id);
  const auto& io_pin = first.netlistStorage().blockTerm(io_pin_id);
  ASSERT_EQ(io_pin.pins.size(), 2u);
  const auto& first_bpin = first.netlistStorage().blockPin(io_pin.pins[0]);
  const auto& second_bpin = first.netlistStorage().blockPin(io_pin.pins[1]);
  ASSERT_EQ(first_bpin.rectangles.size(), 1u);
  ASSERT_EQ(first_bpin.vias.size(), 1u);
  const auto& first_rectangle = first_bpin.rectangles[0];
  const auto& first_via = first_bpin.vias[0];
  EXPECT_EQ(first_rectangle.mask, 2u);
  EXPECT_EQ(first_rectangle.spacing, 4);
  EXPECT_EQ(first_via.top_mask, 1u);
  EXPECT_EQ(first_via.cut_mask, 2u);
  EXPECT_EQ(first_via.bottom_mask, 3u);
  ASSERT_EQ(second_bpin.polygons.size(), 1u);
  EXPECT_EQ(second_bpin.polygons[0].design_rule_width, 6);
  const auto instance_id = first.netlistStorage().findInstance("u1");
  ASSERT_TRUE(instance_id);
  const auto& instance = first.netlistStorage().instance(instance_id);
  EXPECT_NE(instance.flags & DesignInstanceFlag::kHasRegion, 0u);
  EXPECT_NE(instance.flags & DesignInstanceFlag::kHasHalo, 0u);
  EXPECT_NE(instance.flags & DesignInstanceFlag::kHaloSoft, 0u);
  EXPECT_NE(instance.flags & DesignInstanceFlag::kHasRouteHalo, 0u);
  EXPECT_EQ(first.constraintStorage().region(instance.region).name, "FENCE");
  EXPECT_EQ(instance.halo.left, 10);
  EXPECT_EQ(instance.halo.bottom, 20);
  EXPECT_EQ(instance.halo.right, 30);
  EXPECT_EQ(instance.halo.top, 40);
  EXPECT_EQ(instance.route_halo.distance, 50);
  const auto net_id = first.netlistStorage().findRegularNet("n1");
  ASSERT_TRUE(net_id);
  const auto& net = first.netlistStorage().net(net_id);
  EXPECT_NE(net.flags & DesignNetFlag::kHasNonDefaultRule, 0u);
  EXPECT_EQ(tech.registry().get<const TechNonDefaultRule>(net.non_default_rule.entity()).name, "WIDE");
  expectComplexRouting(first);

  DefDesignExporter exporter(first);
  const auto text = exporter.exportText();
  std::ostringstream streamed;
  exporter.write(streamed);
  EXPECT_EQ(streamed.str(), text);
  EXPECT_EQ(exporter.exportText(), text);
  EXPECT_NE(text.find(" NEW M1"), std::string::npos);
  EXPECT_NE(text.find("( 0 100 ) VIRTUAL ( 50 * ) ( 100 * 5 )"), std::string::npos);
  EXPECT_NE(text.find("NEW M1 TAPER ( 100 100 ) ( * 300 )"), std::string::npos);
  EXPECT_NE(text.find("( 0 200 ) ( 100 * )"), std::string::npos);
  EXPECT_NE(text.find(" RECT ( -2 -2 2 2 )"), std::string::npos);
  EXPECT_NE(text.find(" DO 2 BY 3 STEP 40 50"), std::string::npos);
  EXPECT_NE(text.find("+ REGION FENCE"), std::string::npos);
  EXPECT_NE(text.find("+ HALO SOFT 10 20 30 40"), std::string::npos);
  EXPECT_NE(text.find("+ ROUTEHALO 50 M1 M1"), std::string::npos);
  EXPECT_NE(text.find("+ NONDEFAULTRULE WIDE"), std::string::npos);
  EXPECT_NE(text.find("+ LAYER M1 MASK 2 SPACING 4"), std::string::npos);
  EXPECT_NE(text.find("+ VIA LOCAL MASK 123"), std::string::npos);
  EXPECT_NE(text.find("+ POLYGON M1 DESIGNRULEWIDTH 6"), std::string::npos);
  EXPECT_NE(text.find("+ SLOTS"), std::string::npos);
  EXPECT_NE(text.find("+ EXCEPTPGNET"), std::string::npos);
  EXPECT_NE(text.find("+ SPACING 5"), std::string::npos);
  EXPECT_NE(text.find("POLYGON ( 500 500 )"), std::string::npos);
  EXPECT_NE(text.find("+ FIXED + SHAPE RING + MASK 2 + POLYGON M1"), std::string::npos);
  EXPECT_NE(text.find("+ SHIELD n1 + SHAPE BLOCKRING + RECT M1"), std::string::npos);
  EXPECT_NE(text.find("+ COVER + MASK 123 + VIA LOCAL FN"), std::string::npos);
  EXPECT_NE(text.find("+ ORIGINAL source_n1"), std::string::npos);
  EXPECT_NE(text.find("+ PATTERN STEINER"), std::string::npos);
  EXPECT_NE(text.find("+ ESTCAP 1.25"), std::string::npos);
  EXPECT_NE(text.find("+ FREQUENCY 60.5"), std::string::npos);
  EXPECT_NE(text.find("+ VOLTAGE 900"), std::string::npos);
  EXPECT_NE(text.find("+ SPACING M1 12 RANGE 20 40"), std::string::npos);
  EXPECT_NE(text.find("ROW ROW0 CORE 0 0 N DO 10 BY 1 + PROPERTY ROW_KIND \"logic\" ROW_INDEX 2"), std::string::npos);

  const auto output = std::filesystem::path(testing::TempDir()) / "eccdb_complex_output.def";
  exporter.write(output);
  DesignStore second{tech, library.libraryRegistry()};
  DefDesignImporter reimporter(second);
  reimporter.import(output);
  EXPECT_TRUE(reimporter.diagnostics().empty());
  const auto& second_row = second.floorplanStorage().row(second.floorplanStorage().rows().front());
  EXPECT_EQ(second_row.step_x, 20);
  EXPECT_EQ(second_row.flags & DesignRowFlag::kHasStep, 0u);
  ASSERT_EQ(second_row.properties.size(), 2u);
  EXPECT_EQ(second_row.properties[0].value, "logic");
  EXPECT_EQ(second_row.properties[1].value, "2");
  expectComplexRouting(second);
  EXPECT_EQ(second.netlistStorage().instanceCount(), first.netlistStorage().instanceCount());
  EXPECT_EQ(second.netlistStorage().instanceTermCount(), first.netlistStorage().instanceTermCount());
  EXPECT_EQ(second.routingStorage().wireCount(), first.routingStorage().wireCount());
  const auto second_instance = second.netlistStorage().findInstance("u1");
  ASSERT_TRUE(second_instance);
  EXPECT_EQ(second.netlistStorage().instance(second_instance).region_bounds, instance.region_bounds);
  EXPECT_EQ(second.netlistStorage().instance(second_instance).halo.left, instance.halo.left);
  EXPECT_EQ(second.netlistStorage().instance(second_instance).route_halo.distance, instance.route_halo.distance);
  const auto second_net = second.netlistStorage().findRegularNet("n1");
  ASSERT_TRUE(second_net);
  EXPECT_EQ(second.netlistStorage().net(second_net).non_default_rule, net.non_default_rule);
  const auto second_io_pin = second.netlistStorage().findBlockTerm("IN");
  ASSERT_TRUE(second_io_pin);
  EXPECT_EQ(second.netlistStorage().blockTerm(second_io_pin).pins.size(), io_pin.pins.size());
}

TEST_F(DefDesignRoundTripTest, PreservesZeroDistanceRouteHaloAndClearsParserPresenceBetweenComponents)
{
  constexpr std::string_view input = R"DEF(VERSION 5.8 ;
DESIGN route_halo ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 2000 2000 ) ;
COMPONENTS 3 ;
- zero INVX1 + ROUTEHALO 0 M1 M2 + PLACED ( 100 200 ) N ;
- absent INVX1 + PLACED ( 200 200 ) N ;
- positive INVX1 + ROUTEHALO 5 M1 M2 + PLACED ( 300 200 ) N ;
END COMPONENTS
END DESIGN
)DEF";
  DesignStore first{tech, library.libraryRegistry()};
  DefDesignImporter(first).import(writeInput(input, "eccdb_zero_route_halo_input.def"));
  const auto& zero = first.netlistStorage().instance(first.netlistStorage().findInstance("zero"));
  EXPECT_NE(zero.flags & DesignInstanceFlag::kHasRouteHalo, 0u);
  EXPECT_EQ(zero.route_halo.distance, 0);
  EXPECT_NE(zero.route_halo.min_layer, zero.route_halo.max_layer);
  EXPECT_EQ(first.netlistStorage().instance(first.netlistStorage().findInstance("absent")).flags
                & DesignInstanceFlag::kHasRouteHalo,
            0u);
  EXPECT_EQ(first.netlistStorage().instance(first.netlistStorage().findInstance("positive")).route_halo.distance, 5);

  const auto text = DefDesignExporter(first).exportText();
  EXPECT_NE(text.find("+ ROUTEHALO 0 M1 M2"), std::string::npos);
  DesignStore second{tech, library.libraryRegistry()};
  DefDesignImporter(second).import(writeInput(text, "eccdb_zero_route_halo_roundtrip.def"));
  const auto& reread = second.netlistStorage().instance(second.netlistStorage().findInstance("zero"));
  EXPECT_NE(reread.flags & DesignInstanceFlag::kHasRouteHalo, 0u);
  EXPECT_EQ(reread.route_halo.distance, 0);
  EXPECT_EQ(reread.route_halo.min_layer, zero.route_halo.min_layer);
  EXPECT_EQ(reread.route_halo.max_layer, zero.route_halo.max_layer);
  EXPECT_EQ(second.netlistStorage().instance(second.netlistStorage().findInstance("absent")).flags
                & DesignInstanceFlag::kHasRouteHalo,
            0u);
}

TEST_F(DefDesignRoundTripTest, EditedDisconnectedShapesExportAsNewPathsWithoutAddingCopper)
{
  const auto input = writeInput(singleRouteDef("M1 ( 0 0 ) ( 100 0 ) ( 100 100 )"), "shape_edit_input.def");
  DesignStore design{tech, library.libraryRegistry()};
  DefDesignImporter{design}.import(input);
  auto& routing = design.routingStorage();
  const auto net = design.netlistStorage().findNet("signal");
  ASSERT_TRUE(net);
  const auto wire = routing.wires(net).front();
  const auto ids = routing.shapeIds(wire);
  ASSERT_EQ(ids.size(), 2u);

  auto edited = routing.shape(ids[1]);
  auto& segment = std::get<DesignRouteSegment>(edited.geometry);
  segment.begin.position = {200, 0};
  segment.end.position = {200, 100};
  routing.updateShape(ids[1], edited);
  EXPECT_EQ(routing.shapeIds(wire), ids);
  EXPECT_EQ(routing.shapeIds(wire).size(), 2u);

  const auto text = DefDesignExporter{design}.exportText();
  EXPECT_NE(text.find("NEW M1"), std::string::npos);
  DesignStore restored{tech, library.libraryRegistry()};
  DefDesignImporter{restored}.import(writeInput(text, "shape_edit_output.def"));
  const auto restored_net = restored.netlistStorage().findNet("signal");
  ASSERT_TRUE(restored_net);
  const auto restored_wire = restored.routingStorage().wires(restored_net).front();
  const auto& restored_ids = restored.routingStorage().shapeIds(restored_wire);
  ASSERT_EQ(restored_ids.size(), 2u);
  for (std::size_t index = 0; index < ids.size(); ++index) {
    const auto expected = std::get<DesignRouteSegment>(routing.shape(ids[index]).geometry);
    const auto actual = std::get<DesignRouteSegment>(restored.routingStorage().shape(restored_ids[index]).geometry);
    EXPECT_EQ(actual.begin.position, expected.begin.position);
    EXPECT_EQ(actual.end.position, expected.end.position);
    EXPECT_EQ(restored.routingStorage().shape(restored_ids[index]).layer, routing.shape(ids[index]).layer);
  }
}

TEST_F(DefDesignRoundTripTest, KeepsDefinedViaBetweenSegmentsInOnePath)
{
  const auto input = writeInput(singleRouteDef("M1 ( 100 100 ) ( 200 100 ) LOCAL12 ( 200 300 )", kLocalVia12),
                                "eccdb_cross_layer_path.def");
  DesignStore design{tech, library.libraryRegistry()};
  DefDesignImporter(design).import(input);

  const auto local_via = design.routingStorage().findVia("LOCAL12");
  ASSERT_TRUE(local_via);
  const auto& via_geometry = design.routingStorage().via(local_via).rectangles;
  ASSERT_EQ(via_geometry.size(), 3u);
  EXPECT_EQ(tech.registry().get<const TechLayerInfo>(via_geometry[0].layer.entity()).name, "M1");
  EXPECT_EQ(tech.registry().get<const TechLayerInfo>(via_geometry[2].layer.entity()).name, "M2");

  const auto net = design.netlistStorage().findRegularNet("signal");
  ASSERT_TRUE(net);
  const auto wires = design.routingStorage().wires(net);
  ASSERT_EQ(wires.size(), 1u);
  const auto& wire_shapes = design.routingStorage().shapeIds(wires.front());
  ASSERT_EQ(wire_shapes.size(), 3u);
  const auto local_via_shape = std::find_if(wire_shapes.begin(), wire_shapes.end(), [&](const auto shape_id) {
    return std::holds_alternative<DesignRouteVia>(design.routingStorage().shape(shape_id).geometry);
  });
  ASSERT_NE(local_via_shape, wire_shapes.end());
  const auto via_shape = std::get<DesignRouteVia>(design.routingStorage().shape(*local_via_shape).geometry);
  EXPECT_EQ(via_shape.via.design_via, local_via);
  EXPECT_EQ(via_shape.origin.position, (Point{200, 100}));
  const auto final_segment = std::find_if(wire_shapes.begin(), wire_shapes.end(), [&](const auto shape_id) {
    const auto shape = design.routingStorage().shape(shape_id);
    const auto* segment = std::get_if<DesignRouteSegment>(&shape.geometry);
    return segment != nullptr && segment->end.position == Point{200, 300};
  });
  ASSERT_NE(final_segment, wire_shapes.end());

  const auto output = DefDesignExporter(design).exportText();
  const auto via = output.find(" LOCAL12", output.find("NETS 1 ;"));
  ASSERT_NE(via, std::string::npos);
  EXPECT_NE(output.find("( * 300 )", via), std::string::npos);

  DesignStore reimported{tech, library.libraryRegistry()};
  DefDesignImporter(reimported).import(writeInput(output, "eccdb_cross_layer_path_roundtrip.def"));
  const auto reimported_net = reimported.netlistStorage().findRegularNet("signal");
  ASSERT_TRUE(reimported_net);
  const auto reimported_wire = reimported.routingStorage().wires(reimported_net);
  ASSERT_EQ(reimported_wire.size(), 1u);
  const auto& reimported_shapes = reimported.routingStorage().shapeIds(reimported_wire.front());
  ASSERT_EQ(reimported_shapes.size(), 3u);
  const auto reimported_via = std::find_if(reimported_shapes.begin(), reimported_shapes.end(), [&](const auto shape_id) {
    return std::holds_alternative<DesignRouteVia>(reimported.routingStorage().shape(shape_id).geometry);
  });
  ASSERT_NE(reimported_via, reimported_shapes.end());
  EXPECT_EQ(std::get<DesignRouteVia>(reimported.routingStorage().shape(*reimported_via).geometry).via.design_via,
            reimported.routingStorage().findVia("LOCAL12"));
  const auto reimported_segment = std::find_if(reimported_shapes.begin(), reimported_shapes.end(), [&](const auto shape_id) {
    const auto shape = reimported.routingStorage().shape(shape_id);
    const auto* segment = std::get_if<DesignRouteSegment>(&shape.geometry);
    return segment != nullptr && segment->end.position == Point{200, 300};
  });
  ASSERT_NE(reimported_segment, reimported_shapes.end());
}

TEST_F(DefDesignRoundTripTest, PreservesRectAfterViaAtTheSamePoint)
{
  const auto input = writeInput(singleRouteDef("M1 ( 100 100 ) RECT ( -4 -4 4 4 ) LOCAL12 RECT ( -2 -2 2 2 ) ( 100 200 )",
                                             kLocalVia12),
                                "eccdb_rect_after_via.def");
  DesignStore design{tech, library.libraryRegistry()};
  DefDesignImporter(design).import(input);

  const auto& routing = design.routingStorage();
  const auto wires = routing.wires(design.netlistStorage().findRegularNet("signal"));
  ASSERT_EQ(wires.size(), 1u);
  const auto& shapes = routing.shapeIds(wires.front());
  ASSERT_EQ(shapes.size(), 4u);
  const auto& first_patch = routing.shape(shapes[0]);
  const auto& via = routing.shape(shapes[1]);
  const auto& second_patch = routing.shape(shapes[2]);
  ASSERT_TRUE(std::holds_alternative<DesignRoutePatch>(first_patch.geometry));
  ASSERT_TRUE(std::holds_alternative<DesignRouteVia>(via.geometry));
  ASSERT_TRUE(std::holds_alternative<DesignRoutePatch>(second_patch.geometry));
  EXPECT_EQ(first_patch.layer, via.layer);
  EXPECT_EQ(second_patch.layer, std::get<DesignRouteVia>(via.geometry).exit_layer);
  const auto output = DefDesignExporter(design).exportText();
  EXPECT_NE(output.find(" RECT ( -4 -4 4 4 ) LOCAL12 RECT ( -2 -2 2 2 ) ( * 200 )"), std::string::npos);
}

TEST_F(DefDesignRoundTripTest, PreservesMaskChangesWithinOnePath)
{
  const auto input = writeInput(singleRouteDef("M1 ( 100 100 ) MASK 1 ( 200 100 ) ( 300 100 ) MASK 2 ( 400 100 )"),
                                "eccdb_mid_path_masks.def");
  DesignStore design{tech, library.libraryRegistry()};
  DefDesignImporter(design).import(input);

  const auto output = DefDesignExporter(design).exportText();
  EXPECT_NE(output.find("M1 ( 100 100 ) MASK 1 ( 200 * ) ( 300 * ) MASK 2 ( 400 * )"), std::string::npos);
  EXPECT_EQ(design.routingStorage().routingStatistics().paths.count, 1u);
}

TEST_F(DefDesignRoundTripTest, RetainsSinglePointWireWithoutInventingASegment)
{
  const auto input = writeInput(singleRouteDef("M1 ( 10 20 0 )"), "eccdb_isolated_point.def");
  DesignStore design{tech, library.libraryRegistry()};
  DefDesignImporter(design).import(input);
  const auto& routing = design.routingStorage();
  const auto wires = routing.wires(design.netlistStorage().findRegularNet("signal"));
  ASSERT_EQ(wires.size(), 1u);
  const auto shapes = routing.shapeIds(wires.front());
  ASSERT_EQ(shapes.size(), 1u);
  const auto point = std::get<DesignRoutePoint>(routing.shape(shapes.front()).geometry).point;
  EXPECT_EQ(point.position, (Point{10, 20}));
  EXPECT_NE(point.flags & DesignWirePointFlag::kHasExtension, 0u);
  EXPECT_EQ(point.extension, 0);
}

TEST_F(DefDesignRoundTripTest, ChecksTranslatedPatchCoordinatesAtBothInt32Limits)
{
  const auto input = writeInput(singleRouteDef("M1 TAPERRULE WIDE ( -2147483640 2147483640 ) RECT ( -8 -2 2 7 )"),
                                "eccdb_patch_bounds.def");
  DesignStore design{tech, library.libraryRegistry()};
  DefDesignImporter(design).import(input);
  const auto& routing = design.routingStorage();
  const auto wires = routing.wires(design.netlistStorage().findRegularNet("signal"));
  ASSERT_EQ(wires.size(), 1u);
  const auto shapes = routing.shapeIds(wires.front());
  ASSERT_EQ(shapes.size(), 1u);
  const auto& shape = routing.shape(shapes.front());
  ASSERT_TRUE(std::holds_alternative<DesignRoutePatch>(shape.geometry));
  EXPECT_EQ(std::get<DesignRoutePatch>(shape.geometry).rectangle,
            (Rect{std::numeric_limits<int32_t>::min(), 2147483638, -2147483638, std::numeric_limits<int32_t>::max()}));
  ASSERT_NE(routing.shapeAttributes(shapes.front()), nullptr);
  EXPECT_EQ(routing.shapeAttributes(shapes.front())->taper_rule, "WIDE");
  const auto output = DefDesignExporter(design).exportText();
  EXPECT_NE(output.find("M1 TAPERRULE WIDE ( -2147483640 2147483640 ) RECT ( -8 -2 2 7 )"), std::string::npos);
  DesignStore restored{tech, library.libraryRegistry()};
  DefDesignImporter(restored).import(writeInput(output, "eccdb_patch_bounds_reloaded.def"));
  EXPECT_EQ(DefDesignExporter(restored).exportText(), output);

  for (const auto route : {"M1 ( -2147483640 100 ) RECT ( -9 -2 2 2 )", "M1 ( 100 2147483640 ) RECT ( -2 -2 2 8 )"}) {
    SCOPED_TRACE(route);
    DesignStore rejected{tech, library.libraryRegistry()};
    const auto invalid = writeInput(singleRouteDef(route), "eccdb_patch_overflow.def");
    EXPECT_THROW(DefDesignImporter(rejected).import(invalid), std::overflow_error);
    EXPECT_EQ(rejected.routingStorage().wireCount(), 0u);
    EXPECT_EQ(rejected.netlistStorage().netCount(), 0u);
  }
}

TEST_F(DefDesignRoundTripTest, WritesTaperOptionsOnTheCorrectSideOfTheFirstPoint)
{
  const auto input = routingDef(R"DEF(SPECIALNETS 1 ;
- supply + PATTERN BALANCED + ROUTED M1 40 ( 10 20 ) ( 40 20 ) NEW M1 60 ( 50 80 ) ( 90 80 ) ;
END SPECIALNETS
NETS 1 ;
- signal + PATTERN WIREDLOGIC + ROUTED M1 TAPER ( 0 0 ) ( 10 0 ) NEW M1 TAPERRULE WIDE ( 0 5 ) ( 20 5 ) ;
END NETS)DEF");
  DesignStore design{tech, library.libraryRegistry()};
  DefDesignImporter(design).import(writeInput(input, "eccdb_taper_options.def"));
  auto& routing = design.routingStorage();
  const auto wires = routing.wires(design.netlistStorage().findSpecialNet("supply"));
  ASSERT_EQ(wires.size(), 1u);
  const auto shapes = routing.shapeIds(wires.front());
  ASSERT_EQ(shapes.size(), 2u);
  auto first = routing.shape(shapes[0]);
  first.flags |= DesignWirePathFlag::kTaper;
  routing.updateShape(shapes[0], first);
  auto second = routing.shape(shapes[1]);
  second.flags |= DesignWirePathFlag::kHasTaperRule;
  routing.updateShape(shapes[1], second, DesignRouteShapeAttributes{.width = 60, .taper_rule = "WIDE"});
  const auto output = DefDesignExporter(design).exportText();
  EXPECT_NE(output.find("+ PATTERN BALANCED"), std::string::npos);
  EXPECT_NE(output.find("+ PATTERN WIREDLOGIC"), std::string::npos);
  EXPECT_NE(output.find("M1 40 ( 10 20 ) TAPER ( 40 * ) NEW M1 60 ( 50 80 ) TAPERRULE WIDE ( 90 * )"), std::string::npos);
  EXPECT_NE(output.find("M1 TAPER ( 0 0 ) ( 10 * ) NEW M1 TAPERRULE WIDE ( 0 5 ) ( 20 * )"), std::string::npos);
}

TEST_F(DefDesignRoundTripTest, OmitsRedundantPointsWithinTheSameSourcePath)
{
  DesignStore design{tech, library.libraryRegistry()};
  DefDesignImporter(design).import(writeInput(singleRouteDef("M1 ( 10 20 ) ( 50 20 )"), "eccdb_path_points.def"));
  auto& routing = design.routingStorage();
  const auto wires = routing.wires(design.netlistStorage().findRegularNet("signal"));
  ASSERT_EQ(wires.size(), 1u);
  const auto shapes = routing.shapeIds(wires.front());
  ASSERT_EQ(shapes.size(), 1u);
  auto point = routing.shape(shapes.front());
  const auto endpoint = std::get<DesignRouteSegment>(point.geometry).end;
  point.geometry = DesignRoutePoint{endpoint};
  const auto before = DefDesignExporter(design).exportText();
  const auto id = routing.createShape(wires.front(), point);
  EXPECT_EQ(DefDesignExporter(design).exportText(), before);
  point.geometry = DesignRoutePoint{.point = {.position = {70, 20}, .flags = DesignWirePointFlag::kVirtual}};
  routing.updateShape(id, point);
  const auto output = DefDesignExporter(design).exportText();
  EXPECT_NE(output.find("( 50 * ) VIRTUAL ( 70 * )"), std::string::npos);
}

TEST_F(DefDesignRoundTripTest, RejectsInconsistentCompactWireAttributesAndOutOfRangeDefDeltas)
{
  DesignStore design{tech, library.libraryRegistry()};
  DefDesignImporter(design).import(writeInput(routingDef("NETS 1 ; - sig ; END NETS"), "eccdb_compact_export.def"));
  auto& routing = design.routingStorage();
  const auto net = design.netlistStorage().findRegularNet("sig");
  const auto layer = TechRoutingLayerId{*tech.registry().view<const TechRoutingLayer>().begin()};
  const auto expect_rejection = [&](uint32_t flags, std::optional<DesignWirePathExtra> attributes, bool continuation,
                                    std::string_view message) {
    DesignWire wire{.net = net};
    if (continuation) {
      wire.store(0, {.layer = layer, .source_path = 0, .geometry = DesignRoutePoint{.point = {.position = {10, 20}}}}, {});
    }
    const DesignRouteSegment segment{.begin = {.position = {10, 20}}, .end = {.position = {20, 20}}};
    wire.store(continuation ? 1u : 0u, {.layer = layer, .flags = flags, .source_path = 0, .geometry = segment}, attributes);
    const auto id = routing.createWire(std::move(wire));
    try {
      static_cast<void>(DefDesignExporter(design).exportText());
      ADD_FAILURE() << "Accepted a malformed compact wire";
    } catch (const std::logic_error& error) {
      EXPECT_EQ(error.what(), message);
    }
    EXPECT_TRUE(routing.destroyWire(id));
  };
  expect_rejection(DesignWirePathFlag::kHasMask, {}, false, "route Shape has value flags but no attributes during DEF export");
  expect_rejection(DesignWirePathFlag::kHasMask, {}, true, "route Shape has MASK flag but no attributes during DEF export");
  expect_rejection(DesignWirePathFlag::kHasWidth, DesignWirePathExtra{.width = 30}, false,
                   "SPECIALNET paths require WIDTH and regular NET paths must use layer/NDR width");
  expect_rejection(DesignWirePathFlag::kHasShape, DesignWirePathExtra{.shape = "STRIPE"}, false,
                   "regular NET path cannot contain SPECIALNET SHAPE");
  for (const auto anchor : {std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max()}) {
    DesignWire wire{.net = net};
    const DesignRoutePatch patch{.anchor = {.position = {anchor, 0}}, .rectangle = {-2, -2, 2, 2}};
    wire.store(0, {.layer = layer, .source_path = 0, .geometry = patch}, {});
    const auto id = routing.createWire(std::move(wire));
    EXPECT_THROW(static_cast<void>(DefDesignExporter(design).exportText()), std::overflow_error);
    EXPECT_TRUE(routing.destroyWire(id));
  }
  EXPECT_EQ(routing.wireCount(), 0u);
}

TEST_F(DefDesignRoundTripTest, RejectsInvalidMustJoinRecordsDuringExport)
{
  DesignStore design{tech, library.libraryRegistry()};
  const auto input = routingDef(R"DEF(COMPONENTS 1 ; - cell INVX1 ; END COMPONENTS
PINS 1 ; - pad + NET io ; END PINS
SPECIALNETS 1 ; - supply ( cell A ) ; END SPECIALNETS
NETS 2 ; - io ( PIN pad ) ( cell Y ) ; - empty ; END NETS)DEF");
  DefDesignImporter(design).import(writeInput(input, "eccdb_mustjoin_records.def"));
  const auto& nets = design.netlistStorage();
  const auto before = DefDesignExporter(design).exportText();
  for (const auto id : {nets.findSpecialNet("supply"), nets.findRegularNet("io"), nets.findRegularNet("empty")}) {
    ASSERT_TRUE(id);
    auto& record = design.designRegistry().registry().get<DesignNet>(id.entity());
    const auto flags = record.flags;
    record.flags |= DesignNetFlag::kMustJoin;
    EXPECT_THROW(static_cast<void>(DefDesignExporter(design).exportText()), std::logic_error);
    record.flags = flags;
    EXPECT_EQ(DefDesignExporter(design).exportText(), before);
  }
}

TEST_F(DefDesignRoundTripTest, PreservesSpacingOnlyOptionsAndIndividualViaMasks)
{
  const auto input = writeInput(routingDef(R"DEF(SPECIALNETS 1 ;
- supply
  + SPACING M1 12
  + SPACING M2 16 RANGE 16 32
  + SHIELD signal + POLYGON M1 ( 10 10 ) ( 40 10 ) ( 40 40 ) ( 10 40 )
  + SHIELD signal + SHAPE RING + VIA VIA12 N ( 20 20 )
  + FIXED + MASK 100 + VIA VIA12 N ( 30 30 )
  + FIXED + MASK 020 + VIA VIA12 N ( 40 40 )
  + FIXED + MASK 003 + VIA VIA12 N ( 50 50 )
  + SHIELD signal M1 10 ( 10 10 ) ( 60 10 ) ;
END SPECIALNETS
NETS 1 ;
- signal ;
END NETS)DEF"), "eccdb_special_options.def");
  DesignStore design{tech, library.libraryRegistry()};
  DefDesignImporter(design).import(input);
  const auto supply = design.netlistStorage().findSpecialNet("supply");
  ASSERT_TRUE(supply);
  const auto* options = design.netlistStorage().netOptions(supply);
  ASSERT_NE(options, nullptr);
  EXPECT_EQ(options->flags, 0u);
  ASSERT_EQ(options->spacing_rules.size(), 2u);
  EXPECT_EQ(options->spacing_rules[0].spacing, 12);
  EXPECT_EQ(options->spacing_rules[0].flags & DesignNetSpacingRuleFlag::kHasRange, 0u);
  EXPECT_NE(options->spacing_rules[1].flags & DesignNetSpacingRuleFlag::kHasRange, 0u);
  EXPECT_EQ(options->spacing_rules[1].range_left, 16);
  EXPECT_EQ(options->spacing_rules[1].range_right, 32);
  const auto& routing = design.routingStorage();
  const auto wires = routing.wires(supply);
  ASSERT_EQ(wires.size(), 1u);
  EXPECT_EQ(routing.wire(wires.front()).status, DesignWireStatus::kShield);
  EXPECT_EQ(routing.shieldNet(wires.front()), "signal");
  const auto records = routing.netShapes(supply);
  ASSERT_EQ(records.size(), 5u);
  const auto& polygon = std::get<DesignNetPolygon>(records[0].shape);
  EXPECT_EQ(polygon.shield_net, "signal");
  EXPECT_EQ(polygon.flags, 0u);
  const auto& unmasked = std::get<DesignNetVia>(records[1].shape);
  EXPECT_EQ(unmasked.flags, DesignNetGeometryFlag::kHasShape);
  EXPECT_EQ(unmasked.shape, "RING");
  EXPECT_EQ(unmasked.shield_net, "signal");
  for (std::size_t index = 2; index < records.size(); ++index) {
    const auto& via = std::get<DesignNetVia>(records[index].shape);
    EXPECT_TRUE(via.tech_via);
    EXPECT_EQ(via.flags, DesignNetGeometryFlag::kHasMask);
    EXPECT_EQ(via.top_mask, index == 2 ? 1u : 0u);
    EXPECT_EQ(via.cut_mask, index == 3 ? 2u : 0u);
    EXPECT_EQ(via.bottom_mask, index == 4 ? 3u : 0u);
  }
}

TEST_F(DefDesignRoundTripTest, ResolvesLateComponentsAndRepeatedSyntheticPins)
{
  const auto input = writeInput(routingDef(R"DEF(SPECIALNETS 1 ;
- supply ( PIN IO ) ( PIN IO ) ;
END SPECIALNETS
NETS 1 ;
- signal ( later A ) ( PIN IO ) ;
END NETS
COMPONENTS 1 ;
- later INVX1 ;
END COMPONENTS)DEF"), "eccdb_pending_connections.def");
  DesignStore design{tech, library.libraryRegistry()};
  DefDesignImporter(design).import(input);
  const auto& netlist = design.netlistStorage();
  const auto synthetic = netlist.findBlockTerm("IO");
  ASSERT_TRUE(synthetic);
  EXPECT_EQ(netlist.blockTermCount(), 1u);
  const auto& pin = netlist.blockTerm(synthetic);
  EXPECT_NE(pin.flags & DesignBlockTermFlag::kSpecial, 0u);
  EXPECT_EQ(pin.special_net, netlist.findSpecialNet("supply"));
  EXPECT_EQ(pin.net, netlist.findRegularNet("signal"));
  EXPECT_EQ(netlist.blockTerms(pin.special_net).size(), 1u);
  const auto terminal = netlist.findInstanceTerm(netlist.findInstance("later"), "A");
  ASSERT_TRUE(terminal);
  EXPECT_EQ(netlist.instanceTerm(terminal).net, pin.net);
}

TEST_F(DefDesignRoundTripTest, RollsBackUnresolvedRoutingReferencesAndDuplicateDefinitions)
{
  struct InvalidSection
  {
    std::string_view text;
    std::string_view error;
  };
  constexpr InvalidSection cases[] = {
      {"PINS 1 ; - IO + NET missing ; END PINS", "PIN references an unknown NET: missing"},
      {"NETS 1 ; - sig ( missing A ) ; END NETS", "NET references an unknown COMPONENT: missing"},
      {"NETS 1 ; - sig ( * A ) ; END NETS", "wildcard COMPONENT connection is only valid for SPECIALNETS"},
      {"COMPONENTS 1 ; - inst INVX1 + REGION missing ; END COMPONENTS", "COMPONENT references an unknown REGION: missing"},
      {"GROUPS 1 ; - logic inst* + REGION missing ; END GROUPS", "GROUP references an unknown REGION: missing"},
      {"NETS 1 ; - sig + NONDEFAULTRULE missing ; END NETS", "NET references an unknown NONDEFAULTRULE: missing"},
      {"SPECIALNETS 1 ; - supply + VIA missing N ( 1 2 ) ; END SPECIALNETS", "NET VIA name must resolve to exactly one VIA: missing"},
      {"NETS 2 ; - sig ; - sig ; END NETS", "duplicate DEF NET/SPECIALNET: sig"},
      {"SPECIALNETS 2 ; - power ; - power ; END SPECIALNETS", "duplicate DEF NET/SPECIALNET: power"},
      {"VIAS 2 ; - local + RECT M1 ( 0 0 ) ( 2 2 ) ; - local + RECT M2 ( 0 0 ) ( 2 2 ) ; END VIAS", "duplicate DEF VIA: local"},
      {"NONDEFAULTRULES 2 ; - wide + LAYER M1 WIDTH 4 ; - wide + LAYER M2 WIDTH 8 ; END NONDEFAULTRULES",
       "duplicate DEF NONDEFAULTRULE: wide"},
      {"NONDEFAULTRULES 1 ; - wide + LAYER M1 WIDTH 4 + VIA missing ; END NONDEFAULTRULES",
       "NONDEFAULTRULE VIA must resolve to exactly one VIA: missing"},
  };
  for (const auto& [section, error] : cases) {
    SCOPED_TRACE(section);
    DesignStore design{tech, library.libraryRegistry()};
    const auto input = writeInput(routingDef(section), "eccdb_routing_rejected.def");
    try {
      DefDesignImporter(design).import(input);
      ADD_FAILURE() << "Expected rejection of " << section;
    } catch (const std::runtime_error& failure) {
      EXPECT_EQ(failure.what(), error);
    }
    EXPECT_EQ(design.netlistStorage().netCount(), 0u);
    EXPECT_EQ(design.netlistStorage().instanceCount(), 0u);
    EXPECT_EQ(design.netlistStorage().blockTermCount(), 0u);
    EXPECT_EQ(design.routingStorage().viaCount(), 0u);
    EXPECT_EQ(design.routingStorage().nonDefaultRuleCount(), 0u);
    EXPECT_FALSE(design.globalStorage().hasInfo());
  }
}

TEST_F(DefDesignRoundTripTest, RollsBackRejectedFloorplanAndPlacementRecordsBeforeRetry)
{
  struct RejectedRecord
  {
    std::string_view section;
    std::string_view error;
  };
  constexpr RejectedRecord cases[]{
      {"ROW row0 unknown 0 0 N ;", "ROW references an unknown Library SITE: unknown"},
      {"TRACKS X 0 DO 10 STEP 20 LAYER V1 ;", "TRACKS references an unknown routing layer: V1"},
      {"REGIONS 2 ; - area ( 0 0 ) ( 1 2 ) ; - area ( 1 2 ) ( 3 4 ) ; END REGIONS", "duplicate DEF REGION: area"},
      {"GROUPS 2 ; - logic foo* ; - logic bar* ; END GROUPS", "duplicate DEF GROUP: logic"},
      {"COMPONENTS 2 ; - cell INVX1 ; - cell INVX1 ; END COMPONENTS", "duplicate DEF COMPONENT: cell"},
      {"PINS 2 ; - pad + NET sig ; - pad + NET sig ; END PINS", "duplicate DEF PIN: pad"},
      {"PINS 1 ; - pad + NET sig + VIA unknown ( 1 2 ) ; END PINS", "PIN VIA name must resolve to exactly one Design or Tech VIA: unknown"},
      {"BLOCKAGES 1 ; - LAYER unknown RECT ( 1 2 ) ( 3 4 ) ; END BLOCKAGES", "BLOCKAGE references an unknown layer: unknown"},
      {"BLOCKAGES 1 ; - PLACEMENT + COMPONENT bad RECT ( 1 2 ) ( 3 4 ) ; END BLOCKAGES", "BLOCKAGE references an unknown COMPONENT: bad"},
      {"FILLS 1 ; - VIA unknown ( 1 2 ) ; END FILLS", "FILL VIA must resolve to exactly one VIA: unknown"},
  };
  DesignStore design{tech, library.libraryRegistry()};
  for (const auto& [section, error] : cases) {
    SCOPED_TRACE(section);
    const auto path = writeInput(routingDef(section), "eccdb_bad_floorplan.def");
    DefDesignImporter importer{design};
    try {
      importer.import(path);
      FAIL() << "Accepted invalid DEF";
    } catch (const std::runtime_error& failure) {
      EXPECT_EQ(failure.what(), error);
    }
    EXPECT_THROW(importer.import(path), std::logic_error);
    EXPECT_FALSE(design.globalStorage().hasInfo());
    EXPECT_FALSE(design.globalStorage().hasDieArea());
    EXPECT_EQ(design.constraintStorage().regionCount(), 0u);
    EXPECT_EQ(design.constraintStorage().groupCount(), 0u);
    EXPECT_EQ(design.constraintStorage().blockageCount(), 0u);
    EXPECT_EQ(design.netlistStorage().instanceCount(), 0u);
    EXPECT_EQ(design.netlistStorage().blockTermCount(), 0u);
    EXPECT_EQ(design.fillStorage().fillCount(), 0u);
  }
  const auto recovery = writeInput(routingDef("COMPONENTS 1 ; - cell INVX1 ; END COMPONENTS"), "eccdb_floorplan_retry.def");
  DefDesignImporter(design).import(recovery);
  const auto cell = design.netlistStorage().findInstance("cell");
  ASSERT_TRUE(cell);
  EXPECT_THROW(DefDesignImporter(design).import(recovery), std::logic_error);
  EXPECT_EQ(design.netlistStorage().findInstance("cell"), cell);
}

TEST_F(DefDesignRoundTripTest, RequiresPathDesignUnitsAndDieArea)
{
  DesignStore design{tech, library.libraryRegistry()};
  EXPECT_THROW(DefDesignImporter(design).import({}), std::invalid_argument);
  for (const auto* header : {"UNITS DISTANCE MICRONS 1000 ;", "DESIGN top ;", "DESIGN top ; UNITS DISTANCE MICRONS 1000 ;"}) {
    SCOPED_TRACE(header);
    const auto input = writeInput(std::string{"VERSION 5.8 ;\n"} + header + "\nEND DESIGN\n", "eccdb_bad_header.def");
    EXPECT_THROW(DefDesignImporter(design).import(input), std::runtime_error);
    EXPECT_FALSE(design.globalStorage().hasInfo());
    EXPECT_FALSE(design.globalStorage().hasDieArea());
  }
}

TEST_F(DefDesignRoundTripTest, PreservesImplicitAndExplicitPinShapesAndIndependentViaMaskDigits)
{
  const auto input = routingDef(R"DEF(PINS 4 ;
- corners + NET sig + DIRECTION FEEDTHRU + USE TIEOFF
  + LAYER M1 MASK 2 DESIGNRULEWIDTH 9 ( -5 -4 ) ( 5 4 ) ;
- polygon + NET sig + USE SCAN
  + POLYGON M1 MASK 1 SPACING 4 ( 0 0 ) ( 12 0 ) ( 12 10 ) ( 0 10 ) ;
- implicit + NET sig + USE RESET
  + VIA VIA12 ( 1 2 ) + VIA VIA12 MASK 100 ( 3 4 )
  + VIA VIA12 MASK 020 ( 5 6 ) + VIA VIA12 MASK 003 ( 7 8 ) ;
- explicit + NET sig + PORT
  + VIA VIA12 ( 1 2 ) + VIA VIA12 MASK 100 ( 3 4 )
  + VIA VIA12 MASK 020 ( 5 6 ) + VIA VIA12 MASK 003 ( 7 8 )
  + COVER ( 100 200 ) FW ;
END PINS
NETS 1 ; - sig ( PIN corners ) ( PIN polygon ) ( PIN implicit ) ( PIN explicit ) ; END NETS)DEF");
  const auto check = [](const DesignNetlistStorage& nets) {
    for (const auto* name : {"corners", "polygon", "implicit", "explicit"}) {
      SCOPED_TRACE(name);
      const auto term = nets.findBlockTerm(name);
      ASSERT_TRUE(term);
      ASSERT_EQ(nets.blockTerm(term).pins.size(), 1u);
    }
    const auto& corners = nets.blockTerm(nets.findBlockTerm("corners"));
    EXPECT_EQ(corners.direction, DesignBlockTermDirection::kFeedThru);
    EXPECT_EQ(corners.use, DesignSignalUse::kTieOff);
    const auto& rectangles = nets.blockPin(corners.pins.front()).rectangles;
    ASSERT_EQ(rectangles.size(), 1u);
    EXPECT_EQ(rectangles.front().mask, 2u);
    EXPECT_EQ(rectangles.front().design_rule_width, 9);
    const auto& polygon = nets.blockTerm(nets.findBlockTerm("polygon"));
    EXPECT_EQ(polygon.use, DesignSignalUse::kScan);
    const auto& polygons = nets.blockPin(polygon.pins.front()).polygons;
    ASSERT_EQ(polygons.size(), 1u);
    EXPECT_EQ(polygons.front().mask, 1u);
    EXPECT_EQ(polygons.front().spacing, 4);
    EXPECT_EQ(nets.blockTerm(nets.findBlockTerm("implicit")).use, DesignSignalUse::kReset);
    for (const std::string_view name : {"implicit", "explicit"}) {
      const auto& pin = nets.blockPin(nets.blockTerm(nets.findBlockTerm(name)).pins.front());
      EXPECT_EQ((pin.flags & DesignBlockPinFlag::kExplicit) != 0u, name == "explicit");
      if (name == "explicit") {
        EXPECT_EQ(pin.placement_status, DesignPlacementStatus::kCover);
        EXPECT_EQ(pin.orientation, DesignOrientation::kFW);
        EXPECT_EQ(pin.origin, (Point{100, 200}));
      }
      ASSERT_EQ(pin.vias.size(), 4u);
      for (std::size_t index = 0; index < pin.vias.size(); ++index) {
        const auto& via = pin.vias[index];
        EXPECT_TRUE(via.tech_via);
        EXPECT_EQ((via.flags & DesignPinViaFlag::kHasMask) != 0u, index != 0u);
        EXPECT_EQ(via.top_mask, index == 1u ? 1u : 0u);
        EXPECT_EQ(via.cut_mask, index == 2u ? 2u : 0u);
        EXPECT_EQ(via.bottom_mask, index == 3u ? 3u : 0u);
      }
    }
  };
  DesignStore design{tech, library.libraryRegistry()};
  DefDesignImporter(design).import(writeInput(input, "eccdb_port_masks.def"));
  check(design.netlistStorage());
  const auto output = DefDesignExporter(design).exportText();
  EXPECT_NE(output.find("VIA VIA12 MASK 020 ( 5 6 )"), std::string::npos);
  EXPECT_NE(output.find("VIA VIA12 MASK 003 ( 7 8 )"), std::string::npos);
  DesignStore restored{tech, library.libraryRegistry()};
  DefDesignImporter(restored).import(writeInput(output, "eccdb_port_masks_reloaded.def"));
  check(restored.netlistStorage());
}

TEST_F(DefDesignRoundTripTest, ResolvesOverlappingGroupPatternsAndComponentBlockages)
{
  const auto input = routingDef(R"DEF(REGIONS 1 ;
- guide0 ( 0 0 ) ( 800 800 ) + TYPE GUIDE ;
END REGIONS
COMPONENTS 4 ;
- cell INVX1 + COVER ( 10 20 ) FE + SOURCE USER + REGION guide0 + EEQMASTER INVX1 ;
- cell23 INVX1 ;
- aux3 INVX1 ;
- other INVX1 ;
END COMPONENTS
PINS 1 ; - pad + NET sig + NETEXPR "sig" + SUPPLYSENSITIVITY VDD ; END PINS
NETS 1 ; - sig ( PIN pad ) ; END NETS
BLOCKAGES 3 ;
- PLACEMENT + COMPONENT cell + SOFT RECT ( 1 2 ) ( 100 200 ) ;
- PLACEMENT + PARTIAL 45 + PUSHDOWN RECT ( 200 200 ) ( 300 300 ) ;
- LAYER M1 + COMPONENT cell + FILLS + DESIGNRULEWIDTH 9 RECT ( 5 6 ) ( 20 30 ) ;
END BLOCKAGES
GROUPS 1 ; - logic cell* cell?? *x3 cell ce + REGION guide0 ; END GROUPS)DEF");
  const auto check = [](const DesignStore& design) {
    const auto& nets = design.netlistStorage();
    const auto& constraints = design.constraintStorage();
    const auto cell = nets.findInstance("cell");
    ASSERT_TRUE(cell);
    EXPECT_EQ(nets.instance(cell).source, DesignInstanceSource::kUser);
    EXPECT_EQ(nets.instance(cell).placement_status, DesignPlacementStatus::kCover);
    EXPECT_EQ(nets.instance(cell).orientation, DesignOrientation::kFE);
    const auto region = constraints.findRegion("guide0");
    ASSERT_TRUE(region);
    EXPECT_EQ(nets.instance(cell).region, region);
    const auto& group = constraints.group(constraints.findGroup("logic"));
    EXPECT_EQ(group.region, region);
    ASSERT_EQ(group.instances.size(), 3u);
    for (const auto* name : {"cell", "cell23", "aux3"}) {
      EXPECT_EQ(std::ranges::count(group.instances, nets.findInstance(name)), 1) << name;
    }
    ASSERT_EQ(constraints.blockageCount(), 3u);
    for (const auto id : constraints.blockages()) {
      const auto& blockage = constraints.blockage(id);
      if (blockage.kind == DesignBlockageKind::kRouting) {
        EXPECT_EQ(blockage.component, cell);
        EXPECT_NE(blockage.flags & DesignBlockageFlag::kFills, 0u);
        EXPECT_EQ(blockage.design_rule_width, 9);
      } else if (blockage.component) {
        EXPECT_EQ(blockage.component, cell);
        EXPECT_NE(blockage.flags & DesignBlockageFlag::kSoft, 0u);
      } else {
        EXPECT_EQ(blockage.partial, 45.0);
        EXPECT_NE(blockage.flags & DesignBlockageFlag::kPushdown, 0u);
      }
    }
  };
  DesignStore design{tech, library.libraryRegistry()};
  DefDesignImporter importer{design};
  importer.import(writeInput(input, "eccdb_group_patterns.def"));
  ASSERT_EQ(importer.diagnostics().size(), 2u);
  EXPECT_EQ(importer.diagnostics()[0].statement, "COMPONENT EEQ/GENERATE/FOREIGN");
  EXPECT_EQ(importer.diagnostics()[1].statement, "PIN NETEXPR/SENSITIVITY");
  EXPECT_EQ(importer.diagnostics()[1].occurrence_count, 2u);
  check(design);
  DesignStore restored{tech, library.libraryRegistry()};
  DefDesignImporter(restored).import(writeInput(DefDesignExporter(design).exportText(), "eccdb_group_patterns_reloaded.def"));
  check(restored);
}

TEST_F(DefDesignRoundTripTest, EmitsInlineFencesWithoutAnyNamedRegionObjects)
{
  DesignStore design{tech, library.libraryRegistry()};
  design.globalStorage().setInfo({.name = "inline_only", .database_units_per_micron = 1000});
  design.globalStorage().setDieArea({.boundary = {{0, 0}, {1000, 1000}}});
  const auto master = library.cellMasterStorage().findCellMaster("INVX1");
  auto& netlist = design.netlistStorage();
  const auto unbounded = netlist.createInstance({.name = "free_cell", .master = master});
  EXPECT_EQ(DefDesignExporter(design).exportText().find("REGIONS "), std::string::npos);
  const std::vector<Rect> boxes{{10, 20, 70, 80}, {100, 200, 170, 280}};
  const auto bounded = netlist.createInstance({.name = "bounded", .master = master, .flags = DesignInstanceFlag::kHasRegionBounds}, boxes);
  const auto name = "__ECCDB_INLINE_REGION_" + std::to_string(bounded.packed());
  const auto output = DefDesignExporter(design).exportText();
  EXPECT_NE(output.find("- bounded INVX1\n  + REGION " + name + "\n"), std::string::npos);
  EXPECT_NE(output.find("REGIONS 1 ;\n- " + name + " ( 10 20 ) ( 70 80 ) ( 100 200 ) ( 170 280 ) + TYPE FENCE ;\nEND REGIONS"),
            std::string::npos);
  EXPECT_EQ(design.constraintStorage().regionCount(), 0u);
  EXPECT_TRUE(netlist.instance(unbounded).region_bounds.empty());
  EXPECT_FALSE(netlist.instance(bounded).region);
  EXPECT_EQ(netlist.instance(bounded).region_bounds, boxes);
}

TEST_F(DefDesignRoundTripTest, ExportsLegacyRegionBoxesWithoutModifyingTheirOwner)
{
  const auto input = routingDef("COMPONENTS 1 ; - inst INVX1 + REGION ( 2 4 ) ( 10 12 ) ( 14 16 ) ( 20 22 ) ; END COMPONENTS", "5.4");
  DesignStore design{tech, library.libraryRegistry()};
  DefDesignImporter(design).import(writeInput(input, "eccdb_legacy_boxes.def"));
  const auto instance = design.netlistStorage().findInstance("inst");
  const std::vector<Rect> boxes{{2, 4, 10, 12}, {14, 16, 20, 22}};
  ASSERT_EQ(design.netlistStorage().instance(instance).region_bounds, boxes);
  const auto collision = "__ECCDB_INLINE_REGION_" + std::to_string(instance.packed());
  static_cast<void>(design.constraintStorage().createRegion({.name = collision, .rectangles = {{1, 2, 3, 4}}}));
  const auto output = DefDesignExporter(design).exportText();
  EXPECT_EQ(design.constraintStorage().regionCount(), 1u);
  EXPECT_EQ(design.netlistStorage().instance(instance).region_bounds, boxes);
  DesignStore restored{tech, library.libraryRegistry()};
  DefDesignImporter(restored).import(writeInput(output, "eccdb_legacy_boxes_reloaded.def"));
  const auto generated = restored.constraintStorage().findRegion(collision + "_1");
  ASSERT_TRUE(generated);
  EXPECT_EQ(restored.constraintStorage().region(generated).rectangles, boxes);
  EXPECT_EQ(restored.netlistStorage().instance(restored.netlistStorage().findInstance("inst")).region, generated);
}

TEST_F(DefDesignRoundTripTest, PreservesLocalViaMasksAndDiagonalWidthInDesignRule)
{
  const auto input = writeInput(routingDef(R"DEF(VIAS 2 ;
- LOCAL12 + RECT M1 + MASK 2 ( -4 -4 ) ( 4 4 )
          + RECT V1 ( -1 -1 ) ( 1 1 )
          + POLYGON M2 + MASK 1 ( -3 -3 ) ( 3 -3 ) ( 3 3 ) ( -3 3 ) ;
- DEFAULT12 + VIARULE GEN12 + CUTSIZE 2 2 + LAYERS M1 V1 M2
            + CUTSPACING 4 4 + ENCLOSURE 3 3 3 3 ;
END VIAS
NONDEFAULTRULES 1 ;
- LOCAL_RULE + LAYER M1 WIDTH 10 DIAGWIDTH 14 + VIA LOCAL12 ;
END NONDEFAULTRULES
NETS 1 ;
- sig + NONDEFAULTRULE LOCAL_RULE ;
END NETS)DEF"), "eccdb_local_via_rule.def");
  DesignStore design{tech, library.libraryRegistry()};
  DefDesignImporter(design).import(input);
  const auto& routing = design.routingStorage();
  const auto local = routing.findVia("LOCAL12");
  ASSERT_TRUE(local);
  const auto& via = routing.via(local);
  ASSERT_EQ(via.rectangles.size(), 2u);
  EXPECT_EQ(via.rectangles.front().mask, 2u);
  EXPECT_EQ(via.rectangles.back().mask, 0u);
  ASSERT_EQ(via.polygons.size(), 1u);
  EXPECT_EQ(via.polygons.front().mask, 1u);
  const auto generated = routing.findVia("DEFAULT12");
  ASSERT_TRUE(generated);
  EXPECT_EQ(routing.via(generated).generated.flags & DesignGeneratedViaFlag::kHasRowCol, 0u);
  const auto& netlist = design.netlistStorage();
  const auto rule_id = netlist.net(netlist.findRegularNet("sig")).design_non_default_rule;
  ASSERT_TRUE(rule_id);
  const auto& rule = routing.nonDefaultRule(rule_id);
  ASSERT_EQ(rule.layer_rules.size(), 1u);
  EXPECT_EQ(rule.layer_rules.front().diag_width, 14);
  EXPECT_NE(rule.layer_rules.front().flags & DesignNdrLayerRuleFlag::kHasDiagWidth, 0u);
  ASSERT_EQ(rule.vias.size(), 1u);
  EXPECT_EQ(rule.vias.front().design_via, local);
  const auto output = DefDesignExporter(design).exportText();
  EXPECT_NE(output.find("+ RECT M1 + MASK 2"), std::string::npos);
  EXPECT_NE(output.find("+ POLYGON M2 + MASK 1"), std::string::npos);
  EXPECT_NE(output.find("+ LAYER M1 WIDTH 10 DIAGWIDTH 14"), std::string::npos);
  EXPECT_NE(output.find("+ VIA LOCAL12"), std::string::npos);
  DesignStore restored{tech, library.libraryRegistry()};
  DefDesignImporter(restored).import(writeInput(output, "eccdb_local_via_rule_reloaded.def"));
  const auto& reloaded = restored.routingStorage();
  ASSERT_EQ(reloaded.viaCount(), 2u);
  const auto reloaded_local = reloaded.findVia("LOCAL12");
  const auto reloaded_generated = reloaded.findVia("DEFAULT12");
  ASSERT_TRUE(reloaded_local);
  ASSERT_TRUE(reloaded_generated);
  EXPECT_EQ(reloaded.via(reloaded_local).rectangles, via.rectangles);
  EXPECT_EQ(reloaded.via(reloaded_local).polygons, via.polygons);
  EXPECT_EQ(reloaded.via(reloaded_generated).generated.via_rule, routing.via(generated).generated.via_rule);
  EXPECT_EQ(reloaded.via(reloaded_generated).generated.flags, routing.via(generated).generated.flags);
  const auto& nets = restored.netlistStorage();
  const auto signal = nets.findRegularNet("sig");
  ASSERT_TRUE(signal);
  const auto& bound = reloaded.nonDefaultRule(nets.net(signal).design_non_default_rule);
  EXPECT_EQ(bound.name, "LOCAL_RULE");
  ASSERT_EQ(bound.vias.size(), 1u);
  EXPECT_EQ(bound.vias.front().design_via, reloaded_local);
  ASSERT_EQ(bound.layer_rules.size(), 1u);
  EXPECT_EQ(bound.layer_rules.front().layer, rule.layer_rules.front().layer);
  EXPECT_EQ(bound.layer_rules.front().diag_width, 14);
  EXPECT_EQ(bound.layer_rules.front().flags, rule.layer_rules.front().flags);
  EXPECT_EQ(DefDesignExporter(design).exportText(), output);
}

TEST_F(DefDesignRoundTripTest, ProtectsLegacyShieldAndNoShieldRoutesFromEditing)
{
  const auto input = writeInput(routingDef(R"DEF(VIAS 1 ;
- LEGACY + RECT M1 ( 0 0 ) ( 2 2 ) + PATTERNNAME ARRAY12 ;
END VIAS
SPECIALNETS 1 ;
- SUPPLY + SHIELD SIGNAL M1 10 ( 10 10 ) ( 60 10 ) ;
END SPECIALNETS
NETS 1 ;
- SIGNAL + NOSHIELD M1 ( 10 20 ) ( 60 20 ) ;
END NETS)DEF", "5.3"), "eccdb_legacy_shields.def");
  DesignStore design{tech, library.libraryRegistry()};
  DefDesignImporter(design).import(input);
  const auto& routing = design.routingStorage();
  const auto& netlist = design.netlistStorage();
  const auto via = routing.findVia("LEGACY");
  ASSERT_TRUE(via);
  EXPECT_EQ(routing.via(via).pattern_name, "ARRAY12");
  for (const auto net : {netlist.findSpecialNet("SUPPLY"), netlist.findRegularNet("SIGNAL")}) {
    ASSERT_TRUE(net);
    EXPECT_NE(netlist.net(net).flags & DesignNetFlag::kUnmodeledRouting, 0u);
    EXPECT_TRUE(routing.wires(net).empty());
  }
}

TEST_F(DefDesignRoundTripTest, ExportsModeledShieldAndNoShieldWiresWithNamedViaPatterns)
{
  DesignStore design{tech, library.libraryRegistry()};
  design.globalStorage().setInfo({.name = "shield_routes", .database_units_per_micron = 1000});
  design.globalStorage().setDieArea({.boundary = {{0, 0}, {1000, 1000}}});
  const auto rules = tech.registry().view<const TechViaRuleGenerateBottomLayer>();
  ASSERT_FALSE(rules.empty());
  const auto layer = TechRoutingLayerId{rules.get<const TechViaRuleGenerateBottomLayer>(*rules.begin()).layer.entity};
  auto& routing = design.routingStorage();
  const auto via = routing.createVia({.name = "LEGACY",
                                      .flags = DesignViaFlag::kHasPatternName,
                                      .pattern_name = "ARRAY12",
                                      .rectangles = {{.layer = TechLayerId{layer.entity()}, .rectangle = {0, 0, 2, 2}}}});
  const auto signal = design.netlistStorage().createNet({.name = "SIGNAL"});
  const auto supply = design.netlistStorage().createSpecialNet({.name = "SUPPLY"});
  const auto shield = routing.createWire({.net = supply,
                                         .status = DesignWireStatus::kShield,
                                         .shield_net = design.designRegistry().symbols().intern("SIGNAL")});
  const auto unshielded = routing.createWire({.net = signal, .status = DesignWireStatus::kNoShield});
  const DesignRouteSegment upper{.begin = {.position = {10, 20}}, .end = {.position = {60, 20}}};
  const DesignRouteSegment lower{.begin = {.position = {10, 10}}, .end = {.position = {60, 10}}};
  ASSERT_TRUE(routing.createShape(unshielded, {.layer = layer, .geometry = upper}));
  ASSERT_TRUE(routing.createShape(shield, {.layer = layer, .flags = DesignWirePathFlag::kHasWidth, .geometry = lower},
                                  DesignWirePathExtra{.width = 10}));
  const auto output = DefDesignExporter(design).exportText();
  EXPECT_NE(output.find("- LEGACY\n  + PATTERNNAME ARRAY12\n  + RECT M1 ( 0 0 ) ( 2 2 )\n  ;"), std::string::npos);
  EXPECT_NE(output.find("- SUPPLY\n  + SHIELD SIGNAL M1 10 ( 10 10 ) ( 60 * )\n  ;"), std::string::npos);
  EXPECT_NE(output.find("- SIGNAL\n  + NOSHIELD M1 ( 10 20 ) ( 60 * )\n  ;"), std::string::npos);
  EXPECT_EQ(routing.via(via).pattern_name, "ARRAY12");
  EXPECT_EQ(routing.shieldNet(shield), "SIGNAL");
  EXPECT_TRUE(routing.shieldNet(unshielded).empty());
}

struct RoutingParser
{
  void populateLayers(def_detail::DirectContext& context) const
  {
    const auto& registry = context.design.techRegistry().registry();
    for (const auto entity : registry.view<const TechLayerInfo>()) {
      context.layers.emplace(registry.get<TechLayerInfo>(entity).name, TechLayerId{entity});
    }
  }

  LefDefParser::defrCallbacks callbacks;
  LefDefParser::defrSettings settings;
  LefDefParser::defrSession session;
  LefDefParser::defrData data{&callbacks, &settings, &session};
};

void expectCallbackFailure(def_detail::DirectContext& context, int status, std::string_view message)
{
  EXPECT_EQ(status, 1);
  ASSERT_TRUE(context.callback_failure);
  try {
    std::rethrow_exception(std::exchange(context.callback_failure, nullptr));
  } catch (const std::exception& failure) {
    EXPECT_EQ(failure.what(), message);
  }
}

TEST(DefImportFieldTest, ChecksSignedAndUnsignedDatabaseUnitBoundsBeforeConversion)
{
  using namespace def_detail;
  constexpr auto minimum = std::numeric_limits<int32_t>::min();
  constexpr auto maximum = std::numeric_limits<int32_t>::max();
  constexpr auto count_limit = std::numeric_limits<uint32_t>::max();
  EXPECT_EQ(exactInt32(minimum, "coordinate"), minimum);
  EXPECT_EQ(exactInt32(maximum, "coordinate"), maximum);
  EXPECT_EQ(exactUint32(0, "count"), 0u);
  EXPECT_EQ(exactUint32(count_limit, "count"), count_limit);
  for (const double value : {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(), 1.25}) {
    EXPECT_THROW(exactInt32(value, "coordinate"), std::runtime_error);
    EXPECT_THROW(exactUint32(value, "count"), std::runtime_error);
  }
  EXPECT_THROW(exactInt32(minimum - 1.0, "coordinate"), std::runtime_error);
  EXPECT_THROW(exactInt32(maximum + 1.0, "coordinate"), std::runtime_error);
  EXPECT_THROW(exactUint32(-1, "count"), std::runtime_error);
  EXPECT_THROW(exactUint32(count_limit + 1.0, "count"), std::runtime_error);
  EXPECT_EQ(exactSizeUint32(count_limit, "size"), count_limit);
  if constexpr (sizeof(std::size_t) > sizeof(uint32_t)) {
    EXPECT_THROW(exactSizeUint32(std::size_t{count_limit} + 1u, "size"), std::runtime_error);
  }
}

TEST(DefImportFieldTest, RejectsMissingTextAndIncompletePolygonCoordinates)
{
  using namespace def_detail;
  EXPECT_THROW(requiredText(nullptr, "LAYER"), std::runtime_error);
  EXPECT_THROW(requiredText("", "LAYER"), std::runtime_error);
  EXPECT_EQ(requiredText("M1", "LAYER"), "M1");
  int horizontal[]{1, 5, 1};
  int vertical[]{2, 2, 6};
  EXPECT_THROW(points({2, horizontal, vertical}, "POLYGON"), std::runtime_error);
  EXPECT_THROW(points({3, nullptr, vertical}, "POLYGON"), std::runtime_error);
  EXPECT_THROW(points({3, horizontal, nullptr}, "POLYGON"), std::runtime_error);
  EXPECT_EQ(points({3, horizontal, vertical}, "POLYGON"), (std::vector<Point>{{1, 2}, {5, 2}, {1, 6}}));
}

TEST(DefImportFieldTest, RequiresCompleteRepresentablePropertyNumbers)
{
  double parsed = 0;
  for (const auto* token : {"not_a_number", "1e9999", "2.5um", " 42", "42 "}) {
    SCOPED_TRACE(token);
    EXPECT_FALSE(def_detail::parsePropertyNumber(token, parsed));
    EXPECT_EQ(def_detail::propertyType('?', token), DesignPropertyType::kString);
  }
  const auto text = def_detail::formatPropertyNumber(-12.375);
  ASSERT_TRUE(def_detail::parsePropertyNumber(text, parsed));
  EXPECT_EQ(parsed, -12.375);
  EXPECT_EQ(def_detail::propertyType('?', text), DesignPropertyType::kReal);
  for (const double value : {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity()}) {
    EXPECT_THROW(def_detail::formatPropertyNumber(value), std::runtime_error);
  }
}

TEST(DefImportFieldTest, DistinguishesPinKeywordsPropertyTypesAndUnknownTokens)
{
  using namespace def_detail;
  EXPECT_TRUE(isPinConnection("pIn"));
  for (const auto* instance : {"PI", "PINS", "XIN", "PXN", "PIX"}) {
    EXPECT_FALSE(isPinConnection(instance)) << instance;
  }
  EXPECT_EQ(propertyType('S', "42"), DesignPropertyType::kString);
  EXPECT_EQ(propertyType('Q', "4.2"), DesignPropertyType::kString);
  EXPECT_EQ(propertyType('?', ""), DesignPropertyType::kString);
  EXPECT_EQ(propertyType('?', "5um"), DesignPropertyType::kString);
  EXPECT_EQ(propertyType('?', "+42"), DesignPropertyType::kInteger);
  EXPECT_EQ(propertyType('?', "-2.5e3"), DesignPropertyType::kReal);
  EXPECT_EQ(signalUse("data"), DesignSignalUse::kSignal);
  EXPECT_EQ(netPattern("balanced"), DesignNetPattern::kBalanced);
  EXPECT_EQ(netPattern("wiredlogic"), DesignNetPattern::kWiredLogic);
  EXPECT_EQ(wireStatus("noshield"), DesignWireStatus::kNoShield);
  EXPECT_THROW(orientation("NE"), std::runtime_error);
  EXPECT_THROW(axis("Z"), std::runtime_error);
  EXPECT_THROW(instanceSource("TEST"), std::runtime_error);
  EXPECT_THROW(signalUse("INVALID"), std::runtime_error);
  EXPECT_THROW(pinDirection("INVALID"), std::runtime_error);
  EXPECT_THROW(netSource("INVALID"), std::runtime_error);
  EXPECT_THROW(netPattern("INVALID"), std::runtime_error);
  EXPECT_THROW(wireStatus("INVALID"), std::runtime_error);
  EXPECT_THROW(regionType("INVALID"), std::runtime_error);
  EXPECT_THROW(orientationName(static_cast<DesignOrientation>(255)), std::logic_error);
  EXPECT_THROW(placementName(static_cast<DesignPlacementStatus>(255)), std::logic_error);
  EXPECT_THROW(instanceSourceName(static_cast<DesignInstanceSource>(255)), std::logic_error);
  EXPECT_THROW(signalUseName(static_cast<DesignSignalUse>(255)), std::logic_error);
  EXPECT_THROW(ioDirectionName(static_cast<DesignBlockTermDirection>(255)), std::logic_error);
}

TEST_F(DefDesignRoundTripTest, RejectsInvalidAndWrongKindExportReferences)
{
  DesignStore design{tech, library.libraryRegistry()};
  const def_detail::DefNameCache names{design};
  const auto layer = *tech.registry().view<const TechRoutingLayer>().begin();
  const auto via = *tech.registry().view<const TechViaMaster>().begin();
  const auto rule = *tech.registry().view<const TechNonDefaultRule>().begin();
  const auto absent = static_cast<TechEntity>(9999u);
  EXPECT_EQ(names.layerName(TechRoutingLayerId{layer}), tech.registry().get<TechLayerInfo>(layer).name);
  EXPECT_EQ(names.viaName(TechViaMasterId{via}), "VIA12");
  EXPECT_EQ(def_detail::nonDefaultRuleName(design, TechNonDefaultRuleId{rule}), "WIDE");
  EXPECT_THROW(static_cast<void>(names.layerInfo({})), std::logic_error);
  EXPECT_THROW(static_cast<void>(names.layerInfo(TechLayerId{absent})), std::logic_error);
  EXPECT_THROW(static_cast<void>(names.layerInfo(TechLayerId{entt::entt_traits<TechEntity>::next(layer)})), std::logic_error);
  EXPECT_THROW(static_cast<void>(names.viaName(TechViaMasterId{})), std::logic_error);
  EXPECT_THROW(static_cast<void>(names.viaName(DesignViaId{})), std::logic_error);
  EXPECT_THROW(static_cast<void>(names.viaName(DesignWireVia{})), std::logic_error);
  EXPECT_THROW(static_cast<void>(names.techViaName(uint64_t{1} << 32u)), std::logic_error);
  EXPECT_THROW(static_cast<void>(names.techViaName(entt::to_integral(absent))), std::logic_error);
  EXPECT_THROW(static_cast<void>(names.techViaName(entt::to_integral(layer))), std::logic_error);
  EXPECT_THROW(static_cast<void>(names.designViaName(0u)), std::logic_error);
  EXPECT_THROW(def_detail::nonDefaultRuleName(design, TechNonDefaultRuleId{}), std::logic_error);
  EXPECT_THROW(def_detail::nonDefaultRuleName(design, TechNonDefaultRuleId{absent}), std::logic_error);
  EXPECT_THROW(def_detail::nonDefaultRuleName(design, TechNonDefaultRuleId{layer}), std::logic_error);
}

TEST(DefImportFieldTest, RequiresBothAntennaLayerPresenceAndANonNullName)
{
  DesignBlockTermAntenna antenna;
  def_detail::appendDefPinAntennaLayerValue(antenna, AntennaMetric::kPartialMetalArea, 11, false, "M1");
  def_detail::appendDefPinAntennaLayerValue(antenna, AntennaMetric::kDiffArea, 12, true, nullptr);
  def_detail::appendDefPinAntennaLayerValue(antenna, AntennaMetric::kPartialCutArea, 13, true, "V1");
  EXPECT_EQ(antenna.flags, DesignBlockTermAntennaFlag::kHasLayerValues);
  ASSERT_EQ(antenna.layer_values.size(), 3u);
  EXPECT_EQ(antenna.layer_values[0].metric, AntennaMetric::kPartialMetalArea);
  EXPECT_EQ(antenna.layer_values[0].value, 11);
  EXPECT_TRUE(antenna.layer_values[0].layer.empty());
  EXPECT_EQ(antenna.layer_values[1].metric, AntennaMetric::kDiffArea);
  EXPECT_EQ(antenna.layer_values[1].value, 12);
  EXPECT_TRUE(antenna.layer_values[1].layer.empty());
  EXPECT_EQ(antenna.layer_values[2].metric, AntennaMetric::kPartialCutArea);
  EXPECT_EQ(antenna.layer_values[2].value, 13);
  EXPECT_EQ(antenna.layer_values[2].layer, "V1");
}

TEST(DefImportFieldTest, PreservesLayerlessAntennaMetricsAndClearedOxideModels)
{
  LefDefParser::defiPin source{nullptr};
  source.addAntennaModel(2);
  source.addAPinMaxAreaCar(21, nullptr);
  source.addAPinMaxSideAreaCar(22, nullptr);
  source.addAPinMaxCutCar(23, nullptr);
  source.addAntennaModel(3);
  source.antennaModel(1)->clear();
  DesignBlockTermAntenna antenna;
  def_detail::directParsePinAntenna(source, antenna);
  EXPECT_EQ(antenna.flags, DesignBlockTermAntennaFlag::kHasModels);
  ASSERT_EQ(antenna.models.size(), 2u);
  const auto& model = antenna.models.front();
  EXPECT_EQ(model.oxide, "OXIDE2");
  EXPECT_EQ(model.flags, AntennaModelFlag::kHasLayerValues);
  ASSERT_EQ(model.layer_values.size(), 3u);
  EXPECT_EQ(model.layer_values[0].metric, AntennaMetric::kMaxAreaCar);
  EXPECT_EQ(model.layer_values[1].metric, AntennaMetric::kMaxSideAreaCar);
  EXPECT_EQ(model.layer_values[2].metric, AntennaMetric::kMaxCutCar);
  for (std::size_t index = 0; index < model.layer_values.size(); ++index) {
    EXPECT_TRUE(model.layer_values[index].layer.empty());
    EXPECT_EQ(model.layer_values[index].value, 21 + index);
  }
  EXPECT_TRUE(antenna.models.back().oxide.empty());
  EXPECT_TRUE(antenna.models.back().layer_values.empty());
  EXPECT_EQ(antenna.models.back().flags, 0u);
}

TEST_F(DefDesignRoundTripTest, CapturesMissingReferencesAndNonstandardCallbackFailures)
{
  struct CallbackAbort {};
  DesignStore design{tech, library.libraryRegistry()};
  def_detail::DirectContext context{design};
  const auto lookup = [](def_detail::DirectContext& target) { def_detail::requiredMapped(target.masters, "missing_cell"); };
  expectCallbackFailure(context, def_detail::directGuardedCallback(&context, lookup), "missing DEF reference: missing_cell");
  EXPECT_TRUE(context.masters.empty());
  const auto abort = [](def_detail::DirectContext&) { throw CallbackAbort{}; };
  EXPECT_EQ(def_detail::directGuardedCallback(&context, abort), 1);
  ASSERT_TRUE(context.callback_failure);
  EXPECT_THROW(std::rethrow_exception(context.callback_failure), CallbackAbort);
}

TEST_F(DefDesignRoundTripTest, ResolvesPendingWildcardsOnlyForSpecialNets)
{
  DesignStore design{tech, library.libraryRegistry()};
  def_detail::DirectContext context{design};
  auto& netlist = design.netlistStorage();
  const auto regular = netlist.createNet({.name = "signal"});
  const auto special = netlist.createSpecialNet({.name = "power"});
  context.pending_connections.push_back({.net = regular, .instance = "*", .pin = "A"});
  EXPECT_THROW(def_detail::directResolvePending(context), std::runtime_error);
  ASSERT_EQ(context.pending_connections.size(), 1u);
  EXPECT_TRUE(netlist.instanceTerms(regular).empty());
  context.pending_connections.front() = {.net = special, .special = true, .instance = "*", .pin = "A"};
  const auto port = netlist.createBlockTerm({.name = "PiN"});
  context.pending_connections.push_back({.net = regular, .instance = "PiN", .pin = "PiN"});
  def_detail::directResolvePending(context);
  EXPECT_TRUE(context.pending_connections.empty());
  const auto* wildcard = netlist.specialNetWildcard(special);
  ASSERT_NE(wildcard, nullptr);
  ASSERT_EQ(wildcard->selectors.size(), 1u);
  EXPECT_EQ(wildcard->selectors.front().term_name, "A");
  EXPECT_EQ(netlist.blockTerm(port).net, regular);
}

TEST_F(DefDesignRoundTripTest, RejectsUnknownPinOnAnUnnamedRestoredInstanceBeforeRetry)
{
  DesignStore design{tech, library.libraryRegistry()};
  def_detail::DirectContext context{design};
  auto& netlist = design.netlistStorage();
  const auto master = library.cellMasterStorage().findCellMaster("INVX1");
  const auto instance = netlist.createInstance({.name = "U1", .master = master});
  const auto net = netlist.createNet({.name = "signal"});
  auto& restored = design.designRegistry().registry().get<DesignInstance>(instance.entity());
  restored.name.clear();
  netlist.rebuildNameIndexes();
  ASSERT_EQ(netlist.findInstance(""), instance);
  EXPECT_THROW(netlist.validateRestoredInstances(), std::invalid_argument);
  context.pending_connections.push_back({.net = net, .instance = "", .pin = "missing"});
  EXPECT_THROW(def_detail::directResolvePending(context), std::runtime_error);
  EXPECT_TRUE(netlist.instanceTerms(net).empty());
  ASSERT_EQ(context.pending_connections.size(), 1u);

  restored.name = "U1";
  netlist.rebuildNameIndexes();
  netlist.validateRestoredInstances();
  context.pending_connections.front() = {.net = net, .instance = "U1", .pin = "Y"};
  def_detail::directResolvePending(context);
  EXPECT_TRUE(context.pending_connections.empty());
  ASSERT_EQ(netlist.instanceTerms(net).size(), 1u);
  EXPECT_EQ(netlist.instanceTerms(net).front(), netlist.findInstanceTerm(instance, "Y"));
}

TEST_F(DefDesignRoundTripTest, RejectsMisdirectedOrMissingPlacementRecords)
{
  using namespace LefDefParser;
  DesignStore design{tech, library.libraryRegistry()};
  def_detail::DirectContext context{design};
  RoutingParser parser;
  auto& data = parser.data;
  defiPinPort port{&data};
  EXPECT_EQ(def_detail::pinPlacement(data.Pin), DesignPlacementStatus::kUnplaced);
  EXPECT_EQ(def_detail::portPlacement(port), DesignPlacementStatus::kUnplaced);
  EXPECT_EQ(def_detail::directPinCallback(defrPinCbkType, &data.Pin, nullptr), 1);
  expectCallbackFailure(context, directPinCallback(defrNetCbkType, &data.Pin, &context), "invalid SI2 PIN callback");
  expectCallbackFailure(context, directPinCallback(defrPinCbkType, nullptr, &context), "invalid SI2 PIN callback");
  expectCallbackFailure(context, directComponentCallback(defrPinCbkType, &data.Component, &context), "invalid SI2 COMPONENT callback");
  expectCallbackFailure(context, directComponentCallback(defrComponentCbkType, nullptr, &context), "invalid SI2 COMPONENT callback");
  context.masters.emplace("INVX1", library.cellMasterStorage().findCellMaster("INVX1"));
  data.Component.IdAndName("mixed", "INVX1");
  data.Component.setRegionName("named");
  data.Component.setRegionBounds(0, 0, 20, 40);
  expectCallbackFailure(context, directComponentCallback(defrComponentCbkType, &data.Component, &context),
                        "COMPONENT cannot use named and inline regions together: mixed");
  EXPECT_EQ(design.netlistStorage().instanceCount(), 0u);
  EXPECT_EQ(design.netlistStorage().blockTermCount(), 0u);
  EXPECT_TRUE(context.pending_regions.empty());
  EXPECT_TRUE(context.pending_pin_nets.empty());
}

TEST_F(DefDesignRoundTripTest, RejectsMisdirectedOrMissingRoutingCallbackRecords)
{
  using namespace LefDefParser;
  DesignStore design{tech, library.libraryRegistry()};
  def_detail::DirectContext context{design};
  RoutingParser parser;
  auto& data = parser.data;
  expectCallbackFailure(context, directViaCallback(defrNetCbkType, &data.Via, &context), "invalid SI2 VIA callback");
  expectCallbackFailure(context, directViaCallback(defrViaCbkType, nullptr, &context), "invalid SI2 VIA callback");
  expectCallbackFailure(context, directNdrCallback(defrViaCbkType, &data.NonDefault, &context), "invalid SI2 NONDEFAULTRULE callback");
  expectCallbackFailure(context, directNdrCallback(defrNonDefaultCbkType, nullptr, &context), "invalid SI2 NONDEFAULTRULE callback");
  expectCallbackFailure(context, directNetCallback(defrViaCbkType, &data.Net, &context), "invalid SI2 NET callback");
  expectCallbackFailure(context, directNetCallback(defrNetCbkType, nullptr, &context), "invalid SI2 NET callback");
  data.Net.setName("PARENT");
  data.Net.addSubnet(nullptr);
  expectCallbackFailure(context, directNetCallback(defrNetCbkType, &data.Net, &context), "SI2 returned a null SUBNET");
  data.Net.addMustPin("U1", "A", 0);
  constexpr auto must_join_error = "DEF MUSTJOIN requires exactly one regular-net component pin reference";
  expectCallbackFailure(context, directNetCallback(defrSNetCbkType, &data.Net, &context), must_join_error);
  data.Net.addPin("U2", "Y", 0);
  expectCallbackFailure(context, directNetCallback(defrNetCbkType, &data.Net, &context), must_join_error);
  EXPECT_EQ(design.netlistStorage().netCount(), 0u);
  EXPECT_EQ(design.routingStorage().nonDefaultRuleCount(), 0u);
  EXPECT_EQ(design.routingStorage().viaCount(), 0u);
}

TEST_F(DefDesignRoundTripTest, ProtectsLegacyAndUnrepresentableSubnetRoutingRecords)
{
  using namespace LefDefParser;
  RoutingParser parser;
  auto& data = parser.data;
  const auto expect_protected = [&] {
    DesignStore design{tech, library.libraryRegistry()};
    def_detail::DirectContext context{design};
    parser.populateLayers(context);
    ASSERT_EQ(directNetCallback(defrNetCbkType, &data.Net, &context), 0);
    const auto net = design.netlistStorage().findRegularNet("PARENT");
    ASSERT_TRUE(net);
    EXPECT_NE(design.netlistStorage().net(net).flags & DesignNetFlag::kUnmodeledRouting, 0u);
    EXPECT_TRUE(design.routingStorage().wires(net).empty());
  };
  const auto add_subnet = [&] {
    data.Net.setName("PARENT");
    auto* subnet = new defiSubnet(&data);
    data.Net.addSubnet(subnet);
    subnet->setName("BRANCH");
    return subnet;
  };
  for (const auto status : {"ROUTED", "FIXED", "COVER"}) {
    SCOPED_TRACE(status);
    data.Net.setName("PARENT");
    data.Net.setType(status);
    expect_protected();
    add_subnet()->setType(status);
    expect_protected();
  }
  int need_callback = 0;
  auto& path = data.PathObj;
  path.Init();
  path.addLayer("M1");
  path.addPoint(0, 0);
  path.addPoint(0, 100);
  add_subnet()->addPath(&path, 0, 1, &need_callback);
  expect_protected();

  auto* empty = add_subnet();
  empty->addWire("ROUTED");
  expect_protected();
  auto* incomplete = add_subnet();
  incomplete->addWire("ROUTED");
  path.Init();
  path.addLayer("M1");
  incomplete->addWirePath(&path, 0, 1, &need_callback);
  expect_protected();
  auto* wide = add_subnet();
  wide->addWire("FIXED");
  path.Init();
  path.addLayer("M1");
  path.addWidth(20);
  path.addPoint(0, 0);
  path.addPoint(100, 0);
  wide->addWirePath(&path, 0, 1, &need_callback);
  expect_protected();
}

TEST_F(DefDesignRoundTripTest, RejectsMalformedParserPathsBeforePublishingWireGeometry)
{
  using namespace LefDefParser;
  RoutingParser parser;
  auto& data = parser.data;
  auto& path = data.PathObj;
  const auto expect_rejected = [&](std::string_view error) {
    SCOPED_TRACE(error);
    DesignStore design{tech, library.libraryRegistry()};
    def_detail::DirectContext context{design};
    parser.populateLayers(context);
    expectCallbackFailure(context, directNetCallback(defrNetCbkType, &data.Net, &context), error);
    EXPECT_EQ(design.routingStorage().wireCount(), 0u);
  };
  const auto start_wire = [&] {
    data.Net.setName("SIGNAL");
    data.Net.addWire("ROUTED", nullptr);
    path.Init();
  };
  const auto reject_path = [&](std::string_view error) {
    int need_callback = 0;
    data.Net.addWirePath(&path, 0, 1, &need_callback);
    expect_rejected(error);
  };
  start_wire();
  expect_rejected("design wire requires at least one path");
  path.addPoint(10, 20);
  reject_path("wire path requires a layer");
  start_wire();
  path.addLayer("M1");
  reject_path("design wire path must begin with a point");
  start_wire();
  path.addLayer("M1");
  path.addViaRect(-1, -1, 1, 1);
  reject_path("design wire path must begin with a point");
  start_wire();
  path.addLayer("M1");
  path.addPoint(10, 20);
  path.addLayer("M2");
  reject_path("one SI2 path contains multiple layers; expected NEW to create a new path");
  start_wire();
  path.addLayer("M1");
  path.addPoint(10, 20);
  path.addViaMask(123);
  reject_path("wire VIA MASK is not followed by a VIA");
  start_wire();
  path.addLayer("M1");
  path.addViaRotation(1);
  reject_path("wire VIA option requires a preceding VIA");
  start_wire();
  path.addLayer("M1");
  path.addPoint(10, 20);
  path.addViaData(2, 2, 40, 40);
  reject_path("wire VIA option requires a preceding VIA");
}

TEST_F(DefDesignRoundTripTest, MissingDieAreaLeavesOutputEmptyAndAllowsRetry)
{
  DesignStore design{tech, library.libraryRegistry()};
  design.globalStorage().setInfo({.name = "retry", .database_units_per_micron = 1000});
  const DefDesignExporter exporter{design};
  std::ostringstream output;
  EXPECT_THROW(exporter.write(output), std::logic_error);
  EXPECT_TRUE(output.view().empty());

  design.globalStorage().setDieArea({.boundary = {{0, 0}, {1000, 800}}});
  ASSERT_NO_THROW(exporter.write(output));
  EXPECT_NE(output.view().find("DESIGN retry ;"), std::string_view::npos);
  EXPECT_NE(output.view().find("DIEAREA ( 0 0 ) ( 1000 800 ) ;"), std::string_view::npos);
  EXPECT_TRUE(output.view().ends_with("END DESIGN\n"));
}

TEST_F(DefDesignRoundTripTest, ReportsBufferedOutputFailure)
{
  const auto input = writeInput(kComplexDef, "eccdb_failed_output_input.def");
  DesignStore design{tech, library.libraryRegistry()};
  DefDesignImporter(design).import(input);

  RejectingStreamBuffer buffer;
  std::ostream output(&buffer);
  EXPECT_THROW(DefDesignExporter(design).write(output), std::runtime_error);
}

TEST_F(DefDesignRoundTripTest, RollsBackWhenReferenceResolutionFailsDuringCommit)
{
  const auto input = writeInput(R"DEF(VERSION 5.8 ;
DESIGN broken_reference ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 100 100 ) ;
COMPONENTS 1 ;
- u1 INVX1 + PLACED ( 0 0 ) N ;
END COMPONENTS
NETS 1 ;
- n1 ( u1 UNKNOWN_PIN ) ;
END NETS
END DESIGN
)DEF",
                                "eccdb_unknown_pin.def");
  DesignStore design{tech, library.libraryRegistry()};
  DefDesignImporter importer(design);
  EXPECT_THROW(importer.import(input), std::runtime_error);
  EXPECT_TRUE(design.globalStorage().containsRoot());
  EXPECT_FALSE(design.globalStorage().hasInfo());
  EXPECT_FALSE(design.globalStorage().hasDieArea());
  EXPECT_EQ(design.netlistStorage().instanceCount(), 0u);
  EXPECT_EQ(design.netlistStorage().instanceTermCount(), 0u);
  const auto& registry = std::as_const(design.designRegistry().registry());
  const auto terms = registry.view<const DesignInstanceTerm>();
  EXPECT_EQ(terms.begin(), terms.end());

  const auto recovery = writeInput(R"DEF(VERSION 5.8 ;
DESIGN recovered ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 100 100 ) ;
COMPONENTS 1 ;
- u1 INVX1 + PLACED ( 0 0 ) N ;
END COMPONENTS
NETS 1 ;
- n1 ( u1 A ) ;
END NETS
END DESIGN
)DEF",
                                   "eccdb_recovered_after_rollback.def");
  EXPECT_NO_THROW(DefDesignImporter(design).import(recovery));
  EXPECT_TRUE(design.netlistStorage().findInstance("u1"));
  EXPECT_TRUE(design.netlistStorage().findRegularNet("n1"));
  EXPECT_EQ(design.netlistStorage().instanceTermCount(), 2u);
  EXPECT_NO_THROW(design.netlistStorage().validateRestoredInstanceTerms());
}

TEST_F(DefDesignRoundTripTest, ImportsAndExportsGeneratedDefVia)
{
  const auto input = writeInput(R"DEF(VERSION 5.8 ;
DESIGN generated_via ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 100 100 ) ;
VIAS 1 ;
- GENERATED
  + VIARULE GEN12
  + CUTSIZE 10 12
  + LAYERS M1 V1 M2
  + CUTSPACING 20 22
  + ENCLOSURE 3 4 5 6
  + ROWCOL 2 3
  + PATTERN 1_80_1_60_MR
  + ORIGIN 7 -8
  + OFFSET 9 10 -11 -12
  ;
END VIAS
END DESIGN
)DEF",
                                "eccdb_generated_via.def");
  DesignStore first{tech, library.libraryRegistry()};
  DefDesignImporter(first).import(input);
  const auto id = first.routingStorage().findVia("GENERATED");
  ASSERT_TRUE(id);
  const auto& via = first.routingStorage().via(id);
  EXPECT_NE(via.flags & DesignViaFlag::kGenerated, 0u);
  EXPECT_EQ(via.generated.cut_size_x, 10);
  EXPECT_EQ(via.generated.cut_size_y, 12);
  EXPECT_EQ(via.generated.row_count, 2u);
  EXPECT_EQ(via.generated.column_count, 3u);
  EXPECT_EQ(via.generated.cut_pattern, "1_80_1_60_MR");
  EXPECT_EQ(via.generated.origin, (Point{7, -8}));
  EXPECT_EQ(via.generated.bottom_offset, (Point{9, 10}));
  EXPECT_EQ(via.generated.top_offset, (Point{-11, -12}));
  const TechLayerId cut_layer{via.generated.cut_layer.entity()};
  const DesignNetVia placement{.design_via = id, .origins = {{0, 0}}, .orientation = DesignOrientation::kN};
  std::vector<Rect> cuts;
  const auto collect_cut = [&](TechLayerId layer, Rect bounds) {
    if (layer == cut_layer) cuts.push_back(bounds);
  };
  ASSERT_TRUE(first.routingStorage().forEachViaLayerBounds(placement, collect_cut));
  EXPECT_EQ(cuts, (std::vector<Rect>{{-28, -31, -18, -19}, {2, 3, 12, 15}, {32, 3, 42, 15}}));

  auto sparse = via;
  sparse.generated.cut_pattern = "1_80_1_40";
  first.routingStorage().updateVia(id, std::move(sparse));
  cuts.clear();
  ASSERT_TRUE(first.routingStorage().forEachViaLayerBounds(placement, collect_cut, true));
  EXPECT_EQ(cuts, (std::vector<Rect>{{-28, -31, 12, 15}}));
  auto original = first.routingStorage().via(id);
  original.generated.cut_pattern = "1_80_1_60_MR";
  first.routingStorage().updateVia(id, std::move(original));

  const auto text = DefDesignExporter(first).exportText();
  EXPECT_NE(text.find("+ VIARULE GEN12"), std::string::npos);
  EXPECT_NE(text.find("+ ROWCOL 2 3"), std::string::npos);
  EXPECT_NE(text.find("+ PATTERN 1_80_1_60_MR"), std::string::npos);
  const auto output = writeInput(text, "eccdb_generated_via_output.def");
  DesignStore second{tech, library.libraryRegistry()};
  DefDesignImporter(second).import(output);
  const auto second_id = second.routingStorage().findVia("GENERATED");
  ASSERT_TRUE(second_id);
  EXPECT_EQ(second.routingStorage().via(second_id).generated.cut_pattern, "1_80_1_60_MR");
  EXPECT_EQ(second.routingStorage().via(second_id).generated.top_offset, (Point{-11, -12}));
}

TEST_F(DefDesignRoundTripTest, PreservesRegularAndSpecialConnectionsOnTheSamePins)
{
  const auto input = writeInput(R"DEF(VERSION 5.8 ;
DESIGN shared_connections ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 100 100 ) ;
COMPONENTS 1 ;
- u1 INVX1 ;
END COMPONENTS
PINS 1 ;
- IO + NET shared + SPECIAL + DIRECTION INOUT ;
END PINS
SPECIALNETS 1 ;
- shared ( PIN IO ) ( u1 A ) ( PIN IO ) ( u1 A ) + USE POWER ;
END SPECIALNETS
NETS 1 ;
- shared ( PIN IO ) ( u1 A ) ( PIN IO ) ( u1 A ) + USE SIGNAL ;
END NETS
END DESIGN
)DEF",
                                "eccdb_shared_regular_special.def");

  DesignStore first{tech, library.libraryRegistry()};
  DefDesignImporter importer(first);
  importer.import(input);
  EXPECT_TRUE(importer.diagnostics().empty());

  const auto regular = first.netlistStorage().findRegularNet("shared");
  const auto special = first.netlistStorage().findSpecialNet("shared");
  ASSERT_TRUE(regular);
  ASSERT_TRUE(special);
  ASSERT_NE(regular, special);
  const auto io = first.netlistStorage().findBlockTerm("IO");
  const auto instance = first.netlistStorage().findInstance("u1");
  const auto instance_pin = first.netlistStorage().findInstanceTerm(instance, "A");
  ASSERT_TRUE(io);
  ASSERT_TRUE(instance_pin);
  EXPECT_EQ(first.netlistStorage().blockTerm(io).net, regular);
  EXPECT_EQ(first.netlistStorage().blockTerm(io).special_net, special);
  EXPECT_EQ(first.netlistStorage().instanceTerm(instance_pin).net, regular);
  EXPECT_EQ(first.netlistStorage().instanceTerm(instance_pin).special_net, special);
  for (const auto net : {regular, special}) {
    ASSERT_EQ(first.netlistStorage().instanceTerms(net).size(), 1u);
    EXPECT_EQ(first.netlistStorage().instanceTerms(net).front(), instance_pin);
    ASSERT_EQ(first.netlistStorage().blockTerms(net).size(), 1u);
    EXPECT_EQ(first.netlistStorage().blockTerms(net).front(), io);
  }

  const auto text = DefDesignExporter(first).exportText();
  EXPECT_NE(text.find("+ SPECIAL"), std::string::npos);
  EXPECT_NE(text.find("- shared\n  ( u1 A )\n  ( PIN IO )\n  + USE POWER"), std::string::npos);
  EXPECT_NE(text.find("- shared\n  ( PIN IO )\n  ( u1 A )\n  + USE SIGNAL"), std::string::npos);
  const auto output = writeInput(text, "eccdb_shared_regular_special_output.def");
  DesignStore second{tech, library.libraryRegistry()};
  DefDesignImporter(second).import(output);
  EXPECT_TRUE(second.netlistStorage().findRegularNet("shared"));
  EXPECT_TRUE(second.netlistStorage().findSpecialNet("shared"));
}

TEST_F(DefDesignRoundTripTest, ReconnectsRepeatedPinDeclarationsWithoutStaleReverseConnections)
{
  const auto input = writeInput(R"DEF(VERSION 5.8 ;
DESIGN reconnected_pins ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 100 100 ) ;
COMPONENTS 1 ;
- u1 INVX1 ;
END COMPONENTS
PINS 1 ;
- IO + NET n2 + DIRECTION INPUT ;
END PINS
NETS 2 ;
- n1 ( PIN IO ) ( u1 A ) ;
- n2 ( PIN IO ) ( u1 A ) ;
END NETS
END DESIGN
)DEF",
                                "eccdb_reconnected_pins.def");
  DesignStore design{tech, library.libraryRegistry()};
  DefDesignImporter importer(design);
  importer.import(input);
  auto& netlist = design.netlistStorage();
  const auto first = netlist.findRegularNet("n1");
  const auto second = netlist.findRegularNet("n2");
  const auto pin = netlist.findInstanceTerm(netlist.findInstance("u1"), "A");
  const auto io = netlist.findBlockTerm("IO");
  EXPECT_TRUE(netlist.instanceTerms(first).empty());
  EXPECT_TRUE(netlist.blockTerms(first).empty());
  ASSERT_EQ(netlist.instanceTerms(second).size(), 1u);
  EXPECT_EQ(netlist.instanceTerms(second).front(), pin);
  ASSERT_EQ(netlist.blockTerms(second).size(), 1u);
  EXPECT_EQ(netlist.blockTerms(second).front(), io);
  EXPECT_EQ(netlist.instanceTerm(pin).net, second);
  EXPECT_EQ(netlist.blockTerm(io).net, second);
}

TEST_F(DefDesignRoundTripTest, RejectsMustJoinIoPinBeforeConnecting)
{
  const auto input = writeInput(R"DEF(VERSION 5.8 ;
DESIGN invalid_mustjoin ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 100 100 ) ;
PINS 1 ;
- IO + NET n1 + DIRECTION INPUT ;
END PINS
NETS 1 ;
- MUSTJOIN ( PIN IO ) ;
END NETS
END DESIGN
)DEF",
                                "eccdb_invalid_mustjoin_io.def");
  DesignStore design{tech, library.libraryRegistry()};
  EXPECT_THROW(DefDesignImporter(design).import(input), std::runtime_error);
  EXPECT_EQ(design.netlistStorage().netCount(), 0u);
  EXPECT_EQ(design.netlistStorage().blockTermCount(), 0u);
}

TEST_F(DefDesignRoundTripTest, ImportsAndExportsRectangularFillsAndMustJoinNets)
{
  const auto input = writeInput(R"DEF(VERSION 5.8 ;
DESIGN fill_and_mustjoin ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 1000 1000 ) ;
COMPONENTS 2 ;
- u1 INVX1 + PLACED ( 0 0 ) N ;
- u2 INVX1 + PLACED ( 100 0 ) N ;
END COMPONENTS
FILLS 1 ;
- LAYER M1 + MASK 2 + OPC
  RECT ( 10 20 ) ( 30 40 )
  RECT ( 50 60 ) ( 80 90 ) ;
END FILLS
NETS 1 ;
- MUSTJOIN ( u1 Y ) ;
END NETS
END DESIGN
)DEF",
                                "eccdb_fill_mustjoin.def");

  DesignStore first{tech, library.libraryRegistry()};
  DefDesignImporter importer(first);
  importer.import(input);
  EXPECT_TRUE(importer.diagnostics().empty());

  ASSERT_EQ(first.fillStorage().fillCount(), 1u);
  const auto fill_id = first.fillStorage().fills().front();
  const auto& fill = first.fillStorage().fill(fill_id);
  EXPECT_EQ(fill.mask, 2u);
  EXPECT_NE(fill.flags & DesignFillFlag::kOpc, 0u);
  ASSERT_EQ(fill.geometry.rects.size(), 2u);
  EXPECT_EQ(fill.geometry.rects, (std::vector<Rect>{{10, 20, 30, 40}, {50, 60, 80, 90}}));

  const auto nets = first.netlistStorage().regularNets();
  ASSERT_EQ(nets.size(), 1u);
  EXPECT_NE(first.netlistStorage().net(nets.front()).flags & DesignNetFlag::kMustJoin, 0u);
  EXPECT_EQ(first.netlistStorage().instanceTerms(nets.front()).size(), 1u);

  const auto text = DefDesignExporter(first).exportText();
  EXPECT_NE(text.find("FILLS 1 ;"), std::string::npos);
  EXPECT_NE(text.find("- LAYER M1 + MASK 2 + OPC"), std::string::npos);
  EXPECT_NE(text.find("- MUSTJOIN ( "), std::string::npos);
  EXPECT_EQ(text.find("- __idb_mustjoin_"), std::string::npos);

  const auto output = writeInput(text, "eccdb_fill_mustjoin_output.def");
  DesignStore second{tech, library.libraryRegistry()};
  DefDesignImporter reimporter(second);
  reimporter.import(output);
  EXPECT_TRUE(reimporter.diagnostics().empty());
  EXPECT_EQ(second.fillStorage().fillCount(), 1u);
  const auto second_nets = second.netlistStorage().regularNets();
  ASSERT_EQ(second_nets.size(), 1u);
  EXPECT_NE(second.netlistStorage().net(second_nets.front()).flags & DesignNetFlag::kMustJoin, 0u);
  EXPECT_EQ(second.netlistStorage().instanceTerms(second_nets.front()).size(), 1u);
}

TEST_F(DefDesignRoundTripTest, ReportsLegacyGroupSoftConstraintsSeparatelyFromStoredProperties)
{
  const auto input = writeInput(R"DEF(VERSION 5.4 ;
DESIGN group_properties ;
UNITS DISTANCE MICRONS 1000 ;
PROPERTYDEFINITIONS
  GROUP label STRING ;
END PROPERTYDEFINITIONS
DIEAREA ( 0 0 ) ( 1000 1000 ) ;
COMPONENTS 1 ;
- u1 INVX1 ;
END COMPONENTS
GROUPS 1 ;
- logic u1 + SOFT MAXX 100 MAXY 200 MAXHALFPERIMETER 250 + PROPERTY label "test group" ;
END GROUPS
END DESIGN
)DEF",
                                "eccdb_group_soft_properties.def");
  DesignStore design{tech, library.libraryRegistry()};
  DefDesignImporter importer(design);
  importer.import(input);
  ASSERT_EQ(importer.diagnostics().size(), 1u);
  EXPECT_EQ(importer.diagnostics().front().statement, "GROUP SOFT");
  EXPECT_EQ(importer.diagnostics().front().occurrence_count, 3u);

  const auto check_label = [](const DesignStore& store) {
    const auto group = store.constraintStorage().findGroup("logic");
    ASSERT_TRUE(group);
    const auto* properties = store.designRegistry().registry().try_get<DesignObjectProperties>(group.entity());
    ASSERT_NE(properties, nullptr);
    ASSERT_EQ(properties->values.size(), 1u);
    EXPECT_EQ(properties->values.front().name, "label");
    EXPECT_EQ(properties->values.front().value, "test group");
    EXPECT_EQ(properties->values.front().type, DesignPropertyType::kString);
  };
  check_label(design);
  DesignStore restored{tech, library.libraryRegistry()};
  DefDesignImporter reimporter(restored);
  reimporter.import(writeInput(DefDesignExporter(design).exportText(), "eccdb_group_properties_reloaded.def"));
  EXPECT_TRUE(reimporter.diagnostics().empty());
  check_label(restored);
}

TEST_F(DefDesignRoundTripTest, ResolvesGroupRegionDeclaredAfterGroups)
{
  const auto input = writeInput(R"DEF(VERSION 5.8 ;
DESIGN forward_group_region ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 1000 1000 ) ;
COMPONENTS 1 ;
- u1 INVX1 + PLACED ( 0 0 ) N ;
END COMPONENTS
GROUPS 1 ;
- logic u1 + REGION late_region ;
END GROUPS
REGIONS 1 ;
- late_region ( 0 0 ) ( 500 500 ) + TYPE FENCE ;
END REGIONS
END DESIGN
)DEF",
                                "eccdb_forward_group_region.def");

  DesignStore design{tech, library.libraryRegistry()};
  DefDesignImporter(design).import(input);

  const auto group_id = design.constraintStorage().findGroup("logic");
  const auto region_id = design.constraintStorage().findRegion("late_region");
  ASSERT_TRUE(group_id);
  ASSERT_TRUE(region_id);
  const auto& group = design.constraintStorage().group(group_id);
  EXPECT_NE(group.flags & DesignGroupFlag::kHasRegion, 0u);
  EXPECT_EQ(group.region, region_id);
  ASSERT_EQ(group.instances.size(), 1u);
  EXPECT_EQ(design.netlistStorage().instance(group.instances.front()).name, "u1");
}

TEST_F(DefDesignRoundTripTest, StoresPolygonAndViaFillsWithLayerFills)
{
  const auto input = writeInput(R"DEF(VERSION 5.8 ;
DESIGN unsupported_fills ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 1000 1000 ) ;
FILLS 2 ;
- LAYER M1
  POLYGON ( 10 10 ) ( 30 10 ) ( 30 30 ) ( 10 30 ) ;
- VIA VIA12
  ( 50 60 ) ;
END FILLS
END DESIGN
)DEF",
                                "eccdb_unsupported_fills.def");

  DesignStore design{tech, library.libraryRegistry()};
  DefDesignImporter importer(design);
  importer.import(input);
  const auto fills = design.fillStorage().fills();
  ASSERT_EQ(fills.size(), 2u);
  EXPECT_EQ(design.fillStorage().fill(fills.front()).geometry.polygons.size(), 1u);
  EXPECT_TRUE(design.fillStorage().fill(fills.back()).isVia());
  EXPECT_TRUE(importer.diagnostics().empty());
}

}  // namespace
}  // namespace eccdb
