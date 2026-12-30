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
#include <array>
#include <stdexcept>
#include <tuple>
#include <utility>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "Fixtures.hpp"
#include "IdbBlockages.h"
#include "IdbNet.h"
#include "IdbRegularWire.h"
#include "IdbSpecialNet.h"
#include "IdbSpecialWire.h"
#include "IdbVias.h"
#include "PDNGenerator.hpp"
#include "PGGeometry.hpp"
#include "Utility.hpp"
#include "idm.h"

namespace ifp {

namespace {

bool testCutGeometryIndex(idb::IdbLefService& lef)
{
  auto* layers = lef.get_layout()->get_layers();
  auto* v3 = dynamic_cast<idb::IdbLayerCut*>(layers->set_layer("V3", "CUT"));
  auto* diff = new idb::IdbLayerCutSpacing(20);
  diff->set_has_same_net(false);
  v3->add_spacing(diff);
  auto* same = new idb::IdbLayerCutSpacing(10);
  same->set_has_same_net(true);
  v3->add_spacing(same);
  PGCutGeometryIndex cuts(10);
  const PlanarRect box(-10, -10, 10, 10);
  cuts.add("V3", box, 0, 0, 7);
  bool passed = check(cuts.clear("V3", box, 0) && !cuts.clear("V3", box, 1) && !cuts.clear("V3", {-9, -10, 11, 10}, 0)
                          && !cuts.clear("V3", {10, 10, 20, 20}, 0),
                      "Only identical same-net cuts may share a closed intersection");
  passed = check(cuts.clear("V3", {16, 18, 20, 20}, 0) && !cuts.clear("V3", {16, 17, 20, 20}, 0)
                     && !cuts.clear("V3", {16, 18, 20, 20}, 1) && cuts.clear("V3", {22, 26, 30, 30}, 1),
                 "Diagonal cut spacing must use Euclidean distance and accept equality")
           && passed;
  passed = check(cuts.clear("V3", box, 1, -1, 7) && !cuts.clear("V3", box, 1, 1, 2), "Only active merge inputs may be ignored") && passed;
  cuts.retireGroup(7);
  passed = check(cuts.clear("V3", box, 1) && cuts.queryBlockingRects("V3", box, 0).empty(), "Retired groups must disappear from both queries") && passed;
  cuts.add("V3", box, -1, 35);
  const auto blockers = cuts.queryBlockingRects("V3", {40, -5, 50, 5}, 0);
  passed = check(!cuts.clear("V3", box, -1) && !cuts.clear("V3", {44, 0, 50, 5}, 0) && cuts.clear("V3", {45, 0, 50, 5}, 0)
                     && cuts.clear("V4", box, 0) && blockers.size() == 1 && blockers.front() == PlanarRect(-45, -45, 45, 45),
                 "Layer-local OBS spacing must reach across bins without duplicating blockers")
           && passed;

  using Table = idb::cutlayer::Lef58SpacingTable;
  auto* v4 = dynamic_cast<idb::IdbLayerCut*>(layers->set_layer("V4", "CUT"));
  auto table = std::make_shared<Table>();
  Table::CutClass classes;
  classes.add_class_name1(Table::ClassName("C"));
  classes.add_class_name2(Table::ClassName("C"));
  classes.add_cut_spacing_row({Table::CutSpacing(100, 250)});
  table->set_cutclass(std::move(classes));
  Table::Prl prl;
  prl.set_prl(-40);
  table->set_prl(prl);
  v4->add_lef58_spacing_table(table);
  cuts.add("V4", {1000, 1000, 1090, 1090}, 0);
  const PlanarRect aligned(1300, 1000, 1390, 1090);
  passed = check(!cuts.clear("V4", aligned, 1) && !cuts.clear("V4", aligned, 0) && !cuts.clear("V4", {1000, 1300, 1090, 1390}, 1)
                     && !cuts.clear("V4", {1300, 1129, 1390, 1219}, 1) && cuts.clear("V4", {1300, 1130, 1390, 1220}, 1)
                     && cuts.clear("V4", {1340, 1000, 1430, 1090}, 1) && cuts.clear("V4", {1170, 1150, 1260, 1240}, 1)
                     && !cuts.clear("V4", {1169, 1150, 1259, 1240}, 1) && !cuts.queryBlockingRects("V4", aligned, 1).empty(),
                 "LEF58 PRL must use open horizontal and vertical windows alongside the Euclidean base rule")
           && passed;
  auto* override_rule = new idb::IdbLayerCutSpacing(100);
  override_rule->set_has_same_net(true);
  v4->add_spacing(override_rule);
  PGCutGeometryIndex explicit_same(50);
  explicit_same.add("V4", {1000, 1000, 1090, 1090}, 0);
  return check(explicit_same.clear("V4", aligned, 0) && !explicit_same.clear("V4", aligned, 1),
               "An explicit SAMENET rule equal to the base spacing still overrides PRL")
         && passed;
}

bool testCutClosure(const std::string& directory)
{
  auto* previous_lef = dmInst->get_idb_lef_service();
  auto* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();
  lef.get_layout()->set_manufacture_grid(5);
  addIDBViaRule(lef, "MET3", "VIA3", "MET4");
  addIDBViaRule(lef, "MET4", "VIA4", "MET5");
  auto init = [&]() {
    initFixture(directory);
    FPI.resetPGViaAdjustment();
    FPDM.getDatabase().set_manufacture_grid(5);
    addLayer("MET3", 32, Direction::kHorizontal);
    addLayer("MET4", 34, Direction::kVertical);
    addLayer("MET5", 36, Direction::kHorizontal);
    addConnect("MET3", "MET4");
  };
  auto place = [](bool macro) -> CellMaster& {
    auto& db = FPDM.getDatabase();
    auto& master = db.get_cell_master_map()["CELL"];
    master.set_name("CELL");
    master.set_width(4000);
    master.set_height(4000);
    master.set_pad_filler(!macro);
    db.get_instance_name_to_idx_map()["cell"] = 0;
    auto& inst = db.get_instance_list().emplace_back();
    inst.set_name("cell");
    inst.set_master_name("CELL");
    inst.set_macro(macro);
    inst.set_placed(true);
    inst.set_orient(PlacementOrientation::kN);
    inst.set_coord(8000, 8000);
    inst.set_width(4000);
    inst.set_height(4000);
    inst.set_bounding_rect(8000, 8000, 12000, 12000);
    return master;
  };
  bool passed = testCutGeometryIndex(lef);
  // Two one-cut stacks have overlapping nominal footprints. Their union
  // would insert a third cut between them at x=10150.
  enum class Obstacle
  {
    kNone,
    kFiller,
    kNeighbor
  };
  for (auto obstacle : {Obstacle::kNone, Obstacle::kFiller, Obstacle::kNeighbor}) {
    init();
    addVia("VDD_A", "MET3", "MET4", 10000, 10000, 350, 200);
    addVia("VDD_A", "MET3", "MET4", 10300, 10000, 350, 200);
    if (obstacle == Obstacle::kFiller) {
      auto& obs = place(false).get_cut_obstruction_shapes().emplace_back();
      obs.set_layer_name("VIA3");
      obs.set_rect(2145, 1995, 2155, 2005);
    } else if (obstacle == Obstacle::kNeighbor) {
      addVia("VDD_A", "MET3", "MET5", 10140, 10000, 200, 200);
    } else {
      addVia("VDD_A", "MET3", "MET4", 10600, 10000, 350, 200);
    }
    FPPG.generate();
    if (obstacle == Obstacle::kNone) {
      const auto& segments = FPDM.getDatabase().get_pg_segment_list();
      passed = check(segments.size() == 1 && segments.front().get_via_width() == 950, "Successive merges must retire the previous cut groups") && passed;
    } else {
      passed = check(hasVia("VDD_A", "MET3", "MET4", 10000, 10000) && hasVia("VDD_A", "MET3", "MET4", 10300, 10000),
                     "A merged cut hitting filler OBS or partially overlapping a neighboring stack must preserve both originals")
               && passed;
    }
  }

  // The VDD merge pulls its left enclosure away from the VSS pair.
  // The wider VSS array fits only after that old metal has retired.
  init();
  addVia("VDD_A", "MET3", "MET4", 10000, 10000, 200, 200);
  addVia("VDD_A", "MET3", "MET4", 10120, 10000, 200, 200);
  addVia("VSS_B", "MET3", "MET4", 9680, 10000, 300, 200);
  addVia("VSS_B", "MET3", "MET4", 9820, 10000, 300, 200);
  FPPG.generate();
  passed = check(FPDM.getDatabase().get_pg_segment_list().size() == 2 && hasVia("VDD_A", "MET3", "MET4", 10060, 10000)
                     && hasVia("VSS_B", "MET3", "MET4", 9750, 10000),
                 "A retired VDD enclosure must not block a later legal VSS merge")
           && passed;

  {
    const PlanarRect pin(0, 0, 360, 180);
    const PlanarRect landing(100, 10, 260, 170);
    const PlanarRect exit(130, -500, 230, 90);
    PGGeometryIndex geometry(1000);
    geometry.addSpaced("MET3", {0, 230, 360, 600}, -1, 7, 150);
    auto clear = [&](const PlanarRect& rect, int32_t owner) {
      return geometry.clear("MET3", rect, 0, 100, nullptr, owner, nullptr, false, &pin);
    };
    passed = check(clear(landing, 7) && !clear(landing, 8), "Only the pin owner may reuse existing metal under a via landing") && passed;
    geometry.addSpaced("MET3", {-200, 0, 0, 180}, -1, 7, 150);
    passed = check(clear(exit, 7), "An abutting cutout ending at the pin edge must allow a straight exit") && passed;
    geometry.addSpaced("MET3", {360, -200, 560, 180}, -1, 7, 150);
    passed = check(!clear(exit, 7), "A wall projecting beyond the pin edge must retain lateral clearance") && passed;
  }

  // A pre-carved notch leaves a 50 nm gap around three sides of a perimeter pin.
  for (const auto& [pin_width, stripe_y, expected_width] : {std::tuple{360, 6000, 100}, std::tuple{410, 6000, 180}, std::tuple{360, 13000, 0}}) {
    init();
    auto& database = FPDM.getDatabase();
    database.set_micron_dbu(1000);
    auto& layer = database.get_routing_layer_list()[database.get_routing_layer_name_to_idx_map().at("MET3")];
    layer.set_min_width(100);
    layer.set_spacing(100);
    FPDM.getConfig().pg_require_connected_pins = expected_width > 0;
    auto& macro = place(true);
    macro.get_pg_pin_types()["PWR"] = PGNetType::kPower;
    auto& pin = macro.get_pg_pin_shapes().emplace_back();
    pin.set_pin_name("PWR");
    pin.set_layer_name("MET3");
    pin.set_rect(2000 - pin_width / 2, 0, 2000 + pin_width / 2, 180);
    auto add_obs = [&](int32_t lx, int32_t ly, int32_t ux, int32_t uy) {
      auto& obs = macro.get_obstruction_shapes().emplace_back();
      obs.set_layer_name("MET3");
      obs.set_obs_spacing(150);
      obs.set_rect(lx, ly, ux, uy);
    };
    add_obs(0, 0, pin.get_ll_x() - 50, 230);
    add_obs(pin.get_ur_x() + 50, 0, 4000, 230);
    add_obs(0, 230, 4000, 4000);
    addLine("VDD_A", "MET3", PGSegmentType::kStripe, 4000, stripe_y, 16000, stripe_y, 500);
    FPPG.generate();
    const auto& segments = database.get_pg_segment_list();
    if (expected_width == 0) {
      passed = check(segments.size() == 1, "A macro strap cannot cross the back wall of the notch") && passed;
      continue;
    }
    if (segments.size() != 2) {
      passed = check(false, "The notch must connect directly to the stripe with one strap") && passed;
      continue;
    }
    const auto& strap = segments.back();
    const auto rect = wireRect(strap);
    passed = check(strap.get_type() == PGSegmentType::kBlockWire && strap.get_layer_name() == "MET3"
                       && strap.is_vertical() && strap.get_start_x() == 10000 && strap.get_width() == expected_width
                       && rect.get_ll_y() == stripe_y && rect.get_ur_y() > 8000 && rect.get_ur_y() <= 8180
                       && rect.get_ll_x() - (10000 - pin_width / 2 - 50) >= 150 && (10000 + pin_width / 2 + 50) - rect.get_ur_x() >= 150,
                   "A straight outward strap must use the preferred width when it clears the notch and the minimum width otherwise")
             && passed;
  }

  // A blanket obstruction leaves only the west-facing power pin accessible.
  for (int32_t target_x : {6000, 14000}) {
    init();
    FPDM.getConfig().pg_require_connected_pins = false;
    auto& macro = place(true);
    macro.get_pg_pin_types()["PWR"] = PGNetType::kPower;
    auto& pin = macro.get_pg_pin_shapes().emplace_back();
    pin.set_layer_name("MET3");
    pin.set_pin_name("PWR");
    pin.set_rect(0, 1000, 1000, 3000);
    auto& obs = macro.get_obstruction_shapes().emplace_back();
    obs.set_layer_name("MET3");
    obs.set_rect(0, 0, 4000, 4000);
    addLine("VDD_A", "MET3", PGSegmentType::kStripe, target_x, 0, target_x, 20000, 500);
    FPPG.generate();
    const auto& segments = FPDM.getDatabase().get_pg_segment_list();
    const bool routed = std::ranges::any_of(segments, [](const auto& seg) { return seg.get_type() == PGSegmentType::kBlockWire; });
    passed = check(routed == (target_x == 6000), "Macro access may leave an exposed pin edge but cannot traverse internal metal") && passed;
  }

  // A large upper-layer minimum width would push the bottom pad out of the pin.
  init();
  FPDM.getConfig().pg_require_connected_pins = false;
  auto& db = FPDM.getDatabase();
  db.get_routing_layer_list()[db.get_routing_layer_name_to_idx_map().at("MET4")].set_min_width(2000);
  auto& guarded = place(true);
  guarded.get_pg_pin_types()["PWR"] = PGNetType::kPower;
  auto& recessed = guarded.get_pg_pin_shapes().emplace_back();
  recessed.set_layer_name("MET3");
  recessed.set_pin_name("PWR");
  recessed.set_rect(1600, 1600, 2400, 2400);
  auto& guard = guarded.get_obstruction_shapes().emplace_back();
  guard.set_layer_name("MET3");
  guard.set_rect(0, 0, 4000, 4000);
  addLine("VDD_A", "MET4", PGSegmentType::kStripe, 15000, 0, 15000, 20000, 2000);
  FPPG.generate();
  passed = check(db.get_pg_segment_list().size() == 1, "An overhanging via must not escape a guarded pin") && passed;
  addVia("VDD_A", "MET3", "MET4", 10000, 10000, 2000, 2000);
  db.get_pg_segment_list().back().set_generated(true);
  bool short_rejected = false;
  try {
    FPPG.generate();
  } catch (const std::runtime_error& error) {
    short_rejected = std::string(error.what()).find("overlaps macro OBS") != std::string::npos;
  }
  passed = check(short_rejected, "Final validation must detect an existing via enclosure inside macro metal") && passed;

  init();
  FPDM.getConfig().pg_require_connected_pins = false;
  auto& crossing = place(true);
  crossing.get_pg_pin_types()["PWR"] = PGNetType::kPower;
  auto& wide_pin = crossing.get_pg_pin_shapes().emplace_back();
  wide_pin.set_layer_name("MET3");
  wide_pin.set_pin_name("PWR");
  wide_pin.set_rect(0, 1000, 4000, 3000);
  auto& blocked_cut = crossing.get_cut_obstruction_shapes().emplace_back();
  blocked_cut.set_layer_name("VIA3");
  blocked_cut.set_rect(0, 0, 1200, 4000);
  addLine("VDD_A", "MET4", PGSegmentType::kStripe, 8500, 0, 8500, 20000, 500);
  addLine("VDD_A", "MET5", PGSegmentType::kStripe, 0, 10000, 20000, 10000, 500);
  FPPG.generate();
  passed = check(std::ranges::any_of(db.get_pg_segment_list(), [](const auto& seg) {
                   return seg.is_macro_pin_via() && seg.get_top_layer_name() == "MET5";
                 }), "A blocked lower crossing must not suppress a legal upper crossing") && passed;

  for (bool blocked : {false, true}) {
    init();
    FPDM.getConfig().pg_require_connected_pins = false;
    auto& macro = place(true);
    macro.get_pg_pin_types()["PWR"] = PGNetType::kPower;
    auto& pin = macro.get_pg_pin_shapes().emplace_back();
    pin.set_layer_name("MET3");
    pin.set_pin_name("PWR");
    pin.set_rect(1000, 1000, 3000, 3000);
    if (blocked) {
      auto& obs = macro.get_cut_obstruction_shapes().emplace_back();
      obs.set_layer_name("VIA3");
      obs.set_rect(0, 0, 4000, 4000);
    }
    addLine("VDD_A", "MET4", PGSegmentType::kStripe, 10000, 0, 10000, 30000, 1000);
    FPPG.generate();
    const auto& segments = FPDM.getDatabase().get_pg_segment_list();
    const bool crossed = std::any_of(segments.begin(), segments.end(), [](const auto& s) { return s.is_macro_pin_via(); });
    passed = check(blocked ? segments.size() == 1 : crossed, "Macro crossing and fallback vias must honor their own master's cut OBS") && passed;
  }

  init();
  auto& obs = place(false).get_cut_obstruction_shapes().emplace_back();
  obs.set_layer_name("VIA3");
  obs.set_rect(1500, 1500, 2500, 2500);
  addLine("VDD_A", "MET3", PGSegmentType::kStripe, 0, 10000, 30000, 10000, 1000);
  addLine("VDD_A", "MET4", PGSegmentType::kStripe, 10000, 0, 10000, 30000, 1000);
  addLine("VDD_A", "MET4", PGSegmentType::kStripe, 18000, 0, 18000, 30000, 1000);
  FPPG.generate();
  passed = check(!hasVia("VDD_A", "MET3", "MET4", 10000, 10000) && hasVia("VDD_A", "MET3", "MET4", 18000, 10000),
                 "Layer connection must skip the crossing under cut OBS and retain the clear crossing")
           && passed;
  // Pre-existing stacks cannot bypass the final check.
  addVia("VDD_A", "MET3", "MET4", 10000, 10000, 200, 200);
  bool rejected = false;
  try {
    FPPG.generate();
  } catch (const std::runtime_error& error) {
    rejected = std::string(error.what()).find("Invalid PDN via cuts") != std::string::npos;
  }
  passed = check(rejected, "Final validation must reject existing PG cuts inside placed OBS") && passed;

  // A centered array hits the left half of the crossing. Check the
  // individual cuts as well as the survival of a useful reduced array.
  for (const bool metal : {false, true}) {
    init();
    auto& cell = place(false);
    auto& partial = (metal ? cell.get_obstruction_shapes() : cell.get_cut_obstruction_shapes()).emplace_back();
    partial.set_layer_name(metal ? "MET3" : "VIA3");
    partial.set_rect(1500, 1500, 2000, 2500);
    addLine("VDD_A", "MET3", PGSegmentType::kStripe, 0, 10000, 30000, 10000, 1000);
    addLine("VDD_A", "MET4", PGSegmentType::kStripe, 10000, 0, 10000, 30000, 1000);
    FPPG.generate();
    int count = 0;
    bool clear = true;
    for (auto& segment : FPDM.getDatabase().get_pg_segment_list()) {
      if (segment.get_type() != PGSegmentType::kVia)
        continue;
      for (const auto& cut : FPI.getPGViaCutShapes(segment)) {
        ++count;
        clear &= cut.get_ll_x() > 10000 && cut.get_ur_x() <= 10500;
      }
      for (const auto& shape : FPI.getPGViaShapes(segment))
        if (metal && shape.get_layer_name() == "MET3")
          clear &= shape.get_ll_x() >= 10000;
    }
    passed = check(clear && count == 10, "A partially blocked layer crossing must shift and keep the two legal columns of cuts") && passed;
  }

  for (int32_t shift : {0, 5}) {
    init();
    FPDM.getConfig().pg_layer_pair_list.clear();
    FPDM.getConfig().pg_connect_pads = false;
    auto& cell = place(false);
    cell.get_pg_pin_types()["GND"] = PGNetType::kGround;
    auto& pin_cut = cell.get_pin_cut_shapes().emplace_back();
    pin_cut.set_layer_name("VIA3");
    pin_cut.set_pin_name("GND");
    pin_cut.set_rect(1955, 1955, 2045, 2045);
    // VSS_B is the second configured PG net but the first emitted net.
    addVia("VSS_B", "MET3", "MET4", 10000 + shift, 10000, 200, 200);
    bool failed = false;
    try {
      FPPG.generate();
    } catch (const std::runtime_error& error) {
      failed = true;
      passed = check(std::string(error.what()).find("Invalid PDN via cuts") != std::string::npos, "Expected a pin-cut validation error") && passed;
    }
    passed = check(failed == (shift != 0), "With no layer pairs, final validation must allow only exact same-net pin cut reuse") && passed;
  }

  // A signal pin blocks the straight MET3 route. The MET4 alternative
  // traverses VIA3 twice, so its two provisional stacks must clear each other.
  FPInterface::destroyInst();
  auto* via3 = dynamic_cast<idb::IdbLayerCut*>(lef.get_layout()->get_layers()->find_layer("VIA3"));
  auto* spacing = new idb::IdbLayerCutSpacing(200);
  spacing->set_has_same_net(false);
  via3->add_spacing(spacing);
  for (int32_t distance : {250, 400}) {
    init();
    FPDM.getConfig().pg_require_connected_pins = false;
    FPDM.getConfig().pg_access_layer_list = {"MET4"};
    auto& macro = place(true);
    macro.get_pg_pin_types()["PWR"] = PGNetType::kPower;
    auto& pin = macro.get_pg_pin_shapes().emplace_back();
    pin.set_layer_name("MET3");
    pin.set_pin_name("PWR");
    pin.set_rect(1900, 1900, 2100, 2100);
    auto& signal = macro.get_obstruction_shapes().emplace_back();
    signal.set_layer_name("MET3");
    signal.set_pin_name("DATA");
    signal.set_rect(2115, 1800, 2135, 2200);
    addLine("VDD_A", "MET3", PGSegmentType::kStripe, 10000 + distance, 0, 10000 + distance, 30000, 200);
    FPPG.generate();
    const auto& segments = FPDM.getDatabase().get_pg_segment_list();
    const bool complete = segments.size() == 4 && hasVia("VDD_A", "MET3", "MET4", 10000, 10000) && hasVia("VDD_A", "MET4", "MET3", 10400, 10000);
    passed = check(distance == 250 ? segments.size() == 1 : complete,
                   "A two-via macro path must commit both stacks and the wire together only at legal cut spacing")
             && passed;
  }

  init();
  PGSegment single;
  single.set_type(PGSegmentType::kVia);
  single.set_bottom_layer_name("MET3");
  single.set_top_layer_name("MET4");
  single.set_via_width(200);
  single.set_via_height(200);
  auto* via = FPI.buildIDBVia("DEF_VIA3", via3, single);
  if (check(via != nullptr, "Expected a single-cut DEF via")) {
    auto add_wire_via = [&](auto* net, int32_t x) {
      auto* segment = net->get_wire_list()->add_wire()->add_segment();
      segment->set_is_via(true);
      segment->copy_via(via)->set_coordinate(x, 10000);
    };
    auto* design = def.get_design();
    add_wire_via(design->get_net_list()->add_net("DATA", idb::IdbConnectType::kSignal), 10000);
    add_wire_via(design->get_special_net_list()->add_net("VDD_IO"), 14000);
    // The offset cut on the replaced special net would otherwise block the last crossing.
    add_wire_via(design->get_special_net_list()->add_net("VDD_A"), 18005);
    addLine("VDD_A", "MET3", PGSegmentType::kStripe, 0, 10000, 30000, 10000, 200);
    for (int32_t x : {10000, 14000, 18000})
      addLine("VDD_A", "MET4", PGSegmentType::kStripe, x, 0, x, 30000, 200);
    FPPG.generate();
    const auto& segments = FPDM.getDatabase().get_pg_segment_list();
    passed = check(std::count_if(segments.begin(), segments.end(), [](const auto& s) { return s.get_type() == PGSegmentType::kVia; }) == 1
                       && hasVia("VDD_A", "MET3", "MET4", 18000, 10000),
                   "Only the crossing on the replaced special net may ignore the old DEF cut")
             && passed;

    for (int32_t x : {10000, 14000}) {
      init();
      addVia("VDD_A", "MET3", "MET4", x, 10000, 200, 200);
      bool collision = false;
      try {
        FPPG.generate();
      } catch (const std::runtime_error& error) {
        collision = std::string(error.what()).find("Invalid PDN via cuts") != std::string::npos;
      }
      passed = check(collision, "Final validation must reject colliding regular and untouched special wire cuts") && passed;
    }
  } else {
    passed = false;
  }
  FPInterface::destroyInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

bool testGapRailRepair(const std::string& directory)
{
  initPlacementHaloFixture(directory);
  addPlacementHaloMacro(100000, 100000, 200000, 300000, 5000, 1000);
  addPlacementHaloMacro(230000, 100000, 330000, 300000, 5000, 1000);

  PGStripe met4_stripe;
  met4_stripe.set_layer_name("MET4");
  met4_stripe.set_width_micron(0.5);
  met4_stripe.set_pitch_micron(500.0);
  met4_stripe.set_offset_micron(74.75);
  FPDM.getConfig().pg_stripe_list.push_back(met4_stripe);

  PGStripe met5_stripe;
  met5_stripe.set_layer_name("MET5");
  met5_stripe.set_width_micron(0.5);
  met5_stripe.set_pitch_micron(500.0);
  met5_stripe.set_offset_micron(74.75);
  FPDM.getConfig().pg_stripe_list.push_back(met5_stripe);

  addConnect("MET1", "MET4");
  addConnect("MET4", "MET5");
  addLine("VDD", "MET1", PGSegmentType::kFollowPin, 205000, 120000, 225000, 120000, 160);

  FPPG.generate();

  bool passed = true;
  passed = check(hasVerticalSegmentSpanning("VDD", "MET4", 215000, 120000, 150000), "Isolated gap rail must receive a repair stripe") && passed;
  passed = check(hasVia("VDD", "MET1", "MET4", 215000, 120000), "Repair stripe must connect to the isolated rail") && passed;
  passed = check(hasVia("VDD", "MET4", "MET5", 215000, 150000), "Repair stripe must connect to the top stripe") && passed;
  return passed;
}

PlanarRect initNarrowGapRailFixture(const std::string& directory, int32_t channel_width, bool reverse_net_order)
{
  initPlacementHaloFixture(directory);
  if (reverse_net_order) {
    auto& connections = FPDM.getConfig().pg_connect_list;
    std::reverse(connections.begin(), connections.end());
  }
  for (RoutingLayer& layer : FPDM.getDatabase().get_routing_layer_list()) {
    if (layer.get_name() == "MET4") {
      layer.set_spacing(100);
    }
  }

  const PlanarRect channel(20000, 10000, 20000 + channel_width, 16000);
  addPlacementHaloMacro(10000, 5000, channel.get_ll_x() - 1000, 30000, 1000, 100);
  addPlacementHaloMacro(channel.get_ur_x() + 1000, 5000, channel.get_ur_x() + 10000, 30000, 1000, 100);
  for (std::string layer : {"MET4", "MET5"}) {
    PGStripe stripe;
    stripe.set_layer_name(layer);
    stripe.set_width_micron(0.5);
    // Suppress regular stripes and keep the channel outside core-edge repair bands.
    stripe.set_pitch_micron(10.0);
    stripe.set_offset_micron(500.0);
    FPDM.getConfig().pg_stripe_list.push_back(stripe);
  }
  addConnect("MET1", "MET4");
  addConnect("MET4", "MET5");

  for (int32_t rail_idx = 0; rail_idx < 4; ++rail_idx) {
    const int32_t y = channel.get_ll_y() + 2000 * rail_idx;
    addLine(rail_idx % 2 == 0 ? "VDD" : "VSS", "MET1", PGSegmentType::kFollowPin, channel.get_ll_x(), y, channel.get_ur_x(), y, 160);
  }
  // Remote trunks establish MET5 as the supply layer without covering any channel rail.
  addLine("VSS", "MET4", PGSegmentType::kStripe, 8000, 0, 8000, 400000, 1000);
  for (std::string net : {"VDD", "VSS"}) {
    const int32_t x = net == "VDD" ? 4000 : 6000;
    const int32_t supply_y = channel.get_ur_y() + (net == "VDD" ? 4000 : 8000);
    addLine(net, "MET4", PGSegmentType::kStripe, x, 0, x, 400000, 1000);
    addLine(net, "MET5", PGSegmentType::kStripe, 0, supply_y, 400000, supply_y, 1000);
    FPDM.getDatabase().get_pg_segment_list().back().set_generated(true);
  }
  return channel;
}

bool checkNarrowGapRailRepair(const std::string& directory, int32_t channel_width, bool reverse_net_order, bool occupied = false)
{
  const PlanarRect channel = initNarrowGapRailFixture(directory, channel_width, reverse_net_order);
  if (occupied) {
    FPDM.getConfig().pg_stripe_list.front().set_offset_micron(5.25);
  }
  const std::string scenario = std::to_string(channel_width) + " DBU channel, " + (reverse_net_order ? "VSS first: " : "VDD first: ");
  try {
    FPPG.generate();
  } catch (const std::runtime_error& error) {
    return check(false, scenario + "Joint rail repair must succeed: " + error.what());
  }

  bool passed = true;
  std::map<std::string, const PGSegment*> repairs;
  int32_t rail_count = 0;
  for (const PGSegment& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_type() == PGSegmentType::kFollowPin) {
      ++rail_count;
    }
    if (segment.get_type() != PGSegmentType::kStripe || segment.get_layer_name() != "MET4" || segment.get_ur_x() <= channel.get_ll_x()
        || segment.get_ll_x() >= channel.get_ur_x()) {
      continue;
    }
    passed = check(segment.is_vertical() && segment.get_width() == 1000, scenario + "Repair stripes must retain their configured width") && passed;
    passed
        = check(segment.get_start_x() - segment.get_width() / 2 >= channel.get_ll_x() && segment.get_start_x() + segment.get_width() / 2 <= channel.get_ur_x(),
                scenario + "Repair stripes must stay between both placement halos")
          && passed;
    passed = check(repairs.emplace(segment.get_net_name(), &segment).second, scenario + "Each net needs only one grouped repair stripe") && passed;
  }
  passed = check(rail_count == 4, scenario + "Repair must preserve all four alternating rails") && passed;
  if (!check(repairs.size() == 2 && repairs.contains("VDD") && repairs.contains("VSS"), scenario + "Both nets must receive repair stripes")) {
    return false;
  }

  const PGSegment& power = *repairs.at("VDD");
  const PGSegment& ground = *repairs.at("VSS");
  if (occupied) {
    passed = check(ground.get_start_x() == 20800, scenario + "The generated VSS trunk should move only 200 DBU to free a lane") && passed;
  }
  const int32_t spacing = std::abs(power.get_start_x() - ground.get_start_x()) - (power.get_width() + ground.get_width()) / 2;
  passed = check(spacing >= 100, scenario + "Opposite-net repair stripes must keep MET4 spacing") && passed;
  if (channel_width == 2100) {
    passed = check(spacing == 100, scenario + "Exact-fit repair must use the available width without relaxing spacing") && passed;
  }

  for (int32_t rail_idx = 0; rail_idx < 4; ++rail_idx) {
    const std::string net = rail_idx % 2 == 0 ? "VDD" : "VSS";
    const int32_t y = channel.get_ll_y() + 2000 * rail_idx;
    const PGSegment& repair = *repairs.at(net);
    bool rail_present = false;
    for (const PGSegment& segment : FPDM.getDatabase().get_pg_segment_list()) {
      if (segment.get_type() == PGSegmentType::kFollowPin && segment.get_net_name() == net && segment.get_layer_name() == "MET1" && segment.is_horizontal()
          && segment.get_start_y() == y && segment.get_width() == 160) {
        rail_present = true;
      }
    }
    passed = check(rail_present, scenario + "Every original rail must survive with its net, layer and width intact") && passed;
    passed = check(std::min(repair.get_start_y(), repair.get_end_y()) <= y - 80 && std::max(repair.get_start_y(), repair.get_end_y()) >= y + 80,
                   scenario + "Each repair stripe must span both same-net rails")
             && passed;
    passed = check(hasVia(net, "MET1", "MET4", repair.get_start_x(), y), scenario + "Every rail must have a same-net repair via") && passed;
  }
  for (std::string net : {"VDD", "VSS"}) {
    const int32_t supply_y = channel.get_ur_y() + (net == "VDD" ? 4000 : 8000);
    passed = check(hasVia(net, "MET4", "MET5", repairs.at(net)->get_start_x(), supply_y), scenario + "Each repair stripe must connect to its MET5 supply")
             && passed;
  }
  return passed;
}

bool testNarrowGapRailRepair(const std::string& directory)
{
  bool passed = true;
  for (bool reverse_net_order : {false, true}) {
    passed = checkNarrowGapRailRepair(directory, 2200, reverse_net_order) && passed;
    passed = checkNarrowGapRailRepair(directory, 2400, reverse_net_order, true) && passed;
  }
  return passed;
}

bool testExactFitGapRailRepair(const std::string& directory)
{
  bool passed = true;
  for (bool reverse_net_order : {false, true}) {
    passed = checkNarrowGapRailRepair(directory, 2100, reverse_net_order) && passed;
  }
  return passed;
}

bool testTooNarrowGapRailRepair(const std::string& directory)
{
  bool passed = true;
  for (bool reverse_net_order : {false, true}) {
    for (bool fixed_trunk : {false, true}) {
      initNarrowGapRailFixture(directory, fixed_trunk ? 2400 : 2000, reverse_net_order);
      if (fixed_trunk) {
        addLine("VSS", "MET4", PGSegmentType::kStripe, 21000, 0, 21000, 400000, 1000);
      }
      bool rejected = false;
      try {
        FPPG.generate();
      } catch (const std::runtime_error& error) {
        rejected = std::string(error.what()).find("without a physical connection") != std::string::npos;
      }
      passed = check(rejected && (!fixed_trunk || hasVia("VSS", "MET1", "MET4", 21000, 12000)),
                     "An infeasible channel must fail without moving fixed stripes or relaxing width and spacing")
               && passed;
    }
  }
  return passed;
}

bool testRepairClearanceBoundary(const std::string& directory)
{
  initRepairReviewFixture(directory);
  addLine("VDD", "MET1", PGSegmentType::kFollowPin, 20000, 10000, 24000, 10000, 160);
  for (int32_t x : {20400, 22600}) {
    addLine("VSS", "MET4", PGSegmentType::kStripe, x, 0, x, 40000, 1000);
  }
  addLine("VDD", "MET5", PGSegmentType::kStripe, 0, 20000, 400000, 20000, 1000);
  addLine("VSS", "MET5", PGSegmentType::kStripe, 0, 24000, 400000, 24000, 1000);
  try {
    FPPG.generate();
  } catch (const std::runtime_error& error) {
    return check(false, std::string("The unique legal repair slot at x=21500 must be considered: ") + error.what());
  }

  bool passed = true;
  int32_t repair_count = 0;
  for (const PGSegment& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_type() != PGSegmentType::kStripe || segment.get_net_name() != "VDD" || segment.get_layer_name() != "MET4") {
      continue;
    }
    ++repair_count;
    passed = check(segment.is_vertical() && segment.get_start_x() == 21500 && segment.get_width() == 1000,
                   "Repair must use the only spacing-legal position, even though it is not on the 400 DBU track grid")
             && passed;
  }
  passed = check(repair_count == 1, "A single rail needs exactly one full-width repair in the clearance slot") && passed;
  passed = check(hasVia("VDD", "MET1", "MET4", 21500, 10000), "The clearance-slot repair must connect to its rail") && passed;
  passed = check(hasVia("VDD", "MET4", "MET5", 21500, 20000), "The clearance-slot repair must connect to its supply") && passed;
  return passed;
}

bool testFloatingRailInMacroGap(const std::string& directory)
{
  initFloatingRailFixture(directory, 160);
  addLine("VDD", "MET4", PGSegmentType::kStripe, 42000, 38000, 42000, 42000, 1000);
  // A 1000-wide strap requires 100 clearance on both sides of the slot.
  addPlacementHaloMacro(20000, 46000, 42630, 50000, 0, 0);
  addPlacementHaloMacro(43690, 46000, 55000, 50000, 0, 0);
  try {
    FPPG.generate();
    return check(false, "A gap narrower than the repair wire plus both spacings must be rejected");
  } catch (const std::runtime_error& error) {
    if (std::string(error.what()).find("without a physical connection") == std::string::npos) {
      throw;
    }
  }
  initFloatingRailFixture(directory, 160);
  addLine("VDD", "MET4", PGSegmentType::kStripe, 42000, 38000, 42000, 42000, 1000);
  addPlacementHaloMacro(20000, 46000, 42530, 50000, 0, 0);
  addPlacementHaloMacro(43790, 46000, 55000, 50000, 0, 0);
  FPPG.generate();
  for (int32_t center = 43130; center <= 43190; center += 10) {
    if (hasVia("VDD", "MET1", "MET4", center, 40000) && hasVia("VDD", "MET4", "MET5", center, 60000)) {
      return true;
    }
  }
  return check(false, "A rail on a floating stripe must reach supply through the off-track macro gap");
}

bool testBlockedRepairGroupSplit(const std::string& directory)
{
  initRepairReviewFixture(directory);
  addLine("VDD", "MET1", PGSegmentType::kFollowPin, 20000, 10000, 23000, 10000, 160);
  addLine("VDD", "MET1", PGSegmentType::kFollowPin, 20600, 14000, 23600, 14000, 160);
  addLine("VSS", "MET4", PGSegmentType::kStripe, 21800, 0, 21800, 40000, 1000);
  addLine("VDD", "MET5", PGSegmentType::kStripe, 0, 20000, 400000, 20000, 1000);
  addLine("VSS", "MET5", PGSegmentType::kStripe, 0, 24000, 400000, 24000, 1000);
  try {
    FPPG.generate();
  } catch (const std::runtime_error& error) {
    return check(false, std::string("A blocked common corridor must fall back to separate rail repairs: ") + error.what());
  }

  bool passed = true;
  const PGSegment* left_repair = nullptr;
  const PGSegment* right_repair = nullptr;
  int32_t repair_count = 0;
  int32_t rail_count = 0;
  for (const PGSegment& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_type() == PGSegmentType::kFollowPin) {
      ++rail_count;
      passed = check(segment.get_net_name() == "VDD" && segment.get_layer_name() == "MET1" && segment.get_width() == 160,
                     "Splitting a repair group must preserve both original rails")
               && passed;
    }
    if (segment.get_type() != PGSegmentType::kStripe || segment.get_net_name() != "VDD" || segment.get_layer_name() != "MET4") {
      continue;
    }
    ++repair_count;
    const int32_t x = segment.get_start_x();
    passed = check(segment.is_vertical() && segment.get_width() == 1000 && std::abs(x - 21800) >= 1100,
                   "Split repairs must retain their width and clearance from the opposite-net stripe")
             && passed;
    if (20500 <= x && x <= 20700) {
      left_repair = &segment;
    } else if (22900 <= x && x <= 23100) {
      right_repair = &segment;
    }
  }
  passed = check(rail_count == 2, "Both rails must survive a blocked-group split") && passed;
  if (!check(repair_count == 2 && left_repair != nullptr && right_repair != nullptr, "The disjoint legal windows must receive separate full-width repairs")) {
    return false;
  }
  const std::array<std::pair<const PGSegment*, int32_t>, 2> repairs{{{left_repair, 10000}, {right_repair, 14000}}};
  for (const auto& [repair, y] : repairs) {
    passed = check(std::min(repair->get_start_y(), repair->get_end_y()) <= y - 80 && std::max(repair->get_start_y(), repair->get_end_y()) >= y + 80,
                   "Each split repair must span its original rail")
             && passed;
    passed = check(hasVia("VDD", "MET1", "MET4", repair->get_start_x(), y), "Each original rail must have its own repair via") && passed;
    passed = check(hasVia("VDD", "MET4", "MET5", repair->get_start_x(), 20000), "Each split repair must reach the supply mesh") && passed;
  }
  return passed;
}

bool testSplitRepairCandidateInheritance(const std::string& directory)
{
  initRepairReviewFixture(directory);
  addLine("VDD", "MET1", PGSegmentType::kFollowPin, 20000, 10000, 24000, 10000, 160);
  addLine("VDD", "MET1", PGSegmentType::kFollowPin, 20700, 14000, 23700, 14000, 160);
  // The distant group forces both VDD groups in the shared conflict component to split.
  addLine("VDD", "MET1", PGSegmentType::kFollowPin, 19000, 90000, 21900, 90000, 160);
  addLine("VDD", "MET1", PGSegmentType::kFollowPin, 20500, 94000, 22700, 94000, 160);
  addLine("VSS", "MET1", PGSegmentType::kFollowPin, 20600, 18000, 21600, 18000, 160);
  addLine("VSS", "MET1", PGSegmentType::kFollowPin, 22800, 22000, 23800, 22000, 160);
  const std::vector<PGSegment> original_rails = FPDM.getDatabase().get_pg_segment_list();
  addLine("VDD", "MET5", PGSegmentType::kStripe, 0, 150000, 400000, 150000, 1000);
  addLine("VSS", "MET5", PGSegmentType::kStripe, 0, 154000, 400000, 154000, 1000);
  try {
    FPPG.generate();
  } catch (const std::runtime_error& error) {
    return check(false, std::string("Splitting a failed component must retain the parent repair position at x=22200: ") + error.what());
  }

  bool passed = true;
  int32_t rail_count = 0;
  std::vector<const PGSegment*> repairs;
  for (const PGSegment& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_type() == PGSegmentType::kFollowPin) {
      ++rail_count;
      passed = check(segment.get_layer_name() == "MET1" && segment.get_width() == 160, "Candidate inheritance must preserve the original rail layer and width")
               && passed;
    }
    if (segment.get_type() != PGSegmentType::kStripe || segment.get_layer_name() != "MET4") {
      continue;
    }
    repairs.push_back(&segment);
    passed = check(segment.is_vertical() && segment.get_width() == 1000 && segment.get_start_x() % 10 == 0,
                   "Inherited repair candidates must retain full width and manufacturing-grid alignment")
             && passed;
    const int32_t supply_y = segment.get_net_name() == "VDD" ? 150000 : 154000;
    passed = check(hasVia(segment.get_net_name(), "MET4", "MET5", segment.get_start_x(), supply_y), "Every split repair must connect to its own top supply")
             && passed;
  }
  passed = check(rail_count == 6, "Candidate inheritance must preserve all six rails") && passed;
  for (const PGSegment& rail : original_rails) {
    bool connected = false;
    for (const PGSegment* repair : repairs) {
      const int32_t x = repair->get_start_x();
      const int32_t y = rail.get_start_y();
      if (repair->get_net_name() == rail.get_net_name() && rail.get_start_x() <= x - repair->get_width() / 2 && x + repair->get_width() / 2 <= rail.get_end_x()
          && std::min(repair->get_start_y(), repair->get_end_y()) <= y - rail.get_width() / 2
          && std::max(repair->get_start_y(), repair->get_end_y()) >= y + rail.get_width() / 2 && hasVia(rail.get_net_name(), "MET1", "MET4", x, y)) {
        connected = true;
      }
    }
    passed = check(connected, "Every original rail must receive a full-width, physically connected repair after splitting") && passed;
  }
  for (int32_t y : {10000, 14000}) {
    passed = check(hasVia("VDD", "MET1", "MET4", 22200, y), "Both initial VDD rails must retain the inherited parent candidate at x=22200") && passed;
  }
  passed = check(hasVia("VSS", "MET1", "MET4", 21100, 18000) && hasVia("VSS", "MET1", "MET4", 23300, 22000),
                 "The narrow VSS rails must keep their forced repair positions")
           && passed;
  for (size_t first = 0; first < repairs.size(); ++first) {
    for (size_t second = first + 1; second < repairs.size(); ++second) {
      const PGSegment& a = *repairs[first];
      const PGSegment& b = *repairs[second];
      if (a.get_net_name() == b.get_net_name() || std::max(a.get_ll_y(), b.get_ll_y()) >= std::min(a.get_ur_y(), b.get_ur_y())) {
        continue;
      }
      passed = check(std::abs(a.get_start_x() - b.get_start_x()) - (a.get_width() + b.get_width()) / 2 >= 100,
                     "Inherited candidates must preserve spacing between all overlapping opposite-net repairs")
               && passed;
    }
  }
  return passed;
}

bool testRepeatedRepairTopStripes(const std::string& directory)
{
  bool passed = true;
  for (bool reverse_supply_order : {false, true}) {
    initRepairReviewFixture(directory);
    for (int32_t y : {10000, 30000}) {
      addLine("VDD", "MET1", PGSegmentType::kFollowPin, 20000, y, 24000, y, 160);
    }
    addLine("VSS", "MET4", PGSegmentType::kStripe, 6000, 0, 6000, 40000, 1000);
    addLine("VSS", "MET5", PGSegmentType::kStripe, 0, 24000, 400000, 24000, 1000);
    std::vector<int32_t> supply_y_list{20000, 12000, 28000, 20000, 8000, 32000};
    if (reverse_supply_order) {
      std::reverse(supply_y_list.begin(), supply_y_list.end());
    }
    for (int32_t y : supply_y_list) {
      addLine("VDD", "MET5", PGSegmentType::kStripe, 0, y, 400000, y, 1000);
    }
    try {
      FPPG.generate();
    } catch (const std::runtime_error& error) {
      passed = check(false, std::string("Repeated top supplies must allow one grouped repair: ") + error.what()) && passed;
      continue;
    }

    int32_t repair_count = 0;
    int32_t top_via_count = 0;
    for (const PGSegment& segment : FPDM.getDatabase().get_pg_segment_list()) {
      if (segment.get_net_name() != "VDD") {
        continue;
      }
      if (segment.get_type() == PGSegmentType::kStripe && segment.get_layer_name() == "MET4") {
        ++repair_count;
        passed = check(segment.is_vertical() && segment.get_start_x() == 22000 && segment.get_width() == 1000 && segment.get_start_y() == 9920
                           && segment.get_end_y() == 30080,
                       "In-span supplies must share a centered repair without a dominated extension beyond the rails")
                 && passed;
      }
      if (segment.get_type() == PGSegmentType::kVia && segment.get_bottom_layer_name() == "MET4" && segment.get_top_layer_name() == "MET5") {
        ++top_via_count;
      }
    }
    passed = check(repair_count == 1, "Repeated or farther supplies must not emit duplicate same-X repairs") && passed;
    passed = check(top_via_count == 3, "Repeated top stripes must produce one via per distinct in-span crossing") && passed;
    for (int32_t y : {10000, 30000}) {
      passed = check(hasVia("VDD", "MET1", "MET4", 22000, y), "The shared repair must connect both grouped rails") && passed;
    }
    for (int32_t y : {12000, 20000, 28000}) {
      passed = check(hasVia("VDD", "MET4", "MET5", 22000, y), "The shared repair must connect every in-span supply") && passed;
    }
    for (int32_t y : {8000, 32000}) {
      passed = check(!hasVia("VDD", "MET4", "MET5", 22000, y), "A redundant farther supply must not lengthen the repair") && passed;
    }
  }
  return passed;
}

bool testUncoveredEdgeStripe(const std::string& directory, int32_t rail_end = 800, bool floating = false)
{
  initPlacementHaloFixture(directory);
  Row row;
  row.set_rect(100, 10000, rail_end, 11000);
  row.set_y(10000);
  row.set_orient(PlacementOrientation::kN);
  FPDM.getDatabase().get_row_list().push_back(row);
  PGRail rail;
  rail.set_layer_name("MET1");
  rail.set_width_micron(0.08);
  FPDM.getConfig().pg_rail_list.push_back(rail);
  PGStripe met4_stripe;
  met4_stripe.set_layer_name("MET4");
  met4_stripe.set_width_micron(0.5);
  met4_stripe.set_pitch_micron(8.0);
  met4_stripe.set_offset_micron(0.5);
  FPDM.getConfig().pg_stripe_list.push_back(met4_stripe);
  addConnect("MET1", "MET4");
  addConnect("MET4", "MET5");

  if (floating) {
    addLine("VSS", "MET4", PGSegmentType::kStripe, 3000, 9700, 3000, 10300, 600);
  }
  addLine("VDD", "MET1", PGSegmentType::kFollowPin, 0, 11000, 400000, 11000, 160);
  addLine("VDD", "MET5", PGSegmentType::kStripe, 0, 20000, 400000, 20000, 1000);
  addLine("VSS", "MET5", PGSegmentType::kStripe, 0, 11000, 400000, 11000, 1000);
  FPPG.generate();

  bool passed = check(hasVerticalSegmentSpanning("VSS", "MET4", 500, 0, 400000), "Uncovered VSS rail must receive a core-edge stripe");
  passed = check(hasVerticalSegmentSpanning("VSS", "MET4", 9500, 0, 400000), "Existing VSS mesh stripe must remain") && passed;
  passed = check(!hasVerticalSegmentSpanning("VDD", "MET4", 500, 0, 400000), "Covered VDD edge must not receive another stripe") && passed;
  passed = check(hasVia("VSS", "MET1", "MET4", (100 + std::min(rail_end, 1000)) / 2, 10000), "VSS edge stripe must connect at the rail overlap") && passed;
  passed = check(hasVia("VSS", "MET4", "MET5", 500, 11000), "VSS edge stripe must connect to the VSS mesh") && passed;
  for (PGSegment& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_type() == PGSegmentType::kFollowPin) {
      passed = check(segment.get_width() == 160, "Core-edge repair must preserve follow-pin width") && passed;
    }
  }
  return passed;
}

bool testTechnologyEdgeStripe(const std::string& directory)
{
  idb::IdbLefService* previous_lef = dmInst->get_idb_lef_service();
  idb::IdbDefService* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();
  lef.get_layout()->set_manufacture_grid(1);
  for (int32_t layer_idx = 1; layer_idx < 5; layer_idx++) {
    addIDBViaRule(lef, "MET" + std::to_string(layer_idx), "VIA" + std::to_string(layer_idx), "MET" + std::to_string(layer_idx + 1));
  }

  bool passed = testUncoveredEdgeStripe(directory);
  for (PGSegment& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_type() != PGSegmentType::kVia) {
      continue;
    }
    int32_t expected_size = segment.get_bottom_layer_name() == "MET1" ? 3 : 1;
    passed = check(static_cast<int32_t>(FPI.getPGViaStack(segment).size()) == expected_size,
                   "Core-edge repair must retain the complete via stack from rail to mesh")
             && passed;
    if (segment.get_bottom_layer_name() == "MET1") {
      passed = check(segment.get_via_height() == 160, "Core-edge repair must fit the rail height through all three lower vias") && passed;
    }
  }
  passed = checkNarrowGapRailRepair(directory, 2200, false) && passed;

  // Neither the center nor either extreme is clean. Only the interior
  // window between two boundary obstructions accepts a small stack.
  initFloatingRailFixture(directory, 160);
  FPI.resetPGViaAdjustment();
  addLayer("MET2", 2, Direction::kVertical);
  addLayer("MET3", 3, Direction::kHorizontal);
  auto& db = FPDM.getDatabase();
  const PlanarRect rail(40000, 39920, 48000, 40080);
  const PlanarRect stripe(43500, 30000, 44500, 60000);
  PGGeometryIndex metal(1000);
  metal.add("MET1", {43500, 39920, 43600, 40080}, -1);
  metal.add("MET1", {43850, 39920, 44500, 40080}, -1);
  PGCutGeometryIndex cuts(db);
  const auto landing = legalLayerCrossing("MET1", rail, "MET4", stripe, {43500, 39920, 44500, 40080}, 10, true, cuts, 0, [&](PGSegment& via) {
    const auto shapes = FPI.getPGViaShapes(via);
    return !shapes.empty() && std::ranges::all_of(shapes, [&](const auto& shape) {
      return metal.clear(shape.get_layer_name(), shape, 0, 0);
    });
  }, &metal);
  passed = check(landing && landing->x > 43600 && landing->x < 43850, "Followpin retries must find an interior metal-clear landing") && passed;

  // The center X of this rail is 44000. A DEF blockage covers the entire
  // centered crossing on either the rail stack or the supply transition.
  for (const std::string layer : {"", "VIA3", "VIA4", "MET2", "MET4", "PORT"}) {
    initFloatingRailFixture(directory, 160);
    FPI.resetPGViaAdjustment();
    auto* blockages = def.get_design()->get_blockage_list();
    if (layer == "PORT") {
      auto& pin = FPDM.getDatabase().get_io_pin_list().emplace_back();
      pin.set_name("DATA_IN");
      pin.set_placed(true);
      auto& port = pin.get_port_list().emplace_back();
      port.set_layer_name("MET4");
      port.set_rect(43450, 49000, 44550, 51000);
    } else if (!layer.empty()) {
      const int32_t y = layer == "VIA4" ? 60000 : layer == "MET4" ? 50000 : 40000;
      auto* blockage = blockages->add_blockage_routing(layer);
      blockage->set_layer(lef.get_layout()->get_layers()->find_layer(layer));
      blockage->add_rect(43450, y - 600, 44550, y + 600);
    }
    FPPG.generate();
    int32_t repair_x = -1;
    bool rail_via = false, supply_via = false;
    for (const auto& segment : FPDM.getDatabase().get_pg_segment_list()) {
      if (segment.is_rail_repair())
        repair_x = segment.get_start_x();
      if (segment.get_type() == PGSegmentType::kVia && segment.get_start_x() >= 40000 && segment.get_start_x() <= 48000) {
        rail_via |= segment.get_bottom_layer_name() == "MET1" && segment.get_start_y() == 40000;
        supply_via |= segment.get_top_layer_name() == "MET5" && segment.get_start_y() == 60000;
      }
    }
    passed = check(repair_x >= 40500 && repair_x <= 47500 && (repair_x == 44000) == layer.empty() && rail_via && supply_via,
                   "Rail repair must clear blocked metal, intermediate enclosures and cuts at both landings")
             && passed;
    blockages->clearRoutingBlockage();
  }

  FPInterface::destroyInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

bool testDedicatedConnectivityValidation(const std::string& directory)
{
  // Verify same-layer PAD + macro dedicated net still inserts a cross-layer via
  // so both dedicated validation and iLVS PDNChecker supply-reference pass.
  idb::IdbLefService* previous_lef = dmInst->get_idb_lef_service();
  idb::IdbDefService* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();
  lef.get_layout()->set_manufacture_grid(5);
  addIDBViaRule(lef, "MET1", "VIA1", "MET4");
  addIDBViaRule(lef, "MET4", "VIA4", "MET5");

  initFixture(directory);
  auto& db = FPDM.getDatabase();
  auto& cfg = FPDM.getConfig();
  db.set_micron_dbu(1000);
  db.set_manufacture_grid(5);
  db.get_routing_layer_list().clear();
  db.get_routing_layer_name_to_idx_map().clear();
  addLayer("MET1", 1, Direction::kHorizontal);
  addLayer("MET4", 7, Direction::kVertical);
  addLayer("MET5", 9, Direction::kHorizontal);
  for (auto& l : db.get_routing_layer_list()) {
    l.set_min_width(100);
    l.set_spacing(100);
    l.set_max_width(10000);
  }
  db.get_die().set_rect(0, 0, 120000, 120000);
  db.get_core().set_rect(25000, 25000, 95000, 95000);
  cfg.core_power_net = "VDD";
  cfg.core_ground_net = "VSS";
  cfg.macro_routing_halo = 2.0;
  cfg.pg_connect_list.clear();
  for (const auto& [net, pin, pwr] :
       {std::tuple{"VDD", "VDD", true}, std::tuple{"VSS", "VSS", false}, std::tuple{"ANA_VDD", "ANA_VDD", true}}) {
    PGGlobalConnect gc;
    gc.set_net_name(net);
    gc.set_pin_name(pin);
    gc.set_net_type(pwr ? PGNetType::kPower : PGNetType::kGround);
    cfg.pg_connect_list.push_back(gc);
  }
  addLine("VDD", "MET1", PGSegmentType::kFollowPin, 25000, 80000, 95000, 80000, 400);
  addLine("VSS", "MET1", PGSegmentType::kFollowPin, 25000, 86000, 95000, 86000, 400);
  addLine("VDD", "MET4", PGSegmentType::kStripe, 30000, 25000, 30000, 95000, 1000);
  addLine("VSS", "MET4", PGSegmentType::kStripe, 38000, 25000, 38000, 95000, 1000);
  addLine("VDD", "MET5", PGSegmentType::kStripe, 25000, 80000, 95000, 80000, 1000);
  addLine("VSS", "MET5", PGSegmentType::kStripe, 25000, 86000, 95000, 86000, 1000);
  addConnect("MET1", "MET4");
  addConnect("MET4", "MET5");

  CellMaster pad_m;
  pad_m.set_name("ANA_PAD");
  pad_m.set_width(12000);
  pad_m.set_height(10000);
  pad_m.set_pad(true);
  pad_m.get_pg_pin_types()["AVDDI"] = PGNetType::kPower;
  InstancePinShape pbar;
  pbar.set_pin_name("AVDDI");
  pbar.set_layer_name("MET4");
  pbar.set_rect(1000, 8000, 11000, 10000);
  pad_m.get_pg_pin_shapes().push_back(pbar);
  db.get_cell_master_map()["ANA_PAD"] = pad_m;

  CellMaster mac_m;
  mac_m.set_name("ANA_MAC");
  mac_m.set_width(20000);
  mac_m.set_height(20000);
  mac_m.set_block(true);
  mac_m.get_pg_pin_types()["ANA_VDD"] = PGNetType::kPower;
  InstancePinShape mpin;
  mpin.set_pin_name("ANA_VDD");
  mpin.set_layer_name("MET4");
  mpin.set_rect(8000, 0, 12000, 6000);
  mac_m.get_pg_pin_shapes().push_back(mpin);
  db.get_cell_master_map()["ANA_MAC"] = mac_m;

  Instance pad;
  pad.set_name("u_ana_pad");
  pad.set_master_name("ANA_PAD");
  pad.set_coord(50000, 0);
  pad.set_width(12000);
  pad.set_height(10000);
  pad.set_bounding_rect(50000, 0, 62000, 10000);
  pad.set_orient(PlacementOrientation::kN);
  pad.set_placed(true);
  db.get_instance_name_to_idx_map()["u_ana_pad"] = static_cast<int32_t>(db.get_instance_list().size());
  db.get_instance_list().push_back(pad);

  Instance mac;
  mac.set_name("u_ana_mac");
  mac.set_master_name("ANA_MAC");
  mac.set_macro(true);
  mac.set_coord(50000, 35000);
  mac.set_width(20000);
  mac.set_height(20000);
  mac.set_bounding_rect(50000, 35000, 70000, 55000);
  mac.get_routing_halo_rect().set_rect(48000, 33000, 72000, 57000);
  mac.set_orient(PlacementOrientation::kN);
  mac.set_placed(true);
  db.get_instance_name_to_idx_map()["u_ana_mac"] = static_cast<int32_t>(db.get_instance_list().size());
  db.get_instance_list().push_back(mac);

  Net ana_net;
  ana_net.set_name("ANA_VDD");
  ana_net.set_pdn(true);
  ana_net.set_power(true);
  NetPin np;
  np.set_instance_name("u_ana_pad");
  np.set_pin_name("AVDDI");
  np.set_placed(true);
  ana_net.get_net_pin_list().push_back(np);
  ana_net.set_pin_num(1);
  db.get_net_list().push_back(ana_net);

  FPI.resetPGViaAdjustment();
  bool passed = true;
  try {
    FPPG.generate();
  } catch (const std::runtime_error& err) {
    passed = check(false, std::string("Same-layer dedicated PAD-to-macro routing must succeed with supply-ref via: ") + err.what());
  }
  int32_t ana_vias = 0;
  for (const auto& seg : db.get_pg_segment_list()) {
    if (seg.get_net_name() == "ANA_VDD" && seg.get_type() == PGSegmentType::kVia) {
      ++ana_vias;
    }
  }
  passed = check(ana_vias >= 2, "Same-layer dedicated route must transition across layers via VIA4 to satisfy iLVS supply-reference") && passed;

  // Two recessed terminals share the pad. Each has one cut-blocked port.
  std::erase_if(db.get_pg_segment_list(), [](const auto& seg) { return seg.get_generated(); });
  auto& master = db.get_cell_master_map().at(mac.get_master_name());
  master.get_pg_pin_shapes().front().set_rect(2000, 6000, 6000, 10000);
  mpin.set_port_idx(1);
  mpin.set_rect(10000, 6000, 14000, 10000);
  master.get_pg_pin_shapes().push_back(mpin);
  auto& guard = master.get_obstruction_shapes().emplace_back();
  guard.set_layer_name("MET4");
  guard.set_rect(0, 0, 20000, 20000);
  auto& blocked = master.get_cut_obstruction_shapes().emplace_back();
  blocked.set_layer_name("VIA4");
  blocked.set_rect(0, 0, 8000, 20000);
  mac.set_name("z_second_macro");
  mac.set_coord(74000, 35000);
  mac.set_bounding_rect(74000, 35000, 94000, 55000);
  mac.get_routing_halo_rect().set_rect(72000, 33000, 96000, 57000);
  db.get_instance_name_to_idx_map()[mac.get_name()] = static_cast<int32_t>(db.get_instance_list().size());
  db.get_instance_list().push_back(mac);
  FPI.resetPGViaAdjustment();
  try {
    FPPG.generate();
    for (int32_t x : {62000, 86000}) {
      passed = check(hasVia("ANA_VDD", "MET4", "MET5", x, 43000),
                     "Each macro must escape through the reachable recessed port on the shared supply") && passed;
    }
  } catch (const std::runtime_error& error) {
    passed = check(false, std::string("Shared supply must reach both recessed terminals: ") + error.what());
  }

  // Block only the second branch after the seed route has succeeded.
  std::erase_if(db.get_pg_segment_list(), [](const auto& seg) { return seg.get_generated(); });
  auto sealed = master;
  sealed.set_name("ANALOG_MACRO");
  sealed.get_cut_obstruction_shapes().front().set_rect(0, 0, 20000, 20000);
  db.get_cell_master_map()[sealed.get_name()] = sealed;
  db.get_instance_list().back().set_master_name(sealed.get_name());
  FPI.resetPGViaAdjustment();
  bool failed = false;
  try {
    FPPG.generate();
  } catch (const std::runtime_error& error) {
    failed = std::string(error.what()).find("Dedicated PG routing failed") != std::string::npos;
  }
  passed = check(failed && std::ranges::none_of(db.get_pg_segment_list(), [](const auto& seg) { return seg.get_net_name() == "ANA_VDD"; }),
                 "Failure of the second branch must roll back the whole shared supply") && passed;

  FPInterface::destroyInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

bool testPruneUnmatchedScopedPGNets(const std::string& directory)
{
  initRepairReviewFixture(directory);
  auto& cfg = FPDM.getConfig();
  cfg.core_power_net = "VDD";
  cfg.core_ground_net = "VSS";
  PGGlobalConnect vddio;
  vddio.set_net_name("VDDIO");
  vddio.set_pin_name("VDDIO");
  vddio.set_net_type(PGNetType::kPower);
  cfg.pg_connect_list.push_back(vddio);

  PGGlobalConnect ghost_pwr;
  ghost_pwr.set_net_name("GHOST_AVDD");
  ghost_pwr.set_pin_name("AVDD");
  ghost_pwr.set_net_type(PGNetType::kPower);
  ghost_pwr.set_master_pattern("NON_EXISTENT_MACRO");
  cfg.pg_connect_list.push_back(ghost_pwr);

  PGGlobalConnect ghost_gnd;
  ghost_gnd.set_net_name("GHOST_AVSS");
  ghost_gnd.set_pin_name("AVSS");
  ghost_gnd.set_net_type(PGNetType::kGround);
  ghost_gnd.set_instance_pattern("u_missing_*");
  cfg.pg_connect_list.push_back(ghost_gnd);

  addLine("VDD", "MET4", PGSegmentType::kStripe, 6000, 0, 6000, 40000, 1000);
  addLine("VSS", "MET4", PGSegmentType::kStripe, 14000, 0, 14000, 40000, 1000);
  addLine("VDD", "MET5", PGSegmentType::kStripe, 0, 20000, 400000, 20000, 1000);
  addLine("VSS", "MET5", PGSegmentType::kStripe, 0, 28000, 400000, 28000, 1000);
  FPPG.generate();

  const auto& net_map = FPDM.getDatabase().get_pg_net_name_to_idx_map();
  bool passed = check(!net_map.contains("GHOST_AVDD") && !net_map.contains("GHOST_AVSS"),
                      "Unmatched scoped global_connect rules must be pruned from pg_net_list");
  passed = check(net_map.contains("VDD") && net_map.contains("VSS") && net_map.contains("VDDIO"),
                 "Core and global-wildcard PG nets must remain present after pruning unmatched scoped nets")
           && passed;
  return passed;
}

bool testBondPadExcludedPowerPloc(const std::string& directory)
{
  initRepairReviewFixture(directory);
  auto& db = FPDM.getDatabase();
  auto& cfg = FPDM.getConfig();
  db.set_micron_dbu(1000);
  db.get_die().set_rect(0, 0, 200000, 200000);
  db.get_core().set_rect(30000, 30000, 170000, 170000);
  cfg.core_power_net = "VDD";
  cfg.core_ground_net = "VSS";
  cfg.pg_source_mode = PGSourceMode::kIOPads;
  cfg.io_cell_bond_pad.enable = true;
  cfg.io_cell_bond_pad.exclude_instances = {"u_vss_dummy_0"};
  const std::string def_file = (std::filesystem::path(directory) / "ploc_bondpad_def.json").string();
  std::ofstream(def_file) << R"({
    "corner": {"master": "CORNER"},
    "power_groups": [{
      "name": "g",
      "min_groups_per_side": 1,
      "max_spacing_micron": 1000.0,
      "members": [
        {"role": "PAD_VDD", "master": "PAD_VDD", "pin": "VDD", "net_pattern": ["VDD"], "source": {"layer": "MET4", "anchor_um": [15.0, 10.0]}},
        {"role": "PAD_VSS", "master": "PAD_VSS", "pin": "VSS", "net_pattern": ["VSS"], "source": {"layer": "MET4", "anchor_um": [15.0, 10.0]}}
      ]
    }],
    "filler_masters": [{"master": "FILL1", "width_micron": 1.0}],
    "bond_pads": {
      "masters": {"BP_STD": {"footprints_um": [[0.0, 0.0, 30.0, 20.0]]}},
      "schemes": {"single_row": {"standard": ["BP_STD"]}},
      "hosts": {"PAD_VDD": "standard", "PAD_VSS": "standard"}
    }
  })";
  cfg.io_cell_definition_file = def_file;

  for (const auto& [mname, pin, pwr] : {std::tuple{"PAD_VDD", "VDD", true}, std::tuple{"PAD_VSS", "VSS", false}}) {
    CellMaster m;
    m.set_name(mname);
    m.set_width(30000);
    m.set_height(20000);
    m.set_pad(true);
    m.get_pg_pin_types()[pin] = pwr ? PGNetType::kPower : PGNetType::kGround;
    InstancePinShape shape;
    shape.set_pin_name(pin);
    shape.set_layer_name("MET4");
    shape.set_rect(5000, 5000, 25000, 15000);
    m.get_pg_pin_shapes().push_back(shape);
    db.get_cell_master_map()[mname] = m;
  }
  {
    CellMaster bp;
    bp.set_name("BP_STD");
    bp.set_width(30000);
    bp.set_height(20000);
    bp.set_pad(true);
    db.get_cell_master_map()["BP_STD"] = bp;
  }

  auto add_pad = [&](const std::string& name, const std::string& master, const std::string& net, const std::string& pin, int32_t x,
                     bool from_netlist = true) {
    Instance inst;
    inst.set_name(name);
    inst.set_master_name(master);
    inst.set_from_netlist(from_netlist);
    inst.set_io_cell_net_name(net);
    inst.set_io_cell_pin_name(pin);
    inst.set_coord(x, 0);
    inst.set_width(30000);
    inst.set_height(20000);
    inst.set_bounding_rect(x, 0, x + 30000, 20000);
    inst.set_orient(PlacementOrientation::kN);
    inst.set_placed(true);
    db.get_instance_name_to_idx_map()[name] = static_cast<int32_t>(db.get_instance_list().size());
    db.get_instance_list().push_back(inst);
  };
  add_pad("vdd_bottom_0", "PAD_VDD", "VDD", "VDD", 40000);
  add_pad("vss_bottom_0", "PAD_VSS", "VSS", "VSS", 80000);
  // Renamed excluded dummy VSS pad (old name in exclude_instances, no IO_BOND_* overlay).
  add_pad("vss_bottom_1", "PAD_VSS", "VSS", "VSS", 120000);
  db.get_instance_rename_map()["u_vss_dummy_0"] = "vss_bottom_1";
  // Bondpad overlays for the two bonded pads only.
  add_pad("IO_BOND_vdd_bottom_0", "BP_STD", "", "", 40000, /*from_netlist=*/false);
  add_pad("IO_BOND_vss_bottom_0", "BP_STD", "", "", 80000, /*from_netlist=*/false);

  addLine("VDD", "MET4", PGSegmentType::kStripe, 55000, 30000, 55000, 170000, 1000);
  addLine("VSS", "MET4", PGSegmentType::kStripe, 95000, 30000, 95000, 170000, 1000);
  addLine("VDD", "MET5", PGSegmentType::kStripe, 30000, 60000, 170000, 60000, 1000);
  addLine("VSS", "MET5", PGSegmentType::kStripe, 30000, 90000, 170000, 90000, 1000);
  FPPG.generate();

  std::ifstream ploc(std::filesystem::path(directory) / "power.ploc");
  std::stringstream buf;
  buf << ploc.rdbuf();
  const std::string content = buf.str();
  bool passed = check(content.find("vdd_bottom_0") != std::string::npos && content.find("vss_bottom_0") != std::string::npos,
                      "Bonded power pads must emit power.ploc supply anchors");
  passed = check(content.find("vss_bottom_1") == std::string::npos && content.find("u_vss_dummy_0") == std::string::npos,
                 "Excluded / unbonded power pad (even post-rename) must NOT emit a power.ploc supply anchor")
           && passed;
  return passed;
}

bool testDisconnectedMacroSupplyBridgeChannel(const std::string& directory)
{
  // Two bottom macros whose placement halos close the inter-macro channel for
  // regular MET4 stripes while leaving a physically clear MET4 channel between
  // their macro bodies. Horizontal MET5 stripes feed the macros via VIA4 and
  // must be bridged back into the single primary supply mesh per net.
  initPlacementHaloFixture(directory);
  auto& db = FPDM.getDatabase();
  db.set_micron_dbu(1000);
  db.set_manufacture_grid(10);
  db.get_core().set_rect(2000, 2000, 191600, 140000);
  for (RoutingLayer& layer : db.get_routing_layer_list()) {
    if (layer.get_name() == "MET4") {
      layer.set_spacing(600);
      layer.set_prefer_track_pitch(400);
      layer.set_prefer_track_offset(0);
    }
  }
  for (const char* layer : {"MET4", "MET5"}) {
    PGStripe stripe;
    stripe.set_layer_name(layer);
    stripe.set_width_micron(1.0);
    stripe.set_pitch_micron(16.0);
    stripe.set_offset_micron(0.5);
    FPDM.getConfig().pg_stripe_list.push_back(stripe);
  }
  addConnect("MET1", "MET4");
  addConnect("MET4", "MET5");
  for (int32_t y = 46000; y <= 130000; y += 3600) {
    addLine("VDD", "MET1", PGSegmentType::kFollowPin, 2000, y, 191600, y, 300);
    addLine("VSS", "MET1", PGSegmentType::kFollowPin, 2000, y + 1800, 191600, y + 1800, 300);
  }

  auto add_bottom_macro = [&](const std::string& name, int32_t llx, int32_t urx, int32_t halo) {
    Instance macro;
    macro.set_name(name);
    macro.set_macro(true);
    macro.set_placed(true);
    macro.set_bounding_rect(llx, 4000, urx, 30000);
    macro.get_placement_halo_rect().set_rect(llx - halo, 0, urx + halo, 42000);
    macro.get_routing_halo_rect().set_rect(llx, 4000, urx, 30000);
    for (const auto& [pin_name, py] : std::vector<std::pair<std::string, int32_t>>{{"VDD", 19000}, {"VSS", 11000}, {"VSS", 27000}}) {
      InstancePinShape pin;
      pin.set_pin_name(pin_name);
      pin.set_layer_name("MET4");
      pin.set_rect(llx + 2000, py - 500, urx - 2000, py + 500);
      macro.get_pin_shape_list().push_back(pin);
    }
    db.get_instance_name_to_idx_map()[name] = static_cast<int32_t>(db.get_instance_list().size());
    db.get_instance_list().push_back(macro);
  };
  add_bottom_macro("u_macro_left", 3800, 90600, 16000);
  add_bottom_macro("u_macro_right", 118200, 189800, 16000);

  bool passed = true;
  try {
    FPPG.generate();
  } catch (const std::runtime_error& error) {
    return check(false, std::string("Disconnected macro supply bridge must succeed: ") + error.what());
  }

  std::map<std::string, std::vector<const PGSegment*>> bridged_m4;
  for (const PGSegment& seg : db.get_pg_segment_list()) {
    if (seg.get_type() == PGSegmentType::kStripe && seg.get_layer_name() == "MET4" && seg.is_vertical() && seg.get_ll_y() < 30000) {
      bridged_m4[seg.get_net_name()].push_back(&seg);
    }
  }
  passed = check(bridged_m4["VDD"].size() == 1 && bridged_m4["VSS"].size() == 1,
                 "Each PG net must bridge the disconnected bottom MET5 island via one MET4 trunk in the open physical channel")
           && passed;
  if (bridged_m4["VDD"].size() == 1 && bridged_m4["VSS"].size() == 1) {
    const PGSegment* vdd = bridged_m4["VDD"].front();
    const PGSegment* vss = bridged_m4["VSS"].front();
    passed = check(vdd->get_ll_x() >= 91200 && vdd->get_ur_x() <= 117600 && vss->get_ll_x() >= 91200 && vss->get_ur_x() <= 117600,
                   "Bridged MET4 trunks must stay inside the physical macro channel with full spacing")
             && passed;
    passed = check(std::abs(vdd->get_start_x() - vss->get_start_x()) >= 1600,
                   "VDD and VSS MET4 bridge trunks must preserve full layer spacing")
             && passed;
    passed = check(hasVia("VDD", "MET4", "MET5", vdd->get_start_x(), 19000) && hasVia("VSS", "MET4", "MET5", vss->get_start_x(), 11000)
                       && hasVia("VSS", "MET4", "MET5", vss->get_start_x(), 27000),
                   "Bridged MET4 trunks must connect to every bottom macro-feeding MET5 stripe via VIA4")
             && passed;
  }
  return passed;
}

bool testDisconnectedMacroSupplyBridgeFreshChannel(const std::string& directory)
{
  // Narrower physical channel x=[100000, 106000] (6 um) where no regular 16 um-pitch
  // MET4 stripe lands (VDD at 99000/115000, VSS at 91000/107000). Fresh MET4 bridge
  // stripes must be synthesized for both VDD and VSS inside the physical channel.
  initPlacementHaloFixture(directory);
  auto& db = FPDM.getDatabase();
  db.set_micron_dbu(1000);
  db.set_manufacture_grid(10);
  db.get_core().set_rect(2000, 2000, 191600, 140000);
  for (RoutingLayer& layer : db.get_routing_layer_list()) {
    if (layer.get_name() == "MET4") {
      layer.set_spacing(600);
      layer.set_prefer_track_pitch(400);
      layer.set_prefer_track_offset(0);
    }
  }
  for (const char* layer : {"MET4", "MET5"}) {
    PGStripe stripe;
    stripe.set_layer_name(layer);
    stripe.set_width_micron(1.0);
    stripe.set_pitch_micron(16.0);
    stripe.set_offset_micron(0.5);
    FPDM.getConfig().pg_stripe_list.push_back(stripe);
  }
  addConnect("MET1", "MET4");
  addConnect("MET4", "MET5");
  for (int32_t y = 46000; y <= 130000; y += 3600) {
    addLine("VDD", "MET1", PGSegmentType::kFollowPin, 2000, y, 191600, y, 300);
    addLine("VSS", "MET1", PGSegmentType::kFollowPin, 2000, y + 1800, 191600, y + 1800, 300);
  }

  auto add_bottom_macro = [&](const std::string& name, int32_t llx, int32_t urx, int32_t halo) {
    Instance macro;
    macro.set_name(name);
    macro.set_macro(true);
    macro.set_placed(true);
    macro.set_bounding_rect(llx, 4000, urx, 30000);
    macro.get_placement_halo_rect().set_rect(llx - halo, 0, urx + halo, 42000);
    macro.get_routing_halo_rect().set_rect(llx, 4000, urx, 30000);
    for (const auto& [pin_name, py] : std::vector<std::pair<std::string, int32_t>>{{"VDD", 19000}, {"VSS", 11000}}) {
      InstancePinShape pin;
      pin.set_pin_name(pin_name);
      pin.set_layer_name("MET4");
      pin.set_rect(llx + 2000, py - 500, urx - 2000, py + 500);
      macro.get_pin_shape_list().push_back(pin);
    }
    db.get_instance_name_to_idx_map()[name] = static_cast<int32_t>(db.get_instance_list().size());
    db.get_instance_list().push_back(macro);
  };
  add_bottom_macro("u_macro_left", 3800, 100000, 10000);
  add_bottom_macro("u_macro_right", 106000, 189800, 10000);

  bool passed = true;
  try {
    FPPG.generate();
  } catch (const std::runtime_error& error) {
    return check(false, std::string("Fresh off-pitch macro supply bridge must succeed: ") + error.what());
  }

  std::map<std::string, std::vector<const PGSegment*>> bridged_m4;
  for (const PGSegment& seg : db.get_pg_segment_list()) {
    if (seg.get_type() == PGSegmentType::kStripe && seg.get_layer_name() == "MET4" && seg.is_vertical() && seg.get_ll_y() < 30000) {
      bridged_m4[seg.get_net_name()].push_back(&seg);
    }
  }
  passed = check(bridged_m4["VDD"].size() == 1 && bridged_m4["VSS"].size() == 1,
                 "Both VDD and VSS must synthesize fresh MET4 bridges inside an off-pitch physical channel")
           && passed;
  if (bridged_m4["VDD"].size() == 1 && bridged_m4["VSS"].size() == 1) {
    const PGSegment* vdd = bridged_m4["VDD"].front();
    const PGSegment* vss = bridged_m4["VSS"].front();
    passed = check(vdd->get_ll_x() >= 100600 && vdd->get_ur_x() <= 105400 && vss->get_ll_x() >= 100600 && vss->get_ur_x() <= 105400,
                   "Fresh MET4 bridge stripes must fit legally inside the narrow physical channel")
             && passed;
    passed = check(std::abs(vdd->get_start_x() - vss->get_start_x()) >= 1600,
                   "Fresh VDD and VSS MET4 bridge stripes must preserve full layer spacing")
             && passed;
    passed = check(hasVia("VDD", "MET4", "MET5", vdd->get_start_x(), 19000) && hasVia("VDD", "MET4", "MET5", vdd->get_start_x(), 51000)
                       && hasVia("VSS", "MET4", "MET5", vss->get_start_x(), 11000) && hasVia("VSS", "MET4", "MET5", vss->get_start_x(), 43000),
                   "Fresh MET4 bridge stripes must land VIA4s on both the isolated island and the primary supply mesh")
             && passed;
  }
  return passed;
}

bool testDisconnectedMacroSupplyValidationRejectsAbuttingMacros(const std::string& directory)
{
  // Negative control: a full-width macro barrier leaves zero physical channel on MET4
  // anywhere across the core, so the bottom MET5 stripe feeding the macro cannot connect
  // to the primary supply mesh. validatePGConnectivity must reject the disconnected macro terminal.
  initPlacementHaloFixture(directory);
  auto& db = FPDM.getDatabase();
  db.set_micron_dbu(1000);
  db.set_manufacture_grid(10);
  db.get_core().set_rect(2000, 2000, 191600, 140000);
  for (RoutingLayer& layer : db.get_routing_layer_list()) {
    if (layer.get_name() == "MET4") {
      layer.set_spacing(600);
      layer.set_prefer_track_pitch(400);
      layer.set_prefer_track_offset(0);
    }
  }
  for (const char* layer : {"MET4", "MET5"}) {
    PGStripe stripe;
    stripe.set_layer_name(layer);
    stripe.set_width_micron(1.0);
    stripe.set_pitch_micron(16.0);
    stripe.set_offset_micron(0.5);
    FPDM.getConfig().pg_stripe_list.push_back(stripe);
  }
  addConnect("MET1", "MET4");
  addConnect("MET4", "MET5");
  for (int32_t y = 46000; y <= 130000; y += 3600) {
    addLine("VDD", "MET1", PGSegmentType::kFollowPin, 2000, y, 191600, y, 300);
    addLine("VSS", "MET1", PGSegmentType::kFollowPin, 2000, y + 1800, 191600, y + 1800, 300);
  }

  Instance barrier;
  barrier.set_name("u_full_width_macro");
  barrier.set_macro(true);
  barrier.set_placed(true);
  barrier.set_bounding_rect(2000, 4000, 191600, 30000);
  barrier.get_placement_halo_rect().set_rect(0, 0, 193600, 42000);
  barrier.get_routing_halo_rect().set_rect(2000, 4000, 191600, 30000);
  for (const auto& [pin_name, py] : std::vector<std::pair<std::string, int32_t>>{{"VDD", 19000}, {"VSS", 11000}}) {
    InstancePinShape pin;
    pin.set_pin_name(pin_name);
    pin.set_layer_name("MET4");
    pin.set_rect(10000, py - 500, 180000, py + 500);
    barrier.get_pin_shape_list().push_back(pin);
  }
  db.get_instance_name_to_idx_map()[barrier.get_name()] = static_cast<int32_t>(db.get_instance_list().size());
  db.get_instance_list().push_back(barrier);

  bool caught = false;
  try {
    FPPG.generate();
  } catch (const std::runtime_error& error) {
    caught = std::string(error.what()).find("Unconnected macro PG terminal") != std::string::npos;
  }
  return check(caught, "validatePGConnectivity must reject a macro terminal stranded on a disconnected supply-layer island");
}

}  // namespace

bool testPDNRepair(const std::string& directory)
{
  bool passed = true;
  passed = testCutClosure(directory) && passed;
  passed = testGapRailRepair(directory) && passed;
  passed = testNarrowGapRailRepair(directory) && passed;
  passed = testExactFitGapRailRepair(directory) && passed;
  passed = testTooNarrowGapRailRepair(directory) && passed;
  passed = testRepairClearanceBoundary(directory) && passed;
  passed = testFloatingRailInMacroGap(directory) && passed;
  passed = testBlockedRepairGroupSplit(directory) && passed;
  passed = testSplitRepairCandidateInheritance(directory) && passed;
  passed = testRepeatedRepairTopStripes(directory) && passed;
  passed = testUncoveredEdgeStripe(directory) && passed;
  passed = testTechnologyEdgeStripe(directory) && passed;
  passed = testUncoveredEdgeStripe(directory, 8800, true) && passed;
  passed = testDedicatedConnectivityValidation(directory) && passed;
  passed = testPruneUnmatchedScopedPGNets(directory) && passed;
  passed = testBondPadExcludedPowerPloc(directory) && passed;
  passed = testDisconnectedMacroSupplyBridgeChannel(directory) && passed;
  passed = testDisconnectedMacroSupplyBridgeFreshChannel(directory) && passed;
  passed = testDisconnectedMacroSupplyValidationRejectsAbuttingMacros(directory) && passed;
  return passed;
}

}  // namespace ifp
