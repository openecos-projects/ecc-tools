// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <unordered_map>

#include "routing/RouteContacts.h"
#include "routing/RouteEditService.h"

namespace eccdb::route_edit {

struct Change
{
  DesignNetId net;
  std::vector<route_contacts::Footprint> before;
  ShapeHandle after;
};

using Changes = std::unordered_map<uint64_t, Change>;
void validate(const PhysicalDesignService& physical, const Changes& changes);
TechRoutingLayerId routingLayer(const PhysicalDesignService& physical, std::string_view name);
std::vector<DesignRouteShape> vias(DatabaseContext& context, const RouteEditOperation& op);

}  // namespace eccdb::route_edit
