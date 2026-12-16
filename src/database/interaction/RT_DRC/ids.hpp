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

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace idrc {
class RVModel;
}

namespace ids {

inline constexpr int32_t kRuleClusterPitchCount = 100;
inline constexpr int32_t kRuleClusterHaloPitchCount = 5;

using RVClusterCache = std::shared_ptr<idrc::RVModel>;

struct VerificationOptions
{
  RVClusterCache* cluster_cache = nullptr;
  // Optional read-only cache of immutable environment shapes and cluster bins.
  const RVClusterCache* env_cluster_cache = nullptr;
  // Restrict MinimumArea polygon checks while retaining the enclosing cluster geometry.
  int32_t minimum_area_net = -1;
  const std::set<int32_t>* minimum_area_layers = nullptr;
  // Use the default OpenMP team at 0 and one worker at 1.
  int32_t max_threads = 0;
  // A nonzero key identifies immutable, ordered environment geometry.
  uint64_t env_cache_key = 0;
  // Unfiltered environment bounds used when irrelevant layers are omitted.
  std::optional<std::array<int32_t, 4>> env_bounds;
};

struct Shape
{
  enum class SourceType : int32_t
  {
    kUnknown = 0,
    kRegularWire = 1,
    kSpecialWire = 2,
    kInstancePin = 3,
    kInstanceObs = 4,
    kIOPin = 5,
    kPatch = 6,
  };

  int32_t net_idx = -1;
  int32_t ll_x = -1;
  int32_t ll_y = -1;
  int32_t ur_x = -1;
  int32_t ur_y = -1;
  int32_t layer_idx = -1;
  bool is_routing = true;
  SourceType source_type = SourceType::kUnknown;
  int32_t ndr_spacing = 0;
  bool hard_spacing = false;
};

struct Violation
{
  std::string violation_type = "";
  int32_t ll_x = -1;
  int32_t ll_y = -1;
  int32_t ur_x = -1;
  int32_t ur_y = -1;
  int32_t layer_idx = -1;
  bool is_routing = true;
  std::set<int32_t> violation_net_set;
  int32_t required_size = 0;
  bool soft_spacing = false;
};

}  // namespace ids
