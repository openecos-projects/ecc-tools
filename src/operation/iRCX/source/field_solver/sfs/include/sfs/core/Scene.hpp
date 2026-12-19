#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "sfs/core/Boundary.hpp"
#include "sfs/core/Status.hpp"
#include "sfs/core/Types.hpp"

namespace sfs {

using SceneFeatureFlags = std::uint32_t;

namespace SceneFeature {
inline constexpr SceneFeatureFlags kNone                 = 0u;
inline constexpr SceneFeatureFlags kMultiLayerDiel       = 1u << 0;
inline constexpr SceneFeatureFlags kLocalDielRegion      = 1u << 1;
inline constexpr SceneFeatureFlags kFloatingConductor    = 1u << 2;
inline constexpr SceneFeatureFlags kLateralOrTopGrounded = 1u << 3;
inline constexpr SceneFeatureFlags kNeumannBoundary      = 1u << 4;
inline constexpr SceneFeatureFlags kPeriodicBoundary     = 1u << 5;
inline constexpr SceneFeatureFlags kExplicitDomain       = 1u << 6;
inline constexpr SceneFeatureFlags kConductorShields     = 1u << 7;
}  // namespace SceneFeature

std::string format_scene_features(SceneFeatureFlags flags);

struct Conductor2D {
  std::string name;
  std::vector<Box2D> blocks;
  std::vector<Box2D> shield_blocks;

  Conductor2D() = default;
  Conductor2D(double xl, double zl, double xr, double zr, std::string name_ = "", int tag = 0)
      : name(std::move(name_)), blocks{Box2D(xl, zl, xr, zr, tag)} {}
  explicit Conductor2D(Box2D box, std::string name_ = "")
      : name(std::move(name_)), blocks{box} {}
  explicit Conductor2D(std::vector<Box2D> blocks_, std::string name_ = "")
      : name(std::move(name_)), blocks(std::move(blocks_)) {}
  Conductor2D(std::vector<Box2D> blocks_,
              std::vector<Box2D> shield_blocks_,
              std::string name_ = "")
      : name(std::move(name_)),
        blocks(std::move(blocks_)),
        shield_blocks(std::move(shield_blocks_)) {}
};

struct Conductor3D {
  std::string name;
  std::vector<Box3D> blocks;
  std::vector<Box3D> shield_blocks;

  Conductor3D() = default;
  Conductor3D(double xl,
              double yl,
              double zl,
              double xr,
              double yr,
              double zr,
              std::string name_ = "",
              int tag = 0)
      : name(std::move(name_)), blocks{Box3D(xl, yl, zl, xr, yr, zr, tag)} {}
  explicit Conductor3D(Box3D box, std::string name_ = "")
      : name(std::move(name_)), blocks{box} {}
  explicit Conductor3D(std::vector<Box3D> blocks_, std::string name_ = "")
      : name(std::move(name_)), blocks(std::move(blocks_)) {}
  Conductor3D(std::vector<Box3D> blocks_,
              std::vector<Box3D> shield_blocks_,
              std::string name_ = "")
      : name(std::move(name_)),
        blocks(std::move(blocks_)),
        shield_blocks(std::move(shield_blocks_)) {}
};

struct Scene2D {
  std::vector<Conductor2D> conductors;
  std::vector<Box2D> ground_shields;
  std::vector<DielectricLayer> dielectric_layers;
  double background_er = 1.0;
  DomainBoundary2D boundary{};

  std::vector<Conductor2D> floating_conductors;
  std::vector<DielectricBox2D> dielectric_regions;

  std::size_t total_conductor_blocks() const noexcept;
  SceneFeatureFlags used_features() const noexcept;
  Status check() const noexcept;
  void validate() const;
};

struct Scene3D {
  std::vector<Conductor3D> conductors;
  std::vector<Box3D> ground_shields;
  std::vector<DielectricLayer> dielectric_layers;
  double background_er = 1.0;
  DomainBoundary3D boundary{};

  std::vector<Conductor3D> floating_conductors;
  std::vector<DielectricBox3D> dielectric_regions;

  std::size_t total_conductor_blocks() const noexcept;
  SceneFeatureFlags used_features() const noexcept;
  Status check() const noexcept;
  void validate() const;
};

}  // namespace sfs
