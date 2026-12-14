#pragma once

#include "GeometryTypes.h"

#include <cstdint>

namespace ecc::geometry {

enum class RouteStatus : uint16_t
{
  kUnknown,
  kRouted,
  kFixed,
  kCover,
  kNoShield
};
enum class SpecialShapeKind : uint16_t
{
  kNone,
  kRing,
  kPadRing,
  kBlockRing,
  kStripe,
  kFollowPin,
  kIoWire,
  kCoreWire,
  kBlockWire,
  kBlockageWire,
  kFillWire
};

constexpr uint16_t route_shape_flags(RouteStatus status, SpecialShapeKind kind, bool manual)
{
  return static_cast<uint16_t>(status) | (static_cast<uint16_t>(kind) << 3) | (manual ? 0x80 : 0);
}

struct ShapeRecord
{
  ShapeId id = 0;
  ShapeVersion version = 0;
  LayerId layer_id = 0;
  ShapeKind kind = ShapeKind::kRect;
  ShapeState state = ShapeState::kAlive;
  uint16_t flags = 0;
  uint32_t owner_index = 0;
  uint64_t payload_offset = 0;
  uint32_t payload_size = 0;
  uint32_t style_class = 0;
  Rect32 bbox;
};

}  // namespace ecc::geometry
