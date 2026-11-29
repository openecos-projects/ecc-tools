// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <string>

namespace eccdb {
class PhysicalDesignService;
}

namespace ista {
class Network;

void readEccdbHierarchy(Network& network, const eccdb::PhysicalDesignService& physical, const std::string& file);
}  // namespace ista
