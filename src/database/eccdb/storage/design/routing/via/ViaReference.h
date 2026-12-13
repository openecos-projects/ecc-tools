// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include "design/DesignRegistry.h"
#include "design/routing/via/ViaComponents.h"
#include "tech/TechRegistry.h"
#include "tech/via_master/model/ViaMasterComponents.h"

namespace eccdb::detail {

[[nodiscard]] inline bool containsVia(const TechRegistry::registry_type& registry, TechViaMasterId via)
{
  return via && registry.valid(via.entity()) && registry.all_of<TechViaMaster>(via.entity());
}

[[nodiscard]] inline bool containsVia(const DesignRegistry::registry_type& registry, DesignViaId via)
{
  return via && registry.valid(via.entity()) && registry.all_of<DesignVia>(via.entity());
}

[[nodiscard]] inline bool hasValidViaReference(const DesignRegistry::registry_type& design,
                                               const TechRegistry::registry_type& tech,
                                               TechViaMasterId tech_via, DesignViaId design_via)
{
  return tech_via ? !design_via && containsVia(tech, tech_via) : containsVia(design, design_via);
}

}  // namespace eccdb::detail
