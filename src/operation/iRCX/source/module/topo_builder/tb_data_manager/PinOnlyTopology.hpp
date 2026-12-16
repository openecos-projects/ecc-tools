// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the License at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <functional>
#include <vector>

#include "Database.hpp"
#include "Net.hpp"
#include "TopoEdge.hpp"
#include "TopoNode.hpp"
#include "Via.hpp"

namespace ircx {

struct PinOnlyNodeCallbacks
{
  std::function<int32_t(int32_t layer_idx, const GTLPointInt& point)> ensure_node;
  std::function<void(int32_t node_idx)> reset_shape;
  std::function<void(int32_t node_idx, const GTLRectInt& shape)> merge_shape;
};

// On unrouted (pin-only) nets, pin metal and LEF PORT cuts form the conductor.
// Keep this synthesis local so routed nets never acquire secondary cell paths.
void appendPinOnlyNetGeometry(Database& database, Net& net, const PinOnlyNodeCallbacks& callbacks,
                              std::vector<TopoEdge>& edges, std::vector<Via>& pin_vias);

}  // namespace ircx
