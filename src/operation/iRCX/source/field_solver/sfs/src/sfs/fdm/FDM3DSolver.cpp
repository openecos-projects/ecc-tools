#include "sfs/fdm/FDM3DSolver.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <utility>
#include <vector>

#include "LinearSolver3D.hpp"
#include "TensorGrid.hpp"

namespace sfs::fdm {
namespace {

// Free nodes carry their nonnegative DOF index. Fixed nodes encode ground or a conductor.
constexpr int kGround = -1;
constexpr int kFirstConductor = -2;

struct Axis {
  std::vector<double> coord;
  std::vector<double> edge;
  std::vector<double> dual;

  // With horizontal layers the four quadrant contributions factor into two dual
  // widths and one edge weight. Only the Z axis carries the permittivity.
  Axis(const std::vector<double>& anchors, const GridConfig& cfg, const Scene3D* layers = nullptr)
      : coord(build_axis_1d(anchors, cfg)), dual(coord.size(), 0.0) {
    if (coord.size() < 2) {
      throw_status_error(Status::error(ErrorCode::InvalidGeometry, "sfs::fdm: collapsed 3D grid axis"));
    }
    edge.reserve(coord.size() - 1);
    for (std::size_t i = 0; i + 1 < coord.size(); ++i) {
      const double h = coord[i + 1] - coord[i];
      const double eps = layers ? lookup_eps_at_z(layers->dielectric_layers,
                                                  0.5 * (coord[i] + coord[i + 1]), layers->background_er)
                                : 1.0;
      edge.push_back(eps / h);
      dual[i] += 0.5 * eps * h;
      dual[i + 1] += 0.5 * eps * h;
    }
  }

  int size() const { return static_cast<int>(coord.size()); }

  std::pair<int, int> range(double lo, double hi, double tol) const {
    const auto first = std::lower_bound(coord.begin(), coord.end(), lo - tol);
    const auto end = std::upper_bound(first, coord.end(), hi + tol);
    return {static_cast<int>(first - coord.begin()), static_cast<int>(end - coord.begin())};
  }
};

struct Grid {
  Axis x, y, z;
  double center_x, center_y, center_z;

  int index(int i, int j, int k) const { return (k * y.size() + j) * x.size() + i; }

  template <class Visit>
  void neighbors(int i, int j, int k, Visit visit) const {
    const int p = index(i, j, k);
    const int plane = x.size() * y.size();
    const double ax = y.dual[j] * z.dual[k];
    const double ay = x.dual[i] * z.dual[k];
    const double az = x.dual[i] * y.dual[j];
    // The positive neighbors are visited in increasing DOF order for compressed assembly.
    if (i + 1 < x.size()) visit(p + 1, ax * x.edge[i]);
    if (i > 0) visit(p - 1, ax * x.edge[i - 1]);
    if (j + 1 < y.size()) visit(p + x.size(), ay * y.edge[j]);
    if (j > 0) visit(p - x.size(), ay * y.edge[j - 1]);
    if (k + 1 < z.size()) visit(p + plane, az * z.edge[k]);
    if (k > 0) visit(p - plane, az * z.edge[k - 1]);
  }

  // Monopole far-field condition on open faces only when no wall is grounded.
  double robin(int i, int j, int k, const DomainBoundary3D& b) const {
    if (i > 0 && i + 1 < x.size() && j > 0 && j + 1 < y.size() && k > 0 && k + 1 < z.size()) {
      return 0.0;
    }
    const double rx = x.coord[i] - center_x;
    const double ry = y.coord[j] - center_y;
    const double rz = z.coord[k] - center_z;
    const double r2 = rx * rx + ry * ry + rz * rz;
    if (r2 <= 1e-18) return 0.0;

    double g = 0.0;
    if (i == 0 && b.xl == BoundaryMode::Open) g += y.dual[j] * z.dual[k] * std::max(0.0, -rx);
    if (i + 1 == x.size() && b.xr == BoundaryMode::Open) g += y.dual[j] * z.dual[k] * std::max(0.0, rx);
    if (j == 0 && b.yl == BoundaryMode::Open) g += x.dual[i] * z.dual[k] * std::max(0.0, -ry);
    if (j + 1 == y.size() && b.yr == BoundaryMode::Open) g += x.dual[i] * z.dual[k] * std::max(0.0, ry);
    if (k == 0 && b.zl == BoundaryMode::Open) {
      const double eps = z.edge.front() * (z.coord[1] - z.coord[0]);
      g += x.dual[i] * y.dual[j] * eps * std::max(0.0, -rz);
    }
    if (k + 1 == z.size() && b.zr == BoundaryMode::Open) {
      const double eps = z.edge.back() * (z.coord[k] - z.coord[k - 1]);
      g += x.dual[i] * y.dual[j] * eps * std::max(0.0, rz);
    }
    return g / r2;
  }
};

Grid build_grid(const Scene3D& scene, const GridConfig& cfg) {
  const auto& b = scene.boundary;
  std::vector<double> x, y, z;
  auto add_box = [&](const Box3D& box) {
    x.insert(x.end(), {box.xl, box.xr});
    y.insert(y.end(), {box.yl, box.yr});
    z.insert(z.end(), {box.zl, box.zr});
  };
  for (const auto& conductor : scene.conductors) {
    for (const auto& box : conductor.blocks) add_box(box);
  }
  for (const auto& box : scene.ground_shields) add_box(box);
  if (b.explicit_domain) add_box(*b.explicit_domain);

  auto bounds = [](const std::vector<double>& v) {
    const auto [lo, hi] = std::minmax_element(v.begin(), v.end());
    return std::pair{*lo, *hi};
  };
  const auto [xl, xr] = bounds(x);
  const auto [yl, yr] = bounds(y);
  const auto [zl, zr] = bounds(z);
  double diel_lo = b.explicit_domain ? b.explicit_domain->zl : std::numeric_limits<double>::infinity();
  double diel_hi = b.explicit_domain ? b.explicit_domain->zr : -std::numeric_limits<double>::infinity();
  for (const auto& layer : scene.dielectric_layers) {
    z.insert(z.end(), {layer.z0, layer.z1});
    diel_lo = std::min(diel_lo, layer.z0);
    diel_hi = std::max(diel_hi, layer.z1);
  }

  if (cfg.open_padding_xy > 0.0) {
    const double pad = std::max(cfg.open_padding_xy, 3.0 * (zr - diel_lo));
    if (b.xl == BoundaryMode::Open) x.push_back(xl - pad);
    if (b.xr == BoundaryMode::Open) x.push_back(xr + pad);
    if (b.yl == BoundaryMode::Open) y.push_back(yl - pad);
    if (b.yr == BoundaryMode::Open) y.push_back(yr + pad);
  }
  if (cfg.open_padding_z > 0.0) {
    if (b.zl == BoundaryMode::Open && diel_lo > zl - cfg.open_padding_z) z.push_back(zl - cfg.open_padding_z);
    if (b.zr == BoundaryMode::Open && diel_hi < zr + cfg.open_padding_z) z.push_back(zr + cfg.open_padding_z);
  }
  if (b.explicit_domain) {
    const auto& dom = *b.explicit_domain;
    auto clip = [](std::vector<double>& v, BoundaryMode left, BoundaryMode right, double lo, double hi) {
      for (double& c : v) {
        if (left != BoundaryMode::Open) c = std::max(c, lo);
        if (right != BoundaryMode::Open) c = std::min(c, hi);
      }
    };
    clip(x, b.xl, b.xr, dom.xl, dom.xr);
    clip(y, b.yl, b.yr, dom.yl, dom.yr);
    clip(z, b.zl, b.zr, dom.zl, dom.zr);
  }
  return {Axis(x, cfg), Axis(y, cfg), Axis(z, cfg, &scene),
          0.5 * (xl + xr), 0.5 * (yl + yr), 0.5 * (zl + zr)};
}

int classify_nodes(const Grid& g, const Scene3D& scene, double tol, std::vector<int>& nodes) {
  constexpr auto max_index = std::numeric_limits<int>::max();
  if (g.x.coord.size() > max_index / g.y.coord.size() / g.z.coord.size()) {
    throw_status_error(Status::error(ErrorCode::IndexOutOfRange, "sfs::fdm: 3D grid exceeds index range"));
  }
  const int nx = g.x.size(), ny = g.y.size(), nz = g.z.size();
  nodes.resize(nx * ny * nz);
  // Match the original point-in-box priority: first signal wins, then shields and walls.
  auto mark = [&](const Box3D& box, int id) {
    const auto [i0, i1] = g.x.range(box.xl, box.xr, tol);
    const auto [j0, j1] = g.y.range(box.yl, box.yr, tol);
    const auto [k0, k1] = g.z.range(box.zl, box.zr, tol);
    for (int k = k0; k < k1; ++k) {
      for (int j = j0; j < j1; ++j) {
        for (int i = i0; i < i1; ++i) {
          int& node = nodes[g.index(i, j, k)];
          if (node == 0) node = id;
        }
      }
    }
  };
  for (int id = 0; id < static_cast<int>(scene.conductors.size()); ++id) {
    for (const auto& box : scene.conductors[id].blocks) mark(box, kFirstConductor - id);
  }
  for (const auto& box : scene.ground_shields) mark(box, kGround);

  const auto& b = scene.boundary;
  int count = 0;
  for (int k = 0; k < nz; ++k) {
    for (int j = 0; j < ny; ++j) {
      const bool grounded = (k == 0 && b.zl == BoundaryMode::Grounded) ||
                            (k + 1 == nz && b.zr == BoundaryMode::Grounded) ||
                            (j == 0 && b.yl == BoundaryMode::Grounded) ||
                            (j + 1 == ny && b.yr == BoundaryMode::Grounded);
      for (int i = 0; i < nx; ++i) {
        int& node = nodes[g.index(i, j, k)];
        if (node < 0) continue;
        const bool wall = grounded || (i == 0 && b.xl == BoundaryMode::Grounded) ||
                          (i + 1 == nx && b.xr == BoundaryMode::Grounded);
        node = wall ? kGround : count++;
      }
    }
  }
  return count;
}

void assemble(const Grid& g, const DomainBoundary3D& b, const std::vector<int>& nodes,
              int master, int threads, Eigen::SparseMatrix<double>& lower, Eigen::VectorXd& rhs) {
  const int nx = g.x.size(), ny = g.y.size(), nz = g.z.size();
  const bool grounded = b.xl == BoundaryMode::Grounded || b.xr == BoundaryMode::Grounded ||
                        b.yl == BoundaryMode::Grounded || b.yr == BoundaryMode::Grounded ||
                        b.zl == BoundaryMode::Grounded || b.zr == BoundaryMode::Grounded;

  // Each column stores its diagonal and at most three positive-direction neighbors.
  // Count first so threads can fill disjoint compressed columns without triplets or locks.
  int* offsets = lower.outerIndexPtr();
  for (int k = 0; k < nz; ++k) {
    for (int j = 0; j < ny; ++j) {
      for (int i = 0; i < nx; ++i) {
        const int p = g.index(i, j, k);
        const int col = nodes[p];
        if (col < 0) continue;
        offsets[col + 1] = offsets[col] + 1 + (i + 1 < nx && nodes[p + 1] >= 0) +
                           (j + 1 < ny && nodes[p + nx] >= 0) + (k + 1 < nz && nodes[p + nx * ny] >= 0);
      }
    }
  }
  lower.resizeNonZeros(offsets[lower.cols()]);
  int* rows = lower.innerIndexPtr();
  double* values = lower.valuePtr();
#pragma omp parallel for schedule(static) num_threads(threads) if (threads > 1)
  for (int k = 0; k < nz; ++k) {
    for (int j = 0; j < ny; ++j) {
      for (int i = 0; i < nx; ++i) {
        const int col = nodes[g.index(i, j, k)];
        if (col < 0) continue;
        const int start = offsets[col];
        int next = start + 1;
        double diagonal = grounded ? 0.0 : g.robin(i, j, k, b);
        double source = 0.0;
        g.neighbors(i, j, k, [&](int q, double weight) {
          diagonal += weight;
          const int row = nodes[q];
          if (row == master) source += weight;
          if (row > col) {
            rows[next] = row;
            values[next++] = -weight;
          }
        });
        rows[start] = col;
        values[start] = diagonal;
        rhs[col] = source;
      }
    }
  }
}

}  // namespace

SolveResult FDM3DSolver::solve(const Scene3D& scene, int master_id) const {
  using Clock = std::chrono::steady_clock;
  const auto start = Clock::now();
  ensure_ok(check_support(scene));
  if (master_id < 0 || static_cast<std::size_t>(master_id) >= scene.conductors.size()) {
    throw_status_error(Status::error(ErrorCode::IndexOutOfRange, "sfs::fdm: 3D master_id out of range"));
  }
  const int master = kFirstConductor - master_id;
  const Grid g = build_grid(scene, _config.grid);
  std::vector<int> nodes;
  const int n = classify_nodes(g, scene, _config.grid.coord_eps, nodes);
  if (n > std::numeric_limits<int>::max() / 4) {
    throw_status_error(Status::error(ErrorCode::IndexOutOfRange, "sfs::fdm: 3D matrix exceeds index range"));
  }
  Eigen::SparseMatrix<double> lower(n, n);
  Eigen::VectorXd rhs(n);
  if (n > 0) {
    const int threads = std::min(g.z.size(), _config.exec.resolve_threads());
    assemble(g, scene.boundary, nodes, master, threads, lower, rhs);
  }
  const auto assembled = Clock::now();

  SolveResult result;
  result.master_id = master_id;
  const auto u = solve_spd_system_3d(lower, rhs, _config, result.stats);
  const auto solved = Clock::now();

  // Integrate the same dual-face fluxes without reconstructing a full-grid potential array.
  result.capacitances.assign(scene.conductors.size(), 0.0);
  result.std_errors.assign(scene.conductors.size(), 0.0);
  for (int k = 0; k < g.z.size(); ++k) {
    for (int j = 0; j < g.y.size(); ++j) {
      for (int i = 0; i < g.x.size(); ++i) {
        const int tag = nodes[g.index(i, j, k)];
        if (tag > kFirstConductor) continue;
        const double voltage = tag == master ? 1.0 : 0.0;
        g.neighbors(i, j, k, [&](int q, double weight) {
          const int neighbor = nodes[q];
          if (neighbor == tag) return;
          const double other = neighbor >= 0 ? u[neighbor] : double(neighbor == master);
          result.capacitances[kFirstConductor - tag] += weight * (voltage - other);
        });
      }
    }
  }
  result.stats.num_unknowns = n;
  result.stats.setup_ms = std::chrono::duration<double, std::milli>(assembled - start).count();
  result.stats.solve_ms = std::chrono::duration<double, std::milli>(solved - assembled).count();
  result.stats.total_ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  return result;
}

}  // namespace sfs::fdm
