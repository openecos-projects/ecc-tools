// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <set>

#include "design/netlist/model/NetlistComponents.h"
#include "routing/RoutingService.h"

namespace eccdb {

enum class RouteEditKind
{
  kAddWire,
  kMoveWire,
  kResizeWire,
  kRemoveWire,
  kAddVia,
  kMoveVia,
  kRemoveVia,
  kSetStatus
};

struct RouteEditOperation
{
  RouteEditKind kind;
  bool special;
  std::string net;
  std::string layer;
  std::optional<ShapeHandle> shape_id;
  std::optional<Rect> bbox;
  std::optional<DesignSignalUse> net_use;
  std::optional<DesignWireStatus> status;
  std::string shape;
  std::vector<Point> points;
  std::optional<int32_t> width;
  std::optional<Rect> new_bbox;
  std::optional<Point> delta;
  std::optional<Point> at;
  std::string via_master;
  std::string from_layer;
  std::string to_layer;
  uint32_t rows = 1;
  uint32_t cols = 1;
};

struct RouteEditResult
{
  size_t applied_count = 0;
  std::set<std::string> modified_nets;
  std::set<std::string> modified_special_nets;
};

class RouteEditService
{
 public:
  explicit RouteEditService(DatabaseContext& context) : _context(context) {}
  // Handles identify compact primitives in one snapshot. Requery after edits or DEF import.
  [[nodiscard]] std::vector<ShapeHandle> shapes(bool special, std::string_view net) const;
  // Ordered DBU edits on a private worker. The caller MUST discard the worker on
  // any exception. Only the final geometry is checked for shorts and opens.
  [[nodiscard]] RouteEditResult apply(std::span<const RouteEditOperation> operations);

 private:
  DatabaseContext& _context;
};
}  // namespace eccdb
