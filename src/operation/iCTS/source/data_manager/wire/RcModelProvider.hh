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
#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace icts {

enum class PlateContext
{
  kOpen,
  kBelow,
  kAbove,
  kBoth
};

struct RcCornerId
{
  std::string name;
  double temperature_c = 25.0;
  std::string process_fingerprint;
};

struct WireQuery
{
  std::string layer_name;
  double width_um = 0.0;
  double spacing_um = 0.0;
  double length_um = 1.0;
  PlateContext plate = PlateContext::kOpen;
};

struct WireRc
{
  double resistance_ohm = 0.0;
  double ground_cap_pf = 0.0;
  double below_cap_pf = 0.0;
  double above_cap_pf = 0.0;
  double lateral_cap_pf = 0.0;
  double physical_load_pf = 0.0;
  double timing_load_pf = 0.0;
};

struct ViaQuery
{
  std::string via_name;
  std::string bottom_layer;
  std::string top_layer;
  double width_um = 0.0;
  double length_um = 0.0;
};

struct ViaRc
{
  double resistance_ohm = 0.0;
  double capacitance_pf = 0.0;
};

struct CalibrationReport
{
  std::string selected_provider;
  std::string artifact_path;
  std::string artifact_sha256;
  std::string process_fingerprint;
  std::string corner;
  std::size_t clamp_count = 0;
  double load_seconds = 0.0;
  std::size_t bytes_resident = 0;
};

struct LefLayerScalar
{
  std::string name;
  double sheet_resistance_ohm = 0.0;
  double area_cap_pf_per_um2 = 0.0;
  double edge_cap_pf_per_um = 0.0;
};

struct LefViaScalar
{
  std::string name;
  std::string bottom_layer;
  std::string top_layer;
  double resistance_ohm = 0.0;
};

struct RcModelOptions
{
  std::string captab_file;
  std::string itf_file;
  std::string layer_map_file;
  std::string corner = "typ";
  std::optional<double> temperature_c = std::nullopt;
  std::size_t cache_budget_bytes = 256U * 1024U * 1024U;
  std::vector<LefLayerScalar> lef_layers;
  std::vector<LefViaScalar> lef_vias;
};

class RcModelProvider
{
 public:
  virtual ~RcModelProvider() = default;
  virtual auto corner() const -> const RcCornerId& = 0;
  virtual auto queryWire(const WireQuery& query) const -> std::optional<WireRc> = 0;
  virtual auto queryVia(const ViaQuery& query) const -> std::optional<ViaRc> = 0;
  virtual auto report() const -> const CalibrationReport& = 0;

  static auto create(const RcModelOptions& options) -> std::shared_ptr<const RcModelProvider>;
  static auto hasExternalArtifact(const RcModelOptions& options) -> bool;
  static auto sha256ForTest(std::string_view text) -> std::string;
};

}  // namespace icts
