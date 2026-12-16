#include "FlatBvh3D.hpp"

#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace sfs::internal {

namespace {

Box3D compute_range_bbox(const std::vector<IndexedBox3D>& items, int begin, int end) noexcept {
  Box3D bb = items[static_cast<std::size_t>(begin)].box;
  for (int i = begin + 1; i < end; ++i) {
    const Box3D& b = items[static_cast<std::size_t>(i)].box;
    bb.xl = std::min(bb.xl, b.xl);
    bb.yl = std::min(bb.yl, b.yl);
    bb.zl = std::min(bb.zl, b.zl);
    bb.xr = std::max(bb.xr, b.xr);
    bb.yr = std::max(bb.yr, b.yr);
    bb.zr = std::max(bb.zr, b.zr);
  }
  return bb;
}

void chop_box_recursive(const IndexedBox3D& src,
                        double target_len,
                        std::vector<IndexedBox3D>& out) {
  const Box3D& b = src.box;
  const double lx = b.xr - b.xl;
  const double ly = b.yr - b.yl;
  const double lz = b.zr - b.zl;
  const double min_dim = std::max(1e-6, std::min({lx, ly, lz}));

  int split_axis = -1;
  double max_len = target_len;
  if (lx > 2.0 * target_len && lx > 6.0 * min_dim && lx >= ly && lx >= lz) {
    split_axis = 0;
    max_len = lx;
  } else if (ly > 2.0 * target_len && ly > 6.0 * min_dim && ly >= lx && ly >= lz) {
    split_axis = 1;
    max_len = ly;
  } else if (lz > 2.0 * target_len && lz > 6.0 * min_dim) {
    split_axis = 2;
    max_len = lz;
  }

  if (split_axis < 0) {
    out.push_back(src);
    return;
  }

  const int n_segs = std::clamp(static_cast<int>(std::ceil(max_len / target_len)), 2, 64);
  const double step = max_len / static_cast<double>(n_segs);

  for (int s = 0; s < n_segs; ++s) {
    IndexedBox3D piece = src;
    if (split_axis == 0) {
      piece.box.xl = b.xl + static_cast<double>(s) * step;
      piece.box.xr = (s + 1 == n_segs) ? b.xr : (b.xl + static_cast<double>(s + 1) * step);
    } else if (split_axis == 1) {
      piece.box.yl = b.yl + static_cast<double>(s) * step;
      piece.box.yr = (s + 1 == n_segs) ? b.yr : (b.yl + static_cast<double>(s + 1) * step);
    } else {
      piece.box.zl = b.zl + static_cast<double>(s) * step;
      piece.box.zr = (s + 1 == n_segs) ? b.zr : (b.zl + static_cast<double>(s + 1) * step);
    }
    chop_box_recursive(piece, target_len, out);
  }
}

void validate_bvh_subtree(const std::vector<BvhNode3D>& nodes,
                          int n_items,
                          int u,
                          std::vector<unsigned char>& visited) {
  if (u < 0 || static_cast<std::size_t>(u) >= nodes.size()) {
    throw std::invalid_argument("sfs::internal::FlatBvh3D::restore(): node index out of range");
  }
  if (visited[static_cast<std::size_t>(u)] != 0) {
    throw std::invalid_argument("sfs::internal::FlatBvh3D::restore(): cycle or shared node in BVH");
  }
  visited[static_cast<std::size_t>(u)] = 1;

  const BvhNode3D& nd = nodes[static_cast<std::size_t>(u)];
  if (!(std::isfinite(nd.bbox.xl) && std::isfinite(nd.bbox.xr) && nd.bbox.xr >= nd.bbox.xl &&
        std::isfinite(nd.bbox.yl) && std::isfinite(nd.bbox.yr) && nd.bbox.yr >= nd.bbox.yl &&
        std::isfinite(nd.bbox.zl) && std::isfinite(nd.bbox.zr) && nd.bbox.zr >= nd.bbox.zl)) {
    throw std::invalid_argument("sfs::internal::FlatBvh3D::restore(): invalid node bbox");
  }

  if (nd.count < 0) {
    throw std::invalid_argument("sfs::internal::FlatBvh3D::restore(): negative leaf count");
  }
  if (nd.count > 0) {
    if (nd.right_or_first < 0 || nd.right_or_first + nd.count > n_items) {
      throw std::invalid_argument("sfs::internal::FlatBvh3D::restore(): leaf item slice out of range");
    }
    return;
  }

  const int lc = u + 1;
  const int rc = nd.right_or_first;
  if (rc <= lc || static_cast<std::size_t>(rc) >= nodes.size()) {
    throw std::invalid_argument("sfs::internal::FlatBvh3D::restore(): invalid child indices");
  }
  validate_bvh_subtree(nodes, n_items, lc, visited);
  validate_bvh_subtree(nodes, n_items, rc, visited);
}

}  // namespace

void FlatBvh3D::clear() noexcept {
  _items.clear();
  _nodes.clear();
}

void FlatBvh3D::build(std::span<const IndexedBox3D> raw_items,
                      int leaf_max_items,
                      bool enable_chopping) {
  clear();
  if (raw_items.empty()) {
    return;
  }

  const int max_leaf = std::max(1, leaf_max_items);

  if (!enable_chopping || raw_items.size() < 8) {
    _items.assign(raw_items.begin(), raw_items.end());
  } else {
    double min_x = std::numeric_limits<double>::infinity();
    double max_x = -std::numeric_limits<double>::infinity();
    double min_y = std::numeric_limits<double>::infinity();
    double max_y = -std::numeric_limits<double>::infinity();
    double min_z = std::numeric_limits<double>::infinity();
    double max_z = -std::numeric_limits<double>::infinity();

    for (const IndexedBox3D& it : raw_items) {
      min_x = std::min(min_x, it.box.xl);
      max_x = std::max(max_x, it.box.xr);
      min_y = std::min(min_y, it.box.yl);
      max_y = std::max(max_y, it.box.yr);
      min_z = std::min(min_z, it.box.zl);
      max_z = std::max(max_z, it.box.zr);
    }

    const double max_span = std::max({max_x - min_x, max_y - min_y, max_z - min_z, 1.0});
    const double target_len = std::max(
        0.5, (max_span / std::cbrt(static_cast<double>(raw_items.size()))) * 1.5);

    _items.reserve(raw_items.size() + raw_items.size() / 4);
    for (const IndexedBox3D& it : raw_items) {
      chop_box_recursive(it, target_len, _items);
    }
  }

  _nodes.reserve((2 * _items.size()) / static_cast<std::size_t>(max_leaf) + 8);
  build_recursive(0, static_cast<int>(_items.size()), max_leaf);
}

int FlatBvh3D::build_recursive(int begin, int end, int leaf_max_items) {
  const int node_idx = static_cast<int>(_nodes.size());
  _nodes.push_back({});
  const Box3D bbox = compute_range_bbox(_items, begin, end);
  const int count = end - begin;

  if (count <= leaf_max_items) {
    _nodes[static_cast<std::size_t>(node_idx)] = {bbox, begin, count};
    return node_idx;
  }

  double c_xl = std::numeric_limits<double>::infinity();
  double c_xr = -std::numeric_limits<double>::infinity();
  double c_yl = std::numeric_limits<double>::infinity();
  double c_yr = -std::numeric_limits<double>::infinity();
  double c_zl = std::numeric_limits<double>::infinity();
  double c_zr = -std::numeric_limits<double>::infinity();

  for (int i = begin; i < end; ++i) {
    const Box3D& b = _items[static_cast<std::size_t>(i)].box;
    const double cx = 0.5 * (b.xl + b.xr);
    const double cy = 0.5 * (b.yl + b.yr);
    const double cz = 0.5 * (b.zl + b.zr);
    c_xl = std::min(c_xl, cx);
    c_xr = std::max(c_xr, cx);
    c_yl = std::min(c_yl, cy);
    c_yr = std::max(c_yr, cy);
    c_zl = std::min(c_zl, cz);
    c_zr = std::max(c_zr, cz);
  }

  const double sx = c_xr - c_xl;
  const double sy = c_yr - c_yl;
  const double sz = c_zr - c_zl;
  const int mid = begin + count / 2;

  if (std::max({sx, sy, sz}) > 1e-12) {
    const int axis = (sx >= sy && sx >= sz) ? 0 : ((sy >= sz) ? 1 : 2);
    auto beg_it = _items.begin() + begin;
    auto mid_it = _items.begin() + mid;
    auto end_it = _items.begin() + end;

    std::nth_element(beg_it, mid_it, end_it, [axis](const IndexedBox3D& a, const IndexedBox3D& b) {
      if (axis == 0) return (a.box.xl + a.box.xr) < (b.box.xl + b.box.xr);
      if (axis == 1) return (a.box.yl + a.box.yr) < (b.box.yl + b.box.yr);
      return (a.box.zl + a.box.zr) < (b.box.zl + b.box.zr);
    });
  }

  build_recursive(begin, mid, leaf_max_items);
  const int right_child = build_recursive(mid, end, leaf_max_items);

  _nodes[static_cast<std::size_t>(node_idx)] = {bbox, right_child, 0};
  return node_idx;
}

void FlatBvh3D::restore(std::vector<IndexedBox3D> items, std::vector<BvhNode3D> nodes) {
  if (items.empty() != nodes.empty()) {
    throw std::invalid_argument("sfs::internal::FlatBvh3D::restore(): mismatched empty items/nodes");
  }
  for (const IndexedBox3D& it : items) {
    if (!(std::isfinite(it.box.xl) && std::isfinite(it.box.xr) && it.box.xr > it.box.xl &&
          std::isfinite(it.box.yl) && std::isfinite(it.box.yr) && it.box.yr > it.box.yl &&
          std::isfinite(it.box.zl) && std::isfinite(it.box.zr) && it.box.zr > it.box.zl)) {
      throw std::invalid_argument("sfs::internal::FlatBvh3D::restore(): invalid item Box3D bounds");
    }
  }
  if (!nodes.empty()) {
    std::vector<unsigned char> visited(nodes.size(), 0);
    validate_bvh_subtree(nodes, static_cast<int>(items.size()), 0, visited);
    for (unsigned char v : visited) {
      if (v == 0) {
        throw std::invalid_argument("sfs::internal::FlatBvh3D::restore(): unreachable BVH node");
      }
    }
  }
  _items = std::move(items);
  _nodes = std::move(nodes);
}

NearestBoxHit3D FlatBvh3D::query_nearest_linf(double px,
                                              double py,
                                              double pz,
                                              int exclude_cond,
                                              double initial_best) const noexcept {
  NearestBoxHit3D best;
  best.dist = initial_best;
  if (_nodes.empty()) {
    return best;
  }

  int stack[64];
  double dist_stack[64];
  int sp = 0;

  const double root_lb = box_signed_linf_dist(px, py, pz, _nodes[0].bbox);
  if (root_lb < best.dist) {
    stack[sp] = 0;
    dist_stack[sp] = root_lb;
    ++sp;
  }

  while (sp > 0) {
    --sp;
    if (dist_stack[sp] >= best.dist) {
      continue;
    }
    const int u = stack[sp];
    const BvhNode3D& node = _nodes[static_cast<std::size_t>(u)];

    if (node.count > 0) {
      const int end = node.right_or_first + node.count;
      for (int i = node.right_or_first; i < end; ++i) {
        const IndexedBox3D& it = _items[static_cast<std::size_t>(i)];
        if (it.cond_id == exclude_cond) continue;
        const double d = box_signed_linf_dist(px, py, pz, it.box);
        if (d < best.dist) {
          best.dist = d;
          best.cond_id = it.cond_id;
          best.tag = it.box.tag;
          best.item_idx = i;
        }
      }
    } else {
      const int lc = u + 1;
      const int rc = node.right_or_first;
      const double dl = box_signed_linf_dist(px, py, pz, _nodes[static_cast<std::size_t>(lc)].bbox);
      const double dr = box_signed_linf_dist(px, py, pz, _nodes[static_cast<std::size_t>(rc)].bbox);

      if (dl <= dr) {
        if (dr < best.dist) {
          stack[sp] = rc;
          dist_stack[sp] = dr;
          ++sp;
        }
        if (dl < best.dist) {
          stack[sp] = lc;
          dist_stack[sp] = dl;
          ++sp;
        }
      } else {
        if (dl < best.dist) {
          stack[sp] = dl < best.dist ? lc : lc;
          dist_stack[sp] = dl;
          ++sp;
        }
        if (dr < best.dist) {
          stack[sp] = rc;
          dist_stack[sp] = dr;
          ++sp;
        }
      }
    }
  }

  return best;
}

}  // namespace sfs::internal
