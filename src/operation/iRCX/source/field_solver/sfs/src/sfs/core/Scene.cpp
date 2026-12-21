#include "sfs/core/Scene.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>

namespace sfs {

namespace {

bool is_valid_box2d(const Box2D& b) noexcept {
  return std::isfinite(b.xl) && std::isfinite(b.zl) && std::isfinite(b.xr) && std::isfinite(b.zr) &&
         (b.xr > b.xl) && (b.zr > b.zl);
}

bool is_valid_box3d(const Box3D& b) noexcept {
  return std::isfinite(b.xl) && std::isfinite(b.yl) && std::isfinite(b.zl) &&
         std::isfinite(b.xr) && std::isfinite(b.yr) && std::isfinite(b.zr) &&
         (b.xr > b.xl) && (b.yr > b.yl) && (b.zr > b.zl);
}

bool has_multiple_distinct_layers(const std::vector<DielectricLayer>& layers) noexcept {
  if (layers.size() <= 1) {
    return false;
  }
  const double er0 = layers.front().er;
  for (std::size_t i = 1; i < layers.size(); ++i) {
    if (std::abs(layers[i].er - er0) > 1e-9) {
      return true;
    }
  }
  return false;
}

}  // namespace

std::string format_scene_features(SceneFeatureFlags flags) {
  if (flags == SceneFeature::kNone) {
    return "None";
  }
  std::string out;
  auto append_flag = [&](SceneFeatureFlags bit, const char* name) {
    if ((flags & bit) != 0u) {
      if (!out.empty()) {
        out += " | ";
      }
      out += name;
    }
  };
  append_flag(SceneFeature::kMultiLayerDiel, "MultiLayerDiel");
  append_flag(SceneFeature::kLocalDielRegion, "LocalDielRegion");
  append_flag(SceneFeature::kFloatingConductor, "FloatingConductor");
  append_flag(SceneFeature::kLateralOrTopGrounded, "LateralOrTopGrounded");
  append_flag(SceneFeature::kNeumannBoundary, "NeumannBoundary");
  append_flag(SceneFeature::kPeriodicBoundary, "PeriodicBoundary");
  append_flag(SceneFeature::kExplicitDomain, "ExplicitDomain");
  append_flag(SceneFeature::kConductorShields, "ConductorShields");
  return out;
}

std::size_t Scene2D::total_conductor_blocks() const noexcept {
  std::size_t n = 0;
  for (const auto& cond : conductors) {
    n += cond.blocks.size() + cond.shield_blocks.size();
  }
  return n;
}

SceneFeatureFlags Scene2D::used_features() const noexcept {
  SceneFeatureFlags flags = SceneFeature::kNone;
  if (has_multiple_distinct_layers(dielectric_layers)) {
    flags |= SceneFeature::kMultiLayerDiel;
  }
  if (!dielectric_regions.empty()) {
    flags |= SceneFeature::kLocalDielRegion;
  }
  if (!floating_conductors.empty()) {
    flags |= SceneFeature::kFloatingConductor;
  }
  if (boundary.xl == BoundaryMode::Grounded || boundary.xr == BoundaryMode::Grounded ||
      boundary.zr == BoundaryMode::Grounded) {
    flags |= SceneFeature::kLateralOrTopGrounded;
  }
  if (boundary.xl == BoundaryMode::Neumann || boundary.xr == BoundaryMode::Neumann ||
      boundary.zl == BoundaryMode::Neumann || boundary.zr == BoundaryMode::Neumann) {
    flags |= SceneFeature::kNeumannBoundary;
  }
  if (boundary.xl == BoundaryMode::Periodic || boundary.xr == BoundaryMode::Periodic ||
      boundary.zl == BoundaryMode::Periodic || boundary.zr == BoundaryMode::Periodic) {
    flags |= SceneFeature::kPeriodicBoundary;
  }
  if (boundary.explicit_domain.has_value()) {
    flags |= SceneFeature::kExplicitDomain;
  }
  return flags;
}

Status Scene2D::check() const noexcept {
  if (conductors.empty()) {
    return Status::error(ErrorCode::InvalidGeometry, "sfs::Scene2D: conductors list is empty");
  }
  if (dielectric_layers.empty()) {
    return Status::error(ErrorCode::InvalidDielectric,
                         "sfs::Scene2D: dielectric_layers list is empty");
  }
  if (!(std::isfinite(background_er) && background_er > 0.0)) {
    return Status::error(ErrorCode::InvalidDielectric,
                         "sfs::Scene2D: background_er must be finite and positive");
  }

  double min_x = std::numeric_limits<double>::infinity();
  double max_x = -std::numeric_limits<double>::infinity();
  double min_z = std::numeric_limits<double>::infinity();
  double max_z = -std::numeric_limits<double>::infinity();

  auto track_box = [&](const Box2D& b) {
    min_x = std::min(min_x, b.xl);
    max_x = std::max(max_x, b.xr);
    min_z = std::min(min_z, b.zl);
    max_z = std::max(max_z, b.zr);
  };

  for (const auto& cond : conductors) {
    if (cond.blocks.empty() && cond.shield_blocks.empty()) {
      return Status::error(ErrorCode::InvalidGeometry,
                           "sfs::Scene2D: conductor contains no geometric blocks");
    }
    for (const auto& b : cond.blocks) {
      if (!is_valid_box2d(b)) {
        return Status::error(ErrorCode::InvalidGeometry,
                             "sfs::Scene2D: invalid Box2D bounds (xr <= xl or zr <= zl)");
      }
      track_box(b);
    }
    for (const auto& b : cond.shield_blocks) {
      if (!is_valid_box2d(b)) {
        return Status::error(ErrorCode::InvalidGeometry,
                             "sfs::Scene2D: invalid shield_blocks Box2D bounds");
      }
      track_box(b);
    }
  }

  for (const auto& g : ground_shields) {
    if (!is_valid_box2d(g)) {
      return Status::error(ErrorCode::InvalidGeometry,
                           "sfs::Scene2D: invalid ground_shields Box2D bounds");
    }
    track_box(g);
  }

  for (const auto& fc : floating_conductors) {
    if (fc.blocks.empty()) {
      return Status::error(ErrorCode::InvalidGeometry,
                           "sfs::Scene2D: floating conductor contains no geometric blocks");
    }
    for (const auto& b : fc.blocks) {
      if (!is_valid_box2d(b)) {
        return Status::error(ErrorCode::InvalidGeometry,
                             "sfs::Scene2D: invalid floating_conductors Box2D bounds");
      }
      track_box(b);
    }
  }

  for (const auto& layer : dielectric_layers) {
    if (!(std::isfinite(layer.z0) && std::isfinite(layer.z1) && std::isfinite(layer.er)) ||
        layer.z1 <= layer.z0 || layer.er <= 0.0) {
      return Status::error(ErrorCode::InvalidDielectric,
                           "sfs::Scene2D: invalid DielectricLayer (z1 <= z0 or er <= 0)");
    }
  }

  for (const auto& reg : dielectric_regions) {
    if (!is_valid_box2d(reg.box) || !(std::isfinite(reg.er) && reg.er > 0.0)) {
      return Status::error(ErrorCode::InvalidDielectric,
                           "sfs::Scene2D: invalid DielectricBox2D bounds or permittivity");
    }
  }

  if ((boundary.xl == BoundaryMode::Periodic) != (boundary.xr == BoundaryMode::Periodic) ||
      (boundary.zl == BoundaryMode::Periodic) != (boundary.zr == BoundaryMode::Periodic)) {
    return Status::error(ErrorCode::InvalidBoundary,
                         "sfs::Scene2D: Periodic boundary mode must be paired on opposite faces");
  }

  if (boundary.explicit_domain.has_value()) {
    const Box2D& dom = *boundary.explicit_domain;
    if (!is_valid_box2d(dom)) {
      return Status::error(ErrorCode::InvalidBoundary,
                           "sfs::Scene2D: invalid explicit_domain bounds");
    }
    constexpr double kTol = 1e-9;
    if ((boundary.xl != BoundaryMode::Open && min_x < dom.xl - kTol) ||
        (boundary.xr != BoundaryMode::Open && max_x > dom.xr + kTol) ||
        (boundary.zl != BoundaryMode::Open && min_z < dom.zl - kTol) ||
        (boundary.zr != BoundaryMode::Open && max_z > dom.zr + kTol)) {
      return Status::error(
          ErrorCode::InvalidBoundary,
          "sfs::Scene2D: conductor geometry protrudes outside closed explicit_domain wall");
    }
  }

  return Status::success();
}

void Scene2D::validate() const {
  ensure_ok(check());
}

std::size_t Scene3D::total_conductor_blocks() const noexcept {
  std::size_t n = 0;
  for (const auto& cond : conductors) {
    n += cond.blocks.size() + cond.shield_blocks.size();
  }
  return n;
}

SceneFeatureFlags Scene3D::used_features() const noexcept {
  SceneFeatureFlags flags = SceneFeature::kNone;
  if (std::any_of(conductors.begin(), conductors.end(),
                  [](const Conductor3D& cond) { return !cond.shield_blocks.empty(); })) {
    flags |= SceneFeature::kConductorShields;
  }
  if (has_multiple_distinct_layers(dielectric_layers)) {
    flags |= SceneFeature::kMultiLayerDiel;
  }
  if (!dielectric_regions.empty()) {
    flags |= SceneFeature::kLocalDielRegion;
  }
  if (!floating_conductors.empty()) {
    flags |= SceneFeature::kFloatingConductor;
  }
  if (boundary.xl == BoundaryMode::Grounded || boundary.xr == BoundaryMode::Grounded ||
      boundary.yl == BoundaryMode::Grounded || boundary.yr == BoundaryMode::Grounded ||
      boundary.zr == BoundaryMode::Grounded) {
    flags |= SceneFeature::kLateralOrTopGrounded;
  }
  if (boundary.xl == BoundaryMode::Neumann || boundary.xr == BoundaryMode::Neumann ||
      boundary.yl == BoundaryMode::Neumann || boundary.yr == BoundaryMode::Neumann ||
      boundary.zl == BoundaryMode::Neumann || boundary.zr == BoundaryMode::Neumann) {
    flags |= SceneFeature::kNeumannBoundary;
  }
  if (boundary.xl == BoundaryMode::Periodic || boundary.xr == BoundaryMode::Periodic ||
      boundary.yl == BoundaryMode::Periodic || boundary.yr == BoundaryMode::Periodic ||
      boundary.zl == BoundaryMode::Periodic || boundary.zr == BoundaryMode::Periodic) {
    flags |= SceneFeature::kPeriodicBoundary;
  }
  if (boundary.explicit_domain.has_value()) {
    flags |= SceneFeature::kExplicitDomain;
  }
  return flags;
}

Status Scene3D::check() const noexcept {
  if (conductors.empty()) {
    return Status::error(ErrorCode::InvalidGeometry, "sfs::Scene3D: conductors list is empty");
  }
  if (dielectric_layers.empty()) {
    return Status::error(ErrorCode::InvalidDielectric,
                         "sfs::Scene3D: dielectric_layers list is empty");
  }
  if (!(std::isfinite(background_er) && background_er > 0.0)) {
    return Status::error(ErrorCode::InvalidDielectric,
                         "sfs::Scene3D: background_er must be finite and positive");
  }

  double min_x = std::numeric_limits<double>::infinity();
  double max_x = -std::numeric_limits<double>::infinity();
  double min_y = std::numeric_limits<double>::infinity();
  double max_y = -std::numeric_limits<double>::infinity();
  double min_z = std::numeric_limits<double>::infinity();
  double max_z = -std::numeric_limits<double>::infinity();

  auto track_box = [&](const Box3D& b) {
    min_x = std::min(min_x, b.xl);
    max_x = std::max(max_x, b.xr);
    min_y = std::min(min_y, b.yl);
    max_y = std::max(max_y, b.yr);
    min_z = std::min(min_z, b.zl);
    max_z = std::max(max_z, b.zr);
  };

  for (const auto& cond : conductors) {
    if (cond.blocks.empty() && cond.shield_blocks.empty()) {
      return Status::error(ErrorCode::InvalidGeometry,
                           "sfs::Scene3D: conductor contains no geometric blocks");
    }
    for (const auto& b : cond.blocks) {
      if (!is_valid_box3d(b)) {
        return Status::error(ErrorCode::InvalidGeometry, "sfs::Scene3D: invalid Box3D bounds");
      }
      track_box(b);
    }
    for (const auto& b : cond.shield_blocks) {
      if (!is_valid_box3d(b)) {
        return Status::error(ErrorCode::InvalidGeometry,
                             "sfs::Scene3D: invalid shield_blocks Box3D bounds");
      }
      track_box(b);
    }
  }

  for (const auto& g : ground_shields) {
    if (!is_valid_box3d(g)) {
      return Status::error(ErrorCode::InvalidGeometry,
                           "sfs::Scene3D: invalid ground_shields Box3D bounds");
    }
    track_box(g);
  }

  for (const auto& fc : floating_conductors) {
    if (fc.blocks.empty()) {
      return Status::error(ErrorCode::InvalidGeometry,
                           "sfs::Scene3D: floating conductor contains no geometric blocks");
    }
    for (const auto& b : fc.blocks) {
      if (!is_valid_box3d(b)) {
        return Status::error(ErrorCode::InvalidGeometry,
                             "sfs::Scene3D: invalid floating_conductors Box3D bounds");
      }
      track_box(b);
    }
  }

  for (const auto& layer : dielectric_layers) {
    if (!(std::isfinite(layer.z0) && std::isfinite(layer.z1) && std::isfinite(layer.er)) ||
        layer.z1 <= layer.z0 || layer.er <= 0.0) {
      return Status::error(ErrorCode::InvalidDielectric,
                           "sfs::Scene3D: invalid DielectricLayer (z1 <= z0 or er <= 0)");
    }
  }

  for (const auto& reg : dielectric_regions) {
    if (!is_valid_box3d(reg.box) || !(std::isfinite(reg.er) && reg.er > 0.0)) {
      return Status::error(ErrorCode::InvalidDielectric,
                           "sfs::Scene3D: invalid DielectricBox3D bounds or permittivity");
    }
  }

  if ((boundary.xl == BoundaryMode::Periodic) != (boundary.xr == BoundaryMode::Periodic) ||
      (boundary.yl == BoundaryMode::Periodic) != (boundary.yr == BoundaryMode::Periodic) ||
      (boundary.zl == BoundaryMode::Periodic) != (boundary.zr == BoundaryMode::Periodic)) {
    return Status::error(ErrorCode::InvalidBoundary,
                         "sfs::Scene3D: Periodic boundary mode must be paired on opposite faces");
  }

  if (boundary.explicit_domain.has_value()) {
    const Box3D& dom = *boundary.explicit_domain;
    if (!is_valid_box3d(dom)) {
      return Status::error(ErrorCode::InvalidBoundary,
                           "sfs::Scene3D: invalid explicit_domain bounds");
    }
    constexpr double kTol = 1e-9;
    if ((boundary.xl != BoundaryMode::Open && min_x < dom.xl - kTol) ||
        (boundary.xr != BoundaryMode::Open && max_x > dom.xr + kTol) ||
        (boundary.yl != BoundaryMode::Open && min_y < dom.yl - kTol) ||
        (boundary.yr != BoundaryMode::Open && max_y > dom.yr + kTol) ||
        (boundary.zl != BoundaryMode::Open && min_z < dom.zl - kTol) ||
        (boundary.zr != BoundaryMode::Open && max_z > dom.zr + kTol)) {
      return Status::error(
          ErrorCode::InvalidBoundary,
          "sfs::Scene3D: conductor geometry protrudes outside closed explicit_domain wall");
    }
  }

  return Status::success();
}

void Scene3D::validate() const {
  ensure_ok(check());
}

}  // namespace sfs
