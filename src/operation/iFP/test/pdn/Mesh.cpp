// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "Fixtures.hpp"
#include "IdbViaRule.h"
#include "Logger.hpp"
#include "PDNGenerator.hpp"
#include "Utility.hpp"
#include "idm.h"

namespace ifp {

bool check(bool condition, const std::string& message)
{
  if (!condition) {
    FPLOG.warn(Loc::current(), message);
  }
  return condition;
}

void addLayer(std::string name, int32_t order, Direction direction)
{
  RoutingLayer layer;
  layer.set_name(name);
  layer.set_order(order);
  layer.set_prefer_direction(direction);
  FPDM.getDatabase().get_routing_layer_name_to_idx_map()[name] = static_cast<int32_t>(FPDM.getDatabase().get_routing_layer_list().size());
  FPDM.getDatabase().get_routing_layer_list().push_back(layer);
}

void addConnect(std::string first_layer, std::string second_layer)
{
  PGLayerPair pair;
  pair.set_first_layer_name(first_layer);
  pair.set_second_layer_name(second_layer);
  FPDM.getConfig().pg_layer_pair_list.push_back(pair);
}

void initFixture(const std::string& directory)
{
  FPDM.getConfig() = Config();
  FPDM.getDatabase() = Database();
  FPDM.getConfig().pg_temp_directory_path = directory + "/";
  FPDM.getDatabase().set_micron_dbu(2000);
  FPDM.getDatabase().get_core().set_rect(1001, 2003, 21001, 22003);

  PGGlobalConnect power;
  power.set_net_name("VDD_A");
  power.set_pin_name("PWR");
  power.set_net_type(PGNetType::kPower);
  FPDM.getConfig().pg_connect_list.push_back(power);
  PGGlobalConnect ground;
  ground.set_net_name("VSS_B");
  ground.set_pin_name("GND");
  ground.set_net_type(PGNetType::kGround);
  FPDM.getConfig().pg_connect_list.push_back(ground);

  // Technology order, layer names and insertion order deliberately disagree.
  addLayer("M2", 20, Direction::kHorizontal);
  addLayer("RDL", 30, Direction::kHorizontal);
  addLayer("M99", 2, Direction::kHorizontal);
  addLayer("M10", 10, Direction::kVertical);
}

void addLine(std::string net, std::string layer, PGSegmentType type, int32_t x1, int32_t y1, int32_t x2, int32_t y2, int32_t width)
{
  PGSegment segment;
  segment.set_net_name(net);
  segment.set_layer_name(layer);
  segment.set_type(type);
  segment.set_start_coord(x1, y1);
  segment.set_end_coord(x2, y2);
  segment.set_width(width);
  FPDM.getDatabase().get_pg_segment_list().push_back(segment);
}

void addVia(std::string net, std::string bottom_layer, std::string top_layer, int32_t x, int32_t y, int32_t width, int32_t height)
{
  PGSegment via;
  via.set_net_name(net);
  via.set_type(PGSegmentType::kVia);
  via.set_bottom_layer_name(bottom_layer);
  via.set_top_layer_name(top_layer);
  via.set_start_coord(x, y);
  via.set_end_coord(x, y);
  via.set_via_width(width);
  via.set_via_height(height);
  via.set_generated(true);
  FPDM.getDatabase().get_pg_segment_list().push_back(via);
}

bool hasVia(std::string net, std::string bottom_layer, std::string top_layer, int32_t x, int32_t y)
{
  for (PGSegment& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_type() == PGSegmentType::kVia && segment.get_net_name() == net && segment.get_bottom_layer_name() == bottom_layer
        && segment.get_top_layer_name() == top_layer && segment.get_start_x() == x && segment.get_start_y() == y) {
      return true;
    }
  }
  return false;
}

bool hasVerticalSegmentSpanning(const std::string& layer, int32_t x, int32_t y1, int32_t y2)
{
  for (PGSegment& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (!segment.is_vertical() || segment.get_layer_name() != layer || segment.get_start_x() != x) {
      continue;
    }
    if (std::max(segment.get_ll_y(), y1) < std::min(segment.get_ur_y(), y2)) {
      return true;
    }
  }
  return false;
}

bool hasHorizontalSegmentSpanning(const std::string& layer, int32_t y, int32_t x1, int32_t x2)
{
  for (PGSegment& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (!segment.is_horizontal() || segment.get_layer_name() != layer || segment.get_start_y() != y) {
      continue;
    }
    if (std::max(segment.get_ll_x(), x1) < std::min(segment.get_ur_x(), x2)) {
      return true;
    }
  }
  return false;
}

bool hasVerticalSegmentSpanning(const std::string& net, const std::string& layer, int32_t x, int32_t y1, int32_t y2)
{
  for (PGSegment& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_net_name() != net || !segment.is_vertical() || segment.get_layer_name() != layer || segment.get_start_x() != x) {
      continue;
    }
    if (std::max(segment.get_ll_y(), y1) < std::min(segment.get_ur_y(), y2)) {
      return true;
    }
  }
  return false;
}

bool checkPowerFile(const std::string& directory, const std::map<std::string, std::vector<PlanarCoord>>& expected, const std::string& bottom_layer,
                    const std::string& top_layer)
{
  std::ifstream file(directory + "/power.ploc");
  std::string line;
  std::getline(file, line);
  if (!check(line == "# name x_um y_um layer net", "Missing or incorrect PLOC header")) {
    return false;
  }
  std::set<std::string> source_names;
  for (const auto& [expected_net, coord_list] : expected) {
    for (int32_t idx = 0; idx < static_cast<int32_t>(coord_list.size()); idx++) {
      if (!check(static_cast<bool>(std::getline(file, line)), "Missing supply point")) {
        return false;
      }
      std::istringstream stream(line);
      std::string name;
      double x = 0.0;
      double y = 0.0;
      std::string layer;
      std::string net;
      std::string extra;
      if (!check(static_cast<bool>(stream >> name >> x >> y >> layer >> net) && !(stream >> extra), "PLOC must have five columns")) {
        return false;
      }
      if (!check(name == expected_net + "_" + std::to_string(idx) && source_names.insert(name).second && net == expected_net && layer == top_layer,
                 "Incorrect supply name, net or highest stripe layer")) {
        return false;
      }
      int32_t micron_dbu = FPDM.getDatabase().get_micron_dbu();
      if (!check(std::isfinite(x) && std::isfinite(y) && std::llround(x * micron_dbu) == coord_list[idx].get_x()
                     && std::llround(y * micron_dbu) == coord_list[idx].get_y(),
                 "Absolute micron coordinates must round-trip to the via position")) {
        return false;
      }
      if (!check(hasVia(net, bottom_layer, top_layer, coord_list[idx].get_x(), coord_list[idx].get_y()), "Supply point has no matching via")) {
        return false;
      }
    }
  }
  return check(!std::getline(file, line), "Unexpected or duplicate supply point");
}

void initPlacementHaloFixture(const std::string& directory)
{
  FPDM.getConfig() = Config();
  FPDM.getDatabase() = Database();
  FPDM.getConfig().pg_temp_directory_path = directory + "/";
  FPDM.getDatabase().set_micron_dbu(2000);
  FPDM.getDatabase().get_core().set_rect(0, 0, 400000, 400000);

  PGGlobalConnect power;
  power.set_net_name("VDD");
  power.set_pin_name("VDD");
  power.set_net_type(PGNetType::kPower);
  FPDM.getConfig().pg_connect_list.push_back(power);
  PGGlobalConnect ground;
  ground.set_net_name("VSS");
  ground.set_pin_name("VSS");
  ground.set_net_type(PGNetType::kGround);
  FPDM.getConfig().pg_connect_list.push_back(ground);

  addLayer("MET1", 1, Direction::kHorizontal);
  addLayer("MET4", 4, Direction::kVertical);
  addLayer("MET5", 5, Direction::kHorizontal);
}

void addPlacementHaloMacro(int32_t llx, int32_t lly, int32_t urx, int32_t ury, int32_t placement_halo, int32_t routing_halo)
{
  Instance macro;
  macro.set_macro(true);
  macro.set_placed(true);
  macro.set_bounding_rect(llx, lly, urx, ury);
  macro.get_placement_halo_rect().set_rect(llx - placement_halo, lly - placement_halo, urx + placement_halo, ury + placement_halo);
  macro.get_routing_halo_rect().set_rect(llx - routing_halo, lly - routing_halo, urx + routing_halo, ury + routing_halo);
  InstancePinShape pin;
  pin.set_pin_name("DUMMY");
  pin.set_layer_name("MET4");
  pin.set_rect(llx, lly, urx, ury);
  macro.get_pin_shape_list().push_back(pin);
  FPDM.getDatabase().get_instance_list().push_back(macro);
}

void initRepairReviewFixture(const std::string& directory)
{
  initPlacementHaloFixture(directory);
  FPDM.getDatabase().set_manufacture_grid(10);
  for (RoutingLayer& layer : FPDM.getDatabase().get_routing_layer_list()) {
    if (layer.get_name() == "MET4") {
      layer.set_spacing(100);
      layer.set_prefer_track_pitch(400);
      layer.set_prefer_track_offset(0);
    }
  }
  for (std::string layer : {"MET4", "MET5"}) {
    PGStripe stripe;
    stripe.set_layer_name(layer);
    stripe.set_width_micron(0.5);
    stripe.set_pitch_micron(10.0);
    stripe.set_offset_micron(500.0);
    FPDM.getConfig().pg_stripe_list.push_back(stripe);
  }
  addConnect("MET1", "MET4");
  addConnect("MET4", "MET5");
}

void initFloatingRailFixture(const std::string& directory, int32_t rail_width)
{
  initRepairReviewFixture(directory);
  addLine("VDD", "MET1", PGSegmentType::kFollowPin, 40000, 40000, 48000, 40000, rail_width);
  addLine("VDD", "MET4", PGSegmentType::kStripe, 90000, 20000, 90000, 80000, 1000);
  addLine("VDD", "MET5", PGSegmentType::kStripe, 30000, 60000, 130000, 60000, 1000);
}

void addIDBViaRule(idb::IdbLefService& lef, std::string bottom_name, std::string cut_name, std::string top_name)
{
  idb::IdbLayers* layers = lef.get_layout()->get_layers();
  idb::IdbLayerRouting* bottom = dynamic_cast<idb::IdbLayerRouting*>(layers->set_layer(bottom_name, "ROUTING"));
  idb::IdbLayerCut* cut = dynamic_cast<idb::IdbLayerCut*>(layers->set_layer(cut_name, "CUT"));
  idb::IdbLayerRouting* top = dynamic_cast<idb::IdbLayerRouting*>(layers->set_layer(top_name, "ROUTING"));
  idb::IdbViaRuleGenerate* rule = lef.get_layout()->get_via_rule_list()->add_via_rule_generate(cut_name + "_RULE");
  rule->set_layer_bottom(bottom);
  rule->set_layer_cut(cut);
  rule->set_layer_top(top);
  rule->set_cut_rect(-45, -45, 45, 45);
  rule->set_spacing(200, 200);
  rule->get_enclosure_bottom()->set_overhang_1(40);
  rule->get_enclosure_bottom()->set_overhang_2(35);
  rule->get_enclosure_top()->set_overhang_1(40);
  rule->get_enclosure_top()->set_overhang_2(35);
  cut->set_via_rule(rule);
}

namespace {

bool testGeneratedStripes(const std::string& directory)
{
  initFixture(directory);
  for (std::string layer : {"M2", "M10"}) {
    PGStripe stripe;
    stripe.set_layer_name(layer);
    stripe.set_width_micron(0.2);
    stripe.set_pitch_micron(4.0);
    stripe.set_offset_micron(0.0);
    FPDM.getConfig().pg_stripe_list.push_back(stripe);
  }
  addConnect("M2", "M10");
  addConnect("M10", "M2");
  FPPG.generate();
  std::map<std::string, std::vector<PlanarCoord>> expected;
  for (int32_t x : {1201, 9201, 17201}) {
    for (int32_t y : {2203, 10203, 18203}) {
      expected["VDD_A"].emplace_back(x, y);
    }
  }
  for (int32_t x : {5201, 13201}) {
    for (int32_t y : {6203, 14203}) {
      expected["VSS_B"].emplace_back(x, y);
    }
  }
  return checkPowerFile(directory, expected);
}

bool testConnectionTypes(const std::string& directory)
{
  initFixture(directory);
  addLine("VDD_A", "M2", PGSegmentType::kStripe, 100001, 600007, 900001, 600007);
  addLine("VDD_A", "M10", PGSegmentType::kStripe, 400003, 200001, 400003, 1000001);
  addLine("VDD_A", "M10", PGSegmentType::kStripe, 400003, 200001, 400003, 1000001, 300);
  addLine("VDD_A", "M99", PGSegmentType::kStripe, 100001, 300007, 900001, 300007);
  addLine("VDD_A", "M2", PGSegmentType::kFollowPin, 100001, 700013, 900001, 700013);
  addLine("VSS_B", "M2", PGSegmentType::kStripe, 100001, 800011, 900001, 800011);
  addLine("VSS_B", "M10", PGSegmentType::kStripe, 700009, 200001, 700009, 1000001);
  addConnect("M10", "M99");
  addConnect("M2", "M10");
  addConnect("M10", "M2");

  Instance macro;
  macro.set_macro(true);
  macro.set_placed(true);
  macro.get_routing_halo_rect().set_rect(499917, 599907, 500117, 600107);
  InstancePinShape pin;
  pin.set_pin_name("PWR");
  pin.set_layer_name("M10");
  pin.set_rect(499967, 599957, 500067, 600057);
  macro.get_pin_shape_list().push_back(pin);
  FPDM.getDatabase().get_instance_list().push_back(macro);
  FPPG.generate();
  return checkPowerFile(directory, {{"VDD_A", {PlanarCoord(400003, 600007)}}, {"VSS_B", {PlanarCoord(700009, 800011)}}})
         && check(hasVia("VDD_A", "M99", "M10", 400003, 300007), "Fixture must contain a lower-layer via")
         && check(hasVia("VDD_A", "M10", "M2", 400003, 700013), "Fixture must contain a rail-to-stripe via")
         && check(hasVia("VDD_A", "M10", "M2", 500017, 600007), "Fixture must contain a macro-pin via");
}

bool testPGSegmentRect()
{
  PGSegment vertical;
  vertical.set_type(PGSegmentType::kStripe);
  vertical.set_start_coord(1000, 2000);
  vertical.set_end_coord(1000, 5000);
  vertical.set_width(200);
  bool passed = check(vertical.get_ll_x() == 900 && vertical.get_ur_x() == 1100 && vertical.get_ll_y() == 2000 && vertical.get_ur_y() == 5000,
                      "Vertical PGSegment rectangle is incorrect");

  PGSegment horizontal;
  horizontal.set_type(PGSegmentType::kStripe);
  horizontal.set_start_coord(2000, 1000);
  horizontal.set_end_coord(5000, 1000);
  horizontal.set_width(200);
  passed = check(horizontal.get_ll_x() == 2000 && horizontal.get_ur_x() == 5000 && horizontal.get_ll_y() == 900 && horizontal.get_ur_y() == 1100,
                 "Horizontal PGSegment rectangle is incorrect")
           && passed;
  return passed;
}

bool testBoundaryRailConnections(const std::string& directory)
{
  initFixture(directory);
  addLine("VDD_A", "M99", PGSegmentType::kFollowPin, 1001, 2003, 21001, 2003, 160);
  addLine("VSS_B", "M99", PGSegmentType::kFollowPin, 1001, 22003, 21001, 22003, 160);
  addLine("VDD_A", "M10", PGSegmentType::kStripe, 5001, 2003, 5001, 22003, 1000);
  addLine("VSS_B", "M10", PGSegmentType::kStripe, 15001, 22003, 15001, 2003, 1000);
  addConnect("M99", "M10");
  FPPG.generate();

  bool passed = check(hasVia("VDD_A", "M99", "M10", 5001, 2003), "Bottom rail via must remain centered on the rail");
  passed = check(hasVia("VSS_B", "M99", "M10", 15001, 22003), "Top rail via must remain centered on the rail") && passed;
  for (PGSegment& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_type() == PGSegmentType::kVia) {
      passed = check(segment.get_via_width() == 1000 && segment.get_via_height() == 160, "Boundary rail via must use the full rail width") && passed;
    } else if (segment.get_type() == PGSegmentType::kStripe) {
      passed = check(segment.get_width() == 1000, "Stripe width must not change") && passed;
      if (segment.get_net_name() == "VDD_A") {
        passed = check(segment.get_start_y() == 1923 && segment.get_end_y() == 22003, "Bottom stripe must cover the lower rail edge") && passed;
      } else {
        passed = check(segment.get_start_y() == 22083 && segment.get_end_y() == 2003, "Reversed stripe must cover the upper rail edge") && passed;
      }
    }
  }

  initFixture(directory);
  addLine("VDD_A", "M10", PGSegmentType::kFollowPin, 1001, 2003, 1001, 22003, 160);
  addLine("VSS_B", "M10", PGSegmentType::kFollowPin, 21001, 2003, 21001, 22003, 160);
  addLine("VDD_A", "M2", PGSegmentType::kStripe, 1001, 5003, 21001, 5003, 1000);
  addLine("VSS_B", "M2", PGSegmentType::kStripe, 21001, 15003, 1001, 15003, 1000);
  addConnect("M10", "M2");
  FPPG.generate();
  passed = check(hasVia("VDD_A", "M10", "M2", 1001, 5003), "Left rail via must remain centered on the rail") && passed;
  passed = check(hasVia("VSS_B", "M10", "M2", 21001, 15003), "Right rail via must remain centered on the rail") && passed;
  for (PGSegment& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_type() == PGSegmentType::kVia) {
      passed = check(segment.get_via_width() == 160 && segment.get_via_height() == 1000, "Horizontal stripe must cover the full vertical rail") && passed;
    }
  }
  return passed;
}

bool testUnconnectedRail(const std::string& directory)
{
  initFixture(directory);
  addLine("VSS_B", "M99", PGSegmentType::kFollowPin, 1001, 2003, 21001, 2003, 160);
  addLine("VDD_A", "M2", PGSegmentType::kFollowPin, 1001, 22003, 21001, 22003, 160);
  addLine("VDD_A", "M10", PGSegmentType::kStripe, 5001, 2003, 5001, 22003, 1000);
  addConnect("M99", "M10");
  bool rejected = false;
  try {
    FPPG.generate();
  } catch (const std::runtime_error& error) {
    rejected = std::string(error.what()).find("without a physical connection") != std::string::npos;
  }
  bool passed = check(rejected, "An unconnected rail must stop the PDN flow");
  for (PGSegment& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_type() == PGSegmentType::kStripe) {
      passed = check(segment.get_start_y() == 2003 && segment.get_end_y() == 22003, "Unconnected rail must not extend a stripe") && passed;
    }
    passed = check(segment.get_type() != PGSegmentType::kVia, "Wrong-net or unconfigured-layer rail must not generate a via") && passed;
  }
  return passed;
}

bool testDisconnectedMesh(const std::string& directory)
{
  bool passed = true;
  for (bool lower_connection : {false, true}) {
    initFixture(directory);
    addLine("VDD_A", "M99", PGSegmentType::kFollowPin, 1001, 5003, 21001, 5003, 160);
    addLine("VDD_A", "M10", PGSegmentType::kStripe, 5001, 2003, 5001, 22003, 1000);
    if (lower_connection) {
      addConnect("M99", "M10");
      addLine("VDD_A", "M2", PGSegmentType::kStripe, 30001, 5003, 40001, 5003, 1000);
      addConnect("M10", "M2");
    }
    bool rejected = false;
    try {
      FPPG.generate();
    } catch (const std::runtime_error& error) {
      rejected = std::string(error.what()).find("without a physical connection") != std::string::npos;
    }
    passed = check(rejected, lower_connection ? "A rail/stripe island must connect to the supply mesh"
                                              : "Projected cross-layer overlap without a via must not count as connected")
             && passed;
  }
  return passed;
}

bool testPhyRailCoverage(const std::string& directory)
{
  bool passed = true;
  for (int32_t scenario = 0; scenario < 3; scenario++) {
    initFixture(directory);
    Database& database = FPDM.getDatabase();
    Row row;
    row.set_rect(1001, 2003, 21001, 3003);
    row.set_y(2003);
    row.set_orient(PlacementOrientation::kN);
    database.get_row_list().push_back(row);
    CellMaster master;
    master.set_name("PHY");
    master.set_width(200);
    master.set_height(1000);
    for (std::string pin_name : {"PWR", "GND"}) {
      bool power = pin_name == "PWR";
      master.get_pg_pin_types()[pin_name] = power ? PGNetType::kPower : PGNetType::kGround;
      InstancePinShape pin;
      pin.set_pin_name(pin_name);
      pin.set_layer_name("M99");
      int32_t y = power ? 1000 : 0;
      pin.set_rect(0, y - 80, 200, y + 80);
      master.get_pg_pin_shapes().push_back(pin);
    }
    database.get_cell_master_map()[master.get_name()] = master;
    Instance instance;
    instance.set_name("PHY_1");
    instance.set_master_name("PHY");
    instance.set_placed(true);
    instance.set_new_instance(true);
    instance.set_coord(scenario == 2 ? 0 : 2001, 2003);
    instance.set_orient(PlacementOrientation::kN);
    instance.set_bounding_rect(instance.get_x(), 2003, instance.get_x() + 200, 3003);
    instance.set_width(200);
    instance.set_height(1000);
    database.get_instance_list().push_back(instance);
    database.get_instance_name_to_idx_map()[instance.get_name()] = 0;
    addLine("VSS_B", "M99", PGSegmentType::kFollowPin, 1001, 2003, 21001, 2003, 160);
    if (scenario != 1) {
      addLine("VDD_A", "M99", PGSegmentType::kFollowPin, 1001, 3003, 21001, 3003, 160);
    }
    addLine("VDD_A", "M10", PGSegmentType::kStripe, 5001, 2003, 5001, 22003, 1000);
    addLine("VSS_B", "M10", PGSegmentType::kStripe, 15001, 2003, 15001, 22003, 1000);
    addConnect("M99", "M10");
    bool rejected = false;
    try {
      FPPG.generate();
    } catch (const std::runtime_error& error) {
      rejected = std::string(error.what()).find("without complete PDN rail coverage") != std::string::npos;
    }
    passed = check(rejected == (scenario != 0), "Physical cells must occupy a usable row with both power rails") && passed;
  }
  return passed;
}

bool testMissingConnections(const std::string& directory)
{
  initFixture(directory);
  addLine("VDD_A", "M2", PGSegmentType::kStripe, 0, 2000, 8000, 2000);
  addLine("VDD_A", "M10", PGSegmentType::kStripe, 4000, 0, 4000, 8000);
  addLine("VDD_A", "M99", PGSegmentType::kStripe, 0, 6000, 8000, 6000);
  addConnect("M99", "M10");
  FPPG.generate();
  if (!checkPowerFile(directory, {})) {
    return false;
  }
  initFixture(directory);
  addLine("VDD_A", "M2", PGSegmentType::kStripe, 0, 2000, 8000, 2000);
  addLine("VDD_A", "M10", PGSegmentType::kFollowPin, 4000, 0, 4000, 8000);
  addConnect("M10", "M2");
  FPPG.generate();
  if (!checkPowerFile(directory, {})) {
    return false;
  }
  initFixture(directory);
  FPPG.generate();
  return checkPowerFile(directory, {});
}

bool testStripePlacementHalo(const std::string& directory)
{
  PGStripe met4_stripe;
  met4_stripe.set_layer_name("MET4");
  met4_stripe.set_width_micron(0.5);
  met4_stripe.set_pitch_micron(500.0);
  met4_stripe.set_offset_micron(74.75);

  initPlacementHaloFixture(directory);
  addPlacementHaloMacro(100000, 100000, 200000, 200000, 5000, 1000);
  addPlacementHaloMacro(100000, 210000, 200000, 310000, 5000, 1000);
  FPDM.getConfig().pg_stripe_list.push_back(met4_stripe);
  FPPG.generate();

  bool passed = true;
  passed = check(!hasVerticalSegmentSpanning("MET4", 150000, 100000, 310000), "MET4 stripe must not survive inside the placement halo corridor") && passed;
  passed = check(hasVerticalSegmentSpanning("MET4", 150000, 0, 100000), "MET4 stripe below macro A must remain") && passed;
  passed = check(hasVerticalSegmentSpanning("MET4", 150000, 310000, 400000), "MET4 stripe above macro B must remain") && passed;

  initPlacementHaloFixture(directory);
  addPlacementHaloMacro(100000, 100000, 200000, 200000, 5000, 1000);
  addPlacementHaloMacro(100000, 230000, 200000, 330000, 5000, 1000);
  FPDM.getConfig().pg_stripe_list.push_back(met4_stripe);
  FPPG.generate();
  passed = check(hasVerticalSegmentSpanning("MET4", 150000, 205000, 225000), "MET4 stripe must remain in the gap outside both placement halos") && passed;

  initPlacementHaloFixture(directory);
  addPlacementHaloMacro(100000, 100000, 200000, 200000, 5000, 1000);
  PGStripe met5_stripe;
  met5_stripe.set_layer_name("MET5");
  met5_stripe.set_width_micron(0.5);
  met5_stripe.set_pitch_micron(500.0);
  met5_stripe.set_offset_micron(74.75);
  FPDM.getConfig().pg_stripe_list.push_back(met5_stripe);
  FPPG.generate();
  passed = check(hasHorizontalSegmentSpanning("MET5", 150000, 0, 400000), "MET5 stripe must pass over the macro") && passed;
  return passed;
}

bool testMacroGapStripePruning(const std::string& directory)
{
  auto init_macro_gap_mesh = [&](double upper_offset) {
    initPlacementHaloFixture(directory);
    addPlacementHaloMacro(100000, 100000, 200000, 200000, 5000, 1000);
    addPlacementHaloMacro(100000, 230000, 200000, 330000, 5000, 1000);

    PGStripe lower_stripe;
    lower_stripe.set_layer_name("MET4");
    lower_stripe.set_width_micron(0.5);
    lower_stripe.set_pitch_micron(500.0);
    lower_stripe.set_offset_micron(74.75);
    FPDM.getConfig().pg_stripe_list.push_back(lower_stripe);

    PGStripe upper_stripe;
    upper_stripe.set_layer_name("MET5");
    upper_stripe.set_width_micron(0.5);
    upper_stripe.set_pitch_micron(500.0);
    upper_stripe.set_offset_micron(upper_offset);
    FPDM.getConfig().pg_stripe_list.push_back(upper_stripe);
    addConnect("MET4", "MET5");
  };

  init_macro_gap_mesh(107.25);
  FPPG.generate();
  bool passed = true;
  passed = check(!hasVerticalSegmentSpanning("VDD", "MET4", 150000, 205000, 225000), "A macro-gap stripe connected to only one upper stripe must be removed")
           && passed;
  passed = check(!hasVia("VDD", "MET4", "MET5", 150000, 215000), "The exclusive via of a removed macro-gap stripe must be removed") && passed;
  passed = check(hasHorizontalSegmentSpanning("MET5", 215000, 0, 400000), "Removing a macro-gap stripe must not trim the upper stripe") && passed;
  bool upper_endpoints_intact = false;
  for (const PGSegment& seg : FPDM.getDatabase().get_pg_segment_list()) {
    if (seg.get_type() == PGSegmentType::kStripe && seg.get_layer_name() == "MET5" && seg.get_start_y() == 215000 && seg.get_ll_x() == 0
        && seg.get_ur_x() == 400000) {
      upper_endpoints_intact = true;
    }
  }
  passed = check(upper_endpoints_intact, "Removing a macro-gap stripe must preserve exact upper stripe endpoints") && passed;
  passed = checkPowerFile(directory, {}, "MET4", "MET5") && passed;

  init_macro_gap_mesh(107.25);
  addLine("VDD", "MET1", PGSegmentType::kFollowPin, 120000, 215000, 180000, 215000, 1000);
  addConnect("MET1", "MET4");
  FPPG.generate();
  passed = check(hasVerticalSegmentSpanning("VDD", "MET4", 150000, 205000, 225000), "A macro-gap stripe tapped by a lower rail must remain") && passed;
  passed = check(hasVia("VDD", "MET1", "MET4", 150000, 215000), "A macro-gap rail tap via must remain") && passed;
  passed = check(hasVia("VDD", "MET4", "MET5", 150000, 215000), "The upper mesh via for a rail-fed stripe must remain") && passed;
  passed = checkPowerFile(directory, {{"VDD", {PlanarCoord(150000, 215000)}}}, "MET4", "MET5") && passed;

  init_macro_gap_mesh(107.25);
  Instance fallback_macro;
  fallback_macro.set_name("PG_PIN_NO_MASTER");
  fallback_macro.set_master_name("MISSING_MASTER");
  fallback_macro.set_macro(true);
  fallback_macro.set_placed(true);
  fallback_macro.set_bounding_rect(0, 0, 1000, 1000);
  fallback_macro.get_placement_halo_rect().set_rect(0, 0, 1000, 1000);
  fallback_macro.get_routing_halo_rect().set_rect(0, 0, 1000, 1000);
  InstancePinShape fallback_pin;
  fallback_pin.set_pin_name("VDD");
  fallback_pin.set_layer_name("MET4");
  fallback_pin.set_rect(149500, 214500, 150500, 215500);
  fallback_macro.get_pin_shape_list().push_back(fallback_pin);
  Database& database = FPDM.getDatabase();
  database.get_instance_name_to_idx_map()[fallback_macro.get_name()] = static_cast<int32_t>(database.get_instance_list().size());
  database.get_instance_list().push_back(fallback_macro);
  FPPG.generate();
  passed = check(hasVerticalSegmentSpanning("VDD", "MET4", 150000, 205000, 225000), "A stripe touching a bound fallback macro pin must remain") && passed;
  passed = check(hasVia("VDD", "MET4", "MET5", 150000, 215000), "The upper mesh via for a fallback macro pin must remain") && passed;

  init_macro_gap_mesh(107.25);
  Net io_net;
  io_net.set_name("VDD");
  NetPin io_net_pin;
  io_net_pin.set_pin_name("PWR_PORT");
  io_net_pin.set_io(true);
  io_net.get_net_pin_list().push_back(io_net_pin);
  FPDM.getDatabase().get_net_list().push_back(io_net);
  IOPin io_pin;
  io_pin.set_name("PWR_PORT");
  io_pin.set_placed(true);
  IOPort io_port;
  io_port.set_layer_name("MET4");
  io_port.set_rect(149500, 214500, 150500, 215500);
  io_pin.get_port_list().push_back(io_port);
  FPDM.getDatabase().get_io_pin_name_to_idx_map()["PWR_PORT"] = 0;
  FPDM.getDatabase().get_io_pin_list().push_back(io_pin);
  FPPG.generate();
  passed = check(hasVerticalSegmentSpanning("VDD", "MET4", 150000, 205000, 225000), "A macro-gap stripe touching an IO PG pin must remain") && passed;
  passed = check(hasVia("VDD", "MET4", "MET5", 150000, 215000), "The upper mesh via for an IO-connected stripe must remain") && passed;
  passed = checkPowerFile(directory, {{"VDD", {PlanarCoord(150000, 215000)}}}, "MET4", "MET5") && passed;

  init_macro_gap_mesh(107.25);
  addLine("VDD", "MET5", PGSegmentType::kStripe, 0, 220000, 400000, 220000, 1000);
  FPDM.getDatabase().get_pg_segment_list().back().set_generated(true);
  FPPG.generate();
  passed = check(hasVerticalSegmentSpanning("VDD", "MET4", 150000, 205000, 225000), "A stripe bridging two upper mesh lines must remain") && passed;
  passed = check(hasVia("VDD", "MET4", "MET5", 150000, 215000) && hasVia("VDD", "MET4", "MET5", 150000, 220000),
                 "Both upper mesh connections of a bridge stripe must remain")
           && passed;
  passed = checkPowerFile(directory, {{"VDD", {PlanarCoord(150000, 215000), PlanarCoord(150000, 220000)}}}, "MET4", "MET5") && passed;

  init_macro_gap_mesh(102.0);
  FPPG.generate();
  passed = check(!hasVerticalSegmentSpanning("VDD", "MET4", 150000, 205000, 225000), "A mere edge-touch to an upper stripe must not keep a macro-gap stripe")
           && passed;
  passed = check(!hasVia("VDD", "MET4", "MET5", 150000, 204500), "An edge-touch must not create a via") && passed;
  passed = checkPowerFile(directory, {}, "MET4", "MET5") && passed;
  return passed;
}

bool testRailExtensionHalo(const std::string& directory)
{
  initPlacementHaloFixture(directory);
  addPlacementHaloMacro(100000, 100000, 200000, 200000, 0, 0);
  addLine("VDD", "MET1", PGSegmentType::kFollowPin, 100000, 100000, 200000, 100000, 160);
  addLine("VDD", "MET4", PGSegmentType::kStripe, 150000, 0, 150000, 100000, 1000);
  addConnect("MET1", "MET4");
  FPPG.generate();
  return check(!hasVerticalSegmentSpanning("MET4", 150000, 100000, 200000), "Rail extension must not enter a macro placement halo");
}

bool testDanglingFollowPinTrim(const std::string& directory)
{
  bool passed = true;
  for (const bool has_row : {false, true}) {
    initPlacementHaloFixture(directory);
    auto& db = FPDM.getDatabase();
    if (has_row) {
      auto& row = db.get_row_list().emplace_back();
      row.set_rect(200, 1000, 1600, 2000);
      row.set_y(1000);
    }
    addLine("VDD", "MET1", PGSegmentType::kFollowPin, 0, 1000, 2000, 1000, 160);
    addLine("VDD", "MET1", PGSegmentType::kStripe, 500, 900, 500, 1100, 100);
    FPPG.generate();

    const auto& segments = db.get_pg_segment_list();
    auto rail = std::ranges::find_if(segments,
                                     [](const auto& segment) { return segment.get_type() == PGSegmentType::kFollowPin && segment.get_net_name() == "VDD"; });
    const auto expected = has_row ? std::pair{200, 1600} : std::pair{450, 550};
    passed = check(rail != segments.end() && std::pair{rail->get_start_x(), rail->get_end_x()} == expected,
                   "Follow-pin trim must preserve the row interval and remove tails beyond the row or last contact")
             && passed;
  }
  return passed;
}

bool testCrossNetShort(const std::string& directory)
{
  initPlacementHaloFixture(directory);
  addLine("VDD", "MET4", PGSegmentType::kIoWire, 5000, 4000, 5000, 6000);
  addLine("VSS", "MET4", PGSegmentType::kIoWire, 4000, 5000, 6000, 5000);
  try {
    FPPG.generate();
  } catch (const std::runtime_error& error) {
    const std::string message = error.what();
    return check(message.find("Cross-net PDN short on MET4") != std::string::npos && message.find("VDD") != std::string::npos
                     && message.find("VSS") != std::string::npos,
                 "A same-layer cross-net short must report both nets and the affected layer");
  }
  return check(false, "A same-layer cross-net short must fail PDN generation");
}

bool testRailMergeAndHorizontalMacroStripeAlign(const std::string& directory)
{
  initPlacementHaloFixture(directory);
  Database& database = FPDM.getDatabase();

  auto add_row = [&](int32_t llx, int32_t urx) {
    Row row;
    row.set_rect(llx, 10000, urx, 13600);
    row.set_y(10000);
    row.set_orient(PlacementOrientation::kN);
    database.get_row_list().push_back(row);
  };
  // Gap [10000, 10200] is 200 DBU < rail_width (600 DBU) and must NOT merge;
  // abutting [20000, 25000] + [25000, 30000] MUST merge into [20000, 30000].
  add_row(2000, 10000);
  add_row(10200, 18000);
  add_row(20000, 25000);
  add_row(25000, 30000);

  PGRail rail;
  rail.set_layer_name("MET1");
  rail.set_width_micron(0.3);  // 600 DBU (micron_dbu = 2000)
  FPDM.getConfig().pg_rail_list.push_back(rail);
  addConnect("MET1", "MET4");
  for (int32_t x : {2500, 7500, 10700, 15500, 20500, 27500}) {
    addLine("VDD", "MET4", PGSegmentType::kStripe, x, 0, x, 40000, 1000);
  }
  for (int32_t x : {4500, 9500, 12700, 17500, 22500, 29500}) {
    addLine("VSS", "MET4", PGSegmentType::kStripe, x, 0, x, 40000, 1000);
  }
  FPPG.generate();

  std::vector<std::pair<int32_t, int32_t>> vdd_rails;
  for (const PGSegment& seg : database.get_pg_segment_list()) {
    if (seg.get_type() == PGSegmentType::kFollowPin && seg.get_net_name() == "VDD" && seg.get_start_y() == 13600) {
      vdd_rails.emplace_back(seg.get_ll_x(), seg.get_ur_x());
    }
  }
  std::sort(vdd_rails.begin(), vdd_rails.end());
  bool passed = check(vdd_rails == std::vector<std::pair<int32_t, int32_t>>{{2000, 10000}, {10200, 18000}, {20000, 30000}},
                      "Followpin merging must keep gaps narrower than rail width open while merging touching rows");

  // Verify non-generated horizontal stripes cut at macro blockage edges align to orthogonal cross-stripes.
  initPlacementHaloFixture(directory);
  addLayer("MET3", 3, Direction::kHorizontal);
  addPlacementHaloMacro(100000, 100000, 200000, 300000, 5000, 1000);
  addConnect("MET3", "MET4");
  addLine("VDD", "MET4", PGSegmentType::kStripe, 50000, 0, 50000, 400000, 1000);
  addLine("VDD", "MET4", PGSegmentType::kStripe, 250000, 0, 250000, 400000, 1000);
  addLine("VDD", "MET3", PGSegmentType::kStripe, 0, 200000, 95000, 200000, 1000);
  addLine("VDD", "MET3", PGSegmentType::kStripe, 205000, 200000, 400000, 200000, 1000);
  FPPG.generate();

  std::vector<std::pair<int32_t, int32_t>> met3_spans;
  for (const PGSegment& seg : FPDM.getDatabase().get_pg_segment_list()) {
    if (seg.get_type() == PGSegmentType::kStripe && seg.get_layer_name() == "MET3" && seg.get_start_y() == 200000) {
      met3_spans.emplace_back(seg.get_ll_x(), seg.get_ur_x());
    }
  }
  std::sort(met3_spans.begin(), met3_spans.end());
  passed = check(met3_spans == std::vector<std::pair<int32_t, int32_t>>{{0, 50500}, {249500, 400000}},
                 "Horizontal stripes abutting macro blockage edges must align to the nearest connected cross-stripes")
           && passed;
  return passed;
}

bool testStripeEndKeepsCollinearIoWire(const std::string& directory)
{
  idb::IdbLefService* previous_lef = dmInst->get_idb_lef_service();
  idb::IdbDefService* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();

  addIDBViaRule(lef, "M99", "VIA_TRIM_TEST", "M10");
  initFixture(directory);
  addConnect("M99", "M10");

  // One crossing keeps the stripe alive; the collinear IO extension touches
  // its top endpoint exactly and must not be trimmed away.
  addLine("VDD_A", "M99", PGSegmentType::kStripe, 5000, 10000, 15000, 10000, 1000);
  addLine("VDD_A", "M10", PGSegmentType::kStripe, 10000, 2003, 10000, 22003, 1000);
  FPDM.getDatabase().get_pg_segment_list().back().set_generated(true);
  addLine("VDD_A", "M10", PGSegmentType::kIoWire, 10000, 22003, 10000, 23000, 1000);

  FPPG.generate();

  bool stripe_found = false;
  bool io_wire_found = false;
  bool end_preserved = false;
  for (PGSegment& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_net_name() != "VDD_A" || segment.get_layer_name() != "M10") {
      continue;
    }
    if (segment.get_type() == PGSegmentType::kStripe && segment.get_start_x() == 10000 && segment.get_end_x() == 10000) {
      stripe_found = true;
      end_preserved = segment.get_end_y() == 22003;
    } else if (segment.get_type() == PGSegmentType::kIoWire) {
      io_wire_found = true;
    }
  }

  bool passed = check(stripe_found, "Generated stripe must survive the final trim pass");
  passed = check(io_wire_found, "Collinear IO extension must survive the final trim pass") && passed;
  passed = check(end_preserved, "Final trim must not detach a collinear IO extension from the stripe endpoint") && passed;

  FPInterface::destroyInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

bool testRedundantStripePruning(const std::string& directory)
{
  auto init_stack_fixture = [&]() {
    FPDM.getConfig() = Config();
    FPDM.getDatabase() = Database();
    FPDM.getConfig().pg_temp_directory_path = directory + "/";
    FPDM.getDatabase().set_micron_dbu(1000);
    FPDM.getDatabase().get_core().set_rect(0, 0, 300000, 300000);

    PGGlobalConnect power;
    power.set_net_name("VDD");
    power.set_pin_name("VDD");
    power.set_net_type(PGNetType::kPower);
    FPDM.getConfig().pg_connect_list.push_back(power);
    PGGlobalConnect ground;
    ground.set_net_name("VSS");
    ground.set_pin_name("VSS");
    ground.set_net_type(PGNetType::kGround);
    FPDM.getConfig().pg_connect_list.push_back(ground);

    addLayer("MET1", 1, Direction::kHorizontal);
    addLayer("MET4", 4, Direction::kVertical);
    addLayer("MET5", 5, Direction::kHorizontal);
    addLayer("MET6", 6, Direction::kVertical);
    addLayer("RDL", 7, Direction::kHorizontal);
  };
  auto add_stripe_cfg = [](const std::string& layer, double width, double pitch, double offset) {
    PGStripe stripe;
    stripe.set_layer_name(layer);
    stripe.set_width_micron(width);
    stripe.set_pitch_micron(pitch);
    stripe.set_offset_micron(offset);
    FPDM.getConfig().pg_stripe_list.push_back(stripe);
  };
  auto add_generated_stripe = [](const std::string& net, const std::string& layer, int32_t x1, int32_t y1, int32_t x2, int32_t y2, int32_t width,
                                 bool macro_cut = false) {
    addLine(net, layer, PGSegmentType::kStripe, x1, y1, x2, y2, width);
    PGSegment& seg = FPDM.getDatabase().get_pg_segment_list().back();
    seg.set_generated(true);
    if (macro_cut) {
      seg.mark_macro_cut_stripe();
    }
  };

  bool passed = true;

  // 1. End-to-end macro clipping on topmost layer (RDL):
  //    - VSS east fragment has 1 top via -> removed by Tier A.
  //    - VDD east fragment (20um < 35um width) has 2 redundant top vias -> removed by Tier B.
  //    - Full-width RDL stripes above the macro survive and power.ploc drops the 3 island vias.
  init_stack_fixture();
  {
    Instance macro;
    macro.set_name("M_BLOCK");
    macro.set_macro(true);
    macro.set_placed(true);
    macro.set_bounding_rect(100000, 20000, 270000, 120000);
    macro.get_placement_halo_rect().set_rect(97000, 17000, 273000, 123000);
    macro.get_routing_halo_rect().set_rect(97000, 17000, 273000, 123000);
    InstancePinShape obs;
    obs.set_pin_name("DUMMY");
    obs.set_layer_name("RDL");
    obs.set_rect(100000, 20000, 270000, 120000);
    macro.get_pin_shape_list().push_back(obs);
    FPDM.getDatabase().get_instance_list().push_back(macro);
  }
  add_stripe_cfg("MET6", 4.0, 16.0, 20.0);
  add_stripe_cfg("RDL", 35.0, 90.0, 30.0);
  addConnect("MET6", "RDL");
  FPPG.generate();
  passed = check(!hasHorizontalSegmentSpanning("RDL", 47500, 273000, 300000), "Aspect-inverted 2-via RDL island east of macro must be removed") && passed;
  passed = check(!hasHorizontalSegmentSpanning("RDL", 137500, 273000, 300000),
                 "Transversely clipped aspect-inverted 2-via RDL island east of macro must be removed")
           && passed;
  passed = check(!hasHorizontalSegmentSpanning("RDL", 92500, 273000, 300000), "Single-via RDL dead-end cap east of macro must be removed") && passed;
  passed = check(!hasVia("VDD", "MET6", "RDL", 278000, 47500) && !hasVia("VDD", "MET6", "RDL", 294000, 47500)
                     && !hasVia("VDD", "MET6", "RDL", 278000, 137500) && !hasVia("VDD", "MET6", "RDL", 294000, 137500),
                 "Exclusive top vias of removed Tier B RDL islands must be removed")
           && passed;
  passed = check(!hasVia("VSS", "MET6", "RDL", 286000, 92500), "Exclusive top via of removed Tier A RDL cap must be removed") && passed;
  passed = check(hasHorizontalSegmentSpanning("RDL", 227500, 0, 300000) && hasHorizontalSegmentSpanning("RDL", 182500, 0, 300000),
                 "Uncut full-width RDL stripes must remain intact")
           && passed;
  passed = check(hasVia("VDD", "MET6", "RDL", 278000, 227500) && hasVia("VDD", "MET6", "RDL", 294000, 227500) && hasVia("VSS", "MET6", "RDL", 286000, 182500),
                 "Surviving RDL-to-MET6 connections above the macro must remain intact")
           && passed;
  {
    std::ifstream ploc(directory + "/power.ploc");
    const std::string ploc_text{std::istreambuf_iterator<char>(ploc), std::istreambuf_iterator<char>()};
    passed = check(ploc_text.find(" 278 47.5 RDL VDD") == std::string::npos && ploc_text.find(" 294 47.5 RDL VDD") == std::string::npos
                       && ploc_text.find(" 278 137.5 RDL VDD") == std::string::npos && ploc_text.find(" 294 137.5 RDL VDD") == std::string::npos
                       && ploc_text.find(" 286 92.5 RDL VSS") == std::string::npos,
                   "Removed RDL islands must not emit power.ploc sources")
             && passed;
    passed = check(ploc_text.find(" 278 227.5 RDL VDD") != std::string::npos && ploc_text.find(" 294 227.5 RDL VDD") != std::string::npos
                       && ploc_text.find(" 286 182.5 RDL VSS") != std::string::npos,
                   "Surviving RDL-to-MET6 vias must remain in power.ploc")
             && passed;
  }

  // 2. Bottom-layer Tier A 1-via dot whose opposite-side via enclosure overlaps
  //    an adjacent VIA5 via independently supported by the surviving MET5 trunk.
  init_stack_fixture();
  addConnect("MET4", "MET5");
  addConnect("MET5", "MET6");
  add_generated_stripe("VSS", "MET5", 0, 50000, 300000, 50000, 1000, false);
  add_generated_stripe("VSS", "MET6", 101000, 0, 101000, 300000, 4000, false);
  add_generated_stripe("VSS", "MET4", 100000, 49500, 100000, 50500, 1000, true);
  FPPG.generate();
  passed = check(!hasVerticalSegmentSpanning("VSS", "MET4", 100000, 49500, 50500),
                 "Single-via MET4 dot with overlapping opposite-side VIA5 enclosure must be removed")
           && passed;
  passed = check(!hasVia("VSS", "MET4", "MET5", 100000, 50000), "Exclusive VIA4 of removed MET4 dot must be removed") && passed;
  passed = check(hasVia("VSS", "MET5", "MET6", 101000, 50000), "Independently supported overlapping VIA5 via must remain") && passed;

  // 3. Opposite-side via overlapping an unsupported off-stripe via must preserve the candidate.
  init_stack_fixture();
  addConnect("MET4", "MET5");
  add_generated_stripe("VSS", "MET5", 0, 50000, 300000, 50000, 1000, false);
  add_generated_stripe("VSS", "MET4", 100000, 49500, 100000, 50500, 1000, true);
  addVia("VSS", "MET4", "MET5", 100000, 50000, 1000, 1400);
  addVia("VSS", "MET5", "MET6", 100000, 51000, 800, 800);
  FPPG.generate();
  passed = check(hasVerticalSegmentSpanning("VSS", "MET4", 100000, 49500, 50500),
                 "A stripe whose via supports an off-stripe overlapping via must remain")
           && passed;

  // 4. Tier B negative: aspect-inverted top-layer bridge with NO alternate path must remain.
  init_stack_fixture();
  addConnect("MET6", "RDL");
  add_generated_stripe("VDD", "MET6", 278000, 0, 278000, 300000, 4000, false);
  add_generated_stripe("VDD", "MET6", 294000, 0, 294000, 300000, 4000, false);
  add_generated_stripe("VDD", "RDL", 276000, 47500, 296000, 47500, 35000, true);
  FPPG.generate();
  passed = check(hasHorizontalSegmentSpanning("RDL", 47500, 276000, 296000),
                 "An aspect-inverted top-layer bridge with no alternate path must remain")
           && passed;

  // 5. Two parallel redundant Tier B bridges: sequential G - D check must preserve one bridge.
  init_stack_fixture();
  addConnect("MET6", "RDL");
  add_generated_stripe("VDD", "MET6", 278000, 0, 278000, 300000, 4000, false);
  add_generated_stripe("VDD", "MET6", 294000, 0, 294000, 300000, 4000, false);
  add_generated_stripe("VDD", "RDL", 276000, 47500, 296000, 47500, 35000, true);
  add_generated_stripe("VDD", "RDL", 276000, 137500, 296000, 137500, 35000, true);
  FPPG.generate();
  int32_t surviving_parallel_bridges = 0;
  for (const PGSegment& seg : FPDM.getDatabase().get_pg_segment_list()) {
    if (seg.get_type() == PGSegmentType::kStripe && seg.get_layer_name() == "RDL" && seg.get_net_name() == "VDD") {
      ++surviving_parallel_bridges;
    }
  }
  passed = check(surviving_parallel_bridges == 1, "Sequential deletion of two parallel redundant bridges must preserve exactly one bridge") && passed;

  // 6. Interlayer coupler (connects both lower MET4 and upper MET6) must remain.
  init_stack_fixture();
  addConnect("MET4", "MET5");
  addConnect("MET5", "MET6");
  add_generated_stripe("VSS", "MET4", 278000, 0, 278000, 300000, 1000, false);
  add_generated_stripe("VSS", "MET6", 286000, 0, 286000, 300000, 4000, false);
  add_generated_stripe("VSS", "MET5", 0, 200000, 300000, 200000, 1000, false);
  add_generated_stripe("VSS", "MET5", 276000, 50000, 288000, 50000, 1000, true);
  FPPG.generate();
  passed = check(hasHorizontalSegmentSpanning("MET5", 50000, 276000, 288000), "A short macro-cut interlayer coupler must remain") && passed;

  // 7. Single-via macro-cut top-layer fragment touching an IO PG port must remain.
  init_stack_fixture();
  addConnect("MET6", "RDL");
  add_generated_stripe("VSS", "MET6", 286000, 0, 286000, 300000, 4000, false);
  add_generated_stripe("VSS", "RDL", 0, 182500, 300000, 182500, 35000, false);
  add_generated_stripe("VSS", "RDL", 284000, 92500, 288000, 92500, 35000, true);
  {
    Net io_net;
    io_net.set_name("VSS");
    NetPin io_net_pin;
    io_net_pin.set_pin_name("VSS_BUMP");
    io_net_pin.set_io(true);
    io_net.get_net_pin_list().push_back(io_net_pin);
    FPDM.getDatabase().get_net_list().push_back(io_net);
    IOPin io_pin;
    io_pin.set_name("VSS_BUMP");
    io_pin.set_placed(true);
    IOPort io_port;
    io_port.set_layer_name("RDL");
    io_port.set_rect(285000, 91500, 287000, 93500);
    io_pin.get_port_list().push_back(io_port);
    FPDM.getDatabase().get_io_pin_name_to_idx_map()["VSS_BUMP"] = 0;
    FPDM.getDatabase().get_io_pin_list().push_back(io_pin);
  }
  FPPG.generate();
  passed = check(hasHorizontalSegmentSpanning("RDL", 92500, 284000, 288000),
                 "A single-via macro-cut top-layer fragment carrying an IO PG port must remain")
           && passed;

  // 8. Last required supply reference on a net with a follow-pin rail must remain.
  init_stack_fixture();
  addConnect("MET1", "MET6");
  addConnect("MET6", "RDL");
  addLine("VDD", "MET1", PGSegmentType::kFollowPin, 0, 10000, 300000, 10000, 400);
  add_generated_stripe("VDD", "MET6", 278000, 0, 278000, 300000, 4000, false);
  add_generated_stripe("VDD", "RDL", 276000, 47500, 280000, 47500, 35000, true);
  FPPG.generate();
  passed = check(hasHorizontalSegmentSpanning("RDL", 47500, 276000, 280000) && hasVia("VDD", "MET6", "RDL", 278000, 47500),
                 "The last top-layer supply reference feeding a rail must remain")
           && passed;

  return passed;
}

bool testPDNSourceModes(const std::string& directory)
{
  bool passed = true;
  const std::string sub = directory + "/source_modes";
  FPUTIL.createDir(sub);

  // 1. Verify FPInterface::transformMasterPoint across all 8 orientations against IdbOrientTransform conventions.
  // Master 30x120 um (30000x120000 DBU), local anchor (10000, 70000), origin (1000, 2000).
  const std::vector<std::tuple<PlacementOrientation, int32_t, int32_t>> expected_orient = {
      {PlacementOrientation::kN, 11000, 72000},   {PlacementOrientation::kS, 21000, 52000},
      {PlacementOrientation::kW, 51000, 12000},   {PlacementOrientation::kE, 71000, 22000},
      {PlacementOrientation::kFN, 21000, 72000},  {PlacementOrientation::kFS, 11000, 52000},
      {PlacementOrientation::kFW, 71000, 12000},  {PlacementOrientation::kFE, 51000, 22000},
  };
  {
    CellMaster orient_master;
    orient_master.set_name("ORIENT_PAD");
    orient_master.set_width(30000);
    orient_master.set_height(120000);
    for (const auto& [orient, ex, ey] : expected_orient) {
      Instance orient_inst;
      orient_inst.set_name("u_orient");
      orient_inst.set_coord(1000, 2000);
      orient_inst.set_orient(orient);
      const PlanarCoord pt = FPI.transformMasterPoint(orient_inst, orient_master, 10000, 70000);
      passed = check(pt.get_x() == ex && pt.get_y() == ey, "transformMasterPoint mismatch for orientation") && passed;
    }
    Instance bad_orient_inst;
    bad_orient_inst.set_name("u_bad_orient");
    bad_orient_inst.set_orient(PlacementOrientation::kNone);
    bool threw_orient = false;
    try {
      (void) FPI.transformMasterPoint(bad_orient_inst, orient_master, 10000, 70000);
    } catch (const std::runtime_error&) {
      threw_orient = true;
    }
    passed = check(threw_orient, "transformMasterPoint must reject PlacementOrientation::kNone") && passed;
  }

  // 2. Full 4-net IO pad ring (VDD, VSS, VDDIO, VSSIO) + PAD_RING cell without source + interior mesh stripes.
  auto setupDesign = [&](const std::string& def_json_text, PGSourceMode mode, bool include_vddio_pad = true) {
    FPDM.getConfig() = Config();
    FPDM.getDatabase() = Database();
    FPDM.getConfig().pg_temp_directory_path = sub + "/";
    FPDM.getConfig().pg_source_mode = mode;
    const std::string def_path = sub + "/io_cell_definition.json";
    std::ofstream(def_path) << def_json_text;
    FPDM.getConfig().io_cell_definition_file = def_path;

    auto& db = FPDM.getDatabase();
    db.set_micron_dbu(1000);
    db.get_die().set_rect(0, 0, 1000000, 1000000);
    db.get_core().set_rect(200000, 200000, 800000, 800000);
    addLayer("MET4", 4, Direction::kHorizontal);
    addLayer("MET5", 5, Direction::kVertical);
    addLayer("RDL", 6, Direction::kHorizontal);

    for (const auto& [net_name, pin_name, is_power] : std::vector<std::tuple<std::string, std::string, bool>>{
             {"VDD", "VDD", true}, {"VSS", "VSS", false}, {"VDDIO", "VDDD", true}, {"VSSIO", "VSSD", false}, {"RING_NET", "RING", false}}) {
      PGNet pg_net;
      pg_net.set_name(net_name);
      pg_net.set_type(is_power ? PGNetType::kPower : PGNetType::kGround);
      db.get_pg_net_name_to_idx_map()[net_name] = static_cast<int32_t>(db.get_pg_net_list().size());
      db.get_pg_net_list().push_back(pg_net);
    }

    auto addMaster = [&](const std::string& name, const std::string& pin_name, bool has_landing) {
      CellMaster& m = db.get_cell_master_map()[name];
      m.set_name(name);
      m.set_pad(true);
      m.set_width(30000);
      m.set_height(119500);
      if (has_landing) {
        InstancePinShape shape;
        shape.set_pin_name(pin_name);
        shape.set_layer_name("MET4");
        shape.set_rect(4500, 68600, 25500, 72415);
        m.get_pg_pin_shapes().push_back(shape);
      }
    };
    addMaster("PAD_VDD", "VDD", true);
    addMaster("PAD_VSS", "VSS", true);
    addMaster("PAD_VDDIO", "VDDD", true);
    addMaster("PAD_VSSIO", "VSSD", true);
    addMaster("PAD_RING", "VDDD", false);

    auto addInst = [&](const std::string& name, const std::string& master, int32_t x, int32_t y, PlacementOrientation orient) {
      Instance inst;
      inst.set_name(name);
      inst.set_master_name(master);
      inst.set_coord(x, y);
      inst.set_orient(orient);
      inst.set_placed(true);
      db.get_instance_name_to_idx_map()[name] = static_cast<int32_t>(db.get_instance_list().size());
      db.get_instance_list().push_back(inst);
    };
    // Place pads on all 4 edges (N, W, S, E) plus a PAD_RING cell.
    addInst("vdd_bot", "PAD_VDD", 300000, 0, PlacementOrientation::kN);
    addInst("vdd_right", "PAD_VDD", 880500, 300000, PlacementOrientation::kW);
    addInst("vss_top", "PAD_VSS", 400000, 880500, PlacementOrientation::kS);
    if (include_vddio_pad) {
      addInst("vddio_left", "PAD_VDDIO", 0, 400000, PlacementOrientation::kE);
    }
    addInst("vssio_bot", "PAD_VSSIO", 500000, 0, PlacementOrientation::kN);
    addInst("ring_bot", "PAD_RING", 600000, 0, PlacementOrientation::kN);

    // Add interior mesh stripes + via so kMesh emits mesh_coords while kIOPads must NOT emit them.
    addLine("VDD", "MET5", PGSegmentType::kStripe, 400000, 200000, 400000, 800000, 1000);
    addLine("VDD", "RDL", PGSegmentType::kStripe, 200000, 500000, 800000, 500000, 1000);
    addVia("VDD", "MET5", "RDL", 400000, 500000, 1000, 1000);
  };

  const std::string valid_def = R"({
    "power_groups": [{
      "members": [
        {"master": "PAD_VDD", "pin": "VDD", "net_pattern": ["VDD"], "source": {"layer": "MET4", "anchor_um": [15.0, 70.508]}},
        {"master": "PAD_VSS", "pin": "VSS", "net_pattern": ["VSS"], "source": {"layer": "MET4", "anchor_um": [15.0, 70.508]}},
        {"master": "PAD_VDDIO", "pin": "VDDD", "net_pattern": ["VDDIO"], "source": {"layer": "MET4", "anchor_um": [15.0, 70.508]}},
        {"master": "PAD_VSSIO", "pin": "VSSD", "net_pattern": ["VSSIO"], "source": {"layer": "MET4", "anchor_um": [15.0, 70.508]}}
      ]
    }],
    "ring_cells": [{"master": "PAD_RING", "count": 1}]
  })";

  // 2a. source_mode = io_pads -> exact 5 pad sources on MET4, 0 RDL mesh points, 0 PAD_RING points.
  {
    setupDesign(valid_def, PGSourceMode::kIOPads);
    PGModel model;
    model.get_power_layer_pair().set_first_layer_name("MET5");
    model.get_power_layer_pair().set_second_layer_name("RDL");
    FPPG.outputPowerLocation(model);

    std::ifstream in(sub + "/power.ploc");
    std::vector<std::string> lines;
    for (std::string line; std::getline(in, line);) {
      lines.push_back(line);
    }
    passed = check(lines.size() == 6U && lines[0] == "# name x_um y_um layer net", "io_pads mode must emit header + 5 external pad rows only") && passed;
    // Sorted deterministically by (net, instance_name): VDD(vdd_bot, vdd_right), VDDIO(vddio_left), VSS(vss_top), VSSIO(vssio_bot).
    const std::vector<std::tuple<std::string, int32_t, int32_t, std::string, std::string>> expected_rows = {
        {"vdd_bot", 315000, 70508, "MET4", "VDD"},
        {"vdd_right", 929492, 315000, "MET4", "VDD"},
        {"vddio_left", 70508, 415000, "MET4", "VDDIO"},
        {"vss_top", 415000, 929492, "MET4", "VSS"},
        {"vssio_bot", 515000, 70508, "MET4", "VSSIO"},
    };
    for (size_t i = 0; i < expected_rows.size() && i + 1 < lines.size(); ++i) {
      std::istringstream row(lines[i + 1]);
      std::string name, layer, net;
      double x = 0.0, y = 0.0;
      row >> name >> x >> y >> layer >> net;
      const auto& [ename, ex, ey, elayer, enet] = expected_rows[i];
      passed = check(name == ename && layer == elayer && net == enet && std::llround(x * 1000) == ex && std::llround(y * 1000) == ey,
                     "io_pads PLOC row mismatch for " + ename)
               && passed;
    }
  }

  // 2b. source_mode = external -> preserves pre-existing user power.ploc and does not create one when absent.
  {
    const std::string sentinel = "# user-supplied external power.ploc\nEXT_0 12.5 34.5 RDL VDD\n";
    std::ofstream(sub + "/power.ploc") << sentinel;
    setupDesign(valid_def, PGSourceMode::kExternal);
    PGModel model;
    model.get_power_layer_pair().set_first_layer_name("MET5");
    model.get_power_layer_pair().set_second_layer_name("RDL");
    FPPG.outputPowerLocation(model);
    std::ifstream in(sub + "/power.ploc");
    const std::string preserved{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    passed = check(preserved == sentinel, "external mode must preserve pre-existing user-supplied power.ploc") && passed;

    std::filesystem::remove(sub + "/power.ploc");
    FPPG.outputPowerLocation(model);
    passed = check(!std::filesystem::exists(sub + "/power.ploc"), "external mode must not create power.ploc when absent") && passed;
  }

  // 2c. source_mode = mesh -> emits ONLY interior RDL mesh point, never IO pad points.
  {
    setupDesign(valid_def, PGSourceMode::kMesh);
    PGModel model;
    model.get_power_layer_pair().set_first_layer_name("MET5");
    model.get_power_layer_pair().set_second_layer_name("RDL");
    FPPG.outputPowerLocation(model);
    std::ifstream in(sub + "/power.ploc");
    std::vector<std::string> lines;
    for (std::string line; std::getline(in, line);) {
      lines.push_back(line);
    }
    passed = check(lines.size() == 2U && lines[1].find("VDD_0 400 500 RDL VDD") != std::string::npos,
                   "mesh mode must emit only top-layer mesh intersections")
             && passed;
  }

  // 2d. Strict validation failures in io_pads mode.
  auto expectIOPadsError = [&](const std::string& def_json_text, bool include_vddio_pad, const std::string& label,
                               const std::function<void()>& mutate = {}) {
    setupDesign(def_json_text, PGSourceMode::kIOPads, include_vddio_pad);
    if (mutate) {
      mutate();
    }
    PGModel model;
    bool threw = false;
    try {
      FPPG.outputPowerLocation(model);
    } catch (const std::runtime_error&) {
      threw = true;
    }
    passed = check(threw, "Expected io_pads error for: " + label) && passed;
  };
  expectIOPadsError(R"({"power_members":[{"master":"PAD_VDD","pin":"VDD","net_pattern":["VDD"]}]})", true, "no source declared");
  expectIOPadsError(R"({"power_members":[{"master":"PAD_VDD","pin":"VDD","net_pattern":["VDD"],"source":{"layer":"MET4","anchor_um":[15.0,10.0]}}]})",
                    true, "anchor outside LEF pin shape");
  expectIOPadsError(R"({"power_members":[{"master":"PAD_VDD","pin":"VDD","net_pattern":["VDD"],"source":{"layer":"MET5","anchor_um":[15.0,70.508]}}]})",
                    true, "valid routing layer with no LEF geometry for pin");
  expectIOPadsError(
      R"({"power_members":[{"master":"PAD_VDD","pin":"BAD_PIN","net_pattern":["VDD"],"source":{"layer":"MET4","anchor_um":[15.0,70.508]}}]})", true,
      "unknown pin name on master with LEF pin geometry");
  expectIOPadsError(R"({"power_members":[{"master":"PAD_VDD","pin":"VDD","net_pattern":["VDD"],"source":{"layer":"MET99","anchor_um":[15.0,70.508]}}]})",
                    true, "unknown routing layer");
  expectIOPadsError(valid_def, false, "declared required external supply pad master has 0 placed instances");
  expectIOPadsError(
      R"({"power_members":[{"master":"PAD_VDD","pin":"VDD","net_pattern":["VDD"],"source":{"layer":"MET4","anchor_um":[15.0,70.508]}}],
          "pad_sources":[{"master":"PAD_VDD","pin":"VDD","source":{"layer":"MET4","anchor_um":[15.0,70.508]}}]})",
      true, "duplicate (master, pin) across power_members and pad_sources");
  expectIOPadsError(R"({"power_members":"not_an_array"})", true, "malformed non-array power_members");
  expectIOPadsError(R"({"power_members":[{"master":"PAD_VDD","pin":"VDD","net_pattern":[123],"source":{"layer":"MET4","anchor_um":[15.0,70.508]}}]})",
                    true, "malformed non-string net_pattern element");
  expectIOPadsError(
      R"({"power_members":[{"master":"PAD_VDD","pin":"VDD","net_pattern":["VDD"],"source":{"layer":"MET4","anchor_um":[15.0,70.508]}}]})", true,
      "transformed anchor outside die bounds", [&]() {
        auto& inst = FPDM.getDatabase().get_instance_list()[FPDM.getDatabase().get_instance_name_to_idx_map().at("vdd_bot")];
        inst.set_coord(1200000, 0);
      });
  expectIOPadsError(
      R"({"power_members":[{"master":"PAD_VDD","pin":"VDD","net_pattern":["VDD"],"source":{"layer":"MET4","anchor_um":[15.0,70.508]}}]})", true,
      "unconnected required supply pad when terminal bindings exist", [&]() {
        // Bind vdd_bot only, leaving vdd_right unconnected.
        FPDM.getDatabase().get_pg_net_list()[0].add_instance_pin("vdd_bot", "VDD");
      });

  // 2e. End-to-end FPPG.generate() in io_pads mode:
  //     - Core pads via power_members[]
  //     - Same-master multi-domain analog pads via optional pad_sources[] (PLL_AVDD + DVDD_DRV)
  //     - Floating optional analog pad skipped cleanly
  //     - Dual-pin pad emitting disambiguated <inst>_<pin> source names
  {
    FPDM.getConfig() = Config();
    FPDM.getDatabase() = Database();
    auto& cfg = FPDM.getConfig();
    auto& db = FPDM.getDatabase();
    cfg.pg_temp_directory_path = sub + "/";
    cfg.pg_source_mode = PGSourceMode::kIOPads;
    cfg.core_power_net = "VDD";
    cfg.core_ground_net = "VSS";
    const std::string e2e_def_path = sub + "/e2e_io_cell_definition.json";
    std::ofstream(e2e_def_path) << R"({
      "power_members": [
        {"master": "PAD_VDD", "pin": "VDD", "net_pattern": ["VDD"], "source": {"layer": "MET4", "anchor_um": [15.0, 70.5]}},
        {"master": "PAD_VSS", "pin": "VSS", "net_pattern": ["VSS"], "source": {"layer": "MET4", "anchor_um": [15.0, 70.5]}}
      ],
      "pad_sources": [
        {"master": "PAD_ANA_VDD", "pin": "AVDDI", "source": {"layer": "MET4", "anchor_um": [15.0, 70.5]}},
        {"master": "PAD_DUAL", "pin": "VDD", "source": {"layer": "MET4", "anchor_um": [10.0, 70.5]}},
        {"master": "PAD_DUAL", "pin": "VDDIO", "source": {"layer": "MET4", "anchor_um": [20.0, 70.5]}},
        {"master": "PAD_ABSENT_OPT", "pin": "AUX", "source": {"layer": "MET4", "anchor_um": [15.0, 70.5]}}
      ]
    })";
    cfg.io_cell_definition_file = e2e_def_path;

    db.set_micron_dbu(1000);
    db.get_die().set_rect(0, 0, 1000000, 1000000);
    db.get_core().set_rect(200000, 200000, 800000, 800000);
    addLayer("MET1", 1, Direction::kHorizontal);
    addLayer("MET4", 4, Direction::kHorizontal);
    addLayer("MET5", 5, Direction::kVertical);
    addLayer("RDL", 6, Direction::kHorizontal);

    auto add_gc = [&](const std::string& net, const std::string& pin, bool pwr) {
      PGGlobalConnect gc;
      gc.set_net_name(net);
      gc.set_pin_name(pin);
      gc.set_net_type(pwr ? PGNetType::kPower : PGNetType::kGround);
      cfg.pg_connect_list.push_back(gc);
    };
    add_gc("VDD", "VDD", true);
    add_gc("VSS", "VSS", false);
    add_gc("VDDIO", "VDDIO", true);
    add_gc("PLL_AVDD", "AVDD", true);
    add_gc("DVDD_DRV", "DVDD_DRV", true);

    PGStripe s5;
    s5.set_layer_name("MET5");
    s5.set_width_micron(4.0);
    s5.set_pitch_micron(200.0);
    s5.set_offset_micron(50.0);
    cfg.pg_stripe_list.push_back(s5);
    PGStripe srdl;
    srdl.set_layer_name("RDL");
    srdl.set_width_micron(10.0);
    srdl.set_pitch_micron(200.0);
    srdl.set_offset_micron(50.0);
    cfg.pg_stripe_list.push_back(srdl);
    addConnect("MET5", "RDL");

    auto add_pad_master = [&](const std::string& mname, const std::vector<std::tuple<std::string, PGNetType, int32_t, int32_t>>& pins) {
      CellMaster& m = db.get_cell_master_map()[mname];
      m.set_name(mname);
      m.set_pad(true);
      m.set_width(30000);
      m.set_height(119500);
      for (const auto& [pname, ptype, x0, x1] : pins) {
        m.get_pg_pin_types()[pname] = ptype;
        InstancePinShape shape;
        shape.set_pin_name(pname);
        shape.set_layer_name("MET4");
        shape.set_rect(x0, 68000, x1, 73000);
        m.get_pg_pin_shapes().push_back(shape);
      }
    };
    add_pad_master("PAD_VDD", {{"VDD", PGNetType::kPower, 4000, 26000}});
    add_pad_master("PAD_VSS", {{"VSS", PGNetType::kGround, 4000, 26000}});
    add_pad_master("PAD_ANA_VDD", {{"AVDDI", PGNetType::kPower, 4000, 26000}});
    add_pad_master("PAD_DUAL", {{"VDD", PGNetType::kPower, 5000, 15000}, {"VDDIO", PGNetType::kPower, 16000, 25000}});

    auto add_pad_inst = [&](const std::string& name, const std::string& master, int32_t x, int32_t y, PlacementOrientation orient,
                            const std::string& io_net = "", const std::string& io_pin = "") {
      Instance inst;
      inst.set_name(name);
      inst.set_master_name(master);
      inst.set_coord(x, y);
      inst.set_orient(orient);
      inst.set_placed(true);
      inst.set_io_cell_net_name(io_net);
      inst.set_io_cell_pin_name(io_pin);
      db.get_instance_name_to_idx_map()[name] = static_cast<int32_t>(db.get_instance_list().size());
      db.get_instance_list().push_back(inst);
    };
    add_pad_inst("u_vdd_0", "PAD_VDD", 250000, 0, PlacementOrientation::kN, "VDD", "VDD");
    add_pad_inst("u_vss_0", "PAD_VSS", 350000, 0, PlacementOrientation::kN, "VSS", "VSS");
    add_pad_inst("u_ana_pll", "PAD_ANA_VDD", 450000, 0, PlacementOrientation::kN);
    add_pad_inst("u_ana_drv", "PAD_ANA_VDD", 550000, 0, PlacementOrientation::kN);
    add_pad_inst("u_ana_spare", "PAD_ANA_VDD", 650000, 0, PlacementOrientation::kN);  // Unconnected -> skipped with warning.
    add_pad_inst("u_dual_0", "PAD_DUAL", 750000, 0, PlacementOrientation::kN);

    auto add_explicit_net = [&](const std::string& net_name, const std::string& inst_name, const std::string& pin_name) {
      Net n;
      n.set_name(net_name);
      n.set_pdn(true);
      n.set_power(true);
      NetPin np;
      np.set_instance_name(inst_name);
      np.set_pin_name(pin_name);
      np.set_placed(true);
      n.get_net_pin_list().push_back(np);
      n.set_pin_num(1);
      db.get_net_list().push_back(n);
    };
    add_explicit_net("PLL_AVDD", "u_ana_pll", "AVDDI");
    add_explicit_net("DVDD_DRV", "u_ana_drv", "AVDDI");

    FPPG.generate();
    std::ifstream in(sub + "/power.ploc");
    std::vector<std::string> lines;
    for (std::string line; std::getline(in, line);) {
      lines.push_back(line);
    }
    const std::vector<std::string> expected_e2e = {
        "# name x_um y_um layer net",
        "u_ana_drv 565 70.5 MET4 DVDD_DRV",
        "u_ana_pll 465 70.5 MET4 PLL_AVDD",
        "u_dual_0_VDD 760 70.5 MET4 VDD",
        "u_vdd_0 265 70.5 MET4 VDD",
        "u_dual_0_VDDIO 770 70.5 MET4 VDDIO",
        "u_vss_0 365 70.5 MET4 VSS",
    };
    passed = check(lines == expected_e2e, "End-to-end FPPG.generate() io_pads PLOC output mismatch") && passed;
  }

  return passed;
}

}  // namespace

bool testPDNMesh(const std::string& directory)
{
  bool passed = true;
  passed = testGeneratedStripes(directory) && passed;
  passed = testConnectionTypes(directory) && passed;
  passed = testPGSegmentRect() && passed;
  passed = testBoundaryRailConnections(directory) && passed;
  passed = testUnconnectedRail(directory) && passed;
  passed = testDisconnectedMesh(directory) && passed;
  passed = testPhyRailCoverage(directory) && passed;
  passed = testMissingConnections(directory) && passed;
  passed = testStripePlacementHalo(directory) && passed;
  passed = testMacroGapStripePruning(directory) && passed;
  passed = testRedundantStripePruning(directory) && passed;
  passed = testRailExtensionHalo(directory) && passed;
  passed = testDanglingFollowPinTrim(directory) && passed;
  passed = testCrossNetShort(directory) && passed;
  passed = testRailMergeAndHorizontalMacroStripeAlign(directory) && passed;
  passed = testStripeEndKeepsCollinearIoWire(directory) && passed;
  passed = testPDNSourceModes(directory) && passed;
  return passed;
}

}  // namespace ifp

int main(int argc, char* argv[])
{
  if (argc != 2) {
    return EXIT_FAILURE;
  }
  std::string directory = argv[1];
  setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);
  ifp::DataManager::initInst();
  ifp::PDNGenerator::initInst();
  FPUTIL.createDir(directory);
  bool passed = ifp::testPDNMesh(directory);
  passed = ifp::testPDNRepair(directory) && passed;
  passed = ifp::testPDNVias(directory) && passed;
  passed = ifp::testPDNViaExport(directory) && passed;
  passed = ifp::testIOCore(directory) && passed;
  passed = ifp::testIOCoreMacroPerimeterChannel(directory) && passed;
  passed = ifp::testPDNRing(directory) && passed;
  ifp::PDNGenerator::destroyInst();
  ifp::DataManager::destroyInst();
  ifp::Utility::destroyInst();
  ifp::Logger::destroyInst();
  return passed ? EXIT_SUCCESS : EXIT_FAILURE;
}
