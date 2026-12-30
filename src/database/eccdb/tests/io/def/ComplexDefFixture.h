// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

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

namespace eccdb::test {

class ComplexDefFixture : public testing::Test
{
 protected:
  void SetUp() override
  {
    const auto layer_entity = tech.registry().create();
    tech.registry().emplace<TechLayerInfo>(layer_entity, TechLayerInfo{.name = "M1", .mask_count = 3});
    tech.registry().emplace<TechRoutingLayer>(layer_entity, TechRoutingLayer{});

    const auto cut_entity = tech.registry().create();
    tech.registry().emplace<TechLayerInfo>(cut_entity, TechLayerInfo{.name = "V1"});
    tech.registry().emplace<TechCutLayer>(cut_entity, TechCutLayer{});

    const auto top_entity = tech.registry().create();
    tech.registry().emplace<TechLayerInfo>(top_entity, TechLayerInfo{.name = "M2"});
    tech.registry().emplace<TechRoutingLayer>(top_entity, TechRoutingLayer{});

    const auto via_rule_entity = tech.registry().create();
    tech.registry().emplace<TechViaRuleGenerate>(via_rule_entity, TechViaRuleGenerate{.name = "GEN12", .properties = {}});
    tech.registry().emplace<TechViaRuleGenerateBottomLayer>(via_rule_entity,
                                                            TechViaRuleGenerateBottomLayer{.layer = TechRoutingLayerId{layer_entity}});
    tech.registry().emplace<TechViaRuleGenerateCutLayer>(
        via_rule_entity, TechViaRuleGenerateCutLayer{.layer = TechCutLayerId{cut_entity}, .cut_rect = {}});
    tech.registry().emplace<TechViaRuleGenerateTopLayer>(via_rule_entity,
                                                         TechViaRuleGenerateTopLayer{.layer = TechRoutingLayerId{top_entity}});

    const auto via_entity = tech.registry().create();
    tech.registry().emplace<TechViaMaster>(via_entity, TechViaMaster{.name = "VIA12", .properties = {}});

    const auto ndr_entity = tech.registry().create();
    tech.registry().emplace<TechNonDefaultRule>(ndr_entity, TechNonDefaultRule{.name = "WIDE"});

    const auto site = library.siteStorage().createSite(
        LibrarySite{.name = "CORE", .width = 20, .height = 40, .site_class = LibrarySiteClass::kCore, .symmetry_r90 = true});
    const auto master = library.cellMasterStorage().createCellMaster(
        LibraryCellMaster{.name = "INVX1", .site = site, .width = 20, .height = 40, .terms = {}});
    static_cast<void>(library.masterTermStorage().createMasterTerm(
        master, LibraryMasterTerm{.name = "A", .direction = LibraryMasterTermDirection::kInput, .master = {}, .ports = {}}));
    static_cast<void>(library.masterTermStorage().createMasterTerm(
        master, LibraryMasterTerm{.name = "Y", .direction = LibraryMasterTermDirection::kOutput, .master = {}, .ports = {}}));
  }

  std::filesystem::path writeInput(std::string_view text, std::string_view name)
  {
    const auto path = std::filesystem::path(testing::TempDir()) / std::string(name);
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << text;
    output.close();
    return path;
  }

  TechRegistry tech;
  LibraryStore library{tech};
};

inline constexpr std::string_view kComplexDef = R"DEF(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN top ;
UNITS DISTANCE MICRONS 1000 ;

PROPERTYDEFINITIONS
  ROW ROW_KIND STRING ;
  ROW ROW_INDEX INTEGER ;
END PROPERTYDEFINITIONS

DIEAREA ( 0 0 ) ( 2000 2000 ) ;
ROW ROW0 CORE 0 0 N DO 10 BY 1 + PROPERTY ROW_KIND "logic" ROW_INDEX 2 ;
TRACKS X 0 DO 20 STEP 100 MASK 1 SAMEMASK LAYER M1 ;
GCELLGRID X 0 DO 4 STEP 500 ;

VIAS 1 ;
- LOCAL
  + RECT M1 ( -5 -5 ) ( 5 5 )
  ;
END VIAS

COMPONENTS 1 ;
- u1 INVX1
  + SOURCE NETLIST
  + WEIGHT 2
  + REGION FENCE
  + HALO SOFT 10 20 30 40
  + ROUTEHALO 50 M1 M1
  + PLACED ( 100 200 ) N
  ;
END COMPONENTS

PINS 1 ;
- IN
  + NET n1
  + DIRECTION INPUT
  + USE SIGNAL
  + PORT
    + LAYER M1 MASK 2 SPACING 4 ( -10 -10 ) ( 10 10 )
    + VIA LOCAL MASK 123 ( 0 0 )
    + FIXED ( 0 100 ) N
  + PORT
    + POLYGON M1 DESIGNRULEWIDTH 6 ( 20 20 ) ( 40 20 ) ( 40 40 ) ( 20 40 )
    + PLACED ( 100 100 ) S
  ;
END PINS

BLOCKAGES 1 ;
- LAYER M1 + SLOTS + EXCEPTPGNET + SPACING 5 + MASK 2
  RECT ( 300 300 ) ( 400 400 )
  POLYGON ( 500 500 ) ( 600 500 ) ( 600 600 ) ( 500 600 ) ;
END BLOCKAGES

REGIONS 1 ;
- FENCE ( 0 0 ) ( 1000 1000 ) + TYPE FENCE ;
END REGIONS

GROUPS 1 ;
- logic u* + REGION FENCE ;
END GROUPS

SPECIALNETS 1 ;
- VDD
  ( u1 Y )
  + USE POWER
  + ORIGINAL source_vdd
  + PATTERN TRUNK
  + FREQUENCY 60.5
  + STYLE 6
  + VOLTAGE 900
  + SPACING M1 12 RANGE 20 40
  + FIXED + SHAPE RING + MASK 2 + POLYGON M1
    ( 300 300 ) ( 400 300 ) ( 400 400 ) ( 300 400 )
  + SHIELD n1 + SHAPE BLOCKRING + RECT M1 ( 500 500 ) ( 600 600 )
  + COVER + MASK 123 + VIA LOCAL FN ( 700 700 ) ( 800 800 )
  + ROUTED M1 20 + SHAPE STRIPE + STYLE 4
    ( 0 200 ) ( 100 200 ) MASK 123 VIA12 N DO 2 BY 3 STEP 40 50
    NEW M1 30 ( 100 200 ) ( 200 200 )
  ;
END SPECIALNETS

NETS 1 ;
- n1
  ( PIN IN )
  ( u1 A )
  + USE SIGNAL
  + SOURCE NETLIST
  + WEIGHT 3
  + NONDEFAULTRULE WIDE
  + ORIGINAL source_n1
  + PATTERN STEINER
  + ESTCAP 1.25
  + FREQUENCY 2.5
  + XTALK 4
  + STYLE 7
  + ROUTED M1 STYLE 3
    ( 0 100 ) VIRTUAL ( 50 100 ) ( 100 100 5 ) MASK 123 LOCAL FN RECT ( -2 -2 2 2 )
    NEW M1 TAPER ( 100 100 ) ( 100 300 ) VIA12 S
  ;
END NETS

END DESIGN
)DEF";

inline void expectComplexRouting(const DesignStore& design)
{
  const auto& netlist = design.netlistStorage();
  const auto& routing = design.routingStorage();

  const auto regular_net = netlist.findNet("n1");
  ASSERT_TRUE(regular_net);
  ASSERT_FALSE(netlist.isSpecialNet(regular_net));
  const auto* regular_options = netlist.netOptions(regular_net);
  ASSERT_NE(regular_options, nullptr);
  EXPECT_EQ(regular_options->original, "source_n1");
  EXPECT_EQ(regular_options->pattern, DesignNetPattern::kSteiner);
  EXPECT_DOUBLE_EQ(regular_options->estimated_capacitance, 1.25);
  EXPECT_DOUBLE_EQ(regular_options->frequency, 2.5);
  EXPECT_EQ(regular_options->xtalk, 4);
  EXPECT_EQ(regular_options->style, 7);
  const auto regular_wires = routing.wires(regular_net);
  ASSERT_EQ(regular_wires.size(), 1u);
  std::vector<DesignRouteShapeId> regular_path0;
  std::vector<DesignRouteShapeId> regular_path1;
  for (const auto shape_id : routing.shapeIds(regular_wires.front())) {
    const auto source_path = routing.shape(shape_id).source_path;
    (source_path == 0u ? regular_path0 : regular_path1).push_back(shape_id);
  }
  ASSERT_FALSE(regular_path0.empty());
  ASSERT_FALSE(regular_path1.empty());
  std::size_t regular_segments = 0;
  std::size_t regular_vias = 0;
  std::size_t regular_patches = 0;
  bool saw_virtual_point = false;
  bool saw_extended_point = false;
  for (const auto shape_id : regular_path0) {
    const auto& shape = routing.shape(shape_id);
    if (const auto* segment = std::get_if<DesignRouteSegment>(&shape.geometry); segment != nullptr) {
      ++regular_segments;
      saw_virtual_point = saw_virtual_point || (segment->begin.flags & DesignWirePointFlag::kVirtual) != 0u
                          || (segment->end.flags & DesignWirePointFlag::kVirtual) != 0u;
      saw_extended_point = saw_extended_point || ((segment->begin.flags & DesignWirePointFlag::kHasExtension) != 0u
                                                   && segment->begin.extension == 5)
                           || ((segment->end.flags & DesignWirePointFlag::kHasExtension) != 0u
                               && segment->end.extension == 5);
    } else if (const auto* via = std::get_if<DesignRouteVia>(&shape.geometry); via != nullptr) {
      ++regular_vias;
      EXPECT_EQ(via->via.orientation, DesignOrientation::kFN);
      EXPECT_EQ(via->via.top_mask, 1u);
      EXPECT_EQ(via->via.cut_mask, 2u);
      EXPECT_EQ(via->via.bottom_mask, 3u);
    } else if (std::holds_alternative<DesignRoutePatch>(shape.geometry)) {
      ++regular_patches;
      EXPECT_EQ(std::get<DesignRoutePatch>(shape.geometry).rectangle, (Rect{98, 98, 102, 102}));
    }
  }
  // The initial jump is a pair of DEF cursor records, not a metal segment.
  ASSERT_EQ(regular_path0.size(), 5u);
  const auto start = std::get<DesignRoutePoint>(routing.shape(regular_path0[0]).geometry).point;
  const auto jump = std::get<DesignRoutePoint>(routing.shape(regular_path0[1]).geometry).point;
  EXPECT_EQ(start.position, (Point{0, 100}));
  EXPECT_EQ(jump.position, (Point{50, 100}));
  EXPECT_NE(jump.flags & DesignWirePointFlag::kVirtual, 0u);
  EXPECT_EQ(regular_segments, 1u);
  EXPECT_EQ(regular_vias, 1u);
  EXPECT_EQ(regular_patches, 1u);
  EXPECT_TRUE(saw_virtual_point);
  EXPECT_TRUE(saw_extended_point);
  EXPECT_TRUE(std::all_of(regular_path1.begin(), regular_path1.end(), [&](const auto shape_id) {
    return (routing.shape(shape_id).flags & DesignWirePathFlag::kTaper) != 0u;
  }));

  const auto special_net = netlist.findNet("VDD");
  ASSERT_TRUE(special_net);
  ASSERT_TRUE(netlist.isSpecialNet(special_net));
  const auto* special_options = netlist.netOptions(special_net);
  ASSERT_NE(special_options, nullptr);
  EXPECT_EQ(special_options->original, "source_vdd");
  EXPECT_EQ(special_options->pattern, DesignNetPattern::kTrunk);
  EXPECT_DOUBLE_EQ(special_options->frequency, 60.5);
  EXPECT_EQ(special_options->style, 6);
  EXPECT_EQ(special_options->voltage, 900);
  ASSERT_EQ(special_options->spacing_rules.size(), 1u);
  EXPECT_EQ(special_options->spacing_rules[0].spacing, 12);
  EXPECT_NE(special_options->spacing_rules[0].flags & DesignNetSpacingRuleFlag::kHasRange, 0u);
  EXPECT_EQ(special_options->spacing_rules[0].range_left, 20);
  EXPECT_EQ(special_options->spacing_rules[0].range_right, 40);
  const auto special_wires = routing.wires(special_net);
  ASSERT_EQ(special_wires.size(), 1u);
  std::vector<DesignRouteShapeId> special_path0;
  for (const auto shape_id : routing.shapeIds(special_wires.front())) {
    if (routing.shape(shape_id).source_path == 0u) special_path0.push_back(shape_id);
  }
  ASSERT_FALSE(special_path0.empty());
  bool saw_special_attributes = false;
  bool saw_special_via = false;
  for (const auto shape_id : special_path0) {
    const auto& shape = routing.shape(shape_id);
    if (const auto* attributes = routing.shapeAttributes(shape_id); attributes != nullptr) {
      saw_special_attributes = true;
      EXPECT_EQ(attributes->width, 20);
      EXPECT_EQ(attributes->shape, "STRIPE");
      EXPECT_EQ(attributes->style, 4);
    }
    if (const auto* via = std::get_if<DesignRouteVia>(&shape.geometry); via != nullptr) {
      saw_special_via = true;
      EXPECT_EQ(via->via.columns, 2u);
      EXPECT_EQ(via->via.rows, 3u);
      EXPECT_EQ(via->via.step_x, 40);
      EXPECT_EQ(via->via.step_y, 50);
    }
  }
  EXPECT_TRUE(saw_special_attributes);
  EXPECT_TRUE(saw_special_via);

  const auto records = design.routingStorage().netShapes(special_net);
  ASSERT_EQ(records.size(), 3u);
  const DesignNetRectangle* rectangle = nullptr;
  const DesignNetPolygon* polygon = nullptr;
  const DesignNetVia* via = nullptr;
  for (const auto& record : records) {
    if (const auto* value = std::get_if<DesignNetRectangle>(&record.shape)) {
      rectangle = value;
    } else if (const auto* value = std::get_if<DesignNetPolygon>(&record.shape)) {
      polygon = value;
    } else if (const auto* value = std::get_if<DesignNetVia>(&record.shape)) {
      via = value;
    }
  }
  ASSERT_NE(rectangle, nullptr);
  EXPECT_EQ(rectangle->route_status, DesignWireStatus::kShield);
  EXPECT_EQ(rectangle->shield_net, "n1");
  EXPECT_EQ(rectangle->shape, "BLOCKRING");
  EXPECT_EQ(rectangle->rectangle, (Rect{500, 500, 600, 600}));
  ASSERT_NE(polygon, nullptr);
  EXPECT_EQ(polygon->route_status, DesignWireStatus::kFixed);
  EXPECT_EQ(polygon->mask, 2u);
  EXPECT_EQ(polygon->points, (std::vector<Point>{{300, 300}, {400, 300}, {400, 400}, {300, 400}}));
  ASSERT_NE(via, nullptr);
  EXPECT_TRUE(via->design_via);
  EXPECT_EQ(via->orientation, DesignOrientation::kFN);
  EXPECT_EQ(via->top_mask, 1u);
  EXPECT_EQ(via->cut_mask, 2u);
  EXPECT_EQ(via->bottom_mask, 3u);
  EXPECT_EQ(via->origins, (std::vector<Point>{{700, 700}, {800, 800}}));
}

}  // namespace eccdb::test
