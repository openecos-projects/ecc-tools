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
 * @file FastSTAHoldCoiGraph.hh
 * @brief Certified structural cone construction for clock-gate hold trials.
 */

#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <vector>

#include "FastSTATypes.hh"

namespace icts {

struct FastStaContext;

struct FastStaHoldCoiStats
{
  std::size_t visited_logic_node_count = 0U;
  std::size_t selected_relation_count = 0U;
  std::size_t boundary_count = 0U;
  std::size_t workspace_bytes = 0U;
  std::string fallback_reason;
};

struct FastStaHoldCoiCertificate
{
  bool certified = false;
  std::vector<std::string> relation_ids;
  FastStaHoldCoiStats stats;
};

auto BuildFastStaHoldCoiCertificate(const FastStaContext& context, std::span<const FastStaGateResizeTarget> targets,
                                    std::span<const std::string> required_relations) -> FastStaHoldCoiCertificate;

}  // namespace icts
