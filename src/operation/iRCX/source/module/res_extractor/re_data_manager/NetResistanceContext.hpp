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
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <cstdint>
#include <span>
#include <unordered_map>
#include <vector>

#include "Database.hpp"
#include "TopoEdge.hpp"

namespace ircx {

struct WireEndpointFlags
{
  bool has_perp_wire = false;
  bool is_terminal = false;
  bool has_via_landing = false;
};

struct WireEndpoints
{
  WireEndpointFlags start;
  WireEndpointFlags end;
};

// Precomputes per-net standard-cell pin rectangles, node topological degrees,
// orientation counts, and routed via landings used during wire resistance extraction.
class NetResistanceContext
{
 public:
  NetResistanceContext(Database& database, int32_t net_idx, std::span<TopoEdge> edges);

  std::span<const GTLRectInt> stdcellPinsOnLayer(int32_t layer_idx) const;
  WireEndpoints wireEndpoints(const TopoEdge& edge) const;

 private:
  bool hasLongitudinalViaPad(int32_t node_idx, int32_t layer_idx, bool is_horizontal, int32_t width_dbu) const;
  uint16_t orientCounts(int32_t node_idx, int32_t layer_idx) const;

  TopoPool& _topo_pool;
  std::vector<Via>* _net_vias = nullptr;
  std::unordered_map<int32_t, std::vector<GTLRectInt>> _stdcell_pins_by_layer;
  std::unordered_map<uint64_t, uint16_t> _node_layer_orient_counts;
  std::unordered_map<int32_t, uint8_t> _node_has_via;
  std::unordered_map<int32_t, int32_t> _node_total_degree;
};

}  // namespace ircx
