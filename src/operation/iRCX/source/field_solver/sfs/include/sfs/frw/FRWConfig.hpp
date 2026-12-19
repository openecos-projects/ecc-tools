#pragma once

#include <cstddef>
#include <cstdint>

#include "sfs/core/Config.hpp"
#include "sfs/core/Status.hpp"

namespace sfs::frw {

struct FRWCompileConfig {
  bool enable_layered_diel = true;
  int unit_cube_panels = 32;
  int diel_z_slots = 16;
  double open_kill_radius_factor = 15.0;
  int octree_max_depth = 8;
  int octree_leaf_max_cands = 12;
  ExecutionConfig exec{};

  static FRWCompileConfig from_preset(AccuracyPreset preset) noexcept;
  static FRWCompileConfig fast() noexcept { return from_preset(AccuracyPreset::Fast); }
  static FRWCompileConfig balanced() noexcept { return from_preset(AccuracyPreset::Balanced); }
  static FRWCompileConfig signoff() noexcept { return from_preset(AccuracyPreset::Signoff); }

  Status apply(const ParamTable& table) noexcept;
  void set_config(const ParamTable& table) { ensure_ok(apply(table)); }
  ParamTable to_table() const;

  Status check() const noexcept;
  void validate() const { ensure_ok(check()); }

  constexpr bool operator==(const FRWCompileConfig&) const = default;
};

struct FRWSolveConfig {
  double target_rel_error = 0.01;
  double target_coupling_rel_error = 0.0;
  double coupling_min_ratio = 0.05;
  std::size_t min_walks = 4096;
  std::size_t max_walks = 2000000;
  std::size_t batch_size = 4096;
  std::uint64_t seed = 20261207ULL;

  bool use_antithetic = true;
  bool report_subnode_couplings = false;
  double absorb_eps = 1e-6;
  double default_inflate = 0.5;
  int max_hops_per_walk = 4096;
  double halo_margin = 0.0;
  double open_kill_radius_factor = 15.0;

  ExecutionConfig exec{};

  static FRWSolveConfig from_preset(AccuracyPreset preset) noexcept;
  static FRWSolveConfig fast() noexcept { return from_preset(AccuracyPreset::Fast); }
  static FRWSolveConfig balanced() noexcept { return from_preset(AccuracyPreset::Balanced); }
  static FRWSolveConfig signoff() noexcept { return from_preset(AccuracyPreset::Signoff); }

  Status apply(const ParamTable& table) noexcept;
  void set_config(const ParamTable& table) { ensure_ok(apply(table)); }
  ParamTable to_table() const;

  Status check() const noexcept;
  void validate() const { ensure_ok(check()); }

  constexpr bool operator==(const FRWSolveConfig&) const = default;
};

}  // namespace sfs::frw
