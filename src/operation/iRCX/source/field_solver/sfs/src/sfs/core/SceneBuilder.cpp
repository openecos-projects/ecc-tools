#include "sfs/core/SceneBuilder.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

#include "sfs/core/Status.hpp"

namespace sfs {

namespace {

constexpr double kGeomEps = 1e-11;

void merge_sorted_dielectrics(std::vector<DielectricLayer>& layers) {
  if (layers.empty()) return;
  std::sort(layers.begin(), layers.end(), [](const DielectricLayer& a, const DielectricLayer& b) {
    if (std::abs(a.z0 - b.z0) > kGeomEps) return a.z0 < b.z0;
    return a.z1 < b.z1;
  });

  std::vector<DielectricLayer> merged;
  merged.reserve(layers.size());
  for (const DielectricLayer& cur : layers) {
    if (cur.z1 <= cur.z0 + kGeomEps) continue;
    if (!merged.empty() && std::abs(cur.z0 - merged.back().z1) <= 1e-9 &&
        std::abs(cur.er - merged.back().er) <= 1e-9) {
      merged.back().z1 = std::max(merged.back().z1, cur.z1);
    } else {
      merged.push_back(cur);
    }
  }
  layers = std::move(merged);
}

Box2D make_clean_box2d(double x0, double z0, double x1, double z1, int tag) {
  if (x0 > x1) std::swap(x0, x1);
  if (z0 > z1) std::swap(z0, z1);
  return Box2D(x0, z0, x1, z1, tag);
}

Box3D make_clean_box3d(
    double x0, double y0, double z0, double x1, double y1, double z1, int tag) {
  if (x0 > x1) std::swap(x0, x1);
  if (y0 > y1) std::swap(y0, y1);
  if (z0 > z1) std::swap(z0, z1);
  return Box3D(x0, y0, z0, x1, y1, z1, tag);
}

}  // namespace

std::vector<Box2D> decompose_rectilinear_polygon_2d(const std::vector<Point2D>& vertices, int tag) {
  if (vertices.size() < 4) {
    throw_status_error(Status::error(
        ErrorCode::InvalidGeometry,
        "sfs::decompose_rectilinear_polygon_2d(): rectilinear polygon needs at least 4 vertices"));
  }

  std::vector<Point2D> pts;
  pts.reserve(vertices.size());
  for (const Point2D& p : vertices) {
    if (pts.empty() || std::abs(p.x - pts.back().x) > kGeomEps ||
        std::abs(p.y - pts.back().y) > kGeomEps) {
      pts.push_back(p);
    }
  }
  if (pts.size() >= 2 && std::abs(pts.front().x - pts.back().x) <= kGeomEps &&
      std::abs(pts.front().y - pts.back().y) <= kGeomEps) {
    pts.pop_back();
  }
  if (pts.size() < 4) {
    throw_status_error(Status::error(
        ErrorCode::InvalidGeometry,
        "sfs::decompose_rectilinear_polygon_2d(): degenerate rectilinear polygon"));
  }

  struct VertEdge {
    double x = 0.0;
    double y_min = 0.0;
    double y_max = 0.0;
  };

  std::vector<double> ys;
  ys.reserve(pts.size());
  std::vector<VertEdge> vedges;
  vedges.reserve(pts.size() / 2 + 1);

  const std::size_t n = pts.size();
  for (std::size_t i = 0; i < n; ++i) {
    const Point2D& a = pts[i];
    const Point2D& b = pts[(i + 1) % n];
    ys.push_back(a.y);

    const double dx = std::abs(b.x - a.x);
    const double dy = std::abs(b.y - a.y);
    if (dx > 1e-8 && dy > 1e-8) {
      throw_status_error(Status::error(
          ErrorCode::InvalidGeometry,
          "sfs::decompose_rectilinear_polygon_2d(): non-orthogonal (diagonal) edge detected"));
    }
    if (dy > kGeomEps) {
      vedges.push_back({0.5 * (a.x + b.x), std::min(a.y, b.y), std::max(a.y, b.y)});
    }
  }

  std::sort(ys.begin(), ys.end());
  std::vector<double> y_unique;
  y_unique.reserve(ys.size());
  for (double y : ys) {
    if (y_unique.empty() || y - y_unique.back() > 1e-9) {
      y_unique.push_back(y);
    }
  }

  std::vector<Box2D> active_rects;
  std::vector<Box2D> finished_rects;

  for (std::size_t s = 0; s + 1 < y_unique.size(); ++s) {
    const double ya = y_unique[s];
    const double yb = y_unique[s + 1];
    const double ym = 0.5 * (ya + yb);

    std::vector<double> x_cross;
    for (const VertEdge& ve : vedges) {
      if (ve.y_min <= ym && ve.y_max >= ym) {
        x_cross.push_back(ve.x);
      }
    }
    std::sort(x_cross.begin(), x_cross.end());
    if ((x_cross.size() % 2) != 0) {
      throw_status_error(Status::error(
          ErrorCode::InvalidGeometry,
          "sfs::decompose_rectilinear_polygon_2d(): self-intersecting or unclosed polygon"));
    }

    std::vector<Box2D> next_active;
    for (std::size_t k = 0; k + 1 < x_cross.size(); k += 2) {
      const double xl = x_cross[k];
      const double xr = x_cross[k + 1];
      if (xr <= xl + kGeomEps) continue;

      bool merged = false;
      for (std::size_t a_idx = 0; a_idx < active_rects.size(); ++a_idx) {
        Box2D& ar = active_rects[a_idx];
        if (std::abs(ar.xl - xl) <= 1e-9 && std::abs(ar.xr - xr) <= 1e-9 &&
            std::abs(ar.zr - ya) <= 1e-9) {
          next_active.push_back(Box2D(ar.xl, ar.zl, ar.xr, yb, tag));
          ar.xr = ar.xl;
          merged = true;
          break;
        }
      }
      if (!merged) {
        next_active.push_back(Box2D(xl, ya, xr, yb, tag));
      }
    }

    for (const Box2D& ar : active_rects) {
      if (ar.xr > ar.xl + kGeomEps) {
        finished_rects.push_back(ar);
      }
    }
    active_rects = std::move(next_active);
  }

  for (const Box2D& ar : active_rects) {
    if (ar.xr > ar.xl + kGeomEps) {
      finished_rects.push_back(ar);
    }
  }
  return finished_rects;
}

SceneBuilder2D::SceneBuilder2D(double unit_to_um) : _unit_to_um(unit_to_um) {
  if (!(_unit_to_um > 0.0) || !std::isfinite(_unit_to_um)) {
    throw_status_error(Status::error(
        ErrorCode::InvalidConfig,
        "sfs::SceneBuilder2D: unit_to_um must be finite and positive"));
  }
}

void SceneBuilder2D::set_base_z(double z_base) {
  _cur_z_um = z_base * _unit_to_um;
}

void SceneBuilder2D::set_background_er(double er) {
  if (!(std::isfinite(er) && er > 0.0)) {
    throw_status_error(Status::error(
        ErrorCode::InvalidDielectric,
        "sfs::SceneBuilder2D::set_background_er(): er must be finite and positive"));
  }
  _scene.background_er = er;
}

void SceneBuilder2D::set_boundary(const DomainBoundary2D& boundary) {
  DomainBoundary2D scaled = boundary;
  if (scaled.explicit_domain.has_value()) {
    const Box2D& d = *scaled.explicit_domain;
    scaled.explicit_domain = make_clean_box2d(
        d.xl * _unit_to_um, d.zl * _unit_to_um, d.xr * _unit_to_um, d.zr * _unit_to_um, d.tag);
  }
  _scene.boundary = scaled;
}

ElevationBand SceneBuilder2D::stack_dielectric(double thickness, double er) {
  if (!(thickness > 0.0) || !(er > 0.0)) {
    throw_status_error(Status::error(
        ErrorCode::InvalidDielectric,
        "sfs::SceneBuilder2D::stack_dielectric(): invalid thickness or er"));
  }
  const double z0_user = _cur_z_um / _unit_to_um;
  const double dz_um = thickness * _unit_to_um;
  const double z0_um = _cur_z_um;
  const double z1_um = z0_um + dz_um;
  _cur_z_um = z1_um;

  if (!_scene.dielectric_layers.empty() &&
      std::abs(_scene.dielectric_layers.back().z1 - z0_um) <= 1e-9 &&
      std::abs(_scene.dielectric_layers.back().er - er) <= 1e-9) {
    _scene.dielectric_layers.back().z1 = z1_um;
  } else {
    _scene.dielectric_layers.emplace_back(z0_um, z1_um, er);
  }
  return ElevationBand(z0_user, z0_user + thickness);
}

void SceneBuilder2D::add_dielectric_layer(double z0, double z1, double er) {
  if (z0 > z1) std::swap(z0, z1);
  const double z0_um = z0 * _unit_to_um;
  const double z1_um = z1 * _unit_to_um;
  if (!(z1_um > z0_um + kGeomEps) || !(er > 0.0)) {
    throw_status_error(Status::error(
        ErrorCode::InvalidDielectric,
        "sfs::SceneBuilder2D::add_dielectric_layer(): invalid bounds or er"));
  }
  _scene.dielectric_layers.emplace_back(z0_um, z1_um, er);
  _cur_z_um = std::max(_cur_z_um, z1_um);
}

void SceneBuilder2D::add_dielectric_region(
    double xl, double zl, double xr, double zr, double er, int priority) {
  if (!(std::isfinite(er) && er > 0.0)) {
    throw_status_error(Status::error(
        ErrorCode::InvalidDielectric,
        "sfs::SceneBuilder2D::add_dielectric_region(): er must be positive"));
  }
  const Box2D b = make_clean_box2d(
      xl * _unit_to_um, zl * _unit_to_um, xr * _unit_to_um, zr * _unit_to_um, 0);
  if (b.xr > b.xl + kGeomEps && b.zr > b.zl + kGeomEps) {
    _scene.dielectric_regions.emplace_back(b, er, priority);
  }
}

void SceneBuilder2D::add_dielectric_region_on_band(
    int band_id, double xl, double xr, double er, int priority) {
  if (band_id < 0 || static_cast<std::size_t>(band_id) >= _bands_um.size()) {
    throw_status_error(Status::error(
        ErrorCode::IndexOutOfRange, "sfs::SceneBuilder2D: band_id out of range"));
  }
  const ElevationBand& b = _bands_um[static_cast<std::size_t>(band_id)];
  add_dielectric_region(xl, b.z0 / _unit_to_um, xr, b.z1 / _unit_to_um, er, priority);
}

int SceneBuilder2D::define_elevation_band(double z0, double z1) {
  if (z0 > z1) std::swap(z0, z1);
  const double z0_um = z0 * _unit_to_um;
  const double z1_um = z1 * _unit_to_um;
  if (!(z1_um > z0_um + kGeomEps)) {
    throw_status_error(Status::error(
        ErrorCode::InvalidGeometry,
        "sfs::SceneBuilder2D::define_elevation_band(): z1 <= z0"));
  }
  _bands_um.emplace_back(z0_um, z1_um);
  return static_cast<int>(_bands_um.size() - 1);
}

ElevationBand SceneBuilder2D::elevation_band(int band_id) const {
  if (band_id < 0 || static_cast<std::size_t>(band_id) >= _bands_um.size()) {
    throw_status_error(Status::error(
        ErrorCode::IndexOutOfRange, "sfs::SceneBuilder2D: band_id out of range"));
  }
  const ElevationBand& b = _bands_um[static_cast<std::size_t>(band_id)];
  return ElevationBand(b.z0 / _unit_to_um, b.z1 / _unit_to_um);
}

int SceneBuilder2D::add_conductor(std::string name) {
  _scene.conductors.emplace_back();
  _scene.conductors.back().name = std::move(name);
  return static_cast<int>(_scene.conductors.size() - 1);
}

void SceneBuilder2D::add_box(
    int cond_id, double xl, double zl, double xr, double zr, int tag) {
  if (cond_id < 0 || static_cast<std::size_t>(cond_id) >= _scene.conductors.size()) {
    throw_status_error(Status::error(
        ErrorCode::IndexOutOfRange,
        "sfs::SceneBuilder2D::add_box(): cond_id out of range"));
  }
  const Box2D b = make_clean_box2d(
      xl * _unit_to_um, zl * _unit_to_um, xr * _unit_to_um, zr * _unit_to_um, tag);
  if (b.xr > b.xl + kGeomEps && b.zr > b.zl + kGeomEps) {
    _scene.conductors[static_cast<std::size_t>(cond_id)].blocks.push_back(b);
  }
}

void SceneBuilder2D::add_box_on_band(int cond_id, int band_id, double xl, double xr, int tag) {
  const ElevationBand b = elevation_band(band_id);
  add_box(cond_id, xl, b.z0, xr, b.z1, tag);
}

void SceneBuilder2D::add_trapezoid_box(int cond_id,
                                       double center_x,
                                       double mid_width,
                                       double zl,
                                       double zr,
                                       double side_tangent,
                                       int num_slices,
                                       int tag) {
  if (cond_id < 0 || static_cast<std::size_t>(cond_id) >= _scene.conductors.size()) {
    throw_status_error(Status::error(
        ErrorCode::IndexOutOfRange,
        "sfs::SceneBuilder2D::add_trapezoid_box(): cond_id out of range"));
  }
  if (zl > zr) std::swap(zl, zr);
  const double h = zr - zl;
  if (!(mid_width > 0.0) || !(h > 0.0) || num_slices < 1) {
    throw_status_error(Status::error(
        ErrorCode::InvalidGeometry,
        "sfs::SceneBuilder2D::add_trapezoid_box(): invalid width, height, or num_slices"));
  }
  const double top_w = mid_width + side_tangent * h;
  const double bot_w = mid_width - side_tangent * h;
  if (!(top_w > 0.0 && bot_w > 0.0)) {
    throw_status_error(Status::error(
        ErrorCode::InvalidGeometry,
        "sfs::SceneBuilder2D::add_trapezoid_box(): side_tangent causes non-positive top/bottom width"));
  }
  const double z_center = 0.5 * (zl + zr);
  const double dz = h / static_cast<double>(num_slices);
  for (int s = 0; s < num_slices; ++s) {
    const double za = zl + static_cast<double>(s) * dz;
    const double zb = (s + 1 == num_slices) ? zr : (zl + static_cast<double>(s + 1) * dz);
    const double zm = 0.5 * (za + zb);
    const double ws = mid_width + 2.0 * side_tangent * (zm - z_center);
    add_box(cond_id, center_x - 0.5 * ws, za, center_x + 0.5 * ws, zb, tag);
  }
}

void SceneBuilder2D::add_ground_box(double xl, double zl, double xr, double zr, int tag) {
  const Box2D b = make_clean_box2d(
      xl * _unit_to_um, zl * _unit_to_um, xr * _unit_to_um, zr * _unit_to_um, tag);
  if (b.xr > b.xl + kGeomEps && b.zr > b.zl + kGeomEps) {
    _scene.ground_shields.push_back(b);
  }
}

void SceneBuilder2D::add_ground_box_on_band(int band_id, double xl, double xr, int tag) {
  const ElevationBand b = elevation_band(band_id);
  add_ground_box(xl, b.z0, xr, b.z1, tag);
}

int SceneBuilder2D::add_floating_conductor(std::string name) {
  _scene.floating_conductors.emplace_back();
  _scene.floating_conductors.back().name = std::move(name);
  return static_cast<int>(_scene.floating_conductors.size() - 1);
}

void SceneBuilder2D::add_floating_box(
    int float_id, double xl, double zl, double xr, double zr, int tag) {
  if (float_id < 0 || static_cast<std::size_t>(float_id) >= _scene.floating_conductors.size()) {
    throw_status_error(Status::error(
        ErrorCode::IndexOutOfRange,
        "sfs::SceneBuilder2D::add_floating_box(): float_id out of range"));
  }
  const Box2D b = make_clean_box2d(
      xl * _unit_to_um, zl * _unit_to_um, xr * _unit_to_um, zr * _unit_to_um, tag);
  if (b.xr > b.xl + kGeomEps && b.zr > b.zl + kGeomEps) {
    _scene.floating_conductors[static_cast<std::size_t>(float_id)].blocks.push_back(b);
  }
}

void SceneBuilder2D::add_floating_box_on_band(
    int float_id, int band_id, double xl, double xr, int tag) {
  const ElevationBand b = elevation_band(band_id);
  add_floating_box(float_id, xl, b.z0, xr, b.z1, tag);
}

void SceneBuilder2D::sanitize_scene(Scene2D& s) {
  merge_sorted_dielectrics(s.dielectric_layers);
  s.validate();
}

Scene2D SceneBuilder2D::build() const & {
  Scene2D out = _scene;
  sanitize_scene(out);
  return out;
}

Scene2D SceneBuilder2D::build() && {
  Scene2D out = std::move(_scene);
  sanitize_scene(out);
  return out;
}

SceneBuilder3D::SceneBuilder3D(double unit_to_um) : _unit_to_um(unit_to_um) {
  if (!(_unit_to_um > 0.0) || !std::isfinite(_unit_to_um)) {
    throw_status_error(Status::error(
        ErrorCode::InvalidConfig,
        "sfs::SceneBuilder3D: unit_to_um must be finite and positive"));
  }
}

void SceneBuilder3D::set_base_z(double z_base) {
  _cur_z_um = z_base * _unit_to_um;
}

void SceneBuilder3D::set_background_er(double er) {
  if (!(std::isfinite(er) && er > 0.0)) {
    throw_status_error(Status::error(
        ErrorCode::InvalidDielectric,
        "sfs::SceneBuilder3D::set_background_er(): er must be finite and positive"));
  }
  _scene.background_er = er;
}

void SceneBuilder3D::set_boundary(const DomainBoundary3D& boundary) {
  DomainBoundary3D scaled = boundary;
  if (scaled.explicit_domain.has_value()) {
    const Box3D& d = *scaled.explicit_domain;
    scaled.explicit_domain = make_clean_box3d(d.xl * _unit_to_um,
                                              d.yl * _unit_to_um,
                                              d.zl * _unit_to_um,
                                              d.xr * _unit_to_um,
                                              d.yr * _unit_to_um,
                                              d.zr * _unit_to_um,
                                              d.tag);
  }
  _scene.boundary = scaled;
}

ElevationBand SceneBuilder3D::stack_dielectric(double thickness, double er) {
  if (!(thickness > 0.0) || !(er > 0.0)) {
    throw_status_error(Status::error(
        ErrorCode::InvalidDielectric,
        "sfs::SceneBuilder3D::stack_dielectric(): invalid thickness or er"));
  }
  const double z0_user = _cur_z_um / _unit_to_um;
  const double dz_um = thickness * _unit_to_um;
  const double z0_um = _cur_z_um;
  const double z1_um = z0_um + dz_um;
  _cur_z_um = z1_um;

  if (!_scene.dielectric_layers.empty() &&
      std::abs(_scene.dielectric_layers.back().z1 - z0_um) <= 1e-9 &&
      std::abs(_scene.dielectric_layers.back().er - er) <= 1e-9) {
    _scene.dielectric_layers.back().z1 = z1_um;
  } else {
    _scene.dielectric_layers.emplace_back(z0_um, z1_um, er);
  }
  return ElevationBand(z0_user, z0_user + thickness);
}

void SceneBuilder3D::add_dielectric_layer(double z0, double z1, double er) {
  if (z0 > z1) std::swap(z0, z1);
  const double z0_um = z0 * _unit_to_um;
  const double z1_um = z1 * _unit_to_um;
  if (!(z1_um > z0_um + kGeomEps) || !(er > 0.0)) {
    throw_status_error(Status::error(
        ErrorCode::InvalidDielectric,
        "sfs::SceneBuilder3D::add_dielectric_layer(): invalid bounds or er"));
  }
  _scene.dielectric_layers.emplace_back(z0_um, z1_um, er);
  _cur_z_um = std::max(_cur_z_um, z1_um);
}

void SceneBuilder3D::add_dielectric_region(const Box3D& box, double er, int priority) {
  add_dielectric_region(box.xl, box.yl, box.zl, box.xr, box.yr, box.zr, er, priority);
}

void SceneBuilder3D::add_dielectric_region(double xl,
                                           double yl,
                                           double zl,
                                           double xr,
                                           double yr,
                                           double zr,
                                           double er,
                                           int priority) {
  if (!(std::isfinite(er) && er > 0.0)) {
    throw_status_error(Status::error(
        ErrorCode::InvalidDielectric,
        "sfs::SceneBuilder3D::add_dielectric_region(): er must be positive"));
  }
  const Box3D b = make_clean_box3d(xl * _unit_to_um,
                                   yl * _unit_to_um,
                                   zl * _unit_to_um,
                                   xr * _unit_to_um,
                                   yr * _unit_to_um,
                                   zr * _unit_to_um,
                                   0);
  if (b.xr > b.xl + kGeomEps && b.yr > b.yl + kGeomEps && b.zr > b.zl + kGeomEps) {
    _scene.dielectric_regions.emplace_back(b, er, priority);
  }
}

void SceneBuilder3D::add_dielectric_region_on_band(
    int band_id, double xl, double yl, double xr, double yr, double er, int priority) {
  const ElevationBand b_um = band_um_checked(band_id);
  add_dielectric_region(
      xl, yl, b_um.z0 / _unit_to_um, xr, yr, b_um.z1 / _unit_to_um, er, priority);
}

int SceneBuilder3D::define_elevation_band(double z0, double z1) {
  if (z0 > z1) std::swap(z0, z1);
  const double z0_um = z0 * _unit_to_um;
  const double z1_um = z1 * _unit_to_um;
  if (!(z1_um > z0_um + kGeomEps)) {
    throw_status_error(Status::error(
        ErrorCode::InvalidGeometry,
        "sfs::SceneBuilder3D::define_elevation_band(): z1 <= z0"));
  }
  _bands_um.emplace_back(z0_um, z1_um);
  return static_cast<int>(_bands_um.size() - 1);
}

ElevationBand SceneBuilder3D::elevation_band(int band_id) const {
  const ElevationBand& b = band_um_checked(band_id);
  return ElevationBand(b.z0 / _unit_to_um, b.z1 / _unit_to_um);
}

ElevationBand SceneBuilder3D::band_um_checked(int band_id) const {
  if (band_id < 0 || static_cast<std::size_t>(band_id) >= _bands_um.size()) {
    throw_status_error(Status::error(
        ErrorCode::IndexOutOfRange, "sfs::SceneBuilder3D: band_id out of range"));
  }
  return _bands_um[static_cast<std::size_t>(band_id)];
}

Conductor3D& SceneBuilder3D::conductor_checked(int cond_id) {
  if (cond_id < 0 || static_cast<std::size_t>(cond_id) >= _scene.conductors.size()) {
    throw_status_error(Status::error(
        ErrorCode::IndexOutOfRange, "sfs::SceneBuilder3D: cond_id out of range"));
  }
  return _scene.conductors[static_cast<std::size_t>(cond_id)];
}

Conductor3D& SceneBuilder3D::floating_conductor_checked(int float_id) {
  if (float_id < 0 || static_cast<std::size_t>(float_id) >= _scene.floating_conductors.size()) {
    throw_status_error(Status::error(
        ErrorCode::IndexOutOfRange, "sfs::SceneBuilder3D: float_id out of range"));
  }
  return _scene.floating_conductors[static_cast<std::size_t>(float_id)];
}

int SceneBuilder3D::add_conductor(std::string name) {
  _scene.conductors.emplace_back();
  _scene.conductors.back().name = std::move(name);
  return static_cast<int>(_scene.conductors.size() - 1);
}

void SceneBuilder3D::reserve_conductor_blocks(int cond_id, std::size_t n_blocks) {
  conductor_checked(cond_id).blocks.reserve(n_blocks);
}

void SceneBuilder3D::add_box(int cond_id, const Box3D& box) {
  add_box(cond_id, box.xl, box.yl, box.zl, box.xr, box.yr, box.zr, box.tag);
}

void SceneBuilder3D::add_box(int cond_id,
                             double xl,
                             double yl,
                             double zl,
                             double xr,
                             double yr,
                             double zr,
                             int tag) {
  Conductor3D& cond = conductor_checked(cond_id);
  const Box3D b = make_clean_box3d(xl * _unit_to_um,
                                   yl * _unit_to_um,
                                   zl * _unit_to_um,
                                   xr * _unit_to_um,
                                   yr * _unit_to_um,
                                   zr * _unit_to_um,
                                   tag);
  if (b.xr > b.xl + kGeomEps && b.yr > b.yl + kGeomEps && b.zr > b.zl + kGeomEps) {
    cond.blocks.push_back(b);
  }
}

void SceneBuilder3D::add_box_on_band(
    int cond_id, int band_id, double xl, double yl, double xr, double yr, int tag) {
  const ElevationBand b_um = band_um_checked(band_id);
  Conductor3D& cond = conductor_checked(cond_id);
  const Box3D b = make_clean_box3d(
      xl * _unit_to_um, yl * _unit_to_um, b_um.z0, xr * _unit_to_um, yr * _unit_to_um, b_um.z1, tag);
  if (b.xr > b.xl + kGeomEps && b.yr > b.yl + kGeomEps && b.zr > b.zl + kGeomEps) {
    cond.blocks.push_back(b);
  }
}

void SceneBuilder3D::add_trapezoid_segment(int cond_id,
                                           Point2D p0,
                                           Point2D p1,
                                           double mid_width,
                                           double z0,
                                           double z1,
                                           double side_tangent,
                                           int num_slices,
                                           WireEndCap cap,
                                           int tag) {
  (void)conductor_checked(cond_id);
  if (z0 > z1) std::swap(z0, z1);
  const double h = z1 - z0;
  if (!(mid_width > 0.0) || !(h > 0.0) || num_slices < 1) {
    throw_status_error(Status::error(
        ErrorCode::InvalidGeometry,
        "sfs::SceneBuilder3D::add_trapezoid_segment(): invalid width, height, or num_slices"));
  }
  const double top_w = mid_width + side_tangent * h;
  const double bot_w = mid_width - side_tangent * h;
  if (!(top_w > 0.0 && bot_w > 0.0)) {
    throw_status_error(Status::error(
        ErrorCode::InvalidGeometry,
        "sfs::SceneBuilder3D::add_trapezoid_segment(): side_tangent causes non-positive width"));
  }
  const double z_center = 0.5 * (z0 + z1);
  const double dz = h / static_cast<double>(num_slices);
  for (int s = 0; s < num_slices; ++s) {
    const double za = z0 + static_cast<double>(s) * dz;
    const double zb = (s + 1 == num_slices) ? z1 : (z0 + static_cast<double>(s + 1) * dz);
    const double zm = 0.5 * (za + zb);
    const double ws = mid_width + 2.0 * side_tangent * (zm - z_center);
    add_manhattan_segment(cond_id, p0, p1, ws, za, zb, cap, tag);
  }
}

void SceneBuilder3D::add_ground_box(const Box3D& box) {
  add_ground_box(box.xl, box.yl, box.zl, box.xr, box.yr, box.zr, box.tag);
}

void SceneBuilder3D::add_ground_box(
    double xl, double yl, double zl, double xr, double yr, double zr, int tag) {
  const Box3D b = make_clean_box3d(xl * _unit_to_um,
                                   yl * _unit_to_um,
                                   zl * _unit_to_um,
                                   xr * _unit_to_um,
                                   yr * _unit_to_um,
                                   zr * _unit_to_um,
                                   tag);
  if (b.xr > b.xl + kGeomEps && b.yr > b.yl + kGeomEps && b.zr > b.zl + kGeomEps) {
    _scene.ground_shields.push_back(b);
  }
}

void SceneBuilder3D::add_ground_box_on_band(
    int band_id, double xl, double yl, double xr, double yr, int tag) {
  const ElevationBand b_um = band_um_checked(band_id);
  const Box3D b = make_clean_box3d(
      xl * _unit_to_um, yl * _unit_to_um, b_um.z0, xr * _unit_to_um, yr * _unit_to_um, b_um.z1, tag);
  if (b.xr > b.xl + kGeomEps && b.yr > b.yl + kGeomEps && b.zr > b.zl + kGeomEps) {
    _scene.ground_shields.push_back(b);
  }
}

int SceneBuilder3D::add_floating_conductor(std::string name) {
  _scene.floating_conductors.emplace_back();
  _scene.floating_conductors.back().name = std::move(name);
  return static_cast<int>(_scene.floating_conductors.size() - 1);
}

void SceneBuilder3D::add_floating_box(int float_id, const Box3D& box) {
  add_floating_box(float_id, box.xl, box.yl, box.zl, box.xr, box.yr, box.zr, box.tag);
}

void SceneBuilder3D::add_floating_box(int float_id,
                                      double xl,
                                      double yl,
                                      double zl,
                                      double xr,
                                      double yr,
                                      double zr,
                                      int tag) {
  Conductor3D& fc = floating_conductor_checked(float_id);
  const Box3D b = make_clean_box3d(xl * _unit_to_um,
                                   yl * _unit_to_um,
                                   zl * _unit_to_um,
                                   xr * _unit_to_um,
                                   yr * _unit_to_um,
                                   zr * _unit_to_um,
                                   tag);
  if (b.xr > b.xl + kGeomEps && b.yr > b.yl + kGeomEps && b.zr > b.zl + kGeomEps) {
    fc.blocks.push_back(b);
  }
}

void SceneBuilder3D::add_floating_box_on_band(
    int float_id, int band_id, double xl, double yl, double xr, double yr, int tag) {
  const ElevationBand b_um = band_um_checked(band_id);
  Conductor3D& fc = floating_conductor_checked(float_id);
  const Box3D b = make_clean_box3d(
      xl * _unit_to_um, yl * _unit_to_um, b_um.z0, xr * _unit_to_um, yr * _unit_to_um, b_um.z1, tag);
  if (b.xr > b.xl + kGeomEps && b.yr > b.yl + kGeomEps && b.zr > b.zl + kGeomEps) {
    fc.blocks.push_back(b);
  }
}

void SceneBuilder3D::add_manhattan_segment(int cond_id,
                                           Point2D p0,
                                           Point2D p1,
                                           double width,
                                           double z0,
                                           double z1,
                                           WireEndCap cap,
                                           int tag) {
  add_manhattan_path(cond_id, {p0, p1}, width, z0, z1, cap, tag);
}

void SceneBuilder3D::add_manhattan_segment_on_band(int cond_id,
                                                   int band_id,
                                                   Point2D p0,
                                                   Point2D p1,
                                                   double width,
                                                   WireEndCap cap,
                                                   int tag) {
  const ElevationBand b = elevation_band(band_id);
  add_manhattan_path(cond_id, {p0, p1}, width, b.z0, b.z1, cap, tag);
}

void SceneBuilder3D::add_manhattan_path(int cond_id,
                                        const std::vector<Point2D>& points,
                                        double width,
                                        double z0,
                                        double z1,
                                        WireEndCap cap,
                                        int tag) {
  if (points.size() < 2) return;
  const std::vector<int> tags(points.size() - 1, tag);
  add_manhattan_path(cond_id, points, width, z0, z1, cap, tags);
}

void SceneBuilder3D::add_manhattan_path(int cond_id,
                                        const std::vector<Point2D>& points,
                                        double width,
                                        double z0,
                                        double z1,
                                        WireEndCap cap,
                                        const std::vector<int>& segment_tags) {
  Conductor3D& cond = conductor_checked(cond_id);
  if (points.size() < 2) return;
  if (!(width > 0.0)) {
    throw_status_error(Status::error(
        ErrorCode::InvalidGeometry,
        "sfs::SceneBuilder3D::add_manhattan_path(): width must be positive"));
  }
  if (!segment_tags.empty() && segment_tags.size() != points.size() - 1) {
    throw_status_error(Status::error(
        ErrorCode::InvalidGeometry,
        "sfs::SceneBuilder3D::add_manhattan_path(): segment_tags size must equal points.size() - 1"));
  }

  if (z0 > z1) std::swap(z0, z1);
  const double zl_um = z0 * _unit_to_um;
  const double zr_um = z1 * _unit_to_um;
  if (!(zr_um > zl_um + kGeomEps)) return;

  const double hw = 0.5 * width * _unit_to_um;

  struct RawSeg {
    Point2D a;
    Point2D b;
    bool horiz = true;
    int dir = 1;
    int tag = 0;
  };

  std::vector<RawSeg> segs;
  segs.reserve(points.size() - 1);
  for (std::size_t i = 0; i + 1 < points.size(); ++i) {
    const Point2D a{points[i].x * _unit_to_um, points[i].y * _unit_to_um};
    const Point2D b{points[i + 1].x * _unit_to_um, points[i + 1].y * _unit_to_um};
    const double dx = b.x - a.x;
    const double dy = b.y - a.y;
    if (std::abs(dx) <= kGeomEps && std::abs(dy) <= kGeomEps) continue;
    if (std::abs(dx) > 1e-8 && std::abs(dy) > 1e-8) {
      throw_status_error(Status::error(
          ErrorCode::InvalidGeometry,
          "sfs::SceneBuilder3D::add_manhattan_path(): non-Manhattan diagonal segment detected"));
    }
    const bool horiz = (std::abs(dx) >= std::abs(dy));
    const int dir = horiz ? ((dx >= 0.0) ? 1 : -1) : ((dy >= 0.0) ? 1 : -1);
    const int stag = segment_tags.empty() ? 0 : segment_tags[i];

    if (!segs.empty() && segs.back().horiz == horiz && segs.back().dir == dir &&
        segs.back().tag == stag) {
      segs.back().b = b;
    } else {
      segs.push_back({a, b, horiz, dir, stag});
    }
  }

  if (segs.empty()) return;

  const std::size_t m = segs.size();
  for (std::size_t k = 0; k < m; ++k) {
    const RawSeg& s = segs[k];
    double start_ext = 0.0;
    double end_ext = 0.0;

    if (k == 0) {
      start_ext = (cap == WireEndCap::HalfWidth) ? hw : 0.0;
    } else if (segs[k - 1].horiz != s.horiz) {
      start_ext = -hw;
    } else {
      start_ext = 0.0;
    }

    if (k + 1 == m) {
      end_ext = (cap == WireEndCap::HalfWidth) ? hw : 0.0;
    } else if (segs[k + 1].horiz != s.horiz) {
      end_ext = +hw;
    } else {
      end_ext = 0.0;
    }

    if (s.horiz) {
      const double y_mid = 0.5 * (s.a.y + s.b.y);
      const double c_start = s.a.x - static_cast<double>(s.dir) * start_ext;
      const double c_end = s.b.x + static_cast<double>(s.dir) * end_ext;
      if (static_cast<double>(s.dir) * (c_end - c_start) > kGeomEps) {
        cond.blocks.push_back(
            make_clean_box3d(c_start, y_mid - hw, zl_um, c_end, y_mid + hw, zr_um, s.tag));
      }
    } else {
      const double x_mid = 0.5 * (s.a.x + s.b.x);
      const double c_start = s.a.y - static_cast<double>(s.dir) * start_ext;
      const double c_end = s.b.y + static_cast<double>(s.dir) * end_ext;
      if (static_cast<double>(s.dir) * (c_end - c_start) > kGeomEps) {
        cond.blocks.push_back(
            make_clean_box3d(x_mid - hw, c_start, zl_um, x_mid + hw, c_end, zr_um, s.tag));
      }
    }
  }
}

void SceneBuilder3D::add_manhattan_path_on_band(int cond_id,
                                                int band_id,
                                                const std::vector<Point2D>& points,
                                                double width,
                                                WireEndCap cap,
                                                int tag) {
  const ElevationBand b = elevation_band(band_id);
  add_manhattan_path(cond_id, points, width, b.z0, b.z1, cap, tag);
}

void SceneBuilder3D::add_manhattan_path_on_band(int cond_id,
                                                int band_id,
                                                const std::vector<Point2D>& points,
                                                double width,
                                                WireEndCap cap,
                                                const std::vector<int>& segment_tags) {
  const ElevationBand b = elevation_band(band_id);
  add_manhattan_path(cond_id, points, width, b.z0, b.z1, cap, segment_tags);
}

void SceneBuilder3D::add_ground_manhattan_segment_on_band(int band_id,
                                                          Point2D p0,
                                                          Point2D p1,
                                                          double width,
                                                          WireEndCap cap,
                                                          int tag) {
  if (!(width > 0.0)) {
    throw_status_error(Status::error(
        ErrorCode::InvalidGeometry,
        "sfs::SceneBuilder3D::add_ground_manhattan_segment_on_band(): width must be positive"));
  }
  const ElevationBand b_um = band_um_checked(band_id);
  const double ax = p0.x * _unit_to_um;
  const double ay = p0.y * _unit_to_um;
  const double bx = p1.x * _unit_to_um;
  const double by = p1.y * _unit_to_um;
  const double dx = bx - ax;
  const double dy = by - ay;
  if (std::abs(dx) <= kGeomEps && std::abs(dy) <= kGeomEps) return;
  if (std::abs(dx) > 1e-8 && std::abs(dy) > 1e-8) {
    throw_status_error(Status::error(
        ErrorCode::InvalidGeometry,
        "sfs::SceneBuilder3D::add_ground_manhattan_segment_on_band(): diagonal segment"));
  }
  const double hw = 0.5 * width * _unit_to_um;
  const double ext = (cap == WireEndCap::HalfWidth) ? hw : 0.0;
  if (std::abs(dx) >= std::abs(dy)) {
    const double xl = std::min(ax, bx) - ext;
    const double xr = std::max(ax, bx) + ext;
    const double ym = 0.5 * (ay + by);
    _scene.ground_shields.push_back(make_clean_box3d(xl, ym - hw, b_um.z0, xr, ym + hw, b_um.z1, tag));
  } else {
    const double yl = std::min(ay, by) - ext;
    const double yr = std::max(ay, by) + ext;
    const double xm = 0.5 * (ax + bx);
    _scene.ground_shields.push_back(make_clean_box3d(xm - hw, yl, b_um.z0, xm + hw, yr, b_um.z1, tag));
  }
}

void SceneBuilder3D::extrude_rectilinear_polygon(int cond_id,
                                                 const std::vector<Point2D>& vertices,
                                                 double z0,
                                                 double z1,
                                                 int tag) {
  Conductor3D& cond = conductor_checked(cond_id);
  if (z0 > z1) std::swap(z0, z1);
  const double zl_um = z0 * _unit_to_um;
  const double zr_um = z1 * _unit_to_um;
  if (!(zr_um > zl_um + kGeomEps)) return;

  std::vector<Point2D> scaled_pts;
  scaled_pts.reserve(vertices.size());
  for (const Point2D& p : vertices) {
    scaled_pts.emplace_back(p.x * _unit_to_um, p.y * _unit_to_um);
  }

  const std::vector<Box2D> rects = decompose_rectilinear_polygon_2d(scaled_pts, tag);
  for (const Box2D& r : rects) {
    cond.blocks.emplace_back(r.xl, r.zl, zl_um, r.xr, r.zr, zr_um, tag);
  }
}

void SceneBuilder3D::extrude_rectilinear_polygon_on_band(int cond_id,
                                                         int band_id,
                                                         const std::vector<Point2D>& vertices,
                                                         int tag) {
  const ElevationBand b = elevation_band(band_id);
  extrude_rectilinear_polygon(cond_id, vertices, b.z0, b.z1, tag);
}

void SceneBuilder3D::add_via_array(int cond_id,
                                   Point2D center,
                                   double cut_wx,
                                   double cut_wy,
                                   double z0,
                                   double z1,
                                   int rows,
                                   int cols,
                                   double pitch_x,
                                   double pitch_y,
                                   int tag) {
  Conductor3D& cond = conductor_checked(cond_id);
  if (rows <= 0 || cols <= 0 || !(cut_wx > 0.0) || !(cut_wy > 0.0)) {
    throw_status_error(Status::error(
        ErrorCode::InvalidGeometry,
        "sfs::SceneBuilder3D::add_via_array(): invalid via dimensions"));
  }
  if (z0 > z1) std::swap(z0, z1);
  const double zl_um = z0 * _unit_to_um;
  const double zr_um = z1 * _unit_to_um;
  const double hwx = 0.5 * cut_wx * _unit_to_um;
  const double hwy = 0.5 * cut_wy * _unit_to_um;
  const double px = pitch_x * _unit_to_um;
  const double py = pitch_y * _unit_to_um;
  const double cx0 = center.x * _unit_to_um - 0.5 * static_cast<double>(cols - 1) * px;
  const double cy0 = center.y * _unit_to_um - 0.5 * static_cast<double>(rows - 1) * py;

  for (int r = 0; r < rows; ++r) {
    const double cy = cy0 + static_cast<double>(r) * py;
    for (int c = 0; c < cols; ++c) {
      const double cx = cx0 + static_cast<double>(c) * px;
      cond.blocks.emplace_back(cx - hwx, cy - hwy, zl_um, cx + hwx, cy + hwy, zr_um, tag);
    }
  }
}

void SceneBuilder3D::sanitize_scene(Scene3D& s) {
  merge_sorted_dielectrics(s.dielectric_layers);
  s.validate();
}

Scene3D SceneBuilder3D::build() const & {
  Scene3D out = _scene;
  sanitize_scene(out);
  return out;
}

Scene3D SceneBuilder3D::build() && {
  Scene3D out = std::move(_scene);
  sanitize_scene(out);
  return out;
}

}  // namespace sfs
