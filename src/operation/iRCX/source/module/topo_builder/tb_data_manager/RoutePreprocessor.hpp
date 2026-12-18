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

#include <set>
#include <utility>
#include <vector>

#include "MixedRouteContacts.hpp"
#include "Net.hpp"
#include "Segment.hpp"
#include "TopoEdge.hpp"
#include "TopoNode.hpp"

namespace ircx {

using EndpointPair = std::pair<int32_t, int32_t>;

// Split route segments at interior via junctions and collect mixed-route contacts.
std::vector<Segment> splitRoutes(Net& net, std::vector<mixed_route::Line>& contacts);

// Merge full-length parallel side-contacting wire edges and insert contact edges
// preserving original pin/via endpoints.
std::set<EndpointPair> mergeParallelRoutes(std::vector<TopoEdge>& edges, std::vector<TopoNode>& nodes);

}  // namespace ircx
