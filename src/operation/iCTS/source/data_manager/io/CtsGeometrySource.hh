// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <map>

#include "Wrapper.hh"

namespace icts {

// Projections own all strings and geometry. No database storage is borrowed
// across a wrapper call, including when evaluating macro routes in parallel.
struct CtsRouteVia
{
  ClockWireVia via;
  std::size_t bottom = 0;
  bool is_default = false;
  bool one_cut = false;
};

struct CtsRoutingStack
{
  std::vector<ClockWireLayer> layers;
  std::vector<int32_t> min_width;
  std::vector<CtsRouteVia> vias;
};

struct CtsSignalBounds
{
  ClockWireRect box;
  std::size_t placed = 0;
  std::size_t total = 0;
};

// Check against the actual terminal envelope. A legal pin may extend
// beyond the cell footprint, and (0,0) is a valid offset.
inline auto CheckedClockPinOffset(Point<int> anchor, const Rect<int>& bounds) -> std::optional<Point<int>>
{
  if (bounds.get_min_x() >= bounds.get_max_x() || bounds.get_min_y() >= bounds.get_max_y() || !bounds.contains(anchor))
    return std::nullopt;
  return anchor;
}

struct CtsPinShapes
{
  ClockCellGeometry geometry;
  Point<int> anchor;
  std::vector<ClockWirePinMetal> metal;
  // Each group contains the connected rectangles of a single trunk primitive.
  std::vector<std::vector<ClockWirePinMetal>> trunk;
};

struct CtsMacroShapes
{
  std::string name;
  uint64_t instance = 0;
  uint64_t master = 0;
  int orientation = 0;
  Point<int> origin;
  int32_t left = 0;
  int32_t bottom = 0;
  int32_t right = 0;
  int32_t top = 0;
  int32_t distance = 0;
  uint32_t low_order = 0;
  uint32_t high_order = 0;
  std::map<int32_t, std::vector<ClockWireRect>> metal;
};

class CtsGeometrySource
{
 public:
  virtual ~CtsGeometrySource() = default;
  [[nodiscard]] virtual auto queryInstOrientation(const std::string& name) const -> std::optional<CellOrientation> = 0;
  [[nodiscard]] virtual auto queryClockPlacementEnvironment(bool footprints_only) const -> std::optional<CellPlacementEnvironment> = 0;
  [[nodiscard]] virtual auto queryFenceRegions() const -> std::optional<std::vector<PlacementFenceRegion>> = 0;
  [[nodiscard]] virtual auto queryCellMasterGeometry(const std::string& master_name) const -> std::optional<WrapperCellMasterGeometry> = 0;
  [[nodiscard]] virtual auto queryClockBufferGeometry(const std::string& master, const std::string& input, const std::string& output) const
      -> std::optional<WrapperClockBufferGeometry> = 0;
  [[nodiscard]] virtual auto queryPinRoutingLayers(const std::string& master, const std::string& pin) const -> std::vector<int32_t> = 0;
  [[nodiscard]] virtual auto queryDieBounds() const -> std::optional<ClockWireRect> = 0;
  [[nodiscard]] virtual auto querySignalNetNames() const -> std::vector<std::string> = 0;
  [[nodiscard]] virtual auto querySignalBounds(const std::string& name) const -> std::optional<CtsSignalBounds> = 0;
  [[nodiscard]] virtual auto queryRoutingStack() const -> CtsRoutingStack = 0;
  [[nodiscard]] virtual auto queryRoutingLayer(int index) const -> std::optional<ClockWireLayer> = 0;
  [[nodiscard]] virtual auto queryMacroObstructions(bool fixed_only) const -> std::vector<ClockWirePinMetal> = 0;
  [[nodiscard]] virtual auto queryMacroShapes() const -> std::vector<CtsMacroShapes> = 0;
  [[nodiscard]] virtual auto querySpecialNetMetal() const -> std::vector<ClockWirePinMetal> = 0;
  [[nodiscard]] virtual auto queryPlacedMetal(std::unordered_set<std::string>* movable, const std::unordered_set<std::string_view>* relevant) const
      -> std::optional<std::vector<ClockWireFixedMetal>> = 0;
  [[nodiscard]] virtual auto queryPinShapes(const std::string& instance, const std::string& master, const std::string& pin, bool local) const
      -> std::optional<CtsPinShapes> = 0;
};

}  // namespace icts
