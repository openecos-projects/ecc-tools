// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the License at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <cstddef>
#include <string>

#include "FieldStack.hpp"
#include "ProcessTechnology.hpp"
#include "SamplingPlan.hpp"
#include "sfs/fdm/FDMConfig.hpp"
#include "v2/CapLibrary.hpp"

namespace ircx::field_solver::v2 {

struct CapLibraryBuildOptions
{
  SamplingPreset preset = SamplingPreset::kAccurate;
  sfs::fdm::FDM2DConfig fdm_config{};
  int num_threads = 16;
  int max_lateral_rank = 1;
  int max_pair_span = 4;        // Directed cross-layer pairs up to |v - m| <= max_pair_span
  int max_retention_span = 3;   // Per-layer retention up to |p - m| <= max_retention_span
  double lateral_window_um = 8.0;
  bool build_joint_interaction = true;
  bool build_layer_pairs = true;
  bool build_retention = true;
  bool build_transmission = true;
  bool apply_side_tangent = false;
  std::string process_fingerprint;
};

struct CharacterizationReport
{
  std::size_t base_contexts = 0;
  std::size_t pair_contexts = 0;
  std::size_t retention_contexts = 0;
  std::size_t transmission_contexts = 0;
  std::size_t isolated_solves = 0;
  std::size_t side_solves = 0;
  std::size_t joint_solves = 0;
  std::size_t pair_solves = 0;
  std::size_t pair_side_solves = 0;
  std::size_t pair_both_solves = 0;
  std::size_t retention_solves = 0;
  std::size_t transmission_solves = 0;
  std::size_t joint_5d_contexts = 0;
  double max_residual = 0.0;
  double max_charge_closure = 0.0;
  double wall_seconds = 0.0;

  std::size_t totalSolves() const
  {
    return isolated_solves + side_solves + joint_solves + 2 * (pair_solves + pair_side_solves + pair_both_solves) +
           retention_solves + transmission_solves;
  }
};

class CapLibraryBuilder
{
 public:
  // Build a pure-process V2 capacitance library directly from a parsed ITF ProcessTechnology.
  static cap_v2::CapLibrary build(const ProcessTechnology& process, const CapLibraryBuildOptions& options,
                                  CharacterizationReport* report = nullptr);

  // Build directly from an already-constructed process-only FieldStack.
  static cap_v2::CapLibrary buildFromStack(const FieldStack& stack, const CapLibraryBuildOptions& options,
                                           CharacterizationReport* report = nullptr);
};

}  // namespace ircx::field_solver::v2
