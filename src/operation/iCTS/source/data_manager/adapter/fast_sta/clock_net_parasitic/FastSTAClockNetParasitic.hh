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
 * @file FastSTAClockNetParasitic.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-05-19
 * @brief CTS fast STA clock-net RC tree and Pi parasitic records.
 */

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "FastSTA.hh"

namespace icts {

struct FastStaPointKeyHash
{
  auto operator()(const std::pair<int, int>& key) const -> std::size_t
  {
    const auto x_hash = std::hash<int>{}(key.first);
    const auto y_hash = std::hash<int>{}(key.second);
    return x_hash ^ (y_hash + 0x9e3779b9U + (x_hash << 6U) + (x_hash >> 2U));
  }
};

struct FastStaPiModel
{
  double near_cap_pf = 0.0;
  double resistance_ohm = 0.0;
  double far_cap_pf = 0.0;
};

struct FastStaRcNode
{
  struct Details
  {
    std::string name;
    std::vector<FastStaNodeId> terminals;
    double ground_cap_pf = 0.0;
    double coupling_cap_pf = 0.0;
    double cap_pf = 0.0;
    double downstream_cap_pf = 0.0;
    double elmore_delay_ns = 0.0;
    std::array<std::array<double, 2U>, 2U> elmore_delay_ns_by_timing{};
    int routing_layer = -1;
  };

  double wire_cap_pf = 0.0;
  double driver_wire_cap_pf = 0.0;
  double pin_cap_pf = 0.0;
  FastStaNodeId terminal_node_id = kInvalidFastStaNodeId;
  std::vector<FastStaNodeId> terminal_node_ids;
};

static_assert(sizeof(FastStaRcNode) <= 64U);

inline auto FastStaRcNodeName(const std::string& net_name, const FastStaRcNode& node) -> std::string
{
  const auto& name = node.details().name;
  return name.empty() ? net_name + "@(" + std::to_string(node.location.x_dbu) + "," + std::to_string(node.location.y_dbu) + ")" : name;
}

struct FastStaRcEdge
{
  FastStaRcNodeId from = kInvalidFastStaRcNodeId;
  FastStaRcNodeId to = kInvalidFastStaRcNodeId;
  double resistance_ohm = 0.0;
  double ground_capacitance_pf = 0.0;
  double coupling_capacitance_pf = 0.0;
  double capacitance_pf = 0.0;
  double timing_coupling_factor = 0.0;
  double driver_capacitance_pf = 0.0;
};

using FastStaElmoreProfile = std::array<std::array<double, 2U>, 2U>;

using FastStaTimingPiModels = std::array<std::array<FastStaPiModel, 2U>, 2U>;

struct FastStaSignalReduction
{
  const FastStaElmoreProfile* loads = nullptr;
  const std::vector<FastStaPiModel>* profiles = nullptr;
  double lateral_cap_pf = 0.0;
  std::uint32_t profile_begin = 0U;
  std::uint32_t node_count = 0U;
  std::uint32_t edge_count = 0U;
  std::uint32_t pin_cap_count = 0U;
  std::array<unsigned char, 4U> profile_indices{};

  [[nodiscard]] auto pi(std::size_t analysis, std::size_t edge) const -> const FastStaPiModel&
  {
    return (*profiles)[profile_begin + profile_indices[analysis * 2U + edge]];
  }
};

struct FastStaSignalRc
{
  std::shared_ptr<const std::vector<FastStaRcSegment>> segment_storage;
  std::uint32_t segment_begin = 0U;
  std::uint32_t segment_count = 0U;
  const FastStaSignalReduction* reduction = nullptr;
  double wire_resistance_ohm = 0.0;
  int64_t total_wirelength_dbu = 0;
  double max_fanout = 0.0;

  [[nodiscard]] auto segments() const -> std::span<const FastStaRcSegment> { return std::span(*segment_storage).subspan(segment_begin, segment_count); }
};

static_assert(sizeof(FastStaSignalRc) <= 64U);

struct FastStaNetParasitic
{
  std::vector<FastStaRcNode> rc_nodes;
  std::vector<FastStaRcEdge> rc_edges;
  double total_cap_pf = 0.0;
  double driver_total_cap_pf = 0.0;
  bool pre_reduced_pi_elmore = false;
  bool terminals_are_slots = false;
  bool valid = false;
};

static_assert(sizeof(FastStaNetParasitic) <= 112U);

}  // namespace icts
