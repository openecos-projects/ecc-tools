#pragma once

#include "sfs/core/Result.hpp"
#include "sfs/core/Scene.hpp"
#include "sfs/core/Status.hpp"

namespace sfs {

class ISolver2D {
 public:
  virtual ~ISolver2D() = default;

  virtual SceneFeatureFlags supported_features() const noexcept = 0;

  Status check_support(const Scene2D& scene) const noexcept {
    if (Status s = scene.check(); !s.ok()) {
      return s;
    }
    const SceneFeatureFlags unsupported = scene.used_features() & ~supported_features();
    if (unsupported != SceneFeature::kNone) {
      return Status::error(
          ErrorCode::UnsupportedFeature,
          "sfs::ISolver2D: scene uses features unsupported by this 2D solver (" +
              format_scene_features(unsupported) + ")");
    }
    return Status::success();
  }

  virtual SolveResult solve(const Scene2D& scene, int master_id = 0) const = 0;
};

class ISolver3D {
 public:
  virtual ~ISolver3D() = default;

  virtual SceneFeatureFlags supported_features() const noexcept = 0;

  Status check_support(const Scene3D& scene) const noexcept {
    if (Status s = scene.check(); !s.ok()) {
      return s;
    }
    const SceneFeatureFlags unsupported = scene.used_features() & ~supported_features();
    if (unsupported != SceneFeature::kNone) {
      return Status::error(
          ErrorCode::UnsupportedFeature,
          "sfs::ISolver3D: scene uses features unsupported by this 3D solver (" +
              format_scene_features(unsupported) + ")");
    }
    return Status::success();
  }

  virtual SolveResult solve(const Scene3D& scene, int master_id = 0) const = 0;
};

}  // namespace sfs
