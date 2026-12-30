#pragma once

#include "sfs/core/Config.hpp"
#include "sfs/core/ISolver.hpp"
#include "sfs/core/Status.hpp"
#include "sfs/fdm/FDMConfig.hpp"

namespace sfs::fdm {

class FDM2DSolver final : public ISolver2D {
 public:
  static constexpr SceneFeatureFlags kSupportedFeatures =
      SceneFeature::kMultiLayerDiel | SceneFeature::kLateralOrTopGrounded |
      SceneFeature::kNeumannBoundary | SceneFeature::kExplicitDomain;

  FDM2DSolver() = default;
  explicit FDM2DSolver(const FDM2DConfig& config);
  explicit FDM2DSolver(const ParamTable& table);
  ~FDM2DSolver() override = default;

  SceneFeatureFlags supported_features() const noexcept override { return kSupportedFeatures; }

  void set_config(const FDM2DConfig& config);
  void set_config(const ParamTable& table) { _config.set_config(table); }
  Status apply_config(const ParamTable& table) noexcept { return _config.apply(table); }
  const FDM2DConfig& config() const noexcept { return _config; }

  SolveResult solve(const Scene2D& scene, int master_id = 0) const override;

 private:
  double compute_open_padding_xy(double z_span) const noexcept;

  FDM2DConfig _config{};
};

}  // namespace sfs::fdm
