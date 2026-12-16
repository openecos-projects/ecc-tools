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
#include <functional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "FastSTATypes.hh"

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
  auto operator==(const FastStaPiModel&) const -> bool = default;
};

struct FastStaRcNode
{
  std::string name;
  double ground_cap_pf = 0.0;
  double coupling_cap_pf = 0.0;
  double wire_cap_pf = 0.0;
  double driver_wire_cap_pf = 0.0;
  // Lateral (LEF edge) share of wire_cap_pf. It is grounded in the early
  // analysis and fully Miller-coupled in the late analysis, which bounds the
  // unknown neighbor switching without fabricating neighbor geometry.
  double lateral_cap_pf = 0.0;
  double pin_cap_pf = 0.0;
  double cap_pf = 0.0;
  double driver_cap_pf = 0.0;
  double downstream_cap_pf = 0.0;
  double driver_downstream_cap_pf = 0.0;
  double elmore_delay_ns = 0.0;
  std::array<std::array<double, 2U>, 2U> elmore_delay_ns_by_timing{};
  FastStaNodeId terminal_node_id = kInvalidFastStaNodeId;
  std::vector<FastStaNodeId> terminal_node_ids;
  FastStaPoint location{};
  int routing_layer = -1;
};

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

struct FastStaNetParasitic
{
  std::vector<FastStaRcNode> rc_nodes;
  std::vector<FastStaRcEdge> rc_edges;
  std::unordered_map<std::string, FastStaRcNodeId> rc_node_id_by_name;
  FastStaRcNodeId root_rc_node_id = kInvalidFastStaRcNodeId;
  FastStaPiModel pi;
  FastStaPiModel driver_pi;
  std::array<std::array<FastStaPiModel, 2U>, 2U> pi_by_timing{};
  std::array<std::array<FastStaPiModel, 2U>, 2U> driver_pi_by_timing{};
  double ground_cap_pf = 0.0;
  double coupling_cap_pf = 0.0;
  double timing_coupling_factor = 0.0;
  double total_cap_pf = 0.0;
  double driver_total_cap_pf = 0.0;
  // Sum of the RC nodes' lateral shares added to the nominal load at late.
  // The stored load stays nominal for power; spatial cap checks use late load.
  double lateral_cap_pf = 0.0;
  bool pre_reduced_pi_elmore = false;
  bool valid = false;
  // Driver followed by ordered loads, captured when this geometry is built.
  // Scalar sizing can update node masters while retaining the existing RC.
  std::vector<std::string> terminal_cell_masters;
};

}  // namespace icts
