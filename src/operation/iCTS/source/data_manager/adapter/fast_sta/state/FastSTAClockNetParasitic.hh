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
  // The lateral share of wire capacitance is grounded early and
  // fully Miller-coupled late.
  double lateral_cap_pf = 0.0;
  double pin_cap_pf = 0.0;
  FastStaNodeId terminal_node_id = kInvalidFastStaNodeId;
  FastStaPoint location{};

  FastStaRcNode() = default;

  FastStaRcNode(double wire_cap, FastStaNodeId terminal) : wire_cap_pf(wire_cap), terminal_node_id(terminal) {}

  [[nodiscard]] auto details() const -> const Details&
  {
    static const Details empty{};
    return _details ? *_details : empty;
  }

  auto editDetails() -> Details&
  {
    if (!_details) {
      _details = std::make_shared<Details>();
    } else if (!_details.unique()) {
      _details = std::make_shared<Details>(*_details);
    }
    return *_details;
  }

 private:
  std::shared_ptr<Details> _details;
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
  // Sum of the RC nodes' lateral shares added to the nominal load at late.
  // The stored load stays nominal for power; spatial cap checks use late load.
  double lateral_cap_pf = 0.0;
  FastStaPiModel pi;
  bool pre_reduced_pi_elmore = false;
  bool terminals_are_slots = false;
  bool valid = false;

  auto rootRcNodeId() const -> FastStaRcNodeId { return _root == kInvalidRoot ? kInvalidFastStaRcNodeId : _root; }
  void setRootRcNodeId(FastStaRcNodeId id)
  {
    if (id != kInvalidFastStaRcNodeId && id >= kInvalidRoot) {
      throw std::length_error("FastSTA RC tree has too many nodes");
    }
    _root = id == kInvalidFastStaRcNodeId ? kInvalidRoot : static_cast<std::uint32_t>(id);
  }

  auto driverPiByTiming() const -> const FastStaTimingPiModels&
  {
    static const FastStaTimingPiModels empty{};
    return _details ? _details->driver_pi_by_timing : empty;
  }
  auto editDriverPiByTiming() -> FastStaTimingPiModels& { return editDetails().driver_pi_by_timing; }

  auto terminalCellMasters() const -> const std::vector<std::string>&
  {
    static const std::vector<std::string> empty;
    return _details ? _details->terminal_cell_masters : empty;
  }
  auto editTerminalCellMasters() -> std::vector<std::string>& { return editDetails().terminal_cell_masters; }
  void resetReduction() { _details.reset(); }

 private:
  static constexpr auto kInvalidRoot = std::numeric_limits<std::uint32_t>::max();
  struct Details
  {
    FastStaTimingPiModels driver_pi_by_timing{};
    // Driver followed by ordered loads as recorded when the geometry was built.
    std::vector<std::string> terminal_cell_masters;
  };
  auto editDetails() -> Details&
  {
    if (!_details) {
      _details = std::make_shared<Details>();
    } else if (!_details.unique()) {
      _details = std::make_shared<Details>(*_details);
    }
    return *_details;
  }
  std::uint32_t _root = kInvalidRoot;
  std::shared_ptr<Details> _details;
};

static_assert(sizeof(FastStaNetParasitic) <= 112U);

}  // namespace icts
