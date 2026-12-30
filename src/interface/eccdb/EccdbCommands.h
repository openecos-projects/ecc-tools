// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace eccdb {
class Database;
class DatabaseContext;
class ClockTreePack;
}

namespace ecc::scripting {

[[nodiscard]] std::vector<std::string> supportedTools();

struct LibertyCacheStats
{
  bool cached;
  std::size_t file_count;
  std::uint64_t hits;
  std::uint64_t misses;
};

// Eviction releases the libraries. Counters cover all opt-in lookups in this process.
void clearLibertyCache();
[[nodiscard]] LibertyCacheStats libertyCacheStats();

// Clock capture requires physical geometry even when STA can run from a logical read view.
[[nodiscard]] bool staCapturesClockTree(const std::filesystem::path& config, const std::string& options_json);

[[nodiscard]] std::string checkGlobalRouteRegions(eccdb::DatabaseContext& context, const std::filesystem::path& config,
                                    const std::string& options_json, const std::vector<std::array<int32_t, 4>>& bboxes,
                                    bool export_overflow_maps);

// Runs one complete native stage: initialize, execute, publish, and detach.
// `config` is a tool configuration JSON path when that tool has one. For
// map-configured tools, `options_json` augments that configuration and has
// precedence. iFP and iCTS retain ownership of their native config documents;
// they only accept explicit frontend inputs such as liberty_files, sdc_file,
// spef_file and vcd_file. LVS imports reference_verilog (and optional
// top_module) into a separate logical design sharing the loaded library.
// CTS and STA can return a native clock tree when capture_clock_tree is set.
// PW returns the actual dataset path, which may be uniquified on reruns.
void runTool(eccdb::DatabaseContext& context, const std::string& tool,
             const std::filesystem::path& config, const std::string& options_json,
             std::unique_ptr<eccdb::ClockTreePack>* out_clock_tree = nullptr,
             std::filesystem::path* out_power_dataset = nullptr);

void runTool(eccdb::Database& database, const std::string& tool,
             const std::filesystem::path& config = {}, const std::string& options_json = "{}");

// Returns a compact JSON summary of the currently owned EccDB.  Counts are
// snapshots for scripting/UI diagnostics, not an alternate persistence model.
[[nodiscard]] std::string databaseInfo(const eccdb::Database& database);

}  // namespace ecc::scripting
