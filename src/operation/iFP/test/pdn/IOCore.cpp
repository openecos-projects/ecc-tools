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

#include <fstream>
#include <iterator>
#include <stdexcept>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "Fixtures.hpp"
#include "PDNGenerator.hpp"
#include "PGGeometry.hpp"
#include "idm.h"

namespace ifp {

namespace {

bool testIOCoreCutAvoidance(const std::string& directory)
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
  auto* via3 = dynamic_cast<idb::IdbLayerCut*>(lef.get_layout()->get_layers()->find_layer("VIA3"));
  auto* spacing = new idb::IdbLayerCutSpacing(100);
  spacing->set_has_same_net(false);
  via3->add_spacing(spacing);

  bool passed = true;
  enum class Access
  {
    kNormal,
    kDiagonal,
    kSlot,
    kEachLayer,
    kExtraContact
  };
  auto run = [&](PlacementOrientation orient, bool dual, int32_t obs_end, int32_t margin, const std::string& obstacle = "VIA3",
                 Access access = Access::kNormal) {
    initFixture(directory);
    auto& db = FPDM.getDatabase();
    const bool normal_x = orient == PlacementOrientation::kN || orient == PlacementOrientation::kS;
    const bool forward = orient == PlacementOrientation::kN || orient == PlacementOrientation::kW;
    const bool in_margin = obs_end == 10000 && (!dual || obstacle == "VIA4");
    const bool use_met4 = dual && !in_margin;
    const bool each_layer = access == Access::kEachLayer || access == Access::kExtraContact;
    const int32_t core_edge = 10000 + margin;
    db.set_micron_dbu(1000);
    db.set_manufacture_grid(5);
    db.get_die().set_rect(0, 0, 100000, 100000);
    db.get_core().set_rect(core_edge, core_edge, 100000 - core_edge, 100000 - core_edge);
    addLayer("MET3", 32, Direction::kHorizontal);
    addLayer("MET4", 34, Direction::kVertical);
    addLayer("MET5", 36, Direction::kHorizontal);
    addConnect("MET3", "MET4");
    addConnect("MET4", "MET5");
    auto& options = FPDM.getConfig().pg_io_core_connect;
    options.enabled = true;
    options.nets = {"VDD_A"};
    options.fail_on_unresolved = true;
    if (each_layer) {
      options.require_each_pin_layer = true;
      options.min_contacts_per_port = access == Access::kExtraContact ? 3 : 2;
      options.max_routes_per_stripe = 1;
    }

    auto& pad = db.get_cell_master_map()["PAD"];
    pad.set_name("PAD");
    pad.set_pad(true);
    pad.set_width(10000);
    pad.set_height(10000);
    pad.get_pg_pin_types()["PWR"] = PGNetType::kPower;
    auto& pin = pad.get_pg_pin_shapes().emplace_back();
    pin.set_layer_name("MET3");
    pin.set_pin_name("PWR");
    pin.set_core_port(true);
    pin.set_rect(9000, 4500, 10000, 5500);
    if (each_layer)
      pin.set_rect(9000, 3000, 10000, 7000);
    if (dual) {
      pad.get_pg_pin_shapes().push_back(pin);
      pad.get_pg_pin_shapes().back().set_layer_name("MET4");
      if (access == Access::kExtraContact)
        pad.get_pg_pin_shapes().back().set_rect(9000, 3000, 10000, 8000);
    }
    if (access == Access::kDiagonal) {
      // Its square keepout covers the entire 1000x1000 strip, although
      // cuts in the opposite corner are far enough away diagonally.
      auto& corner = pad.get_cut_obstruction_shapes().emplace_back();
      corner.set_layer_name("VIA3");
      corner.set_rect(0, 0, 9000, 4500);
      corner.set_obs_spacing(1000);
    } else if (access == Access::kSlot) {
      // After spacing the only opening is [190,310] along the tangent.
      for (auto [lo, hi] : {std::pair{0, 4590}, std::pair{4910, 10000}}) {
        auto& obs = pad.get_cut_obstruction_shapes().emplace_back();
        obs.set_layer_name("VIA3");
        obs.set_rect(0, lo, 10000, hi);
      }
    } else if (obs_end > 0) {
      auto& obs = (obstacle == "MET4" ? pad.get_obstruction_shapes() : pad.get_cut_obstruction_shapes()).emplace_back();
      obs.set_layer_name(obstacle);
      obs.set_rect(0, 0, obs_end, 10000);
    }
    auto place = [&](const std::string& name, int32_t x, int32_t y, PlacementOrientation rotation) -> Instance& {
      db.get_instance_name_to_idx_map()[name] = static_cast<int32_t>(db.get_instance_list().size());
      auto& inst = db.get_instance_list().emplace_back();
      inst.set_name(name);
      inst.set_master_name(name);
      inst.set_coord(x, y);
      inst.set_width(10000);
      inst.set_height(10000);
      inst.set_bounding_rect(x, y, x + 10000, y + 10000);
      inst.set_orient(rotation);
      inst.set_placed(true);
      return inst;
    };
    const int32_t pad_axis = forward ? 0 : 90000;
    auto& io = place("PAD", normal_x ? pad_axis : 45000, normal_x ? 45000 : pad_axis, orient);
    io.set_io_cell_net_name("VDD_A");
    io.set_io_cell_pin_name("PWR");
    const int32_t macro_axis = forward ? core_edge : 90000 - core_edge;
    place("SRAM", normal_x ? macro_axis : 45000, normal_x ? 45000 : macro_axis, PlacementOrientation::kN).set_macro(true);
    auto& sram = db.get_cell_master_map()["SRAM"];
    for (const auto* layer : {"MET3", "MET4"}) {
      auto& obs = sram.get_obstruction_shapes().emplace_back();
      obs.set_layer_name(layer);
      obs.set_rect(0, 0, 10000, 10000);
    }
    if (each_layer) {
      addLine("VDD_A", "MET5", PGSegmentType::kStripe, core_edge, 60000, 100000 - core_edge, 60000, 6000);
      for (int y : {49000, 51000})
        addLine("VDD_A", "MET5", PGSegmentType::kStripe, core_edge, y, 100000 - core_edge, y, 1000);
      if (access == Access::kExtraContact)
        addLine("VDD_A", "MET5", PGSegmentType::kStripe, core_edge, 52500, 100000 - core_edge, 52500, 1000);
    } else if (normal_x)
      addLine("VDD_A", "MET5", PGSegmentType::kStripe, core_edge, 50000, 100000 - core_edge, 50000, 1000);
    else
      addLine("VDD_A", "MET5", PGSegmentType::kStripe, 50000, core_edge, 50000, 100000 - core_edge, 1000);
    FPI.resetPGViaAdjustment();
    FPPG.generate();

    if (each_layer) {
      std::set<std::string> pin_layers;
      std::set<int32_t> tangents;
      int32_t wires = 0;
      for (const auto& seg : db.get_pg_segment_list()) {
        if (seg.get_type() == PGSegmentType::kVia) {
          pin_layers.insert(seg.get_bottom_layer_name());
          tangents.insert(seg.get_start_y());
        }
        wires += seg.get_type() == PGSegmentType::kIoWire;
      }
      std::set<int32_t> expected{49000, 51000};
      if (access == Access::kExtraContact)
        expected.insert(52500);
      passed = check(pin_layers == std::set<std::string>{"MET3", "MET4"} && tangents == expected
                         && wires == options.min_contacts_per_port * (in_margin ? 2 : 1),
                     "Each pin layer must get a stripe before filling additional contacts on the remaining legal layer")
               && passed;
      std::ifstream report(directory + "/io_core_connect.rpt");
      const std::string text{std::istreambuf_iterator<char>(report), std::istreambuf_iterator<char>()};
      passed = check(text.find("PIN_NARROWER_THAN_STRIPE=1") != std::string::npos && text.find("PIN_NARROWER_THAN_STRIPE=2") == std::string::npos,
                     "An oversized stripe must count only once per layer across both step-up phases")
               && passed;
      return;
    }

    int32_t pin_wires = 0, upper_wires = 0, via_count = 0, cuts3 = 0, cuts4 = 0;
    bool clear = true;
    for (auto& segment : db.get_pg_segment_list()) {
      if (segment.get_type() == PGSegmentType::kIoWire) {
        pin_wires += segment.get_layer_name() == "MET3";
        upper_wires += segment.get_layer_name() == "MET5";
        const bool straight = normal_x ? segment.is_horizontal() && segment.get_start_y() == 50000
                                       : segment.is_vertical() && segment.get_start_x() == 50000;
        passed = check(straight && segment.get_layer_name() != "MET4", "Stepping up must preserve the pad-to-stripe tangent on each wire") && passed;
      }
      if (segment.get_type() != PGSegmentType::kVia)
        continue;
      ++via_count;
      passed = check(segment.get_bottom_layer_name() == (use_met4 ? "MET4" : "MET3") && segment.get_top_layer_name() == "MET5",
                     "On-pin access must prefer the shortest stack and margin access must prefer the pin wire direction")
               && passed;
      for (const auto& cut : FPI.getPGViaCutShapes(segment)) {
        cuts3 += cut.get_layer_name() == "VIA3";
        cuts4 += cut.get_layer_name() == "VIA4";
        // Measure from the die edge independently of the placement transform.
        const int32_t lo = normal_x ? cut.get_ll_x() : cut.get_ll_y();
        const int32_t hi = normal_x ? cut.get_ur_x() : cut.get_ur_y();
        const int32_t near = forward ? lo : 100000 - hi;
        const int32_t far = forward ? hi : 100000 - lo;
        clear &= in_margin ? near >= 10000 && far <= core_edge : near >= 9000 && far <= 10000;
        if (access == Access::kDiagonal && cut.get_layer_name() == "VIA3") {
          const int64_t dx = cut.get_ll_x() - 9000, dy = cut.get_ll_y() - 49500;
          clear &= dx * dx + dy * dy >= 1000 * 1000;
        } else if (access == Access::kSlot && cut.get_layer_name() == "VIA3") {
          const int32_t low = normal_x ? cut.get_ll_y() - 49500 : 50500 - cut.get_ur_x();
          const int32_t high = normal_x ? cut.get_ur_y() - 49500 : 50500 - cut.get_ll_x();
          clear &= low >= 190 && high <= 310;
        } else if (cut.get_layer_name() == obstacle)
          clear &= near >= obs_end + (obstacle == "VIA3" ? 100 : 1);
      }
      if (obstacle == "MET4") {
        for (const auto& shape : FPI.getPGViaShapes(segment))
          if (shape.get_layer_name() == "MET4")
            clear &= shape.get_ll_x() >= obs_end;
      }
    }
    passed = check(clear && via_count == 1 && cuts4 > 0 && (use_met4 ? cuts3 == 0 : cuts3 > 0),
                   "Every transformed cut must clear the pad OBS and stay in the selected pin or margin landing")
             && passed;
    passed = check(upper_wires == 1 && pin_wires == int(in_margin), "Only the margin fallback may emit a pin-layer wire") && passed;
    if (!dual && !in_margin && access == Access::kNormal)
      passed = check(cuts3 == 5, "The shallow clean interval must retain all five tangential cuts") && passed;
    if (access == Access::kSlot)
      passed = check(cuts3 == 5, "The off-center tangent opening must retain a full row of cuts") && passed;
    if (in_margin) {
      std::ifstream report(directory + "/io_core_connect.rpt");
      const std::string text{std::istreambuf_iterator<char>(report), std::istreambuf_iterator<char>()};
      passed = check(text.find("candidates=2 CROSS_LAYER_VIA_BLOCKED=1") != std::string::npos,
                     "The blocked on-pin choice and successful margin choice must each count once")
               && passed;
    }
  };

  run(PlacementOrientation::kN, true, 0, 10000);
  run(PlacementOrientation::kN, true, 10000, 10000);
  run(PlacementOrientation::kN, true, 10000, 10000, "VIA4");
  run(PlacementOrientation::kN, false, 9820, 10000, "MET4");
  // Only 130 DBU of clean cut space, less than the minimum metal depth.
  for (auto orient : {PlacementOrientation::kN, PlacementOrientation::kW, PlacementOrientation::kS, PlacementOrientation::kE})
    run(orient, false, 9770, 10000);
  run(PlacementOrientation::kN, false, 10000, 10000);
  run(PlacementOrientation::kS, false, 10000, 240);
  run(PlacementOrientation::kN, false, 10000, 165, "VIA4");
  run(PlacementOrientation::kN, false, 0, 10000, "VIA3", Access::kDiagonal);
  for (auto orient : {PlacementOrientation::kN, PlacementOrientation::kW})
    run(orient, false, 0, 10000, "VIA3", Access::kSlot);
  run(PlacementOrientation::kN, true, 0, 10000, "VIA3", Access::kEachLayer);
  run(PlacementOrientation::kN, true, 10000, 10000, "VIA4", Access::kEachLayer);
  run(PlacementOrientation::kN, true, 0, 10000, "VIA3", Access::kExtraContact);
  FPInterface::destroyInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

bool testIOCoreStraightOnly(const std::string& directory)
{
  auto* previous_lef = dmInst->get_idb_lef_service();
  auto* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();
  addIDBViaRule(lef, "M99", "VIA_LOWER", "M10");
  addIDBViaRule(lef, "M10", "VIA_UPPER", "M2");
  lef.get_layout()->set_manufacture_grid(5);

  enum class Scenario
  {
    kBridge,
    kExtension,
    kDeferredDirect,
    kDeferredBridge,
    kBlocked,
    kOffset,
    kOutsideCore,
    kPartialReach,
    kBlockedJog,
    kTwoPorts,
    kSignalObstacle,
    kBlockedAdvisory
  };
  bool passed = true;
  for (const auto scenario : {Scenario::kBridge, Scenario::kExtension, Scenario::kDeferredDirect, Scenario::kDeferredBridge, Scenario::kBlocked,
                              Scenario::kOffset, Scenario::kOutsideCore, Scenario::kPartialReach, Scenario::kBlockedJog, Scenario::kTwoPorts, Scenario::kSignalObstacle, Scenario::kBlockedAdvisory}) {
    const bool deferred = scenario == Scenario::kDeferredDirect || scenario == Scenario::kDeferredBridge;
    const bool extension = scenario == Scenario::kExtension || deferred;
    const bool blocked = scenario == Scenario::kBlocked || scenario == Scenario::kBlockedAdvisory;
    const bool offset = scenario == Scenario::kOffset;
    const bool outside = scenario == Scenario::kOutsideCore || scenario == Scenario::kBlockedJog;
    const bool partial = scenario == Scenario::kPartialReach;
    const bool signal_obstacle = scenario == Scenario::kSignalObstacle;
    const bool two_ports = scenario == Scenario::kTwoPorts || signal_obstacle;
    const int expected_connected = two_ports ? (signal_obstacle ? 1 : 2) : (scenario == Scenario::kBridge || extension || partial || scenario == Scenario::kOutsideCore);
    const int expected_unresolved = (two_ports ? 2 : 1) - expected_connected;
    initFixture(directory);
    auto& database = FPDM.getDatabase();
    database.set_micron_dbu(1000);
    database.set_manufacture_grid(5);
    database.get_die().set_rect(0, 0, 100000, 100000);
    database.get_core().set_rect(20000, 20000, 80000, 80000);
    auto& options = FPDM.getConfig().pg_io_core_connect;
    options.enabled = true;
    options.nets = {"VDD_A"};
    options.pin_layers = {"M10"};
    options.fail_on_unresolved = scenario != Scenario::kBlockedAdvisory && !signal_obstacle;

    CellMaster pad;
    pad.set_name("power_pad");
    pad.set_width(10000);
    pad.set_height(10000);
    pad.set_pad(true);
    pad.get_pg_pin_types()["PWR"] = PGNetType::kPower;
    InstancePinShape rail;
    rail.set_pin_name("PWR");
    rail.set_layer_name("M10");
    rail.set_core_port(true);
    rail.set_rect(9000, 3000, 10000, 7000);
    pad.get_pg_pin_shapes().push_back(rail);
    if (outside || partial) {
      options.pin_layers = {"M99"};
      addConnect("M99", "M10");
      pad.get_pg_pin_shapes().front().set_layer_name("M99");
      if (partial) {
        options.max_contacts_per_port = 1;
        options.pin_layers.push_back("M10");
        rail.set_rect(9000, 8000, 10000, 10000);
        pad.get_pg_pin_shapes().push_back(rail);
      }
      if (scenario == Scenario::kBlockedJog) {
        auto& obs = pad.get_obstruction_shapes().emplace_back();
        obs.set_layer_name("M99");
        obs.set_rect(0, 500, 10000, 2000);
      }
    }
    if (deferred) {
      options.pin_layers.push_back("M2");
      options.require_each_pin_layer = true;
      options.min_contacts_per_port = 3;
      options.max_routes_per_stripe = 1;
      options.allow_bridge = scenario == Scenario::kDeferredBridge;
      rail.set_layer_name("M2");
      pad.get_pg_pin_shapes().push_back(rail);
    }
    if (two_ports) {
      // PORT 1 is a second CLASS CORE port; PORT 2 is an unflagged IO-ring/bump
      // port that must neither be routed into core nor merged into PORT 0/1.
      rail.set_port_idx(1);
      rail.set_core_port(true);
      rail.set_rect(8000, 8000, 9000, 9000);
      pad.get_pg_pin_shapes().push_back(rail);
      InstancePinShape ring_rail = rail;
      ring_rail.set_port_idx(2);
      ring_rail.set_core_port(false);
      ring_rail.set_rect(6000, 1000, 7000, 2000);
      pad.get_pg_pin_shapes().push_back(ring_rail);
      ring_rail.set_layer_name("M2");
      pad.get_pg_pin_shapes().push_back(ring_rail);
      if (signal_obstacle) {
        // The importer represents signal terminal metal as a named obstruction.
        auto& signal = pad.get_obstruction_shapes().emplace_back();
        signal.set_pin_name("DATA");
        signal.set_layer_name("M10");
        signal.set_rect(9500, 7800, 10000, 9200);
      }
    }
    database.get_cell_master_map()[pad.get_name()] = pad;
    Instance instance;
    instance.set_name("pad");
    instance.set_master_name(pad.get_name());
    const int32_t pad_y = outside ? 85000 : partial ? 72500 : 40000;
    instance.set_coord(0, pad_y);
    instance.set_width(10000);
    instance.set_height(10000);
    instance.set_bounding_rect(0, pad_y, 10000, pad_y + 10000);
    instance.set_orient(PlacementOrientation::kN);
    instance.set_placed(true);
    instance.set_io_cell_net_name("VDD_A");
    instance.set_io_cell_pin_name("PWR");
    database.get_instance_name_to_idx_map()[instance.get_name()] = 0;
    database.get_instance_list().push_back(instance);

    addConnect("M10", "M2");
    if (extension) {
      if (deferred) {
        // M10's second stripe waits for M2's first contact, which can
        // arrive in the direct pass or in the following bridge pass.
        for (int32_t y : {44000, 46000})
          addLine("VDD_A", "M10", PGSegmentType::kStripe, 30000, y, 80000, y, 1000);
        if (!options.allow_bridge)
          addLine("VDD_A", "M2", PGSegmentType::kStripe, 30000, 45000, 60000, 45000, 1000);
      } else {
        addLine("VDD_A", "M10", PGSegmentType::kStripe, 30000, 45000, 80000, 45000, 1000);
      }
      addLine("VDD_A", "M2", PGSegmentType::kStripe, 60000, 20000, 60000, 80000, 1000);
      addLine("VSS_B", "M10", PGSegmentType::kStripe, 30000, 30000, 80000, 30000, 1000);
      addLine("VSS_B", "M2", PGSegmentType::kStripe, 70000, 20000, 70000, 80000, 1000);
    } else {
      addLine("VDD_A", "M10", PGSegmentType::kStripe, 30000, offset ? 55000 : 20000, 30000, 80000, 1000);
      addLine("VDD_A", "M2", PGSegmentType::kStripe, 20000, 60000, 80000, 60000, 1000);
      // The pad's rail is inside the core's Y range, but the opposite supply
      // blocks every same-layer straight bridge to its own stripe.
      const int32_t ground_x = blocked ? 25000 : 50000;
      addLine("VSS_B", "M10", PGSegmentType::kStripe, ground_x, 20000, ground_x, 80000, 1000);
      addLine("VSS_B", "M2", PGSegmentType::kStripe, 20000, 30000, 80000, 30000, 1000);
      if (blocked) {
        // Existing foreign IO metal must not be crossed or bypassed by a jog.
        addLine("VSS_B", "M10", PGSegmentType::kIoWire, 18000, 40000, 18000, 60000, 1000);
        addLine("VSS_B", "M10", PGSegmentType::kIoWire, 18000, 60000, ground_x, 60000, 1000);
      }
    }
    FPI.resetPGViaAdjustment();
    bool failed = false;
    try {
      FPPG.generate();
    } catch (const std::runtime_error& error) {
      failed = true;
      passed = check(options.fail_on_unresolved && std::string(error.what()).find("IO core PG incomplete") != std::string::npos,
                     "Only strict io_core_connect.fail_on_unresolved may fail unresolved IO-core bridges")
               && passed;
    }
    passed = check(failed == (expected_connected == 0 && options.fail_on_unresolved),
                   "Strict connectivity fails when fail_on_unresolved is set; otherwise unresolved ports are reported without blocking PLOC")
             && passed;

    std::ifstream report(directory + "/io_core_connect.rpt");
    const std::string text{std::istreambuf_iterator<char>(report), std::istreambuf_iterator<char>()};
    const std::string expected = "Connected ports: " + std::to_string(expected_connected) + "\nUnresolved ports: " + std::to_string(expected_unresolved) + "\n";
    passed = check(text.find(expected) != std::string::npos, "IO report must distinguish straight connections from unresolved ports") && passed;
    passed = check(text.find("policy=straight") != std::string::npos, "IO report must state the active routing policy") && passed;
    if (outside || partial) {
      int32_t wires = 0;
      bool via = false;
      for (const auto& segment : database.get_pg_segment_list()) {
        if (segment.get_net_name() != "VDD_A") continue;
        wires += segment.get_type() == PGSegmentType::kIoWire;
        via |= segment.get_type() == PGSegmentType::kVia && segment.get_bottom_layer_name() == "M99";
      }
      if (partial) {
        passed = check(wires == 1 && via && text.find("outside_core_range=0") != std::string::npos,
                       "A reachable rail on one pin layer must allow a straight bridge") && passed;
      } else if (scenario == Scenario::kBlockedJog) {
        passed = check(!wires && !via, "Blocked perimeter access must leave no partial wires or vias") && passed;
      } else {
        passed = check(wires == 2 && via && text.find("mode=perimeter_jog") != std::string::npos,
                       "An outlying supply pad needs a perimeter jog and a legal crossing via") && passed;
      }
      continue;
    }
    if (deferred) {
      const auto expected_direct = options.allow_bridge ? "Direct connections: 2" : "Direct connections: 3";
      passed = check(text.find(expected_direct) != std::string::npos && text.find("layer=M10 rails=1 routes=2 stripes=2") != std::string::npos
                         && text.find("layer=M2 rails=1 routes=1 stripes=1") != std::string::npos,
                     "A deferred direct extension must resume after both pin layers have a contact")
               && passed;
      continue;
    }
    int32_t wire_count = 0;
    bool second_wire = false;
    for (const auto& segment : database.get_pg_segment_list()) {
      if (segment.get_type() != PGSegmentType::kIoWire || segment.get_net_name() != "VDD_A")
        continue;
      ++wire_count;
      const int32_t y = segment.get_start_y();
      const bool on_second_port = two_ports && 48000 <= y && y <= 49000;
      second_wire |= on_second_port;
      passed = check(segment.get_layer_name() == "M10" && segment.is_horizontal() && ((43000 <= y && y <= 47000) || on_second_port),
                     "Every accepted left-pad access must stay on its same-layer horizontal line")
               && passed;
    }
    passed = check((wire_count > 0) == (expected_connected > 0), "Only a legal straight connection may add IO access wires") && passed;
    if (two_ports) {
      passed
          = check(second_wire == !signal_obstacle, "The second port needs its own access wire and must stay unresolved when blocked by a signal pin") && passed;
    }
  }
  FPInterface::destroyInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

bool testIOCoreCrossLayerBridge(const std::string& directory)
{
  auto* previous_lef = dmInst->get_idb_lef_service();
  auto* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();
  addIDBViaRule(lef, "M99", "VIA_LOWER", "M10");
  addIDBViaRule(lef, "M10", "VIA_UPPER", "M2");
  lef.get_layout()->set_manufacture_grid(5);

  bool passed = true;

  // Case 1: Left pad with omitted pin_layers uses preferred horizontal M99 to
  // pass under front opposite-net M10 stripe (x=25000) and land VIA_LOWER onto
  // VDD_A M10 stripe (x=30000), preferring the wide core-facing bar over thin fingers.
  {
    initFixture(directory);
    auto& database = FPDM.getDatabase();
    database.set_micron_dbu(1000);
    database.set_manufacture_grid(5);
    database.get_die().set_rect(0, 0, 100000, 100000);
    database.get_core().set_rect(20000, 20000, 80000, 80000);
    auto& options = FPDM.getConfig().pg_io_core_connect;
    options.enabled = true;
    options.nets = {"VDD_A", "VSS_B"};
    options.fail_on_unresolved = true;

    for (const auto& [master_name, pin_name, net_type] : {std::tuple{"vdd_pad", "PWR", PGNetType::kPower}, std::tuple{"vss_pad", "GND", PGNetType::kGround}}) {
      CellMaster pad;
      pad.set_name(master_name);
      pad.set_width(10000);
      pad.set_height(10000);
      pad.set_pad(true);
      pad.get_pg_pin_types()[pin_name] = net_type;
      InstancePinShape finger;
      finger.set_pin_name(pin_name);
      finger.set_layer_name("M99");
      finger.set_core_port(true);
      finger.set_rect(1000, 1000, 10000, 1500);
      pad.get_pg_pin_shapes().push_back(finger);
      for (const char* layer_name : {"M99", "M10"}) {
        InstancePinShape bar;
        bar.set_pin_name(pin_name);
        bar.set_layer_name(layer_name);
        bar.set_core_port(true);
        bar.set_rect(9000, 3000, 10000, 7000);
        pad.get_pg_pin_shapes().push_back(bar);
      }
      database.get_cell_master_map()[pad.get_name()] = pad;
    }

    auto add_left_pad = [&](const std::string& name, const std::string& master_name, const std::string& net, const std::string& pin, int32_t y) {
      Instance inst;
      inst.set_name(name);
      inst.set_master_name(master_name);
      inst.set_coord(0, y);
      inst.set_width(10000);
      inst.set_height(10000);
      inst.set_bounding_rect(0, y, 10000, y + 10000);
      inst.set_orient(PlacementOrientation::kN);
      inst.set_placed(true);
      inst.set_io_cell_net_name(net);
      inst.set_io_cell_pin_name(pin);
      database.get_instance_name_to_idx_map()[name] = static_cast<int32_t>(database.get_instance_list().size());
      database.get_instance_list().push_back(inst);
    };
    add_left_pad("pad_vdd", "vdd_pad", "VDD_A", "PWR", 40000);
    add_left_pad("pad_vss", "vss_pad", "VSS_B", "GND", 52000);

    database.get_routing_layer_list()[database.get_routing_layer_name_to_idx_map()["M99"]].set_prefer_track_pitch(200);
    addConnect("M99", "M10");
    addConnect("M10", "M2");
    addLine("VSS_B", "M10", PGSegmentType::kStripe, 25000, 20000, 25000, 80000, 1000);
    addLine("VDD_A", "M10", PGSegmentType::kStripe, 30000, 20000, 30000, 80000, 1000);
    addLine("VDD_A", "M99", PGSegmentType::kFollowPin, 29500, 43500, 80000, 43500, 200);
    addLine("VDD_A", "M2", PGSegmentType::kStripe, 20000, 60000, 80000, 60000, 1000);
    addLine("VSS_B", "M2", PGSegmentType::kStripe, 20000, 30000, 80000, 30000, 1000);

    FPI.resetPGViaAdjustment();
    FPPG.generate();

    std::ifstream report(directory + "/io_core_connect.rpt");
    const std::string text{std::istreambuf_iterator<char>(report), std::istreambuf_iterator<char>()};
    passed = check(text.find("Connected ports: 2\nUnresolved ports: 0\n") != std::string::npos,
                   "Omitted pin_layers must connect both Left pads via M99->M10 cross-layer bridge")
             && passed;
    passed = check(text.find("mode=cross_layer_bridge") != std::string::npos, "IO report must record cross_layer_bridge mode") && passed;

    bool has_vdd_m99_wire = false;
    bool has_vdd_cross_via = false;
    bool clear_of_followpin_via = true;
    for (const auto& segment : database.get_pg_segment_list()) {
      if (segment.get_net_name() == "VDD_A" && segment.get_type() == PGSegmentType::kIoWire) {
        has_vdd_m99_wire |= segment.get_layer_name() == "M99" && segment.is_horizontal() && segment.get_end_x() == 30500;
        if (segment.get_layer_name() == "M99" && std::abs(segment.get_start_y() - 43500) < 700) {
          clear_of_followpin_via = false;
        }
      }
      if (segment.get_net_name() == "VDD_A" && segment.get_type() == PGSegmentType::kVia && !segment.is_followpin_via()) {
        if (segment.get_bottom_layer_name() == "M99" && segment.get_top_layer_name() == "M10" && segment.get_start_x() == 30000) {
          has_vdd_cross_via = true;
        }
      }
    }
    passed = check(has_vdd_m99_wire && has_vdd_cross_via && clear_of_followpin_via,
                   "Cross-layer bridge must emit M99 IOWIRE + M99<->M10 via while staying clear of existing FollowPin vias")
             && passed;
  }

  // Case 2: Bottom pad straddling wide-pitch M10 vertical stripes bridges
  // straight on vertical M10 under front VSS_B M2 stripe onto VDD_A M2 stripe.
  {
    initFixture(directory);
    auto& database = FPDM.getDatabase();
    database.set_micron_dbu(1000);
    database.set_manufacture_grid(5);
    database.get_die().set_rect(0, 0, 100000, 100000);
    database.get_core().set_rect(20000, 20000, 80000, 80000);
    auto& options = FPDM.getConfig().pg_io_core_connect;
    options.enabled = true;
    options.nets = {"VDD_A"};
    options.fail_on_unresolved = true;

    CellMaster pad;
    pad.set_name("bottom_pad");
    pad.set_width(10000);
    pad.set_height(10000);
    pad.set_pad(true);
    pad.get_pg_pin_types()["PWR"] = PGNetType::kPower;
    InstancePinShape bar;
    bar.set_pin_name("PWR");
    bar.set_layer_name("M10");
    bar.set_core_port(true);
    bar.set_rect(3000, 9000, 7000, 10000);
    pad.get_pg_pin_shapes().push_back(bar);
    database.get_cell_master_map()[pad.get_name()] = pad;

    Instance inst;
    inst.set_name("pad_bottom");
    inst.set_master_name(pad.get_name());
    inst.set_coord(40000, 0);
    inst.set_width(10000);
    inst.set_height(10000);
    inst.set_bounding_rect(40000, 0, 50000, 10000);
    inst.set_orient(PlacementOrientation::kN);
    inst.set_placed(true);
    inst.set_io_cell_net_name("VDD_A");
    inst.set_io_cell_pin_name("PWR");
    database.get_instance_name_to_idx_map()[inst.get_name()] = 0;
    database.get_instance_list().push_back(inst);

    addConnect("M10", "M2");
    addLine("VDD_A", "M10", PGSegmentType::kStripe, 25000, 20000, 25000, 80000, 1000);
    addLine("VDD_A", "M10", PGSegmentType::kStripe, 65000, 20000, 65000, 80000, 1000);
    addLine("VSS_B", "M2", PGSegmentType::kStripe, 20000, 23000, 80000, 23000, 1000);
    addLine("VDD_A", "M2", PGSegmentType::kStripe, 20000, 28000, 80000, 28000, 1000);

    FPI.resetPGViaAdjustment();
    FPPG.generate();

    bool has_m10_wire = false;
    bool has_m10_m2_via = false;
    for (const auto& segment : database.get_pg_segment_list()) {
      if (segment.get_net_name() == "VDD_A" && segment.get_type() == PGSegmentType::kIoWire) {
        has_m10_wire |= segment.get_layer_name() == "M10" && segment.is_vertical() && segment.get_end_y() == 28500;
      }
      if (segment.get_net_name() == "VDD_A" && segment.get_type() == PGSegmentType::kVia) {
        has_m10_m2_via |= segment.get_bottom_layer_name() == "M10" && segment.get_top_layer_name() == "M2" && segment.get_start_y() == 28000;
      }
    }
    passed = check(has_m10_wire && has_m10_m2_via, "Bottom pad straddling M10 stripes must bridge straight on M10 onto horizontal M2 stripe") && passed;
  }

  // Case 3: Blanket IO OBS carving + subsumed finger rail deduplication +
  // PDK-agnostic front-of-pin OBS blocking on arbitrary routing layers.
  {
    initFixture(directory);
    auto& database = FPDM.getDatabase();
    database.set_micron_dbu(1000);
    database.set_manufacture_grid(5);
    database.get_die().set_rect(0, 0, 100000, 100000);
    database.get_core().set_rect(20000, 20000, 80000, 80000);
    auto& options = FPDM.getConfig().pg_io_core_connect;
    options.enabled = true;
    options.nets = {"VDD_A", "VSS_B"};
    options.fail_on_unresolved = true;

    CellMaster blanket_pad;
    blanket_pad.set_name("blanket_obs_pad");
    blanket_pad.set_width(10000);
    blanket_pad.set_height(10000);
    blanket_pad.set_pad(true);
    blanket_pad.get_pg_pin_types()["PWR"] = PGNetType::kPower;
    InstancePinShape wide_bar;
    wide_bar.set_pin_name("PWR");
    wide_bar.set_layer_name("M99");
    wide_bar.set_core_port(true);
    wide_bar.set_rect(8500, 3000, 10000, 7000);
    blanket_pad.get_pg_pin_shapes().push_back(wide_bar);
    InstancePinShape subsumed_finger;
    subsumed_finger.set_pin_name("PWR");
    subsumed_finger.set_layer_name("M99");
    subsumed_finger.set_core_port(true);
    subsumed_finger.set_rect(1000, 3500, 10000, 4500);
    blanket_pad.get_pg_pin_shapes().push_back(subsumed_finger);
    InstancePinShape blanket_obs;
    blanket_obs.set_layer_name("M99");
    blanket_obs.set_rect(0, 0, 10000, 10000);
    blanket_pad.get_obstruction_shapes().push_back(blanket_obs);
    database.get_cell_master_map()[blanket_pad.get_name()] = blanket_pad;

    CellMaster recessed_pad;
    recessed_pad.set_name("recessed_obs_pad");
    recessed_pad.set_width(10000);
    recessed_pad.set_height(10000);
    recessed_pad.set_pad(true);
    recessed_pad.get_pg_pin_types()["GND"] = PGNetType::kGround;
    InstancePinShape recessed_bar;
    recessed_bar.set_pin_name("GND");
    recessed_bar.set_layer_name("M99");
    recessed_bar.set_core_port(true);
    recessed_bar.set_rect(6500, 3000, 8000, 7000);
    recessed_pad.get_pg_pin_shapes().push_back(recessed_bar);
    InstancePinShape front_obs;
    front_obs.set_layer_name("M99");
    front_obs.set_rect(8500, 4600, 10000, 7000);
    recessed_pad.get_obstruction_shapes().push_back(front_obs);
    database.get_cell_master_map()[recessed_pad.get_name()] = recessed_pad;

    for (const auto& [name, master, net, pin, y] :
         {std::tuple{"pad_blanket", "blanket_obs_pad", "VDD_A", "PWR", 30000}, std::tuple{"pad_recessed", "recessed_obs_pad", "VSS_B", "GND", 50000}}) {
      Instance inst;
      inst.set_name(name);
      inst.set_master_name(master);
      inst.set_coord(0, y);
      inst.set_width(10000);
      inst.set_height(10000);
      inst.set_bounding_rect(0, y, 10000, y + 10000);
      inst.set_orient(PlacementOrientation::kN);
      inst.set_placed(true);
      inst.set_io_cell_net_name(net);
      inst.set_io_cell_pin_name(pin);
      database.get_instance_name_to_idx_map()[name] = static_cast<int32_t>(database.get_instance_list().size());
      database.get_instance_list().push_back(inst);
    }

    addConnect("M99", "M10");
    addConnect("M10", "M2");
    addLine("VDD_A", "M10", PGSegmentType::kStripe, 30000, 20000, 30000, 80000, 1000);
    addLine("VSS_B", "M10", PGSegmentType::kStripe, 25000, 20000, 25000, 80000, 1000);
    addLine("VDD_A", "M2", PGSegmentType::kStripe, 20000, 60000, 80000, 60000, 1000);
    addLine("VSS_B", "M2", PGSegmentType::kStripe, 20000, 30000, 80000, 30000, 1000);

    FPI.resetPGViaAdjustment();
    FPPG.generate();

    std::ifstream report(directory + "/io_core_connect.rpt");
    const std::string text{std::istreambuf_iterator<char>(report), std::istreambuf_iterator<char>()};
    passed = check(text.find("pad_blanket/PWR PORT 0 policy=straight outside_core_range=0 layer=M99 rails=1 ") != std::string::npos,
                   "Subsumed IO pin finger must deduplicate into the wide core-facing bar")
             && passed;
    bool has_recessed_wire = false;
    bool front_obs_respected = true;
    for (const auto& segment : database.get_pg_segment_list()) {
      if (segment.get_net_name() == "VSS_B" && segment.get_type() == PGSegmentType::kIoWire) {
        has_recessed_wire = true;
        if (segment.get_start_y() + segment.get_width() / 2 > 54600) {
          front_obs_respected = false;
        }
      }
    }
    passed = check(has_recessed_wire && front_obs_respected, "Front-of-pin IO OBS within 3um of core edge must block M99 bridges on any PDK layer") && passed;
  }

  FPInterface::destroyInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

}  // namespace

bool testIOCore(const std::string& directory)
{
  bool passed = true;
  passed = testIOCoreStraightOnly(directory) && passed;
  passed = testIOCoreCrossLayerBridge(directory) && passed;
  passed = testIOCoreCutAvoidance(directory) && passed;
  return passed;
}

bool testIOCoreMacroPerimeterChannel(const std::string& directory)
{
  auto* previous_lef = dmInst->get_idb_lef_service();
  auto* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();
  addIDBViaRule(lef, "M99", "VIA_LOWER", "M10");
  addIDBViaRule(lef, "M10", "VIA_UPPER", "M2");
  addIDBViaRule(lef, "M2", "VIA_TOP", "M_TOP");
  lef.get_layout()->set_manufacture_grid(5);

  initFixture(directory);
  addLayer("M_TOP", 25, Direction::kVertical);
  auto& database = FPDM.getDatabase();
  database.set_micron_dbu(1000);
  database.set_manufacture_grid(5);
  database.get_die().set_rect(0, 0, 120000, 120000);
  database.get_core().set_rect(20000, 20000, 100000, 100000);

  auto& config = FPDM.getConfig();
  config.pg_io_core_connect.enabled = true;
  config.pg_io_core_connect.nets = {"VDD_A", "VSS_B"};
  config.pg_io_core_connect.fail_on_unresolved = true;

  auto add_stripe_cfg = [&](const std::string& layer, double width, double pitch, double offset) {
    PGStripe stripe;
    stripe.set_layer_name(layer);
    stripe.set_width_micron(width);
    stripe.set_pitch_micron(pitch);
    stripe.set_offset_micron(offset);
    config.pg_stripe_list.push_back(stripe);
  };
  add_stripe_cfg("M10", 1.0, 6.0, 0.5);
  add_stripe_cfg("M2", 1.0, 6.0, 0.5);
  add_stripe_cfg("M_TOP", 1.0, 12.0, 1.5);
  addConnect("M99", "M10");
  addConnect("M10", "M2");
  addConnect("M2", "M_TOP");

  auto add_macro = [&](const std::string& name, int32_t llx, int32_t lly, int32_t urx, int32_t ury) {
    Instance macro;
    macro.set_name(name);
    macro.set_macro(true);
    macro.set_placed(true);
    macro.set_bounding_rect(llx, lly, urx, ury);
    // Placement halo (10um) touches Core edges (20um / 100um) and overlaps the
    // interior corridor [55000, 65000], while routing halo (2um) leaves 8um
    // perimeter channels [20000, 28000] and [92000, 100000].
    macro.get_placement_halo_rect().set_rect(llx - 10000, lly - 10000, urx + 10000, ury + 10000);
    macro.get_routing_halo_rect().set_rect(llx - 2000, lly - 2000, urx + 2000, ury + 2000);
    InstancePinShape obs_pin;
    obs_pin.set_pin_name("MACRO_TOP");
    obs_pin.set_layer_name("M2");
    obs_pin.set_rect(llx, lly, urx, ury);
    macro.get_pin_shape_list().push_back(obs_pin);
    database.get_instance_name_to_idx_map()[name] = static_cast<int32_t>(database.get_instance_list().size());
    database.get_instance_list().push_back(macro);
  };
  add_macro("macro_bl", 30000, 30000, 55000, 55000);
  add_macro("macro_br", 65000, 30000, 90000, 55000);

  // Standard-cell FollowPin rails live above the macros in y=[72000, 84000].
  addLine("VDD_A", "M99", PGSegmentType::kFollowPin, 20000, 72000, 100000, 72000, 400);
  addLine("VSS_B", "M99", PGSegmentType::kFollowPin, 20000, 78000, 100000, 78000, 400);

  for (const auto& [master_name, pin_name, net_type, horizontal_pad] :
       {std::tuple{"left_vdd_pad", "PWR", PGNetType::kPower, true}, std::tuple{"left_vss_pad", "GND", PGNetType::kGround, true},
        std::tuple{"bot_vdd_pad", "PWR", PGNetType::kPower, false}, std::tuple{"bot_vss_pad", "GND", PGNetType::kGround, false}}) {
    CellMaster pad;
    pad.set_name(master_name);
    pad.set_width(10000);
    pad.set_height(10000);
    pad.set_pad(true);
    pad.get_pg_pin_types()[pin_name] = net_type;
    for (const char* layer_name : {"M99", "M10"}) {
      if (!horizontal_pad && std::string(layer_name) == "M99")
        continue;
      InstancePinShape bar;
      bar.set_pin_name(pin_name);
      bar.set_layer_name(layer_name);
      bar.set_core_port(true);
      if (horizontal_pad) {
        bar.set_rect(9000, 1000, 10000, 9000);
      } else {
        bar.set_rect(1000, 9000, 9000, 10000);
      }
      pad.get_pg_pin_shapes().push_back(bar);
    }
    database.get_cell_master_map()[pad.get_name()] = pad;
  }

  auto add_pad = [&](const std::string& name, const std::string& master, const std::string& net, const std::string& pin, int32_t x, int32_t y) {
    Instance inst;
    inst.set_name(name);
    inst.set_master_name(master);
    inst.set_coord(x, y);
    inst.set_width(10000);
    inst.set_height(10000);
    inst.set_bounding_rect(x, y, x + 10000, y + 10000);
    inst.set_orient(PlacementOrientation::kN);
    inst.set_placed(true);
    inst.set_io_cell_net_name(net);
    inst.set_io_cell_pin_name(pin);
    database.get_instance_name_to_idx_map()[name] = static_cast<int32_t>(database.get_instance_list().size());
    database.get_instance_list().push_back(inst);
  };
  add_pad("pad_left_vdd", "left_vdd_pad", "VDD_A", "PWR", 0, 32000);
  add_pad("pad_left_vss", "left_vss_pad", "VSS_B", "GND", 0, 44000);
  add_pad("pad_bot_vdd", "bot_vdd_pad", "VDD_A", "PWR", 32000, 0);
  add_pad("pad_bot_vss", "bot_vss_pad", "VSS_B", "GND", 44000, 0);

  FPI.resetPGViaAdjustment();
  FPPG.generate();

  bool passed = true;
  std::ifstream report(directory + "/io_core_connect.rpt");
  const std::string text{std::istreambuf_iterator<char>(report), std::istreambuf_iterator<char>()};
  passed = check(text.find("Connected ports: 4\nUnresolved ports: 0\n") != std::string::npos,
                 "Perimeter macro channels must connect all 4 macro-adjacent IO power pads")
           && passed;

  bool interior_gap_blocked = true;
  for (const auto& segment : database.get_pg_segment_list()) {
    if (segment.get_type() == PGSegmentType::kStripe && segment.get_layer_name() == "M10" && segment.is_vertical()) {
      const int32_t x = segment.get_start_x();
      const int32_t y1 = std::min(segment.get_start_y(), segment.get_end_y());
      const int32_t y2 = std::max(segment.get_start_y(), segment.get_end_y());
      if (x > 55000 && x < 65000 && y1 < 55000 && y2 > 30000) {
        interior_gap_blocked = false;
      }
    }
  }
  passed = check(interior_gap_blocked, "Interior macro-to-macro placement halo corridor must remain blocked") && passed;

  // Sub-case: Large stripe offset (16um) + negative/shrunk routing_halo_rect +
  // wide-metal PRL spacing table on M10.
  {
    auto* idb_m10 = dynamic_cast<idb::IdbLayerRouting*>(lef.get_layout()->get_layers()->find_layer("M10"));
    if (idb_m10 != nullptr) {
      auto table = std::make_shared<idb::IdbLayerSpacingTable>();
      auto parallel = std::make_shared<idb::IdbParallelSpacingTable>(2, 1);
      parallel->set_parallel_length(0, 0);
      parallel->set_width(0, 0);
      parallel->set_spacing(0, 0, 100);
      parallel->set_width(1, 800);
      parallel->set_spacing(1, 0, 1500);
      table->set_parallel(parallel);
      idb_m10->set_spacing_table(table);
    }

    initFixture(directory);
    addLayer("M_TOP", 25, Direction::kVertical);
    auto& db2 = FPDM.getDatabase();
    db2.set_micron_dbu(1000);
    db2.set_manufacture_grid(5);
    db2.get_die().set_rect(0, 0, 120000, 120000);
    db2.get_core().set_rect(20000, 20000, 100000, 100000);

    auto& cfg2 = FPDM.getConfig();
    cfg2.pg_io_core_connect.enabled = true;
    cfg2.pg_io_core_connect.nets = {"VDD_A", "VSS_B"};
    cfg2.pg_io_core_connect.fail_on_unresolved = true;
    auto add_stripe2 = [&](const std::string& layer, double width, double pitch, double offset) {
      PGStripe s;
      s.set_layer_name(layer);
      s.set_width_micron(width);
      s.set_pitch_micron(pitch);
      s.set_offset_micron(offset);
      cfg2.pg_stripe_list.push_back(s);
    };
    // VDD_A at 20000 + 16000 = 36000, VSS_B at 20000 + 16000 + 6000 = 42000.
    // Macro body starts at x=45000 with 4um placement halo -> rect.ll_x=41000:
    // 41000 - 20000 = 21000 > max(20000, pitch+width=13000), yet VSS_B at 42000
    // is blocked unless offset is included in perimeter_band (29000).
    // Also place a stripe at x=44000 (500nm from body 45000 < 1500nm PRL spacing)
    // to verify wide-metal PRL keepout cuts it at the macro body.
    add_stripe2("M10", 1.0, 12.0, 16.0);
    add_stripe2("M2", 1.0, 12.0, 16.0);
    add_stripe2("M_TOP", 1.0, 12.0, 16.0);
    addConnect("M99", "M10");
    addConnect("M10", "M2");
    addConnect("M2", "M_TOP");

    Instance macro;
    macro.set_name("macro_offset_prl");
    macro.set_macro(true);
    macro.set_placed(true);
    macro.set_bounding_rect(45000, 30000, 75000, 55000);
    macro.get_placement_halo_rect().set_rect(41000, 20000, 85000, 65000);
    // Simulate negative macro_routing_halo (-1um) shrunk rect -> must clamp to body + PRL spacing (1.5um).
    macro.get_routing_halo_rect().set_rect(46000, 31000, 74000, 54000);
    InstancePinShape obs_pin;
    obs_pin.set_pin_name("MACRO_TOP");
    obs_pin.set_layer_name("M2");
    obs_pin.set_rect(45000, 30000, 75000, 55000);
    macro.get_pin_shape_list().push_back(obs_pin);
    db2.get_instance_name_to_idx_map()[macro.get_name()] = 0;
    db2.get_instance_list().push_back(macro);

    addLine("VDD_A", "M99", PGSegmentType::kFollowPin, 20000, 72000, 100000, 72000, 400);
    addLine("VSS_B", "M99", PGSegmentType::kFollowPin, 20000, 78000, 100000, 78000, 400);

    for (const auto& [mname, pname, ntype] :
         {std::tuple{"offset_vdd_pad", "PWR", PGNetType::kPower}, std::tuple{"offset_vss_pad", "GND", PGNetType::kGround}}) {
      CellMaster pad;
      pad.set_name(mname);
      pad.set_width(10000);
      pad.set_height(10000);
      pad.set_pad(true);
      pad.get_pg_pin_types()[pname] = ntype;
      InstancePinShape bar;
      bar.set_pin_name(pname);
      bar.set_layer_name("M99");
      bar.set_core_port(true);
      bar.set_rect(9000, 1000, 10000, 9000);
      pad.get_pg_pin_shapes().push_back(bar);
      db2.get_cell_master_map()[pad.get_name()] = pad;
    }
    auto add_left_pad = [&](const std::string& name, const std::string& mname, const std::string& net, const std::string& pin, int32_t y) {
      Instance inst;
      inst.set_name(name);
      inst.set_master_name(mname);
      inst.set_coord(0, y);
      inst.set_width(10000);
      inst.set_height(10000);
      inst.set_bounding_rect(0, y, 10000, y + 10000);
      inst.set_orient(PlacementOrientation::kN);
      inst.set_placed(true);
      inst.set_io_cell_net_name(net);
      inst.set_io_cell_pin_name(pin);
      db2.get_instance_name_to_idx_map()[name] = static_cast<int32_t>(db2.get_instance_list().size());
      db2.get_instance_list().push_back(inst);
    };
    add_left_pad("pad_offset_vdd", "offset_vdd_pad", "VDD_A", "PWR", 32000);
    add_left_pad("pad_offset_vss", "offset_vss_pad", "VSS_B", "GND", 44000);

    FPI.resetPGViaAdjustment();
    FPPG.generate();

    std::ifstream rpt2(directory + "/io_core_connect.rpt");
    const std::string text2{std::istreambuf_iterator<char>(rpt2), std::istreambuf_iterator<char>()};
    passed = check(text2.find("Connected ports: 2\nUnresolved ports: 0\n") != std::string::npos,
                   "Large stripe offset must still open perimeter macro channel for both VDD and VSS")
             && passed;

    // Verify wide-metal PRL spacing (1500nm) keeps M10 stripes out of [43500, 76500] x [28500, 56500].
    bool prl_spacing_respected = true;
    for (const auto& segment : db2.get_pg_segment_list()) {
      if (segment.get_type() == PGSegmentType::kStripe && segment.get_layer_name() == "M10" && segment.is_vertical()) {
        const int32_t x_ur = segment.get_ur_x();
        const int32_t x_ll = segment.get_ll_x();
        const int32_t y1 = std::min(segment.get_start_y(), segment.get_end_y());
        const int32_t y2 = std::max(segment.get_start_y(), segment.get_end_y());
        if (x_ur > 45000 - 1500 && x_ll < 75000 + 1500 && y1 < 55000 + 1500 && y2 > 30000 - 1500) {
          prl_spacing_respected = false;
        }
      }
    }
    passed = check(prl_spacing_respected, "Zero/negative routing halo fallback must enforce wide-metal PRL spacing from macro body") && passed;

    FPI.adjustPGLineSegmentListByViaEnclosure();
    bool all_vias_covered = true;
    for (auto& seg : db2.get_pg_segment_list()) {
      if (seg.get_type() != PGSegmentType::kVia)
        continue;
      for (const auto& vshape : FPI.getPGViaShapes(seg)) {
        bool covered = false;
        for (const auto& line : db2.get_pg_segment_list()) {
          if (!line.is_line() || line.get_net_name() != seg.get_net_name() || line.get_layer_name() != vshape.get_layer_name())
            continue;
          if (line.get_ll_x() <= vshape.get_ll_x() && vshape.get_ur_x() <= line.get_ur_x() && line.get_ll_y() <= vshape.get_ll_y()
              && vshape.get_ur_y() <= line.get_ur_y()) {
            covered = true;
            break;
          }
        }
        if (!covered)
          all_vias_covered = false;
      }
    }
    passed = check(all_vias_covered, "Post-pruning via enclosure adjustment must cover all remaining and newly added vias") && passed;
  }

  // Sub-case 3: Flush core-boundary macro (body.ll_y == core.ll_y, zero interior
  // perimeter channel) blocking M10/M2, with wide shallow bottom/top IO bars
  // (16um wide x 1.5um deep) stepping up M10 -> M_TOP (6um wide vertical stripe)
  // inside the empty IO-to-core margin [10000, 20000] / [100000, 110000].
  {
    initFixture(directory);
    addLayer("M_TOP", 25, Direction::kVertical);
    auto& db3 = FPDM.getDatabase();
    db3.set_micron_dbu(1000);
    db3.set_manufacture_grid(5);
    db3.get_die().set_rect(0, 0, 120000, 120000);
    db3.get_core().set_rect(20000, 20000, 100000, 100000);
    db3.get_routing_layer_list()[db3.get_routing_layer_name_to_idx_map()["M10"]].set_max_width(10000);
    db3.get_routing_layer_list()[db3.get_routing_layer_name_to_idx_map()["M2"]].set_max_width(10000);
    db3.get_routing_layer_list()[db3.get_routing_layer_name_to_idx_map()["M_TOP"]].set_max_width(20000);

    auto& cfg3 = FPDM.getConfig();
    cfg3.pg_io_core_connect.enabled = true;
    cfg3.pg_io_core_connect.nets = {"VDD_A", "VSS_B"};
    cfg3.pg_io_core_connect.fail_on_unresolved = true;
    auto add_stripe3 = [&](const std::string& layer, double width, double pitch, double offset) {
      PGStripe s;
      s.set_layer_name(layer);
      s.set_width_micron(width);
      s.set_pitch_micron(pitch);
      s.set_offset_micron(offset);
      cfg3.pg_stripe_list.push_back(s);
    };
    add_stripe3("M10", 1.0, 16.0, 0.5);
    add_stripe3("M2", 1.0, 16.0, 0.5);
    add_stripe3("M_TOP", 6.0, 16.0, 0.5);
    addConnect("M99", "M10");
    addConnect("M10", "M2");
    addConnect("M2", "M_TOP");

    auto add_flush_macro = [&](const std::string& name, int32_t llx, int32_t lly, int32_t urx, int32_t ury) {
      Instance macro;
      macro.set_name(name);
      macro.set_macro(true);
      macro.set_placed(true);
      macro.set_coord(llx, lly);
      macro.set_width(urx - llx);
      macro.set_height(ury - lly);
      macro.set_orient(PlacementOrientation::kN);
      macro.set_bounding_rect(llx, lly, urx, ury);
      macro.get_placement_halo_rect().set_rect(llx - 5000, lly - 5000, urx + 5000, ury + 5000);
      macro.get_routing_halo_rect().set_rect(llx - 3000, lly - 3000, urx + 3000, ury + 3000);
      CellMaster master;
      master.set_name(name + "_master");
      master.set_width(urx - llx);
      master.set_height(ury - lly);
      InstancePinShape obs_m10;
      obs_m10.set_layer_name("M10");
      obs_m10.set_rect(0, 0, urx - llx, ury - lly);
      master.get_obstruction_shapes().push_back(obs_m10);
      db3.get_cell_master_map()[master.get_name()] = master;
      macro.set_master_name(master.get_name());
      db3.get_instance_name_to_idx_map()[name] = static_cast<int32_t>(db3.get_instance_list().size());
      db3.get_instance_list().push_back(macro);
    };
    add_flush_macro("flush_sram_bot", 20000, 20000, 100000, 45000);
    add_flush_macro("flush_sram_top", 20000, 75000, 100000, 100000);

    addLine("VDD_A", "M99", PGSegmentType::kFollowPin, 20000, 56000, 100000, 56000, 400);
    addLine("VSS_B", "M99", PGSegmentType::kFollowPin, 20000, 62000, 100000, 62000, 400);

    for (const auto& [mname, pname, ntype, top_side] :
         {std::tuple{"flush_bot_vdd", "PWR", PGNetType::kPower, false}, std::tuple{"flush_top_vss", "GND", PGNetType::kGround, true}}) {
      CellMaster pad;
      pad.set_name(mname);
      pad.set_width(24000);
      pad.set_height(10000);
      pad.set_pad(true);
      pad.get_pg_pin_types()[pname] = ntype;
      InstancePinShape bar;
      bar.set_pin_name(pname);
      bar.set_layer_name("M10");
      bar.set_core_port(true);
      // Shallow 1.5um normal depth x 20um tangential width (< 6um M_TOP width along normal, >= 6um along tangent).
      bar.set_rect(2000, top_side ? 0 : 8500, 22000, top_side ? 1500 : 10000);
      pad.get_pg_pin_shapes().push_back(bar);
      db3.get_cell_master_map()[pad.get_name()] = pad;
    }

    auto add_tb_pad = [&](const std::string& name, const std::string& mname, const std::string& net, const std::string& pin, int32_t x, int32_t y) {
      Instance inst;
      inst.set_name(name);
      inst.set_master_name(mname);
      inst.set_coord(x, y);
      inst.set_width(24000);
      inst.set_height(10000);
      inst.set_bounding_rect(x, y, x + 24000, y + 10000);
      inst.set_orient(PlacementOrientation::kN);
      inst.set_placed(true);
      inst.set_io_cell_net_name(net);
      inst.set_io_cell_pin_name(pin);
      db3.get_instance_name_to_idx_map()[name] = static_cast<int32_t>(db3.get_instance_list().size());
      db3.get_instance_list().push_back(inst);
    };
    add_tb_pad("pad_flush_bot_vdd", "flush_bot_vdd", "VDD_A", "PWR", 30000, 0);
    add_tb_pad("pad_flush_top_vss", "flush_top_vss", "VSS_B", "GND", 38000, 110000);

    FPI.resetPGViaAdjustment();
    FPPG.generate();

    std::ifstream rpt3(directory + "/io_core_connect.rpt");
    const std::string text3{std::istreambuf_iterator<char>(rpt3), std::istreambuf_iterator<char>()};
    passed = check(text3.find("Connected ports: 2\nUnresolved ports: 0\n") != std::string::npos,
                   "Flush core-boundary macros must connect wide shallow IO pads via step-up onto M_TOP")
             && passed;
    passed = check(text3.find("mode=step_up_extension") != std::string::npos && text3.find("segments=1") != std::string::npos,
                   "Flush core-boundary macro connection must use single-layer M_TOP step_up_extension mode")
             && passed;

    bool no_m10_iowire = true;
    bool has_bot_pin_via = false;
    bool has_top_pin_via = false;
    bool has_bot_top_iowire = false;
    bool has_top_top_iowire = false;
    for (const auto& seg : db3.get_pg_segment_list()) {
      if (seg.get_type() == PGSegmentType::kIoWire && seg.get_layer_name() == "M10") {
        no_m10_iowire = false;
      }
      if (seg.get_type() == PGSegmentType::kIoWire && seg.get_layer_name() == "M_TOP") {
        const int32_t y1 = std::min(seg.get_start_y(), seg.get_end_y());
        const int32_t y2 = std::max(seg.get_start_y(), seg.get_end_y());
        has_bot_top_iowire |= seg.get_net_name() == "VDD_A" && y1 == 8500 && y2 == 20000;
        has_top_top_iowire |= seg.get_net_name() == "VSS_B" && y1 == 100000 && y2 == 111500;
      }
      if (seg.get_type() == PGSegmentType::kVia && seg.get_bottom_layer_name() == "M10" && seg.get_top_layer_name() == "M_TOP") {
        has_bot_pin_via |= seg.get_net_name() == "VDD_A" && seg.get_start_y() >= 8500 && seg.get_start_y() <= 10000;
        has_top_pin_via |= seg.get_net_name() == "VSS_B" && seg.get_start_y() >= 110000 && seg.get_start_y() <= 111500;
      }
    }
    passed = check(no_m10_iowire && has_bot_pin_via && has_top_pin_via && has_bot_top_iowire && has_top_top_iowire,
                   "Step-up must punch M10->M_TOP stacked vias directly on IO pad pins and emit only single-layer M_TOP IOWIREs")
             && passed;
  }

  // Sub-case 4: Dedicated analog PAD <-> Macro PG routing (5-metal + RDL stack, 4 scattered
  // pairs, R180 PLL with full cut OBS, 1.7um PAD inner bar + buried outer rect, blocked
  // on-pin VIA4 fallback to M4 stub, >2-terminal warning, atomic rollback, pre-routed net).
  {
    idb::IdbLefService dedicated_lef;
    idb::IdbDefService dedicated_def(dedicated_lef.get_layout());
    dmInst->set_idb_lef_service(&dedicated_lef);
    dmInst->set_idb_def_service(&dedicated_def);
    FPInterface::destroyInst();

    auto* layout = dedicated_lef.get_layout();
    layout->set_manufacture_grid(5);
    layout->get_units()->set_microns_dbu(1000);
    auto* layers = layout->get_layers();

    auto add_idb_routing = [&](const std::string& name, int32_t order, idb::IdbLayerDirection dir, int32_t width, int32_t spacing, int32_t area,
                               int32_t max_w, double rpersq) {
      auto* rl = dynamic_cast<idb::IdbLayerRouting*>(layers->set_layer(name, "ROUTING"));
      layers->add_routing_layer(rl);
      rl->set_order(order);
      rl->set_direction(dir);
      rl->set_min_width(width);
      rl->set_max_width(max_w);
      rl->set_area(area);
      rl->set_resistance(rpersq);
      auto* sp = new idb::IdbLayerSpacing();
      sp->set_min_spacing(spacing);
      rl->get_spacing_list()->add_spacing(sp);
      return rl;
    };
    auto add_idb_via_rule = [&](idb::IdbLayerRouting* bot, const std::string& cut_name, idb::IdbLayerRouting* top, int32_t cut_sz, int32_t cut_sp,
                                int32_t pitch, int32_t bot_e1, int32_t bot_e2, int32_t top_e1, int32_t top_e2) {
      auto* cut = dynamic_cast<idb::IdbLayerCut*>(layers->set_layer(cut_name, "CUT"));
      layers->add_cut_layer(cut);
      cut->set_order((bot->get_order() + top->get_order()) / 2);
      cut->set_width(cut_sz);
      cut->add_spacing(new idb::IdbLayerCutSpacing(cut_sp));
      auto* rule = layout->get_via_rule_list()->add_via_rule_generate(top->get_name() + "_" + bot->get_name());
      rule->set_layer_bottom(bot);
      rule->set_layer_cut(cut);
      rule->set_layer_top(top);
      rule->set_cut_rect(-cut_sz / 2, -cut_sz / 2, cut_sz / 2, cut_sz / 2);
      rule->set_spacing(pitch, pitch);
      rule->get_enclosure_bottom()->set_overhang_1(bot_e1);
      rule->get_enclosure_bottom()->set_overhang_2(bot_e2);
      rule->get_enclosure_top()->set_overhang_1(top_e1);
      rule->get_enclosure_top()->set_overhang_2(top_e2);
      cut->set_via_rule_default(rule);
      cut->set_via_rule(rule);
    };

    auto* idb_m1 = add_idb_routing("MET1", 1, idb::IdbLayerDirection::kHorizontal, 100, 100, 52000, 10000, 0.2);
    auto* idb_m4 = add_idb_routing("MET4", 3, idb::IdbLayerDirection::kVertical, 100, 100, 52000, 10000, 0.0914);
    auto* idb_m5 = add_idb_routing("MET5", 5, idb::IdbLayerDirection::kHorizontal, 100, 100, 52000, 10000, 0.0914);
    auto* idb_m6 = add_idb_routing("MET6", 7, idb::IdbLayerDirection::kVertical, 400, 400, 400000, 20000, 0.0239);
    auto* idb_rdl = add_idb_routing("RDL", 9, idb::IdbLayerDirection::kHorizontal, 3000, 2000, 0, 100000, 0.0151);
    add_idb_via_rule(idb_m1, "VIA1", idb_m4, 90, 110, 200, 40, 5, 40, 5);
    add_idb_via_rule(idb_m4, "VIA4", idb_m5, 90, 110, 130, 40, 5, 40, 5);
    add_idb_via_rule(idb_m5, "VIA5", idb_m6, 360, 340, 1000, 100, 50, 500, 20);
    add_idb_via_rule(idb_m6, "VIA6", idb_rdl, 3000, 3000, 6000, 1500, 1500, 1500, 1500);

    std::unique_ptr<idb::IdbDefService> dedicated_def_holder;
    auto setup_dedicated_case = [&](bool block_pad_via4, bool add_third_terminal, bool impossible_net, bool preroute_avss) {
      FPInterface::destroyInst();
      dedicated_def_holder = std::make_unique<idb::IdbDefService>(dedicated_lef.get_layout());
      dmInst->set_idb_def_service(dedicated_def_holder.get());
      initFixture(directory);
      auto& db = FPDM.getDatabase();
      auto& cfg = FPDM.getConfig();
      db.set_micron_dbu(1000);
      db.set_manufacture_grid(5);
      db.get_routing_layer_list().clear();
      db.get_routing_layer_name_to_idx_map().clear();
      FPI.wrapRoutingLayerList();
      db.get_routing_layer_name_to_idx_map().clear();
      for (size_t i = 0; i < db.get_routing_layer_list().size(); ++i) {
        db.get_routing_layer_name_to_idx_map()[db.get_routing_layer_list()[i].get_name()] = static_cast<int32_t>(i);
      }

      // Die 420x420um, IO inner edge 119.5um -> [119.5, 300.5], core [150, 270] -> 30.5um perimeter channel.
      db.get_die().set_rect(0, 0, 420000, 420000);
      db.get_core().set_rect(150000, 150000, 270000, 270000);
      cfg.core_power_net = "VDD";
      cfg.core_ground_net = "VSS";
      cfg.macro_routing_halo = 3.0;
      cfg.pg_connect_list.clear();
      auto add_gc = [&](const std::string& net, const std::string& pin, bool pwr) {
        PGGlobalConnect gc;
        gc.set_net_name(net);
        gc.set_pin_name(pin);
        gc.set_net_type(pwr ? PGNetType::kPower : PGNetType::kGround);
        cfg.pg_connect_list.push_back(gc);
      };
      add_gc("VDD", "VDD", true);
      add_gc("VSS", "VSS", false);
      add_gc("VDDIO", "VDDD", true);
      add_gc("VSSIO", "VSSD", false);
      add_gc("DVDD_DRV", "DVDD_DRV", true);
      add_gc("DVSS_DRV", "DVSS_DRV", false);
      add_gc("PLL_AVDD", "AVDD", true);
      add_gc("PLL_AVSS", "AVSS", false);

      cfg.pg_io_core_connect.enabled = true;
      cfg.pg_io_core_connect.nets = {"VDD", "VSS"};
      cfg.pg_io_core_connect.fail_on_unresolved = false;
      auto add_scfg = [&](const std::string& layer, double w, double p, double off) {
        PGStripe s;
        s.set_layer_name(layer);
        s.set_width_micron(w);
        s.set_pitch_micron(p);
        s.set_offset_micron(off);
        cfg.pg_stripe_list.push_back(s);
      };
      add_scfg("MET4", 1.0, 16.0, 0.5);
      add_scfg("MET5", 1.0, 16.0, 0.5);
      add_scfg("MET6", 6.0, 16.0, 0.5);
      cfg.pg_layer_pair_list.clear();
      addConnect("MET1", "MET4");
      addConnect("MET4", "MET5");
      addConnect("MET5", "MET6");

      addLine("VDD", "MET1", PGSegmentType::kFollowPin, 150000, 240000, 270000, 240000, 400);
      addLine("VSS", "MET1", PGSegmentType::kFollowPin, 150000, 246000, 270000, 246000, 400);

      // PLL macro master (60x40um, placed R180 at (190, 180) -> [190..250, 180..220]).
      CellMaster pll;
      pll.set_name("PLL_TOP");
      pll.set_width(60000);
      pll.set_height(40000);
      pll.set_block(true);
      pll.get_pg_pin_types()["DVDD_DRV"] = PGNetType::kPower;
      pll.get_pg_pin_types()["DVSS_DRV"] = PGNetType::kGround;
      pll.get_pg_pin_types()["AVDD"] = PGNetType::kPower;
      pll.get_pg_pin_types()["AVSS"] = PGNetType::kGround;
      auto add_pll_pin = [&](const std::string& pin, int32_t llx, int32_t lly, int32_t urx, int32_t ury) {
        InstancePinShape s;
        s.set_pin_name(pin);
        s.set_layer_name("MET5");
        s.set_port_idx(0);
        s.set_rect(llx, lly, urx, ury);
        pll.get_pg_pin_shapes().push_back(s);
      };
      // In R180, local x=60000 maps to West edge x=190000; local x=0 maps to East edge x=250000.
      // Local y=[16000..20000] maps to y=[200000..204000] (cleanly inside the 7um slot between MET5 stripes 198.5 and 206.5).
      add_pll_pin("DVDD_DRV", 40000, 10000, 60000, 14000);  // West edge, 4um wide
      add_pll_pin("DVSS_DRV", 40000, 16000, 60000, 20000);  // West edge, 4um wide
      add_pll_pin("AVDD", 0, 26000, 60000, 30000);          // Both West & East, 4um wide
      add_pll_pin("AVSS", 0, 16000, 20000, 20000);          // East edge, 4um wide (clear slot)
      add_pll_pin("AVSS", 0, 10000, 20000, 14000);          // East edge, 4um wide (stripe-blocked stripe to verify selection)
      for (const char* rl : {"MET1", "MET4", "MET5", "MET6", "RDL"}) {
        InstancePinShape obs;
        obs.set_layer_name(rl);
        obs.set_rect(0, 0, 60000, 40000);
        pll.get_obstruction_shapes().push_back(obs);
        pll.get_obs_only_shapes().push_back(obs);
      }
      for (const char* cl : {"VIA1", "VIA4", "VIA5", "VIA6"}) {
        InstancePinShape cobs;
        cobs.set_layer_name(cl);
        cobs.set_rect(0, 0, 60000, 40000);
        pll.get_cut_obstruction_shapes().push_back(cobs);
      }
      db.get_cell_master_map()["PLL_TOP"] = pll;

      // Analog PAD masters PAD_ANA_VDD / PAD_ANA_VSS (30x119.5um, 1.7um inner bar + buried rect + VDD bar 1um behind).
      for (const auto& [mname, pname, pwr] :
           {std::tuple{"PAD_ANA_VDD", "AVDDI", true}, std::tuple{"PAD_ANA_VSS", "AVSSI", false}}) {
        CellMaster pad;
        pad.set_name(mname);
        pad.set_width(30000);
        pad.set_height(119500);
        pad.set_pad(true);
        pad.get_pg_pin_types()[pname] = pwr ? PGNetType::kPower : PGNetType::kGround;
        pad.get_pg_pin_types()["VDD"] = PGNetType::kPower;
        pad.get_pg_pin_types()["VDDD"] = PGNetType::kPower;
        pad.get_pg_pin_types()["VSSD"] = PGNetType::kGround;
        InstancePinShape inner_bar;
        inner_bar.set_pin_name(pname);
        inner_bar.set_layer_name("MET4");
        inner_bar.set_port_idx(0);
        inner_bar.set_rect(3790, 117800, 26210, 119500);
        pad.get_pg_pin_shapes().push_back(inner_bar);
        InstancePinShape buried_bar;
        buried_bar.set_pin_name(pname);
        buried_bar.set_layer_name("MET4");
        buried_bar.set_port_idx(0);
        buried_bar.set_rect(4500, 68600, 25500, 72415);
        pad.get_pg_pin_shapes().push_back(buried_bar);
        InstancePinShape vdd_bar;
        vdd_bar.set_pin_name("VDD");
        vdd_bar.set_layer_name("MET4");
        vdd_bar.set_port_idx(0);
        vdd_bar.set_rect(0, 113300, 30000, 116800);
        pad.get_pg_pin_shapes().push_back(vdd_bar);
        InstancePinShape obs_m4;
        obs_m4.set_layer_name("MET4");
        obs_m4.set_rect(0, 0, 30000, 119500);
        pad.get_obstruction_shapes().push_back(obs_m4);
        pad.get_obs_only_shapes().push_back(obs_m4);
        if (block_pad_via4) {
          InstancePinShape cobs;
          cobs.set_layer_name("VIA4");
          cobs.set_rect(0, 0, 30000, 119500);
          pad.get_cut_obstruction_shapes().push_back(cobs);
        }
        if (impossible_net && std::string(mname) == "PAD_ANA_VDD") {
          // Completely surround the PAD exit on MET4/MET5/MET6 with routing OBS.
          for (const char* bl : {"MET4", "MET5", "MET6"}) {
            InstancePinShape wall;
            wall.set_layer_name(bl);
            wall.set_rect(-5000, 119500, 35000, 155000);
            pad.get_obstruction_shapes().push_back(wall);
            pad.get_obs_only_shapes().push_back(wall);
          }
        }
        db.get_cell_master_map()[mname] = pad;
      }

      Instance pll_inst;
      pll_inst.set_name("i_pll");
      pll_inst.set_master_name("PLL_TOP");
      pll_inst.set_macro(true);
      pll_inst.set_placed(true);
      pll_inst.set_coord(190000, 180000);
      pll_inst.set_width(60000);
      pll_inst.set_height(40000);
      pll_inst.set_orient(PlacementOrientation::kS);
      pll_inst.set_bounding_rect(190000, 180000, 250000, 220000);
      pll_inst.get_placement_halo_rect().set_rect(160000, 150000, 270000, 235000);
      pll_inst.get_routing_halo_rect().set_rect(187000, 177000, 253000, 223000);
      db.get_instance_name_to_idx_map()["i_pll"] = static_cast<int32_t>(db.get_instance_list().size());
      db.get_instance_list().push_back(pll_inst);

      auto add_ana_pad = [&](const std::string& name, const std::string& master, int32_t x, int32_t y, PlacementOrientation orient, int32_t bw, int32_t bh) {
        Instance inst;
        inst.set_name(name);
        inst.set_master_name(master);
        inst.set_coord(x, y);
        inst.set_width(30000);
        inst.set_height(119500);
        inst.set_orient(orient);
        inst.set_bounding_rect(x, y, x + bw, y + bh);
        inst.set_placed(true);
        // Explicitly leave io_cell_net_name empty (as for signal-master analog pads).
        db.get_instance_name_to_idx_map()[name] = static_cast<int32_t>(db.get_instance_list().size());
        db.get_instance_list().push_back(inst);
      };
      add_ana_pad("pad_pll_avss", "PAD_ANA_VSS", 125000, 0, PlacementOrientation::kN, 30000, 119500);
      add_ana_pad("pad_pll_dvdd_drv", "PAD_ANA_VDD", 160000, 0, PlacementOrientation::kN, 30000, 119500);
      add_ana_pad("pad_pll_dvss_drv", "PAD_ANA_VSS", 300500, 220000, PlacementOrientation::kW, 119500, 30000);
      add_ana_pad("pad_pll_avdd", "PAD_ANA_VDD", 0, 260000, PlacementOrientation::kE, 119500, 30000);

      // Core VDD/VSS IO power pads on the Top edge so io_core_connect and power.ploc run alongside dedicated nets.
      for (const auto& [mname, pname, nname, pwr, px] :
           {std::tuple{"PAD_CORE_VDD", "VDD", "VDD", true, 160000}, std::tuple{"PAD_CORE_VSS", "VSS", "VSS", false, 200000}}) {
        CellMaster cpad;
        cpad.set_name(mname);
        cpad.set_width(30000);
        cpad.set_height(119500);
        cpad.set_pad(true);
        cpad.get_pg_pin_types()[pname] = pwr ? PGNetType::kPower : PGNetType::kGround;
        InstancePinShape bar;
        bar.set_pin_name(pname);
        bar.set_layer_name("MET4");
        bar.set_core_port(true);
        bar.set_rect(2000, 117800, 28000, 119500);
        cpad.get_pg_pin_shapes().push_back(bar);
        db.get_cell_master_map()[mname] = cpad;
        Instance inst;
        inst.set_name(std::string("pad_core_") + nname);
        inst.set_master_name(mname);
        inst.set_coord(px, 300500);
        inst.set_width(30000);
        inst.set_height(119500);
        inst.set_orient(PlacementOrientation::kS);
        inst.set_bounding_rect(px, 300500, px + 30000, 420000);
        inst.set_placed(true);
        inst.set_io_cell_net_name(nname);
        inst.set_io_cell_pin_name(pname);
        db.get_instance_name_to_idx_map()[inst.get_name()] = static_cast<int32_t>(db.get_instance_list().size());
        db.get_instance_list().push_back(inst);
      }

      // Explicit Verilog NETS bindings connecting each PAD terminal to its dedicated PG net.
      auto add_explicit_net = [&](const std::string& net_name, const std::string& pad_inst, const std::string& pad_pin, bool pwr) {
        Net n;
        n.set_name(net_name);
        n.set_pdn(true);
        n.set_power(pwr);
        n.set_ground(!pwr);
        NetPin np;
        np.set_instance_name(pad_inst);
        np.set_pin_name(pad_pin);
        np.set_placed(true);
        n.get_net_pin_list().push_back(np);
        n.set_pin_num(1);
        db.get_net_list().push_back(n);
      };
      add_explicit_net("DVDD_DRV", "pad_pll_dvdd_drv", "AVDDI", true);
      add_explicit_net("DVSS_DRV", "pad_pll_dvss_drv", "AVSSI", false);
      add_explicit_net("PLL_AVDD", "pad_pll_avdd", "AVDDI", true);
      add_explicit_net("PLL_AVSS", "pad_pll_avss", "AVSSI", false);

      if (add_third_terminal) {
        add_ana_pad("pad_pll_avss_extra", "PAD_ANA_VSS", 200000, 0, PlacementOrientation::kN, 30000, 119500);
        NetPin extra;
        extra.set_instance_name("pad_pll_avss_extra");
        extra.set_pin_name("AVSSI");
        extra.set_placed(true);
        db.get_net_list().back().get_net_pin_list().push_back(extra);
        db.get_net_list().back().set_pin_num(2);
      }

      if (preroute_avss) {
        auto* sp_net = dedicated_def_holder->get_design()->createOrFindSpecialNet("PLL_AVSS", idb::IdbConnectType::kGround);
        auto* sp_wire = sp_net->get_wire_list()->add_wire();
        auto* sp_seg = sp_wire->add_segment();
        sp_seg->set_layer(idb_m5);
        sp_seg->set_route_width(4000);
        sp_seg->add_point(140000, 130000);
        sp_seg->add_point(255000, 130000);
        sp_seg->set_bounding_box();
      }
    };

    // 4a. Normal 4 scattered dedicated PAD <-> R180 PLL pairs.
    setup_dedicated_case(false, false, false, false);
    FPI.resetPGViaAdjustment();
    FPPG.generate();

    const PlanarRect pll_body(190000, 180000, 250000, 220000);
    std::map<std::string, int32_t> seg_count;
    std::map<std::string, int32_t> via_count;
    bool no_rdl = true;
    bool no_stripe_on_dedicated = true;
    bool no_cut_in_pll = true;
    bool used_met6 = false;
    for (auto& seg : FPDM.getDatabase().get_pg_segment_list()) {
      const std::string& n = seg.get_net_name();
      if (n != "DVDD_DRV" && n != "DVSS_DRV" && n != "PLL_AVDD" && n != "PLL_AVSS") {
        continue;
      }
      ++seg_count[n];
      if (seg.get_type() == PGSegmentType::kStripe) {
        no_stripe_on_dedicated = false;
      }
      if (seg.is_line() && seg.get_layer_name() == "RDL") {
        no_rdl = false;
      }
      if (seg.is_line() && seg.get_layer_name() == "MET6") {
        used_met6 = true;
      }
      if (seg.get_type() == PGSegmentType::kVia) {
        ++via_count[n];
        for (const auto& cut : FPI.getPGViaCutShapes(seg)) {
          if (rectsPositiveOverlap(cut, pll_body)) {
            no_cut_in_pll = false;
          }
        }
      }
    }
    passed = check(seg_count["DVDD_DRV"] > 0 && seg_count["DVSS_DRV"] > 0 && seg_count["PLL_AVDD"] > 0 && seg_count["PLL_AVSS"] > 0,
                   "All 4 scattered dedicated analog PAD-to-PLL nets must be routed")
             && passed;
    passed = check(via_count["DVDD_DRV"] > 0 && via_count["DVSS_DRV"] > 0 && via_count["PLL_AVDD"] > 0 && via_count["PLL_AVSS"] > 0,
                   "Every dedicated net must include cross-layer via transitions")
             && passed;
    passed = check(no_rdl && no_stripe_on_dedicated && no_cut_in_pll,
                   "Dedicated routes must avoid RDL, emit non-stripe segments, and place zero cuts inside PLL cut OBS")
             && passed;
    passed = check(used_met6, "Resistance-aware dedicated routing should leverage low-resistance MET6 in empty perimeter channel") && passed;

    std::ifstream ploc_stream(directory + "/power.ploc");
    const std::string ploc_text{std::istreambuf_iterator<char>(ploc_stream), std::istreambuf_iterator<char>()};
    passed = check(ploc_text.find("PLL_AVDD") == std::string::npos && ploc_text.find("DVDD_DRV") == std::string::npos,
                   "power.ploc must remain unchanged and exclude dedicated analog nets")
             && passed;

    // 4b. Blocked on-pin VIA4 over PAD must fall back cleanly to inward MET4 stub.
    setup_dedicated_case(true, false, false, false);
    FPI.resetPGViaAdjustment();
    FPPG.generate();
    bool stub_via4_outside_pad = true;
    int32_t fallback_via4_count = 0;
    for (auto& seg : FPDM.getDatabase().get_pg_segment_list()) {
      if (seg.get_net_name() == "DVDD_DRV" && seg.get_type() == PGSegmentType::kVia && seg.get_bottom_layer_name() == "MET4") {
        ++fallback_via4_count;
        for (const auto& cut : FPI.getPGViaCutShapes(seg)) {
          if (cut.get_ll_y() < 119500) {
            stub_via4_outside_pad = false;
          }
        }
      }
    }
    passed = check(fallback_via4_count > 0 && stub_via4_outside_pad,
                   "Blocked on-pin VIA4 must fall back to an inward MET4 stub with VIA4 placed outside pad cut OBS")
             && passed;

    // Both pads must join the shared supply tree.
    setup_dedicated_case(false, true, false, false);
    FPI.resetPGViaAdjustment();
    FPPG.generate();
    int32_t avss_segs = 0;
    int32_t dvdd_segs = 0;
    for (const auto& seg : FPDM.getDatabase().get_pg_segment_list()) {
      if (seg.get_net_name() == "PLL_AVSS") ++avss_segs;
      if (seg.get_net_name() == "DVDD_DRV") ++dvdd_segs;
    }
    passed = check(avss_segs > 0 && dvdd_segs > 0, "A two-pad supply and an independent supply must both be routed") && passed;

    // 4d. Pre-existing routed SPECIALNET must be preserved (unclaimed by dedicated router).
    setup_dedicated_case(false, false, false, true);
    FPI.resetPGViaAdjustment();
    FPPG.generate();
    int32_t prerouted_avss_segs = 0;
    for (const auto& seg : FPDM.getDatabase().get_pg_segment_list()) {
      if (seg.get_net_name() == "PLL_AVSS") ++prerouted_avss_segs;
    }
    passed = check(prerouted_avss_segs == 0 && FPI.hasExistingPGRouting("PLL_AVSS"),
                   "Pre-routed dedicated SPECIALNET must be preserved without generating replacement segments")
             && passed;

    // A blocked supply must leave unrelated routes intact.
    setup_dedicated_case(false, false, true, false);
    FPI.resetPGViaAdjustment();
    bool threw_on_impossible = false;
    try {
      FPPG.generate();
    } catch (const std::runtime_error&) {
      threw_on_impossible = true;
    }
    std::set<std::string> committed_supplies;
    for (const auto& seg : FPDM.getDatabase().get_pg_segment_list()) {
      const std::string& n = seg.get_net_name();
      if (n == "DVDD_DRV" || n == "DVSS_DRV" || n == "PLL_AVDD" || n == "PLL_AVSS") {
        committed_supplies.insert(n);
      }
    }
    passed = check(threw_on_impossible && committed_supplies.size() == 2
                       && std::ranges::all_of(committed_supplies, [](const auto& name) { return name.find("VSS") != std::string::npos; }),
                   "Only the two independent ground supplies should survive blocked power pad exits")
             && passed;
  }

  FPInterface::destroyInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

}  // namespace ifp
