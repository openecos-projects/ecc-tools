#pragma once

#include <array>
#include <cstddef>
#include <span>
#include <vector>

#include "GreenTable.hpp"
#include "Rng.hpp"
#include "SpatialIndex.hpp"

namespace sfs::frw {

struct LocalDielectricSlab {
  double z0 = -0.5;
  double z1 = +0.5;
  double er = 1.0;
};

class TwoLayerCubeTable {
 public:
  TwoLayerCubeTable() = default;
  TwoLayerCubeTable(double er_below,
                    double er_above,
                    int slot_k,
                    int z_slots = 16,
                    int panels_per_edge = 32);

  TwoLayerCubeTable(std::span<const LocalDielectricSlab> local_slabs,
                    int panels_per_edge,
                    bool compute_gradients);

  int panels_per_edge() const { return _np; }
  int slot_k() const { return _slot_k; }
  int z_slots() const { return _z_slots; }
  double interface_local_z() const { return _z_interface; }
  double er_below() const { return _er_below; }
  double er_above() const { return _er_above; }

  double k_unit(AxisDir normal_dir) const {
    return (normal_dir == AxisDir::ZP || normal_dir == AxisDir::ZN) ? _k_unit_z : _k_unit_x;
  }

  const std::vector<double>& panel_probs() const { return _panel_probs; }
  const std::vector<double>& panel_grad_z() const { return _panel_grad_z; }
  const std::vector<double>& panel_grad_x() const { return _panel_grad_x; }
  Point3D local_panel_center(int panel_idx) const;

  Point3D sample_surface_hop(Point3D center, double side_len, Rng& rng) const;

  Point3D sample_first_hop_with_u(Point3D center,
                                  double side_len,
                                  AxisDir normal_dir,
                                  bool positive_weight_half,
                                  double u_cdf,
                                  double u_jit,
                                  double v_jit) const;

  Point3D sample_first_hop(Point3D center,
                           double side_len,
                           AxisDir normal_dir,
                           bool positive_weight_half,
                           Rng& rng) const {
    return sample_first_hop_with_u(center,
                                   side_len,
                                   normal_dir,
                                   positive_weight_half,
                                   rng.uniform01(),
                                   rng.uniform01(),
                                   rng.uniform01());
  }

 private:
  static constexpr int kCdfHintBins = 64;

  void build_from_slabs(std::span<const LocalDielectricSlab> local_slabs, bool compute_gradients);

  int _np = 32;
  int _half_np = 16;
  bool _use_xy_symmetry = true;
  double _inv_np = 1.0 / 32.0;
  int _z_slots = 16;
  int _slot_k = 8;
  double _z_interface = 0.0;
  double _er_below = 1.0;
  double _er_above = 1.0;

  double _k_unit_z = 0.0;
  double _k_unit_x = 0.0;

  std::vector<double> _panel_probs;
  std::vector<double> _panel_grad_z;
  std::vector<double> _panel_grad_x;

  std::vector<AliasBucket> _surface_alias;

  std::vector<int> _z_grad_pos_panels;
  std::vector<double> _z_grad_pos_cdf;
  std::array<int, kCdfHintBins + 1> _z_grad_pos_hints{};

  std::vector<int> _z_grad_neg_panels;
  std::vector<double> _z_grad_neg_cdf;
  std::array<int, kCdfHintBins + 1> _z_grad_neg_hints{};

  std::vector<int> _x_grad_pos_panels;
  std::vector<double> _x_grad_pos_cdf;
  std::array<int, kCdfHintBins + 1> _x_grad_pos_hints{};

  std::vector<int> _x_grad_neg_panels;
  std::vector<double> _x_grad_neg_cdf;
  std::array<int, kCdfHintBins + 1> _x_grad_neg_hints{};
};

class LayeredGreenTableSet {
 public:
  LayeredGreenTableSet(const std::vector<DielectricPair>& pairs,
                       int z_slots = 16,
                       int panels_per_edge = 32,
                       int num_threads = 1);

  int z_slots() const { return _z_slots; }
  std::size_t num_pairs() const { return _pair_tables.size(); }

  const TwoLayerCubeTable& table(int pair_id, int slot_k) const;

 private:
  int _z_slots = 16;
  std::vector<const std::vector<TwoLayerCubeTable>*> _pair_tables;
};

class StackMacroGreenBank {
 public:
  StackMacroGreenBank() = default;
  StackMacroGreenBank(const Scene3D& scene,
                      const SpatialIndex3D& spatial_idx,
                      int num_threads = 1);

  bool empty() const noexcept { return _levels.empty(); }

  bool try_sample_macro_hop(Point3D cur,
                            double r_obstacle,
                            double r_two_layer,
                            Rng& rng,
                            Point3D& out_next) const noexcept;

 private:
  struct MacroLevel {
    double half_side = 0.0;
    double z_min = 0.0;
    double z_max = 0.0;
    double inv_dz = 0.0;
    std::vector<int> slot_to_table;
    std::vector<TwoLayerCubeTable> unique_tables;
  };

  std::vector<MacroLevel> _levels;
};

}  // namespace sfs::frw
