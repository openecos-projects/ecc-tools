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
/** @file FastSTAElectrical.hh
 *  @brief Scoped electrical checks against FastSTA pin and net identities.
 */
#pragma once

#include <cstddef>
#include <string_view>

#include "constraints/ElectricalLimits.hh"

namespace icts {
struct FastStaContext;
struct FastStaNet;
struct FastStaNode;

namespace fast_sta {
struct NetCapLimit
{
  ResolvedElectricalLimit driver;
  ResolvedElectricalLimit net;
};

auto ResolvePinSlewLimit(const FastStaContext& context, const FastStaNode& node, std::string_view clock, bool clock_path, std::size_t edge)
    -> ResolvedElectricalLimit;
auto ResolveNetCapLimit(const FastStaContext& context, const FastStaNet& net, std::string_view clock, bool clock_path, std::size_t edge) -> NetCapLimit;

}  // namespace fast_sta
}  // namespace icts
