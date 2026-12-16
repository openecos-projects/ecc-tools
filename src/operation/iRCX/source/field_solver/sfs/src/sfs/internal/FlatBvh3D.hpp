#pragma once

#include <algorithm>
#include <cstddef>
#include <span>
#include <vector>

#include "sfs/core/Types.hpp"

namespace sfs::internal {

struct IndexedBox3D {
  Box3D box{};
  int cond_id = -1;
  int orig_idx = 0;
};

struct BvhNode3D {
  Box3D bbox{};
  int right_or_first = 0;
  int count = 0;
};

struct NearestBoxHit3D {
  double dist = 0.0;
  int cond_id = -1;
  int tag = 0;
  int item_idx = -1;
};

inline double box_signed_linf_dist(double px, double py, double pz, const Box3D& b) noexcept {
  const double dx = std::max(b.xl - px, px - b.xr);
  const double dy = std::max(b.yl - py, py - b.yr);
  const double dz = std::max(b.zl - pz, pz - b.zr);
  return std::max({dx, dy, dz});
}

inline bool boxes_overlap_3d(const Box3D& a, const Box3D& b) noexcept {
  return a.xl <= b.xr && a.xr >= b.xl && a.yl <= b.yr && a.yr >= b.yl && a.zl <= b.zr &&
         a.zr >= b.zl;
}

class FlatBvh3D {
 public:
  FlatBvh3D() = default;

  void build(std::span<const IndexedBox3D> raw_items,
             int leaf_max_items = 6,
             bool enable_chopping = true);

  void clear() noexcept;

  bool empty() const noexcept { return _nodes.empty(); }
  std::size_t num_items() const noexcept { return _items.size(); }
  std::size_t num_nodes() const noexcept { return _nodes.size(); }
  Box3D root_bounds() const noexcept { return _nodes.empty() ? Box3D{} : _nodes.front().bbox; }

  const std::vector<IndexedBox3D>& items() const noexcept { return _items; }
  const std::vector<BvhNode3D>& nodes() const noexcept { return _nodes; }

  void restore(std::vector<IndexedBox3D> items, std::vector<BvhNode3D> nodes);

  NearestBoxHit3D query_nearest_linf(double px,
                                     double py,
                                     double pz,
                                     int exclude_cond = -1,
                                     double initial_best = 1e300) const noexcept;

  template <typename Visitor>
  void query_aabb(const Box3D& region, Visitor&& visitor) const {
    if (_nodes.empty()) {
      return;
    }
    int stack[64];
    int sp = 0;
    stack[sp++] = 0;

    while (sp > 0) {
      const int u = stack[--sp];
      const BvhNode3D& node = _nodes[static_cast<std::size_t>(u)];
      if (!boxes_overlap_3d(node.bbox, region)) {
        continue;
      }
      if (node.count > 0) {
        const int end = node.right_or_first + node.count;
        for (int i = node.right_or_first; i < end; ++i) {
          const IndexedBox3D& item = _items[static_cast<std::size_t>(i)];
          if (boxes_overlap_3d(item.box, region)) {
            visitor(item);
          }
        }
      } else {
        stack[sp++] = node.right_or_first;
        stack[sp++] = u + 1;
      }
    }
  }

 private:
  int build_recursive(int begin, int end, int leaf_max_items);

  std::vector<IndexedBox3D> _items;
  std::vector<BvhNode3D> _nodes;
};

}  // namespace sfs::internal
