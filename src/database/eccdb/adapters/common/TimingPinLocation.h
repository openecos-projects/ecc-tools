// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdint>
#include <optional>
#include <unordered_map>

#include "adapters/common/PolygonRectDecomposer.h"
#include "design/GeometryTransform.h"
#include "service/geometry/PhysicalDesignService.h"

namespace eccdb::adapters {

namespace detail {

// iDB truncates the endpoint average in local coordinates, before applying
// the orientation and translation. Averaging rounded rectangle centers or
// taking the union's center changes this anchor for asymmetric geometry.
class TimingPinAverage
{
 public:
  void add(Rect rect)
  {
    _sum_x += static_cast<int64_t>(rect.ll_x) + rect.ur_x;
    _sum_y += static_cast<int64_t>(rect.ll_y) + rect.ur_y;
    _endpoints += 2;
  }

  [[nodiscard]] std::optional<Point> location() const
  {
    if (_endpoints == 0) {
      return std::nullopt;
    }
    return Point{static_cast<int32_t>(_sum_x / _endpoints), static_cast<int32_t>(_sum_y / _endpoints)};
  }

 private:
  int64_t _sum_x = 0;
  int64_t _sum_y = 0;
  int64_t _endpoints = 0;
};

}  // namespace detail

// LEF includes all PORT rectangles and the rectangle cover of each polygon.
// A VIA placement contributes no rectangle endpoints.
template <class Visitor>
void forEachMasterPinRectangle(const PhysicalDesignService& physical, LibraryMasterTermId term, Visitor&& visit)
{
  const PhysicalGeometryVisitor visitor{.rectangle = [&](const PhysicalLayerRect& shape) { visit(shape.rectangle); },
                                        .polygon =
                                            [&](const PhysicalLayerPolygon& shape) {
                                              for (const auto rect : decomposePolygonToRectangles(shape.points)) {
                                                visit(rect);
                                              }
                                            }};
  for (const auto port : physical.masterPorts(term)) {
    physical.forEachMasterPinGeometry(port, visitor);
  }
}

[[nodiscard]] inline std::optional<Point> timingMasterPinLocation(const PhysicalDesignService& physical, LibraryMasterTermId term)
{
  detail::TimingPinAverage average;
  forEachMasterPinRectangle(physical, term, [&](Rect rect) { average.add(rect); });
  return average.location();
}

// Shared cells have identical local anchors. Use one cache per projection.
class MasterPinAnchors
{
 public:
  explicit MasterPinAnchors(const PhysicalDesignService& physical) : _physical(physical) {}

  [[nodiscard]] std::optional<Point> get(LibraryMasterTermId term)
  {
    const auto [it, inserted] = _anchors.try_emplace(term.packed());
    if (inserted) {
      it->second = timingMasterPinLocation(_physical, term);
    }
    return it->second;
  }

 private:
  const PhysicalDesignService& _physical;
  std::unordered_map<uint64_t, std::optional<Point>> _anchors;
};

// DEF + PORT uses the first port's placement origin. With legacy top-level
// LAYER clauses the average is relative to the pin origin instead. Preserve
// each consumer's existing geometry fallback for unplaced or shapeless pins.
[[nodiscard]] inline std::optional<Point> timingBlockPinLocation(const PhysicalDesignService& physical, DesignBlockTermId term)
{
  const auto pins = physical.blockPins(term);
  if (pins.empty()) {
    return std::nullopt;
  }
  const auto& pin = physical.blockPin(pins.front());
  if (!(pin.flags & DesignBlockPinFlag::kHasPlacement) || pin.placement_status == DesignPlacementStatus::kUnplaced) {
    return std::nullopt;
  }
  if (pin.flags & DesignBlockPinFlag::kExplicit) {
    return pin.origin;
  }
  detail::TimingPinAverage average;
  for (const auto& rect : pin.rectangles) {
    average.add(rect.rectangle);
  }
  if (const auto local = average.location()) {
    return placeOrientedPoint(*local, pin.origin, pin.orientation);
  }
  return std::nullopt;
}

}  // namespace eccdb::adapters
