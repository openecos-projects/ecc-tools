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
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "DataManager.hpp"
#include "DieBuilder.hpp"
#include "FPInterface.hpp"
#include "IOCellPlacer.hpp"
#include "IOPlacer.hpp"
#include "Logger.hpp"
#include "Utility.hpp"
#include "idm.h"

namespace ifp {
namespace {

bool check(bool condition, const std::string& message)
{
  if (!condition) {
    std::cerr << message << '\n';
  }
  return condition;
}

void addMaster(const std::string& name, int32_t width, int32_t height)
{
  auto& master = FPDM.getDatabase().get_cell_master_map()[name];
  master.set_name(name);
  master.set_width(width);
  master.set_height(height);
}

void addPad(const std::string& name)
{
  auto& db = FPDM.getDatabase();
  db.get_instance_name_to_idx_map()[name] = db.get_instance_list().size();
  auto& cell = db.get_instance_list().emplace_back();
  cell.set_name(name);
  cell.set_master_name("SIGNAL");
  cell.set_from_netlist(true);
}

void initRing(const std::string& directory, int32_t width, int32_t height, int32_t pad_depth, int32_t signal_width, const std::vector<int32_t>& filler_widths)
{
  FPDM.getConfig() = Config();
  FPDM.getDatabase() = Database();
  auto& db = FPDM.getDatabase();
  db.set_micron_dbu(1000);
  db.set_manufacture_grid(5);
  db.get_net_list().emplace_back().set_name("VDD");
  auto& site = db.get_site_map()["SITE"];
  site.set_name("SITE");
  site.set_width(100);
  site.set_height(1000);
  addMaster("CORNER", 10000, 10000);
  addMaster("POWER", 10000, pad_depth);
  addMaster("SIGNAL", signal_width, pad_depth);

  auto definition = nlohmann::json::parse(R"({
    "corner": {"master": "CORNER"},
    "power_members": [{"master": "POWER", "pin": "VDD", "net_pattern": ["VDD"]}],
    "signal_masters": ["SIGNAL"],
    "filler_masters": []
  })");
  for (int32_t width_dbu : filler_widths) {
    std::string name = "FILL_" + std::to_string(width_dbu);
    addMaster(name, width_dbu, 10000);
    definition["filler_masters"].push_back({{"master", name}, {"width_micron", width_dbu / 1000.0}});
  }

  auto& config = FPDM.getConfig();
  config.io_placer_mode = IOPlacerMode::kIOCell;
  config.io_cell_mode = PlacementMode::kAuto;
  config.io_cell_definition_file = directory + "/ring.json";
  config.ip_temp_directory_path = directory + "/";
  std::ofstream(config.io_cell_definition_file) << definition.dump();
  config.die_mode = DieMode::kDieSize;
  config.die_site_name = "SITE";
  config.die_width_micron = width / 1000.0;
  config.die_height_micron = height / 1000.0;
  DieBuilder::initInst();
  FPDB.build();
  DieBuilder::destroyInst();
}

bool overlaps(const PlanarRect& a, const PlanarRect& b)
{
  return a.get_ll_x() < b.get_ur_x() && b.get_ll_x() < a.get_ur_x() && a.get_ll_y() < b.get_ur_y() && b.get_ll_y() < a.get_ur_y();
}

bool checkClosedRing(int32_t expected_deep_pads_per_side = 0)
{
  const auto& db = FPDM.getDatabase();
  const auto& die = db.get_die();
  std::array<std::vector<std::pair<int32_t, int32_t>>, 4> sides;
  std::array<int32_t, 4> deep_pads{};
  std::vector<const Instance*> placed;
  int32_t corners = 0;
  for (const auto& cell : db.get_instance_list()) {
    if (cell.is_delete_instance() || !cell.get_placed() || cell.get_macro() || cell.get_name().starts_with("IO_BOND_")) {
      continue;
    }
    const auto& rect = cell.get_bounding_rect();
    const bool edge[]
        = {rect.get_ll_y() == die.get_ll_y(), rect.get_ur_x() == die.get_ur_x(), rect.get_ur_y() == die.get_ur_y(), rect.get_ll_x() == die.get_ll_x()};
    if (!check(cell.get_fixed() && std::ranges::any_of(edge, [](bool on_edge) { return on_edge; }), "Off-ring or movable IO cell " + cell.get_name())) {
      return false;
    }
    corners += cell.get_master_name() == "CORNER";
    for (size_t i = 0; i < sides.size(); ++i) {
      if (edge[i]) {
        const bool horizontal = i % 2 == 0;
        sides[i].emplace_back(horizontal ? rect.get_ll_x() : rect.get_ll_y(), horizontal ? rect.get_ur_x() : rect.get_ur_y());
        deep_pads[i] += (horizontal ? rect.get_height() : rect.get_width()) == 25000;
      }
    }
    for (const auto* other : placed) {
      if (!check(!overlaps(rect, other->get_bounding_rect()), "Overlapping ring cells " + cell.get_name() + " and " + other->get_name())) {
        return false;
      }
    }
    placed.push_back(&cell);
  }

  bool passed = check(corners == 4, "Ring must contain four corners");
  for (size_t i = 0; i < sides.size(); ++i) {
    std::ranges::sort(sides[i]);
    const bool horizontal = i % 2 == 0;
    int32_t end = horizontal ? die.get_ll_x() : die.get_ll_y();
    for (const auto& [low, high] : sides[i]) {
      if (!check(low == end && low < high, "Gap or overlap on ring side " + std::to_string(i))) {
        return false;
      }
      end = high;
    }
    passed = check(end == (horizontal ? die.get_ur_x() : die.get_ur_y()), "Unclosed ring side " + std::to_string(i)) && passed;
    passed = check(deep_pads[i] == expected_deep_pads_per_side, "Wrong number of deep pads on ring side " + std::to_string(i)) && passed;
  }
  return passed;
}

bool planAndPlace()
{
  IOPlacer::initInst();
  try {
    const bool fits = FPIP.planDieForIO();
    if (fits) {
      FPIP.place();
    }
    IOPlacer::destroyInst();
    return fits;
  } catch (...) {
    IOPlacer::destroyInst();
    throw;
  }
}

bool testDeepPadCorners(const std::string& directory)
{
  initRing(directory, 65000, 65000, 25000, 10000, {1000});
  for (int32_t i = 0; i < 12; ++i) {
    addPad("pad_" + std::to_string(i));
  }
  const auto capacity = IOCellPlacer(FPDM.getConfig()).checkCapacity();
  bool passed = check(!capacity.fits && !capacity.active_spans_fit && capacity.required_die_width_dbu == 75000 && capacity.required_die_height_dbu == 75000,
                      "Each nearly full edge needs a 15000 DBU shallow filler tail");
  return planAndPlace() && checkClosedRing(4) && passed;
}

bool testLargeFillerClosure(const std::string& directory)
{
  // A 2511000 DBU line with spacing=1000 um gets 3 power groups (30000 DBU),
  // leaving a 2481000 DBU gap that still needs an odd number of 3000 DBU fillers.
  initRing(directory, 2531000, 2531000, 10000, 1000, {2000, 3000});
  const auto exact = IOCellPlacer(FPDM.getConfig()).checkCapacity();
  bool passed = check(exact.fits && exact.sides[0].group_count == 3 && exact.sides[0].free_length == 2481000,
                      "Large gap must be exactly fillable without resize");
  passed = planAndPlace() && checkClosedRing() && passed;
  passed = check(FPDM.getDatabase().get_die().get_width() == 2531000, "Exact filler closure must preserve the die size") && passed;

  // Bottom has no gap and Top has an unreachable 1000 DBU gap. Growing by
  // 1000 alone would move the unreachable gap to Bottom. Both sides need 2000 more.
  initRing(directory, 31000, 2531000, 10000, 1000, {2000, 3000});
  addPad("asymmetric_pad");
  const auto asymmetric = IOCellPlacer(FPDM.getConfig()).checkCapacity();
  passed = check(!asymmetric.fits && asymmetric.active_spans_fit && asymmetric.sides[0].free_length == 0 && asymmetric.sides[2].free_length == 1000
                     && asymmetric.required_die_width_dbu == 33000,
                 "Opposing gaps must share a die width that both filler sets can close")
           && passed;
  passed = planAndPlace() && checkClosedRing() && passed;
  return check(FPDM.getDatabase().get_die().get_width() == 33000, "Auto resize must close both asymmetric edges") && passed;
}

bool testNetlistInstanceNames(const std::string& directory)
{
  initRing(directory, 60000, 60000, 10000, 10000, {1000});
  addMaster("LOGIC", 1000, 1000);
  auto& db = FPDM.getDatabase();
  const std::array names{"IO_FILL_USER_0", "IO_POWER_USER_0", "IO_RING_USER_0"};
  for (size_t i = 0; i < names.size(); ++i) {
    const int32_t x = 25000 + 1000 * i;
    auto& cell = db.get_instance_list().emplace_back();
    cell.set_name(names[i]);
    cell.set_master_name("LOGIC");
    cell.set_from_netlist(true);
    cell.set_placed(true);
    cell.set_coord(x, 25000);
  }

  // Check that a generated filler really is reset during the same placement.
  auto& stale = db.get_instance_list().emplace_back();
  stale.set_name("IO_FILL_STALE");
  stale.set_master_name("FILL_1000");
  stale.set_placed(true);
  if (!planAndPlace()) {
    return false;
  }
  const auto& cells = db.get_instance_list();
  bool passed = check(cells[names.size()].is_delete_instance(), "Ring replacement must delete a stale generated filler");
  for (size_t i = 0; i < names.size(); ++i) {
    const auto& cell = cells[i];
    passed = check(cell.get_name() == names[i] && cell.is_from_netlist() && cell.get_master_name() == "LOGIC" && cell.get_placed() && !cell.is_delete_instance()
                       && cell.get_x() == 25000 + 1000 * static_cast<int32_t>(i) && cell.get_y() == 25000,
                   std::string("Ring replacement must preserve netlist instance ") + names[i])
             && passed;
  }
  return passed;
}

void initPins(idb::IdbLayout& layout, int32_t die_width, int32_t pin_count)
{
  auto& db = FPDM.getDatabase();
  db = Database();
  db.set_micron_dbu(1000);
  db.get_die().set_rect(0, 0, die_width, 3000);
  // Only centers 1100 through 1600 are legal along a full-size edge.
  db.get_core().set_rect(die_width == 3000 ? 1000 : 100, 1000, die_width == 3000 ? 1720 : die_width - 100, 1720);
  auto& config = FPDM.getConfig();
  config = Config();
  config.io_placer_mode = IOPlacerMode::kIOPin;
  config.io_pin_layer_name_list = {"H", "V"};
  for (const auto* name : {"H", "V"}) {
    auto* idb_layer = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer(name, "ROUTING"));
    auto table = std::make_shared<idb::IdbLayerSpacingTable>();
    auto parallel = std::make_shared<idb::IdbParallelSpacingTable>(1, 2);
    parallel->set_width(0, 0);
    parallel->set_parallel_length(0, 0);
    parallel->set_parallel_length(1, 800);
    parallel->set_spacing(0, 0, 100);
    parallel->set_spacing(0, 1, 300);
    table->set_parallel(parallel);
    idb_layer->set_spacing_table(table);

    db.get_routing_layer_name_to_idx_map()[name] = db.get_routing_layer_list().size();
    auto& layer = db.get_routing_layer_list().emplace_back();
    layer.set_name(name);
    layer.set_prefer_direction(name[0] == 'H' ? Direction::kHorizontal : Direction::kVertical);
    layer.set_prefer_track_pitch(100);
    layer.set_min_width(200);
    layer.set_min_area(200000);
    layer.set_spacing(100);
  }
  for (int32_t i = 0; i <= pin_count; ++i) {
    const bool pg = i == pin_count;
    const std::string name = pg ? "VDD" : "sig" + std::to_string(i);
    db.get_io_pin_name_to_idx_map()[name] = i;
    auto& pin = db.get_io_pin_list().emplace_back();
    pin.set_name(name);
    pin.set_special_net(pg);
  }
}

bool testAutoPinSpacing(idb::IdbLayout& layout)
{
  initPins(layout, 3000, 8);
  FPIP.placeAuto();
  std::array<std::vector<PlanarRect>, 4> sides;
  std::vector<PlanarRect> shapes;
  for (const auto& pin : FPDM.getDatabase().get_io_pin_list()) {
    if (pin.get_special_net()) {
      if (!check(!pin.is_updated(), "Auto signal placement must leave the PG pin untouched")) {
        return false;
      }
      continue;
    }
    if (!check(pin.get_placed() && pin.get_new_port_list().size() == 1, "Auto placement must place every signal pin")) {
      return false;
    }
    const auto& port = pin.get_new_port_list().front();
    PlanarRect rect(pin.get_x() + port.get_ll_x(), pin.get_y() + port.get_ll_y(), pin.get_x() + port.get_ur_x(), pin.get_y() + port.get_ur_y());
    if (!check(std::ranges::none_of(shapes, [&](const auto& other) { return overlaps(rect, other); }), "Auto pin shapes overlap near a corner")) {
      return false;
    }
    shapes.push_back(rect);
    if (port.get_layer_name() == "H" && rect.get_ll_x() == 0) {
      sides[0].push_back(rect);
    } else if (port.get_layer_name() == "H" && rect.get_ur_x() == 3000) {
      sides[1].push_back(rect);
    } else if (port.get_layer_name() == "V" && rect.get_ll_y() == 0) {
      sides[2].push_back(rect);
    } else if (port.get_layer_name() == "V" && rect.get_ur_y() == 3000) {
      sides[3].push_back(rect);
    }
  }
  for (size_t i = 0; i < sides.size(); ++i) {
    const auto& side = sides[i];
    if (!check(side.size() == 2, "Auto spacing regression needs two pins on each edge")) {
      return false;
    }
    const int32_t gap = i < 2 ? std::max(side[0].get_ll_y(), side[1].get_ll_y()) - std::min(side[0].get_ur_y(), side[1].get_ur_y())
                              : std::max(side[0].get_ll_x(), side[1].get_ll_x()) - std::min(side[0].get_ur_x(), side[1].get_ur_x());
    if (!check(gap == 300, "Auto placement must use the 300 DBU PRL rule")) {
      return false;
    }
  }
  return true;
}

bool testPinPlacementFile(const std::string& directory, idb::IdbLayout& layout)
{
  struct Case
  {
    int32_t die_width;
    const char* contents;
    const char* expected_error;
  };
  constexpr Case cases[] = {
      {3000, "sig0 LEFT 1.1 H\nsig1 LEFT 1.6 H\n", ""},
      {3000, "sig0 LEFT 1.1 H\nsig1 LEFT 1.2 H\n", "overlap or violate spacing on H"},
      {3000, "sig0 LEFT 1.1 H\nsig1 LEFT 1.5 H\n", "overlap or violate spacing on H"},
      {1800, "sig0 LEFT 1.5 H\nsig1 RIGHT 1.5 H\n", "overlap or violate spacing on H"},
      {2200, "sig0 LEFT 1.5 H\nsig1 RIGHT 1.5 H\n", "overlap or violate spacing on H"},
      {3000, "sig0 LEFT 1.5 H\nsig1 BOTTOM 1.5 H\n", "Invalid edge or layer for IO pin 'sig1'"},
      {3000, "sig0 LEFT 1.1 H\nVDD RIGHT 1.6 H\n", "Special-net pin 'VDD'"},
  };
  bool passed = true;
  for (const auto& test : cases) {
    initPins(layout, test.die_width, 2);
    auto& config = FPDM.getConfig();
    config.io_pin_placement_mode = PlacementMode::kFile;
    config.input_io_pin_path = directory + "/pins.txt";
    std::ofstream(config.input_io_pin_path) << test.contents;
    std::string error;
    try {
      FPIP.place();
    } catch (const std::runtime_error& failure) {
      error = failure.what();
    }
    const auto& pins = FPDM.getDatabase().get_io_pin_list();
    if (std::string_view(test.expected_error).empty()) {
      passed = check(error.empty() && pins[0].get_fixed() && pins[1].get_fixed(), "File placement must accept pins at the PRL clearance") && passed;
    } else {
      passed = check(!error.empty() && error.find(test.expected_error) != std::string::npos && std::ranges::none_of(pins, &IOPin::is_updated),
                     std::string("Expected file placement rejection for ") + test.contents + error)
               && passed;
    }
  }
  return passed;
}

bool testPowerOrderAndForbiddenAdjacencies(const std::string& directory)
{
  auto init_power_ring = [&](const nlohmann::json& definition, PlacementMode mode = PlacementMode::kAuto) {
    FPDM.getConfig() = Config();
    FPDM.getDatabase() = Database();
    auto& db = FPDM.getDatabase();
    db.set_micron_dbu(1000);
    db.set_manufacture_grid(5);
    for (const auto* net_name : {"VDD", "VSS", "VDDIO", "VSSIO", "POC"}) {
      db.get_net_list().emplace_back().set_name(net_name);
    }
    auto& site = db.get_site_map()["SITE"];
    site.set_name("SITE");
    site.set_width(100);
    site.set_height(1000);
    addMaster("IO_CORNER", 20000, 20000);
    for (const auto* master : {"PAD_VDD", "PAD_VSS", "PAD_VDDIO", "PAD_VSSIO", "PAD_POC", "SIG_A", "SIG_B"}) {
      addMaster(master, 10000, 20000);
    }
    addMaster("IO_FILL10", 10000, 20000);

    auto& config = FPDM.getConfig();
    config.io_placer_mode = IOPlacerMode::kIOCell;
    config.io_cell_mode = mode;
    config.io_cell_definition_file = directory + "/power_ring.json";
    config.ip_temp_directory_path = directory + "/";
    std::ofstream(config.io_cell_definition_file) << definition.dump();
    config.die_mode = DieMode::kDieSize;
    config.die_site_name = "SITE";
    config.die_width_micron = 120.0;
    config.die_height_micron = 120.0;
    DieBuilder::initInst();
    FPDB.build();
    DieBuilder::destroyInst();
  };

  auto add_named_pad = [](const std::string& name, const std::string& master) {
    auto& db = FPDM.getDatabase();
    db.get_instance_name_to_idx_map()[name] = db.get_instance_list().size();
    auto& cell = db.get_instance_list().emplace_back();
    cell.set_name(name);
    cell.set_master_name(master);
    cell.set_from_netlist(true);
  };

  // 1. VDDD/VSSD must be normalized to VDD -> VSS -> VSSD -> VDDD -> POC,
  // breaking the unsafe PAD_VSS -> PAD_VDDIO seam from the input JSON order.
  const nlohmann::json power_ring_def = nlohmann::json::parse(R"({
    "corner": {"master": "IO_CORNER"},
    "signal_masters": ["SIG_A", "SIG_B"],
    "power_members": [
      {"master": "PAD_VDD", "pin": "VDD", "net_pattern": ["VDD"]},
      {"master": "PAD_VSS", "pin": "VSS", "net_pattern": ["VSS"]},
      {"master": "PAD_VDDIO", "pin": "VDDD", "net_pattern": ["VDDIO"]},
      {"master": "PAD_VSSIO", "pin": "VSSD", "net_pattern": ["VSSIO"]},
      {"master": "PAD_POC", "pin": "POC", "net_pattern": ["POC"]}
    ],
    "filler_masters": [{"master": "IO_FILL10", "width_micron": 10.0}],
    "forbidden_adjacencies": [{"left": "PAD_VSS", "right": "PAD_VDDIO"}]
  })");
  init_power_ring(power_ring_def);
  bool passed = check(planAndPlace(), "Normalized VDDD/VSSD package order must avoid PAD_VSS -> PAD_VDDIO");
  {
    std::vector<std::pair<int32_t, std::string>> bottom_power;
    for (const auto& cell : FPDM.getDatabase().get_instance_list()) {
      if (!cell.is_delete_instance() && cell.get_placed() && cell.get_bounding_rect().get_ll_y() == 0 && cell.get_master_name().starts_with("PAD_")) {
        bottom_power.emplace_back(cell.get_bounding_rect().get_ll_x(), cell.get_master_name());
      }
    }
    std::ranges::sort(bottom_power);
    std::vector<std::string> masters;
    for (const auto& [x, master] : bottom_power) {
      masters.push_back(master);
    }
    const std::vector<std::string> expected{"PAD_VDD", "PAD_VSS", "PAD_VSSIO", "PAD_VDDIO", "PAD_POC"};
    passed = check(masters == expected, "Bottom edge power order must be PAD_VDD, PAD_VSS, PAD_VSSIO, PAD_VDDIO, PAD_POC") && passed;
  }

  // 2. Auto placement must reject a forbidden adjacency with instance, orient, and seam info.
  {
    nlohmann::json forbid_vss_vssd = power_ring_def;
    forbid_vss_vssd["forbidden_adjacencies"] = nlohmann::json::array({{{"left", "PAD_VSS"}, {"right", "PAD_VSSIO"}}});
    init_power_ring(forbid_vss_vssd);
    std::string error;
    try {
      planAndPlace();
    } catch (const std::runtime_error& failure) {
      error = failure.what();
    }
    passed = check(error.find("Forbidden IO cell adjacency 'IO_POWER_vss_bottom_0' (PAD_VSS, N) -> 'IO_POWER_vssd_bottom_0' (PAD_VSSIO, N) at x = 50 um.")
                       != std::string::npos,
                   "Expected forbidden auto adjacency error with seam details, got: " + error)
             && passed;
  }

  // 3. File placement must check directed adjacencies after rotation (N/E/S/W) and mirroring (FN).
  auto run_file_case = [&](const std::string& extra_side_lines, const std::string& expected_error) {
    nlohmann::json file_def = nlohmann::json::parse(R"({
      "corner": {"master": "IO_CORNER"},
      "signal_masters": ["SIG_A", "SIG_B"],
      "power_members": [{"master": "PAD_VDD", "pin": "VDD", "net_pattern": ["VDD"]}],
      "filler_masters": [{"master": "IO_FILL10", "width_micron": 10.0}],
      "forbidden_adjacencies": [{"left": "SIG_A", "right": "SIG_B"}]
    })");
    init_power_ring(file_def, PlacementMode::kFile);
    add_named_pad("u_a", "SIG_A");
    add_named_pad("u_b", "SIG_B");
    FPDM.getConfig().io_cell_file = directory + "/io_ring.txt";
    std::ofstream(FPDM.getConfig().io_cell_file) << extra_side_lines;
    std::string error;
    try {
      IOPlacer::initInst();
      FPIP.place();
      IOPlacer::destroyInst();
    } catch (const std::runtime_error& failure) {
      IOPlacer::destroyInst();
      error = failure.what();
    }
    if (expected_error.empty()) {
      return check(error.empty(), "Expected legal directed adjacency to pass, got: " + error);
    }
    return check(error.find(expected_error) != std::string::npos, "Expected '" + expected_error + "', got: " + error);
  };

  auto make_ring_file = [](const std::string& active_edge, const std::string& pair_lines) {
    const std::array<std::pair<const char*, const char*>, 4> sides{{{"bottom", "N"}, {"right", "W"}, {"top", "S"}, {"left", "E"}}};
    std::string out;
    for (const auto& [edge, orient] : sides) {
      int32_t offset = 20;
      if (active_edge == edge) {
        out += pair_lines;
        offset = 40;
      }
      out += std::string("p_") + edge[0] + " " + edge + " " + std::to_string(offset) + " PAD_VDD " + orient + "\n";
      for (int32_t pos = offset + 10; pos < 100; pos += 10) {
        out += std::string("f_") + edge[0] + "_" + std::to_string(pos) + " " + edge + " " + std::to_string(pos) + " IO_FILL10 " + orient + "\n";
      }
    }
    return out;
  };

  // Bottom(N): local +X is +x; u_a -> u_b forbidden, u_b -> u_a legal.
  passed = run_file_case(make_ring_file("bottom", "u_a bottom 20 SIG_A N\nu_b bottom 30 SIG_B N\n"),
                         "Forbidden IO cell adjacency 'u_a' (SIG_A, N) -> 'u_b' (SIG_B, N) at x = 30 um.")
           && passed;
  passed = run_file_case(make_ring_file("bottom", "u_b bottom 20 SIG_B N\nu_a bottom 30 SIG_A N\n"), "") && passed;
  // Bottom(FN): mirrors local +X to -x; u_b(20..30) | u_a(30..40) puts u_a -> u_b in local +X.
  passed = run_file_case(make_ring_file("bottom", "u_b bottom 20 SIG_B FN\nu_a bottom 30 SIG_A FN\n"),
                         "Forbidden IO cell adjacency 'u_a' (SIG_A, FN) -> 'u_b' (SIG_B, FN) at x = 30 um.")
           && passed;
  // Left(E): local +X is -y; offset 20 (y=90..100) -> offset 30 (y=80..90) forbidden at y = 90 um.
  passed = run_file_case(make_ring_file("left", "u_a left 20 SIG_A E\nu_b left 30 SIG_B E\n"),
                         "Forbidden IO cell adjacency 'u_a' (SIG_A, E) -> 'u_b' (SIG_B, E) at y = 90 um.")
           && passed;
  // Right(W): local +X is +y; offset 20 (y=20..30) -> offset 30 (y=30..40) forbidden at y = 30 um, reversed legal.
  passed = run_file_case(make_ring_file("right", "u_a right 20 SIG_A W\nu_b right 30 SIG_B W\n"),
                         "Forbidden IO cell adjacency 'u_a' (SIG_A, W) -> 'u_b' (SIG_B, W) at y = 30 um.")
           && passed;
  passed = run_file_case(make_ring_file("right", "u_b right 20 SIG_B W\nu_a right 30 SIG_A W\n"), "") && passed;
  // Top(S): local +X is -x; offset 20 (x=90..100) -> offset 30 (x=80..90) forbidden at x = 90 um.
  passed = run_file_case(make_ring_file("top", "u_a top 20 SIG_A S\nu_b top 30 SIG_B S\n"),
                         "Forbidden IO cell adjacency 'u_a' (SIG_A, S) -> 'u_b' (SIG_B, S) at x = 90 um.")
           && passed;

  // 4. Unknown master in forbidden_adjacencies must be rejected at definition validation.
  {
    nlohmann::json bad_def = power_ring_def;
    bad_def["forbidden_adjacencies"] = nlohmann::json::array({{{"left", "PAD_VSS"}, {"right", "MISSING_PAD"}}});
    init_power_ring(bad_def);
    std::string error;
    try {
      planAndPlace();
    } catch (const std::runtime_error& failure) {
      error = failure.what();
    }
    passed = check(error.find("Missing or invalid IO cell master 'MISSING_PAD'") != std::string::npos,
                   "Expected missing master error for forbidden_adjacencies, got: " + error)
             && passed;
  }

  return passed;
}

bool testAutoPinMacroShadowAvoidance(idb::IdbLayout& layout)
{
  auto init_macro_pin_case = [&](int32_t die_w, int32_t die_h, int32_t pin_count) {
    auto& db = FPDM.getDatabase();
    db = Database();
    db.set_micron_dbu(1000);
    db.get_die().set_rect(0, 0, die_w, die_h);
    db.get_core().set_rect(2000, 2000, die_w - 2000, die_h - 2000);
    auto& config = FPDM.getConfig();
    config = Config();
    config.io_placer_mode = IOPlacerMode::kIOPin;
    config.io_pin_layer_name_list = {"M3", "M4"};
    config.macro_placement_halo = 3.0;
    config.macro_route_bottom_layer = "M2";
    config.macro_route_top_layer = "M5";
    for (const auto& [name, dir] :
         std::array<std::pair<const char*, Direction>, 4>{{{"M2", Direction::kVertical}, {"M3", Direction::kHorizontal}, {"M4", Direction::kVertical}, {"M5", Direction::kHorizontal}}}) {
      auto* idb_layer = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer(name, "ROUTING"));
      auto table = std::make_shared<idb::IdbLayerSpacingTable>();
      auto parallel = std::make_shared<idb::IdbParallelSpacingTable>(1, 1);
      parallel->set_width(0, 0);
      parallel->set_parallel_length(0, 0);
      parallel->set_spacing(0, 0, 100);
      table->set_parallel(parallel);
      idb_layer->set_spacing_table(table);

      db.get_routing_layer_name_to_idx_map()[name] = static_cast<int32_t>(db.get_routing_layer_list().size());
      auto& layer = db.get_routing_layer_list().emplace_back();
      layer.set_name(name);
      layer.set_prefer_direction(dir);
      layer.set_prefer_track_pitch(200);
      layer.set_min_width(100);
      layer.set_min_area(50000);
      layer.set_spacing(100);
    }
    for (int32_t i = 0; i < pin_count; ++i) {
      const std::string name = "p" + std::to_string(i);
      db.get_io_pin_name_to_idx_map()[name] = i;
      auto& pin = db.get_io_pin_list().emplace_back();
      pin.set_name(name);
    }
  };

  auto add_blocking_macro = [&](const std::string& inst_name, const std::string& master_name, int32_t x, int32_t y, int32_t w, int32_t h,
                                bool add_m5_blockage) {
    auto& db = FPDM.getDatabase();
    auto& master = db.get_cell_master_map()[master_name];
    master.set_name(master_name);
    master.set_width(w);
    master.set_height(h);
    master.set_block(true);
    std::vector<InstancePinShape> obs;
    for (const char* lname : {"M2", "M3", "M4"}) {
      InstancePinShape s;
      s.set_layer_name(lname);
      s.set_rect(0, 0, w, h);
      obs.push_back(s);
    }
    master.set_obs_only_shapes(obs);

    db.get_instance_name_to_idx_map()[inst_name] = static_cast<int32_t>(db.get_instance_list().size());
    auto& inst = db.get_instance_list().emplace_back();
    inst.set_name(inst_name);
    inst.set_master_name(master_name);
    inst.set_macro(true);
    inst.set_placed(true);
    inst.set_fixed(true);
    inst.set_coord(x, y);
    inst.set_bounding_rect(x, y, x + w, y + h);
    if (add_m5_blockage) {
      db.get_macro_routing_blockage_list().push_back({"M5", PlanarRect(x, y, x + w, y + h), true});
    }
  };

  // Case 1: Bit-identical preservation when no macro shadows any die edge
  // (no macro vs macro placed deep inside the core far from all edges).
  init_macro_pin_case(100000, 100000, 40);
  FPIP.placeAuto();
  std::vector<std::tuple<std::string, int32_t, int32_t>> baseline;
  for (const auto& pin : FPDM.getDatabase().get_io_pin_list()) {
    baseline.emplace_back(pin.get_new_port_list().front().get_layer_name(), pin.get_x(), pin.get_y());
  }
  init_macro_pin_case(100000, 100000, 40);
  add_blocking_macro("u_center", "SRAM_SMALL", 35000, 35000, 20000, 20000, true);
  FPIP.placeAuto();
  for (size_t i = 0; i < baseline.size(); ++i) {
    const auto& pin = FPDM.getDatabase().get_io_pin_list()[i];
    const auto cur = std::make_tuple(pin.get_new_port_list().front().get_layer_name(), pin.get_x(), pin.get_y());
    if (!check(cur == baseline[i], "Interior macro far from edges must preserve bit-identical IO pin placement")) {
      return false;
    }
  }

  // Case 2: Wide macro flush against BOTTOM edge (plus striped-PG top-left macro
  // whose raw metal area is <50% but inter-stripe gaps cannot fit a signal track)
  // must not trap any IO pins behind either macro.
  init_macro_pin_case(100000, 100000, 80);
  add_blocking_macro("u_bot", "SRAM_BOT", 3000, 2000, 94000, 20000, true);
  {
    auto& db = FPDM.getDatabase();
    auto& master = db.get_cell_master_map()["SRAM_TOP_STRIPED"];
    master.set_name("SRAM_TOP_STRIPED");
    master.set_width(40000);
    master.set_height(20000);
    master.set_block(true);
    std::vector<InstancePinShape> obs;
    for (const char* lname : {"M2", "M3"}) {
      InstancePinShape s;
      s.set_layer_name(lname);
      s.set_rect(0, 0, 40000, 20000);
      obs.push_back(s);
    }
    // Dense M4 vertical PG bars (width 150, gap 250 -> 37.5% raw area, 100% track-blocked
    // because min_width 100 + 2*spacing 100 = 300 > 250 gap).
    for (int32_t sx = 0; sx < 40000; sx += 400) {
      InstancePinShape s;
      s.set_layer_name("M4");
      s.set_rect(sx, 0, std::min(40000, sx + 150), 20000);
      obs.push_back(s);
    }
    master.set_obs_only_shapes(obs);
    db.get_instance_name_to_idx_map()["u_top"] = static_cast<int32_t>(db.get_instance_list().size());
    auto& inst = db.get_instance_list().emplace_back();
    inst.set_name("u_top");
    inst.set_master_name("SRAM_TOP_STRIPED");
    inst.set_macro(true);
    inst.set_placed(true);
    inst.set_fixed(true);
    inst.set_coord(2000, 78000);
    inst.set_bounding_rect(2000, 78000, 42000, 98000);
    db.get_macro_routing_blockage_list().push_back({"M5", PlanarRect(2000, 78000, 42000, 98000), true});
  }
  FPIP.placeAuto();
  for (const auto& pin : FPDM.getDatabase().get_io_pin_list()) {
    const int32_t x = pin.get_x();
    const int32_t y = pin.get_y();
    const bool on_bot = y < 1000;
    const bool on_top = y > 99000;
    const bool on_left = x < 1000;
    const bool on_right = x > 99000;
    if (!check(!(on_bot && x >= 3000 && x <= 97000), "Bottom IO pin trapped behind bottom macro at x=" + std::to_string(x))) {
      return false;
    }
    if (!check(!(on_top && x >= 2000 && x <= 42000), "Top IO pin trapped behind top-left macro at x=" + std::to_string(x))) {
      return false;
    }
    if (!check(!(on_left && ((y >= 2000 && y <= 22000) || (y >= 78000 && y <= 98000))),
               "Left IO pin trapped behind edge-adjacent macro at y=" + std::to_string(y))) {
      return false;
    }
    if (!check(!(on_right && y >= 2000 && y <= 22000), "Right IO pin trapped behind bottom macro at y=" + std::to_string(y))) {
      return false;
    }
  }

  // Case 3: Graceful fallback when pins exceed unobstructed capacity (uses all clear slots first, then nearest shadow slots).
  init_macro_pin_case(20000, 20000, 120);
  add_blocking_macro("u_full", "SRAM_FULL", 2000, 2000, 16000, 16000, true);
  FPIP.placeAuto();
  int32_t placed = 0;
  for (const auto& pin : FPDM.getDatabase().get_io_pin_list()) {
    placed += pin.get_placed() ? 1 : 0;
  }
  return check(placed == 120, "Macro-shadow fallback must still place all 120 pins when total perimeter capacity suffices");
}

bool testSignalPins(const std::string& directory)
{
  idb::IdbLefService lef;
  auto* previous_lef = dmInst->get_idb_lef_service();
  dmInst->set_idb_lef_service(&lef);
  IOPlacer::initInst();
  bool passed = testAutoPinSpacing(*lef.get_layout());
  passed = testPinPlacementFile(directory, *lef.get_layout()) && passed;
  passed = testAutoPinMacroShadowAvoidance(*lef.get_layout()) && passed;
  IOPlacer::destroyInst();
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

bool testMacroAffiliatedPadClustering(const std::string& directory)
{
  auto setup_case = [&](int32_t die_w, int32_t die_h, bool place_macro, int32_t mx, int32_t my) {
    initRing(directory, die_w, die_h, 10000, 10000, {1000, 5000, 10000});
    auto& db = FPDM.getDatabase();
    auto& config = FPDM.getConfig();
    config.io_cell_power_spacing_micron = 150.0;
    config.core_power_net = "VDD";
    config.core_ground_net = "VSS";

    addMaster("ANA_MACRO", 80000, 60000);
    addMaster("MUX_CELL", 2000, 2000);

    auto add_net = [&](const std::string& name, std::initializer_list<std::pair<std::string, std::string>> pins, bool is_pg = false, bool is_pwr = false,
                       bool is_gnd = false) {
      auto& net = db.get_net_list().emplace_back();
      net.set_name(name);
      net.set_pdn(is_pg);
      net.set_power(is_pwr);
      net.set_ground(is_gnd);
      for (const auto& [inst_name, pin_name] : pins) {
        auto& np = net.get_net_pin_list().emplace_back();
        np.set_instance_name(inst_name);
        np.set_pin_name(pin_name);
      }
      net.set_pin_num(static_cast<int32_t>(net.get_net_pin_list().size()));
    };

    // Add an analog macro with East-facing PG pins and North-facing signal pins.
    db.get_instance_name_to_idx_map()["u_pll"] = db.get_instance_list().size();
    auto& pll = db.get_instance_list().emplace_back();
    pll.set_name("u_pll");
    pll.set_master_name("ANA_MACRO");
    pll.set_macro(true);
    pll.set_from_netlist(true);
    if (place_macro) {
      pll.set_placed(true);
      pll.set_fixed(true);
      pll.set_coord(mx, my);
      pll.set_bounding_rect(mx, my, mx + 80000, my + 60000);
      auto add_pin = [&](const std::string& pname, int32_t x0, int32_t y0, int32_t x1, int32_t y1) {
        InstancePinShape s;
        s.set_pin_name(pname);
        s.set_layer_name("MET5");
        s.set_rect(mx + x0, my + y0, mx + x1, my + y1);
        pll.get_pin_shape_list().push_back(s);
      };
      add_pin("AVDD", 0, 5000, 80000, 25000);
      add_pin("AVSS", 40000, 30000, 80000, 50000);
      add_pin("REFCLK", 50000, 59000, 52000, 60000);
      add_pin("EN", 30000, 59000, 32000, 60000);
      add_pin("CKOUT", 0, 28000, 2000, 30000);
    }

    // Add clock-mux glue cell between u_pll/CKOUT and two clock pads (2-hop affinity).
    db.get_instance_name_to_idx_map()["u_clkmux"] = db.get_instance_list().size();
    auto& mux = db.get_instance_list().emplace_back();
    mux.set_name("u_clkmux");
    mux.set_master_name("MUX_CELL");
    mux.set_from_netlist(true);

    // Interleave PLL pads and digital pads in instance_list to verify clustering is order-independent.
    for (int32_t i = 0; i < 12; ++i) {
      addPad("dig_" + std::to_string(i));
      if (i == 1) addPad("ana_avdd");
      if (i == 3) addPad("ana_avss");
      if (i == 5) addPad("ana_refclk");
      if (i == 7) addPad("ana_en");
      if (i == 9) addPad("clk_ext");
      if (i == 11) addPad("clk_sel");
    }

    add_net("ANA_AVDD", {{"ana_avdd", "AVDDI"}, {"u_pll", "AVDD"}}, true, true, false);
    add_net("ANA_AVSS", {{"ana_avss", "AVSSI"}, {"u_pll", "AVSS"}}, true, false, true);
    add_net("n_refclk", {{"ana_refclk", "C"}, {"u_pll", "REFCLK"}});
    add_net("n_en", {{"ana_en", "C"}, {"u_pll", "EN"}});
    add_net("n_ckout", {{"u_pll", "CKOUT"}, {"u_clkmux", "B"}});
    add_net("n_clk_ext", {{"clk_ext", "C"}, {"u_clkmux", "A"}});
    add_net("n_clk_sel", {{"clk_sel", "C"}, {"u_clkmux", "S"}});
  };

  auto pad_side = [](const Instance& inst, const PlanarRect& die) -> int32_t {
    const auto& r = inst.get_bounding_rect();
    if (r.get_ll_y() == die.get_ll_y()) return 0;  // bottom
    if (r.get_ur_x() == die.get_ur_x()) return 1;  // right
    if (r.get_ur_y() == die.get_ur_y()) return 2;  // top
    if (r.get_ll_x() == die.get_ll_x()) return 3;  // left
    return -1;
  };

  bool passed = true;
  const std::vector<std::string> cluster_names{"ana_avdd", "ana_avss", "ana_refclk", "ana_en", "clk_ext", "clk_sel"};

  // 1. Placed macro near far end of right edge: all 6 affiliated pads cluster on right edge
  //    and shift upward via leading fillers to face the macro directly.
  setup_case(500000, 500000, true, 380000, 340000);
  passed = check(planAndPlace(), "Placed macro clustering must fit and close IO ring") && passed;
  {
    const auto& db = FPDM.getDatabase();
    const auto& die = db.get_die();
    const auto& idx_map = db.get_instance_name_to_idx_map();
    int32_t min_y = INT32_MAX, max_y = INT32_MIN;
    for (const auto& name : cluster_names) {
      const auto& inst = db.get_instance_list()[idx_map.at(name)];
      passed = check(pad_side(inst, die) == 1, "Affiliated pad " + name + " must be placed on macro's nearest right edge") && passed;
      min_y = std::min(min_y, inst.get_bounding_rect().get_ll_y());
      max_y = std::max(max_y, inst.get_bounding_rect().get_ur_y());
    }
    const int32_t cluster_span = max_y - min_y;
    const int32_t cluster_mid = (min_y + max_y) / 2;
    passed = check(cluster_span == 60000, "All 6 affiliated pads must be strictly contiguous without power-package splitting") && passed;
    passed = check(std::abs(cluster_mid - 370000) <= 40000, "Leading fillers must align placed macro cluster directly opposite the macro") && passed;

    std::array<int32_t, 4> dig_counts{};
    for (int32_t i = 0; i < 12; ++i) {
      const auto& inst = db.get_instance_list()[idx_map.at("dig_" + std::to_string(i))];
      const int32_t s = pad_side(inst, die);
      if (s >= 0) ++dig_counts[s];
    }
    passed = check(dig_counts[1] == 0 && dig_counts[0] == 4 && dig_counts[2] == 4 && dig_counts[3] == 4,
                   "Unclustered digital pads must balance across the remaining 3 edges")
             && passed;
  }

  // 2. Unplaced macro (pre-floorplan): all 6 affiliated pads still cluster contiguously on one edge.
  setup_case(500000, 500000, false, 0, 0);
  passed = check(planAndPlace(), "Unplaced macro clustering must fit and close IO ring") && passed;
  {
    const auto& db = FPDM.getDatabase();
    const auto& die = db.get_die();
    const auto& idx_map = db.get_instance_name_to_idx_map();
    const int32_t first_side = pad_side(db.get_instance_list()[idx_map.at(cluster_names.front())], die);
    passed = check(first_side >= 0, "Unplaced cluster must be assigned to a valid ring edge") && passed;
    for (const auto& name : cluster_names) {
      const auto& inst = db.get_instance_list()[idx_map.at(name)];
      passed = check(pad_side(inst, die) == first_side, "Unplaced macro pad " + name + " must share one edge with its cluster") && passed;
    }
  }

  // 3. Tight die where 6-pad cluster (60 um) exceeds single-side signal budget (40 um):
  //    wraps contiguously across the macro's shared corner without failing ring closure.
  setup_case(70000, 70000, true, 15000, 15000);
  FPDM.getDatabase().get_instance_list()[FPDM.getDatabase().get_instance_name_to_idx_map().at("u_pll")].set_bounding_rect(35000, 15000, 55000, 35000);
  passed = check(planAndPlace(), "Corner-wrapped macro cluster must close ring cleanly") && passed;

  // 3b. Power-package-aware cluster capacity: when a cluster exceeds target_group_spacing
  //     and would need 2 power packages on one side (overflowing line_length), it must wrap
  //     around the shared corner without expanding the die or splitting a power package inside.
  {
    initRing(directory, 220000, 220000, 20000, 10000, {1000, 5000, 10000});
    auto& db = FPDM.getDatabase();
    auto& config = FPDM.getConfig();
    // line_length = 220 - 40 = 180 um, single power package = 20 um (VDD + VSS), spacing = 100 um.
    // 15-pad cluster = 150 um <= 180 - 20 (160), so naive single-package cap would keep all 15
    // pads on one side, then insert 2 power packages (150 + 40 = 190 > 180) and overflow the die.
    config.io_cell_power_spacing_micron = 100.0;
    config.core_power_net = "VDD";
    config.core_ground_net = "VSS";
    addMaster("BIG_ANA", 40000, 40000);
    db.get_instance_name_to_idx_map()["u_big_ana"] = db.get_instance_list().size();
    auto& macro = db.get_instance_list().emplace_back();
    macro.set_name("u_big_ana");
    macro.set_master_name("BIG_ANA");
    macro.set_macro(true);
    macro.set_from_netlist(true);
    macro.set_placed(true);
    macro.set_fixed(true);
    macro.set_coord(25000, 155000);
    macro.set_bounding_rect(25000, 155000, 65000, 195000);
    for (int32_t i = 0; i < 15; ++i) {
      const std::string pad_name = "ana_sig_" + std::to_string(i);
      const std::string pin_name = "P" + std::to_string(i);
      addPad(pad_name);
      InstancePinShape shape;
      shape.set_pin_name(pin_name);
      shape.set_layer_name("MET5");
      shape.set_rect(25000 + i * 2500, 194000, 26000 + i * 2500, 195000);
      macro.get_pin_shape_list().push_back(shape);
      auto& net = db.get_net_list().emplace_back();
      net.set_name("n_ana_" + std::to_string(i));
      auto& p0 = net.get_net_pin_list().emplace_back();
      p0.set_instance_name(pad_name);
      p0.set_pin_name("C");
      auto& p1 = net.get_net_pin_list().emplace_back();
      p1.set_instance_name("u_big_ana");
      p1.set_pin_name(pin_name);
      net.set_pin_num(2);
    }
    for (int32_t i = 0; i < 15; ++i) {
      addPad("dig_pad_" + std::to_string(i));
    }
    IOCellPlacer placer(config);
    const auto report = placer.checkCapacity();
    passed = check(report.fits, "Power-package-aware corner wrapping must fit without expanding die") && passed;
    passed = check(planAndPlace(), "Power-package-aware corner-wrapped cluster must place cleanly") && passed;
    int32_t top_cnt = 0;
    int32_t left_cnt = 0;
    for (int32_t i = 0; i < 15; ++i) {
      const auto& inst = db.get_instance_list()[db.get_instance_name_to_idx_map().at("ana_sig_" + std::to_string(i))];
      const int32_t s = pad_side(inst, db.get_die());
      top_cnt += (s == 2);
      left_cnt += (s == 3);
    }
    passed = check(top_cnt > 0 && left_cnt > 0 && top_cnt + left_cnt == 15,
                   "Oversized macro cluster must split across TOP and LEFT corner sides")
             && passed;
    passed = check(report.sides[2].group_count == 2 && report.sides[3].group_count == 2,
                   "180 um edges with 100 um spacing must place 2 power groups per side without expanding die")
             && passed;
    int32_t top_min_x = INT32_MAX, top_max_x = INT32_MIN;
    int32_t left_min_y = INT32_MAX, left_max_y = INT32_MIN;
    for (int32_t i = 0; i < 15; ++i) {
      const auto& inst = db.get_instance_list()[db.get_instance_name_to_idx_map().at("ana_sig_" + std::to_string(i))];
      const int32_t s = pad_side(inst, db.get_die());
      if (s == 2) {
        top_min_x = std::min(top_min_x, inst.get_bounding_rect().get_ll_x());
        top_max_x = std::max(top_max_x, inst.get_bounding_rect().get_ur_x());
      } else if (s == 3) {
        left_min_y = std::min(left_min_y, inst.get_bounding_rect().get_ll_y());
        left_max_y = std::max(left_max_y, inst.get_bounding_rect().get_ur_y());
      }
    }
    passed = check(top_max_x - top_min_x == top_cnt * 10000 && left_max_y - left_min_y == left_cnt * 10000,
                   "Wrapped cluster slices must stay strictly contiguous without mid-cluster power packages")
             && passed;
  }

  // 4. Non-abutting PG filler (e.g. width=2000 whose VDD pin stops at x=1000) is skipped
  //    in favor of continuous fillers (width=1000) that preserve the same GCD.
  initRing(directory, 52000, 52000, 10000, 10000, {1000, 2000, 5000});
  {
    auto& masters = FPDM.getDatabase().get_cell_master_map();
    auto add_pg = [&](const std::string& mname, int32_t x0, int32_t x1) {
      InstancePinShape s;
      s.set_pin_name("VDD");
      s.set_layer_name("MET4");
      s.set_rect(x0, 0, x1, 1000);
      masters.at(mname).get_pg_pin_shapes().push_back(s);
    };
    add_pg("FILL_5000", 0, 5000);
    add_pg("FILL_2000", 0, 1000);  // broken right abutment!
    add_pg("FILL_1000", 0, 1000);
  }
  passed = check(planAndPlace() && checkClosedRing(), "Ring must close cleanly using continuous fillers") && passed;
  for (const auto& inst : FPDM.getDatabase().get_instance_list()) {
    if (!inst.is_delete_instance() && inst.get_placed()) {
      passed = check(inst.get_master_name() != "FILL_2000", "Broken-abutment filler FILL_2000 must be skipped") && passed;
    }
  }
  return passed;
}

bool testIOPadSourceValidation(const std::string& directory)
{
  bool passed = true;

  auto setup_source_ring = [&](const nlohmann::json& definition, bool load_routing_layers) {
    initRing(directory, 100000, 100000, 10000, 10000, {1000, 5000});
    auto& db = FPDM.getDatabase();
    auto& pwr = db.get_cell_master_map().at("POWER");
    InstancePinShape pwr_shape;
    pwr_shape.set_pin_name("VDD");
    pwr_shape.set_layer_name("MET4");
    pwr_shape.set_rect(2000, 4000, 8000, 8000);
    pwr.get_pg_pin_shapes().push_back(pwr_shape);

    addMaster("ANA_PAD", 10000, 10000);
    auto& ana = db.get_cell_master_map().at("ANA_PAD");
    InstancePinShape ana_shape;
    ana_shape.set_pin_name("AVDDI");
    ana_shape.set_layer_name("MET4");
    ana_shape.set_rect(2000, 4000, 8000, 8000);
    ana.get_pg_pin_shapes().push_back(ana_shape);

    if (load_routing_layers) {
      RoutingLayer met4;
      met4.set_name("MET4");
      met4.set_order(4);
      db.get_routing_layer_name_to_idx_map()["MET4"] = 0;
      db.get_routing_layer_list().push_back(met4);
      RoutingLayer met5;
      met5.set_name("MET5");
      met5.set_order(5);
      db.get_routing_layer_name_to_idx_map()["MET5"] = 1;
      db.get_routing_layer_list().push_back(met5);
    }

    auto& cfg = FPDM.getConfig();
    std::ofstream(cfg.io_cell_definition_file) << definition.dump();
  };

  auto base_def = nlohmann::json::parse(R"({
    "corner": {"master": "CORNER"},
    "power_members": [{"master": "POWER", "pin": "VDD", "net_pattern": ["VDD"], "source": {"layer": "MET4", "anchor_um": [5.0, 6.0]}}],
    "pad_sources": [
      {"master": "ANA_PAD", "pin": "AVDDI", "source": {"layer": "MET4", "anchor_um": [5.0, 6.0]}},
      {"master": "ABSENT_OPT_PAD", "pin": "AUX", "source": {"layer": "MET4", "anchor_um": [5.0, 6.0]}}
    ],
    "signal_masters": ["SIGNAL"],
    "filler_masters": [{"master": "FILL_1000", "width_micron": 1.0}, {"master": "FILL_5000", "width_micron": 5.0}]
  })");

  // 1. Valid power_members[].source and pad_sources[] must pass pre-floorplan validation even without routing layers loaded.
  setup_source_ring(base_def, false);
  {
    IOCellPlacer placer(FPDM.getConfig());
    const auto report = placer.checkCapacity();
    passed = check(report.fits, "Valid IO pad source declarations must pass pre-floorplan validation without routing layers") && passed;
  }

  auto expect_validation_error = [&](const nlohmann::json& bad_def, bool load_layers, const std::string& label) {
    setup_source_ring(bad_def, load_layers);
    bool threw = false;
    try {
      IOCellPlacer placer(FPDM.getConfig());
      (void) placer.checkCapacity();
    } catch (const std::runtime_error&) {
      threw = true;
    }
    passed = check(threw, "Expected IO definition validation failure for: " + label) && passed;
  };

  // 2. Anchor outside LEF pin geometry must fail early during IO definition validation.
  {
    auto def = base_def;
    def["power_members"][0]["source"]["anchor_um"] = {5.0, 1.0};
    expect_validation_error(def, false, "power_members anchor outside pin shape");
  }
  // 3. Pin with no geometry on declared source.layer must fail early.
  {
    auto def = base_def;
    def["pad_sources"][0]["source"]["layer"] = "MET5";
    expect_validation_error(def, true, "pad_sources pin missing on source.layer");
  }
  // 4. Unknown routing layer must fail when routing layers are loaded.
  {
    auto def = base_def;
    def["power_members"][0]["source"]["layer"] = "MET99";
    expect_validation_error(def, true, "unknown routing layer when tech layers loaded");
  }
  // 5. Duplicate (master, pin) across power_members and pad_sources must fail early.
  {
    auto def = base_def;
    def["pad_sources"].push_back({{"master", "POWER"}, {"pin", "VDD"}, {"source", {{"layer", "MET4"}, {"anchor_um", {5.0, 6.0}}}}});
    expect_validation_error(def, false, "duplicate (master, pin) across power_members and pad_sources");
  }
  return passed;
}

bool testBondPadPlacement(const std::string& directory)
{
  bool passed = true;
  const std::string def_file = directory + "/bondpad_def.json";

  auto write_definition = [&](const nlohmann::json& j) { std::ofstream(def_file) << j.dump(2); };
  const auto base_def = nlohmann::json::parse(R"({
    "corner": {"master": "CORNER"},
    "signal_masters": ["SIG_PAD", "OSC_PAD", "CUT_PAD"],
    "power_members": [
      {"master": "PAD_VDD", "pin": "VDD", "net_pattern": ["VDD"]},
      {"master": "PAD_VSS", "pin": "VSS", "net_pattern": ["VSS"]},
      {"master": "PAD_VSSIO", "pin": "VSSD", "net_pattern": ["VSSIO"]},
      {"master": "PAD_VDDIO", "pin": "VDDD", "net_pattern": ["VDDIO"]}
    ],
    "filler_masters": [
      {"master": "FILL10", "width_micron": 10.0},
      {"master": "FILL5", "width_micron": 5.0},
      {"master": "FILL1", "width_micron": 1.0},
      {"master": "FILL01", "width_micron": 0.1}
    ],
    "bond_pads": {
      "min_spacing_micron": 5.0,
      "rdl_spacing_micron": 5.0,
      "outer_overhang_micron": 0.4,
      "masters": {
        "BP_SR_STD":      {"footprints_um": [[-7.5, -0.4, 37.5, 67.6]]},
        "BP_SR_OSC":    {"footprints_um": [[-17.5, -0.4, 27.5, 67.6], [32.5, -0.4, 77.5, 67.6]]},
        "BP_STAG_OUTER": {"footprints_um": [[-10.0, -0.4, 40.0, 67.6]]},
        "BP_STAG_INNER":      {"footprints_um": [[-10.0, 73.415, 40.0, 141.415]]},
        "BP_STAG_OSC":    {"footprints_um": [[-22.5, -0.4, 27.5, 67.6], [32.5, -0.4, 82.5, 67.6]]}
      },
      "schemes": {
        "single_row": {"standard": ["BP_SR_STD"], "osc": ["BP_SR_OSC"]},
        "staggered":  {"standard": ["BP_STAG_OUTER", "BP_STAG_INNER"], "osc": ["BP_STAG_OSC"]}
      },
      "hosts": {
        "SIG_PAD": "standard",
        "OSC_PAD": "osc",
        "PAD_VDD": "standard",
        "PAD_VSS": "standard",
        "PAD_VSSIO": "standard",
        "PAD_VDDIO": "standard"
      }
    }
  })");
  write_definition(base_def);

  auto setup_bondpad_ring = [&](int32_t die_w, int32_t die_h, int32_t margin, int32_t num_sig, bool add_osc, bool add_cut, bool enable_bp, bool spread,
                              std::set<std::string> exclude = {}) {
    auto& db = FPDM.getDatabase();
    db = Database();
    db.set_micron_dbu(1000);
    db.get_die().set_rect(0, 0, die_w, die_h);
    db.get_core().set_rect(margin, margin, die_w - margin, die_h - margin);

    auto add_pad_master = [&](const std::string& name, int32_t w, int32_t h, bool corner, bool filler) {
      CellMaster m;
      m.set_name(name);
      m.set_width(w);
      m.set_height(h);
      m.set_pad(!corner && !filler);
      m.set_corner(corner);
      m.set_pad_filler(filler);
      db.get_cell_master_map().emplace(name, std::move(m));
    };
    add_pad_master("CORNER", 119500, 119500, true, false);
    add_pad_master("SIG_PAD", 30000, 119500, false, false);
    add_pad_master("OSC_PAD", 60000, 119500, false, false);
    add_pad_master("CUT_PAD", 30000, 119500, false, false);
    add_pad_master("PAD_VDD", 30000, 119500, false, false);
    add_pad_master("PAD_VSS", 30000, 119500, false, false);
    add_pad_master("PAD_VSSIO", 30000, 119500, false, false);
    add_pad_master("PAD_VDDIO", 30000, 119500, false, false);
    add_pad_master("FILL10", 10000, 119500, false, true);
    add_pad_master("FILL5", 5000, 119500, false, true);
    add_pad_master("FILL1", 1000, 119500, false, true);
    add_pad_master("FILL01", 100, 119500, false, true);
    // Pinless CLASS PAD bondpad masters.
    add_pad_master("BP_SR_STD", 30000, 119500, false, false);
    add_pad_master("BP_SR_OSC", 60000, 119500, false, false);
    add_pad_master("BP_STAG_OUTER", 30000, 119500, false, false);
    add_pad_master("BP_STAG_INNER", 30000, 119500, false, false);
    add_pad_master("BP_STAG_OSC", 60000, 119500, false, false);

    // Attach inner OBS TOP_MET to BP_STAG_INNER to exercise LEF OBS clearance as well as footprint clearance.
    {
      InstancePinShape obs;
      obs.set_layer_name("TOP_MET");
      obs.set_rect(-8500, 68600, 38500, 139915);
      obs.set_obs_spacing(400);
      db.get_cell_master_map().at("BP_STAG_INNER").get_obs_only_shapes().push_back(obs);
    }

    for (const char* net_name : {"VDD", "VSS", "VDDIO", "VSSIO"}) {
      Net net;
      net.set_name(net_name);
      db.get_net_list().push_back(net);
    }

    auto add_inst = [&](const std::string& name, const std::string& master_name, bool add_io_pin) {
      Instance inst;
      inst.set_name(name);
      inst.set_master_name(master_name);
      inst.set_from_netlist(true);
      const auto& m = db.get_cell_master_map().at(master_name);
      inst.set_width(m.get_width());
      inst.set_height(m.get_height());
      db.get_instance_name_to_idx_map()[name] = static_cast<int32_t>(db.get_instance_list().size());
      db.get_instance_list().push_back(inst);
      if (add_io_pin) {
        IOPin pin;
        pin.set_name("pin_" + name);
        db.get_io_pin_list().push_back(pin);
        Net net;
        net.set_name("net_" + name);
        NetPin io_np;
        io_np.set_pin_name("pin_" + name);
        io_np.set_io(true);
        NetPin pad_np;
        pad_np.set_instance_name(name);
        pad_np.set_pin_name("PAD");
        net.get_net_pin_list().push_back(io_np);
        net.get_net_pin_list().push_back(pad_np);
        db.get_net_list().push_back(net);
      }
    };
    for (int32_t i = 0; i < num_sig; ++i) {
      add_inst("u_sig_" + std::to_string(i), "SIG_PAD", true);
    }
    if (add_osc) {
      add_inst("u_osc", "OSC_PAD", true);
    }
    if (add_cut) {
      add_inst("u_cut", "CUT_PAD", false);
    }

    auto& cfg = FPDM.getConfig();
    cfg = Config();
    cfg.io_placer_mode = IOPlacerMode::kIOCell;
    cfg.io_cell_mode = PlacementMode::kAuto;
    cfg.io_cell_definition_file = def_file;
    cfg.io_cell_power_spacing_micron = 1000.0;
    cfg.core_power_net = "VDD";
    cfg.core_ground_net = "VSS";
    cfg.pg_io_core_connect.enabled = true;
    cfg.io_cell_bond_pad.enable = enable_bp;
    cfg.io_cell_bond_pad.spread_for_single_row = spread;
    cfg.io_cell_bond_pad.exclude_instances = std::move(exclude);
  };

  auto count_bondpads = [&]() {
    std::map<std::string, int32_t> counts;
    for (const auto& inst : FPDM.getDatabase().get_instance_list()) {
      if (inst.is_delete_instance() || !inst.get_placed()) {
        continue;
      }
      if (inst.get_name().starts_with("IO_BOND_")) {
        ++counts[inst.get_master_name()];
      }
    }
    return counts;
  };

  // 1. Perimeter-abundant ring with spread_for_single_row=true selects single_row,
  //    bonds signal + OSC + power pads, skips CUT_PAD/CORNER/FILL, and stays idempotent on repeat run.
  setup_bondpad_ring(1200000, 1200000, 140000, 8, /*add_osc=*/true, /*add_cut=*/true, /*enable_bp=*/true, /*spread=*/true);
  {
    IOCellPlacer placer(FPDM.getConfig());
    passed = check(placer.place(), "Auto single-row spread bondpad placement must succeed") && passed;
    const auto counts = count_bondpads();
    // 8 signal + 4*4 power = 24 standard, 1 OSC; CUT_PAD unbonded.
    passed = check(counts.size() == 2 && counts.at("BP_SR_STD") == 24 && counts.at("BP_SR_OSC") == 1,
                   "Expected 24 BP_SR_STD + 1 BP_SR_OSC (CUT_PAD unbonded)")
             && passed;
    // Verify exact co-origin and identical orientation with every host.
    const auto& db = FPDM.getDatabase();
    for (const auto& inst : db.get_instance_list()) {
      if (!inst.is_delete_instance() && inst.get_name().starts_with("IO_BOND_")) {
        const std::string host_name = inst.get_name().substr(8);
        const auto& host = db.get_instance_list().at(db.get_instance_name_to_idx_map().at(host_name));
        passed = check(inst.get_x() == host.get_x() && inst.get_y() == host.get_y() && inst.get_orient() == host.get_orient() && inst.get_fixed(),
                       "Bondpad must match host coordinate and orientation: " + inst.get_name())
                 && passed;
      }
    }
    // Repeat placement (simulating simple -> full floorplan) must NOT treat existing IO_BOND_* as signal IO cells.
    IOCellPlacer placer2(FPDM.getConfig());
    passed = check(placer2.checkCapacity().fits, "Repeated checkCapacity with existing IO_BOND_* must fit") && passed;
    passed = check(placer2.place(), "Repeated place() with existing IO_BOND_* must succeed idempotently") && passed;
    const auto counts2 = count_bondpads();
    passed = check(counts2 == counts, "Repeated place() must keep identical bondpad counts") && passed;
  }

  // 2. Dense ring where single_row cannot fit and core_margin=140 um (< 146.415 um bondpad+RDL)
  //    must fail closed with a core margin error (not silently allow bondpad/RDL core overlap).
  setup_bondpad_ring(700000, 700000, 140000, 32, /*add_osc=*/false, /*add_cut=*/false, /*enable_bp=*/true, /*spread=*/true);
  {
    IOCellPlacer placer(FPDM.getConfig());
    const auto report = placer.checkCapacity();
    passed = check(!report.fits && !report.error.empty() && report.error.find("die_builder.margin") != std::string::npos,
                   "Staggered ring at 140 um core margin must fail with explicit die_builder.margin diagnostic")
             && passed;
  }

  // 3. Same dense ring with core_margin=155 um (>= 146.415 um) + OSC succeeds using staggered,
  //    clears all 4 corners and nonadjacent OSC+T+B, and keeps core PG pads inside core projection.
  setup_bondpad_ring(800000, 800000, 155000, 36, /*add_osc=*/true, /*add_cut=*/false, /*enable_bp=*/true, /*spread=*/true);
  {
    IOCellPlacer placer(FPDM.getConfig());
    passed = check(placer.place(), "Dense staggered ring with 155 um margin + OSC must succeed") && passed;
    const auto counts = count_bondpads();
    const int32_t b_cnt = counts.contains("BP_STAG_OUTER") ? counts.at("BP_STAG_OUTER") : 0;
    const int32_t t_cnt = counts.contains("BP_STAG_INNER") ? counts.at("BP_STAG_INNER") : 0;
    const int32_t osc_cnt = counts.contains("BP_STAG_OSC") ? counts.at("BP_STAG_OSC") : 0;
    passed = check(b_cnt > 0 && t_cnt > 0 && osc_cnt == 1 && b_cnt + t_cnt == 36 + 16,
                   "Expected staggered B+T+OSC bondpads covering all 53 bondable hosts")
             && passed;
    // Verify every core PG pad (PAD_VDD/PAD_VSS) overlaps core_box tangentially (no outside_core skip).
    const auto& db = FPDM.getDatabase();
    const auto& core = db.get_core();
    for (const auto& inst : db.get_instance_list()) {
      if (inst.is_delete_instance() || !inst.get_placed()) {
        continue;
      }
      if (inst.get_master_name() == "PAD_VDD" || inst.get_master_name() == "PAD_VSS") {
        const auto& r = inst.get_bounding_rect();
        const bool horiz = (inst.get_orient() == PlacementOrientation::kN || inst.get_orient() == PlacementOrientation::kS);
        const bool overlaps = horiz ? (r.get_ur_x() > core.get_ll_x() && r.get_ll_x() < core.get_ur_x())
                                    : (r.get_ur_y() > core.get_ll_y() && r.get_ll_y() < core.get_ur_y());
        passed = check(overlaps, "Core PG pad must stay inside core tangential projection: " + inst.get_name()) && passed;
      }
    }
  }

  // 4. exclude_instances skips specific host instance while bonding remaining hosts.
  setup_bondpad_ring(1200000, 1200000, 140000, 4, /*add_osc=*/false, /*add_cut=*/false, /*enable_bp=*/true, /*spread=*/true, {"u_sig_0"});
  {
    IOCellPlacer placer(FPDM.getConfig());
    passed = check(placer.place(), "Bondpad placement with exclude_instances must succeed") && passed;
    const auto& db = FPDM.getDatabase();
    const auto& idx_map = db.get_instance_name_to_idx_map();
    passed = check(!idx_map.contains("IO_BOND_u_sig_0") && idx_map.contains("IO_BOND_u_sig_1"),
                   "Excluded host u_sig_0 must have no bondpad while u_sig_1 is bonded")
             && passed;
  }

  // Helper to write a cleanly filler-tiled edge for file-mode IO placement tests.
  auto emit_tiled_edge = [&](std::ostream& out, const std::string& edge_name, int32_t die_len_um, const std::string& orient,
                             const std::vector<std::tuple<std::string, int32_t, std::string, int32_t, std::string>>& items) {
    int32_t fill_id = 0;
    auto emit_fill = [&](int32_t start_dbu, int32_t end_dbu) {
      int32_t cur = start_dbu;
      for (auto [fname, fw] :
           {std::pair{"FILL10", 10000}, std::pair{"FILL5", 5000}, std::pair{"FILL1", 1000}, std::pair{"FILL01", 100}}) {
        while (cur + fw <= end_dbu) {
          out << "f_" << edge_name << "_" << fill_id++ << " " << edge_name << " " << (cur / 1000.0) << " " << fname << " " << orient << "\n";
          cur += fw;
        }
      }
    };
    int32_t cursor = 119500;
    const int32_t end_limit = die_len_um * 1000 - 119500;
    for (const auto& [name, off_um, master, width_um, item_orient] : items) {
      const int32_t off_dbu = off_um * 1000;
      emit_fill(cursor, off_dbu);
      out << name << " " << edge_name << " " << off_um << ".0 " << master << " " << item_orient << "\n";
      cursor = off_dbu + width_um * 1000;
    }
    emit_fill(cursor, end_limit);
  };

  // 5. FS-flipped single-row bondpad on bottom edge with 120 um core margin reaches y=119.9 um (< 5 um core clearance) -> must reject.
  setup_bondpad_ring(800000, 800000, 120000, 1, /*add_osc=*/false, /*add_cut=*/false, /*enable_bp=*/true, /*spread=*/false);
  {
    const std::string io_file = (std::filesystem::path(directory) / "bondpad_fs_clearance.io").string();
    {
      std::ofstream out(io_file);
      emit_tiled_edge(out, "bottom", 800, "N",
                      {{"u_sig_0", 200, "SIG_PAD", 30, "FS"},
                       {"vdd_b", 260, "PAD_VDD", 30, "N"},
                       {"vss_b", 320, "PAD_VSS", 30, "N"},
                       {"vssio_b", 380, "PAD_VSSIO", 30, "N"},
                       {"vddio_b", 440, "PAD_VDDIO", 30, "N"}});
      emit_tiled_edge(out, "right", 800, "W",
                      {{"vddio_r", 200, "PAD_VDDIO", 30, "W"},
                       {"vssio_r", 260, "PAD_VSSIO", 30, "W"},
                       {"vss_r", 320, "PAD_VSS", 30, "W"},
                       {"vdd_r", 380, "PAD_VDD", 30, "W"}});
      emit_tiled_edge(out, "top", 800, "S",
                      {{"vddio_t", 200, "PAD_VDDIO", 30, "S"},
                       {"vssio_t", 260, "PAD_VSSIO", 30, "S"},
                       {"vss_t", 320, "PAD_VSS", 30, "S"},
                       {"vdd_t", 380, "PAD_VDD", 30, "S"}});
      emit_tiled_edge(out, "left", 800, "E",
                      {{"vdd_l", 200, "PAD_VDD", 30, "E"},
                       {"vss_l", 260, "PAD_VSS", 30, "E"},
                       {"vssio_l", 320, "PAD_VSSIO", 30, "E"},
                       {"vddio_l", 380, "PAD_VDDIO", 30, "E"}});
    }
    auto& cfg = FPDM.getConfig();
    cfg.io_cell_mode = PlacementMode::kFile;
    cfg.io_cell_file = io_file;
    bool threw = false;
    try {
      IOCellPlacer placer(cfg);
      placer.place();
    } catch (const std::runtime_error& err) {
      threw = std::string(err.what()).find("die_builder.margin") != std::string::npos;
    }
    passed = check(threw, "FS-flipped bottom bondpad violating 5 um core clearance at 120 um margin must be rejected") && passed;
  }

  // 6. Single-row spread violating power.target_group_spacing=60 um must reject spread and fall back to staggered.
  setup_bondpad_ring(1200000, 1200000, 155000, 16, /*add_osc=*/false, /*add_cut=*/false, /*enable_bp=*/true, /*spread=*/true);
  {
    auto& cfg = FPDM.getConfig();
    cfg.io_cell_power_spacing_micron = 60.0;
    IOCellPlacer placer(cfg);
    passed = check(placer.place(), "Ring with 60 um power spacing target must fall back to staggered instead of violating power spacing") && passed;
    const auto counts = count_bondpads();
    passed = check(!counts.contains("BP_SR_STD") && counts.contains("BP_STAG_OUTER"),
                   "Single-row spread must be rejected when it violates power.target_group_spacing")
             && passed;
  }

  // 7. Infeasible core-PG projection on compact single-row (619 um die, 155 um margin, 16 signals)
  //    must NOT be clamped silently; must fall back to centered staggered keeping every core PG pad inside core.
  setup_bondpad_ring(619000, 619000, 155000, 16, /*add_osc=*/false, /*add_cut=*/false, /*enable_bp=*/true, /*spread=*/true);
  {
    IOCellPlacer placer(FPDM.getConfig());
    passed = check(placer.place(), "619 um ring with 155 um margin must pick centered staggered keeping core PG inside core") && passed;
    const auto& db = FPDM.getDatabase();
    const auto& core = db.get_core();
    for (const auto& inst : db.get_instance_list()) {
      if (inst.is_delete_instance() || !inst.get_placed()) {
        continue;
      }
      if (inst.get_master_name() == "PAD_VDD" || inst.get_master_name() == "PAD_VSS") {
        const auto& r = inst.get_bounding_rect();
        const bool horiz = (inst.get_orient() == PlacementOrientation::kN || inst.get_orient() == PlacementOrientation::kS);
        const bool overlaps = horiz ? (r.get_ur_x() > core.get_ll_x() && r.get_ll_x() < core.get_ur_x())
                                    : (r.get_ur_y() > core.get_ll_y() && r.get_ll_y() < core.get_ur_y());
        passed = check(overlaps, "Infeasible PG window must not be clamped; core PG pad must overlap core: " + inst.get_name()) && passed;
      }
    }
  }

  // 8. Excluded netlist power pad preserves its original name across repeat runs and stays unbonded.
  setup_bondpad_ring(1200000, 1200000, 140000, 4, /*add_osc=*/false, /*add_cut=*/false, /*enable_bp=*/true, /*spread=*/true, {"u_vss_dummy_0"});
  {
    auto& db = FPDM.getDatabase();
    Instance dummy_vss;
    dummy_vss.set_name("u_vss_dummy_0");
    dummy_vss.set_master_name("PAD_VSS");
    dummy_vss.set_from_netlist(true);
    dummy_vss.set_width(30000);
    dummy_vss.set_height(119500);
    db.get_instance_name_to_idx_map()["u_vss_dummy_0"] = static_cast<int32_t>(db.get_instance_list().size());
    db.get_instance_list().push_back(dummy_vss);

    IOCellPlacer placer1(FPDM.getConfig());
    passed = check(placer1.place(), "Placement with excluded netlist power pad must succeed") && passed;
    passed = check(db.get_instance_name_to_idx_map().contains("u_vss_dummy_0")
                       && !db.get_instance_name_to_idx_map().contains("IO_BOND_u_vss_dummy_0"),
                   "Excluded netlist power pad must keep its original name and remain unbonded")
             && passed;
    // Simulate a second floorplan run after reloading the DEF (fresh placer, no index cache).
    IOCellPlacer placer2(FPDM.getConfig());
    passed = check(placer2.place(), "Second run with preserved excluded netlist power pad must succeed") && passed;
    passed = check(db.get_instance_name_to_idx_map().contains("u_vss_dummy_0")
                       && !db.get_instance_name_to_idx_map().contains("IO_BOND_u_vss_dummy_0"),
                   "Second run must still keep excluded netlist power pad unbonded")
             && passed;
  }

  // 9. Removing bond_pads + disabling bonding must clean up stale IO_BOND_* without resurrecting them
  //    as signal pads AND must preserve an unrelated user DIST instance of a bondpad master.
  setup_bondpad_ring(1200000, 1200000, 140000, 4, /*add_osc=*/false, /*add_cut=*/false, /*enable_bp=*/true, /*spread=*/true);
  {
    IOCellPlacer placer1(FPDM.getConfig());
    passed = check(placer1.place(), "Initial bondpad run for cleanup test must succeed") && passed;
    auto& db = FPDM.getDatabase();
    Instance vendor;
    vendor.set_name("vendor_bump");
    vendor.set_master_name("BP_SR_STD");
    vendor.set_from_netlist(false);
    vendor.set_placed(true);
    vendor.set_fixed(true);
    vendor.set_coord(500000, 500000);
    vendor.set_width(30000);
    vendor.set_height(119500);
    vendor.set_bounding_rect(500000, 500000, 530000, 619500);
    db.get_instance_name_to_idx_map()["vendor_bump"] = static_cast<int32_t>(db.get_instance_list().size());
    db.get_instance_list().push_back(vendor);

    // Strip bond_pads from definition and disable bond_pad.enable.
    nlohmann::json no_bp_def = base_def;
    no_bp_def.erase("bond_pads");
    write_definition(no_bp_def);
    FPDM.getConfig().io_cell_bond_pad.enable = false;

    IOCellPlacer placer2(FPDM.getConfig());
    passed = check(placer2.place(), "Repeat run with bond_pads removed and disabled must succeed") && passed;
    passed = check(count_bondpads().empty(), "All stale IO_BOND_* instances must be deleted without resurrection") && passed;
    const auto& vendor_after = db.get_instance_list().at(db.get_instance_name_to_idx_map().at("vendor_bump"));
    passed = check(!vendor_after.is_delete_instance() && vendor_after.get_placed(),
                   "User-owned physical DIST instance must not be deleted by iFP bondpad cleanup")
             && passed;
    write_definition(base_def);
  }

  // 10. 26-host UNSAT 2-SAT chain terminates quickly & 27-host path finds exact global optimum (1, 14) for preferred host 0.
  {
    setup_bondpad_ring(1400000, 1400000, 155000, 26, /*add_osc=*/false, /*add_cut=*/false, /*enable_bp=*/true, /*spread=*/false);
    // Place PAD_VDD at index 0 followed by 26 SIG_PAD at 30 um pitch on bottom edge (27-host path).
    const std::string io_opt = (std::filesystem::path(directory) / "bondpad_path_opt.io").string();
    {
      std::ofstream out(io_opt);
      std::vector<std::tuple<std::string, int32_t, std::string, int32_t, std::string>> bot;
      bot.emplace_back("vdd_b", 200, "PAD_VDD", 30, "N");
      for (int i = 0; i < 26; ++i) {
        bot.emplace_back("u_sig_" + std::to_string(i), 230 + i * 30, "SIG_PAD", 30, "N");
      }
      bot.emplace_back("vss_b", 1080, "PAD_VSS", 30, "N");
      bot.emplace_back("vssio_b", 1140, "PAD_VSSIO", 30, "N");
      bot.emplace_back("vddio_b", 1200, "PAD_VDDIO", 30, "N");
      emit_tiled_edge(out, "bottom", 1400, "N", bot);
      emit_tiled_edge(out, "right", 1400, "W",
                      {{"vddio_r", 200, "PAD_VDDIO", 30, "W"}, {"vssio_r", 260, "PAD_VSSIO", 30, "W"}, {"vss_r", 320, "PAD_VSS", 30, "W"}, {"vdd_r", 380, "PAD_VDD", 30, "W"}});
      emit_tiled_edge(out, "top", 1400, "S",
                      {{"vddio_t", 200, "PAD_VDDIO", 30, "S"}, {"vssio_t", 260, "PAD_VSSIO", 30, "S"}, {"vss_t", 320, "PAD_VSS", 30, "S"}, {"vdd_t", 380, "PAD_VDD", 30, "S"}});
      emit_tiled_edge(out, "left", 1400, "E",
                      {{"vdd_l", 200, "PAD_VDD", 30, "E"}, {"vss_l", 260, "PAD_VSS", 30, "E"}, {"vssio_l", 320, "PAD_VSSIO", 30, "E"}, {"vddio_l", 380, "PAD_VDDIO", 30, "E"}});
    }
    auto& cfg = FPDM.getConfig();
    cfg.io_cell_mode = PlacementMode::kFile;
    cfg.io_cell_file = io_opt;
    auto& db = FPDM.getDatabase();
    IOCellPlacer placer(cfg);
    passed = check(placer.place(), "27-host path staggered placement must succeed") && passed;
    const auto& idx_map = db.get_instance_name_to_idx_map();
    const std::string vdd_b_master = db.get_instance_list().at(idx_map.at("IO_BOND_IO_POWER_vdd_bottom_0")).get_master_name();
    int32_t chain_outer = (vdd_b_master == "BP_STAG_OUTER") ? 1 : 0;
    for (int i = 0; i < 26; ++i) {
      if (db.get_instance_list().at(idx_map.at("IO_BOND_u_sig_" + std::to_string(i))).get_master_name() == "BP_STAG_OUTER") {
        ++chain_outer;
      }
    }
    passed = check(vdd_b_master == "BP_STAG_OUTER" && chain_outer == 14,
                   "Exact path DP must achieve global optimum (pg_outer=1, all_outer=14) on 27-host chain")
             && passed;
  }
  {
    // 26-host UNSAT chain: 24 standard hosts + 2 adjacent single-variant OSC_PAD hosts whose footprints clash.
    setup_bondpad_ring(1500000, 1500000, 155000, 24, /*add_osc=*/false, /*add_cut=*/false, /*enable_bp=*/true, /*spread=*/false);
    auto& db = FPDM.getDatabase();
    for (const char* osc_name : {"u_osc_a", "u_osc_b"}) {
      Instance inst;
      inst.set_name(osc_name);
      inst.set_master_name("OSC_PAD");
      inst.set_from_netlist(true);
      inst.set_width(60000);
      inst.set_height(119500);
      db.get_instance_name_to_idx_map()[osc_name] = static_cast<int32_t>(db.get_instance_list().size());
      db.get_instance_list().push_back(inst);
    }
    const std::string io_unsat = (std::filesystem::path(directory) / "bondpad_2sat_unsat.io").string();
    {
      std::ofstream out(io_unsat);
      std::vector<std::tuple<std::string, int32_t, std::string, int32_t, std::string>> bot;
      for (int i = 0; i < 24; ++i) {
        bot.emplace_back("u_sig_" + std::to_string(i), 200 + i * 30, "SIG_PAD", 30, "N");
      }
      bot.emplace_back("u_osc_a", 920, "OSC_PAD", 60, "N");
      bot.emplace_back("u_osc_b", 980, "OSC_PAD", 60, "N");
      bot.emplace_back("vdd_b", 1080, "PAD_VDD", 30, "N");
      bot.emplace_back("vss_b", 1140, "PAD_VSS", 30, "N");
      bot.emplace_back("vssio_b", 1200, "PAD_VSSIO", 30, "N");
      bot.emplace_back("vddio_b", 1260, "PAD_VDDIO", 30, "N");
      emit_tiled_edge(out, "bottom", 1500, "N", bot);
      emit_tiled_edge(out, "right", 1500, "W",
                      {{"vddio_r", 200, "PAD_VDDIO", 30, "W"}, {"vssio_r", 260, "PAD_VSSIO", 30, "W"}, {"vss_r", 320, "PAD_VSS", 30, "W"}, {"vdd_r", 380, "PAD_VDD", 30, "W"}});
      emit_tiled_edge(out, "top", 1500, "S",
                      {{"vddio_t", 200, "PAD_VDDIO", 30, "S"}, {"vssio_t", 260, "PAD_VSSIO", 30, "S"}, {"vss_t", 320, "PAD_VSS", 30, "S"}, {"vdd_t", 380, "PAD_VDD", 30, "S"}});
      emit_tiled_edge(out, "left", 1500, "E",
                      {{"vdd_l", 200, "PAD_VDD", 30, "E"}, {"vss_l", 260, "PAD_VSS", 30, "E"}, {"vssio_l", 320, "PAD_VSSIO", 30, "E"}, {"vddio_l", 380, "PAD_VDDIO", 30, "E"}});
    }
    auto& cfg = FPDM.getConfig();
    cfg.io_cell_mode = PlacementMode::kFile;
    cfg.io_cell_file = io_unsat;
    bool threw = false;
    try {
      IOCellPlacer placer(cfg);
      placer.place();
    } catch (const std::runtime_error&) {
      threw = true;
    }
    passed = check(threw, "26-host UNSAT chain must terminate quickly and reject infeasible spacing") && passed;
  }

  // 11. Exact {4, 7} um filler closure search: 426 um square die, 4 power hosts/edge, 0 signals, PG off -> (lead=0, trail=7) succeeds.
  {
    nlohmann::json f47_def = base_def;
    f47_def["filler_masters"] = {{{"master", "FILL7"}, {"width_micron", 7.0}}, {{"master", "FILL4"}, {"width_micron", 4.0}}};
    write_definition(f47_def);
    setup_bondpad_ring(426000, 426000, 140000, 0, /*add_osc=*/false, /*add_cut=*/false, /*enable_bp=*/true, /*spread=*/true);
    auto& db = FPDM.getDatabase();
    for (auto [name, w] : {std::pair{"FILL7", 7000}, std::pair{"FILL4", 4000}}) {
      CellMaster m;
      m.set_name(name);
      m.set_width(w);
      m.set_height(119500);
      m.set_pad_filler(true);
      db.get_cell_master_map().emplace(name, std::move(m));
    }
    FPDM.getConfig().pg_io_core_connect.enabled = false;
    IOCellPlacer placer(FPDM.getConfig());
    passed = check(placer.place(), "Exact {4, 7} um filler closure must find feasible (lead=0, trail=7) pair") && passed;
    write_definition(base_def);
  }

  // 12. Single-row-only definition on tight 700 um die with 32 signals must request auto_resize >= 819 um.
  {
    nlohmann::json sr_only = base_def;
    sr_only["bond_pads"]["schemes"].erase("staggered");
    write_definition(sr_only);
    setup_bondpad_ring(700000, 700000, 140000, 32, /*add_osc=*/false, /*add_cut=*/false, /*enable_bp=*/true, /*spread=*/true);
    IOCellPlacer placer(FPDM.getConfig());
    const auto cap = placer.checkCapacity();
    passed = check(!cap.fits && !cap.active_spans_fit && cap.required_die_width_dbu >= 819000 && cap.required_die_height_dbu >= 819000,
                   "Single-row-only auto_resize must propagate exact spread perimeter requirement (>= 819 um)")
             && passed;
    write_definition(base_def);
  }

  // 13. OBS-only core clearance violation & malformed bondpad definitions (empty scheme, duplicate variant,
  //     pin-bearing bondpad, CLASS COVER bondpad, mismatched LEF ORIGIN) must all be rejected.
  {
    // OBS-only failure: footprint ends at y=67.6 um (clears 140 um core), but OBS reaches y=139.8 um (< 0.4 um spacing to 140 um core).
    setup_bondpad_ring(1200000, 1200000, 140000, 4, /*add_osc=*/false, /*add_cut=*/false, /*enable_bp=*/true, /*spread=*/true);
    auto& db = FPDM.getDatabase();
    InstancePinShape bad_obs;
    bad_obs.set_layer_name("TOP_MET");
    bad_obs.set_rect(0, 68000, 30000, 139800);
    bad_obs.set_obs_spacing(400);
    db.get_cell_master_map().at("BP_SR_STD").get_obs_only_shapes().push_back(bad_obs);
    IOCellPlacer placer(FPDM.getConfig());
    const auto cap = placer.checkCapacity();
    passed = check(!cap.fits && cap.error.find("OBS") != std::string::npos,
                   "OBS-only core clearance violation must fail even when bondpad footprint clears core")
             && passed;
  }
  {
    auto expect_bad_def = [&](const nlohmann::json& bad_def, const std::string& label) {
      write_definition(bad_def);
      setup_bondpad_ring(1200000, 1200000, 140000, 4, false, false, true, true);
      bool threw = false;
      try {
        IOCellPlacer placer(FPDM.getConfig());
        placer.checkCapacity();
      } catch (const std::runtime_error&) {
        threw = true;
      }
      passed = check(threw, label) && passed;
    };
    nlohmann::json empty_scheme = base_def;
    empty_scheme["bond_pads"]["schemes"][""] = empty_scheme["bond_pads"]["schemes"]["single_row"];
    expect_bad_def(empty_scheme, "Empty bondpad scheme name must be rejected");

    nlohmann::json dup_variant = base_def;
    dup_variant["bond_pads"]["schemes"]["single_row"]["standard"] = {"BP_SR_STD", "BP_SR_STD"};
    expect_bad_def(dup_variant, "Duplicate bondpad variant within scheme must be rejected");

    write_definition(base_def);
    // Pin-bearing bondpad master.
    setup_bondpad_ring(1200000, 1200000, 140000, 4, false, false, true, true);
    FPDM.getDatabase().get_cell_master_map().at("BP_SR_STD").get_pg_pin_types()["VDD"] = PGNetType::kPower;
    bool threw_pin = false;
    try {
      IOCellPlacer placer(FPDM.getConfig());
      placer.checkCapacity();
    } catch (const std::runtime_error&) {
      threw_pin = true;
    }
    passed = check(threw_pin, "Pin-bearing bondpad master must be rejected") && passed;

    // Non-PAD (CLASS COVER) bondpad master.
    setup_bondpad_ring(1200000, 1200000, 140000, 4, false, false, true, true);
    FPDM.getDatabase().get_cell_master_map().at("BP_SR_STD").set_pad(false);
    bool threw_cls = false;
    try {
      IOCellPlacer placer(FPDM.getConfig());
      placer.checkCapacity();
    } catch (const std::runtime_error&) {
      threw_cls = true;
    }
    passed = check(threw_cls, "Non-PAD bondpad master must be rejected") && passed;

    // Mismatched LEF ORIGIN between host and bondpad master.
    setup_bondpad_ring(1200000, 1200000, 140000, 4, false, false, true, true);
    FPDM.getDatabase().get_cell_master_map().at("BP_SR_STD").set_origin_x(4000);
    bool threw_origin = false;
    try {
      IOCellPlacer placer(FPDM.getConfig());
      placer.checkCapacity();
    } catch (const std::runtime_error&) {
      threw_origin = true;
    }
    passed = check(threw_origin, "Mismatched LEF ORIGIN between host and bondpad master must be rejected") && passed;
  }

  // 14. Interior non-ring instance of a host master is NOT bonded, and a third custom scheme is reachable in auto mode.
  {
    nlohmann::json third_scheme_def = base_def;
    third_scheme_def["bond_pads"]["masters"]["PAD_NARROW"] = {{"footprints_um", {{3.0, 2.0, 27.0, 60.0}}}};
    third_scheme_def["bond_pads"]["schemes"]["custom_narrow"] = {{"standard", {"PAD_NARROW"}}, {"osc", {"BP_SR_OSC"}}};
    write_definition(third_scheme_def);
    setup_bondpad_ring(700000, 700000, 140000, 32, false, false, true, true);
    CellMaster narrow;
    narrow.set_name("PAD_NARROW");
    narrow.set_width(30000);
    narrow.set_height(119500);
    narrow.set_pad(true);
    FPDM.getDatabase().get_cell_master_map().emplace("PAD_NARROW", std::move(narrow));
    // 14a. Third custom scheme is reachable in auto mode when single_row & staggered fail.
    IOCellPlacer placer(FPDM.getConfig());
    passed = check(placer.place(), "Third custom scheme must be reachable in auto mode when single_row/staggered fail") && passed;
    const auto counts = count_bondpads();
    passed = check(counts.contains("PAD_NARROW") && counts.at("PAD_NARROW") == 32 + 16,
                   "Custom third scheme must bond all 48 ring hosts")
             && passed;
    // 14b. An interior placed host cell (not touching any die edge) is NOT bonded in file mode.
    {
      nlohmann::json int_def = third_scheme_def;
      int_def["bond_pads"]["hosts"]["INTERIOR_HOST"] = "standard";
      write_definition(int_def);
    }
    setup_bondpad_ring(800000, 800000, 140000, 1, false, false, true, false);
    {
      auto& db = FPDM.getDatabase();
      CellMaster int_m;
      int_m.set_name("INTERIOR_HOST");
      int_m.set_width(30000);
      int_m.set_height(119500);
      int_m.set_block(true);
      db.get_cell_master_map().emplace("INTERIOR_HOST", std::move(int_m));
      Instance interior;
      interior.set_name("u_interior_pad");
      interior.set_master_name("INTERIOR_HOST");
      interior.set_from_netlist(false);
      interior.set_placed(true);
      interior.set_fixed(true);
      interior.set_coord(300000, 300000);
      interior.set_width(30000);
      interior.set_height(119500);
      interior.set_bounding_rect(300000, 300000, 330000, 419500);
      db.get_instance_name_to_idx_map()["u_interior_pad"] = static_cast<int32_t>(db.get_instance_list().size());
      db.get_instance_list().push_back(interior);
      CellMaster narrow2;
      narrow2.set_name("PAD_NARROW");
      narrow2.set_width(30000);
      narrow2.set_height(119500);
      narrow2.set_pad(true);
      db.get_cell_master_map().emplace("PAD_NARROW", std::move(narrow2));

      const std::string io_int = (std::filesystem::path(directory) / "bondpad_interior_skip.io").string();
      {
        std::ofstream out(io_int);
        emit_tiled_edge(out, "bottom", 800, "N",
                        {{"u_sig_0", 200, "SIG_PAD", 30, "N"},
                         {"vdd_b", 260, "PAD_VDD", 30, "N"},
                         {"vss_b", 320, "PAD_VSS", 30, "N"},
                         {"vssio_b", 380, "PAD_VSSIO", 30, "N"},
                         {"vddio_b", 440, "PAD_VDDIO", 30, "N"}});
        emit_tiled_edge(out, "right", 800, "W",
                        {{"vddio_r", 200, "PAD_VDDIO", 30, "W"}, {"vssio_r", 260, "PAD_VSSIO", 30, "W"}, {"vss_r", 320, "PAD_VSS", 30, "W"}, {"vdd_r", 380, "PAD_VDD", 30, "W"}});
        emit_tiled_edge(out, "top", 800, "S",
                        {{"vddio_t", 200, "PAD_VDDIO", 30, "S"}, {"vssio_t", 260, "PAD_VSSIO", 30, "S"}, {"vss_t", 320, "PAD_VSS", 30, "S"}, {"vdd_t", 380, "PAD_VDD", 30, "S"}});
        emit_tiled_edge(out, "left", 800, "E",
                        {{"vdd_l", 200, "PAD_VDD", 30, "E"}, {"vss_l", 260, "PAD_VSS", 30, "E"}, {"vssio_l", 320, "PAD_VSSIO", 30, "E"}, {"vddio_l", 380, "PAD_VDDIO", 30, "E"}});
      }
      auto& cfg = FPDM.getConfig();
      cfg.io_cell_mode = PlacementMode::kFile;
      cfg.io_cell_file = io_int;
      IOCellPlacer placer_int(cfg);
      passed = check(placer_int.place(), "File-mode placement with unrelated interior SIG_PAD must succeed") && passed;
      passed = check(!db.get_instance_name_to_idx_map().contains("IO_BOND_u_interior_pad")
                         && db.get_instance_name_to_idx_map().contains("IO_BOND_u_sig_0"),
                     "Non-ring interior SIG_PAD must NOT receive a bondpad")
               && passed;
    }
    write_definition(base_def);
  }

  return passed;
}

bool testUnevenNetlistPowerPads(const std::string& directory)
{
  bool passed = true;
  for (bool fixed_counts : {false, true}) {
    initRing(directory, 180000, 100000, 10000, 10000, {1000});
    auto& db = FPDM.getDatabase();
    auto& config = FPDM.getConfig();
    addMaster("PAD_VSS", 10000, 10000);
    db.get_net_list().emplace_back().set_name("VSS");
    auto definition = nlohmann::json::parse(std::ifstream(config.io_cell_definition_file));
    definition["power_members"].push_back({{"master", "PAD_VSS"}, {"pin", "VSS"}, {"net_pattern", {"VSS"}}});
    std::ofstream(config.io_cell_definition_file) << definition.dump();
    for (int i = 0; i < 9; ++i) {
      const std::string name = "supply_" + std::to_string(i);
      db.get_instance_name_to_idx_map()[name] = db.get_instance_list().size();
      auto& pad = db.get_instance_list().emplace_back();
      pad.set_name(name);
      pad.set_master_name(i < 8 ? "PAD_VSS" : "POWER");
      pad.set_from_netlist(true);
    }
    if (fixed_counts) {
      config.io_cell_power_groups_per_side = {1, 1, 1, 1};
    }
    IOCellPlacer placer(config);
    if (!fixed_counts) {
      const auto capacity = placer.checkCapacity();
      int64_t groups = 0;
      for (const auto& side : capacity.sides) {
        groups += side.group_count;
      }
      passed = check(capacity.fits && groups == 8 && placer.place() && checkClosedRing(),
                     "The most numerous power master must determine the minimum group count") && passed;
      for (const auto& pad : db.get_instance_list()) {
        passed = check(!pad.is_from_netlist() || (pad.get_placed() && !pad.is_delete_instance()), "Every netlist pad must be placed") && passed;
      }
    } else {
      bool rejected = false;
      try {
        placer.place();
      } catch (const std::runtime_error& error) {
        rejected = std::string(error.what()).find("netlist IO power pad") != std::string::npos;
      }
      passed = check(rejected, "Insufficient explicit package counts must reject unused netlist power pads") && passed;
    }
  }
  // Only the shorter sides can accept a second package and still close with whole fillers.
  initRing(directory, 90000, 70000, 10000, 10000, {6000});
  for (int i = 0; i < 6; ++i) {
    addPad("power_" + std::to_string(i));
    FPDM.getDatabase().get_instance_list().back().set_master_name("POWER");
  }
  IOCellPlacer placer(FPDM.getConfig());
  const auto capacity = placer.checkCapacity();
  passed = check(capacity.fits && capacity.sides[1].group_count == 2 && capacity.sides[3].group_count == 2 && placer.place() && checkClosedRing(),
                 "Extra power packages must use sides with exact filler closure") && passed;
  return passed;
}

bool testPowerGroupSizingAndDistribution(const std::string& directory)
{
  bool passed = true;

  auto setup_4member_ring = [&](int32_t die_w, int32_t die_h, int32_t margin, int32_t num_sig, bool use_power_groups_def = false,
                                int32_t def_min_groups = 1, double def_max_spacing = 1000.0) {
    auto& db = FPDM.getDatabase();
    db = Database();
    db.set_micron_dbu(1000);
    db.set_manufacture_grid(5);
    db.get_die().set_rect(0, 0, die_w, die_h);
    db.get_core().set_rect(margin, margin, die_w - margin, die_h - margin);
    auto& site = db.get_site_map()["SITE"];
    site.set_name("SITE");
    site.set_width(200);
    site.set_height(1400);
    for (const auto* net_name : {"VDD", "VSS", "VDDIO", "VSSIO"}) {
      db.get_net_list().emplace_back().set_name(net_name);
    }
    db.get_routing_layer_name_to_idx_map()["MET4"] = 0;
    auto& met4 = db.get_routing_layer_list().emplace_back();
    met4.set_name("MET4");

    addMaster("CORNER", 119500, 119500);
    addMaster("SIG_M", 30000, 119500);
    addMaster("VDD_M", 30000, 119500);
    addMaster("VSS_M", 30000, 119500);
    addMaster("VDDIO_M", 30000, 119500);
    addMaster("VSSIO_M", 30000, 119500);
    addMaster("BP_SR", 30000, 119500);
    db.get_cell_master_map().at("BP_SR").set_pad(true);
    for (const auto* m : {"VDD_M", "VSS_M"}) {
      InstancePinShape shape;
      shape.set_pin_name(std::string(m) == "VDD_M" ? "VDD" : "VSS");
      shape.set_layer_name("MET4");
      shape.set_rect(5000, 100000, 25000, 119500);
      db.get_cell_master_map().at(m).get_pg_pin_shapes().push_back(shape);
    }
    for (const auto& [fname, fw] : std::vector<std::pair<std::string, int32_t>>{
             {"F10", 10000}, {"F5", 5000}, {"F1", 1000}, {"F01", 100}, {"F001", 10}, {"F0001", 1}}) {
      addMaster(fname, fw, 119500);
    }
    for (int32_t i = 0; i < num_sig; ++i) {
      const std::string name = "u_sig_" + std::to_string(i);
      db.get_instance_name_to_idx_map()[name] = static_cast<int32_t>(db.get_instance_list().size());
      auto& inst = db.get_instance_list().emplace_back();
      inst.set_name(name);
      inst.set_master_name("SIG_M");
      inst.set_from_netlist(true);
    }

    nlohmann::json def_json = {
        {"corner", {{"master", "CORNER"}}},
        {"signal_masters", {"SIG_M"}},
        {"filler_masters",
         {{{"master", "F10"}, {"width_micron", 10.0}},
          {{"master", "F5"}, {"width_micron", 5.0}},
          {{"master", "F1"}, {"width_micron", 1.0}},
          {{"master", "F01"}, {"width_micron", 0.1}},
          {{"master", "F001"}, {"width_micron", 0.01}},
          {{"master", "F0001"}, {"width_micron", 0.001}}}},
        {"bond_pads",
         {{"min_spacing_micron", 5.0},
          {"rdl_spacing_micron", 5.0},
          {"outer_overhang_micron", 0.4},
          {"masters", {{"BP_SR", {{"footprints_um", {{-7.5, -0.4, 37.5, 67.6}}}}}}},
          {"schemes", {{"single_row", {{"standard", {"BP_SR"}}}}}},
          {"hosts", {{"SIG_M", "standard"}, {"VDD_M", "standard"}, {"VSS_M", "standard"}, {"VDDIO_M", "standard"}, {"VSSIO_M", "standard"}}}}},
    };
    const nlohmann::json members = {
        {{"master", "VDD_M"}, {"pin", "VDD"}, {"net_pattern", {"VDD"}}},
        {{"master", "VSS_M"}, {"pin", "VSS"}, {"net_pattern", {"VSS"}}},
        {{"master", "VSSIO_M"}, {"pin", "VSSD"}, {"net_pattern", {"VSSIO"}}},
        {{"master", "VDDIO_M"}, {"pin", "VDDD"}, {"net_pattern", {"VDDIO"}}},
    };
    if (use_power_groups_def) {
      def_json["power_groups"] = nlohmann::json::array({{
          {"name", "supply"},
          {"min_groups_per_side", def_min_groups},
          {"max_spacing_micron", def_max_spacing},
          {"members", members},
      }});
    } else {
      def_json["power_members"] = members;
    }
    const std::string def_path = directory + "/power_sizing_def.json";
    std::ofstream(def_path) << def_json.dump();

    auto& cfg = FPDM.getConfig();
    cfg = Config();
    cfg.io_placer_mode = IOPlacerMode::kIOCell;
    cfg.io_cell_mode = PlacementMode::kAuto;
    cfg.io_cell_definition_file = def_path;
    cfg.ip_temp_directory_path = directory + "/";
    cfg.die_mode = DieMode::kDieSize;
    cfg.die_site_name = "SITE";
    cfg.die_width_micron = die_w / 1000.0;
    cfg.die_height_micron = die_h / 1000.0;
    cfg.die_margin_left_micron = margin / 1000.0;
    cfg.die_margin_right_micron = margin / 1000.0;
    cfg.die_margin_top_micron = margin / 1000.0;
    cfg.die_margin_bottom_micron = margin / 1000.0;
    cfg.core_power_net = "VDD";
    cfg.core_ground_net = "VSS";
    cfg.pg_io_core_connect.enabled = true;
  };

  // 1. Core-limited 4000x4000 um die with only 32 signal pads (8/side = 240 um < 1000 um):
  //    line_len = 3761 um, W_pkg = 120 um, spacing = 1000 um -> ceil(3761 / 1120) = 4 groups/side,
  //    uniformly distributed inside Core [140, 3860] um with inter-group gaps <= 1000 um.
  setup_4member_ring(4000000, 4000000, 140000, 32);
  {
    IOCellPlacer placer(FPDM.getConfig());
    const auto cap = placer.checkCapacity();
    passed = check(cap.fits && cap.sides[0].group_count == 4 && cap.sides[1].group_count == 4 && cap.sides[2].group_count == 4
                       && cap.sides[3].group_count == 4,
                   "4000 um core-limited die must place 4 power groups per side")
             && passed;
    passed = check(placer.place() && checkClosedRing(), "4000 um core-limited die must place and close ring cleanly") && passed;
    const auto& db = FPDM.getDatabase();
    const auto& core = db.get_core();
    std::vector<int32_t> bottom_vdd_x;
    int32_t bottom_sig_cnt = 0;
    int32_t bottom_sig_min_x = INT32_MAX;
    int32_t bottom_sig_max_x = INT32_MIN;
    for (const auto& inst : db.get_instance_list()) {
      if (inst.is_delete_instance() || !inst.get_placed()) {
        continue;
      }
      if (inst.get_master_name() == "SIG_M" && inst.get_bounding_rect().get_ll_y() == 0) {
        ++bottom_sig_cnt;
        bottom_sig_min_x = std::min(bottom_sig_min_x, inst.get_bounding_rect().get_ll_x());
        bottom_sig_max_x = std::max(bottom_sig_max_x, inst.get_bounding_rect().get_ur_x());
      }
      if (inst.get_master_name() == "VDD_M" || inst.get_master_name() == "VSS_M") {
        const auto& r = inst.get_bounding_rect();
        const bool horiz = (inst.get_orient() == PlacementOrientation::kN || inst.get_orient() == PlacementOrientation::kS);
        const bool inside_core = horiz ? (r.get_ll_x() >= core.get_ll_x() && r.get_ur_x() <= core.get_ur_x())
                                       : (r.get_ll_y() >= core.get_ll_y() && r.get_ur_y() <= core.get_ur_y());
        passed = check(inside_core, "Core PG pad must lie inside core projection: " + inst.get_name()) && passed;
        if (inst.get_master_name() == "VDD_M" && r.get_ll_y() == 0) {
          bottom_vdd_x.push_back(r.get_ll_x());
        }
      }
    }
    std::ranges::sort(bottom_vdd_x);
    passed = check(bottom_vdd_x.size() == 4, "Bottom edge must have 4 VDD_M pads") && passed;
    if (bottom_vdd_x.size() == 4) {
      for (size_t k = 1; k < bottom_vdd_x.size(); ++k) {
        const int32_t pitch = bottom_vdd_x[k] - bottom_vdd_x[k - 1];
        const int32_t edge_gap = pitch - 120000;
        passed = check(edge_gap <= 1000000, "Inter-group edge gap must stay <= target_group_spacing (1000 um)") && passed;
      }
      passed = check(bottom_sig_cnt == 8 && (bottom_sig_max_x - bottom_sig_min_x == 8 * 30000)
                         && bottom_vdd_x[1] + 120000 == bottom_sig_min_x && bottom_sig_max_x == bottom_vdd_x[2],
                     "Plan A1 must keep all 8 bottom signals in one zero-gap contiguous block tightly bracketed by P_1 and P_2")
               && passed;
      passed = check(bottom_vdd_x.front() <= 900000 && bottom_vdd_x.back() >= 2950000,
                     "Outer extra power groups P_0 and P_3 must cover the 4000 um Core edge")
               && passed;
    }
    // 1b. Same 4000 um core-limited die with single_row bondpad spread enabled must preserve
    //     outer distributed power groups while keeping the central 8-signal block compact at 50 um single-row pitch.
    FPDM.getConfig().io_cell_bond_pad.enable = true;
    FPDM.getConfig().io_cell_bond_pad.spread_for_single_row = true;
    IOCellPlacer bp_placer(FPDM.getConfig());
    passed = check(bp_placer.place(), "4000 um die with single_row bondpads must place cleanly") && passed;
    std::vector<int32_t> bp_bottom_vdd_x;
    int32_t bp_sig_min_x = INT32_MAX;
    int32_t bp_sig_max_x = INT32_MIN;
    int32_t bp_count = 0;
    for (const auto& inst : db.get_instance_list()) {
      if (inst.is_delete_instance() || !inst.get_placed()) {
        continue;
      }
      if (inst.get_name().starts_with("IO_BOND_")) {
        ++bp_count;
      } else if (inst.get_master_name() == "VDD_M" && inst.get_bounding_rect().get_ll_y() == 0) {
        bp_bottom_vdd_x.push_back(inst.get_bounding_rect().get_ll_x());
      } else if (inst.get_master_name() == "SIG_M" && inst.get_bounding_rect().get_ll_y() == 0) {
        bp_sig_min_x = std::min(bp_sig_min_x, inst.get_bounding_rect().get_ll_x());
        bp_sig_max_x = std::max(bp_sig_max_x, inst.get_bounding_rect().get_ur_x());
      }
    }
    std::ranges::sort(bp_bottom_vdd_x);
    passed = check(bp_count == 32 + 16 * 4 && bp_bottom_vdd_x.size() == 4 && bp_bottom_vdd_x.front() < 900000 && bp_bottom_vdd_x.back() > 2900000
                       && (bp_sig_max_x - bp_sig_min_x == 7 * 50000 + 30000),
                   "Single-row bondpad spread must keep outer power groups distributed and central 8-signal block at exact 50 um pitch")
             && passed;
  }
  //    1000x1000 um die (line=761 um < 1120 -> N_edge=1), 80 signals (20/side = 600 um < 1000 um):
  //    - default max_signals_per_group=16 -> ceil(20/16) = 2 groups/side (total 600+240=840 -> triggers auto-resize or fits larger die)
  //    - on 1200x1200 um die (line=961 um < 1120 -> N_edge=1), 20 signals/side (600 um):
  //      * max_signals_per_group=16 -> 2 groups/side (600 + 240 = 840 <= 961)
  //      * max_signals_per_group=8  -> 3 groups/side (600 + 360 = 960 <= 961)
  //      * max_signals_per_group=0  -> 1 group/side  (disabled SSO cap, N_edge=1)
  setup_4member_ring(1200000, 1200000, 140000, 80);
  {
    const auto cap_def = IOCellPlacer(FPDM.getConfig()).checkCapacity();
    passed = check(cap_def.fits && cap_def.sides[0].group_count == 2,
                   "20 signals/side with default max_signals_per_group=16 must yield 2 groups/side")
             && passed;
    FPDM.getConfig().io_cell_power_max_signals_per_group = 8;
    const auto cap_sso8 = IOCellPlacer(FPDM.getConfig()).checkCapacity();
    passed = check(cap_sso8.fits && cap_sso8.sides[0].group_count == 3,
                   "20 signals/side with max_signals_per_group=8 must yield 3 groups/side")
             && passed;
    FPDM.getConfig().io_cell_power_max_signals_per_group = 0;
    const auto cap_sso0 = IOCellPlacer(FPDM.getConfig()).checkCapacity();
    passed = check(cap_sso0.fits && cap_sso0.sides[0].group_count == 1,
                   "20 signals/side with max_signals_per_group=0 must disable SSO cap and yield 1 group/side")
             && passed;
  }

  // 3. Netlist power group floor: small 700x700 um die (line=461 um) with 8 complete netlist power groups
  //    must place all 8 groups (2 per side) and leave zero unplaced netlist power pads.
  setup_4member_ring(700000, 700000, 140000, 8);
  {
    auto& db = FPDM.getDatabase();
    for (int32_t g = 0; g < 8; ++g) {
      for (const auto* m : {"VDD_M", "VSS_M", "VSSIO_M", "VDDIO_M"}) {
        const std::string name = std::string("u_nl_") + m + "_" + std::to_string(g);
        db.get_instance_name_to_idx_map()[name] = static_cast<int32_t>(db.get_instance_list().size());
        auto& inst = db.get_instance_list().emplace_back();
        inst.set_name(name);
        inst.set_master_name(m);
        inst.set_from_netlist(true);
      }
    }
    IOCellPlacer placer(FPDM.getConfig());
    const auto cap = placer.checkCapacity();
    const int64_t total_groups = cap.sides[0].group_count + cap.sides[1].group_count + cap.sides[2].group_count + cap.sides[3].group_count;
    passed = check(cap.fits && total_groups == 8, "Auto sizing must preserve all 8 netlist power groups") && passed;
    passed = check(placer.place() && checkClosedRing(), "Ring with 8 netlist power groups must place cleanly") && passed;
    int32_t unplaced_nl_pwr = 0;
    for (const auto& inst : db.get_instance_list()) {
      if (inst.is_from_netlist() && !inst.get_placed()
          && (inst.get_master_name() == "VDD_M" || inst.get_master_name() == "VSS_M" || inst.get_master_name() == "VDDIO_M"
              || inst.get_master_name() == "VSSIO_M")) {
        ++unplaced_nl_pwr;
      }
    }
    passed = check(unplaced_nl_pwr == 0, "Zero netlist power pads may remain unplaced when absorbed by floor") && passed;
  }

  // 4. Explicit groups_per_side override (asymmetric per-edge counts) overrides auto spacing & SSO.
  setup_4member_ring(3000000, 3000000, 140000, 16);
  {
    auto& cfg = FPDM.getConfig();
    cfg.io_cell_power_groups_per_side = {3, 1, 2, 1};
    IOCellPlacer placer(cfg);
    const auto cap = placer.checkCapacity();
    passed = check(cap.fits && cap.sides[0].group_count == 3 && cap.sides[1].group_count == 1 && cap.sides[2].group_count == 2
                       && cap.sides[3].group_count == 1,
                   "Explicit groups_per_side {3, 1, 2, 1} must override automatic sizing")
             && passed;
    passed = check(placer.place() && checkClosedRing(), "Asymmetric explicit groups_per_side must place and close ring cleanly") && passed;
  }

  // 5. io_cell_definition.json power_groups[].min_groups_per_side & max_spacing_micron fallback,
  //    overridden when floorplan config sets them explicitly.
  setup_4member_ring(1200000, 1200000, 140000, 8, /*use_power_groups_def=*/true, /*def_min_groups=*/2, /*def_max_spacing=*/400.0);
  {
    // Unoverridden config picks up definition max_spacing=400 (line=961, pkg=120 -> ceil(961/520)=2) and min_groups=2.
    const auto cap_from_def = IOCellPlacer(FPDM.getConfig()).checkCapacity();
    passed = check(cap_from_def.fits && cap_from_def.sides[0].group_count == 2,
                   "io_cell_definition power_groups defaults must apply when floorplan config omits them")
             && passed;
    // Explicit floorplan config overrides definition defaults back to 1000 um / min 1 -> 1 group/side.
    auto& cfg = FPDM.getConfig();
    cfg.io_cell_power_spacing_micron = 1000.0;
    cfg.io_cell_power_spacing_explicit = true;
    cfg.io_cell_power_min_groups_per_side = 1;
    cfg.io_cell_power_min_groups_explicit = true;
    const auto cap_override = IOCellPlacer(cfg).checkCapacity();
    passed = check(cap_override.fits && cap_override.sides[0].group_count == 1,
                   "Explicit floorplan config must override io_cell_definition power defaults")
             && passed;
  }

  // 6. Bus-contiguous side assignment + Plan A1 tight bracketed layout + abutted ring_cells:
  //    48 bus pads (bus_a_0..11, bus_b_0..11, bus_c_0..11, bus_d_0..11) added in interleaved/reverse
  //    netlist order on a 2100x2100 um die must partition into 4 intact 12-bit buses (one per side)
  //    in natural bit order 0..11, each forming a single 360 um contiguous block tightly bracketed by
  //    [PWR_0][12 bus pads][PWR_1] with ring_cells (POC_M) directly abutting PWR_1.
  setup_4member_ring(2100000, 2100000, 150000, 0);
  {
    auto& db = FPDM.getDatabase();
    addMaster("POC_M", 30000, 119500);
    db.get_net_list().emplace_back().set_name("POC");
    {
      std::ifstream in(FPDM.getConfig().io_cell_definition_file);
      nlohmann::json def_j = nlohmann::json::parse(in);
      def_j["ring_cells"] = nlohmann::json::array({{{"master", "POC_M"}, {"count", 4}}});
      def_j["forbidden_adjacencies"]
          = nlohmann::json::array({{{"left", "VDD_M"}, {"right", "POC_M"}}, {{"left", "POC_M"}, {"right", "VDD_M"}}});
      std::ofstream(FPDM.getConfig().io_cell_definition_file) << def_j.dump();
    }
    const std::array<const char*, 4> prefixes{"bus_a_", "bus_b_", "bus_c_", "bus_d_"};
    // Insert in scrambled bit and bus order (11 down to 0, cycling d/b/a/c) to verify natural sort.
    for (int32_t bit = 11; bit >= 0; --bit) {
      for (size_t p : {size_t{3}, size_t{1}, size_t{0}, size_t{2}}) {
        const std::string name = std::string(prefixes[p]) + std::to_string(bit);
        db.get_instance_name_to_idx_map()[name] = static_cast<int32_t>(db.get_instance_list().size());
        auto& inst = db.get_instance_list().emplace_back();
        inst.set_name(name);
        inst.set_master_name("SIG_M");
        inst.set_from_netlist(true);
      }
    }
    IOCellPlacer placer(FPDM.getConfig());
    passed = check(placer.place() && checkClosedRing(), "2100 um 4-bus Plan A1 ring must place and close cleanly") && passed;

    const auto& die = db.get_die();
    auto side_of = [&](const PlanarRect& r) -> int32_t {
      if (r.get_ll_y() == die.get_ll_y()) return 0;
      if (r.get_ur_x() == die.get_ur_x()) return 1;
      if (r.get_ur_y() == die.get_ur_y()) return 2;
      if (r.get_ll_x() == die.get_ll_x()) return 3;
      return -1;
    };
    // Counterclockwise offset from each edge's starting corner (matching IOCellPlacer::placeCell).
    auto ccw_offset = [&](int32_t s, const PlanarRect& r) -> int32_t {
      switch (s) {
        case 0: return r.get_ll_x() - die.get_ll_x();
        case 1: return r.get_ll_y() - die.get_ll_y();
        case 2: return die.get_ur_x() - r.get_ur_x();
        case 3: return die.get_ur_y() - r.get_ur_y();
        default: return -1;
      }
    };

    const auto& idx_map = db.get_instance_name_to_idx_map();
    for (size_t s = 0; s < 4; ++s) {
      int32_t prev_off = -1;
      for (int32_t bit = 0; bit < 12; ++bit) {
        const std::string name = std::string(prefixes[s]) + std::to_string(bit);
        const auto& inst = db.get_instance_list().at(idx_map.at(name));
        const int32_t placed_side = side_of(inst.get_bounding_rect());
        const int32_t off = ccw_offset(static_cast<int32_t>(s), inst.get_bounding_rect());
        passed = check(placed_side == static_cast<int32_t>(s),
                       "Bus pad " + name + " must stay grouped on side " + std::to_string(s))
                 && passed;
        if (bit > 0) {
          passed = check(off == prev_off + 30000,
                         "Adjacent bus bits must abut in ascending natural order without internal filler: " + name)
                   && passed;
        }
        prev_off = off;
      }
      // Verify tight power-group bracketing around the 12-pad bus block: [PWR (120 um)][12 sigs (360 um)][PWR (120 um)].
      int32_t pwr_min = INT32_MAX;
      int32_t pwr_max = INT32_MIN;
      int32_t poc_off = -1;
      for (const auto& inst : db.get_instance_list()) {
        if (inst.is_delete_instance() || !inst.get_placed() || side_of(inst.get_bounding_rect()) != static_cast<int32_t>(s)) {
          continue;
        }
        const auto& m = inst.get_master_name();
        const int32_t off = ccw_offset(static_cast<int32_t>(s), inst.get_bounding_rect());
        if (m == "VDD_M" || m == "VSS_M" || m == "VSSIO_M" || m == "VDDIO_M") {
          pwr_min = std::min(pwr_min, off);
          pwr_max = std::max(pwr_max, off + 30000);
        } else if (m == "POC_M") {
          poc_off = off;
        }
      }
      const int32_t sig_first = ccw_offset(static_cast<int32_t>(s),
                                           db.get_instance_list().at(idx_map.at(std::string(prefixes[s]) + "0")).get_bounding_rect());
      passed = check(pwr_min + 120000 == sig_first && sig_first + 360000 + 120000 == pwr_max,
                     "Power packages must tightly bracket the 12-bit bus block with zero filler gap on side " + std::to_string(s))
               && passed;
      const bool rev_pkg = (s == 1 || s == 2);
      const int32_t expected_poc = rev_pkg ? (pwr_min - 30000) : pwr_max;
      passed = check(poc_off == expected_poc,
                     "ring_cells (POC_M) must abut the VDDIO_M outer side of the power package on side " + std::to_string(s))
               && passed;
    }
  }

  // 7. Intact multi-wire peripheral bus grouping + 2-hop placed-macro barycenter edge preference:
  //    4-wire SPI, 2-wire I2C, and 2-wire UART must each stay intact on a single edge (no mid-bus corner splits),
  //    and a bus connected via glue logic to a placed Left-edge SRAM macro prefers the Left edge.
  setup_4member_ring(1720000, 1720000, 140000, 0);
  {
    auto& db = FPDM.getDatabase();
    addMaster("SRAM_M", 200000, 200000);
    addMaster("BUF_M", 2000, 2000);
    db.get_instance_name_to_idx_map()["u_left_sram"] = static_cast<int32_t>(db.get_instance_list().size());
    auto& sram = db.get_instance_list().emplace_back();
    sram.set_name("u_left_sram");
    sram.set_master_name("SRAM_M");
    sram.set_macro(true);
    sram.set_from_netlist(true);
    sram.set_placed(true);
    sram.set_fixed(true);
    sram.set_coord(160000, 760000);
    sram.set_bounding_rect(160000, 760000, 360000, 960000);

    const std::vector<std::string> pad_names = {
        "gpio_pads[0].u_pad", "gpio_pads[1].u_pad", "gpio_pads[2].u_pad", "gpio_pads[3].u_pad",
        "gpio_pads[4].u_pad", "gpio_pads[5].u_pad", "gpio_pads[6].u_pad", "gpio_pads[7].u_pad",
        "u_clk_pad.u_cell",   "u_fault_pad.u_cell", "u_reset_pad.u_cell",
        "u_i2c_scl_pad.u_pad", "u_i2c_sda_pad.u_pad",
        "u_spi_cs_pad.u_cell", "u_spi_miso_pad.u_cell", "u_spi_mosi_pad.u_cell", "u_spi_sck_pad.u_cell",
        "u_uart_rx_pad.u_cell", "u_uart_tx_pad.u_cell",
    };
    for (const auto& name : pad_names) {
      db.get_instance_name_to_idx_map()[name] = static_cast<int32_t>(db.get_instance_list().size());
      auto& inst = db.get_instance_list().emplace_back();
      inst.set_name(name);
      inst.set_master_name("SIG_M");
      inst.set_from_netlist(true);
    }
    // Connect SPI bus via 4 separate buffer cells + multi-fanout internal net (so it isn't a 1-hop dedicated analog cluster,
    // exercising the Stage-2 digital bus barycenter preference toward u_left_sram on the Left edge).
    for (size_t k = 0; k < 4; ++k) {
      const std::string bname = "u_spi_buf_" + std::to_string(k);
      db.get_instance_name_to_idx_map()[bname] = static_cast<int32_t>(db.get_instance_list().size());
      auto& buf = db.get_instance_list().emplace_back();
      buf.set_name(bname);
      buf.set_master_name("BUF_M");
      buf.set_from_netlist(true);

      const std::string sname = "u_spi_sink_" + std::to_string(k);
      db.get_instance_name_to_idx_map()[sname] = static_cast<int32_t>(db.get_instance_list().size());
      auto& sink = db.get_instance_list().emplace_back();
      sink.set_name(sname);
      sink.set_master_name("BUF_M");
      sink.set_from_netlist(true);

      const std::string pad_n = pad_names[13 + k];
      auto& n1 = db.get_net_list().emplace_back();
      n1.set_name("n_spi_pad_" + std::to_string(k));
      n1.get_net_pin_list().emplace_back().set_instance_name(pad_n);
      n1.get_net_pin_list().emplace_back().set_instance_name(bname);

      auto& n2 = db.get_net_list().emplace_back();
      n2.set_name("n_spi_sram_" + std::to_string(k));
      n2.get_net_pin_list().emplace_back().set_instance_name(bname);
      n2.get_net_pin_list().emplace_back().set_instance_name(sname);
      n2.get_net_pin_list().emplace_back().set_instance_name("u_left_sram");
      // Add 3 more dummy logic pins so seen_inst > 4 (preventing Stage-1 2-hop analog clustering).
      for (int d = 0; d < 3; ++d) {
        const std::string dname = "u_spi_logic_" + std::to_string(k) + "_" + std::to_string(d);
        db.get_instance_name_to_idx_map()[dname] = static_cast<int32_t>(db.get_instance_list().size());
        auto& lg = db.get_instance_list().emplace_back();
        lg.set_name(dname);
        lg.set_master_name("BUF_M");
        lg.set_from_netlist(true);
        n2.get_net_pin_list().emplace_back().set_instance_name(dname);
      }
    }

    IOCellPlacer placer(FPDM.getConfig());
    passed = check(placer.place() && checkClosedRing(), "Peripheral bus grouping ring must place and close cleanly") && passed;
    const auto& die = db.get_die();
    const auto& idx_map = db.get_instance_name_to_idx_map();
    auto side_of_name = [&](const std::string& nm) -> int32_t {
      const auto& r = db.get_instance_list().at(idx_map.at(nm)).get_bounding_rect();
      if (r.get_ll_y() == die.get_ll_y()) return 0;
      if (r.get_ur_x() == die.get_ur_x()) return 1;
      if (r.get_ur_y() == die.get_ur_y()) return 2;
      if (r.get_ll_x() == die.get_ll_x()) return 3;
      return -1;
    };
    const int32_t spi_s = side_of_name("u_spi_cs_pad.u_cell");
    passed = check(spi_s == 3 && side_of_name("u_spi_miso_pad.u_cell") == spi_s && side_of_name("u_spi_mosi_pad.u_cell") == spi_s
                       && side_of_name("u_spi_sck_pad.u_cell") == spi_s,
                   "All 4 SPI pads must stay intact on the Left edge facing u_left_sram")
             && passed;
    const int32_t i2c_s = side_of_name("u_i2c_scl_pad.u_pad");
    passed = check(i2c_s >= 0 && side_of_name("u_i2c_sda_pad.u_pad") == i2c_s, "Both I2C pads must stay intact on one edge") && passed;
    const int32_t uart_s = side_of_name("u_uart_rx_pad.u_cell");
    passed = check(uart_s >= 0 && side_of_name("u_uart_tx_pad.u_cell") == uart_s, "Both UART pads must stay intact on one edge") && passed;
  }

  // 8. Dual-Zone Analog/Macro Cluster Decoupling & Full-Edge Digital Supply Coverage:
  //    On a 2200x2200 um chip with a placed bottom-right PLL macro (x=1820..2020, y=180..360),
  //    the Bottom edge must decouple the right-aligned pure PLL cluster from the left-half digital pads
  //    and global digital power group (eliminating >1000 um unpowered Core edge spans and isolating analog/digital IOs).
  setup_4member_ring(2200000, 2200000, 150000, 0);
  {
    auto& db = FPDM.getDatabase();
    addMaster("PLL_M", 200000, 180000);
    db.get_instance_name_to_idx_map()["u_pll"] = static_cast<int32_t>(db.get_instance_list().size());
    auto& pll = db.get_instance_list().emplace_back();
    pll.set_name("u_pll");
    pll.set_master_name("PLL_M");
    pll.set_macro(true);
    pll.set_from_netlist(true);
    pll.set_placed(true);
    pll.set_fixed(true);
    pll.set_coord(1820000, 180000);
    pll.set_bounding_rect(1820000, 180000, 2020000, 360000);

    for (int32_t i = 0; i < 8; ++i) {
      const std::string p_name = "pad_pll_" + std::to_string(i);
      const std::string pin_n = "P" + std::to_string(i);
      db.get_instance_name_to_idx_map()[p_name] = static_cast<int32_t>(db.get_instance_list().size());
      auto& inst = db.get_instance_list().emplace_back();
      inst.set_name(p_name);
      inst.set_master_name("SIG_M");
      inst.set_from_netlist(true);

      InstancePinShape ps;
      ps.set_pin_name(pin_n);
      ps.set_layer_name("MET4");
      ps.set_rect(1830000 + i * 20000, 180000, 1840000 + i * 20000, 182000);
      pll.get_pin_shape_list().push_back(ps);

      auto& net = db.get_net_list().emplace_back();
      net.set_name("n_pll_" + std::to_string(i));
      net.get_net_pin_list().emplace_back().set_instance_name(p_name);
      auto& mp = net.get_net_pin_list().emplace_back();
      mp.set_instance_name("u_pll");
      mp.set_pin_name(pin_n);
    }
    for (int32_t i = 0; i < 36; ++i) {
      const std::string d_name = "pad_dig_" + std::to_string(i);
      db.get_instance_name_to_idx_map()[d_name] = static_cast<int32_t>(db.get_instance_list().size());
      auto& inst = db.get_instance_list().emplace_back();
      inst.set_name(d_name);
      inst.set_master_name("SIG_M");
      inst.set_from_netlist(true);
    }

    IOCellPlacer placer(FPDM.getConfig());
    passed = check(placer.place() && checkClosedRing(), "Dual-zone analog/digital 2200 um chip must place and close cleanly") && passed;
    const auto& idx_map = db.get_instance_name_to_idx_map();
    int32_t pll_min_x = INT32_MAX, pll_max_x = INT32_MIN;
    for (int32_t i = 0; i < 8; ++i) {
      const auto& r = db.get_instance_list().at(idx_map.at("pad_pll_" + std::to_string(i))).get_bounding_rect();
      passed = check(r.get_ll_y() == 0, "PLL pad must land on Bottom edge facing u_pll") && passed;
      pll_min_x = std::min(pll_min_x, r.get_ll_x());
      pll_max_x = std::max(pll_max_x, r.get_ur_x());
    }
    int32_t dig_bot_cnt = 0;
    int32_t dig_max_x = INT32_MIN;
    std::vector<int32_t> bot_vdd_x;
    for (const auto& inst : db.get_instance_list()) {
      if (inst.is_delete_instance() || !inst.get_placed() || inst.get_bounding_rect().get_ll_y() != 0) {
        continue;
      }
      if (inst.get_name().starts_with("pad_dig_")) {
        ++dig_bot_cnt;
        dig_max_x = std::max(dig_max_x, inst.get_bounding_rect().get_ur_x());
      } else if (inst.get_master_name() == "VDD_M") {
        bot_vdd_x.push_back(inst.get_bounding_rect().get_ll_x());
      }
    }
    std::ranges::sort(bot_vdd_x);
    passed = check(pll_max_x - pll_min_x == 8 * 30000 && (pll_min_x + pll_max_x) / 2 >= 1700000,
                   "PLL analog cluster must stay contiguous and aligned opposite bottom-right u_pll")
             && passed;
    passed = check(dig_bot_cnt > 0 && pll_min_x - dig_max_x >= 120000,
                   "Bottom digital pads must be physically decoupled from the PLL analog cluster (separated by filler + PWR_near)")
             && passed;
    passed = check(bot_vdd_x.size() == 2 && bot_vdd_x[0] < 1050000 && bot_vdd_x[1] > 1450000
                       && (bot_vdd_x[1] - (bot_vdd_x[0] + 120000) <= 1000000),
                   "Decoupled public power groups must cover both left and right halves of the 2200 um Bottom edge within 1000 um spacing")
             && passed;
  }

  // 9. VSS filler replacement (`io_cell.vss_filler`):
  //    - Automatically infers VSS_M (30 um) from core_ground_net = "VSS" when master == "".
  //    - Replaces wide filler stretches with unbonded IO_FILL_VSS_* instances while preserving a
  //      1-cell-width (30 um = 3 x FILL_10) physical buffer next to forbidden neighbors (VDDIO_M <-> VSS_M)
  //      and flushing IO_FILL_VSS_* cleanly against PCORNER / POC_M / VDD_M boundaries.
  //    - Keeps IO_POWER_* group counts balanced, emits 0 bondpads on IO_FILL_VSS_*, binds core ground
  //      only when connect_to_core = true, and stays idempotent across repeated place() calls.
  setup_4member_ring(2100000, 2100000, 150000, 16);
  {
    auto& db = FPDM.getDatabase();
    addMaster("POC_M", 30000, 119500);
    db.get_net_list().emplace_back().set_name("POC");
    {
      std::ifstream in(FPDM.getConfig().io_cell_definition_file);
      nlohmann::json def_j = nlohmann::json::parse(in);
      def_j["ring_cells"] = nlohmann::json::array({{{"master", "POC_M"}, {"count", 1}}});
      def_j["forbidden_adjacencies"] = nlohmann::json::array({
          {{"left", "VSS_M"}, {"right", "VDDIO_M"}},
          {{"left", "VDDIO_M"}, {"right", "VSS_M"}},
      });
      def_j["bond_pads"]["hosts"]["POC_M"] = "standard";
      std::ofstream(FPDM.getConfig().io_cell_definition_file) << def_j.dump();
    }
    auto& cfg = FPDM.getConfig();
    cfg.io_cell_vss_filler.enable = true;
    cfg.io_cell_vss_filler.master = "";  // Auto-resolve to VSS_M
    cfg.io_cell_vss_filler.connect_to_core = true;
    cfg.io_cell_bond_pad.enable = true;
    passed = check(!cfg.io_cell_bond_pad.spread_for_single_row,
                   "Default bond_pad.spread_for_single_row must be false to keep signal IOs abutted")
             && passed;

    // Add a staggered bondpad variant so dense active blocks bond cleanly while IO_FILL_VSS_* stay unbonded.
    addMaster("BP_STAG_B", 30000, 119500);
    addMaster("BP_STAG_T", 30000, 119500);
    db.get_cell_master_map().at("BP_STAG_B").set_pad(true);
    db.get_cell_master_map().at("BP_STAG_T").set_pad(true);
    {
      std::ifstream in(cfg.io_cell_definition_file);
      nlohmann::json def_j = nlohmann::json::parse(in);
      def_j["bond_pads"]["masters"]["BP_STAG_B"] = {{"footprints_um", {{-10.0, -0.4, 40.0, 67.6}}}};
      def_j["bond_pads"]["masters"]["BP_STAG_T"] = {{"footprints_um", {{-10.0, 73.415, 40.0, 141.415}}}};
      def_j["bond_pads"]["schemes"]["staggered"] = {{"standard", {"BP_STAG_B", "BP_STAG_T"}}};
      std::ofstream(cfg.io_cell_definition_file) << def_j.dump();
    }

    IOCellPlacer placer(cfg);
    passed = check(placer.place() && placer.place() && checkClosedRing(),
                   "Idempotent VSS filler + bondpad + forbidden_adjacencies placement must close ring cleanly")
             && passed;

    int32_t vss_fill_cnt = 0;
    int32_t std_fill_cnt = 0;
    int32_t active_vss_cnt = 0;
    int32_t bond_on_vss_fill = 0;
    int32_t bond_total = 0;
    for (const auto& inst : db.get_instance_list()) {
      if (inst.is_delete_instance() || !inst.get_placed()) {
        continue;
      }
      if (inst.get_name().starts_with("IO_BOND_")) {
        ++bond_total;
        if (inst.get_name().find("IO_FILL_") != std::string::npos) {
          ++bond_on_vss_fill;
        }
        continue;
      }
      if (inst.get_name().starts_with("IO_FILL_VSS_")) {
        ++vss_fill_cnt;
        passed = check(inst.get_master_name() == "VSS_M" && inst.get_io_cell_net_name() == "VSS" && inst.get_io_cell_pin_name() == "VSS",
                       "IO_FILL_VSS_* must use inferred VSS_M and bind core VSS pin when connect_to_core=true")
                 && passed;
      } else if (inst.get_name().starts_with("IO_FILL_")) {
        ++std_fill_cnt;
      } else if (inst.get_master_name() == "VSS_M") {
        ++active_vss_cnt;
        passed = check(inst.get_name().starts_with("IO_POWER_vss_"), "Active power VSS_M must retain IO_POWER_vss_* naming") && passed;
      }
    }
    passed = check(vss_fill_cnt >= 60 && active_vss_cnt == 8 && bond_on_vss_fill == 0 && bond_total == 16 + 8 * 4 + 1,
                   "VSS filler must pack wide gaps without bonding IO_FILL_VSS_* or perturbing 8 active power groups")
             && passed;

    // Verify every VDDIO_M boundary facing a filler zone has >= 30 um (1 IO cell pitch) of standard filler separation from VSS_M.
    for (int32_t edge_y : {0, 2100000 - 119500}) {
      std::vector<const Instance*> row;
      for (const auto& inst : db.get_instance_list()) {
        if (!inst.is_delete_instance() && inst.get_placed() && !inst.get_name().starts_with("IO_BOND_")
            && inst.get_bounding_rect().get_ll_y() == edge_y && inst.get_master_name() != "CORNER") {
          row.push_back(&inst);
        }
      }
      std::ranges::sort(row, {}, [](const Instance* a) { return a->get_bounding_rect().get_ll_x(); });
      for (size_t i = 0; i < row.size(); ++i) {
        if (row[i]->get_master_name() != "VDDIO_M") {
          continue;
        }
        const int32_t vddio_lx = row[i]->get_bounding_rect().get_ll_x();
        const int32_t vddio_ux = row[i]->get_bounding_rect().get_ur_x();
        for (const Instance* other : row) {
          if (other->get_name().starts_with("IO_FILL_VSS_")) {
            const int32_t dist = std::max(vddio_lx - other->get_bounding_rect().get_ur_x(), other->get_bounding_rect().get_ll_x() - vddio_ux);
            passed = check(dist >= 30000, "IO_FILL_VSS_* must keep >= 30 um (1 IO cell width) separation from VDDIO_M, got " + std::to_string(dist))
                     && passed;
          }
        }
      }
    }

    // Also verify connect_to_core = false leaves io_cell_net_name empty on IO_FILL_VSS_* while preserving IO_POWER_vss_*.
    cfg.io_cell_vss_filler.connect_to_core = false;
    IOCellPlacer placer_no_core(cfg);
    passed = check(placer_no_core.place() && checkClosedRing(), "vss_filler with connect_to_core=false must place cleanly") && passed;
    for (const auto& inst : db.get_instance_list()) {
      if (!inst.is_delete_instance() && inst.get_placed() && inst.get_name().starts_with("IO_FILL_VSS_")) {
        passed = check(inst.get_io_cell_net_name().empty(), "connect_to_core=false must not bind core IO routing task on IO_FILL_VSS_*") && passed;
      }
    }
  }

  // 10. Adaptive ring_cells: unmapped auxiliary PG pin skips auto-insertion when uninstantiated,
  //     and netlist count > configured count scales ring placement to cover all netlist instances.
  setup_4member_ring(1200000, 1200000, 150000, 0);
  {
    auto& db = FPDM.getDatabase();
    addMaster("SYN_RING_CTRL", 30000, 119500);
    db.get_cell_master_map().at("SYN_RING_CTRL").get_pg_pin_types()["AUX_CTRL"] = PGNetType::kGround;
    {
      std::ifstream in(FPDM.getConfig().io_cell_definition_file);
      nlohmann::json def_j = nlohmann::json::parse(in);
      def_j["ring_cells"] = nlohmann::json::array({{{"master", "SYN_RING_CTRL"}, {"count", 1}}});
      std::ofstream(FPDM.getConfig().io_cell_definition_file) << def_j.dump();
    }
    {
      IOCellPlacer placer_skip(FPDM.getConfig());
      passed = check(placer_skip.place() && checkClosedRing(), "Unmapped auxiliary ring_cells must skip auto-insertion cleanly") && passed;
      bool has_ctrl = false;
      for (const auto& inst : db.get_instance_list()) {
        if (!inst.is_delete_instance() && inst.get_placed() && inst.get_master_name() == "SYN_RING_CTRL") {
          has_ctrl = true;
        }
      }
      passed = check(!has_ctrl, "Unmapped ring_cells master must not be auto-inserted when absent from netlist") && passed;
    }
    for (int i = 0; i < 3; ++i) {
      const std::string cname = "u_ring_ctrl_" + std::to_string(i);
      db.get_instance_name_to_idx_map()[cname] = static_cast<int32_t>(db.get_instance_list().size());
      auto& inst = db.get_instance_list().emplace_back();
      inst.set_name(cname);
      inst.set_master_name("SYN_RING_CTRL");
      inst.set_from_netlist(true);
    }
    {
      IOCellPlacer placer_scale(FPDM.getConfig());
      passed = check(placer_scale.place() && checkClosedRing(), "Netlist ring_cells exceeding configured count must scale cleanly") && passed;
      int placed_ctrl = 0;
      for (const auto& inst : db.get_instance_list()) {
        if (!inst.is_delete_instance() && inst.get_placed() && inst.get_master_name() == "SYN_RING_CTRL") {
          ++placed_ctrl;
        }
      }
      passed = check(placed_ctrl == 3, "All 3 netlist ring_cells instances must be placed, got " + std::to_string(placed_ctrl)) && passed;
    }
  }

  return passed;
}

bool testDieUtilIOPinPerimeterBound(const std::string& directory)
{
  bool passed = true;
  (void) directory;
  idb::IdbLefService lef;
  auto* previous_lef = dmInst->get_idb_lef_service();
  dmInst->set_idb_lef_service(&lef);
  auto& layout = *lef.get_layout();

  auto run_case = [&](double cell_area_um2, double util, double aspect, int32_t signal_pins, int32_t special_pins, int32_t h_pitch,
                      int32_t v_pitch, IOPlacerMode io_mode, PlacementMode pin_mode, bool run_place_and_rebuild) {
    auto& db = FPDM.getDatabase();
    db = Database();
    db.set_micron_dbu(1000);
    db.set_manufacture_grid(5);
    db.set_cell_area(cell_area_um2);
    auto& site = db.get_site_map()["SITE"];
    site.set_width(200);
    site.set_height(1800);

    auto& config = FPDM.getConfig();
    config = Config();
    config.die_mode = DieMode::kDieUtil;
    config.die_site_name = "SITE";
    config.die_aspect_ratio = aspect;
    config.die_utilization = util;
    config.die_margin_left_micron = 2.0;
    config.die_margin_right_micron = 2.0;
    config.die_margin_top_micron = 2.0;
    config.die_margin_bottom_micron = 2.0;
    config.io_placer_mode = io_mode;
    config.io_pin_placement_mode = pin_mode;
    config.io_pin_layer_name_list = {"H", "V"};

    for (const auto& [name, dir, pitch] :
         std::array<std::tuple<const char*, Direction, int32_t>, 2>{{{"H", Direction::kHorizontal, h_pitch}, {"V", Direction::kVertical, v_pitch}}}) {
      auto* idb_layer = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer(name, "ROUTING"));
      auto table = std::make_shared<idb::IdbLayerSpacingTable>();
      auto parallel = std::make_shared<idb::IdbParallelSpacingTable>(1, 1);
      parallel->set_width(0, 0);
      parallel->set_parallel_length(0, 0);
      parallel->set_spacing(0, 0, pitch / 2);
      table->set_parallel(parallel);
      idb_layer->set_spacing_table(table);

      db.get_routing_layer_name_to_idx_map()[name] = static_cast<int32_t>(db.get_routing_layer_list().size());
      auto& layer = db.get_routing_layer_list().emplace_back();
      layer.set_name(name);
      layer.set_prefer_direction(dir);
      layer.set_prefer_track_pitch(pitch);
      layer.set_min_width(pitch / 2);
      layer.set_min_area(static_cast<int32_t>(pitch) * pitch);
      layer.set_spacing(pitch / 2);
    }

    for (int32_t i = 0; i < signal_pins; ++i) {
      const std::string name = "sig_" + std::to_string(i);
      db.get_io_pin_name_to_idx_map()[name] = static_cast<int32_t>(db.get_io_pin_list().size());
      auto& pin = db.get_io_pin_list().emplace_back();
      pin.set_name(name);
    }
    for (int32_t i = 0; i < special_pins; ++i) {
      const std::string name = "pg_" + std::to_string(i);
      db.get_io_pin_name_to_idx_map()[name] = static_cast<int32_t>(db.get_io_pin_list().size());
      auto& pin = db.get_io_pin_list().emplace_back();
      pin.set_name(name);
      pin.set_special_net(true);
    }

    DieBuilder::initInst();
    FPDB.build();
    const auto pre_core = db.get_core();
    const auto pre_die = db.get_die();
    if (run_place_and_rebuild) {
      IOPlacer::initInst();
      FPIP.placeAuto();
      // Simulate post_floorplan rebuild: DieBuilder::build() + IOPlacer::place() must keep identical dimensions.
      FPDB.build();
      passed = check(db.get_core().get_width() == pre_core.get_width() && db.get_core().get_height() == pre_core.get_height()
                         && db.get_die().get_width() == pre_die.get_width() && db.get_die().get_height() == pre_die.get_height(),
                     "post_floorplan die_util rebuild must keep identical core/die dimensions for pin-bound designs")
               && passed;
      FPIP.place();
      int32_t placed_signals = 0;
      for (const auto& pin : db.get_io_pin_list()) {
        if (!pin.get_special_net() && pin.get_placed()) {
          ++placed_signals;
        }
      }
      passed = check(placed_signals == signal_pins, "All signal IO pins must be legally placed after perimeter expansion") && passed;
      IOPlacer::destroyInst();
    }
    DieBuilder::destroyInst();
    return std::pair{pre_core.get_width(), pre_core.get_height()};
  };

  // 1. Pin-perimeter-bound square design: naive core is 40x41.4 um (~814 slots @ 0.2 um pitch),
  //    demand is 1200 signal pins -> must expand cleanly, pass autoPlacePins, and match on post_floorplan rebuild.
  {
    const auto [base_w, base_h] = run_case(640.0, 0.4, 1.0, 0, 0, 200, 200, IOPlacerMode::kIOPin, PlacementMode::kAuto, false);
    const auto [exp_w, exp_h] = run_case(640.0, 0.4, 1.0, 1200, 0, 200, 200, IOPlacerMode::kIOPin, PlacementMode::kAuto, true);
    passed = check(exp_w > base_w && exp_h > base_h, "Pin-bound die_util core must expand to fit all signal IO pins") && passed;
    // Overshoot must stay tight (< 5% linear above ideal perimeter).
    passed = check(exp_w <= 65000 && exp_h <= 66000, "Pin-bound expansion must stay tight without excessive area bloat") && passed;
  }

  // 2. Rectangular aspect ratio (2:1) with asymmetric H/V pitches (200 vs 400 DBU).
  {
    const auto [base_w, base_h] = run_case(1000.0, 0.5, 2.0, 0, 0, 200, 400, IOPlacerMode::kIOPin, PlacementMode::kAuto, false);
    const auto [exp_w, exp_h] = run_case(1000.0, 0.5, 2.0, 1000, 0, 200, 400, IOPlacerMode::kIOPin, PlacementMode::kAuto, true);
    passed = check(exp_w > base_w && exp_h > base_h, "Asymmetric-pitch rectangular pin-bound design must expand and place cleanly") && passed;
    const double base_ar = static_cast<double>(base_w) / static_cast<double>(base_h);
    const double exp_ar = static_cast<double>(exp_w) / static_cast<double>(exp_h);
    passed = check(std::abs(exp_ar - base_ar) / base_ar < 0.05, "Pin-bound expansion must preserve aspect ratio") && passed;
  }

  // 3. Zero-change fast path: fitting signal pins, special-net PG pins, kFile mode, and kIOCell mode
  //    must leave naive die_util core dimensions 100% bit-identical.
  {
    const auto [base_w, base_h] = run_case(640.0, 0.4, 1.0, 0, 0, 200, 200, IOPlacerMode::kIOPin, PlacementMode::kAuto, false);
    const auto [fit_w, fit_h] = run_case(640.0, 0.4, 1.0, 400, 2000, 200, 200, IOPlacerMode::kIOPin, PlacementMode::kAuto, true);
    const auto [file_w, file_h] = run_case(640.0, 0.4, 1.0, 1200, 0, 200, 200, IOPlacerMode::kIOPin, PlacementMode::kFile, false);
    const auto [cell_w, cell_h] = run_case(640.0, 0.4, 1.0, 1200, 0, 200, 200, IOPlacerMode::kIOCell, PlacementMode::kAuto, false);
    passed = check(fit_w == base_w && fit_h == base_h,
                   "Core that already fits all signal IO pins (ignoring special-net pins) must remain bit-identical")
             && passed;
    passed = check(file_w == base_w && file_h == base_h, "File-mode IO pins must not trigger auto die_util expansion") && passed;
    passed = check(cell_w == base_w && cell_h == base_h, "IOCell mode must not trigger signal IO pin die_util expansion") && passed;
  }

  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

}  // namespace
}  // namespace ifp

int main(int argc, char* argv[])
{
  if (argc > 2) {
    return EXIT_FAILURE;
  }
  setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);
  std::string directory;
  if (argc == 2) {
    directory = std::filesystem::absolute(argv[1]).string();
    std::filesystem::create_directories(directory);
  } else {
    directory = (std::filesystem::temp_directory_path() / "ifp-io-placer-XXXXXX").string();
    if (!mkdtemp(directory.data())) {
      return EXIT_FAILURE;
    }
  }
  ifp::DataManager::initInst();
  bool passed = ifp::testDeepPadCorners(directory);
  passed = ifp::testLargeFillerClosure(directory) && passed;
  passed = ifp::testNetlistInstanceNames(directory) && passed;
  passed = ifp::testPowerOrderAndForbiddenAdjacencies(directory) && passed;
  passed = ifp::testSignalPins(directory) && passed;
  passed = ifp::testMacroAffiliatedPadClustering(directory) && passed;
  passed = ifp::testIOPadSourceValidation(directory) && passed;
  passed = ifp::testBondPadPlacement(directory) && passed;
  passed = ifp::testUnevenNetlistPowerPads(directory) && passed;
  passed = ifp::testPowerGroupSizingAndDistribution(directory) && passed;
  passed = ifp::testDieUtilIOPinPerimeterBound(directory) && passed;
  ifp::FPInterface::destroyInst();
  ifp::DataManager::destroyInst();
  ifp::Utility::destroyInst();
  ifp::Logger::destroyInst();
  if (argc == 1) {
    std::filesystem::remove_all(directory);
  }
  return passed ? EXIT_SUCCESS : EXIT_FAILURE;
}
