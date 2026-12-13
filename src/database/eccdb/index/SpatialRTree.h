// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <boost/geometry.hpp>
#include <boost/geometry/index/rtree.hpp>

#include "common/GeometryTypes.h"

namespace eccdb::detail {

using IndexPoint = boost::geometry::model::point<int64_t, 2, boost::geometry::cs::cartesian>;
using IndexBox = boost::geometry::model::box<IndexPoint>;

inline IndexBox spatialBox(Rect box) noexcept
{
  return {{box.ll_x, box.ll_y}, {box.ur_x, box.ur_y}};
}

template <class Id>
using SpatialRTree = boost::geometry::index::rtree<std::pair<IndexBox, Id>, boost::geometry::index::quadratic<16>>;

}  // namespace eccdb::detail
