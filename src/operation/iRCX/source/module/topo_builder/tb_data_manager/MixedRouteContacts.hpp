// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <vector>

#include "Net.hpp"
#include "RouteGeometry.hpp"

namespace ircx::mixed_route {

using route_geom::Line;
using route_geom::Track;
using SplitPoints = std::map<Track, std::set<int32_t>>;

// RECT has no DEF centerline. Use the long axis, with no end extensions.
Segment patchSegment(Patch& patch);

// A physical contact may lie away from either centerline. Split on the
// existing axes and use electrical contacts, never extra drawn metal.
std::vector<Line> collectContacts(Net& net, std::vector<Segment>& segments, SplitPoints& splits);

}  // namespace ircx::mixed_route
