#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "../internal/FlatBvh3D.hpp"
#include "../internal/OctreeCand3D.hpp"
#include "sfs/core/Scene.hpp"

namespace sfs::frw {

struct Point3D {
  double x = 0.0;
  double y = 0.0;
  double z = 0.0;
};

enum class AxisDir : int {
  XN = 0,  // -X: (-1,  0,  0)
  XP = 1,  // +X: (+1,  0,  0)
  YN = 2,  // -Y: ( 0, -1,  0)
  YP = 3,  // +Y: ( 0, +1,  0)
  ZN = 4,  // -Z: ( 0,  0, -1)
  ZP = 5   // +Z: ( 0,  0, +1)
};

struct CubeQueryResult {
  double half_side = 0.0;
  int nearest_cond_id = -1;
  int nearest_tag = 0;
  bool hit_ground = false;
  bool hit_ground_shield = false;
  bool escaped = false;
};

struct DielectricPair {
  double er_below = 1.0;
  double er_above = 1.0;
};

struct DielectricInterface {
  double z = 0.0;
  double er_below = 1.0;
  double er_above = 1.0;
  int pair_id = -1;
};

struct TransitionCubeQuery {
  CubeQueryResult base{};
  CubeQueryResult raw_obstacle{};
  bool is_layered = false;
  int pair_id = -1;
  int slot_lo = 0;
  int slot_hi = 0;
  double blend_alpha = 0.0;
};

double signed_linf_dist(Point3D p, const Box3D& box);

class SpatialIndex3D {
 public:
  SpatialIndex3D() = default;

  SpatialIndex3D(const Scene3D& scene,
                 bool ground_bottom,
                 double kill_radius_factor = 15.0,
                 int octree_max_depth = 7,
                 int octree_leaf_max_cands = 12);

  void restore_prebuilt(const Scene3D& scene,
                        bool ground_bottom,
                        double kill_radius_factor,
                        internal::FlatBvh3D bvh,
                        internal::OctreeCand3D octree);

  CubeQueryResult query_max_empty_cube(Point3D p, int exclude_cond = -1) const;

  TransitionCubeQuery query_transition_cube(Point3D p,
                                            int diel_z_slots = 16,
                                            int exclude_cond = -1) const;

  template <typename Visitor>
  void query_aabb(const Box3D& region, Visitor&& visitor) const {
    _bvh.query_aabb(region, [&](const internal::IndexedBox3D& it) {
      visitor(it.box, it.cond_id, it.orig_idx);
    });
  }

  bool has_dielectric_interfaces() const noexcept { return !_interfaces.empty(); }
  const std::vector<DielectricInterface>& dielectric_interfaces() const noexcept {
    return _interfaces;
  }
  const std::vector<DielectricPair>& dielectric_pairs() const noexcept { return _diel_pairs; }

  bool ground_bottom() const noexcept { return _ground_bottom; }
  double ground_z() const noexcept { return _ground_z; }
  double kill_radius() const noexcept { return _kill_radius; }
  Point3D scene_center() const noexcept { return _scene_center; }

  std::size_t num_boxes() const noexcept { return _bvh.num_items(); }
  std::size_t num_bvh_nodes() const noexcept { return _bvh.num_nodes(); }
  std::size_t num_octree_nodes() const noexcept { return _octree.num_nodes(); }
  std::size_t num_octree_leaves() const noexcept { return _octree.num_leaves(); }
  bool uses_spatial_grid() const noexcept { return !_octree.empty(); }
  double avg_candidates_per_cell() const noexcept;

  const internal::FlatBvh3D& bvh() const noexcept { return _bvh; }
  const internal::OctreeCand3D& octree() const noexcept { return _octree; }

 private:
  void init_bounds_and_dielectrics(const Scene3D& scene,
                                   double kill_radius_factor,
                                   Box3D& out_cond_bounds,
                                   bool& out_has_boxes);

  internal::FlatBvh3D _bvh;
  internal::OctreeCand3D _octree;
  std::vector<DielectricInterface> _interfaces;
  std::vector<DielectricPair> _diel_pairs;

  static constexpr int kZLutBins = 256;
  struct ZLutRange {
    std::uint16_t k_beg = 0;
    std::uint16_t k_end = 0;
  };
  double _z_lut_min = 0.0;
  double _z_lut_inv_dz = 1.0;
  std::array<ZLutRange, kZLutBins> _z_lut{};

  bool _ground_bottom = true;
  double _ground_z = 0.0;
  Point3D _scene_center{};
  double _kill_radius = 100.0;
};

}  // namespace sfs::frw
