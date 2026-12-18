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
 * @file FastSTAParasitics.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-18
 * @brief RC network reduction for a CTS timing context.
 */

#pragma once

#include <optional>
#include <span>
#include <string>
#include <vector>

#include "FastSTAClockNetParasitic.hh"
#include "FastSTATypes.hh"

namespace icts {

struct FastStaContext;
struct FastStaNet;

struct FastStaRcMoments
{
  double y1 = 0.0;
  double y2 = 0.0;
  double y3 = 0.0;
  double downstream_cap = 0.0;
  auto merge(const FastStaRcMoments& child, double resistance_ohm) -> void;
  [[nodiscard]] auto driverPi() const -> std::optional<FastStaPiModel>;
};

struct FastStaNetSegmentJob
{
  FastStaNetId id;
  const std::vector<FastStaRcSegment>* segments;
};

class FastStaParasitics
{
 public:
  FastStaParasitics() = delete;
  static auto updateNetLoads(FastStaContext& context) -> void;
  static auto updateNetLoads(FastStaContext& context, const std::vector<FastStaNetId>& net_ids) -> void;
  static auto buildNetParasiticFromSegments(FastStaContext& context, FastStaNetId net_id, const std::vector<FastStaRcSegment>& segments) -> bool;
  static auto buildClockNetParasitics(FastStaContext& context, std::span<const FastStaNetSegmentJob> jobs) -> std::optional<FastStaNetId>;
  static auto reduceClockNets(FastStaContext& context, std::span<const FastStaNetId> ids) -> bool;
  static auto reduceAllNets(FastStaContext& context, const FastStaContext* shared_live_graph = nullptr) -> bool;
  static auto materializeSignalNet(const FastStaContext& context, FastStaNet& net) -> bool;
  static auto reduceToPiElmore(FastStaContext& context, FastStaNetId net_id) -> bool;
  static auto rejectPreexistingRoutedClocks(const FastStaContext& context) -> std::optional<std::string>;
};

}  // namespace icts
