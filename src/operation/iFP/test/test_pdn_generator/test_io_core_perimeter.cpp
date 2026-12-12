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

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "PDNGenerator.hpp"
#include "idm.h"
#include "test_pdn_fixtures.hpp"

namespace ifp {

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
  addIDBViaRule(lef, "M2", "VIA_TOP", "T4");
  lef.get_layout()->set_manufacture_grid(5);

  initFixture(directory);
  addLayer("T4", 25, Direction::kVertical);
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
  add_stripe_cfg("T4", 1.0, 12.0, 1.5);
  addConnect("M99", "M10");
  addConnect("M10", "M2");
  addConnect("M2", "T4");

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
    addLayer("T4", 25, Direction::kVertical);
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
    add_stripe2("T4", 1.0, 12.0, 16.0);
    addConnect("M99", "M10");
    addConnect("M10", "M2");
    addConnect("M2", "T4");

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

  FPInterface::destroyInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

}  // namespace ifp
