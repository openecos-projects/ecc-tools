// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include "common/PlanarGeometry.h"
#include "tech/TechIds.h"

namespace eccdb {

// One source clause. Repeated layers remain distinct and in input order.
struct LayerGeometry
{
  TechLayerId layer;
  PlanarGeometry geometry;
};

}  // namespace eccdb
