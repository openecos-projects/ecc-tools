#pragma once

#include <string_view>

#include "sfs/core/Config.hpp"
#include "sfs/core/Status.hpp"

namespace sfs::fdm {

enum class LinearSolver3D {
  AUTO,        // Use ICCG; never switch a large grid to direct factorization implicitly.
  EIGEN_ICCG,  // ConjugateGradient + IncompleteCholesky
  EIGEN_LDLT   // SimplicialLDLT for small reference problems
};

Status parse_linear_solver_3d(std::string_view text, LinearSolver3D& out) noexcept;
std::string_view linear_solver_3d_name(LinearSolver3D solver) noexcept;

struct GridConfig {
  bool use_uniform_grid = false;
  double h_min = 0.005;
  double stretch_ratio = 1.3;
  double h_max = 1.0;
  double open_padding_xy = 5.0;
  double open_padding_z = 5.0;
  double coord_eps = 1e-6;

  Status check() const noexcept;
  void validate() const { ensure_ok(check()); }

  constexpr bool operator==(const GridConfig&) const = default;
};

struct FDM2DConfig {
  GridConfig grid{};
  ExecutionConfig exec{};

  static FDM2DConfig from_preset(AccuracyPreset preset) noexcept;
  static FDM2DConfig fast() noexcept { return from_preset(AccuracyPreset::Fast); }
  static FDM2DConfig balanced() noexcept { return from_preset(AccuracyPreset::Balanced); }
  static FDM2DConfig signoff() noexcept { return from_preset(AccuracyPreset::Signoff); }

  Status apply(const ParamTable& table) noexcept;
  void set_config(const ParamTable& table) { ensure_ok(apply(table)); }
  ParamTable to_table() const;

  Status check() const noexcept;
  void validate() const { ensure_ok(check()); }

  constexpr bool operator==(const FDM2DConfig&) const = default;
};

struct FDM3DConfig {
  static constexpr GridConfig default_grid_3d() noexcept {
    GridConfig g{};
    g.h_min = 0.015;
    return g;
  }

  GridConfig grid = default_grid_3d();
  LinearSolver3D linear_solver = LinearSolver3D::AUTO;
  double rtol = 1e-8;
  int max_iters = 500;
  ExecutionConfig exec{};

  static FDM3DConfig from_preset(AccuracyPreset preset) noexcept;
  static FDM3DConfig fast() noexcept { return from_preset(AccuracyPreset::Fast); }
  static FDM3DConfig balanced() noexcept { return from_preset(AccuracyPreset::Balanced); }
  static FDM3DConfig signoff() noexcept { return from_preset(AccuracyPreset::Signoff); }

  Status apply(const ParamTable& table) noexcept;
  void set_config(const ParamTable& table) { ensure_ok(apply(table)); }
  ParamTable to_table() const;

  Status check() const noexcept;
  void validate() const { ensure_ok(check()); }

  constexpr bool operator==(const FDM3DConfig&) const = default;
};

}  // namespace sfs::fdm
