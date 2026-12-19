#include "SpatialIndex.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

#include "sfs/core/Status.hpp"

namespace sfs::frw {

double signed_linf_dist(Point3D p, const Box3D& box) {
  return internal::box_signed_linf_dist(p.x, p.y, p.z, box);
}

void SpatialIndex3D::init_bounds_and_dielectrics(const Scene3D& scene,
                                                 double kill_radius_factor,
                                                 Box3D& out_cond_bounds,
                                                 bool& out_has_boxes) {
  _interfaces.clear();
  _diel_pairs.clear();

  double min_x = std::numeric_limits<double>::infinity();
  double max_x = -std::numeric_limits<double>::infinity();
  double min_y = std::numeric_limits<double>::infinity();
  double max_y = -std::numeric_limits<double>::infinity();
  double min_z = std::numeric_limits<double>::infinity();
  double max_z = -std::numeric_limits<double>::infinity();
  double cond_min_z = std::numeric_limits<double>::infinity();
  double cond_max_z = -std::numeric_limits<double>::infinity();
  double gnd_z = std::numeric_limits<double>::infinity();

  for (const DielectricLayer& layer : scene.dielectric_layers) {
    gnd_z = std::min(gnd_z, layer.z0);
    min_z = std::min(min_z, layer.z0);
    max_z = std::max(max_z, layer.z1);
  }

  out_has_boxes = false;
  auto accumulate_box = [&](const Box3D& b) {
    out_has_boxes = true;
    min_x = std::min(min_x, b.xl);
    max_x = std::max(max_x, b.xr);
    min_y = std::min(min_y, b.yl);
    max_y = std::max(max_y, b.yr);
    min_z = std::min(min_z, b.zl);
    max_z = std::max(max_z, b.zr);
    cond_min_z = std::min(cond_min_z, b.zl);
    cond_max_z = std::max(cond_max_z, b.zr);
    gnd_z = std::min(gnd_z, b.zl);
  };

  for (const Conductor3D& cond : scene.conductors) {
    for (const Box3D& b : cond.blocks) {
      accumulate_box(b);
    }
    for (const Box3D& s : cond.shield_blocks) {
      accumulate_box(s);
    }
  }
  for (const Box3D& g : scene.ground_shields) {
    accumulate_box(g);
  }

  if (out_has_boxes) {
    _ground_z = std::isfinite(gnd_z) ? gnd_z : min_z;
    _scene_center = {
        0.5 * (min_x + max_x),
        0.5 * (min_y + max_y),
        0.5 * (min_z + max_z),
    };
    const double max_span = std::max({max_x - min_x, max_y - min_y, max_z - min_z, 1.0});
    _kill_radius = kill_radius_factor * max_span;
    out_cond_bounds = Box3D(min_x, min_y, cond_min_z, max_x, max_y, cond_max_z);
  } else {
    _ground_z = std::isfinite(gnd_z) ? gnd_z : 0.0;
    _scene_center = {};
    _kill_radius = 100.0;
    out_cond_bounds = {};
  }

  if (!scene.dielectric_layers.empty()) {
    std::vector<DielectricLayer> sorted_layers = scene.dielectric_layers;
    std::sort(sorted_layers.begin(), sorted_layers.end(),
              [](const DielectricLayer& a, const DielectricLayer& b) { return a.z0 < b.z0; });

    auto register_pair = [&](double er_lo, double er_hi) -> int {
      const double rho = er_hi / er_lo;
      for (std::size_t i = 0; i < _diel_pairs.size(); ++i) {
        const double existing_rho = _diel_pairs[i].er_above / _diel_pairs[i].er_below;
        if (std::abs(existing_rho - rho) <= 1e-6 * std::max(1.0, rho)) {
          return static_cast<int>(i);
        }
      }
      _diel_pairs.push_back({er_lo, er_hi});
      return static_cast<int>(_diel_pairs.size() - 1);
    };

    for (std::size_t i = 0; i + 1 < sorted_layers.size(); ++i) {
      const DielectricLayer& lo = sorted_layers[i];
      const DielectricLayer& hi = sorted_layers[i + 1];
      if (std::abs(hi.z0 - lo.z1) <= 1e-7 && std::abs(hi.er - lo.er) > 1e-9) {
        const double z_int = 0.5 * (lo.z1 + hi.z0);
        const int pid = register_pair(lo.er, hi.er);
        _interfaces.push_back({z_int, lo.er, hi.er, pid});
      }
    }

    const DielectricLayer& top = sorted_layers.back();
    if (std::abs(scene.background_er - top.er) > 1e-9) {
      const int pid = register_pair(top.er, scene.background_er);
      _interfaces.push_back({top.z1, top.er, scene.background_er, pid});
    }
  }

  _z_lut.fill({0, 0});
  if (!_interfaces.empty() && _interfaces.size() < 65535u) {
    const int n_if = static_cast<int>(_interfaces.size());
    _z_lut_min = _interfaces.front().z - 0.25;
    const double z_lut_max = _interfaces.back().z + 0.25;
    const double span = std::max(1e-6, z_lut_max - _z_lut_min);
    const double dz = span / static_cast<double>(kZLutBins);
    _z_lut_inv_dz = static_cast<double>(kZLutBins) / span;

    auto find_hi = [&](double z_val) -> int {
      const auto it = std::lower_bound(
          _interfaces.begin(),
          _interfaces.end(),
          z_val,
          [](const DielectricInterface& a, double zv) { return a.z < zv; });
      return static_cast<int>(it - _interfaces.begin());
    };

    for (int b = 0; b < kZLutBins; ++b) {
      const int hi_lo = (b == 0) ? 0 : find_hi(_z_lut_min + static_cast<double>(b) * dz - 1e-9);
      const int hi_hi =
          (b == kZLutBins - 1) ? n_if : find_hi(_z_lut_min + static_cast<double>(b + 1) * dz + 1e-9);
      const int kb = std::max(0, hi_lo - 2);
      const int ke = std::min(n_if, hi_hi + 2);
      _z_lut[static_cast<std::size_t>(b)] = {
          static_cast<std::uint16_t>(kb),
          static_cast<std::uint16_t>(ke),
      };
    }
  }
}

SpatialIndex3D::SpatialIndex3D(const Scene3D& scene,
                               bool ground_bottom,
                               double kill_radius_factor,
                               int octree_max_depth,
                               int octree_leaf_max_cands)
    : _ground_bottom(ground_bottom) {
  Box3D cond_bounds{};
  bool has_boxes = false;
  init_bounds_and_dielectrics(scene, kill_radius_factor, cond_bounds, has_boxes);
  if (!has_boxes) {
    return;
  }

  std::vector<internal::IndexedBox3D> raw_items;
  raw_items.reserve(scene.total_conductor_blocks() + scene.ground_shields.size());

  const int n_cond = static_cast<int>(scene.conductors.size());
  for (int cid = 0; cid < n_cond; ++cid) {
    const auto& cond = scene.conductors[static_cast<std::size_t>(cid)];
    const auto& blks = cond.blocks;
    for (std::size_t bi = 0; bi < blks.size(); ++bi) {
      raw_items.push_back({blks[bi], cid, static_cast<int>(bi)});
    }
    const auto& shlds = cond.shield_blocks;
    for (std::size_t si = 0; si < shlds.size(); ++si) {
      raw_items.push_back({shlds[si], cid, static_cast<int>(blks.size() + si)});
    }
  }
  for (std::size_t gi = 0; gi < scene.ground_shields.size(); ++gi) {
    raw_items.push_back({scene.ground_shields[gi], -2, static_cast<int>(gi)});
  }

  _bvh.build(raw_items, /*leaf_max_items=*/6, /*enable_chopping=*/true);

  if (_bvh.num_items() >= 32) {
    double top_z = cond_bounds.zr;
    if (!_interfaces.empty()) {
      top_z = std::max(top_z, _interfaces.back().z);
    }
    const double raw_sx = std::max(0.5, cond_bounds.xr - cond_bounds.xl);
    const double raw_sy = std::max(0.5, cond_bounds.yr - cond_bounds.yl);
    const double raw_sz = std::max(0.5, top_z - _ground_z);
    const double pad_xy = std::max(0.5, 0.12 * std::max(raw_sx, raw_sy));
    const double pad_z = std::max(0.5, 0.35 * raw_sz);

    const Box3D oct_domain(
        cond_bounds.xl - pad_xy,
        cond_bounds.yl - pad_xy,
        _ground_bottom ? _ground_z : (cond_bounds.zl - pad_z),
        cond_bounds.xr + pad_xy,
        cond_bounds.yr + pad_xy,
        top_z + pad_z);

    int effective_max_depth = octree_max_depth;
    const std::size_t n_items = _bvh.num_items();
    const int target_leaf = std::max(4, octree_leaf_max_cands);
    if (n_items > static_cast<std::size_t>(target_leaf) * 64u) {
      const double ratio = static_cast<double>(n_items) / static_cast<double>(target_leaf);
      const int adaptive_depth = static_cast<int>(std::ceil(0.5 * std::log2(ratio))) + 3;
      effective_max_depth = std::max(effective_max_depth, std::min(12, adaptive_depth));
    }

    internal::OctreeBuildConfig oct_cfg;
    oct_cfg.max_depth = effective_max_depth;
    oct_cfg.leaf_max_cands = octree_leaf_max_cands;
    oct_cfg.ground_bottom = _ground_bottom;
    oct_cfg.ground_z = _ground_z;
    _octree.build(_bvh, oct_domain, oct_cfg);
  }
}

void SpatialIndex3D::restore_prebuilt(const Scene3D& scene,
                                      bool ground_bottom,
                                      double kill_radius_factor,
                                      internal::FlatBvh3D bvh,
                                      internal::OctreeCand3D octree) {
  _ground_bottom = ground_bottom;
  Box3D cond_bounds{};
  bool has_boxes = false;
  init_bounds_and_dielectrics(scene, kill_radius_factor, cond_bounds, has_boxes);

  if (has_boxes && bvh.empty()) {
    throw_status_error(Status::error(
        ErrorCode::InvalidGeometry,
        "sfs::frw::SpatialIndex3D::restore_prebuilt(): empty BVH for non-empty scene"));
  }
  _bvh = std::move(bvh);
  _octree = std::move(octree);
}

double SpatialIndex3D::avg_candidates_per_cell() const noexcept {
  if (!_octree.empty()) {
    return _octree.avg_candidates_per_leaf();
  }
  return static_cast<double>(_bvh.num_items());
}

CubeQueryResult SpatialIndex3D::query_max_empty_cube(Point3D p, int exclude_cond) const {
  CubeQueryResult res;

  const double dist_center = std::max({
      std::abs(p.x - _scene_center.x),
      std::abs(p.y - _scene_center.y),
      std::abs(p.z - _scene_center.z),
  });
  if (dist_center > _kill_radius) {
    res.escaped = true;
    return res;
  }

  double min_d = std::numeric_limits<double>::infinity();
  int nearest_cid = -1;
  int nearest_tag = 0;
  bool hit_gnd = false;
  bool hit_shield = false;

  const auto& items = _bvh.items();

  if (exclude_cond < 0 && _octree.contains(p.x, p.y, p.z)) {
    const std::span<const int> cands = _octree.lookup_candidates(p.x, p.y, p.z);
    for (int idx : cands) {
      const internal::IndexedBox3D& it = items[static_cast<std::size_t>(idx)];
      const double d = internal::box_signed_linf_dist(p.x, p.y, p.z, it.box);
      if (d < min_d) {
        min_d = d;
        if (it.cond_id >= 0) {
          nearest_cid = it.cond_id;
          nearest_tag = it.box.tag;
          hit_gnd = false;
          hit_shield = false;
        } else {
          nearest_cid = -1;
          nearest_tag = it.box.tag;
          hit_gnd = true;
          hit_shield = true;
        }
      }
    }
  } else if (items.size() < 32) {
    for (const internal::IndexedBox3D& it : items) {
      if (it.cond_id == exclude_cond) continue;
      const double d = internal::box_signed_linf_dist(p.x, p.y, p.z, it.box);
      if (d < min_d) {
        min_d = d;
        if (it.cond_id >= 0) {
          nearest_cid = it.cond_id;
          nearest_tag = it.box.tag;
          hit_gnd = false;
          hit_shield = false;
        } else {
          nearest_cid = -1;
          nearest_tag = it.box.tag;
          hit_gnd = true;
          hit_shield = true;
        }
      }
    }
  } else {
    const double init_ub =
        _ground_bottom ? ((p.z - _ground_z) + 1e-9) : std::numeric_limits<double>::infinity();
    const internal::NearestBoxHit3D hit =
        _bvh.query_nearest_linf(p.x, p.y, p.z, exclude_cond, init_ub);
    if (hit.item_idx >= 0) {
      min_d = hit.dist;
      if (hit.cond_id >= 0) {
        nearest_cid = hit.cond_id;
        nearest_tag = hit.tag;
        hit_gnd = false;
        hit_shield = false;
      } else {
        nearest_cid = -1;
        nearest_tag = hit.tag;
        hit_gnd = true;
        hit_shield = true;
      }
    }
  }

  if (_ground_bottom) {
    const double dz_gnd = p.z - _ground_z;
    if (dz_gnd < min_d) {
      min_d = dz_gnd;
      nearest_cid = -1;
      nearest_tag = 0;
      hit_gnd = true;
      hit_shield = false;
    }
  }

  res.half_side = std::max(0.0, min_d);
  res.nearest_cond_id = nearest_cid;
  res.nearest_tag = nearest_tag;
  res.hit_ground = hit_gnd;
  res.hit_ground_shield = hit_shield;
  return res;
}

TransitionCubeQuery SpatialIndex3D::query_transition_cube(Point3D p,
                                                          int diel_z_slots,
                                                          int exclude_cond) const {
  TransitionCubeQuery out;
  out.raw_obstacle = query_max_empty_cube(p, exclude_cond);
  out.base = out.raw_obstacle;
  if (out.base.escaped || out.base.half_side <= 0.0 || _interfaces.empty()) {
    return out;
  }

  const int nz = std::max(4, diel_z_slots);
  const double inv_nz = 1.0 / static_cast<double>(nz);

  int k_beg = 0;
  int k_end = static_cast<int>(_interfaces.size());
  if (_interfaces.size() < 65535u) {
    const int b = std::clamp(
        static_cast<int>((p.z - _z_lut_min) * _z_lut_inv_dz), 0, kZLutBins - 1);
    const ZLutRange zr = _z_lut[static_cast<std::size_t>(b)];
    k_beg = static_cast<int>(zr.k_beg);
    k_end = static_cast<int>(zr.k_end);
  } else {
    const auto it_hi = std::lower_bound(
        _interfaces.begin(),
        _interfaces.end(),
        p.z,
        [](const DielectricInterface& a, double z_val) { return a.z < z_val; });
    const int hi = static_cast<int>(it_hi - _interfaces.begin());
    k_beg = std::max(0, hi - 2);
    k_end = std::min(k_end, hi + 2);
  }

  int idx1 = k_beg;
  double d1 = std::abs(p.z - _interfaces[static_cast<std::size_t>(k_beg)].z);
  double d2 = std::numeric_limits<double>::infinity();

  for (int k = k_beg + 1; k < k_end; ++k) {
    const double d = std::abs(p.z - _interfaces[static_cast<std::size_t>(k)].z);
    if (d < d1) {
      d2 = d1;
      d1 = d;
      idx1 = k;
    } else if (d < d2) {
      d2 = d;
    }
  }

  const double r_orig = out.base.half_side;
  double r = r_orig;
  if (d2 < r) {
    r = d2;
    out.base.half_side = r;
    out.base.nearest_cond_id = -1;
    out.base.nearest_tag = 0;
    out.base.hit_ground = false;
    out.base.hit_ground_shield = false;
  }

  if (d1 >= r) {
    return out;
  }

  const DielectricInterface& iface = _interfaces[static_cast<std::size_t>(idx1)];
  const double z1 = iface.z;
  const double eta = 0.5 + (z1 - p.z) / (2.0 * r);

  if (eta < inv_nz || eta > 1.0 - inv_nz) {
    out.base.half_side = d1;
    out.base.nearest_cond_id = -1;
    out.base.nearest_tag = 0;
    out.base.hit_ground = false;
    out.base.hit_ground_shield = false;
    out.is_layered = false;
    return out;
  }

  const int mid = nz / 2;
  if (std::abs(eta - 0.5) < inv_nz) {
    out.is_layered = true;
    out.pair_id = iface.pair_id;
    const double pos = eta * static_cast<double>(nz);
    if (std::abs(pos - static_cast<double>(mid)) <= 1e-12) {
      out.slot_lo = mid;
      out.slot_hi = mid;
      out.blend_alpha = 0.0;
    } else if (pos < static_cast<double>(mid)) {
      out.slot_lo = mid - 1;
      out.slot_hi = mid;
      out.blend_alpha = pos - static_cast<double>(mid - 1);
    } else {
      out.slot_lo = mid;
      out.slot_hi = mid + 1;
      out.blend_alpha = pos - static_cast<double>(mid);
    }
    return out;
  }

  int k = mid;
  double r_shrunk = r;
  if (z1 < p.z) {
    k = static_cast<int>(std::floor(eta * static_cast<double>(nz) + 1e-12));
    k = std::clamp(k, 1, mid - 1);
    r_shrunk = (p.z - z1) / (1.0 - 2.0 * static_cast<double>(k) * inv_nz);
  } else {
    k = static_cast<int>(std::ceil(eta * static_cast<double>(nz) - 1e-12));
    k = std::clamp(k, mid + 1, nz - 1);
    r_shrunk = (z1 - p.z) / (2.0 * static_cast<double>(k) * inv_nz - 1.0);
  }

  r_shrunk = std::min(r, r_shrunk);
  out.base.half_side = r_shrunk;
  if (r_shrunk < r_orig - 1e-12) {
    out.base.nearest_cond_id = -1;
    out.base.nearest_tag = 0;
    out.base.hit_ground = false;
    out.base.hit_ground_shield = false;
  }
  out.is_layered = true;
  out.pair_id = iface.pair_id;
  out.slot_lo = k;
  out.slot_hi = k;
  out.blend_alpha = 0.0;
  return out;
}

}  // namespace sfs::frw
