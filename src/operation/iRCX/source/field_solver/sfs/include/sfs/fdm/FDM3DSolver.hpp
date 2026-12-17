#pragma once

#include "sfs/core/ISolver.hpp"
#include "sfs/fdm/FDMConfig.hpp"

namespace sfs::fdm {

class FDM3DSolver final : public ISolver3D {
 public:
  static constexpr SceneFeatureFlags kSupportedFeatures =
      SceneFeature::kMultiLayerDiel | SceneFeature::kLateralOrTopGrounded |
      SceneFeature::kNeumannBoundary | SceneFeature::kExplicitDomain;

  FDM3DSolver() = default;
  explicit FDM3DSolver(const FDM3DConfig& config) { set_config(config); }
  explicit FDM3DSolver(const ParamTable& table) { set_config(table); }

  SceneFeatureFlags supported_features() const noexcept override { return kSupportedFeatures; }

  void set_config(const FDM3DConfig& config) {
    config.validate();
    _config = config;
  }
  void set_config(const ParamTable& table) { _config.set_config(table); }
  Status apply_config(const ParamTable& table) noexcept { return _config.apply(table); }
  const FDM3DConfig& config() const noexcept { return _config; }

  // Unit potential on the master, zero on the other conductors and ground shields.
  // The signed Maxwell capacitances are in fF for scene coordinates in micrometers.
  SolveResult solve(const Scene3D& scene, int master_id = 0) const override;

 private:
  FDM3DConfig _config{};
};

}  // namespace sfs::fdm
