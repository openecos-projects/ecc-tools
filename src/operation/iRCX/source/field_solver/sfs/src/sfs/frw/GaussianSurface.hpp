#pragma once

#include <vector>

#include "Rng.hpp"
#include "SpatialIndex.hpp"
#include "sfs/core/Scene.hpp"

namespace sfs::frw {

struct GaussSample3D {
  Point3D pos{};
  AxisDir normal_dir = AxisDir::ZP;
  int src_tag = 0;
  bool active = true;
};

class GaussianSurface3D {
 public:
  GaussianSurface3D(const Scene3D& scene,
                    int master_id,
                    bool ground_bottom = true,
                    double default_inflate = 0.5,
                    const SpatialIndex3D* spatial_idx = nullptr);

  double total_flux_factor() const { return _total_flux_factor; }
  std::size_t num_panels() const { return _panels.size(); }
  bool empty() const noexcept { return _panels.empty(); }

  GaussSample3D sample_point(Rng& rng) const;

 private:
  struct GaussPanel {
    Box3D rect;
    AxisDir normal_dir = AxisDir::ZP;
    double eps = 0.0;
    double area = 0.0;
    int owner_block = 0;
    int src_tag = 0;
    int mixed_cand_id = -1;
  };

  struct MixedVoronoiCands {
    std::vector<int> act_ids;
    std::vector<int> shd_ids;
  };

  std::vector<Box3D> _inflated_boxes;
  std::vector<Box3D> _active_boxes;
  std::vector<Box3D> _shield_boxes;
  std::vector<MixedVoronoiCands> _mixed_cands;
  std::vector<GaussPanel> _panels;
  std::vector<double> _panel_cdf;
  double _total_flux_factor = 0.0;             // F = sum(eps * area)
};

}  // namespace sfs::frw
