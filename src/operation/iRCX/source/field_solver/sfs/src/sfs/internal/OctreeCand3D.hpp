#pragma once

#include <cstddef>
#include <span>
#include <vector>

#include "FlatBvh3D.hpp"

namespace sfs::internal {

struct OctNode3D {
  int first_child_or_cand = 0;
  int cand_count = 0;
};

struct OctreeBuildConfig {
  int max_depth = 8;
  int leaf_max_cands = 12;
  bool ground_bottom = true;
  double ground_z = 0.0;
};

class OctreeCand3D {
 public:
  OctreeCand3D() = default;

  void build(const FlatBvh3D& bvh, const Box3D& domain, const OctreeBuildConfig& cfg);

  void clear() noexcept;

  bool empty() const noexcept { return _nodes.empty(); }
  const Box3D& bounds() const noexcept { return _bounds; }
  std::size_t num_nodes() const noexcept { return _nodes.size(); }
  std::size_t num_leaves() const noexcept { return _num_leaves; }
  std::size_t total_candidates() const noexcept { return _cands.size(); }
  double avg_candidates_per_leaf() const noexcept {
    return (_num_leaves > 0)
               ? (static_cast<double>(_cands.size()) / static_cast<double>(_num_leaves))
               : 0.0;
  }

  const std::vector<OctNode3D>& nodes() const noexcept { return _nodes; }
  const std::vector<int>& candidates() const noexcept { return _cands; }

  void restore(const Box3D& bounds,
               std::vector<OctNode3D> nodes,
               std::vector<int> cands,
               int num_bvh_items);

  bool contains(double px, double py, double pz) const noexcept {
    return !_nodes.empty() && px >= _bounds.xl && px <= _bounds.xr && py >= _bounds.yl &&
           py <= _bounds.yr && pz >= _bounds.zl && pz <= _bounds.zr;
  }

  std::span<const int> lookup_candidates(double px, double py, double pz) const noexcept {
    double x0 = _bounds.xl, x1 = _bounds.xr;
    double y0 = _bounds.yl, y1 = _bounds.yr;
    double z0 = _bounds.zl, z1 = _bounds.zr;

    int u = 0;
    while (true) {
      const OctNode3D nd = _nodes[static_cast<std::size_t>(u)];
      if (nd.cand_count >= 0) {
        return std::span<const int>(
            _cands.data() + nd.first_child_or_cand, static_cast<std::size_t>(nd.cand_count));
      }

      const double mx = 0.5 * (x0 + x1);
      const double my = 0.5 * (y0 + y1);

      int child = 0;
      if (px >= mx) {
        child |= 1;
        x0 = mx;
      } else {
        x1 = mx;
      }
      if (py >= my) {
        child |= 2;
        y0 = my;
      } else {
        y1 = my;
      }
      if (nd.cand_count == -1) {
        const double mz = 0.5 * (z0 + z1);
        if (pz >= mz) {
          child |= 4;
          z0 = mz;
        } else {
          z1 = mz;
        }
      }
      u = nd.first_child_or_cand + child;
    }
  }

 private:
  Box3D _bounds{};
  std::vector<OctNode3D> _nodes;
  std::vector<int> _cands;
  std::size_t _num_leaves = 0;
};

}  // namespace sfs::internal
