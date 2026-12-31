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
#include <vector>

#include "Database.hpp"
#include "Net.hpp"
#include "NetNodeRegistry.hpp"
#include "RoutePreprocessor.hpp"
#include "TopoEdge.hpp"
#include "Via.hpp"

namespace ircx {

// On unrouted (pin-only) nets, pin metal and LEF PORT cuts form the conductor.
// Keep this synthesis local so routed nets never acquire secondary cell paths.
void appendPinOnlyNetGeometry(Database& database, Net& net, NetNodeRegistry& nodes,
                              std::vector<TopoEdge>& edges, std::vector<Via>& pin_vias);

// Guarantees every logical pin of a net has a topology node (handling overlapping
// pins, unrouted branches of partially-routed nets, and geometry-free/abstract
// pins).
void ensureAllPinsRepresented(Database& database, Net& net, NetNodeRegistry& nodes, std::vector<TopoNode>& node_list,
                              std::vector<TopoEdge>& edges, std::vector<Via>& pin_vias,
                              std::set<EndpointPair>& contact_endpoints);

// Connects physically touching/overlapping same-layer pin shapes or pin-to-wire
// contacts when pin components remain disconnected after route/via assembly.
// Returns true if >= 2 logical pins remain in distinct electrical components.
bool connectTouchingAndCheckOpenPins(Database& database, Net& net, std::vector<TopoNode>& node_list,
                                     std::vector<TopoEdge>& edges, std::set<EndpointPair>& contact_endpoints);

}  // namespace ircx
