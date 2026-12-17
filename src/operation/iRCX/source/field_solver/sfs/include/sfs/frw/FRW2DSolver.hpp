#pragma once

#include "sfs/core/Config.hpp"
#include "sfs/core/ISolver.hpp"
#include "sfs/core/Status.hpp"
#include "sfs/frw/FRWConfig.hpp"

namespace sfs::frw {

class FRW2DSolver final : public ISolver2D {
 public:
  static constexpr SceneFeatureFlags kSupportedFeatures = SceneFeature::kNone;

  FRW2DSolver() = default;
  explicit FRW2DSolver(const FRWSolveConfig& config);
  explicit FRW2DSolver(const ParamTable& table);
  ~FRW2DSolver() override = default;

  SceneFeatureFlags supported_features() const noexcept override { return kSupportedFeatures; }

  void set_config(const FRWSolveConfig& config);
  void set_config(const ParamTable& table) { _config.set_config(table); }
  Status apply_config(const ParamTable& table) noexcept { return _config.apply(table); }
  const FRWSolveConfig& config() const noexcept { return _config; }

  SolveResult solve(const Scene2D& scene, int master_id = 0) const override;

 private:
  FRWSolveConfig _config{};
};

}  // namespace sfs::frw
