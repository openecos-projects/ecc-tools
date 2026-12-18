#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

#include "sfs/core/Types.hpp"

namespace sfs {

enum class BoundaryMode : std::uint8_t {
  Open = 0,
  Grounded = 1,
  Neumann = 2,
  Periodic = 3
};

constexpr std::string_view boundary_mode_name(BoundaryMode mode) noexcept {
  switch (mode) {
    case BoundaryMode::Open:
      return "Open";
    case BoundaryMode::Grounded:
      return "Grounded";
    case BoundaryMode::Neumann:
      return "Neumann";
    case BoundaryMode::Periodic:
      return "Periodic";
  }
  return "Unknown";
}

struct DomainBoundary2D {
  BoundaryMode xl = BoundaryMode::Open;
  BoundaryMode xr = BoundaryMode::Open;
  BoundaryMode zl = BoundaryMode::Grounded;
  BoundaryMode zr = BoundaryMode::Open;

  std::optional<Box2D> explicit_domain{};

  constexpr bool operator==(const DomainBoundary2D&) const = default;

  static constexpr DomainBoundary2D chip_default() noexcept { return {}; }

  static constexpr DomainBoundary2D open_space() noexcept {
    DomainBoundary2D b;
    b.zl = BoundaryMode::Open;
    return b;
  }

  static constexpr DomainBoundary2D all_neumann(
      std::optional<Box2D> domain = std::nullopt) noexcept {
    DomainBoundary2D b;
    b.xl = BoundaryMode::Neumann;
    b.xr = BoundaryMode::Neumann;
    b.zl = BoundaryMode::Neumann;
    b.zr = BoundaryMode::Neumann;
    b.explicit_domain = domain;
    return b;
  }

  static constexpr DomainBoundary2D all_grounded(
      std::optional<Box2D> domain = std::nullopt) noexcept {
    DomainBoundary2D b;
    b.xl = BoundaryMode::Grounded;
    b.xr = BoundaryMode::Grounded;
    b.zl = BoundaryMode::Grounded;
    b.zr = BoundaryMode::Grounded;
    b.explicit_domain = domain;
    return b;
  }
};

struct DomainBoundary3D {
  BoundaryMode xl = BoundaryMode::Open;
  BoundaryMode xr = BoundaryMode::Open;
  BoundaryMode yl = BoundaryMode::Open;
  BoundaryMode yr = BoundaryMode::Open;
  BoundaryMode zl = BoundaryMode::Grounded;
  BoundaryMode zr = BoundaryMode::Open;

  std::optional<Box3D> explicit_domain{};

  constexpr bool operator==(const DomainBoundary3D&) const = default;

  static constexpr DomainBoundary3D chip_default() noexcept { return {}; }

  static constexpr DomainBoundary3D open_space() noexcept {
    DomainBoundary3D b;
    b.zl = BoundaryMode::Open;
    return b;
  }

  static constexpr DomainBoundary3D all_neumann(
      std::optional<Box3D> domain = std::nullopt) noexcept {
    DomainBoundary3D b;
    b.xl = BoundaryMode::Neumann;
    b.xr = BoundaryMode::Neumann;
    b.yl = BoundaryMode::Neumann;
    b.yr = BoundaryMode::Neumann;
    b.zl = BoundaryMode::Neumann;
    b.zr = BoundaryMode::Neumann;
    b.explicit_domain = domain;
    return b;
  }

  static constexpr DomainBoundary3D all_grounded(
      std::optional<Box3D> domain = std::nullopt) noexcept {
    DomainBoundary3D b;
    b.xl = BoundaryMode::Grounded;
    b.xr = BoundaryMode::Grounded;
    b.yl = BoundaryMode::Grounded;
    b.yr = BoundaryMode::Grounded;
    b.zl = BoundaryMode::Grounded;
    b.zr = BoundaryMode::Grounded;
    b.explicit_domain = domain;
    return b;
  }

  static constexpr DomainBoundary3D wire_slice_x(
      std::optional<Box3D> domain = std::nullopt) noexcept {
    DomainBoundary3D b;
    b.xl = BoundaryMode::Neumann;
    b.xr = BoundaryMode::Neumann;
    b.explicit_domain = domain;
    return b;
  }

  static constexpr DomainBoundary3D wire_slice_y(
      std::optional<Box3D> domain = std::nullopt) noexcept {
    DomainBoundary3D b;
    b.yl = BoundaryMode::Neumann;
    b.yr = BoundaryMode::Neumann;
    b.explicit_domain = domain;
    return b;
  }
};

}  // namespace sfs
