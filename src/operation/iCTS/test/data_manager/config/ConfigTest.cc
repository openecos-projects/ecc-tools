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
/**
 * @file ConfigTest.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-06-01
 * @brief CTS runtime configuration parser contract tests.
 */

#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "data_manager/config/Config.hh"
#include "data_manager/constraints/ElectricalLimits.hh"
#include "gtest/gtest.h"

namespace icts_test {
namespace {

auto writeConfigFile(const std::string& file_name, const std::string& content) -> std::filesystem::path
{
  const auto config_dir = std::filesystem::temp_directory_path() / ("icts_config_contract_test_" + std::to_string(static_cast<long long>(getpid())));
  std::filesystem::create_directories(config_dir);
  const auto config_path = config_dir / file_name;
  std::ofstream output_stream(config_path);
  output_stream << content;
  return config_path;
}

auto retiredWarning(const std::string& key, const std::filesystem::path& path) -> std::string
{
  return "retired config key \"" + key + "\" in " + path.string() + " has no effect in this iCTS version; remove the override to acknowledge migration.";
}

TEST(ConfigTest, MissingOptionalValuesUseDefaults)
{
  const auto config_path = writeConfigFile("defaults.json", "{}");
  icts::Config config;

  EXPECT_TRUE(config.init(config_path.string()));
  EXPECT_EQ(config.get_max_fanout(), 32U);
  EXPECT_DOUBLE_EQ(config.get_skew_bound(), 0.04);
  EXPECT_TRUE(config.get_warnings().empty());
  EXPECT_TRUE(config.get_last_error().empty());
}

TEST(ConfigTest, ClockTransitionTargetTightensOnlyDeclaredClock)
{
  icts::Config config;
  config.set_max_buf_tran(0.5);
  config.set_sdc_clock_transition_ns("core", 0.1);

  EXPECT_DOUBLE_EQ(config.get_clock_buf_tran("core"), 0.1);
  EXPECT_DOUBLE_EQ(config.get_clock_buf_tran("jtag_tck"), 0.5);
}

TEST(ConfigTest, EffectiveClockSlewTargetLeavesUndeclaredClockUnchanged)
{
  EXPECT_DOUBLE_EQ(icts::EffectiveClockSlewTarget(0.5, 0.1).value_or(0.0), 0.1);
  EXPECT_DOUBLE_EQ(icts::EffectiveClockSlewTarget(0.5, std::nullopt).value_or(0.0), 0.5);
  EXPECT_DOUBLE_EQ(icts::EffectiveClockSlewTarget(0.5, -1.0).value_or(0.0), 0.5);
}

TEST(ConfigTest, UnknownKeysWarnAndDoNotFail)
{
  const auto config_path = writeConfigFile("unknown.json", R"json({
    "skew_bound": "0.10",
    "unexpected_key": 7
  })json");
  icts::Config config;

  EXPECT_TRUE(config.init(config_path.string()));
  EXPECT_DOUBLE_EQ(config.get_skew_bound(), 0.10);
  EXPECT_TRUE(config.get_last_error().empty());
  EXPECT_EQ(config.get_warnings(), std::vector<std::string>{"invalid config key \"unexpected_key\" in " + config_path.string() + "; ignored."});
}

TEST(ConfigTest, EachRetiredKeyWarnsAndLeavesTheSavedFileUntouched)
{
  for (const std::string key :
       {"wirelength_unit_um", "char_buf_redundancy_pct", "force_branch_buffer", "htree_topology_tolerance", "enable_analytical_htree", "enable_sink_clustering",
        "wirelength_iterations", "slew_steps", "cap_steps", "htree_depth_explore_window", "max_length", "use_netlist", "net_list"}) {
    SCOPED_TRACE(key);
    const auto contents = "{\"" + key + "\": null}\n";
    const auto path = writeConfigFile("retired.json", contents);
    icts::Config config;

    ASSERT_TRUE(config.init(path.string())) << config.get_last_error();
    EXPECT_EQ(config.get_warnings(), std::vector<std::string>{retiredWarning(key, path)});
    std::ifstream input(path);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(input), {}), contents);
  }
}

TEST(ConfigTest, RetiredKeysDoNotChangeSupportedOverrides)
{
  const auto path = writeConfigFile("retired_and_supported.json", R"json({
    "enable_analytical_htree": false,
    "max_length": 12,
    "skew_bound": " 0.10 ",
    "max_fanout": "16",
    "wire_width": "0.12",
    "routing_layer": [],
    "buffer_type": []
  })json");
  icts::Config config;

  ASSERT_TRUE(config.init(path.string())) << config.get_last_error();
  EXPECT_EQ(config.get_warnings(), (std::vector<std::string>{retiredWarning("enable_analytical_htree", path), retiredWarning("max_length", path)}));
  EXPECT_DOUBLE_EQ(config.get_skew_bound(), 0.10);
  EXPECT_EQ(config.get_max_fanout(), 16U);
  EXPECT_DOUBLE_EQ(config.get_wire_width(), 0.12);
  EXPECT_TRUE(config.get_routing_layers().empty());
  EXPECT_TRUE(config.get_buffer_types().empty());
}

TEST(ConfigTest, ShippedGcdConfigParsesWithoutWarnings)
{
  const auto path = std::filesystem::path(ICTS_GCD_CONFIG_FIXTURES) / "v2" / "config" / "cts_ecc.json";
  icts::Config config;
  ASSERT_TRUE(config.init(path.string())) << config.get_last_error();
  EXPECT_TRUE(config.get_warnings().empty());
}

TEST(ConfigTest, InvalidPresentNumericValueFails)
{
  const auto config_path = writeConfigFile("invalid_numeric.json", R"json({
    "max_fanout": "not_an_integer"
  })json");
  icts::Config config;

  EXPECT_FALSE(config.init(config_path.string()));
  EXPECT_NE(config.get_last_error().find("invalid unsigned integer value for key \"max_fanout\""), std::string::npos);
}

TEST(ConfigTest, InvalidRoutingLayerItemFails)
{
  const auto config_path = writeConfigFile("invalid_routing_layer.json", R"json({
    "routing_layer": [5, "bad_layer"]
  })json");
  icts::Config config;

  EXPECT_FALSE(config.init(config_path.string()));
  EXPECT_NE(config.get_last_error().find("invalid unsigned integer list value for key \"routing_layer\""), std::string::npos);
}

TEST(ConfigTest, MissingConfigFileFailsWithPathDiagnostic)
{
  const auto missing_path = writeConfigFile("missing_target.json", "{}").parent_path() / "does_not_exist.json";
  std::error_code error_code;
  std::filesystem::remove(missing_path, error_code);
  icts::Config config;

  EXPECT_FALSE(config.init(missing_path.string()));
  EXPECT_NE(config.get_last_error().find("failed to open iCTS config file"), std::string::npos);
  EXPECT_NE(config.get_last_error().find(missing_path.string()), std::string::npos);
}

TEST(ConfigTest, SinkLatencyFileParsesOffsetsAndVirtualDelays)
{
  const auto latency_path = writeConfigFile("sink_latencies.json", R"json({
    "u_early/CK": -0.10,
    "u_late/CK": 0.15
  })json");
  const auto config_path = writeConfigFile("with_sink_latencies.json", std::string(R"({"sink_latency_file": ")") + latency_path.string() + "\"}\n");
  icts::Config config;

  ASSERT_TRUE(config.init(config_path.string())) << config.get_last_error();
  EXPECT_TRUE(config.get_warnings().empty());
  EXPECT_TRUE(config.has_sink_latency_offsets());
  EXPECT_NEAR(config.sinkLatencyOffsetNs("u_early/CK"), -0.10, 1e-9);
  EXPECT_NEAR(config.sinkLatencyOffsetNs("u_late/CK"), 0.15, 1e-9);
  EXPECT_NEAR(config.sinkLatencyOffsetNs("u_other/CK"), 0.0, 1e-9);
  // virtualSinkDelayNs = max_offset - offset
  EXPECT_NEAR(config.virtualSinkDelayNs("u_late/CK"), 0.0, 1e-9);
  EXPECT_NEAR(config.virtualSinkDelayNs("u_other/CK"), 0.15, 1e-9);
  EXPECT_NEAR(config.virtualSinkDelayNs("u_early/CK"), 0.25, 1e-9);
}

TEST(ConfigTest, MissingSinkLatencyFileFails)
{
  const auto missing_lat = writeConfigFile("dummy_marker.json", "{}").parent_path() / "no_such_latencies.json";
  std::error_code error_code;
  std::filesystem::remove(missing_lat, error_code);
  const auto config_path = writeConfigFile("missing_sink_latencies.json", std::string(R"({"sink_latency_file": ")") + missing_lat.string() + "\"}\n");
  icts::Config config;

  EXPECT_FALSE(config.init(config_path.string()));
  EXPECT_NE(config.get_last_error().find("failed to open sink_latency_file"), std::string::npos);
}

TEST(ConfigTest, EnableClockGateResizeDefaultsOnAndParsesBoolean)
{
  const auto defaults_path = writeConfigFile("cg_defaults.json", "{}");
  icts::Config config;
  ASSERT_TRUE(config.init(defaults_path.string())) << config.get_last_error();
  EXPECT_TRUE(config.get_enable_clock_gate_resize());
  EXPECT_TRUE(config.get_warnings().empty());

  for (const auto& [json_val, expected] :
       std::vector<std::pair<std::string, bool>>{{"true", true}, {"false", false}, {"\"true\"", true}, {"\"false\"", false}, {"1", true}, {"0", false}}) {
    const auto path = writeConfigFile("cg_opt.json", "{\"enable_clock_gate_resize\": " + json_val + "}\n");
    ASSERT_TRUE(config.init(path.string())) << config.get_last_error();
    EXPECT_EQ(config.get_enable_clock_gate_resize(), expected);
    EXPECT_TRUE(config.get_warnings().empty());
  }

  const auto bad_path = writeConfigFile("cg_bad.json", "{\"enable_clock_gate_resize\": \"maybe\"}\n");
  EXPECT_FALSE(config.init(bad_path.string()));
  EXPECT_NE(config.get_last_error().find("invalid boolean value for key \"enable_clock_gate_resize\""), std::string::npos);
}

}  // namespace
}  // namespace icts_test
