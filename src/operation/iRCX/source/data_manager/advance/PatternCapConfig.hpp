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
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>

namespace ircx {

// Configuration for the 2.5D pure-physics pattern capacitance engine.
// When neither pattern_library_dir nor pattern_table_path is set, iRCX uses
// the legacy PatternGrid path with 100% backward compatibility.
struct PatternCapConfig
{
  // Library paths (resolved relative to config.json directory)
  std::string pattern_library_dir;
  std::string pattern_table_path;
  std::string finite_table_path;
  std::string fallback_grid_path;
  std::string xlayer_table_path;
  std::string retention_file_path;

  // Multi-neighbor pattern & interpolation settings (pure-physics defaults)
  int32_t multi_rank = 1;
  bool green_coords = true;
  std::string finite_interpolation = "kernel_coordinate";
  bool half_node_scale = true;

  // Capacitance topology & context shapes
  bool patch_coverage = true;
  bool via_pad_union = false;
  bool via_pad_skip_pin = false;
  bool pin_metal_union = false;
  std::string stdcell_obs_context = "all";  // "all", "m1", "off"
  bool power_via_context = true;
  bool stdcell_pg_pin_context = false;

  // Crossing segmentation & fringe margin model
  std::string cross_extension = "process_edge_unclamped";
  double cross_fringe_factor = 1.0;
  std::string cross_same_orient = "special_adj";  // "off", "special", "special_adj", "all", "all_adj", "m1"
  bool etched_cross = true;
  std::string pin_cross_context = "off";  // "off", "all", "m1"

  // Cross-layer lateral coupling & shielding
  bool xlayer_shielded = true;
  std::string xlayer_shield_mode = "full";  // "full" or "gap"
  bool xlayer_special_full = false;
  bool corridor_signed = true;
  int32_t xlayer_min_span = 2;
  int32_t xlayer_max_span = 4;
  // Cross-layer lateral search horizon: when xlayer_max_gap <= 0, automatically
  // scales per layer as xlayer_max_gap_smin_ratio * SMIN from the process ITF.
  double xlayer_max_gap = 0.0;
  double xlayer_max_gap_smin_ratio = 7.5;
  // Symmetric cross-layer flux-redistribution factor (0.5 = half-coupling conservation)
  // subtracted from the wire's ground channel when explicit cross-layer coupling is assigned.
  double xlayer_gnd_sub = 0.5;

  // 3D analytical corrections (via barrel & optional EOL fringe)
  bool via_3d_cap = true;
  bool via_3d_skip_pin_via = false;
  double via_3d_scale = 1.0;
  double eol_3d_scale = 0.0;

  // Crossing transmission & exact-layer retention curve
  bool crossing_transmission = true;
  bool retention_upper = false;
  bool retention_exact_layer = true;

  // Search horizon metadata
  int32_t search_tracks = 80;

  bool enabled() const { return !pattern_library_dir.empty() || !pattern_table_path.empty(); }

  // Auto-detect single-file IRCX_CAP_TABLE_V2 (or V1) files passed via legacy "captab_file".
  static bool isUnifiedCaptabFile(const std::string& path)
  {
    if (path.empty()) {
      return false;
    }
    std::ifstream in(path);
    if (!in) {
      return false;
    }
    std::string header;
    if (!(in >> header)) {
      return false;
    }
    return header == "IRCX_CAP_TABLE_V2" || header == "IRCX_CAP_TABLE_V1";
  }

  void resolveLibraryPaths()
  {
    if (pattern_library_dir.empty()) {
      return;
    }
    const std::filesystem::path dir(pattern_library_dir);
    if (pattern_table_path.empty()) {
      pattern_table_path = (dir / "base" / "patterns.captab").lexically_normal().string();
    }
    if (finite_table_path.empty()) {
      const auto p = (dir / "finite" / "finite.captab").lexically_normal();
      if (std::filesystem::is_regular_file(p)) {
        finite_table_path = p.string();
      }
    }
    if (fallback_grid_path.empty()) {
      const auto p = (dir / "grid" / "fallback.captab").lexically_normal();
      if (std::filesystem::is_regular_file(p)) {
        fallback_grid_path = p.string();
      }
    }
    if (xlayer_table_path.empty()) {
      const auto p = (dir / "xlayer.captab").lexically_normal();
      if (std::filesystem::is_regular_file(p)) {
        xlayer_table_path = p.string();
      }
    }
    if (retention_file_path.empty()) {
      const auto p = (dir / "retention.json").lexically_normal();
      if (std::filesystem::is_regular_file(p)) {
        retention_file_path = p.string();
      }
    }
  }
};

}  // namespace ircx
