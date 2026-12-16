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
#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <type_traits>

#include "Direction.hpp"
#include "LayerCoord.hpp"
#include "Orientation.hpp"
#include "RTHeader.hpp"
#include "Utility.hpp"
#include "ViaMasterIdx.hpp"

namespace irt {

#if 1  // astar
enum class PANodeState
{
  kNone = 0,
  kOpen = 1,
  kClose = 2
};
#endif

class PANode : public LayerCoord
{
 public:
  static constexpr std::array<Orientation, 6> kOrientationList
      = {Orientation::kEast, Orientation::kWest, Orientation::kSouth, Orientation::kNorth, Orientation::kAbove, Orientation::kBelow};

  static_assert(static_cast<size_t>(Orientation::kEast) == 1);
  static_assert(static_cast<size_t>(Orientation::kWest) == 2);
  static_assert(static_cast<size_t>(Orientation::kSouth) == 3);
  static_assert(static_cast<size_t>(Orientation::kNorth) == 4);
  static_assert(static_cast<size_t>(Orientation::kAbove) == 5);
  static_assert(static_cast<size_t>(Orientation::kBelow) == 6);
  static constexpr size_t getOrientationIdx(Orientation orientation) { return static_cast<size_t>(orientation) - 1; }
  static constexpr uint8_t getOrientationBit(Orientation orientation) { return uint8_t{1} << getOrientationIdx(orientation); }

  PANode() = default;
  ~PANode() = default;
  void reset(int32_t x, int32_t y, int32_t layer_idx)
  {
    set_x(x);
    set_y(y);
    set_layer_idx(layer_idx);
    _neighbor_mask = 0;
    _fixed_rect_net_state.fill(kNoOrientNetIdx);
    _routed_rect_net_state.fill(kNoOrientNetIdx);
    _routed_rect_single_count.fill(0);
    _orient_violation_number_list.fill(0);
    _state = PANodeState::kNone;
    _is_target = false;
    _parent_node = nullptr;
    _parent_via_master_idx = ViaMasterIdx();
    _known_cost = 0.0;
    _estimated_cost = 0.0;
    _open_queue_idx = -1;
  }
  int32_t get_neighbor_node_num() const
  {
    static constexpr std::array<uint8_t, 64> kPopcount64 = []() {
      std::array<uint8_t, 64> table{};
      for (uint32_t mask = 0; mask < 64; ++mask) {
        table[mask] = static_cast<uint8_t>(std::popcount(mask));
      }
      return table;
    }();
    return kPopcount64[_neighbor_mask & 63U];
  }
  bool hasNeighbor(Orientation orientation) const { return (_neighbor_mask & getOrientationBit(orientation)) != 0; }
  void set_neighbor_mask(uint8_t mask) { _neighbor_mask = mask; }
  int32_t getViolationNumber(Orientation orientation) const { return _orient_violation_number_list[getOrientationIdx(orientation)]; }
  void addViolationNumber(Orientation orientation)
  {
    uint16_t& count = _orient_violation_number_list[getOrientationIdx(orientation)];
    if (count < std::numeric_limits<uint16_t>::max()) {
      ++count;
    }
  }
  bool hasViolation() const
  {
    for (uint16_t violation_number : _orient_violation_number_list) {
      if (violation_number != 0) {
        return true;
      }
    }
    return false;
  }
  double getFixedRectCost(int32_t net_idx, Orientation orientation, double fixed_rect_unit)
  {
    return getOrientNetCost(_fixed_rect_net_state, net_idx, orientation, fixed_rect_unit);
  }
  double getRoutedRectCost(int32_t net_idx, Orientation orientation, double routed_rect_unit)
  {
    return getOrientNetCost(_routed_rect_net_state, net_idx, orientation, routed_rect_unit);
  }
  double getViolationCost(Orientation orientation, double violation_unit)
  {
    double cost = 0;
    if (getViolationNumber(orientation) > 0) {
      cost = violation_unit;
    }
    return cost;
  }
  bool hasFixedRectOrient(Orientation orientation) const { return _fixed_rect_net_state[getOrientationIdx(orientation)] != kNoOrientNetIdx; }
#if 1  // astar
  // single path
  PANodeState& get_state() { return _state; }
  PANode* get_parent_node() const { return _parent_node; }
  ViaMasterIdx& get_parent_via_master_idx() { return _parent_via_master_idx; }
  double get_known_cost() const { return _known_cost; }
  double get_estimated_cost() const { return _estimated_cost; }
  bool get_is_target() const { return _is_target; }
  int32_t get_open_queue_idx() const { return _open_queue_idx; }
  void set_state(PANodeState state) { _state = state; }
  void set_parent_node(PANode* parent_node) { _parent_node = parent_node; }
  void set_parent_via_master_idx(const ViaMasterIdx& parent_via_master_idx) { _parent_via_master_idx = parent_via_master_idx; }
  void set_known_cost(const double known_cost) { _known_cost = known_cost; }
  void set_estimated_cost(const double estimated_cost) { _estimated_cost = estimated_cost; }
  void set_is_target(bool is_target) { _is_target = is_target; }
  void set_open_queue_idx(int32_t open_queue_idx) { _open_queue_idx = open_queue_idx; }
  // function
  bool isNone() { return _state == PANodeState::kNone; }
  bool isOpen() { return _state == PANodeState::kOpen; }
  bool isClose() { return _state == PANodeState::kClose; }
  double getTotalCost() { return (_known_cost + _estimated_cost); }
#endif

 private:
  friend class PABox;

  static constexpr int32_t kNoOrientNetIdx = std::numeric_limits<int32_t>::min();
  static constexpr int32_t kManyOrientNetIdx = kNoOrientNetIdx + 1;
  static double getOrientNetCost(const std::array<int32_t, 6>& orient_net_state_list, int32_t net_idx, Orientation orientation, double unit)
  {
    int32_t orient_net_state = orient_net_state_list[getOrientationIdx(orientation)];
    return (orient_net_state == kNoOrientNetIdx || orient_net_state == net_idx) ? 0 : unit;
  }

  int32_t _open_queue_idx = -1;
  PANode* _parent_node = nullptr;
  double _known_cost = 0.0;  // include curr
  double _estimated_cost = 0.0;
  std::array<int32_t, 6> _fixed_rect_net_state = {kNoOrientNetIdx, kNoOrientNetIdx, kNoOrientNetIdx, kNoOrientNetIdx, kNoOrientNetIdx, kNoOrientNetIdx};
  std::array<int32_t, 6> _routed_rect_net_state = {kNoOrientNetIdx, kNoOrientNetIdx, kNoOrientNetIdx, kNoOrientNetIdx, kNoOrientNetIdx, kNoOrientNetIdx};
  std::array<uint16_t, 6> _routed_rect_single_count{};
  std::array<uint16_t, 6> _orient_violation_number_list{};
  ViaMasterIdx _parent_via_master_idx;
  PANodeState _state = PANodeState::kNone;
  uint8_t _neighbor_mask = 0;
  bool _is_target = false;
};

static_assert(std::is_trivially_destructible_v<PANode>);
static_assert(sizeof(PANode) <= 136);

#if 1  // astar
struct CmpPANodeCost
{
  bool operator()(PANode* a, PANode* b)
  {
    if (RTUTIL.equalDoubleByError(a->getTotalCost(), b->getTotalCost(), RT_ERROR)) {
      if (RTUTIL.equalDoubleByError(a->get_estimated_cost(), b->get_estimated_cost(), RT_ERROR)) {
        return a->get_neighbor_node_num() < b->get_neighbor_node_num();
      } else {
        return a->get_estimated_cost() > b->get_estimated_cost();
      }
    } else {
      return a->getTotalCost() > b->getTotalCost();
    }
  }
};
#endif

}  // namespace irt
