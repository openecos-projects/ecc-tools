// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <span>
#include <vector>

#include "Net.hpp"
#include "TopoEdge.hpp"
#include "TopoNode.hpp"

namespace ircx {

// Reconstruct one unambiguous off-axis connection through the rectangular pin
// metal and its via enclosure. The edge endpoints are local indices into nodes.
std::vector<Segment> buildOffsetPinViaConnections(Net& net, std::span<TopoNode> nodes, std::span<const TopoEdge> edges);

}  // namespace ircx
