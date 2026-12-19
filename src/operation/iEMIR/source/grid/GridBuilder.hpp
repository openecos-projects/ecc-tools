// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <vector>

#include "Design.hpp"
#include "PowerGrid.hpp"
#include "PowerSources.hpp"
#include "Technology.hpp"

namespace iemir {

PowerGrid buildPowerGrid(const Design& design, const Technology& technology, const std::vector<PowerSource>& sources,
                         double temperature_c);

void connectDeviceLayerPins(const PhysicalNet& phys_net, NetGrid& net_grid);

}  // namespace iemir
