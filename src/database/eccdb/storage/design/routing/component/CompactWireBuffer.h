// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <optional>
#include <type_traits>

#include <entt/container/dense_map.hpp>

#include "design/routing/view/RoutingViewTypes.h"

namespace eccdb {

enum class RoutePrimitiveKind : uint8_t { kSegment, kVia, kPatch, kPoint };

namespace CompactRouteFlag {
inline constexpr uint16_t kHasColdPath = 1u << 4;
inline constexpr uint16_t kDeleted = 1u << 5;
inline constexpr uint16_t kSameSource = 1u << 6;
inline constexpr uint16_t kTaper = 1u << 7;
inline constexpr uint16_t kNoCold = UINT16_MAX;
inline constexpr uint16_t kOverflowCold = UINT16_MAX - 1;
}  // namespace CompactRouteFlag

struct alignas(4) CompactRouteSegment
{
  enum : uint16_t { kHasBeginExt = 1u, kHasEndExt = 2u, kVirtual = 4u, kVirtualEnd = 8u };
  TechRoutingLayerId layer;
  int32_t x0, y0, x1, y1;
  uint16_t flags = 0;
  uint16_t cold_index = CompactRouteFlag::kNoCold;
};

struct alignas(4) CompactRouteVia
{
  enum : uint8_t { kHasArray = 1u, kHasMask = 2u, kHasExtension = 4u, kVirtual = 8u };
  static constexpr uint32_t kDesignVia = 1u << 31;
  TechRoutingLayerId layer;
  TechRoutingLayerId exit_layer;
  int32_t x, y;
  uint32_t via_def_packed;
  uint8_t orient;
  uint8_t flags = 0;
  uint16_t cold_index = CompactRouteFlag::kNoCold;
};

struct alignas(4) CompactRoutePatch
{
  TechRoutingLayerId layer;
  Rect rect;
  uint16_t flags = 0;
  uint16_t cold_index = CompactRouteFlag::kNoCold;
};

static_assert(sizeof(CompactRouteSegment) == 24 && std::is_trivially_copyable_v<CompactRouteSegment>);
static_assert(sizeof(CompactRouteVia) == 24 && std::is_trivially_copyable_v<CompactRouteVia>);
static_assert(sizeof(CompactRoutePatch) == 24 && std::is_trivially_copyable_v<CompactRoutePatch>);

struct CompactRouteExtra
{
  uint32_t path_flags = 0;
  std::optional<DesignWirePathExtra> attributes;
  int32_t begin_extension = 0;
  int32_t end_extension = 0;
  DesignWirePoint patch_anchor;
  uint64_t full_via_id = 0;
  uint32_t via_flags = 0;
  uint32_t top_mask = 0;
  uint32_t cut_mask = 0;
  uint32_t bottom_mask = 0;
  uint32_t rows = 1;
  uint32_t columns = 1;
  int32_t step_x = 0;
  int32_t step_y = 0;
};

struct CompactRouteSourceOverride
{
  uint32_t order_index;
  uint32_t source_path;
};

struct CompactWireColdData
{
  std::vector<CompactRouteExtra> extras;
  entt::dense_map<uint32_t, CompactRouteExtra> overflow_extras;
  std::vector<CompactRouteSourceOverride> source_overrides;
  std::vector<TechRoutingLayerId> point_layers;
  // Order slots are stable handle locations. A permutation is needed only
  // when the editor explicitly changes traversal order.
  std::vector<uint32_t> permutation;
};

[[nodiscard]] constexpr uint32_t wireOrder(RoutePrimitiveKind kind, uint32_t typed_index) noexcept
{
  return (static_cast<uint32_t>(kind) << 30) | typed_index;
}

[[nodiscard]] constexpr RoutePrimitiveKind wireOrderKind(uint32_t entry) noexcept
{
  return static_cast<RoutePrimitiveKind>(entry >> 30);
}

[[nodiscard]] constexpr uint32_t wireTypedIndex(uint32_t entry) noexcept
{
  return entry & ((1u << 30) - 1);
}

}  // namespace eccdb
