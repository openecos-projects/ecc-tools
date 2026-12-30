// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <optional>
#include <string_view>
#include <type_traits>
#include <variant>

#include "design/routing/component/RoutingComponents.h"

namespace eccdb {

// Tracks DEF Path grouping while the caller iterates one immutable Wire.
class DefPathState
{
 public:
  struct Step
  {
    DesignWirePoint start;
    std::optional<DesignWirePoint> previous;
  };

  [[nodiscard]] Step advance(const DesignRouteShape& shape, const DesignRouteShapeAttributes* attributes)
  {
    const auto start = std::visit([](const auto& geometry) {
      using Geometry = std::remove_cvref_t<decltype(geometry)>;
      if constexpr (std::is_same_v<Geometry, DesignRouteSegment>) return geometry.begin;
      else if constexpr (std::is_same_v<Geometry, DesignRouteVia>) return geometry.origin;
      else if constexpr (std::is_same_v<Geometry, DesignRoutePatch>) return geometry.anchor;
      else return geometry.point;
    }, shape.geometry);
    const auto flags = shape.flags & ~DesignWirePathFlag::kHasMask;
    const Options options{attributes ? attributes->width : 0, attributes ? std::string_view{attributes->taper_rule} : std::string_view{},
                          attributes ? std::string_view{attributes->shape} : std::string_view{}, attributes ? attributes->style : 0};
    const bool jump = std::holds_alternative<DesignRoutePoint>(shape.geometry) && (start.flags & DesignWirePointFlag::kVirtual);
    const bool continues = _last && (jump || (_last->position == start.position && _last->flags == start.flags
                                               && _last->extension == start.extension))
                           && _source == shape.source_path && _flags == flags
                           && _layer == shape.layer && _options == options;
    const auto previous = continues ? _last : std::nullopt;
    _source = shape.source_path;
    _flags = flags;
    _options = options;
    const auto* via = std::get_if<DesignRouteVia>(&shape.geometry);
    _layer = via ? via->exit_layer : shape.layer;
    const auto* segment = std::get_if<DesignRouteSegment>(&shape.geometry);
    _last = segment ? segment->end : start;
    return {start, previous};
  }

 private:
  struct Options
  {
    int32_t width;
    std::string_view taper_rule;
    std::string_view shape;
    int32_t style;
    bool operator==(const Options&) const = default;
  };

  uint32_t _source = 0;
  uint32_t _flags = 0;
  TechRoutingLayerId _layer;
  Options _options{};
  std::optional<DesignWirePoint> _last;
};

}  // namespace eccdb
