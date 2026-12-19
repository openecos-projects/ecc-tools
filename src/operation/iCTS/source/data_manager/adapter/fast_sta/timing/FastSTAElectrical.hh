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
#include <map>
#include <string>
#include <string_view>

#include "constraints/ElectricalLimits.hh"

namespace icts {
struct FastStaContext;
struct FastStaNet;
struct FastStaNode;
class Wrapper;

namespace fast_sta {
struct NetCapLimit
{
  ResolvedElectricalLimit driver;
  ResolvedElectricalLimit net;
};

class LibertyElectricalLookup
{
 public:
  auto get(const Wrapper& wrapper, std::string_view master, const std::string& port) -> const LibertyElectricalPin&;

 private:
  std::map<std::string_view, std::map<std::string, LibertyElectricalPin, std::less<>>> _pins;
};

auto ResolvePinSlewLimit(const FastStaContext& context, const FastStaNode& node, std::string_view clock, bool clock_path, std::size_t edge,
                         LibertyElectricalLookup* lookup = nullptr) -> ResolvedElectricalLimit;
auto ResolveNetCapLimit(const FastStaContext& context, const FastStaNet& net, std::string_view clock, bool clock_path, std::size_t edge,
                        LibertyElectricalLookup* lookup = nullptr) -> NetCapLimit;

}  // namespace fast_sta
}  // namespace icts
