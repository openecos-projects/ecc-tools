#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "Rng.hpp"
#include "SpatialIndex.hpp"

namespace sfs::frw {

struct AliasBucket {
  double prob = 1.0;
  std::uint32_t primary = 0;
  std::uint32_t alias = 0;
};

class UnitCubeGreenTable {
 public:
  explicit UnitCubeGreenTable(int panels_per_edge = 32);

  int panels_per_edge() const { return _np; }
  double k_unit() const { return _k_unit; }

  const std::vector<double>& panel_probs() const { return _panel_probs; }
  const std::vector<double>& panel_grad_z() const { return _panel_grad_z; }
  Point3D local_panel_center(int panel_idx) const;

  Point3D sample_surface_hop(Point3D center, double side_len, Rng& rng) const;

  Point3D sample_first_hop(Point3D center,
                           double side_len,
                           AxisDir normal_dir,
                           bool positive_weight_half,
                           Rng& rng) const;

 private:
  static constexpr int kCdfHintBins = 64;

  int _np = 32;
  int _half_np = 16;
  bool _use_quad_symmetry = true;
  double _inv_np = 1.0 / 32.0;
  double _k_unit = 0.0;

  std::vector<double> _panel_probs;
  std::vector<double> _panel_grad_z;

  std::vector<AliasBucket> _surface_alias;

  std::vector<int> _neg_w_panels;
  std::vector<double> _neg_w_cdf;
  std::array<int, kCdfHintBins + 1> _neg_w_hints{};

  std::vector<int> _pos_w_panels;
  std::vector<double> _pos_w_cdf;
  std::array<int, kCdfHintBins + 1> _pos_w_hints{};
};

}  // namespace sfs::frw
