#include "TensorGrid.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace sfs::fdm {

std::vector<double> deduplicate_anchors(std::vector<double> anchors, double eps) {
  std::sort(anchors.begin(), anchors.end());

  std::vector<double> res;
  if (anchors.empty()) {
    return res;
  }

  res.push_back(anchors[0]);
  double last = anchors[0];
  for (std::size_t i = 1; i < anchors.size(); ++i) {
    if (anchors[i] - last > eps) {
      res.push_back(anchors[i]);
      last = anchors[i];
    }
  }
  return res;
}

void subdivide_interval_uniform(double a,
                                double b,
                                double max_step,
                                std::vector<double>& out_coords) {
  const double L = b - a;
  if (L <= 0.0) {
    return;
  }
  const double segments = max_step > 0.0 ? std::ceil(L / max_step - 1e-12) : 1.0;
  if (segments > std::numeric_limits<int>::max() - static_cast<double>(out_coords.size())) {
    throw_status_error(Status::error(ErrorCode::IndexOutOfRange, "sfs::fdm: grid axis exceeds index range"));
  }
  const int n_seg = std::max(1, static_cast<int>(segments));
  const double step = L / static_cast<double>(n_seg);

  for (int i = 1; i < n_seg; ++i) {
    out_coords.push_back(a + step * static_cast<double>(i));
  }
  out_coords.push_back(b);
}

void subdivide_interval(double a,
                        double b,
                        double h_min,
                        double stretch_ratio,
                        double h_max,
                        std::vector<double>& out_coords) {
  const double L = b - a;
  if (L <= 0.0) {
    return;
  }

  if (L <= 2.5 * h_min || stretch_ratio <= 1.0) {
    subdivide_interval_uniform(a, b, h_min, out_coords);
    return;
  }

  double left = a;
  double right = b;
  double step = std::min(h_min, h_max);

  std::vector<double> left_pts;
  std::vector<double> right_pts;

  while (right - left > 2.5 * step) {
    left += step;
    right -= step;
    left_pts.push_back(left);
    right_pts.push_back(right);
    step = std::min(step * stretch_ratio, h_max);
  }

  for (double x : left_pts) {
    out_coords.push_back(x);
  }

  const double gap = right - left;
  const int n_mid = std::max(1, static_cast<int>(std::round(gap / step)));
  const double mid_step = gap / static_cast<double>(n_mid);
  subdivide_interval_uniform(left, right, mid_step, out_coords);

  for (int i = static_cast<int>(right_pts.size()) - 2; i >= 0; --i) {
    out_coords.push_back(right_pts[static_cast<std::size_t>(i)]);
  }

  out_coords.push_back(b);
}

std::vector<double> build_axis_1d(const std::vector<double>& raw_anchors,
                                  const GridConfig& grid_cfg) {
  std::vector<double> anchors = deduplicate_anchors(raw_anchors, grid_cfg.coord_eps);
  if (anchors.size() <= 1) {
    return anchors;
  }

  std::vector<double> coords;
  coords.push_back(anchors[0]);

  for (std::size_t i = 0; i + 1 < anchors.size(); ++i) {
    if (grid_cfg.use_uniform_grid) {
      subdivide_interval_uniform(anchors[i], anchors[i + 1], grid_cfg.h_min, coords);
    } else {
      subdivide_interval(anchors[i],
                         anchors[i + 1],
                         grid_cfg.h_min,
                         grid_cfg.stretch_ratio,
                         grid_cfg.h_max,
                         coords);
    }
  }
  return coords;
}

double lookup_eps_at_z(const std::vector<DielectricLayer>& diel_layers,
                       double z_mid,
                       double background_er) {
  for (const DielectricLayer& layer : diel_layers) {
    if (z_mid >= layer.z0 && z_mid <= layer.z1) {
      return EPS0 * layer.er;
    }
  }
  return EPS0 * background_er;
}

}  // namespace sfs::fdm
