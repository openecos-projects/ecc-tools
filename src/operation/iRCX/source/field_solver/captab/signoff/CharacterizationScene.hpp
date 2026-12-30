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

#include <cstdint>
#include <optional>

#include "FieldStack.hpp"
#include "sfs/fdm/FDMConfig.hpp"
#include "signoff/CapLibrary.hpp"
#include "signoff/CapResponse.hpp"

namespace ircx::field_solver::signoff {

struct BaseSceneSpec
{
  std::uint16_t master_idx = 0;
  std::uint16_t lower_idx = ircx::signoff::ContextId::kSubstrate;
  std::uint16_t upper_idx = ircx::signoff::ContextId::kOpen;
  double master_width_um = 0.0;
  std::optional<ircx::signoff::LateralNeighbor> left;
  std::optional<ircx::signoff::LateralNeighbor> right;
  bool apply_side_tangent = false;
};

struct PairSceneSpec
{
  BaseSceneSpec base;
  std::uint16_t other_idx = ircx::signoff::ContextId::kNone;
  double other_width_um = 0.0;
  double offset_um = 0.0;  // signed center_other - center_master (um)
};

struct SolvedBaseRow
{
  double c_ref = 0.0;
  double c_below = 0.0;
  double c_above = 0.0;
  double c_left = 0.0;
  double c_right = 0.0;
  double achieved_error = 0.0;
  double charge_closure_error = 0.0;

  double self() const { return c_ref + c_below + c_above + c_left + c_right; }
};

struct SolvedPairRow
{
  SolvedBaseRow base;
  SolvedBaseRow with_finite;
  double c_finite = 0.0;
  double achieved_error = 0.0;
  double charge_closure_error = 0.0;
};

double computeParallelPlateCoeff(const FieldStack& stack, double z_lo, double z_hi);
ircx::signoff::ContextAreaCoeff computeContextAreaCoeff(const FieldStack& stack, const ircx::signoff::ContextId& ctx);
double computeEffectiveElectricalHeight(const FieldStack& stack, const ircx::signoff::ContextId& ctx);

SolvedBaseRow solveBaseScene(const FieldStack& stack, const BaseSceneSpec& spec,
                             const sfs::fdm::FDM2DConfig& base_config);

// Solve matched-domain baseline + with-finite-conductor 2D cross sections so redistribution
// D_i = C_i_base - C_i_with has zero domain-truncation mismatch.
SolvedPairRow solvePairScene(const FieldStack& stack, const PairSceneSpec& spec,
                             const sfs::fdm::FDM2DConfig& base_config);

double solveTransmissionFactor(const FieldStack& stack, std::uint16_t layer_a, std::uint16_t layer_b,
                               std::uint16_t screen1_idx, double cov1, std::uint16_t screen2_idx, double cov2,
                               double alignment, double pitch_over_h, const sfs::fdm::FDM2DConfig& base_config,
                               double* max_res = nullptr, double* max_closure = nullptr);

}  // namespace ircx::field_solver::signoff
