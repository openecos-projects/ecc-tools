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
 * @file Router.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-03-08
 * @brief Unified routing dispatch facade
 */

#pragma once

#include <cstdint>
#include <vector>

#include "Point.hh"
#include "routing/legalization/LocalLegalization.hh"
#include "wire/ClockWireTechnology.hh"
#include "wire/RoutingTerminal.hh"
#include "wire/SteinerTree.hh"

namespace icts {

class Net;
class Pin;

class Router
{
 public:
  using ClockTerminal = ClockRoutingTerminal;
  using ClockSteinerTreeType = ClockSteinerTree<>;
  using LegalizationRegion = LocalLegalization::RegionType;
  using LegalizationConfig = LocalLegalization::Config;
  using LegalizationOutput = LocalLegalization::Output;

  Router() = delete;
  ~Router() = default;

  static auto buildFluteTree(const ClockTerminal& driver_terminal, const std::vector<ClockTerminal>& load_terminals) -> ClockSteinerTreeType;
  static auto buildClockNetTree(const Net& net) -> ClockSteinerTreeType;
  static auto buildRoutedClockNetTree(const Net& net) -> ClockSteinerTreeType;

  // The regions of the design a vertical and a horizontal clock wire cannot cross. Every clock tree
  // this process builds afterwards, and every length it measures, follows the routes around them.
  static auto installClockRouteObstructions(ClockRouteObstructions obstructions) -> void;
  static auto installClockRouteObstructions(std::vector<ClockWireRect> vertical_blocked, std::vector<ClockWireRect> horizontal_blocked,
                                            std::vector<ClockWireRect> via_blocked = {}) -> void;
  static auto clearClockRouteObstructions() -> void;

  static auto legalizePins(std::vector<Pin*>& movable_pins, const std::vector<Pin*>& fixed_pins, const LegalizationRegion& feasible_region,
                           const LegalizationRegion& block_region) -> LegalizationOutput;
  static auto legalizePins(std::vector<Pin*>& movable_pins, const std::vector<Pin*>& fixed_pins, const LegalizationRegion& feasible_region,
                           const LegalizationRegion& block_region, const LegalizationConfig& config) -> LegalizationOutput;
};

}  // namespace icts
