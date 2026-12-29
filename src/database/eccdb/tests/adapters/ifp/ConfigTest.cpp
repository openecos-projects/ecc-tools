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
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "IOPadSource.hpp"
#include "Logger.hpp"
#include "Utility.hpp"
#include "json.hpp"
#include "adapters/ifp/FPInterfaceEccdb.h"
#include "context/DatabaseContext.h"
#include "def/DefDesignExporter.h"
#include "def/DefDesignImporter.h"
#include "design/DesignStore.h"
#include "lef/LefCombinedImporter.h"
#include "library/LibraryStore.h"
#include "tech/TechStore.h"

namespace ifp {

bool check(bool condition, const std::string& message)
{
  if (!condition) {
    FPLOG.warn(Loc::current(), message);
  }
  return condition;
}

nlohmann::json makeTestConfig()
{
  return nlohmann::json::parse(R"({
    "ifp": {"temp_directory_path": "output", "thread_number": 1},
    "macro_placer": {"file_path": "macro.tcl", "macro_placement_halo": 3.0, "macro_routing_halo": 3.0},
    "die_builder": {"mode": "die_size", "site_name": "SITE",
      "die_size": {"width_micron": 20.0, "height_micron": 20.0},
      "margin": {"left_micron": 2.0, "right_micron": 2.0, "top_micron": 2.0, "bottom_micron": 2.0}},
    "io_placer": {},
    "phy_placer": {
      "well_tap": {"cell_name": "TAP", "distance_micron": 10.0},
      "side_endcap": {"left_cell_name": "SIDE", "right_cell_name": "SIDE"},
      "edge_endcap": {"top_cell_name_list": ["EDGE"], "bottom_cell_name_list": ["EDGE"]},
      "boundary_tap": {"top_cell_name_list": ["EDGE"], "bottom_cell_name_list": ["EDGE"], "rule_micron": 5.0}},
    "pdn_generator": {}
  })");
}

namespace {

bool testLegacyMacroConfig(const std::string& directory)
{
  auto config = makeTestConfig();
  std::string path = directory + "/config.json";
  std::map<std::string, std::any> config_map{{"-config", path}};
  bool passed = true;
  for (std::string mode : {"", "auto", "file", "invalid", "unknown_key"}) {
    config["macro_placer"].erase("mode");
    config["macro_placer"].erase("unexpected");
    if (mode == "unknown_key") {
      config["macro_placer"]["unexpected"] = true;
    } else if (!mode.empty()) {
      config["macro_placer"]["mode"] = mode;
    }
    std::ofstream* file = FPUTIL.getOutputFileStream(path);
    FPUTIL.pushStream(file, config.dump(2));
    FPUTIL.closeFileStream(file);
    bool rejected = false;
    try {
      FPI.wrapConfig(config_map);
    } catch (const std::runtime_error&) {
      rejected = true;
    }
    bool expected_rejection = mode == "invalid" || mode == "unknown_key";
    passed = check(rejected == expected_rejection, "Macro config compatibility/validation failed for mode: " + mode) && passed;
    if (!expected_rejection) {
      passed = check(FPDM.getConfig().input_macro_path == directory + "/macro.tcl", "file_path must remain the macro placement source") && passed;
      const auto& settings = FPDM.getConfig();
      passed = check(!settings.macro_adaptive_halo_spacing && !settings.macro_dynamic_halo && !settings.macro_sole_layer_blockage
                         && !settings.macro_placement_halo_explicit && settings.macro_spacing_micron == -1 && settings.macro_route_bottom_layer.empty()
                         && settings.macro_route_top_layer.empty(),
                     "Legacy macro config must leave automatic halo and routing settings disabled")
               && passed;
    }
  }
  config = makeTestConfig();
  config["macro_placer"].update({{"adaptive_halo_spacing", true},
                                 {"dynamic_halo", true},
                                 {"sole_layer_blockage", true},
                                 {"macro_placement_halo_explicit", true},
                                 {"spacing_micron", 19.6},
                                 {"route_bottom_layer", "MET2"},
                                 {"route_top_layer", "MET5"}});
  std::ofstream(path) << config.dump();
  FPI.wrapConfig(config_map);
  const auto& settings = FPDM.getConfig();
  return check(settings.macro_adaptive_halo_spacing && settings.macro_dynamic_halo && settings.macro_sole_layer_blockage
                   && settings.macro_placement_halo_explicit && settings.macro_spacing_micron == 19.6 && settings.macro_route_bottom_layer == "MET2"
                   && settings.macro_route_top_layer == "MET5",
               "Optional macro config fields did not load")
         && passed;
}

bool testRingConfigValidation(const std::string& directory)
{
  const std::string path = directory + "/ring.json";
  std::map<std::string, std::any> config_map{{"-config", path}};
  bool passed = true;

  auto expect_rejected = [&](const nlohmann::json& pdn_patch, const std::string& label) {
    auto config = makeTestConfig();
    config["pdn_generator"] = pdn_patch;
    std::ofstream(path) << config.dump();
    bool rejected = false;
    try {
      FPI.wrapConfig(config_map);
    } catch (const std::runtime_error&) {
      rejected = true;
    }
    passed = check(rejected, "Expected pdn_generator.ring config to be rejected: " + label) && passed;
  };

  // Valid single unnamed ring + extend_to_ring: true on stripe and rail.
  {
    auto config = makeTestConfig();
    config["pdn_generator"] = nlohmann::json::parse(R"({
      "ring": [{
        "layers": [
          {"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0},
          {"routing_layer_name": "M5", "width_micron": 2.5, "spacing_micron": 1.5}
        ],
        "core_offset_micron": 3.0
      }],
      "rail": [{"routing_layer_name": "M1", "width_micron": 0.3, "extend_to_ring": true}],
      "stripe": [{"routing_layer_name": "M4", "width_micron": 1.0, "pitch_micron": 16.0, "offset_micron": 1.0, "extend_to_ring": true}],
      "connect_layers": [{"bottom_routing_layer_name": "M4", "top_routing_layer_name": "M5"}]
    })");
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    const auto& cfg = FPDM.getConfig();
    passed = check(cfg.pg_ring_list.size() == 1 && !cfg.pg_ring_list[0].has_explicit_name()
                       && cfg.pg_ring_list[0].get_offset_mode() == PGRingOffsetMode::kCore
                       && cfg.pg_ring_list[0].get_offsets_micron() == std::array<double, 4>{3.0, 3.0, 3.0, 3.0}
                       && cfg.pg_ring_list[0].get_layers().size() == 2 && cfg.pg_rail_list[0].has_extend_to_ring()
                       && cfg.pg_rail_list[0].get_extend_to_ring_name().empty() && cfg.pg_stripe_list[0].has_extend_to_ring()
                       && cfg.pg_stripe_list[0].get_extend_to_ring_name().empty(),
                   "Single unnamed ring + extend_to_ring=true did not parse cleanly")
             && passed;
  }

  // Valid multi-ring with explicit names, asymmetric pad_offset, single-net single-layer ring without spacing.
  {
    auto config = makeTestConfig();
    config["pdn_generator"] = nlohmann::json::parse(R"({
      "ring": [
        {
          "name": "inner",
          "layers": [{"routing_layer_name": "M4", "width_micron": 2.0}],
          "core_offset_micron": [1.0, 2.0, 3.0, 4.0],
          "nets": ["VDD"]
        },
        {
          "name": "outer",
          "layers": [
            {"routing_layer_name": "M5", "width_micron": 3.0, "spacing_micron": 2.0},
            {"routing_layer_name": "M6", "width_micron": 3.0, "spacing_micron": 2.0}
          ],
          "pad_offset_micron": [5.0, 6.0, 7.0, 8.0],
          "nets": ["VSS", "VDD"]
        }
      ],
      "stripe": [{"routing_layer_name": "M5", "width_micron": 1.0, "pitch_micron": 16.0, "offset_micron": 1.0, "extend_to_ring": "outer"}]
    })");
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    const auto& cfg = FPDM.getConfig();
    passed = check(cfg.pg_ring_list.size() == 2 && cfg.pg_ring_list[0].get_name() == "inner" && cfg.pg_ring_list[1].get_name() == "outer"
                       && cfg.pg_ring_list[0].get_offsets_micron() == std::array<double, 4>{1.0, 2.0, 3.0, 4.0}
                       && cfg.pg_ring_list[1].get_offset_mode() == PGRingOffsetMode::kPad
                       && cfg.pg_ring_list[1].get_offsets_micron() == std::array<double, 4>{5.0, 6.0, 7.0, 8.0}
                       && cfg.pg_stripe_list[0].get_extend_to_ring_name() == "outer",
                   "Multi-ring config did not parse cleanly")
             && passed;
  }

  // Legacy object-shaped ring must be rejected.
  expect_rejected(nlohmann::json::parse(R"({"ring": {"horizontal_layer": "M5", "vertical_layer": "M4", "width_micron": 2.0}})"),
                  "legacy object-shaped ring");
  // Missing offset or specifying both offsets.
  expect_rejected(nlohmann::json::parse(R"({"ring": [{"layers": [{"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0}]}]})"),
                  "missing offset");
  expect_rejected(nlohmann::json::parse(R"({"ring": [{"layers": [{"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0}], "core_offset_micron": 1.0, "pad_offset_micron": 1.0}]})"),
                  "both core and pad offset");
  // Negative offset or wrong array length.
  expect_rejected(nlohmann::json::parse(R"({"ring": [{"layers": [{"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0}], "core_offset_micron": -1.0}]})"),
                  "negative offset");
  expect_rejected(nlohmann::json::parse(R"({"ring": [{"layers": [{"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0}], "core_offset_micron": [1.0, 2.0]}]})"),
                  "2-element offset array");
  // Multi-ring missing explicit name or duplicate names.
  expect_rejected(nlohmann::json::parse(R"({"ring": [
    {"layers": [{"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0}], "core_offset_micron": 1.0},
    {"layers": [{"routing_layer_name": "M5", "width_micron": 2.0, "spacing_micron": 1.0}], "core_offset_micron": 2.0}
  ]})"),
                  "multi-ring without explicit names");
  expect_rejected(nlohmann::json::parse(R"({"ring": [
    {"name": "dup", "layers": [{"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0}], "core_offset_micron": 1.0},
    {"name": "dup", "layers": [{"routing_layer_name": "M5", "width_micron": 2.0, "spacing_micron": 1.0}], "core_offset_micron": 2.0}
  ]})"),
                  "duplicate ring names");
  // Ambiguous extend_to_ring=true with multiple rings, unknown target, or no rings.
  expect_rejected(nlohmann::json::parse(R"({
    "ring": [
      {"name": "a", "layers": [{"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0}], "core_offset_micron": 1.0},
      {"name": "b", "layers": [{"routing_layer_name": "M5", "width_micron": 2.0, "spacing_micron": 1.0}], "core_offset_micron": 2.0}
    ],
    "stripe": [{"routing_layer_name": "M4", "width_micron": 1.0, "pitch_micron": 10.0, "offset_micron": 1.0, "extend_to_ring": true}]
  })"),
                  "extend_to_ring=true with multiple rings");
  expect_rejected(nlohmann::json::parse(R"({
    "ring": [{"name": "a", "layers": [{"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0}], "core_offset_micron": 1.0}],
    "stripe": [{"routing_layer_name": "M4", "width_micron": 1.0, "pitch_micron": 10.0, "offset_micron": 1.0, "extend_to_ring": "missing"}]
  })"),
                  "unknown extend_to_ring name");
  expect_rejected(nlohmann::json::parse(R"({
    "stripe": [{"routing_layer_name": "M4", "width_micron": 1.0, "pitch_micron": 10.0, "offset_micron": 1.0, "extend_to_ring": true}]
  })"),
                  "extend_to_ring with no ring");
  // Missing spacing on multi-net ring, duplicate layer, single-layer extend_to_boundary, unknown key.
  expect_rejected(nlohmann::json::parse(R"({"ring": [{"layers": [{"routing_layer_name": "M4", "width_micron": 2.0}], "core_offset_micron": 1.0}]})"),
                  "missing spacing_micron on multi-net ring");
  expect_rejected(nlohmann::json::parse(R"({"ring": [{"layers": [
    {"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0},
    {"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0}
  ], "core_offset_micron": 1.0}]})"),
                  "duplicate layer inside ring");
  expect_rejected(nlohmann::json::parse(R"({"ring": [{"layers": [{"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0}], "core_offset_micron": 1.0, "extend_to_boundary": true}]})"),
                  "single-layer extend_to_boundary");
  expect_rejected(nlohmann::json::parse(R"({"ring": [{"layers": [{"routing_layer_name": "M4", "width_micron": 2.0, "spacing_micron": 1.0}], "core_offset_micron": 1.0, "bogus": 1}]})"),
                  "unknown key inside ring");

  return passed;
}

bool testPDNSourceModeConfig(const std::string& directory)
{
  const std::string path = directory + "/source_mode_config.json";
  std::map<std::string, std::any> config_map{{"-config", path}};
  bool passed = true;

  // Default omits source_mode -> kMesh.
  {
    auto config = makeTestConfig();
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    passed = check(FPDM.getConfig().pg_source_mode == PGSourceMode::kMesh, "Default pdn_generator.source_mode must be kMesh") && passed;
  }

  for (const auto& [name, expected] :
       std::vector<std::pair<std::string, PGSourceMode>>{{"mesh", PGSourceMode::kMesh}, {"io_pads", PGSourceMode::kIOPads}, {"external", PGSourceMode::kExternal}}) {
    auto config = makeTestConfig();
    config["pdn_generator"]["source_mode"] = name;
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    passed = check(FPDM.getConfig().pg_source_mode == expected, "pdn_generator.source_mode failed to parse: " + name) && passed;
  }

  for (const nlohmann::json& bad : {nlohmann::json("bogus"), nlohmann::json(123), nlohmann::json(true)}) {
    auto config = makeTestConfig();
    config["pdn_generator"]["source_mode"] = bad;
    std::ofstream(path) << config.dump();
    bool threw = false;
    try {
      FPI.wrapConfig(config_map);
    } catch (const std::runtime_error&) {
      threw = true;
    }
    passed = check(threw, "Invalid pdn_generator.source_mode must be rejected") && passed;
  }
  return passed;
}

bool testBondPadConfig(const std::string& directory)
{
  const std::string path = directory + "/bond_pad_config.json";
  std::map<std::string, std::any> config_map{{"-config", path}};
  bool passed = true;

  // Defaults when io_cell.bond_pad is omitted.
  {
    auto config = makeTestConfig();
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    const auto& bp = FPDM.getConfig().io_cell_bond_pad;
    passed = check(!bp.enable && !bp.spread_for_single_row && bp.exclude_instances.empty(), "Default io_cell.bond_pad config mismatch") && passed;
  }

  // Explicit values, including DEF-escaped bus-bit exclusion names.
  {
    auto config = makeTestConfig();
    config["io_placer"]["io_cell"]["bond_pad"]
        = {{"enable", true}, {"spread_for_single_row", true}, {"exclude_instances", {"u_vss_dummy_0", "u_pad\\[0\\]"}}};
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    const auto& bp = FPDM.getConfig().io_cell_bond_pad;
    passed = check(bp.enable && bp.spread_for_single_row && bp.exclude_instances.contains("u_vss_dummy_0")
                       && bp.exclude_instances.contains("u_pad[0]") && bp.exclude_instances.contains("u_pad\\[0\\]"),
                   "Explicit io_cell.bond_pad config failed to parse/unescape")
             && passed;
  }

  // Unknown key and invalid types must fail.
  for (const nlohmann::json& bad_bp : std::vector<nlohmann::json>{
           nlohmann::json({{"enable", true}, {"bogus", 1}}),
           nlohmann::json({{"enable", "yes"}}),
           nlohmann::json({{"spread_for_single_row", 1}}),
           nlohmann::json({{"exclude_instances", {""}}}),
           nlohmann::json({{"exclude_instances", "u_pad"}}),
       }) {
    auto config = makeTestConfig();
    config["io_placer"]["io_cell"]["bond_pad"] = bad_bp;
    std::ofstream(path) << config.dump();
    bool threw = false;
    try {
      FPI.wrapConfig(config_map);
    } catch (const std::runtime_error&) {
      threw = true;
    }
    passed = check(threw, "Invalid io_cell.bond_pad config must be rejected") && passed;
  }
  return passed;
}

bool testIOCellPowerConfig(const std::string& directory)
{
  const std::string path = directory + "/io_cell_power_config.json";
  std::map<std::string, std::any> config_map{{"-config", path}};
  bool passed = true;

  // Defaults when io_cell.power is omitted.
  {
    auto config = makeTestConfig();
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    const auto& cfg = FPDM.getConfig();
    passed = check(cfg.io_cell_power_spacing_micron == 1000.0 && !cfg.io_cell_power_spacing_explicit && cfg.io_cell_power_max_signals_per_group == 16
                       && cfg.io_cell_power_min_groups_per_side == 1 && !cfg.io_cell_power_min_groups_explicit
                       && std::ranges::none_of(cfg.io_cell_power_groups_per_side, [](const auto& v) { return v.has_value(); }),
                   "Default io_cell.power config mismatch")
             && passed;
  }

  // Explicit scalar groups_per_side and bounds.
  {
    auto config = makeTestConfig();
    config["io_placer"]["io_cell"]["power"]
        = {{"target_group_spacing", 800.0}, {"max_signals_per_group", 12}, {"min_groups_per_side", 2}, {"groups_per_side", 3}};
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    const auto& cfg = FPDM.getConfig();
    passed = check(cfg.io_cell_power_spacing_micron == 800.0 && cfg.io_cell_power_spacing_explicit && cfg.io_cell_power_max_signals_per_group == 12
                       && cfg.io_cell_power_min_groups_per_side == 2 && cfg.io_cell_power_min_groups_explicit
                       && cfg.io_cell_power_groups_per_side == std::array<std::optional<int32_t>, 4>{3, 3, 3, 3},
                   "Explicit scalar io_cell.power config mismatch")
             && passed;
  }

  // Object groups_per_side with "all" + per-edge override, and max_signals_per_group=0 (disabled).
  {
    auto config = makeTestConfig();
    config["io_placer"]["io_cell"]["power"]
        = {{"max_signals_per_group", 0}, {"groups_per_side", {{"all", 2}, {"bottom", 4}}}};
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    const auto& cfg = FPDM.getConfig();
    passed = check(cfg.io_cell_power_max_signals_per_group == 0
                       && cfg.io_cell_power_groups_per_side == std::array<std::optional<int32_t>, 4>{4, 2, 2, 2},
                   "Object groups_per_side with 'all' + edge override mismatch")
             && passed;
  }

  // Partial edge object & empty object.
  {
    auto config = makeTestConfig();
    config["io_placer"]["io_cell"]["power"] = {{"groups_per_side", {{"top", 3}}}};
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    const auto& cfg = FPDM.getConfig();
    passed = check(!cfg.io_cell_power_groups_per_side[0].has_value() && !cfg.io_cell_power_groups_per_side[1].has_value()
                       && cfg.io_cell_power_groups_per_side[2] == 3 && !cfg.io_cell_power_groups_per_side[3].has_value(),
                   "Partial groups_per_side object mismatch")
             && passed;
  }
  {
    auto config = makeTestConfig();
    config["io_placer"]["io_cell"]["power"] = {{"groups_per_side", nlohmann::json::object()}};
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    const auto& cfg = FPDM.getConfig();
    passed = check(std::ranges::none_of(cfg.io_cell_power_groups_per_side, [](const auto& v) { return v.has_value(); }),
                   "Empty groups_per_side object must keep all sides automatic")
             && passed;
  }

  // Reject invalid keys, types, and out-of-range values.
  for (const nlohmann::json& bad_power : std::vector<nlohmann::json>{
           nlohmann::json({{"bogus", 1}}),
           nlohmann::json({{"max_signals_per_group", -1}}),
           nlohmann::json({{"max_signals_per_group", 1.5}}),
           nlohmann::json({{"max_signals_per_group", true}}),
           nlohmann::json({{"min_groups_per_side", 0}}),
           nlohmann::json({{"min_groups_per_side", false}}),
           nlohmann::json({{"groups_per_side", 0}}),
           nlohmann::json({{"groups_per_side", true}}),
           nlohmann::json({{"groups_per_side", "auto"}}),
           nlohmann::json({{"groups_per_side", {{"bogus", 2}}}}),
           nlohmann::json({{"groups_per_side", {{"bottom", 0}}}}),
       }) {
    auto config = makeTestConfig();
    config["io_placer"]["io_cell"]["power"] = bad_power;
    std::ofstream(path) << config.dump();
    bool threw = false;
    try {
      FPI.wrapConfig(config_map);
    } catch (const std::runtime_error&) {
      threw = true;
    }
    passed = check(threw, "Invalid io_cell.power config must be rejected: " + bad_power.dump()) && passed;
  }
  return passed;
}

bool testIOCellVssFillerConfig(const std::string& directory)
{
  const std::string path = directory + "/io_cell_vss_filler_config.json";
  std::map<std::string, std::any> config_map{{"-config", path}};
  bool passed = true;

  {
    auto config = makeTestConfig();
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    const auto& vf = FPDM.getConfig().io_cell_vss_filler;
    passed = check(!vf.enable && vf.master.empty() && vf.connect_to_core, "Default io_cell.vss_filler config mismatch") && passed;
  }

  {
    auto config = makeTestConfig();
    config["io_placer"]["io_cell"]["vss_filler"] = {{"enable", true}, {"master", "PAD_VSS"}, {"connect_to_core", false}};
    std::ofstream(path) << config.dump();
    FPI.wrapConfig(config_map);
    const auto& vf = FPDM.getConfig().io_cell_vss_filler;
    passed = check(vf.enable && vf.master == "PAD_VSS" && !vf.connect_to_core, "Explicit io_cell.vss_filler config mismatch") && passed;
  }

  for (const nlohmann::json& bad_vf : std::vector<nlohmann::json>{
           nlohmann::json("auto"),
           nlohmann::json({{"bogus", true}}),
           nlohmann::json({{"enable", "yes"}}),
           nlohmann::json({{"master", 123}}),
           nlohmann::json({{"connect_to_core", 1}}),
       }) {
    auto config = makeTestConfig();
    config["io_placer"]["io_cell"]["vss_filler"] = bad_vf;
    std::ofstream(path) << config.dump();
    bool threw = false;
    try {
      FPI.wrapConfig(config_map);
    } catch (const std::runtime_error&) {
      threw = true;
    }
    passed = check(threw, "Invalid io_cell.vss_filler config must be rejected: " + bad_vf.dump()) && passed;
  }
  return passed;
}

bool testMissingPDNKeys(const std::string& directory)
{
  bool passed = true;
  const std::string path = directory + "/missing_pdn_keys.json";
  std::map<std::string, std::any> config_map{{"-config", path}};

  auto expect_reject = [&](nlohmann::json cfg, const std::string& label) {
    std::ofstream(path) << cfg.dump();
    bool threw = false;
    try {
      FPI.wrapConfig(config_map);
    } catch (const std::runtime_error&) {
      threw = true;
    }
    passed = check(threw, "Missing required PDN config key must throw cleanly: " + label) && passed;
  };

  {
    auto cfg = makeTestConfig();
    cfg["pdn_generator"]["global_connect"] = nlohmann::json::array({{{"net_name", "VDD"}, {"instance_pin_name", "VDD"}}});
    expect_reject(cfg, "global_connect[].is_power");
  }
  {
    auto cfg = makeTestConfig();
    cfg["pdn_generator"]["rail"] = nlohmann::json::array({{{"width_micron", 0.3}}});
    expect_reject(cfg, "rail[].routing_layer_name");
  }
  {
    auto cfg = makeTestConfig();
    cfg["pdn_generator"]["stripe"] = nlohmann::json::array({{{"width_micron", 1.0}, {"pitch_micron", 16.0}, {"offset_micron", 0.5}}});
    expect_reject(cfg, "stripe[].routing_layer_name");
  }
  {
    auto cfg = makeTestConfig();
    cfg["pdn_generator"]["connect_layers"] = nlohmann::json::array({{{"bottom_routing_layer_name", "M1"}}});
    expect_reject(cfg, "connect_layers[].top_routing_layer_name");
  }

  return passed;
}

bool testIOCellInlineDefinitionAndLefDiscovery(const std::string& directory)
{
  const auto lef = directory + "/pads.lef";
  std::ofstream(lef) << R"(VERSION 5.8 ;
UNITS DATABASE MICRONS 1000 ; END UNITS
MANUFACTURINGGRID 0.005 ;
LAYER MET4
  TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.4 ; WIDTH 0.2 ;
  RESISTANCE RPERSQ 0.125 ; CAPACITANCE CPERSQDIST 0.05 ; EDGECAPACITANCE 0.03 ;
END MET4
SITE SITE CLASS CORE ; SIZE 1 BY 1 ; END SITE
SITE CORNER_SITE CLASS PAD ; SIZE 10 BY 10 ; END CORNER_SITE
MACRO SYN_CORNER CLASS ENDCAP TOPLEFT ; SIZE 10 BY 10 ; SITE CORNER_SITE ; END SYN_CORNER
MACRO SYN_FILL_1 CLASS PAD SPACER ; SIZE 1 BY 10 ; END SYN_FILL_1
MACRO SYN_FILL_5 CLASS PAD SPACER ; SIZE 5 BY 10 ; END SYN_FILL_5
MACRO SYN_SIG CLASS PAD ; ORIGIN 1 2 ; SIZE 10 BY 10 ;
  PIN PAD DIRECTION INOUT ; USE SIGNAL ; PORT LAYER MET4 ; RECT 0 0 8 6 ; END END PAD
END SYN_SIG
MACRO SYN_BOND CLASS PAD ; ORIGIN 1 2 ; SIZE 10 BY 10 ; END SYN_BOND
MACRO SYN_VDD CLASS PAD ; SIZE 10 BY 10 ;
  PIN VDD DIRECTION INOUT ; USE POWER ; PORT LAYER MET4 ; RECT 1 2 9 8 ; END END VDD
END SYN_VDD
MACRO SYN_VSS CLASS PAD ; SIZE 10 BY 10 ;
  PIN VSS DIRECTION INOUT ; USE GROUND ; PORT LAYER MET4 ; RECT 1 2 9 8 ; END END VSS
END SYN_VSS
MACRO SYN_ANA_SUP CLASS PAD ; SIZE 10 BY 10 ;
  PIN AVDD DIRECTION INOUT ; USE POWER ; PORT LAYER MET4 ; RECT 1 2 9 8 ; END END AVDD
END SYN_ANA_SUP
END LIBRARY
)";
  const auto def = directory + "/pads.def";
  std::ofstream(def) << R"(VERSION 5.8 ;
DESIGN IO_CELL_INLINE_DEF ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 120000 120000 ) ;
COMPONENTS 2 ;
- u_sig_0 SYN_SIG ;
- u_ana_0 SYN_ANA_SUP ;
END COMPONENTS
PINS 1 ;
- sig0 + NET sig0 + DIRECTION INOUT + USE SIGNAL ;
END PINS
NETS 1 ;
- sig0 ( PIN sig0 ) ( u_sig_0 PAD ) ;
END NETS
END DESIGN
)";
  eccdb::TechStore tech;
  eccdb::LibraryStore library(tech.techRegistry());
  eccdb::LefCombinedImporter(tech, library).import(lef);
  eccdb::DesignStore design(tech.techRegistry(), library.libraryRegistry());
  eccdb::DefDesignImporter(design).import(def);
  eccdb::DatabaseContext context(tech, library, design);
  eccdb::adapters::bindFpSource(FPI, context);

  // Inline io_cell.definition omits corner, signal_masters, and filler_masters (all discovered from LEF).
  auto config = makeTestConfig();
  config["ifp"]["temp_directory_path"] = "inline_io_def";
  config["macro_placer"]["file_path"] = "";
  config["die_builder"]["die_size"] = {{"width_micron", 120.0}, {"height_micron", 120.0}};
  config["die_builder"]["margin"] = {{"left_micron", 15.0}, {"right_micron", 15.0}, {"top_micron", 15.0}, {"bottom_micron", 15.0}};
  config["io_placer"] = {
      {"mode", "io_cell"},
      {"io_cell",
       {{"mode", "auto"},
        {"definition",
         nlohmann::json::parse(R"({
           "power_groups": [{
             "members": [
               {"master": "SYN_VDD", "pin": "VDD", "net_pattern": ["VDD"], "source": {"layer": "MET4", "anchor_um": [5.0, 5.0]}},
               {"master": "SYN_VSS", "pin": "VSS", "net_pattern": ["VSS"], "source": {"layer": "MET4", "anchor_um": [5.0, 5.0]}}
             ]
           }],
           "pad_sources": [
             {"master": "SYN_ANA_SUP", "pin": "AVDD", "source": {"layer": "MET4", "anchor_um": [5.0, 5.0]}}
           ]
         })")}}},
  };
  config["phy_placer"]["well_tap"]["cell_name"] = "";
  config["phy_placer"]["side_endcap"] = {{"left_cell_name", ""}, {"right_cell_name", ""}};
  config["phy_placer"]["edge_endcap"] = nlohmann::json::object();
  config["phy_placer"]["boundary_tap"] = {{"rule_micron", 0.0}};
  config["pdn_generator"] = nlohmann::json::parse(R"({
    "core_power_net": "VDD",
    "core_ground_net": "VSS",
    "source_mode": "io_pads",
    "io_core_connect": {"enable": false},
    "global_connect": [
      {"net_name": "VDD", "instance_pin_name": "VDD", "is_power": true},
      {"net_name": "VSS", "instance_pin_name": "VSS", "is_power": false},
      {"net_name": "AVDD", "instance_pin_name": "AVDD", "is_power": true}
    ]
  })");
  auto& cells = config["io_placer"]["io_cell"];
  cells["bond_pad"] = {{"enable", true}};
  cells["definition"]["bond_pads"] = nlohmann::json::parse(R"({
    "min_spacing_micron": 1.0, "rdl_spacing_micron": 1.0, "outer_overhang_micron": 0.0,
    "masters": {"SYN_BOND": {"footprints_um": [[0, 0, 8, 6]]}},
    "schemes": {"single_row": {"standard": ["SYN_BOND"]}},
    "hosts": {"SYN_SIG": "standard"}
  })");
  const std::string config_path = directory + "/io_cell_inline_def_config.json";
  std::ofstream(config_path) << config.dump();
  FPI.initFP({{"-config", config_path}});
  const auto& signal = FPDM.getDatabase().get_cell_master_map().at("SYN_SIG");
  bool passed = check(signal.get_origin_x() == 1000 && signal.get_origin_y() == 2000
                          && signal.get_signal_pin_shapes().at(0).get_ll_x() == 1000
                          && signal.get_signal_pin_shapes().at(0).get_ll_y() == 2000,
                      "LEF ORIGIN must shift pin rectangles to the local bounding box exactly once");
  auto definition = cells["definition"];
  definition["pad_sources"].push_back({{"master", "SYN_BOND"}, {"pin", "AVDD"}, {"source", {{"layer", "MET4"}, {"anchor_um", {5.0, 5.0}}}}});
  const auto sources = parseIOPadSourceDeclarations(definition, "inline");
  passed = check(sources.size() == 3 && std::ranges::none_of(sources, [](const auto& source) { return source.master_name == "SYN_BOND"; }),
                 "Bondpad masters must be excluded even when listed in pad_sources") && passed;
  const auto& layer = FPDM.getDatabase().get_routing_layer_list().at(0);
  passed = check(layer.get_wire_width() == 200 && layer.get_resistance_per_sq() == 0.125
                     && layer.get_capacitance_per_sq_um() == 0.05 && layer.get_edge_capacitance_per_um() == 0.03,
                 "Routing width and electrical properties must survive import") && passed;
  FPI.runFP();
  FPI.destroyFP();
  const auto& netlist = design.netlistStorage();
  const auto& host = netlist.instance(netlist.findInstance("u_sig_0"));
  const auto bond_id = netlist.findInstance("IO_BOND_u_sig_0");
  const auto& bond = netlist.instance(bond_id);
  passed = check(bond.source == eccdb::DesignInstanceSource::kDist && bond.origin == host.origin && bond.orientation == host.orientation
                     && bond.placement_status == eccdb::DesignPlacementStatus::kFixed,
                 "Generated bondpad must be fixed at the host placement") && passed;
  passed = check(netlist.findInstance("IO_CORNER_BL") && netlist.instance(netlist.findInstance("u_ana_0")).placement_status
                                                            == eccdb::DesignPlacementStatus::kFixed,
                 "Automatic discovery must place corner and analog supply cells") && passed;
  const auto exported = eccdb::DefDesignExporter(design).exportText();
  passed = check(exported.find("SYN_FILL_5") != std::string::npos && exported.find("IO_BOND_u_sig_0 SYN_BOND") != std::string::npos,
                 "DEF must include the discovered wide filler and the overlay") && passed;

  std::ifstream ploc_stream(directory + "/inline_io_def/pdn_generator/power.ploc");
  const std::string ploc_text((std::istreambuf_iterator<char>(ploc_stream)), std::istreambuf_iterator<char>());
  passed = check(ploc_text.find("u_ana_0") != std::string::npos && ploc_text.find("AVDD") != std::string::npos,
                 "source_mode=io_pads must read pad_sources from inline io_cell.definition")
           && passed;

  config["pdn_generator"]["source_mode"] = "external";
  std::ofstream(config_path) << config.dump();
  FPI.initFP({{"-config", config_path}});
  FPI.runFP();
  FPI.destroyFP();
  passed = check(netlist.findInstance("IO_BOND_u_sig_0") == bond_id, "Repeated placement must reuse the generated bondpad") && passed;
  std::ifstream preserved(directory + "/inline_io_def/pdn_generator/power.ploc");
  passed = check(std::string(std::istreambuf_iterator<char>(preserved), {}) == ploc_text,
                 "External power.ploc must survive repeated floorplanning") && passed;
  eccdb::adapters::bindFpSource(FPI, nullptr);
  DataManager::initInst();
  {
    auto bad_cfg = makeTestConfig();
    bad_cfg["io_placer"]["io_cell"]["definition"] = "not_an_object";
    std::ofstream(config_path) << bad_cfg.dump();
    bool threw = false;
    std::map<std::string, std::any> bad_map{{"-config", config_path}};
    try {
      FPI.wrapConfig(bad_map);
    } catch (const std::runtime_error&) {
      threw = true;
    }
    passed = check(threw, "Non-object io_placer.io_cell.definition must be rejected") && passed;
  }
  return passed;
}

}  // namespace
}  // namespace ifp

int main(int argc, char* argv[])
{
  if (argc != 2) {
    return EXIT_FAILURE;
  }
  setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);
  std::string directory = std::filesystem::absolute(argv[1]);
  ifp::DataManager::initInst();
  FPUTIL.createDir(directory);
  bool passed = ifp::testLegacyMacroConfig(directory);
  passed = ifp::testRingConfigValidation(directory) && passed;
  passed = ifp::testPDNSourceModeConfig(directory) && passed;
  passed = ifp::testBondPadConfig(directory) && passed;
  passed = ifp::testIOCellPowerConfig(directory) && passed;
  passed = ifp::testIOCellVssFillerConfig(directory) && passed;
  passed = ifp::testMissingPDNKeys(directory) && passed;
  passed = ifp::testIOCellInlineDefinitionAndLefDiscovery(directory) && passed;
  ifp::FPInterface::destroyInst();
  ifp::DataManager::destroyInst();
  ifp::Utility::destroyInst();
  ifp::Logger::destroyInst();
  return passed ? EXIT_SUCCESS : EXIT_FAILURE;
}
