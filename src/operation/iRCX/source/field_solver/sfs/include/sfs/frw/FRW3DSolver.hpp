#pragma once

#include <cstddef>
#include <optional>
#include <vector>

#include "sfs/core/Config.hpp"
#include "sfs/core/ISolver.hpp"
#include "sfs/core/Status.hpp"
#include "sfs/frw/CompiledScene3D.hpp"
#include "sfs/frw/FRWConfig.hpp"

namespace sfs::frw {

class FRW3DSolver final : public ISolver3D {
 public:
  static constexpr SceneFeatureFlags kSupportedFeatures = CompiledScene3D::kSupportedFeatures;

  FRW3DSolver() = default;
  explicit FRW3DSolver(const FRWSolveConfig& solve_config,
                       const FRWCompileConfig& compile_config = FRWCompileConfig{});
  explicit FRW3DSolver(const ParamTable& solve_table);
  ~FRW3DSolver() override = default;

  SceneFeatureFlags supported_features() const noexcept override { return kSupportedFeatures; }

  void set_config(const FRWSolveConfig& config);
  void set_config(const ParamTable& solve_table) { _solve_config.set_config(solve_table); }
  Status apply_config(const ParamTable& solve_table) noexcept {
    return _solve_config.apply(solve_table);
  }
  const FRWSolveConfig& config() const noexcept { return _solve_config; }

  void set_compile_config(const FRWCompileConfig& compile_config);
  void set_compile_config(const ParamTable& compile_table) {
    _compile_config.set_config(compile_table);
  }
  Status apply_compile_config(const ParamTable& compile_table) noexcept {
    return _compile_config.apply(compile_table);
  }
  const FRWCompileConfig& compile_config() const noexcept { return _compile_config; }

  void set_scene(const Scene3D& scene);
  void set_scene(Scene3D&& scene);
  void set_scene(CompiledScene3D compiled) noexcept { _bound_scene = std::move(compiled); }
  bool has_bound_scene() const noexcept {
    return _bound_scene.has_value() && !_bound_scene->empty();
  }
  SolveResult solve_bound(int master_id = 0) const;

  SolveResult solve(const Scene3D& scene, int master_id = 0) const override;

  SolveResult solve(const CompiledScene3D& compiled, int master_id = 0) const;
  SolveResult solve(const CompiledScene3D& compiled,
                    int master_id,
                    const FRWSolveConfig& override_cfg) const;
  SolveResult solve(const CompiledScene3D& compiled,
                    int master_id,
                    const ParamTable& override_table) const;

  std::vector<SolveResult> solve_all(const CompiledScene3D& compiled,
                                     bool symmetrize = true) const;

 private:
  FRWSolveConfig _solve_config{};
  FRWCompileConfig _compile_config{};
  std::optional<CompiledScene3D> _bound_scene;
};

}  // namespace sfs::frw
