// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <span>
#include <vector>

#include "Net.hpp"
#include "TopoEdge.hpp"
#include "TopoNode.hpp"

namespace ircx {

// Recover conducting bridges between adjacent via enclosures on the same track
// when no explicit wire segment covers the shared enclosure metal.
std::vector<Segment> buildViaEnclosureConnections(Net& net);

// Recover aligned constant-width metal between an existing pin terminal and
// a via center when the placed pin rectangle meets the via enclosure.
std::vector<Segment> buildPinToViaConnections(Net& net, std::span<TopoNode> nodes, std::span<const TopoEdge> wires);

}  // namespace ircx
