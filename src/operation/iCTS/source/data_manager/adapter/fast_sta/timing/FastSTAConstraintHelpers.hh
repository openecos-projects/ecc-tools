// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO, NON-INFRINGEMENT,
// FITNESS FOR A PARTICULAR PURPOSE, OR NONINFRINGEMENT.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <optional>
#include <span>
#include <string>
#include <vector>

#include "FastSTATypes.hh"
#include "TimingConstraints.hh"

namespace icts {
struct FastStaContext;
auto caseObjectNodes(const FastStaContext& context, const SdcObjectRef& object) -> std::vector<FastStaNodeId>;
auto caseFunctionPins(FastStaContext& context, const std::string& instance) -> std::span<const FastStaNodeId>;

auto validateClockModels(const FastStaContext& context) -> std::optional<std::string>;
}  // namespace icts
