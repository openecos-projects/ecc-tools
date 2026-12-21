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
#include "FPInterface.hpp"
#include "Logger.hpp"
#include "MPPlacementUtil.hpp"
#include "MacroPlacer.hpp"
#include "Utility.hpp"
#if __has_include("idm.h")
#include "IdbHalo.h"
#include "idm.h"
#endif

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
#if __has_include("idm.h")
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
#endif
  const auto plan = deriveAdaptiveHaloAndSpacing(database, config);
  FPMP.placeMacros();
  FPMP.place();
  auto to_um = [](const PlanarRect& r) { return Box{r.get_ll_x() / 1000., r.get_ll_y() / 1000., r.get_ur_x() / 1000., r.get_ur_y() / 1000.}; };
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
#if __has_include("idm.h")
  FPI.outputMacroPlacement();
  FPI.outputMacroHalo();
  check(fixed->is_fixed() && fixed->get_coordinate()->get_x() == 10000 && fixed->get_coordinate()->get_y() == 1290000
            && fixed->get_orient() == idb::IdbOrient::kN_R0 && halo->get_extend_lef() == 20000 && halo->get_extend_bottom() == 20000
            && halo->get_extend_right() == 20000 && halo->get_extend_top() == 20000,
        "IDB roundtrip changed the fixed PLL or its halo");
  FPI.wrapInstanceList();
#endif
  const auto before = database.get_instance_list();
  FPMP.placeMacros();
  for (size_t i = 0; i < before.size(); ++i) {
    const auto& after = database.get_instance_list()[i];
    check(after.get_fixed() && after.get_placed() && after.get_bounding_rect() == before[i].get_bounding_rect() && after.get_orient() == before[i].get_orient()
              && after.is_placement_updated() == before[i].is_placement_updated(),
          "All-fixed placement must be a no-op");
  }
}

}  // namespace ifp::mp

int main()
{
  setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);
  try {
    ifp::mp::testCornerInsetsAndStripeIndependence();
    ifp::mp::testPreFixedPllWithHalo();
  } catch (const std::exception& error) {
    std::cerr << "Macro placer test failed: " << error.what() << '\n';
    return EXIT_FAILURE;
  }
  std::cout << "Macro placer tests passed\n";
  return EXIT_SUCCESS;
}
