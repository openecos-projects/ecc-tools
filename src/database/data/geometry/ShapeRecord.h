#pragma once

#include "GeometryTypes.h"

#include <cstddef>
#include <cstdint>
#include <type_traits>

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
  uint16_t reserved_padding0 = 0;
  uint32_t owner_index = 0;
  uint64_t payload_offset = 0;
  uint32_t payload_size = 0;
  uint32_t style_class = 0;
  Rect32 bbox;
};

static_assert(std::is_standard_layout_v<ShapeRecord>);
static_assert(sizeof(ShapeRecord) == 56);
static_assert(offsetof(ShapeRecord, flags) == 16);
static_assert(offsetof(ShapeRecord, reserved_padding0) == 18);
static_assert(offsetof(ShapeRecord, owner_index) == 20);
static_assert(offsetof(ShapeRecord, payload_offset) == 24);
static_assert(offsetof(ShapeRecord, payload_size) == 32);
static_assert(offsetof(ShapeRecord, style_class) == 36);
static_assert(offsetof(ShapeRecord, bbox) == 40);

}  // namespace ecc::geometry
