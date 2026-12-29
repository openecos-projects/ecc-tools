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
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <cstdint>
#include <utility>
#include <vector>

#include "FPHeader.hpp"
#include "PGLayerPair.hpp"
#include "PGRing.hpp"
#include "PlanarCoord.hpp"
#include "PlanarRect.hpp"

namespace ifp {

struct PGConnectivity
{
  explicit PGConnectivity(int32_t segment_num) : _parent_list(segment_num), _size_list(segment_num, 1)
  {
    for (int32_t idx = 0; idx < segment_num; idx++) {
      _parent_list[idx] = idx;
    }
  }
  ~PGConnectivity() = default;

  int32_t getRoot(int32_t idx)
  {
    while (_parent_list[idx] != idx) {
      _parent_list[idx] = _parent_list[_parent_list[idx]];
      idx = _parent_list[idx];
    }
    return idx;
  }

  void connect(int32_t first, int32_t second)
  {
    first = getRoot(first);
    second = getRoot(second);
    if (first == second) {
      return;
    }
    if (_size_list[first] < _size_list[second]) {
      std::swap(first, second);
    }
    _parent_list[second] = first;
    _size_list[first] += _size_list[second];
  }

 private:
  std::vector<int32_t> _parent_list;
  std::vector<int32_t> _size_list;
};

enum class RingSide
{
  kBottom,
  kTop,
  kLeft,
  kRight
};

struct ResolvedRingBar
{
  int32_t group_idx = -1;
  int32_t ring_idx = -1;  // Concentric index: 0 = innermost.
  int32_t net_idx = -1;
  std::string net_name;
  std::string layer_name;
  RingSide side = RingSide::kBottom;
  int32_t width = 0;
  PlanarCoord start;
  PlanarCoord end;
  PlanarRect rect;

  bool is_horizontal() const { return side == RingSide::kBottom || side == RingSide::kTop; }
  bool is_vertical() const { return side == RingSide::kLeft || side == RingSide::kRight; }
};

struct ResolvedRingCorner
{
  int32_t group_idx = -1;
  int32_t ring_idx = -1;
  int32_t net_idx = -1;
  std::string net_name;
  std::string bottom_layer;
  std::string top_layer;
  PlanarRect bottom_rect;
  PlanarRect top_rect;
  PlanarRect overlap;
  std::string corner_label;  // "BL", "BR", "TL", "TR"
};

struct ResolvedRingGroup
{
  int32_t group_idx = -1;
  std::string name;
  bool single_layer = false;
  bool extend_to_boundary = false;
  PGRingOffsetMode offset_mode = PGRingOffsetMode::kCore;
  std::string horiz_layer;
  std::string vert_layer;
  int32_t horiz_width = 0;
  int32_t horiz_spacing = 0;
  int32_t vert_width = 0;
  int32_t vert_spacing = 0;
  PlanarRect inner_outline;
  PlanarRect outer_outline;
  std::vector<std::string> nets;
  std::vector<int32_t> net_indices;
  std::vector<ResolvedRingBar> bars;
  std::vector<ResolvedRingCorner> corners;
};

struct DedicatedPGConnection
{
  int32_t net_idx = -1;
  std::string net_name;
  std::string pad_instance;
  std::string pad_pin;
  std::string macro_instance;
  std::string macro_pin;
};

class PGModel
{
 public:
  PGModel() = default;
  ~PGModel() = default;
  // getter
  std::string& get_default_power_net_name() { return _default_power_net_name; }
  std::string& get_default_ground_net_name() { return _default_ground_net_name; }
  std::set<std::string>& get_via_key_set() { return _via_key_set; }
  PGLayerPair& get_power_layer_pair() { return _power_layer_pair; }
  std::map<std::string, std::set<std::pair<int32_t, int32_t>>>& get_power_net_coord_map() { return _power_net_coord_map; }
  std::map<std::string, std::string>& get_power_net_source_layer_map() { return _power_net_source_layer_map; }
  std::vector<DedicatedPGConnection>& get_dedicated_pg_connections() { return _dedicated_pg_connections; }
  std::vector<ResolvedRingGroup>& get_ring_groups() { return _ring_groups; }
  std::map<std::string, int32_t>& get_ring_name_to_idx_map() { return _ring_name_to_idx_map; }

  // const getter
  const std::string& get_default_power_net_name() const { return _default_power_net_name; }
  const std::string& get_default_ground_net_name() const { return _default_ground_net_name; }
  const std::set<std::string>& get_via_key_set() const { return _via_key_set; }
  const PGLayerPair& get_power_layer_pair() const { return _power_layer_pair; }
  const std::map<std::string, std::set<std::pair<int32_t, int32_t>>>& get_power_net_coord_map() const { return _power_net_coord_map; }
  const std::map<std::string, std::string>& get_power_net_source_layer_map() const { return _power_net_source_layer_map; }
  const std::vector<DedicatedPGConnection>& get_dedicated_pg_connections() const { return _dedicated_pg_connections; }
  const std::vector<ResolvedRingGroup>& get_ring_groups() const { return _ring_groups; }
  const std::map<std::string, int32_t>& get_ring_name_to_idx_map() const { return _ring_name_to_idx_map; }
  int32_t resolveRingGroupIdx(const std::string& requested_name) const
  {
    if (_ring_groups.empty()) {
      return -1;
    }
    if (requested_name.empty()) {
      return _ring_groups.size() == 1 ? 0 : -1;
    }
    const auto it = _ring_name_to_idx_map.find(requested_name);
    return it == _ring_name_to_idx_map.end() ? -1 : it->second;
  }
  bool isDedicatedPGNet(int32_t net_idx) const { return _dedicated_pg_net_indices.contains(net_idx); }
  void addDedicatedPGConnection(DedicatedPGConnection connection)
  {
    _dedicated_pg_net_indices.insert(connection.net_idx);
    _dedicated_pg_connections.push_back(std::move(connection));
  }
  void clearDedicatedPGConnections()
  {
    _dedicated_pg_connections.clear();
    _dedicated_pg_net_indices.clear();
  }

  // setter
  void set_default_power_net_name(std::string default_power_net_name) { _default_power_net_name = default_power_net_name; }
  void set_default_ground_net_name(std::string default_ground_net_name) { _default_ground_net_name = default_ground_net_name; }

  // function

 private:
  std::string _default_power_net_name;
  std::string _default_ground_net_name;
  std::set<std::string> _via_key_set;
  PGLayerPair _power_layer_pair;
  std::map<std::string, std::set<std::pair<int32_t, int32_t>>> _power_net_coord_map;
  std::map<std::string, std::string> _power_net_source_layer_map;
  std::vector<DedicatedPGConnection> _dedicated_pg_connections;
  std::set<int32_t> _dedicated_pg_net_indices;
  std::vector<ResolvedRingGroup> _ring_groups;
  std::map<std::string, int32_t> _ring_name_to_idx_map;
};

}  // namespace ifp
