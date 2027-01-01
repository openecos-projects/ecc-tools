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
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <tuple>

#include "DataManager.hpp"
#include "DieBuilder.hpp"
#include "FPInterface.hpp"
#include "IdbHalo.h"
#include "Logger.hpp"
#include "MPPlacementUtil.hpp"
#include "MacroPlacer.hpp"
#include "Utility.hpp"
#include "idm.h"

namespace ifp::mp {

void check(bool condition, const std::string& message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}

CellMaster& addMaster(Database& database, const std::string& name, int width, int height, bool block = false)
{
  auto& master = database.get_cell_master_map()[name];
  master.set_name(name);
  master.set_width(width);
  master.set_height(height);
  master.set_block(block);
  return master;
}

Instance& addCell(Database& database, const std::string& name, const std::string& type)
{
  const auto& master = database.get_cell_master_map().at(type);
  auto& cell = database.get_instance_list().emplace_back();
  cell.set_name(name);
  cell.set_master_name(type);
  cell.set_width(master.get_width());
  cell.set_height(master.get_height());
  cell.set_macro(master.get_block());
  cell.set_orient(PlacementOrientation::kN);
  return cell;
}

void place(Instance& cell, int coord_x, int coord_y)
{
  cell.set_placed(true);
  cell.set_coord(coord_x, coord_y);
  cell.set_bounding_rect(coord_x, coord_y, coord_x + cell.get_width(), coord_y + cell.get_height());
}

struct PlacementFixture
{
  PlacementFixture(int width, int height, int site_width)
  {
    DataManager::initInst();
    MacroPlacer::initInst();
    auto& config = FPDM.getConfig();
    config = Config{};
    config.macro_route_bottom_layer = "MET2";
    config.macro_route_top_layer = "MET5";
    config.macro_adaptive_halo_spacing = true;
    config.macro_dynamic_halo = true;
    config.macro_sole_layer_blockage = true;

    auto& database = FPDM.getDatabase();
    database.set_micron_dbu(1000);
    database.get_core().set_rect(0, 0, width, height);
    database.get_die().set_rect(0, 0, width, height);
    for (int idx = 6; idx >= 1; --idx) {
      auto& layer = database.get_routing_layer_list().emplace_back();
      layer.set_name("MET" + std::to_string(idx));
      layer.set_order(idx);
      layer.set_pitch_x(200);
      layer.set_pitch_y(200);
      layer.set_prefer_direction(idx % 2 ? Direction::kHorizontal : Direction::kVertical);
      database.get_routing_layer_name_to_idx_map()[layer.get_name()] = database.get_routing_layer_list().size() - 1;
    }
    auto& site = database.get_site_map()["SITE"];
    database.get_core().set_core_site_name("SITE");
    site.set_width(site_width);
    site.set_height(1400);
    for (int y = 0; y + site.get_height() <= height; y += site.get_height()) {
      auto& row = database.get_row_list().emplace_back();
      row.set_y(y);
      row.set_site_name("SITE");
      row.set_site_origin_x(0);
      row.set_rect(0, y, width, y + site.get_height());
    }
  }

  ~PlacementFixture()
  {
    MacroPlacer::destroyInst();
    FPInterface::destroyInst();
    DataManager::destroyInst();
    Utility::destroyInst();
    Logger::destroyInst();
  }
};

void testCornerInsetsAndStripeIndependence()
{
  PlacementFixture fixture(400000, 300000, 320);
  auto& database = FPDM.getDatabase();
  auto& config = FPDM.getConfig();
  const auto& site = database.get_site_map().at("SITE");
  auto& master = addMaster(database, "RAM", 60000, 40000, true);
  master.set_symmetry_x(true);
  master.set_signal_pin_count(112);
  master.get_signal_pin_shapes().emplace_back().set_rect(29500, 0, 30500, 500);
  for (int idx = 1; idx <= 4; ++idx) {
    auto& shape = master.get_obs_only_shapes().emplace_back();
    shape.set_layer_name("MET" + std::to_string(idx));
    shape.set_rect(0, 0, 60000, 40000);
  }
  place(addCell(database, "ram0", "RAM"), 10000, 100000);
  auto& top = database.get_cell_master_map()["RAM_TOP"];
  top = database.get_cell_master_map().at("RAM");
  top.set_name("RAM_TOP");
  top.get_signal_pin_shapes().front().set_rect(29500, 39500, 30500, 40000);
  addCell(database, "ram1", "RAM_TOP");
  addCell(database, "ram2", "RAM");
  addCell(database, "ram3", "RAM_TOP");
  addMaster(database, "logic", 250000, 200000);
  addCell(database, "stdcells", "logic");
  const auto plan = deriveAdaptiveHaloAndSpacing(database, config);
  check(plan.regime == "compact_asymmetric" && plan.nonpin_halo_um == 5.6 && plan.pin_halo_ref_um == 12.6, "Expected distinct compact pin and non-pin halos");
  const auto uncut_rows = database.get_row_list();
  const auto original = database.get_instance_list();
  auto run = [&](double pitch, double offset, int inset = 0) {
    database.get_instance_list() = original;
    config.pg_stripe_list.clear();
    if (pitch > 0) {
      auto& stripe = config.pg_stripe_list.emplace_back();
      stripe.set_layer_name("MET5");
      stripe.set_width_micron(1);
      stripe.set_pitch_micron(pitch);
      stripe.set_offset_micron(offset);
    }
    database.set_row_list(uncut_rows);
    database.set_new_row_list(uncut_rows);
    FPMP.placeMacros();
    FPMP.place();
    std::vector<std::tuple<PlanarRect, PlacementOrientation, PlanarRect>> slots;
    for (const auto& cell : database.get_instance_list()) {
      if (!cell.get_macro()) {
        continue;
      }
      check(cell.get_placed() && cell.get_fixed(), "Unplaced macro " + cell.get_name());
      check(cell.get_x() % site.get_width() == 0 && cell.get_y() % site.get_height() == 0, "Off-grid corner placement");
      check((cell.get_x() == inset || cell.get_x() == 339840 - inset) && (cell.get_y() == inset || cell.get_y() == 259000 - inset),
            "Corner is not at the expected inset from the outermost legal grid point");
      slots.emplace_back(cell.get_bounding_rect(), cell.get_orient(), cell.get_placement_halo_rect());
    }
    return slots;
  };
  auto& logic = database.get_cell_master_map().at("logic");
  logic.set_width(100000);
  const auto spacious = deriveAdaptiveHaloAndSpacing(database, config);
  check(spacious.edge_inset_um == 11.2, "Expected an eight-row inset in a spacious core");
  const int inset_dbu = std::lround(spacious.edge_inset_um * database.get_micron_dbu());
  config.macro_adaptive_halo_spacing = false;
  run(0, 0);
  config.macro_adaptive_halo_spacing = true;
  run(0, 0, inset_dbu);
  for (const auto& cell : database.get_instance_list()) {
    if (!cell.get_macro()) {
      continue;
    }
    const auto& halo = cell.get_placement_halo_rect();
    check((cell.get_x() == inset_dbu ? halo.get_ll_x() == 0 : halo.get_ur_x() == database.get_core().get_ur_x())
              && (cell.get_y() == inset_dbu ? halo.get_ll_y() == 0 : halo.get_ur_y() == database.get_core().get_ur_y()),
          "A sliver remains between a corner halo and the core wall");
  }
  logic.set_width(250000);
  const auto reference = run(0, 0);
  const auto reference_rows = database.get_row_list();
  check(reference.size() == 4 && !reference_rows.empty(), "Expected four placed macros and usable rows");
  for (const auto& [pitch, offset] : {std::pair{16.0, 0.5}, std::pair{24.0, 7.0}}) {
    check(run(pitch, offset) == reference && database.get_row_list() == reference_rows, "Stripe settings affected placement, halos or row cuts");
  }
  const double dbu = database.get_micron_dbu();
  auto pins_on_top = [](const Instance& cell) { return (cell.get_master_name() == "RAM_TOP") != (cell.get_orient() == PlacementOrientation::kFS); };
  const auto& blockages = database.get_macro_routing_blockage_list();
  check(blockages.size() == reference.size(), "Expected one sole-layer blockage per macro");
  for (const auto& cell : database.get_instance_list()) {
    if (!cell.get_macro()) {
      continue;
    }
    const auto& body = cell.get_bounding_rect();
    const auto& halo = cell.get_placement_halo_rect();
    for (const auto& row : database.get_row_list()) {
      check(row.get_ur_y() <= halo.get_ll_y() || row.get_ll_y() >= halo.get_ur_y() || row.get_ur_x() <= halo.get_ll_x() || row.get_ll_x() >= halo.get_ur_x(),
            "Usable row crosses the dynamic halo of " + cell.get_name());
    }
    // Use the wider margin because the core wall clips the outer halo.
    const double nonpin = std::max(body.get_ll_x() - halo.get_ll_x(), halo.get_ur_x() - body.get_ur_x()) / dbu;
    const double pin = (pins_on_top(cell) ? halo.get_ur_y() - body.get_ur_y() : body.get_ll_y() - halo.get_ll_y()) / dbu;
    check(nonpin == plan.nonpin_halo_um && nonpin <= 6.0 && pin > nonpin, "Compact asymmetric halo for " + cell.get_name());
    check(std::any_of(blockages.begin(), blockages.end(),
                      [&](const auto& blockage) { return blockage.layer_name == "MET5" && blockage.except_pg_net && blockage.rect == body; }),
          "Missing MET5 EXCEPTPGNET blockage for " + cell.get_name());
  }

  auto checkSeam = [&](int neighbor_x, int outer_halo) {
    for (auto& cell : database.get_instance_list()) {
      if (cell.get_macro() && cell.get_x() > 0) {
        place(cell, neighbor_x, cell.get_y());
      }
    }
    database.set_row_list(uncut_rows);
    database.set_new_row_list(uncut_rows);
    FPMP.place();
    check(!database.get_row_list().empty(), "Row cutting removed the open core");
    for (const auto& row : database.get_row_list()) {
      if (row.get_ll_y() < 40000 || row.get_ur_y() > 259000) {
        check(row.get_ll_x() >= neighbor_x + 60000, "Sliver row survived between adjacent macros");
      }
    }
    for (const auto& cell : database.get_instance_list()) {
      if (cell.get_macro() && cell.get_x() > 0) {
        const auto& halo = cell.get_placement_halo_rect();
        check(halo.get_ll_x() <= (60000 + neighbor_x) / 2 && halo.get_ur_x() == neighbor_x + 60000 + outer_halo,
              "Closing the seam must preserve the outer non-pin halo");
      }
    }
  };
  const int neighbor_x = std::ceil((60000 + plan.spacing_um * dbu) / site.get_width()) * site.get_width();
  checkSeam(neighbor_x, 5600);

  // The 29.92 um gap falls within the 33.6 um seam limit even with a 3 um base halo.
  config.macro_adaptive_halo_spacing = false;
  config.macro_placement_halo = 3;
  checkSeam(89920, 3000);
}

void testPreFixedPllWithHalo()
{
  PlacementFixture fixture(1500000, 1500000, 200);
  auto& database = FPDM.getDatabase();
  const auto& config = FPDM.getConfig();
  const auto& site = database.get_site_map().at("SITE");
  addMaster(database, "PLL", 200000, 200000, true);
  auto& ram = addMaster(database, "RAM", 64000, 32000, true);
  ram.set_signal_pin_count(112);
  ram.get_signal_pin_shapes().emplace_back().set_rect(29500, 0, 30500, 500);
  const PlanarRect imported(-10000, 1270000, 230000, 1510000);
  auto& pll = addCell(database, "pll", "PLL");
  place(pll, 10000, 1290000);
  pll.set_fixed(true);
  pll.set_imported_placement_halo_rect(imported);
  pll.set_has_imported_placement_halo(true);
  for (int i = 0; i < 12; ++i) {
    addCell(database, "cluster" + std::to_string(i / 3) + ".mem.slice" + std::to_string(i % 3), "RAM");
  }
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  struct RestoreDesign
  {
    idb::IdbDefService* previous = dmInst->get_idb_def_service();
    ~RestoreDesign() { dmInst->set_idb_def_service(previous); }
  } restore;
  dmInst->set_idb_def_service(&def);
  for (const auto& [name, master] : database.get_cell_master_map()) {
    auto* type = lef.get_layout()->get_cell_master_list()->set_cell_master(name);
    type->set_type(idb::CellMasterType::kBlock);
    type->set_width(master.get_width());
    type->set_height(master.get_height());
    for (const auto& cell : database.get_instance_list()) {
      if (cell.get_master_name() == name) {
        auto* inst = def.get_design()->get_instance_list()->add_instance(cell.get_name());
        inst->set_cell_master(type);
        inst->set_status_unplaced();
      }
    }
  }
  auto* fixed = def.get_design()->get_instance_list()->find_instance("pll");
  fixed->set_status_fixed();
  fixed->set_orient(idb::IdbOrient::kN_R0);
  fixed->set_coodinate(10000, 1290000);
  auto* halo = fixed->set_halo();
  halo->set_extend_lef(20000);
  halo->set_extend_bottom(20000);
  halo->set_extend_right(20000);
  halo->set_extend_top(20000);
  FPI.wrapInstanceList();
  const auto plan = deriveAdaptiveHaloAndSpacing(database, config);
  FPMP.placeMacros();
  FPMP.place();
  const double dbu = database.get_micron_dbu();
  auto to_um = [dbu](const PlanarRect& r) { return Box{r.get_ll_x() / dbu, r.get_ll_y() / dbu, r.get_ur_x() / dbu, r.get_ur_y() / dbu}; };
  const FixedObstacle obstacle{"pll", {10, 1290, 210, 1490}, to_um(imported), true};
  const auto keepout = obstacleKeepout(obstacle, plan.spacing_um, plan.pin_halo_ref_um);
  Macros placed;
  for (const auto& cell : database.get_instance_list()) {
    check(cell.get_fixed() && cell.get_placed(), "Expected a placed FIXED macro");
    if (cell.get_name() == "pll") {
      check(cell.get_x() == 10000 && cell.get_y() == 1290000 && cell.get_orient() == PlacementOrientation::kN && !cell.is_placement_updated(),
            "Placement moved or rewrote the PLL");
      check(cell.has_imported_placement_halo() && cell.get_imported_placement_halo_rect() == imported && cell.get_placement_halo_rect() == imported,
            "PLL halo was clipped or regenerated");
      continue;
    }
    const auto body = to_um(cell.get_bounding_rect());
    check(cell.get_y() % site.get_height() == 0 && cell.get_x() % site.get_width() == 0, "Off-grid SRAM beside PLL");
    check(!boxesOverlap(body, keepout) && !boxesOverlap(to_um(cell.get_placement_halo_rect()), obstacle.halo_um), "SRAM reached the imported PLL halo");
    auto& item = placed.emplace_back();
    item.x = body[0];
    item.y = body[1];
    item.w = 64;
    item.h = 32;
    item.orient = cell.get_orient();
  }
  check(database.get_instance_list().size() == 13 && placed.size() == 12 && checkGeometry(placed, {0, 0, 1500, 1500}, plan.spacing_um, {keepout}),
        "Illegal SRAM corner placement");
  for (const auto& row : database.get_row_list()) {
    check(!boxesOverlap(to_um(row), obstacle.halo_um), "Usable row crosses the PLL halo");
  }
  FPI.outputMacroPlacement();
  FPI.outputMacroHalo();
  check(fixed->is_fixed() && fixed->get_coordinate()->get_x() == 10000 && fixed->get_coordinate()->get_y() == 1290000
            && fixed->get_orient() == idb::IdbOrient::kN_R0 && halo->get_extend_lef() == 20000 && halo->get_extend_bottom() == 20000
            && halo->get_extend_right() == 20000 && halo->get_extend_top() == 20000,
        "IDB roundtrip changed the fixed PLL or its halo");
  FPI.wrapInstanceList();
  const auto before = database.get_instance_list();
  FPMP.placeMacros();
  for (size_t i = 0; i < before.size(); ++i) {
    const auto& after = database.get_instance_list()[i];
    check(after.get_fixed() && after.get_placed() && after.get_bounding_rect() == before[i].get_bounding_rect() && after.get_orient() == before[i].get_orient()
              && after.is_placement_updated() == before[i].is_placement_updated(),
          "All-fixed placement must be a no-op");
  }
}

void testCornerEscapeUnfoldingFlow()
{
  PlacementFixture fixture(6000000, 6000000, 200);
  auto& database = FPDM.getDatabase();
  for (auto& layer : database.get_routing_layer_list()) {
    layer.set_pitch_x(400);
    layer.set_pitch_y(400);
  }
  auto& ram = addMaster(database, "HIGH_PIN_SRAM", 120000, 40000, true);
  ram.set_signal_pin_count(450);
  ram.get_signal_pin_shapes().emplace_back().set_rect(59500, 0, 60500, 500);
  for (int layer_idx = 1; layer_idx <= 4; ++layer_idx) {
    auto& obs = ram.get_obs_only_shapes().emplace_back();
    obs.set_layer_name("MET" + std::to_string(layer_idx));
    obs.set_rect(0, 0, 120000, 40000);
  }
  auto& small = addMaster(database, "SMALL_SRAM", 80000, 40000, true);
  small.set_signal_pin_count(32);
  small.get_signal_pin_shapes().emplace_back().set_rect(39500, 0, 40500, 500);
  // Keep memories per group < 4 to exercise corner_groups.
  for (int bank = 0; bank < 2; ++bank) {
    for (int i = 0; i < 8; ++i) {
      addCell(database, "bank_bl.m" + std::to_string(bank) + ".sram" + std::to_string(i), "HIGH_PIN_SRAM");
    }
  }
  for (const char* prefix : {"aux_br", "aux_tl", "aux_tr"}) {
    for (int bank = 0; bank < 2; ++bank) {
      for (int i = 0; i < 2; ++i) {
        addCell(database, std::string(prefix) + ".m" + std::to_string(bank) + ".sram" + std::to_string(i), "SMALL_SRAM");
      }
    }
  }
  addMaster(database, "logic", 2000000, 2000000);
  addCell(database, "stdcells", "logic");

  FPMP.placeMacros();
  FPMP.place();

  int xl = INT32_MAX, yl = INT32_MAX, xh = INT32_MIN, yh = INT32_MIN;
  int high_pin_count = 0;
  for (const auto& cell : database.get_instance_list()) {
    if (!cell.get_macro()) {
      continue;
    }
    check(cell.get_placed() && cell.get_fixed(), "Macro must be placed and fixed: " + cell.get_name());
    if (cell.get_master_name() == "HIGH_PIN_SRAM") {
      ++high_pin_count;
      const auto& body = cell.get_bounding_rect();
      xl = std::min(xl, body.get_ll_x());
      yl = std::min(yl, body.get_ll_y());
      xh = std::max(xh, body.get_ur_x());
      yh = std::max(yh, body.get_ur_y());
    }
    const auto& halo = cell.get_placement_halo_rect();
    for (const auto& row : database.get_row_list()) {
      check(row.get_ur_y() <= halo.get_ll_y() || row.get_ll_y() >= halo.get_ur_y() || row.get_ur_x() <= halo.get_ll_x() || row.get_ll_x() >= halo.get_ur_x(),
            "Usable row crosses dynamic halo of " + cell.get_name());
    }
  }
  check(high_pin_count == 16 && !database.get_row_list().empty(), "Expected 16 high-pin macros and surviving rows");
  check((xh - xl) <= 130000 || (yh - yl) <= 50000, "High-pin blocked macro bank must unfold into a single-column tower or single-row strip");
}

void testBufferAccessUnfoldingFlow()
{
  PlacementFixture fixture(5400000, 5400000, 200);
  auto& database = FPDM.getDatabase();
  const auto& config = FPDM.getConfig();
  auto& low_pin = addMaster(database, "LOW_PIN_SRAM", 200000, 200000, true);
  low_pin.set_signal_pin_count(32);
  low_pin.get_signal_pin_shapes().emplace_back().set_rect(99500, 0, 100500, 500);
  for (int layer_idx = 1; layer_idx <= 4; ++layer_idx) {
    auto& obs = low_pin.get_obs_only_shapes().emplace_back();
    obs.set_layer_name("MET" + std::to_string(layer_idx));
    obs.set_rect(0, 0, 200000, 200000);
  }
  auto add_stdcell = [&](const std::string& name, int width, int height, bool sequential, int input_pins, int output_pins) {
    auto& master = addMaster(database, name, width, height, false);
    master.set_sequential(sequential);
    master.set_signal_pin_count(input_pins + output_pins);
    master.get_pg_pin_types()["VDD"] = PGNetType::kPower;
    master.get_pin_directions()["VDD"] = IOPinDirection::kInOut;
    for (int i = 0; i < input_pins; ++i) {
      master.get_pin_directions()["A" + std::to_string(i)] = IOPinDirection::kInput;
    }
    for (int i = 0; i < output_pins; ++i) {
      master.get_pin_directions()["Y" + std::to_string(i)] = IOPinDirection::kOutput;
    }
  };
  for (int i = 0; i < 19; ++i) {
    add_stdcell("BUF_" + std::to_string(i), 800 + i * 200, 1400, false, 1, 1);
  }
  add_stdcell("DLY_OUTLIER", 20000, 1400, false, 1, 1);
  add_stdcell("DFF_WIDE", 12000, 1400, true, 1, 1);
  add_stdcell("NAND_WIDE", 10000, 1400, false, 2, 1);
  add_stdcell("DOUBLE_H", 10000, 2800, false, 1, 1);

  for (int i = 0; i < 36; ++i) {
    addCell(database, "g_bl.m0.sram" + std::to_string(i), "LOW_PIN_SRAM");
  }
  for (int i = 0; i < 2; ++i) {
    addCell(database, "g_bl.m1.sram" + std::to_string(i), "LOW_PIN_SRAM");
  }
  for (const char* prefix : {"g_br", "g_tl", "g_tr"}) {
    for (int bank = 0; bank < 2; ++bank) {
      for (int i = 0; i < 2; ++i) {
        addCell(database, std::string(prefix) + ".m" + std::to_string(bank) + ".sram" + std::to_string(i), "LOW_PIN_SRAM");
      }
    }
  }
  addMaster(database, "logic", 2000000, 2000000);
  addCell(database, "stdcells", "logic");

  const auto original_instances = database.get_instance_list();
  const auto uncut_rows = database.get_row_list();
  auto set_layer_rc = [&](double r_scale) {
    for (auto& layer : database.get_routing_layer_list()) {
      layer.set_wire_width(100);
      if (layer.get_name() == "MET4") {
        layer.set_resistance_per_sq(0.1 * r_scale);
        layer.set_capacitance_per_sq_um(0.002);
        layer.set_edge_capacitance_per_um(0.000075);
      } else if (layer.get_name() == "MET5") {
        layer.set_resistance_per_sq(0.1 * r_scale);
        layer.set_capacitance_per_sq_um(0.001);
        layer.set_edge_capacitance_per_um(0.00005);
      }
    }
  };
  set_layer_rc(1.0);
  const auto plan = deriveAdaptiveHaloAndSpacing(database, config);
  std::string reach_source;
  const auto auto_reach = resolveBufferReach(config, plan, &reach_source);
  check(auto_reach.has_value() && std::abs(*auto_reach - 500.0) < 1e-6 && reach_source == "lef_rc_model(MET4+MET5)",
        "Auto buffer reach must derive 500.0 um from synthetic MET4/MET5 RC");

  auto run_flow = [&](double r_scale) {
    database.get_instance_list() = original_instances;
    database.set_row_list(uncut_rows);
    database.set_new_row_list(uncut_rows);
    set_layer_rc(r_scale);
    const auto active_plan = deriveAdaptiveHaloAndSpacing(database, config);
    const auto access_context = buildBufferAccessContext(database, config, active_plan, 0);
    FPMP.placeMacros();
    Macros placed;
    std::vector<std::pair<int, int>> coords;
    for (const auto& cell : database.get_instance_list()) {
      if (!cell.get_macro()) {
        continue;
      }
      coords.emplace_back(cell.get_x(), cell.get_y());
      MPMacro macro;
      macro.name = cell.get_name();
      macro.master_name = cell.get_master_name();
      macro.x = cell.get_x() / 1000.0;
      macro.y = cell.get_y() / 1000.0;
      macro.w = cell.get_width() / 1000.0;
      macro.h = cell.get_height() / 1000.0;
      macro.orient = cell.get_orient();
      macro.pin_side = "bottom";
      macro.pin_count = 32;
      placed.push_back(std::move(macro));
    }
    const auto predicted = evaluateBufferAccess(placed, *access_context, *auto_reach, false);
    FPMP.place();
    const auto actual = evaluateBufferAccessOnRows(placed, database.get_row_list(), database, *access_context, *auto_reach, false);
    check(std::abs(predicted.max_distance_um - actual.max_distance_um) <= 1e-6 && predicted.band_count == actual.band_count,
          "Predicted buffer-access depth must match post-cutRowList actual rows");
    return std::pair{actual, coords};
  };

  const auto [off_access, off_coords] = run_flow(0.0);
  check(!resolveBufferReach(config, deriveAdaptiveHaloAndSpacing(database, config), &reach_source).has_value() && reach_source == "disabled_no_rc",
        "Missing Tech LEF R/C must report disabled_no_rc");
  check(off_access.max_distance_um > *auto_reach && off_access.violating_count > 0,
        "Disabled buffer reach should leave deep low-pin SRAM block buried past RC reach");

  const auto [auto_access, auto_coords] = run_flow(1.0);
  check(auto_access.has_capacity && auto_access.max_distance_um <= *auto_reach + kEps && auto_access.violating_count == 0,
        "Auto Tech LEF RC reach must unfold buried low-pin SRAM block within reach");

  const auto [fast_access, fast_coords] = run_flow(0.0625);
  check(fast_coords == off_coords && fast_access.has_capacity, "Fast path must not perturb an already-accessible placement");
}

void testMacroSymmetry()
{
  using O = PlacementOrientation;
  MPMacro item;
  item.sym_x = item.sym_y = false;
  item.pin_side = "bottom";
  const Box core{0, 0, 100, 100};
  check(orientMacroInward(item, core, false) == O::kN, "A master without symmetry must stay unmirrored");
  MPMacro slot;
  slot.orient = O::kFS;
  item.copySlot(slot);
  check(item.orient == O::kN, "A slot cannot grant a disallowed orientation");
  for (int mask = 0; mask < 8; ++mask) {
    item.sym_x = mask & 1;
    item.sym_y = mask & 2;
    item.sym_r90 = mask & 4;
    check(isOrientationAllowed(item, O::kN) && isOrientationAllowed(item, O::kFS) == item.sym_x
              && isOrientationAllowed(item, O::kFN) == item.sym_y && isOrientationAllowed(item, O::kS) == (mask == 3 || mask >= 4)
              && isOrientationAllowed(item, O::kW) == item.sym_r90 && isOrientationAllowed(item, O::kE) == item.sym_r90
              && isOrientationAllowed(item, O::kFW) == (mask > 4) && isOrientationAllowed(item, O::kFE) == (mask > 4),
          "Macro symmetry must constrain every orientation");
  }
}

void testArrayChannels(bool auto_size, bool dynamic)
{
  PlacementFixture fixture(1000000, 1200000, 200);
  auto& db = FPDM.getDatabase();
  auto& config = FPDM.getConfig();
  config.macro_dynamic_halo = dynamic;
  for (auto& layer : db.get_routing_layer_list()) {
    layer.set_wire_width(100);
    layer.set_resistance_per_sq(1.0);
    layer.set_capacitance_per_sq_um(100.0 / (120.0 * 120.0));
  }
  auto& master = addMaster(db, "SRAM_MACRO", 75000, 56000, true);
  master.set_signal_pin_count(32);
  master.get_signal_pin_shapes().emplace_back().set_rect(37000, 0, 38000, 500);
  for (int i = 0; i < 48; ++i) {
    addCell(db, "bank_" + std::to_string(i), "SRAM_MACRO");
  }
  if (auto_size) {
    config.die_mode = DieMode::kDieUtil;
    config.die_utilization = 0.95;
    config.die_aspect_ratio = 1.0;
    config.die_site_name = "SITE";
    db.set_cell_area(48 * 75 * 56);
    DieBuilder::initInst();
    FPDB.build();
    DieBuilder::destroyInst();
  }
  const auto plan = deriveAdaptiveHaloAndSpacing(db, config);
  const double reach = resolveBufferReach(config, plan).value_or(0);
  check(std::abs(reach - 120) < kEps, "Expected the synthetic array to need channels every two banks");
  const auto access = buildBufferAccessContext(db, config, plan, 0);
  FPMP.placeMacros();
  Macros placed;
  std::set<int> xs, ys;
  for (const auto& cell : db.get_instance_list()) {
    check(cell.get_placed() && cell.get_orient() == PlacementOrientation::kN, "Array placement must honor missing master symmetry");
    xs.insert(cell.get_x());
    ys.insert(cell.get_y());
    auto& macro = placed.emplace_back();
    macro.master_name = cell.get_master_name();
    macro.x = cell.get_x() / 1000.;
    macro.y = cell.get_y() / 1000.;
    macro.w = 75;
    macro.h = 56;
    macro.pin_side = "bottom";
  }
  check(xs.size() >= 4 && ys.size() >= 4, "Expected a deep multi-column array");
  FPMP.place();
  const auto& rows = db.get_row_list();
  const auto metrics = evaluateBufferAccessOnRows(placed, rows, db, *access, reach, false);
  check(metrics.has_capacity && metrics.violating_count == 0, "Every macro must remain within reach of a live row");
  auto liveGaps = [&](const std::set<int>& coords, bool vertical) {
    int live = 0;
    for (auto it = std::next(coords.begin()); it != coords.end(); ++it) {
      int lo = *std::prev(it) + (vertical ? 56000 : 75000);
      live += std::ranges::any_of(rows, [&](const Row& row) {
        return vertical ? row.get_ll_y() >= lo && row.get_ur_y() <= *it && row.get_width() == db.get_core().get_width()
                        : row.get_ll_x() >= lo && row.get_ur_x() <= *it && row.get_width() >= 2800;
      });
    }
    return live;
  };
  check(liveGaps(xs, false) >= int(xs.size() - 1) / 2 && liveGaps(ys, true) >= int(ys.size() - 1) / 2,
        "Both periodic avenues and horizontal channels must survive row cutting");
}

void testWallChannels()
{
  PlacementFixture fixture(900000, 600000, 200);
  auto& db = FPDM.getDatabase();
  auto& config = FPDM.getConfig();
  addMaster(db, "MEM", 75000, 56000, true);
  Macros macros;
  for (int group = 0; group < 5; ++group) {
    for (int bank = 0; bank < (group == 4 ? 4 : 8); ++bank) {
      auto& item = macros.emplace_back();
      item.name = "group" + std::to_string(group) + ".bank" + std::to_string(bank) + ".mem";
      item.master_name = "MEM";
      item.w = 75;
      item.h = 56;
      addCell(db, item.name, item.master_name);
    }
  }
  const auto plan = deriveAdaptiveHaloAndSpacing(db, config);
  const auto access = buildBufferAccessContext(db, config, plan, 30001);
  DrcAwareOptions opts;
  configureMacroSpacing(opts, plan, config);
  opts.core_um = {0, 0, 900, 600};
  opts.grid = {1000, 5};
  opts.site_width_um = 0.2;
  opts.buffer_reach_um = 120;
  opts.buffer_access = access.get();
  const auto result = placeDrcAware(macros, opts);
  check(result.strategy == "k_array_wall_overflow", "Expected three overflow banks along the side walls");
  const auto metrics = evaluateBufferAccess(result.macros, *access, 120, false);
  check(metrics.has_capacity && metrics.violating_count == 0, "Wall arrays must retain buffer access after reserving the power channel");
  const auto channels = arrayChannels(opts);
  check(channels.gap_x >= 2 * opts.halo_um + 30.2, "Avenues must accommodate the power channel rounded up to whole sites");
  for (int group : {2, 3}) {
    std::set<double> levels;
    for (int i = 8 * group; i < 8 * (group + 1); ++i) {
      levels.insert(result.macros[i].y);
    }
    check(levels.size() == 4 && *std::next(levels.begin(), 2) - *std::next(levels.begin()) >= 56 + channels.gap_y - kEps,
          "The middle seam in a four-row wall array must remain open");
  }
}

void testDieUtilPlacedBounds()
{
  PlacementFixture fixture(100000, 100000, 200);
  auto& db = FPDM.getDatabase();
  auto& config = FPDM.getConfig();
  config.die_mode = DieMode::kDieUtil;
  config.die_site_name = "SITE";
  config.die_utilization = 1;
  config.die_aspect_ratio = 1;
  config.die_margin_left_micron = config.die_margin_bottom_micron = 2.001;
  config.macro_adaptive_halo_spacing = false;
  config.macro_dynamic_halo = false;
  db.set_manufacture_grid(5);
  db.set_cell_area(10000);
  addMaster(db, "SRAM_MACRO", 140000, 40000, true);
  auto& macro = addCell(db, "bank", "SRAM_MACRO");
  macro.set_placed(true);
  macro.set_fixed(true);
  macro.set_orient(PlacementOrientation::kW);
  macro.set_coord(40000, 30000);
  macro.set_bounding_rect(40000, 30000, 80000, 170000);
  macro.set_has_imported_placement_halo(true);
  macro.set_imported_placement_halo_rect(PlanarRect(38000, 28000, 82000, 175001));
  addMaster(db, "BUF", 200, 1400);
  place(addCell(db, "buf", "BUF"), 111000, 2005);
  addMaster(db, "PAD_SIG", 20000, 20000).set_pad(true);
  place(addCell(db, "pad", "PAD_SIG"), 220000, 220000);
  DieBuilder::initInst();
  FPDB.build();
  DieBuilder::destroyInst();
  const auto& core = db.get_core();
  check(core.get_ur_x() >= 111200 && core.get_ur_x() < 111400 && core.get_ur_y() >= 175001 && core.get_ur_y() < 176401,
        "Rebuilt core must cover the placed cell and rotated halo on the site grid, excluding pads");
  FPMP.placeMacros();
}

void testDenseSramPinChannels()
{
  PlacementFixture fixture(240000, 240000, 200);
  auto& db = FPDM.getDatabase();
  auto& config = FPDM.getConfig();
  config.die_mode = DieMode::kDieUtil;
  config.die_site_name = "SITE";
  config.die_utilization = 0.8;
  config.die_aspect_ratio = 1;
  config.macro_adaptive_halo_spacing = true;
  db.set_manufacture_grid(5);
  db.set_cell_area(44000);  // Nine 60 x 60 SRAMs plus 11600 um^2 of logic.
  auto& master = addMaster(db, "SRAM", 60000, 60000, true);
  master.set_signal_pin_count(112);
  master.get_signal_pin_shapes().emplace_back().set_rect(29500, 0, 30500, 500);
  addMaster(db, "LOGIC", 116000, 100000);
  addCell(db, "logic", "LOGIC");
  Macros macros;
  for (int i = 0; i < 9; ++i) {
    auto& item = macros.emplace_back();
    item.name = "bank" + std::to_string(i);
    item.master_name = "SRAM";
    item.w = item.h = 60;
    item.pin_side = "bottom";
    item.pin_count = 112;
    addCell(db, item.name, item.master_name);
  }
  DieBuilder::initInst();
  FPDB.build();
  DieBuilder::destroyInst();
  const auto& core = db.get_core();
  const auto plan = deriveAdaptiveHaloAndSpacing(db, config);
  const double pitch = 60 + plan.nonpin_halo_um + plan.pin_halo_ref_um;
  const double required = 9 * pitch * pitch + 11600 / config.die_utilization;
  check(plan.pin_halo_ref_um > plan.nonpin_halo_um && required > db.get_cell_area() / config.die_utilization,
        "Dense SRAM fixture must need extra pin escape area");
  check(core.get_width() / 1000.0 * (core.get_height() / 1000.0) + kEps >= required,
        "Dense die_util core must reserve pin halos and standard cell area even when the bodies fit");
  DrcAwareOptions opts;
  configureMacroSpacing(opts, plan, config);
  opts.core_um = {core.get_ll_x() / 1000.0, core.get_ll_y() / 1000.0, core.get_ur_x() / 1000.0, core.get_ur_y() / 1000.0};
  opts.grid = {1000, 5};
  opts.site_width_um = 0.2;
  const auto placed = placeDrcAware(macros, opts);
  check(placed.macros.size() == 9 && placed.used_spacing_um >= plan.pin_halo_ref_um
            && checkGeometry(placed.macros, opts.core_um, placed.used_spacing_um),
        "All nine SRAMs must fit with real pin escape channels");
}

void testPinEscapeSpacingFloor()
{
  PlacementFixture fixture(90000, 40000, 200);
  Macros macros(2);
  for (int i = 0; i < 2; ++i) {
    macros[i].name = "bank" + std::to_string(i);
    macros[i].master_name = "SRAM";
    macros[i].w = macros[i].h = 40;
  }
  DrcAwareOptions opts;
  opts.core_um = {0, 0, 90, 40};
  opts.grid = {1000, 5};
  opts.site_width_um = 0.2;
  opts.row_height_um = 1.4;
  opts.spacing_um = 16;
  opts.pin_halo_um = 10;
  opts.halo_um = 3;
  check(placeDrcAware(macros, opts).used_spacing_um == 10, "Try the pin escape floor before reducing clearance");
  opts.core_um[2] = 83;
  check(placeDrcAware(macros, opts).used_spacing_um == 3, "Tight core must retain the fallback halo");
  opts.core_um[2] = 80;
  bool infeasible = false;
  try {
    placeDrcAware(macros, opts);
  } catch (const InfeasiblePlacement&) {
    infeasible = true;
  }
  check(infeasible, "Adaptive spacing must never collapse to zero");
  opts.spacing_explicit = true;
  opts.spacing_um = 0;
  check(placeDrcAware(macros, opts).used_spacing_um == 0, "Honor an explicitly requested zero spacing");
}

void testDieUtilMacroCoreFit()
{
  auto buildAndCheck = [](double cell_area_um2, double util, double aspect, double halo_um,
                          const std::vector<std::tuple<std::string, int, int, bool>>& macro_specs, double spacing = -1, bool adaptive = false) {
    DataManager::initInst();
    DieBuilder::initInst();
    MacroPlacer::initInst();
    struct Guard
    {
      ~Guard()
      {
        MacroPlacer::destroyInst();
        DieBuilder::destroyInst();
        FPInterface::destroyInst();
        DataManager::destroyInst();
        Utility::destroyInst();
        Logger::destroyInst();
      }
    } guard;

    auto& config = FPDM.getConfig();
    config = Config{};
    config.die_mode = DieMode::kDieUtil;
    config.die_site_name = "SITE";
    config.die_aspect_ratio = aspect;
    config.die_utilization = util;
    config.die_margin_left_micron = 2.0;
    config.die_margin_right_micron = 2.0;
    config.die_margin_top_micron = 2.0;
    config.die_margin_bottom_micron = 2.0;
    config.macro_placement_halo = halo_um;
    config.macro_spacing_micron = spacing;
    config.macro_adaptive_halo_spacing = adaptive;
    config.macro_routing_halo = halo_um;
    config.macro_route_bottom_layer = "MET2";
    config.macro_route_top_layer = "MET5";

    auto& database = FPDM.getDatabase();
    database.set_micron_dbu(1000);
    database.set_manufacture_grid(5);
    database.set_cell_area(cell_area_um2);
    auto& site = database.get_site_map()["SITE"];
    site.set_width(200);
    site.set_height(1800);
    for (int idx = 5; idx >= 1; --idx) {
      auto& layer = database.get_routing_layer_list().emplace_back();
      layer.set_name("MET" + std::to_string(idx));
      layer.set_order(idx);
      layer.set_pitch_x(200);
      layer.set_pitch_y(200);
      layer.set_prefer_direction(idx % 2 ? Direction::kHorizontal : Direction::kVertical);
      database.get_routing_layer_name_to_idx_map()[layer.get_name()] = database.get_routing_layer_list().size() - 1;
    }

    int macro_idx = 0;
    for (const auto& [mname, w_dbu, h_dbu, is_pad] : macro_specs) {
      auto& master = addMaster(database, mname, w_dbu, h_dbu, true);
      if (is_pad) {
        master.set_pad(true);
      }
      addCell(database, "u_m_" + std::to_string(macro_idx++), mname);
    }

    FPDB.build();
    const auto core = database.get_core();
    FPMP.placeMacros();
    // Simulate post_floorplan: macros are now FIXED+PLACED and routing_halo may be 0;
    // DieBuilder::build() must reproduce the exact same core and keep every macro inside it.
    config.macro_routing_halo = 0.0;
    for (auto& cell : database.get_instance_list()) {
      if (cell.get_macro() && cell.get_placed()) {
        cell.set_fixed(true);
      }
    }
    FPDB.build();
    const auto post_core = database.get_core();
    check(post_core.get_width() == core.get_width() && post_core.get_height() == core.get_height(),
          "post_floorplan die_util rebuild with fixed macros must preserve core dimensions");
    for (const auto& cell : database.get_instance_list()) {
      if (!cell.get_macro() || !cell.get_placed()) {
        continue;
      }
      const auto& rect = cell.get_bounding_rect();
      check(rect.get_ll_x() >= post_core.get_ll_x() && rect.get_ur_x() <= post_core.get_ur_x()
                && rect.get_ll_y() >= post_core.get_ll_y() && rect.get_ur_y() <= post_core.get_ur_y(),
            "Placed macro must remain inside rebuilt post_floorplan core");
    }
    return std::pair{core.get_width(), core.get_height()};
  };

  // 1. Wide single macro exceeding naive square die_util core (231.63x58.535 um in ~230x230 um).
  {
    const auto [cw, ch] = buildAndCheck(21133.2, 0.4, 1.0, 3.0, {{"WIDE_BLK", 231630, 58535, false}});
    check(cw >= 231630 + 6000 && ch >= 58535 + 6000,
          "Wide macro must expand die_util core width with halo clearance and pass placeMacros");
    check(static_cast<double>(cw) * static_cast<double>(ch) / 1e6 >= 21133.2 / 0.4 - 1e-3,
          "Expanded core must preserve requested utilization area");
  }

  // 2. Tall single macro exceeding naive square die_util core.
  {
    const auto [cw, ch] = buildAndCheck(21133.2, 0.4, 1.0, 3.0, {{"TALL_BLK", 58535, 240000, false}});
    check(ch >= 240000 + 6000 && cw >= 58535 + 6000,
          "Tall macro must expand die_util core height with halo clearance and pass placeMacros");
  }

  // 3. Two wide macros that individually fit width, but cannot stack or sit side-by-side without growth.
  {
    const auto [cw, ch] =
        buildAndCheck(24000.0, 0.8, 1.8, 3.0, {{"M2", 180000, 60000, false}, {"M2", 180000, 60000, false}});
    check(cw >= 186000 && ch >= 126000,
          "Multi-macro shelf packing must expand core so both macros fit and place cleanly");
  }

  for (bool adaptive : {false, true}) {
    const auto [cw, ch] = buildAndCheck(10000, 1, 1, 2, {{"MEM", 47000, 60000, false}, {"MEM", 47000, 60000, false}}, 15, adaptive);
    const int edge = adaptive ? 7200 : 2000;
    check(cw >= 2 * edge + 94000 + 15000 || ch >= 2 * edge + 120000 + 15000,
          "Multi-macro fit must reserve both edge halos and explicit spacing");
  }
  const auto [cw_row, ch_row] = buildAndCheck(10000, 1, 1, 0, {{"MEM", 50000, 60000, false}, {"MEM", 50000, 60000, false}});
  check(cw_row >= 101800 || ch_row >= 121800, "Default static spacing must reserve at least one row");

  // 4. Already-fitting macro & peripheral-only pad must NOT perturb naive die_util dimensions.
  {
    const auto [cw_base, ch_base] = buildAndCheck(50000.0, 0.5, 1.0, 3.0, {});
    const auto [cw_fit, ch_fit] = buildAndCheck(50000.0, 0.5, 1.0, 3.0, {{"SMALL_ROM", 60000, 50000, false}});
    const auto [cw_pad, ch_pad] = buildAndCheck(50000.0, 0.5, 1.0, 3.0, {{"WIDE_PAD", 400000, 50000, true}});
    const auto [cw_multi, ch_multi] = buildAndCheck(50000.0, 0.5, 1.0, 3.0, {{"MEM", 60000, 50000, false}, {"MEM", 60000, 50000, false}});
    check(cw_multi == cw_base && ch_multi == ch_base, "An already fitting pair must preserve the initial dimensions");
    check(cw_fit == cw_base && ch_fit == ch_base,
          "Core that already fits all macros with halo must remain bit-identical");
    check(cw_pad == cw_base && ch_pad == ch_base,
          "Peripheral IO pads must not trigger in-core macro core expansion");
  }
}

void testAutoPlacedMacroTransformsPinShapes()
{
  PlacementFixture fixture(300000, 300000, 200);
  auto& database = FPDM.getDatabase();
  auto& config = FPDM.getConfig();
  database.get_die().set_rect(0, 0, 400000, 400000);
  database.get_core().set_rect(50000, 50000, 350000, 350000);
  for (auto& row : database.get_row_list()) {
    row.set_site_origin_x(50000);
    row.set_y(row.get_y() + 50000);
    row.set_rect(row.get_ll_x() + 50000, row.get_ll_y() + 50000, row.get_ur_x() + 50000, row.get_ur_y() + 50000);
  }
  config.macro_placement_halo = 5.0;
  config.macro_routing_halo = 0.0;
  config.macro_adaptive_halo_spacing = false;
  config.macro_dynamic_halo = false;

  auto& master = addMaster(database, "MEM_LOCAL_PIN", 40000, 20000, true);
  master.set_signal_pin_count(1);
  InstancePinShape local_pin;
  local_pin.set_pin_name("D");
  local_pin.set_layer_name("MET4");
  local_pin.set_rect(1000, 1000, 3000, 2000);
  master.get_signal_pin_shapes().push_back(local_pin);

  auto& macro = addCell(database, "u_auto_mem", "MEM_LOCAL_PIN");
  macro.get_pin_shape_list().push_back(local_pin);

  FPMP.placeMacros();
  const auto& placed = database.get_instance_list().front();
  check(placed.get_placed() && placed.get_x() >= 50000 && placed.get_y() >= 50000, "Auto-placed macro must reside inside core");
  check(placed.get_pin_shape_list().size() == 1, "Auto-placed macro must preserve pin shape count");
  const auto& pin = placed.get_pin_shape_list().front();
  const auto& box = placed.get_bounding_rect();
  check(pin.get_ll_x() >= box.get_ll_x() && pin.get_ur_x() <= box.get_ur_x() && pin.get_ll_y() >= box.get_ll_y()
            && pin.get_ur_y() <= box.get_ur_y(),
        "Auto-placed macro pin_shape_list must be transformed into placed die coordinates (not left near origin)");
}

}  // namespace ifp::mp

int main()
{
  setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);
  try {
    ifp::mp::testCornerInsetsAndStripeIndependence();
    ifp::mp::testPreFixedPllWithHalo();
    ifp::mp::testCornerEscapeUnfoldingFlow();
    ifp::mp::testBufferAccessUnfoldingFlow();
    ifp::mp::testMacroSymmetry();
    ifp::mp::testDieUtilMacroCoreFit();
    ifp::mp::testDenseSramPinChannels();
    ifp::mp::testPinEscapeSpacingFloor();
    ifp::mp::testDieUtilPlacedBounds();
    ifp::mp::testArrayChannels(false, false);
    ifp::mp::testArrayChannels(false, true);
    ifp::mp::testArrayChannels(true, true);
    ifp::mp::testWallChannels();
    ifp::mp::testAutoPlacedMacroTransformsPinShapes();
  } catch (const std::exception& error) {
    std::cerr << "Macro placer test failed: " << error.what() << '\n';
    return EXIT_FAILURE;
  }
  std::cout << "Macro placer tests passed\n";
  return EXIT_SUCCESS;
}
