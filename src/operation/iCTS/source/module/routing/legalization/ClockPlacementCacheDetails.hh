// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <boost/geometry.hpp>
#include <boost/geometry/index/rtree.hpp>
#include <optional>
#include <ranges>

#include "ClockCellPlacement.hh"

namespace icts {

struct ClockPlacementCache::PlacementIndex
{
  using IndexPoint = boost::geometry::model::point<int, 2U, boost::geometry::cs::cartesian>;
  using Box = boost::geometry::model::box<IndexPoint>;
  using Entry = std::pair<Box, const PlacementInstance*>;
  boost::geometry::index::rtree<Entry, boost::geometry::index::quadratic<16U>> boxes;

  static auto box(const Rect<int>& rect) -> Box { return {{rect.get_min_x(), rect.get_min_y()}, {rect.get_max_x(), rect.get_max_y()}}; }

  explicit PlacementIndex(std::span<const PlacementInstance> instances)
  {
    auto entries = instances | std::views::transform([](const auto& inst) { return Entry{box(inst.bounds), &inst}; });
    boxes = decltype(boxes)(entries.begin(), entries.end());
  }
};

struct ClockPlacementCache::GeneratedPlacement
{
  const Design* design = nullptr;
  std::vector<PlacementInstance> instances;
  std::optional<PlacementIndex> index;
  ClockCellPlacementStatus status;
};

}  // namespace icts
