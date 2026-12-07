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

#include "DRNodeNetCountState.hpp"
#include "DRNodeNetState.hpp"
#include "Direction.hpp"
#include "LayerCoord.hpp"
#include "Orientation.hpp"
#include "RTHeader.hpp"
#include "Utility.hpp"
#include "ViaMasterIdx.hpp"

namespace irt {

#if 1  // astar
enum class DRNodeState : uint8_t
{
  kNone = 0,
  kOpen = 1,
  kClose = 2
};
#endif

class DRNode : public LayerCoord
{
 public:
  using OrientNetList = DRNodeNetState::OrientNetList;

  static constexpr std::array<Orientation, 6> kOrientationList
      = {Orientation::kEast, Orientation::kWest, Orientation::kSouth, Orientation::kNorth, Orientation::kAbove, Orientation::kBelow};

  DRNode() = default;
  ~DRNode() = default;
  // getter
  int32_t get_neighbor_node_num() const { return _neighbor_node_num; }
  OrientNetList get_orient_fixed_rect_list() const { return _fixed_rect_net_state.getOrientNetList(); }
  OrientNetList get_orient_routed_rect_list() const { return _routed_rect_net_state.getOrientNetList(); }
  uint8_t get_direction_mask() const { return _direction_mask; }
  int16_t get_local_gcell_x() const { return _local_gcell_x; }
  int16_t get_local_gcell_y() const { return _local_gcell_y; }
  void set_local_gcell(int16_t local_gcell_x, int16_t local_gcell_y)
  {
    _local_gcell_x = local_gcell_x;
    _local_gcell_y = local_gcell_y;
  }
  // function
  static bool isNeighborOrientation(Orientation orientation) { return Orientation::kEast <= orientation && orientation <= Orientation::kBelow; }
  DRNode* getNeighborNode(Orientation orientation) const
  {
    return isNeighborOrientation(orientation) ? _neighbor_node_list[getOrientationIdx(orientation)] : nullptr;
  }
  void setNeighborNode(Orientation orientation, DRNode* neighbor_node)
  {
    if (!isNeighborOrientation(orientation)) {
      RTLOG.error(Loc::current(), "The neighbor orientation is invalid!");
      return;
    }
    DRNode*& curr_neighbor_node = _neighbor_node_list[getOrientationIdx(orientation)];
    if (curr_neighbor_node == nullptr && neighbor_node != nullptr) {
      _neighbor_node_num++;
    } else if (curr_neighbor_node != nullptr && neighbor_node == nullptr) {
      _neighbor_node_num--;
    }
    curr_neighbor_node = neighbor_node;
  }
  bool hasNeighborNode(Orientation orientation) const { return getNeighborNode(orientation) != nullptr; }
  void addFixedRectNet(Orientation orientation, int32_t net_idx) { _fixed_rect_net_state.addNet(orientation, net_idx); }
  void addRoutedRectNet(Orientation orientation, int32_t net_idx) { _routed_rect_net_state.addNet(orientation, net_idx); }
  void delFixedRectNet(Orientation orientation, int32_t net_idx) { _fixed_rect_net_state.delNet(orientation, net_idx); }
  void delRoutedRectNet(Orientation orientation, int32_t net_idx) { _routed_rect_net_state.delNet(orientation, net_idx); }
  bool hasFixedRectOrient(Orientation orientation) const { return _fixed_rect_net_state.hasNet(orientation); }
  double getFixedRectCost(int32_t net_idx, Orientation orientation, double fixed_rect_unit)
  {
    return _fixed_rect_net_state.getCost(net_idx, orientation, fixed_rect_unit);
  }
  double getRoutedRectCost(int32_t net_idx, Orientation orientation, double routed_rect_unit)
  {
    return _routed_rect_net_state.getCost(net_idx, orientation, routed_rect_unit);
  }
  double getViolationCost(Orientation orientation, double violation_unit)
  {
    constexpr int32_t kMaxViolationAccum = 6;
    const int32_t count = getViolationNumber(orientation);
    return count > 0 ? std::min(count, kMaxViolationAccum) * (0.25 * violation_unit) : 0.0;
  }
  int32_t getViolationNumber(Orientation orientation) const
  {
    return isNeighborOrientation(orientation) ? _violation_number_list[getOrientationIdx(orientation)] : 0;
  }
  void addViolationNumber(Orientation orientation)
  {
    if (isNeighborOrientation(orientation)) {
      _violation_number_list[getOrientationIdx(orientation)]++;
    }
  }
  bool hasViolation() const
  {
    for (int32_t violation_number : _violation_number_list) {
      if (violation_number > 0) {
        return true;
      }
    }
    return false;
  }
#if 1  // astar
  // single task
  static uint8_t getDirectionMask(Direction direction) { return static_cast<uint8_t>(1U << static_cast<uint8_t>(direction)); }
  void setOnTrack(Direction direction) { _on_track_direction_mask |= getDirectionMask(direction); }
  bool isOnTrack(Direction direction) const { return (_on_track_direction_mask & getDirectionMask(direction)) != 0; }
  void setDirectionSet(const std::set<Direction>& direction_set)
  {
    _direction_mask = 0;
    for (Direction direction : direction_set) {
      addDirection(direction);
    }
  }
  void addDirection(Direction direction) { _direction_mask |= getDirectionMask(direction); }
  bool hasDirection(Direction direction) const { return (_direction_mask & getDirectionMask(direction)) != 0; }
  bool hasDirection() const { return _direction_mask != 0; }
  void clearDirection() { _direction_mask = 0; }
  // single path
  DRNodeState& get_state() { return _state; }
  DRNode* get_parent_node() const { return _parent_node; }
  ViaMasterIdx& get_parent_via_master_idx() { return _parent_via_master_idx; }
  double get_known_cost() const { return _known_cost; }
  double get_estimated_cost() const { return _estimated_cost; }
  int32_t get_open_queue_idx() const { return _open_queue_idx; }
  void set_state(DRNodeState state) { _state = state; }
  void set_parent_node(DRNode* parent_node) { _parent_node = parent_node; }
  void set_parent_via_master_idx(const ViaMasterIdx& parent_via_master_idx) { _parent_via_master_idx = parent_via_master_idx; }
  void set_known_cost(const double known_cost) { _known_cost = known_cost; }
  void set_estimated_cost(const double estimated_cost) { _estimated_cost = estimated_cost; }
  void set_open_queue_idx(int32_t open_queue_idx) { _open_queue_idx = open_queue_idx; }
  // function
  bool isNone() { return _state == DRNodeState::kNone; }
  bool isOpen() { return _state == DRNodeState::kOpen; }
  bool isClose() { return _state == DRNodeState::kClose; }
  double getTotalCost() { return (_known_cost + _estimated_cost); }
#endif

 private:
  static constexpr size_t getOrientationIdx(Orientation orientation) { return static_cast<size_t>(orientation) - 1; }

#if 1  // astar
  DRNodeState _state = DRNodeState::kNone;
  uint8_t _direction_mask = 0;
  uint8_t _on_track_direction_mask = 0;
#endif
  uint8_t _neighbor_node_num = 0;
  int16_t _local_gcell_x = 0;
  int16_t _local_gcell_y = 0;
#if 1  // astar
  int32_t _open_queue_idx = -1;
  DRNode* _parent_node = nullptr;
  ViaMasterIdx _parent_via_master_idx;
  double _known_cost = 0.0;  // include curr
  double _estimated_cost = 0.0;
#endif
  std::array<DRNode*, 6> _neighbor_node_list{};
  // obstacle & pin_shape state
  DRNodeNetState _fixed_rect_net_state;
  // net_result state
  DRNodeNetCountState _routed_rect_net_state;
  // violation
  std::array<int32_t, 6> _violation_number_list{};
};

#if 1  // astar
#endif

}  // namespace irt
