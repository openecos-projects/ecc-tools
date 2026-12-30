// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <streambuf>
#include <string>
#include <string_view>
#include <utility>

#include "def/DefDesignExporter.h"
#include "def/DefDesignImporter.h"
#include "library/LibraryStore.h"
#include "tech/layer/TechLayerTypes.h"
#include "tech/cut_layer/model/CutLayerComponents.h"
#include "tech/non_default_rule/model/NonDefaultRuleComponents.h"
#include "tech/routing_layer/model/RoutingLayerComponents.h"
#include "tech/via_master/model/ViaMasterComponents.h"
#include "tech/via_rule_generate/model/ViaRuleGenerateComponents.h"

#include "ComplexDefFixture.h"

namespace eccdb {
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

std::string singleRouteDef(std::string_view route, std::string_view via_section = {})
{
  std::string text = "VERSION 5.8 ;\n"
                     "DESIGN route_semantics ;\n"
                     "UNITS DISTANCE MICRONS 1000 ;\n"
                     "DIEAREA ( 0 0 ) ( 1000 1000 ) ;\n";
  text += via_section;
  text += "NETS 1 ;\n- signal + ROUTED ";
  text += route;
  text += " ;\nEND NETS\nEND DESIGN\n";
  return text;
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
