#include "OctreeCand3D.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace sfs::internal {

namespace {

inline double cell_box_upper_linf(const Box3D& cell, const Box3D& b) noexcept {
  const double ux = std::max(b.xl - cell.xl, cell.xr - b.xr);
  const double uy = std::max(b.yl - cell.yl, cell.yr - b.yr);
  const double uz = std::max(b.zl - cell.zl, cell.zr - b.zr);
  return std::max({ux, uy, uz});
}

inline double cell_box_lower_linf(const Box3D& cell, const Box3D& b) noexcept {
  const double lx = std::max(b.xl - cell.xr, cell.xl - b.xr);
  const double ly = std::max(b.yl - cell.yr, cell.yl - b.yr);
  const double lz = std::max(b.zl - cell.zr, cell.zl - b.zr);
  return std::max({lx, ly, lz});
}

inline bool should_split_xy_only(const Box3D& cell) noexcept {
  const double dx = cell.xr - cell.xl;
  const double dy = cell.yr - cell.yl;
  const double dz = cell.zr - cell.zl;
  return dz <= 0.45 * std::max(dx, dy);
}

inline Box3D child_sub_box(const Box3D& parent, int child, bool xy_only) noexcept {
  const double mx = 0.5 * (parent.xl + parent.xr);
  const double my = 0.5 * (parent.yl + parent.yr);
  if (xy_only) {
    return Box3D(
        (child & 1) ? mx : parent.xl,
        (child & 2) ? my : parent.yl,
        parent.zl,
        (child & 1) ? parent.xr : mx,
        (child & 2) ? parent.yr : my,
        parent.zr);
  }
  const double mz = 0.5 * (parent.zl + parent.zr);
  return Box3D(
      (child & 1) ? mx : parent.xl,
      (child & 2) ? my : parent.yl,
      (child & 4) ? mz : parent.zl,
      (child & 1) ? parent.xr : mx,
      (child & 2) ? parent.yr : my,
      (child & 4) ? parent.zr : mz);
}

void compute_cell_pruned_candidates(const FlatBvh3D& bvh,
                                    const Box3D& cell,
                                    const OctreeBuildConfig& cfg,
                                    std::vector<int>& scratch_hits,
                                    std::vector<int>& out_cands,
                                    double& out_min_lower_dist) {
  double u_bound = cfg.ground_bottom ? std::max(0.0, cell.zr - cfg.ground_z)
                                     : std::numeric_limits<double>::infinity();

  const double cx = 0.5 * (cell.xl + cell.xr);
  const double cy = 0.5 * (cell.yl + cell.yr);
  const double cz = 0.5 * (cell.zl + cell.zr);

  const NearestBoxHit3D center_hit = bvh.query_nearest_linf(cx, cy, cz);
  if (center_hit.item_idx >= 0) {
    const Box3D& hb = bvh.items()[static_cast<std::size_t>(center_hit.item_idx)].box;
    u_bound = std::min(u_bound, cell_box_upper_linf(cell, hb));
  }

  const double r_ext = std::max(0.0, u_bound) + 1e-9;
  const Box3D search_region(
      cell.xl - r_ext,
      cell.yl - r_ext,
      cell.zl - r_ext,
      cell.xr + r_ext,
      cell.yr + r_ext,
      cell.zr + r_ext);

  scratch_hits.clear();
  const auto* base_ptr = bvh.items().data();
  bvh.query_aabb(search_region, [&](const IndexedBox3D& it) {
    const int idx = static_cast<int>(&it - base_ptr);
    scratch_hits.push_back(idx);
    const double ub = cell_box_upper_linf(cell, it.box);
    if (ub < u_bound) {
      u_bound = ub;
    }
  });

  out_cands.clear();
  double min_lower = cfg.ground_bottom ? std::max(0.0, cell.zl - cfg.ground_z)
                                       : std::numeric_limits<double>::infinity();
  const double thresh = u_bound + 1e-9;
  for (int idx : scratch_hits) {
    const Box3D& b = base_ptr[idx].box;
    const double lb = cell_box_lower_linf(cell, b);
    if (lb <= thresh) {
      out_cands.push_back(idx);
      if (lb < min_lower) {
        min_lower = lb;
      }
    }
  }
  std::sort(out_cands.begin(), out_cands.end());
  out_min_lower_dist = min_lower;
}

void filter_child_pruned_candidates(const IndexedBox3D* base_ptr,
                                    const std::vector<int>& parent_cands,
                                    const Box3D& cell,
                                    const OctreeBuildConfig& cfg,
                                    std::vector<int>& out_cands,
                                    double& out_min_lower_dist) {
  double u_bound = cfg.ground_bottom ? std::max(0.0, cell.zr - cfg.ground_z)
                                     : std::numeric_limits<double>::infinity();
  for (int idx : parent_cands) {
    const double ub = cell_box_upper_linf(cell, base_ptr[idx].box);
    if (ub < u_bound) {
      u_bound = ub;
    }
  }

  out_cands.clear();
  double min_lower = cfg.ground_bottom ? std::max(0.0, cell.zl - cfg.ground_z)
                                       : std::numeric_limits<double>::infinity();
  const double thresh = u_bound + 1e-9;
  for (int idx : parent_cands) {
    const double lb = cell_box_lower_linf(cell, base_ptr[idx].box);
    if (lb <= thresh) {
      out_cands.push_back(idx);
      if (lb < min_lower) {
        min_lower = lb;
      }
    }
  }
  out_min_lower_dist = min_lower;
}

struct SubtreeBuffer {
  std::vector<OctNode3D> nodes;
  std::vector<int> cands;
  std::size_t num_leaves = 0;
  std::vector<int> scratch_hits;
  std::vector<std::vector<int>> depth_cands;
};

void build_adaptive_subtree_from_cands(const IndexedBox3D* base_ptr,
                                       const OctreeBuildConfig& cfg,
                                       int node_idx,
                                       const Box3D& cell,
                                       int depth,
                                       double min_lower_dist,
                                       int parent_cand_count,
                                       SubtreeBuffer& buf) {
  const std::vector<int>& cur_cands = buf.depth_cands[static_cast<std::size_t>(depth)];
  const int cnt = static_cast<int>(cur_cands.size());
  const double cell_span = std::max({cell.xr - cell.xl, cell.yr - cell.yl, cell.zr - cell.zl});

  // Stop subdividing in empty far-field/high-z space (where hop cube radius >= min_lower_dist > 0.5 * cell_span)
  // or when L-inf distance ties cause candidate pruning to plateau.
  const bool empty_horizon_reached = (min_lower_dist > 0.5 * cell_span);
  const bool empty_tie_plateau =
      (depth >= 5 && min_lower_dist > 0.0 && parent_cand_count > 0 && cnt * 10 >= parent_cand_count * 8);
  const bool dense_cluster_plateau =
      (depth >= 8 && parent_cand_count > 0 && cnt * 20 >= parent_cand_count * 19);

  if (depth >= cfg.max_depth || cnt <= cfg.leaf_max_cands ||
      empty_horizon_reached || empty_tie_plateau || dense_cluster_plateau) {
    const int cand_off = static_cast<int>(buf.cands.size());
    buf.cands.insert(buf.cands.end(), cur_cands.begin(), cur_cands.end());
    buf.nodes[static_cast<std::size_t>(node_idx)] = {cand_off, cnt};
    ++buf.num_leaves;
    return;
  }

  const bool xy_only = should_split_xy_only(cell);
  const int n_children = xy_only ? 4 : 8;
  const int tag_kind = xy_only ? -2 : -1;

  const int child_base = static_cast<int>(buf.nodes.size());
  buf.nodes.resize(buf.nodes.size() + static_cast<std::size_t>(n_children));
  buf.nodes[static_cast<std::size_t>(node_idx)] = {child_base, tag_kind};

  for (int c = 0; c < n_children; ++c) {
    const Box3D sub_box = child_sub_box(cell, c, xy_only);
    double child_min_lower = 0.0;
    filter_child_pruned_candidates(
        base_ptr,
        buf.depth_cands[static_cast<std::size_t>(depth)],
        sub_box,
        cfg,
        buf.depth_cands[static_cast<std::size_t>(depth + 1)],
        child_min_lower);
    build_adaptive_subtree_from_cands(
        base_ptr, cfg, child_base + c, sub_box, depth + 1, child_min_lower, cnt, buf);
  }
}

void validate_octree_recursive(const std::vector<OctNode3D>& nodes,
                               int n_cands,
                               int u,
                               std::vector<unsigned char>& visited,
                               std::size_t& leaf_count) {
  if (u < 0 || static_cast<std::size_t>(u) >= nodes.size()) {
    throw std::invalid_argument("sfs::internal::OctreeCand3D::restore(): node index out of range");
  }
  if (visited[static_cast<std::size_t>(u)] != 0) {
    throw std::invalid_argument("sfs::internal::OctreeCand3D::restore(): cycle or shared node");
  }
  visited[static_cast<std::size_t>(u)] = 1;

  const OctNode3D& nd = nodes[static_cast<std::size_t>(u)];
  if (nd.cand_count < -2) {
    throw std::invalid_argument("sfs::internal::OctreeCand3D::restore(): invalid cand_count");
  }
  if (nd.cand_count >= 0) {
    if (nd.first_child_or_cand < 0 || nd.first_child_or_cand + nd.cand_count > n_cands) {
      throw std::invalid_argument(
          "sfs::internal::OctreeCand3D::restore(): leaf candidate slice out of range");
    }
    ++leaf_count;
    return;
  }

  const int n_children = (nd.cand_count == -2) ? 4 : 8;
  const int base = nd.first_child_or_cand;
  if (base <= u || static_cast<std::size_t>(base + n_children - 1) >= nodes.size()) {
    throw std::invalid_argument("sfs::internal::OctreeCand3D::restore(): invalid octree child block");
  }
  for (int c = 0; c < n_children; ++c) {
    validate_octree_recursive(nodes, n_cands, base + c, visited, leaf_count);
  }
}

}  // namespace

void OctreeCand3D::clear() noexcept {
  _bounds = {};
  _nodes.clear();
  _cands.clear();
  _num_leaves = 0;
}

void OctreeCand3D::build(const FlatBvh3D& bvh,
                         const Box3D& domain,
                         const OctreeBuildConfig& raw_cfg) {
  clear();
  if (bvh.empty()) {
    return;
  }

  _bounds = domain;
  OctreeBuildConfig cfg = raw_cfg;
  cfg.max_depth = std::clamp(cfg.max_depth, 1, 16);
  cfg.leaf_max_cands = std::max(4, cfg.leaf_max_cands);

  const std::size_t n_items = bvh.num_items();
  int min_depth = 1;
  if (n_items >= 131072) {
    min_depth = 5;
  } else if (n_items >= 16384) {
    min_depth = 4;
  } else if (n_items >= 2048) {
    min_depth = 3;
  } else if (n_items >= 256) {
    min_depth = 2;
  }
  min_depth = std::min(min_depth, cfg.max_depth);

  struct CoarseTask {
    int skeleton_node_idx = 0;
    Box3D box{};
  };

  _nodes.push_back({0, 0});
  std::vector<CoarseTask> level_tasks{{0, _bounds}};

  for (int d = 0; d < min_depth; ++d) {
    std::vector<CoarseTask> next_tasks;
    next_tasks.reserve(level_tasks.size() * 8);
    for (const CoarseTask& tk : level_tasks) {
      const bool xy_only = should_split_xy_only(tk.box);
      const int n_children = xy_only ? 4 : 8;
      const int tag_kind = xy_only ? -2 : -1;

      const int child_base = static_cast<int>(_nodes.size());
      _nodes.resize(_nodes.size() + static_cast<std::size_t>(n_children));
      _nodes[static_cast<std::size_t>(tk.skeleton_node_idx)] = {child_base, tag_kind};
      for (int c = 0; c < n_children; ++c) {
        next_tasks.push_back({child_base + c, child_sub_box(tk.box, c, xy_only)});
      }
    }
    level_tasks = std::move(next_tasks);
  }

  const int n_tasks = static_cast<int>(level_tasks.size());
  std::vector<SubtreeBuffer> subtrees(static_cast<std::size_t>(n_tasks));
  const IndexedBox3D* base_ptr = bvh.items().data();

  #pragma omp parallel for schedule(dynamic, 4)
  for (int t = 0; t < n_tasks; ++t) {
    SubtreeBuffer& sb = subtrees[static_cast<std::size_t>(t)];
    sb.nodes.push_back({0, 0});
    sb.depth_cands.resize(static_cast<std::size_t>(cfg.max_depth + 1));
    const Box3D& root_box = level_tasks[static_cast<std::size_t>(t)].box;
    double root_min_lower = 0.0;
    compute_cell_pruned_candidates(
        bvh, root_box, cfg, sb.scratch_hits, sb.depth_cands[static_cast<std::size_t>(min_depth)], root_min_lower);
    build_adaptive_subtree_from_cands(base_ptr, cfg, 0, root_box, min_depth, root_min_lower, 0, sb);
  }

  std::size_t extra_nodes = 0;
  std::size_t total_cands = 0;
  std::size_t total_leaves = 0;
  for (const SubtreeBuffer& sb : subtrees) {
    extra_nodes += (sb.nodes.size() - 1);
    total_cands += sb.cands.size();
    total_leaves += sb.num_leaves;
  }

  constexpr std::size_t kMaxInt32Count = static_cast<std::size_t>(std::numeric_limits<int>::max() - 16);
  if (_nodes.size() + extra_nodes > kMaxInt32Count || total_cands > kMaxInt32Count) {
    clear();
    return;
  }

  _nodes.reserve(_nodes.size() + extra_nodes);
  _cands.reserve(total_cands);

  for (int t = 0; t < n_tasks; ++t) {
    const SubtreeBuffer& sb = subtrees[static_cast<std::size_t>(t)];
    const int skel_idx = level_tasks[static_cast<std::size_t>(t)].skeleton_node_idx;
    const int cand_base = static_cast<int>(_cands.size());
    _cands.insert(_cands.end(), sb.cands.begin(), sb.cands.end());

    const OctNode3D sub_root = sb.nodes[0];
    if (sub_root.cand_count >= 0) {
      _nodes[static_cast<std::size_t>(skel_idx)] = {
          cand_base + sub_root.first_child_or_cand,
          sub_root.cand_count,
      };
    } else {
      const int node_offset = static_cast<int>(_nodes.size()) - 1;
      _nodes[static_cast<std::size_t>(skel_idx)] = {
          sub_root.first_child_or_cand + node_offset,
          sub_root.cand_count,
      };
      for (std::size_t j = 1; j < sb.nodes.size(); ++j) {
        OctNode3D nd = sb.nodes[j];
        if (nd.cand_count >= 0) {
          nd.first_child_or_cand += cand_base;
        } else {
          nd.first_child_or_cand += node_offset;
        }
        _nodes.push_back(nd);
      }
    }
  }

  _num_leaves = total_leaves;
}

void OctreeCand3D::restore(const Box3D& bounds,
                           std::vector<OctNode3D> nodes,
                           std::vector<int> cands,
                           int num_bvh_items) {
  if (nodes.empty()) {
    if (!cands.empty()) {
      throw std::invalid_argument(
          "sfs::internal::OctreeCand3D::restore(): non-empty cands on empty octree");
    }
    clear();
    return;
  }
  if (!(std::isfinite(bounds.xl) && std::isfinite(bounds.xr) && bounds.xr > bounds.xl &&
        std::isfinite(bounds.yl) && std::isfinite(bounds.yr) && bounds.yr > bounds.yl &&
        std::isfinite(bounds.zl) && std::isfinite(bounds.zr) && bounds.zr > bounds.zl)) {
    throw std::invalid_argument("sfs::internal::OctreeCand3D::restore(): invalid octree bounds");
  }
  for (int idx : cands) {
    if (idx < 0 || idx >= num_bvh_items) {
      throw std::invalid_argument(
          "sfs::internal::OctreeCand3D::restore(): candidate index out of range");
    }
  }

  std::vector<unsigned char> visited(nodes.size(), 0);
  std::size_t leaf_cnt = 0;
  validate_octree_recursive(nodes, static_cast<int>(cands.size()), 0, visited, leaf_cnt);
  for (unsigned char v : visited) {
    if (v == 0) {
      throw std::invalid_argument("sfs::internal::OctreeCand3D::restore(): unreachable octree node");
    }
  }

  _bounds = bounds;
  _nodes = std::move(nodes);
  _cands = std::move(cands);
  _num_leaves = leaf_cnt;
}

}  // namespace sfs::internal
