#include "GaussianSurface.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace sfs::frw {

namespace {

double lookup_eps_at_z_3d(
    const std::vector<DielectricLayer>& layers, double z, double background_er) {
  for (const DielectricLayer& layer : layers) {
    if (z >= layer.z0 && z <= layer.z1) {
      return EPS0 * layer.er;
    }
  }
  if (!layers.empty()) {
    double min_z0 = layers.front().z0;
    double er_bot = layers.front().er;
    for (const DielectricLayer& layer : layers) {
      if (layer.z0 < min_z0) {
        min_z0 = layer.z0;
        er_bot = layer.er;
      }
    }
    if (z < min_z0) {
      return EPS0 * er_bot;
    }
  }
  return EPS0 * background_er;
}

struct Rect2D {
  double u0 = 0.0;
  double u1 = 0.0;
  double v0 = 0.0;
  double v1 = 0.0;
};

void subtract_rect_2d(std::vector<Rect2D>& rects, double b_u0, double b_u1, double b_v0, double b_v1) {
  constexpr double kEps = 1e-11;
  std::vector<Rect2D> next;
  next.reserve(rects.size() + 3);

  for (const Rect2D& r : rects) {
    const double cu0 = std::max(r.u0, b_u0);
    const double cu1 = std::min(r.u1, b_u1);
    const double cv0 = std::max(r.v0, b_v0);
    const double cv1 = std::min(r.v1, b_v1);

    if (cu1 <= cu0 + kEps || cv1 <= cv0 + kEps) {
      next.push_back(r);
      continue;
    }

    if (cu0 > r.u0 + kEps) next.push_back({r.u0, cu0, r.v0, r.v1});
    if (r.u1 > cu1 + kEps) next.push_back({cu1, r.u1, r.v0, r.v1});
    if (cv0 > r.v0 + kEps) next.push_back({cu0, cu1, r.v0, cv0});
    if (r.v1 > cv1 + kEps) next.push_back({cu0, cu1, cv1, r.v1});
  }
  rects = std::move(next);
}

inline double point_box_dist_sq(const Point3D& p, const Box3D& b) noexcept {
  const double dx = (p.x < b.xl) ? (b.xl - p.x) : ((p.x > b.xr) ? (p.x - b.xr) : 0.0);
  const double dy = (p.y < b.yl) ? (b.yl - p.y) : ((p.y > b.yr) ? (p.y - b.yr) : 0.0);
  const double dz = (p.z < b.zl) ? (b.zl - p.z) : ((p.z > b.zr) ? (p.z - b.zr) : 0.0);
  return dx * dx + dy * dy + dz * dz;
}

inline double rect_box_min_dist_sq(const Box3D& r, const Box3D& b) noexcept {
  const double dx = std::max({0.0, r.xl - b.xr, b.xl - r.xr});
  const double dy = std::max({0.0, r.yl - b.yr, b.yl - r.yr});
  const double dz = std::max({0.0, r.zl - b.zr, b.zl - r.zr});
  return dx * dx + dy * dy + dz * dz;
}

inline double rect_box_max_dist_sq(const Box3D& r, const Box3D& b) noexcept {
  const double dx = std::max({0.0, b.xl - r.xl, r.xr - b.xr});
  const double dy = std::max({0.0, b.yl - r.yl, r.yr - b.yr});
  const double dz = std::max({0.0, b.zl - r.zl, r.zr - b.zr});
  return dx * dx + dy * dy + dz * dz;
}

inline double rect_area_3d(const Box3D& r, AxisDir dir) noexcept {
  if (dir == AxisDir::XN || dir == AxisDir::XP) {
    return (r.yr - r.yl) * (r.zr - r.zl);
  }
  if (dir == AxisDir::YN || dir == AxisDir::YP) {
    return (r.xr - r.xl) * (r.zr - r.zl);
  }
  return (r.xr - r.xl) * (r.yr - r.yl);
}

inline Point3D rect_center_3d(const Box3D& r) noexcept {
  return {0.5 * (r.xl + r.xr), 0.5 * (r.yl + r.yr), 0.5 * (r.zl + r.zr)};
}

}  // namespace

GaussianSurface3D::GaussianSurface3D(const Scene3D& scene,
                                     int master_id,
                                     bool ground_bottom,
                                     double default_inflate,
                                     const SpatialIndex3D* spatial_idx) {
  const int n_cond = static_cast<int>(scene.conductors.size());
  if (master_id < 0 || master_id >= n_cond) {
    throw std::out_of_range("sfs::frw::GaussianSurface3D: master_id out of range");
  }

  const Conductor3D& master_cond = scene.conductors[static_cast<std::size_t>(master_id)];
  const auto& master_blocks = master_cond.blocks;
  const auto& master_shields = master_cond.shield_blocks;
  if (master_blocks.empty()) {
    return;
  }

  double z_min = std::numeric_limits<double>::infinity();
  if (spatial_idx != nullptr && spatial_idx->num_boxes() > 0) {
    z_min = spatial_idx->ground_z();
  } else {
    for (const DielectricLayer& layer : scene.dielectric_layers) {
      z_min = std::min(z_min, layer.z0);
    }
    for (const Conductor3D& cond : scene.conductors) {
      for (const Box3D& b : cond.blocks) {
        z_min = std::min(z_min, b.zl);
      }
      for (const Box3D& s : cond.shield_blocks) {
        z_min = std::min(z_min, s.zl);
      }
    }
    for (const Box3D& g : scene.ground_shields) {
      z_min = std::min(z_min, g.zl);
    }
  }

  const std::size_t n_act = master_blocks.size();
  const std::size_t n_shd = master_shields.size();
  _inflated_boxes.reserve(n_act + n_shd);
  const double base_d = 2.0 * std::max(1e-3, default_inflate);

  auto inflate_against_external = [&](const Box3D& b,
                                      double& d_xn,
                                      double& d_xp,
                                      double& d_yn,
                                      double& d_yp,
                                      double& d_zn,
                                      double& d_zp) {
    d_xn = base_d;
    d_xp = base_d;
    d_yn = base_d;
    d_yp = base_d;
    d_zn = base_d;
    d_zp = base_d;

    if (ground_bottom) {
      d_zn = std::min(d_zn, b.zl - z_min);
    }

    auto clamp_by_obstacle = [&](const Box3D& o) {
      const double gap_xn = b.xl - o.xr;
      const double gap_xp = o.xl - b.xr;
      const double gap_yn = b.yl - o.yr;
      const double gap_yp = o.yl - b.yr;
      const double gap_zn = b.zl - o.zr;
      const double gap_zp = o.zl - b.zr;

      const double sep = std::max({gap_xn, gap_xp, gap_yn, gap_yp, gap_zn, gap_zp});
      if (sep > 0.0) {
        if (gap_xn == sep) d_xn = std::min(d_xn, gap_xn);
        if (gap_xp == sep) d_xp = std::min(d_xp, gap_xp);
        if (gap_yn == sep) d_yn = std::min(d_yn, gap_yn);
        if (gap_yp == sep) d_yp = std::min(d_yp, gap_yp);
        if (gap_zn == sep) d_zn = std::min(d_zn, gap_zn);
        if (gap_zp == sep) d_zp = std::min(d_zp, gap_zp);
      }
    };

    if (spatial_idx != nullptr && spatial_idx->num_boxes() > 0) {
      const Box3D search_region(
          b.xl - base_d,
          b.yl - base_d,
          b.zl - base_d,
          b.xr + base_d,
          b.yr + base_d,
          b.zr + base_d);
      spatial_idx->query_aabb(
          search_region, [&](const Box3D& /*piece*/, int cid, int orig_block_idx) {
            if (cid == master_id) return;
            if (cid >= 0) {
              const Conductor3D& oc = scene.conductors[static_cast<std::size_t>(cid)];
              const auto idx = static_cast<std::size_t>(orig_block_idx);
              if (idx < oc.blocks.size()) {
                clamp_by_obstacle(oc.blocks[idx]);
              } else {
                clamp_by_obstacle(oc.shield_blocks[idx - oc.blocks.size()]);
              }
            } else {
              clamp_by_obstacle(scene.ground_shields[static_cast<std::size_t>(orig_block_idx)]);
            }
          });
    } else {
      for (int cid = 0; cid < n_cond; ++cid) {
        if (cid == master_id) continue;
        for (const Box3D& o : scene.conductors[static_cast<std::size_t>(cid)].blocks) {
          clamp_by_obstacle(o);
        }
        for (const Box3D& o : scene.conductors[static_cast<std::size_t>(cid)].shield_blocks) {
          clamp_by_obstacle(o);
        }
      }
      for (const Box3D& g : scene.ground_shields) {
        clamp_by_obstacle(g);
      }
    }
  };

  const double ref_inflate = std::max(1e-3, default_inflate);
  auto box_linf_gap = [](const Box3D& a, const Box3D& b) noexcept -> double {
    const double dx = std::max({0.0, a.xl - b.xr, b.xl - a.xr});
    const double dy = std::max({0.0, a.yl - b.yr, b.yl - a.yr});
    const double dz = std::max({0.0, a.zl - b.zr, b.zl - a.zr});
    return std::max({dx, dy, dz});
  };
  auto active_junction_half_scale = [&](const Box3D& b) noexcept -> double {
    const double min_dim = std::min({b.xr - b.xl, b.yr - b.yl, b.zr - b.zl});
    return std::clamp(0.5 * min_dim, 0.04 * ref_inflate, 0.5 * ref_inflate);
  };

  for (const Box3D& b : master_blocks) {
    double d_xn, d_xp, d_yn, d_yp, d_zn, d_zp;
    inflate_against_external(b, d_xn, d_xp, d_yn, d_yp, d_zn, d_zp);
    if (n_shd > 0) {
      const double h0 = active_junction_half_scale(b);
      double cap_d = base_d;
      for (const Box3D& s : master_shields) {
        cap_d = std::min(cap_d, 2.0 * (h0 + 0.5 * box_linf_gap(b, s)));
      }
      d_xn = std::min(d_xn, cap_d);
      d_xp = std::min(d_xp, cap_d);
      d_yn = std::min(d_yn, cap_d);
      d_yp = std::min(d_yp, cap_d);
      d_zn = std::min(d_zn, cap_d);
      d_zp = std::min(d_zp, cap_d);
    }
    _inflated_boxes.emplace_back(
        b.xl - 0.5 * d_xn,
        b.yl - 0.5 * d_yn,
        b.zl - 0.5 * d_zn,
        b.xr + 0.5 * d_xp,
        b.yr + 0.5 * d_yp,
        b.zr + 0.5 * d_zp);
  }
  for (const Box3D& s : master_shields) {
    double d_xn, d_xp, d_yn, d_yp, d_zn, d_zp;
    inflate_against_external(s, d_xn, d_xp, d_yn, d_yp, d_zn, d_zp);
    double cap_d = base_d;
    for (const Box3D& b : master_blocks) {
      cap_d = std::min(cap_d, 2.0 * (active_junction_half_scale(b) + 0.5 * box_linf_gap(s, b)));
    }
    d_xn = std::min(d_xn, cap_d);
    d_xp = std::min(d_xp, cap_d);
    d_yn = std::min(d_yn, cap_d);
    d_yp = std::min(d_yp, cap_d);
    d_zn = std::min(d_zn, cap_d);
    d_zp = std::min(d_zp, cap_d);
    _inflated_boxes.emplace_back(
        s.xl - 0.5 * d_xn,
        s.yl - 0.5 * d_yn,
        s.zl - 0.5 * d_zn,
        s.xr + 0.5 * d_xp,
        s.yr + 0.5 * d_yp,
        s.zr + 0.5 * d_zp);
  }

  std::vector<GaussPanel> raw_panels;
  std::vector<GaussPanel>& emit_dst = (n_shd == 0) ? _panels : raw_panels;

  auto emit_clipped_panels = [&](int owner, AxisDir dir, double fixed_c, Rect2D init_r, double eps) {
    std::vector<Rect2D> pieces{init_r};
    constexpr double kEps = 1e-11;

    for (std::size_t j = 0; j < _inflated_boxes.size(); ++j) {
      if (static_cast<int>(j) == owner) continue;
      const Box3D& sb = _inflated_boxes[j];
      const bool is_pos = (dir == AxisDir::XP || dir == AxisDir::YP || dir == AxisDir::ZP);
      const bool j_has_priority = (static_cast<int>(j) < owner);

      auto should_clip = [&](double sb_lo, double sb_hi) -> bool {
        if (fixed_c > sb_lo + kEps && fixed_c < sb_hi - kEps) return true;
        if (is_pos && std::abs(fixed_c - sb_lo) <= kEps) return true;
        if (!is_pos && std::abs(fixed_c - sb_hi) <= kEps) return true;
        if (j_has_priority && is_pos && std::abs(fixed_c - sb_hi) <= kEps) return true;
        if (j_has_priority && !is_pos && std::abs(fixed_c - sb_lo) <= kEps) return true;
        return false;
      };

      if (dir == AxisDir::XN || dir == AxisDir::XP) {
        if (should_clip(sb.xl, sb.xr)) {
          subtract_rect_2d(pieces, sb.yl, sb.yr, sb.zl, sb.zr);
        }
      } else if (dir == AxisDir::YN || dir == AxisDir::YP) {
        if (should_clip(sb.yl, sb.yr)) {
          subtract_rect_2d(pieces, sb.xl, sb.xr, sb.zl, sb.zr);
        }
      } else {
        if (should_clip(sb.zl, sb.zr)) {
          subtract_rect_2d(pieces, sb.xl, sb.xr, sb.yl, sb.yr);
        }
      }
    }

    const int default_tag =
        (static_cast<std::size_t>(owner) < n_act)
            ? master_blocks[static_cast<std::size_t>(owner)].tag
            : master_blocks.front().tag;

    for (const Rect2D& r : pieces) {
      const double area = (r.u1 - r.u0) * (r.v1 - r.v0);
      if (area <= 1e-15) continue;

      Box3D rect_box;
      if (dir == AxisDir::XN || dir == AxisDir::XP) {
        rect_box = Box3D(fixed_c, r.u0, r.v0, fixed_c, r.u1, r.v1);
      } else if (dir == AxisDir::YN || dir == AxisDir::YP) {
        rect_box = Box3D(r.u0, fixed_c, r.v0, r.u1, fixed_c, r.v1);
      } else {
        rect_box = Box3D(r.u0, r.v0, fixed_c, r.u1, r.v1, fixed_c);
      }
      emit_dst.push_back({rect_box, dir, eps, area, owner, default_tag, -1});
    }
  };

  const std::size_t emit_count = (n_shd == 0) ? n_act : _inflated_boxes.size();
  for (std::size_t bi = 0; bi < emit_count; ++bi) {
    const Box3D& gb = _inflated_boxes[bi];
    const int owner = static_cast<int>(bi);

    std::vector<double> z_cuts{gb.zl, gb.zr};
    for (const DielectricLayer& layer : scene.dielectric_layers) {
      if (layer.z0 > gb.zl + 1e-9 && layer.z0 < gb.zr - 1e-9) z_cuts.push_back(layer.z0);
      if (layer.z1 > gb.zl + 1e-9 && layer.z1 < gb.zr - 1e-9) z_cuts.push_back(layer.z1);
    }
    std::sort(z_cuts.begin(), z_cuts.end());
    std::vector<double> z_bands;
    for (double zc : z_cuts) {
      if (z_bands.empty() || zc - z_bands.back() > 1e-9) {
        z_bands.push_back(zc);
      }
    }

    const double eps_bot =
        0.5 * (lookup_eps_at_z_3d(scene.dielectric_layers, gb.zl - 1e-8, scene.background_er) +
               lookup_eps_at_z_3d(scene.dielectric_layers, gb.zl + 1e-8, scene.background_er));
    const double eps_top =
        0.5 * (lookup_eps_at_z_3d(scene.dielectric_layers, gb.zr - 1e-8, scene.background_er) +
               lookup_eps_at_z_3d(scene.dielectric_layers, gb.zr + 1e-8, scene.background_er));
    emit_clipped_panels(owner, AxisDir::ZN, gb.zl, {gb.xl, gb.xr, gb.yl, gb.yr}, eps_bot);
    emit_clipped_panels(owner, AxisDir::ZP, gb.zr, {gb.xl, gb.xr, gb.yl, gb.yr}, eps_top);

    for (std::size_t k = 0; k + 1 < z_bands.size(); ++k) {
      const double za = z_bands[k];
      const double zb = z_bands[k + 1];
      const double eps_mid =
          lookup_eps_at_z_3d(scene.dielectric_layers, 0.5 * (za + zb), scene.background_er);

      emit_clipped_panels(owner, AxisDir::XN, gb.xl, {gb.yl, gb.yr, za, zb}, eps_mid);
      emit_clipped_panels(owner, AxisDir::XP, gb.xr, {gb.yl, gb.yr, za, zb}, eps_mid);
      emit_clipped_panels(owner, AxisDir::YN, gb.yl, {gb.xl, gb.xr, za, zb}, eps_mid);
      emit_clipped_panels(owner, AxisDir::YP, gb.yr, {gb.xl, gb.xr, za, zb}, eps_mid);
    }
  }

  if (n_shd > 0 && !raw_panels.empty()) {
    _active_boxes = master_blocks;
    _shield_boxes = master_shields;
    _panels.reserve(raw_panels.size() * 2);

    constexpr int kMaxVoronoiSplitDepth = 9;
    const double min_split_span = 0.008 * ref_inflate;

    std::vector<int> cand_act;
    std::vector<int> cand_shd;

    for (const GaussPanel& raw : raw_panels) {
      double u_act = std::numeric_limits<double>::infinity();
      double min_act = std::numeric_limits<double>::infinity();
      for (std::size_t i = 0; i < n_act; ++i) {
        min_act = std::min(min_act, rect_box_min_dist_sq(raw.rect, _active_boxes[i]));
        u_act = std::min(u_act, rect_box_max_dist_sq(raw.rect, _active_boxes[i]));
      }

      double u_shd = std::numeric_limits<double>::infinity();
      for (std::size_t k = 0; k < n_shd; ++k) {
        u_shd = std::min(u_shd, rect_box_max_dist_sq(raw.rect, _shield_boxes[k]));
      }
      if (u_shd + 1e-15 < min_act) {
        continue;
      }

      cand_act.clear();
      for (std::size_t i = 0; i < n_act; ++i) {
        if (rect_box_min_dist_sq(raw.rect, _active_boxes[i]) <= u_act + 1e-12) {
          cand_act.push_back(static_cast<int>(i));
        }
      }
      cand_shd.clear();
      for (std::size_t k = 0; k < n_shd; ++k) {
        if (rect_box_min_dist_sq(raw.rect, _shield_boxes[k]) <= u_act + 1e-12) {
          cand_shd.push_back(static_cast<int>(k));
        }
      }

      auto pick_active_tag = [&](const Box3D& sub_r) -> int {
        if (cand_act.size() == 1) {
          return _active_boxes[static_cast<std::size_t>(cand_act.front())].tag;
        }
        const Point3D c = rect_center_3d(sub_r);
        double best_d2 = std::numeric_limits<double>::infinity();
        int best_tag = raw.src_tag;
        for (int aid : cand_act) {
          const Box3D& ab = _active_boxes[static_cast<std::size_t>(aid)];
          double d2 = point_box_dist_sq(c, ab);
          if (aid == raw.owner_block) d2 -= 1e-15;
          if (d2 < best_d2) {
            best_d2 = d2;
            best_tag = ab.tag;
          }
        }
        return best_tag;
      };

      if (cand_shd.empty()) {
        const int tag = (static_cast<std::size_t>(raw.owner_block) < n_act)
                            ? _active_boxes[static_cast<std::size_t>(raw.owner_block)].tag
                            : pick_active_tag(raw.rect);
        _panels.push_back({raw.rect, raw.normal_dir, raw.eps, raw.area, raw.owner_block, tag, -1});
        continue;
      }

      int raw_mixed_id = -1;
      auto subdivide = [&](auto&& self, const Box3D& r, int depth) -> void {
        const double area = rect_area_3d(r, raw.normal_dir);
        if (area <= 1e-15) return;

        double d_act_min = std::numeric_limits<double>::infinity();
        double d_act_max = std::numeric_limits<double>::infinity();
        for (int aid : cand_act) {
          const Box3D& ab = _active_boxes[static_cast<std::size_t>(aid)];
          d_act_min = std::min(d_act_min, rect_box_min_dist_sq(r, ab));
          d_act_max = std::min(d_act_max, rect_box_max_dist_sq(r, ab));
        }

        double d_shd_min = std::numeric_limits<double>::infinity();
        double d_shd_max = std::numeric_limits<double>::infinity();
        for (int sid : cand_shd) {
          const Box3D& sb = _shield_boxes[static_cast<std::size_t>(sid)];
          d_shd_min = std::min(d_shd_min, rect_box_min_dist_sq(r, sb));
          d_shd_max = std::min(d_shd_max, rect_box_max_dist_sq(r, sb));
        }

        if (d_shd_max + 1e-15 < d_act_min) {
          return;
        }
        if (d_act_max <= d_shd_min) {
          _panels.push_back(
              {r, raw.normal_dir, raw.eps, area, raw.owner_block, pick_active_tag(r), -1});
          return;
        }

        const double sx = r.xr - r.xl;
        const double sy = r.yr - r.yl;
        const double sz = r.zr - r.zl;
        const double max_span = std::max({sx, sy, sz});

        if (depth < kMaxVoronoiSplitDepth && max_span > min_split_span) {
          if (sx >= sy && sx >= sz) {
            const double xm = 0.5 * (r.xl + r.xr);
            self(self, Box3D(r.xl, r.yl, r.zl, xm, r.yr, r.zr), depth + 1);
            self(self, Box3D(xm, r.yl, r.zl, r.xr, r.yr, r.zr), depth + 1);
          } else if (sy >= sx && sy >= sz) {
            const double ym = 0.5 * (r.yl + r.yr);
            self(self, Box3D(r.xl, r.yl, r.zl, r.xr, ym, r.zr), depth + 1);
            self(self, Box3D(r.xl, ym, r.zl, r.xr, r.yr, r.zr), depth + 1);
          } else {
            const double zm = 0.5 * (r.zl + r.zr);
            self(self, Box3D(r.xl, r.yl, r.zl, r.xr, r.yr, zm), depth + 1);
            self(self, Box3D(r.xl, r.yl, zm, r.xr, r.yr, r.zr), depth + 1);
          }
          return;
        }

        if (raw_mixed_id < 0) {
          raw_mixed_id = static_cast<int>(_mixed_cands.size());
          _mixed_cands.push_back({cand_act, cand_shd});
        }
        _panels.push_back(
            {r, raw.normal_dir, raw.eps, area, raw.owner_block, pick_active_tag(r), raw_mixed_id});
      };

      subdivide(subdivide, raw.rect, 0);
    }
  }

  if (_panels.empty()) {
    return;
  }

  _total_flux_factor = 0.0;
  _panel_cdf.resize(_panels.size(), 0.0);
  for (std::size_t i = 0; i < _panels.size(); ++i) {
    _total_flux_factor += _panels[i].eps * _panels[i].area;
    _panel_cdf[i] = _total_flux_factor;
  }
  for (double& c : _panel_cdf) {
    c /= _total_flux_factor;
  }
  _panel_cdf.back() = 1.0;
}

GaussSample3D GaussianSurface3D::sample_point(Rng& rng) const {
  const double u = rng.uniform01();
  const auto it = std::lower_bound(_panel_cdf.begin(), _panel_cdf.end(), u);
  const std::size_t idx =
      std::min<std::size_t>(static_cast<std::size_t>(it - _panel_cdf.begin()), _panels.size() - 1);

  const GaussPanel& gp = _panels[idx];
  const Box3D& r = gp.rect;

  const Point3D pos{
      (r.xr > r.xl) ? rng.uniform(r.xl, r.xr) : r.xl,
      (r.yr > r.yl) ? rng.uniform(r.yl, r.yr) : r.yl,
      (r.zr > r.zl) ? rng.uniform(r.zl, r.zr) : r.zl,
  };

  if (gp.mixed_cand_id < 0) {
    return {pos, gp.normal_dir, gp.src_tag, true};
  }

  const MixedVoronoiCands& mc = _mixed_cands[static_cast<std::size_t>(gp.mixed_cand_id)];
  double best_act_d2 = std::numeric_limits<double>::infinity();
  int best_tag = gp.src_tag;
  for (int aid : mc.act_ids) {
    const Box3D& ab = _active_boxes[static_cast<std::size_t>(aid)];
    const double d2 = point_box_dist_sq(pos, ab);
    if (d2 < best_act_d2) {
      best_act_d2 = d2;
      best_tag = ab.tag;
    }
  }

  double best_shd_d2 = std::numeric_limits<double>::infinity();
  for (int sid : mc.shd_ids) {
    const Box3D& sb = _shield_boxes[static_cast<std::size_t>(sid)];
    const double d2 = point_box_dist_sq(pos, sb);
    if (d2 < best_shd_d2) {
      best_shd_d2 = d2;
    }
  }

  return {pos, gp.normal_dir, best_tag, (best_act_d2 <= best_shd_d2)};
}

}  // namespace sfs::frw
