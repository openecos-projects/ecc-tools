#include "LayeredGreenTable.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <numbers>
#include <string>
#include <unordered_map>
#include <utility>

#ifdef _OPENMP
#include <omp.h>
#endif

#include "sfs/core/Status.hpp"

namespace sfs::frw {

namespace {

constexpr double kPi = std::numbers::pi;

struct SlabPiece {
  double z0 = -0.5;
  double z1 = +0.5;
  double er = 1.0;
};

struct EigenMode1D {
  double lambda = 0.0;
  double val_center = 0.0;      // zeta_l(0)
  double eta_center = 0.0;      // (er * zeta_l')(0) / er_center
  std::vector<double> a_coeff;  // per slab: A_s * cos(lambda * (z - z_s)) + B_s * sin(lambda * (z - z_s))
  std::vector<double> b_coeff;
};

std::vector<AliasBucket> build_alias_table(std::span<const double> weights) {
  const std::size_t n = weights.size();
  std::vector<AliasBucket> table(n);
  if (n == 0) {
    return table;
  }

  double sum_w = 0.0;
  for (double w : weights) {
    sum_w += std::max(0.0, w);
  }
  if (!(sum_w > 0.0)) {
    for (std::size_t i = 0; i < n; ++i) {
      const auto idx = static_cast<std::uint32_t>(i);
      table[i] = {1.0, idx, idx};
    }
    return table;
  }

  const double scale = static_cast<double>(n) / sum_w;
  std::vector<double> scaled(n, 0.0);
  std::vector<std::uint32_t> small;
  std::vector<std::uint32_t> large;
  small.reserve(n);
  large.reserve(n);

  for (std::size_t i = 0; i < n; ++i) {
    scaled[i] = std::max(0.0, weights[i]) * scale;
    if (scaled[i] < 1.0) {
      small.push_back(static_cast<std::uint32_t>(i));
    } else {
      large.push_back(static_cast<std::uint32_t>(i));
    }
  }

  while (!small.empty() && !large.empty()) {
    const std::uint32_t l = small.back();
    small.pop_back();
    const std::uint32_t g = large.back();
    large.pop_back();

    table[l] = {scaled[l], l, g};
    scaled[g] = (scaled[g] + scaled[l]) - 1.0;
    if (scaled[g] < 1.0) {
      small.push_back(g);
    } else {
      large.push_back(g);
    }
  }

  for (std::uint32_t g : large) {
    table[g] = {1.0, g, g};
  }
  for (std::uint32_t l : small) {
    table[l] = {1.0, l, l};
  }
  return table;
}

template <std::size_t NHints>
void build_cdf_hints(const std::vector<double>& cdf, std::array<int, NHints>& hints) {
  static_assert(NHints >= 2);
  constexpr std::size_t kNBins = NHints - 1;
  const int n = static_cast<int>(cdf.size());
  if (n == 0) {
    hints.fill(0);
    return;
  }
  for (std::size_t b = 0; b < kNBins; ++b) {
    const double u_lo = static_cast<double>(b) / static_cast<double>(kNBins);
    const auto it = std::lower_bound(cdf.begin(), cdf.end(), u_lo);
    hints[b] = static_cast<int>(it - cdf.begin());
  }
  hints[kNBins] = n;
}

template <std::size_t NHints>
inline std::size_t lookup_cdf_with_hints(const std::vector<double>& cdf,
                                         const std::array<int, NHints>& hints,
                                         double u_cdf) noexcept {
  static_assert(NHints >= 2);
  constexpr int kNBins = static_cast<int>(NHints - 1);
  const int n = static_cast<int>(cdf.size());
  const int b = std::clamp(static_cast<int>(u_cdf * static_cast<double>(kNBins)), 0, kNBins - 1);
  const int lo = hints[static_cast<std::size_t>(b)];
  const int hi = std::min(n, hints[static_cast<std::size_t>(b + 1)] + 1);
  const auto it = std::lower_bound(cdf.begin() + lo, cdf.begin() + hi, u_cdf);
  return std::min<std::size_t>(static_cast<std::size_t>(it - cdf.begin()), static_cast<std::size_t>(n - 1));
}

inline Point3D local_face_uv_to_point(AxisDir face, double u, double v) noexcept {
  switch (face) {
    case AxisDir::XN: return {-0.5, u, v};
    case AxisDir::XP: return {+0.5, u, v};
    case AxisDir::YN: return {u, -0.5, v};
    case AxisDir::YP: return {u, +0.5, v};
    case AxisDir::ZN: return {u, v, -0.5};
    case AxisDir::ZP: return {u, v, +0.5};
  }
  return {};
}

double compute_center_er(std::span<const SlabPiece> slabs) noexcept {
  constexpr double kIfEps = 1e-11;
  for (std::size_t s = 0; s < slabs.size(); ++s) {
    if (std::abs(slabs[s].z1) <= kIfEps && s + 1 < slabs.size()) {
      return 0.5 * (slabs[s].er + slabs[s + 1].er);
    }
    if (0.0 >= slabs[s].z0 - kIfEps && 0.0 <= slabs[s].z1 + kIfEps) {
      return slabs[s].er;
    }
  }
  return slabs.empty() ? 1.0 : slabs.front().er;
}

void eval_z_top_at_center(std::span<const SlabPiece> slabs,
                          double gamma,
                          double& out_val,
                          double& out_flux) noexcept {
  const std::size_t m_cnt = slabs.size();
  if (m_cnt == 1) {
    const double em_half = std::exp(-0.5 * gamma);
    const double em_full = em_half * em_half;
    out_val = em_half / (1.0 + em_full);
    out_flux = slabs[0].er * gamma * (em_half / (1.0 - em_full));
    return;
  }

  double r_refl[64];
  double e_step[64];
  double e2_step[64];
  std::vector<double> dyn_buf;
  double* r_ptr = r_refl;
  double* e_ptr = e_step;
  double* e2_ptr = e2_step;
  if (m_cnt > 64) {
    dyn_buf.resize(3 * m_cnt);
    r_ptr = dyn_buf.data();
    e_ptr = r_ptr + m_cnt;
    e2_ptr = e_ptr + m_cnt;
  }

  r_ptr[0] = -1.0;
  for (std::size_t s = 0; s < m_cnt; ++s) {
    const double d = slabs[s].z1 - slabs[s].z0;
    const double es = std::exp(-gamma * d);
    const double e2 = es * es;
    e_ptr[s] = es;
    e2_ptr[s] = e2;
    if (s + 1 < m_cnt) {
      const double denom = std::max(1e-300, 1.0 + r_ptr[s] * e2);
      const double adm = slabs[s].er * (1.0 - r_ptr[s] * e2) / denom;
      r_ptr[s + 1] = (slabs[s + 1].er - adm) / (slabs[s + 1].er + adm);
    }
  }

  std::size_t s0 = 0;
  for (std::size_t s = 0; s < m_cnt; ++s) {
    if (0.0 <= slabs[s].z1 + 1e-12) {
      s0 = s;
      break;
    }
  }

  double v_top = 1.0;
  for (std::size_t s = m_cnt - 1; s > s0; --s) {
    const double denom = std::max(1e-300, 1.0 + r_ptr[s] * e2_ptr[s]);
    v_top *= e_ptr[s] * (1.0 + r_ptr[s]) / denom;
    if (v_top < 1e-300) {
      out_val = 0.0;
      out_flux = 0.0;
      return;
    }
  }

  const double c_s0 = v_top / std::max(1e-300, 1.0 + r_ptr[s0] * e2_ptr[s0]);
  const double a = std::exp(-gamma * std::max(0.0, slabs[s0].z1 - 0.0));
  const double b = r_ptr[s0] * e_ptr[s0] * std::exp(-gamma * std::max(0.0, 0.0 - slabs[s0].z0));
  out_val = c_s0 * (a + b);
  out_flux = slabs[s0].er * gamma * c_s0 * (a - b);
}

void eval_z_bot_at_center(std::span<const SlabPiece> rev_slabs,
                          double gamma,
                          double& out_val,
                          double& out_flux) noexcept {
  double val_rev = 0.0;
  double flux_rev = 0.0;
  eval_z_top_at_center(rev_slabs, gamma, val_rev, flux_rev);
  out_val = val_rev;
  out_flux = -flux_rev;
}

std::vector<EigenMode1D> solve_sturm_liouville_modes(std::span<const SlabPiece> slabs,
                                                     double er_center,
                                                     int num_modes) {
  const std::size_t m_cnt = slabs.size();
  std::vector<EigenMode1D> modes;
  modes.reserve(static_cast<std::size_t>(num_modes));

  if (m_cnt == 1) {
    const double er0 = slabs[0].er;
    const double norm = std::sqrt(2.0 / er0);
    for (int l = 1; l <= num_modes; ++l) {
      const double lam = static_cast<double>(l) * kPi;
      EigenMode1D em;
      em.lambda = lam;
      em.a_coeff = {0.0};
      em.b_coeff = {norm};
      em.val_center = norm * std::sin(0.5 * lam);
      em.eta_center = (er0 * lam * norm * std::cos(0.5 * lam)) / er_center;
      modes.push_back(std::move(em));
    }
    return modes;
  }

  auto prufer_phase = [&](double lam) noexcept -> double {
    if (lam <= 0.0) return 0.0;
    double theta = 0.0;
    for (std::size_t s = 0; s < m_cnt; ++s) {
      theta += lam * (slabs[s].z1 - slabs[s].z0);
      if (s + 1 < m_cnt) {
        double turns = std::floor(theta / kPi);
        double phi = theta - turns * kPi;
        if (phi >= kPi) {
          turns += 1.0;
          phi = 0.0;
        } else if (phi < 0.0) {
          phi = 0.0;
        }
        const double s_phi = std::sin(phi);
        const double c_phi = (slabs[s].er / slabs[s + 1].er) * std::cos(phi);
        theta = turns * kPi + std::atan2(s_phi, c_phi);
      }
    }
    return theta;
  };

  std::size_t s0 = 0;
  for (std::size_t s = 0; s < m_cnt; ++s) {
    if (0.0 <= slabs[s].z1 + 1e-12) {
      s0 = s;
      break;
    }
  }

  std::vector<double> af(m_cnt, 0.0), bf(m_cnt, 0.0);
  std::vector<double> ab_rev(m_cnt, 0.0), bb_rev(m_cnt, 0.0);

  double prev_lam = 0.0;
  for (int l = 1; l <= num_modes; ++l) {
    const double target = static_cast<double>(l) * kPi;
    double lo = prev_lam;
    double hi = std::max(lo + 0.5 * kPi, static_cast<double>(l) * kPi);
    while (prufer_phase(hi) < target) {
      lo = hi;
      hi += kPi;
    }
    for (int it = 0; it < 60; ++it) {
      const double mid = 0.5 * (lo + hi);
      if (prufer_phase(mid) < target) {
        lo = mid;
      } else {
        hi = mid;
      }
    }
    const double lam = 0.5 * (lo + hi);
    prev_lam = lam;

    af[0] = 0.0;
    bf[0] = 1.0;
    for (std::size_t s = 0; s < s0; ++s) {
      const double d = slabs[s].z1 - slabs[s].z0;
      const double c = std::cos(lam * d);
      const double sn = std::sin(lam * d);
      const double val_end = af[s] * c + bf[s] * sn;
      const double slp_end = -af[s] * sn + bf[s] * c;
      af[s + 1] = val_end;
      bf[s + 1] = (slabs[s].er / slabs[s + 1].er) * slp_end;
      const double mag = std::hypot(af[s + 1], bf[s + 1]);
      if (mag > 1e6 || (mag > 0.0 && mag < 1e-6)) {
        const double inv = 1.0 / mag;
        for (std::size_t j = 0; j <= s + 1; ++j) {
          af[j] *= inv;
          bf[j] *= inv;
        }
      }
    }

    ab_rev[m_cnt - 1] = 0.0;
    bb_rev[m_cnt - 1] = 1.0;
    for (std::size_t s = m_cnt - 1; s > s0; --s) {
      const double d = slabs[s].z1 - slabs[s].z0;
      const double c = std::cos(lam * d);
      const double sn = std::sin(lam * d);
      const double val_beg = ab_rev[s] * c + bb_rev[s] * sn;
      const double neg_slp_beg = -ab_rev[s] * sn + bb_rev[s] * c;
      ab_rev[s - 1] = val_beg;
      bb_rev[s - 1] = (slabs[s].er / slabs[s - 1].er) * neg_slp_beg;
      const double mag = std::hypot(ab_rev[s - 1], bb_rev[s - 1]);
      if (mag > 1e6 || (mag > 0.0 && mag < 1e-6)) {
        const double inv = 1.0 / mag;
        for (std::size_t j = s - 1; j < m_cnt; ++j) {
          ab_rev[j] *= inv;
          bb_rev[j] *= inv;
        }
      }
    }

    const double z_mid = 0.5 * (slabs[s0].z0 + slabs[s0].z1);
    const double uf = z_mid - slabs[s0].z0;
    const double wb = slabs[s0].z1 - z_mid;
    const double vf = af[s0] * std::cos(lam * uf) + bf[s0] * std::sin(lam * uf);
    const double df = -af[s0] * std::sin(lam * uf) + bf[s0] * std::cos(lam * uf);
    const double vb = ab_rev[s0] * std::cos(lam * wb) + bb_rev[s0] * std::sin(lam * wb);
    const double db = ab_rev[s0] * std::sin(lam * wb) - bb_rev[s0] * std::cos(lam * wb);
    const double kappa = (vf * vb + df * db) / std::max(1e-300, vb * vb + db * db);

    EigenMode1D em;
    em.lambda = lam;
    em.a_coeff.resize(m_cnt, 0.0);
    em.b_coeff.resize(m_cnt, 0.0);
    for (std::size_t s = 0; s <= s0; ++s) {
      em.a_coeff[s] = af[s];
      em.b_coeff[s] = bf[s];
    }
    for (std::size_t s = s0 + 1; s < m_cnt; ++s) {
      const double d = slabs[s].z1 - slabs[s].z0;
      const double c = std::cos(lam * d);
      const double sn = std::sin(lam * d);
      em.a_coeff[s] = kappa * (ab_rev[s] * c + bb_rev[s] * sn);
      em.b_coeff[s] = kappa * (ab_rev[s] * sn - bb_rev[s] * c);
    }

    double norm_sq = 0.0;
    for (std::size_t s = 0; s < m_cnt; ++s) {
      const double d = slabs[s].z1 - slabs[s].z0;
      const double a = em.a_coeff[s];
      const double b = em.b_coeff[s];
      const double two_ld = 2.0 * lam * d;
      const double seg_int =
          0.5 * (a * a + b * b) * d +
          0.25 * (a * a - b * b) * std::sin(two_ld) / lam +
          0.5 * a * b * (1.0 - std::cos(two_ld)) / lam;
      norm_sq += slabs[s].er * seg_int;
    }
    const double inv_norm = 1.0 / std::sqrt(std::max(1e-300, norm_sq));
    for (std::size_t s = 0; s < m_cnt; ++s) {
      em.a_coeff[s] *= inv_norm;
      em.b_coeff[s] *= inv_norm;
    }

    const double u0 = 0.0 - slabs[s0].z0;
    const double c0 = std::cos(lam * u0);
    const double s0_sin = std::sin(lam * u0);
    em.val_center = em.a_coeff[s0] * c0 + em.b_coeff[s0] * s0_sin;
    const double flux0 =
        slabs[s0].er * lam * (-em.a_coeff[s0] * s0_sin + em.b_coeff[s0] * c0);
    em.eta_center = flux0 / er_center;

    modes.push_back(std::move(em));
  }

  return modes;
}

double integrate_mode_on_interval(const EigenMode1D& em,
                                  std::span<const SlabPiece> slabs,
                                  double v0,
                                  double v1) noexcept {
  double sum = 0.0;
  const double lam = em.lambda;
  for (std::size_t s = 0; s < slabs.size(); ++s) {
    const double za = std::max(v0, slabs[s].z0);
    const double zb = std::min(v1, slabs[s].z1);
    if (zb <= za + 1e-14) {
      continue;
    }
    const double ua = za - slabs[s].z0;
    const double ub = zb - slabs[s].z0;
    const double a = em.a_coeff[s];
    const double b = em.b_coeff[s];
    sum += (slabs[s].er / lam) *
           (a * (std::sin(lam * ub) - std::sin(lam * ua)) +
            b * (std::cos(lam * ua) - std::cos(lam * ub)));
  }
  return sum;
}

}  // namespace

TwoLayerCubeTable::TwoLayerCubeTable(double er_below,
                                     double er_above,
                                     int slot_k,
                                     int z_slots,
                                     int panels_per_edge)
    : _np(panels_per_edge),
      _half_np(_np / 2),
      _use_xy_symmetry((_np & 1) == 0),
      _inv_np(_np > 0 ? (1.0 / static_cast<double>(_np)) : 1.0),
      _z_slots(z_slots),
      _slot_k(slot_k),
      _z_interface(-0.5 + static_cast<double>(slot_k) / static_cast<double>(z_slots)),
      _er_below(er_below),
      _er_above(er_above) {
  if (_np < 4 || (_np % 2) != 0 || _z_slots < 2 || (_np % _z_slots) != 0) {
    throw_status_error(Status::error(
        ErrorCode::InvalidConfig,
        "sfs::frw::TwoLayerCubeTable: panels_per_edge must be even and divisible by z_slots"));
  }
  if (_slot_k <= 0 || _slot_k >= _z_slots) {
    throw_status_error(Status::error(
        ErrorCode::IndexOutOfRange,
        "sfs::frw::TwoLayerCubeTable: slot_k must be in [1, z_slots - 1]"));
  }
  if (_er_below <= 0.0 || _er_above <= 0.0) {
    throw_status_error(Status::error(
        ErrorCode::InvalidDielectric,
        "sfs::frw::TwoLayerCubeTable: permittivity must be positive"));
  }

  const double rho = _er_above / _er_below;
  const LocalDielectricSlab two_slabs[2] = {
      {-0.5, _z_interface, 1.0},
      {_z_interface, +0.5, rho},
  };
  build_from_slabs(std::span<const LocalDielectricSlab>(two_slabs, 2), /*compute_gradients=*/true);
}

TwoLayerCubeTable::TwoLayerCubeTable(std::span<const LocalDielectricSlab> local_slabs,
                                     int panels_per_edge,
                                     bool compute_gradients)
    : _np(panels_per_edge),
      _half_np(_np / 2),
      _use_xy_symmetry((_np & 1) == 0),
      _inv_np(_np > 0 ? (1.0 / static_cast<double>(_np)) : 1.0),
      _z_slots(2),
      _slot_k(1),
      _z_interface(0.0),
      _er_below(local_slabs.empty() ? 1.0 : local_slabs.front().er),
      _er_above(local_slabs.empty() ? 1.0 : local_slabs.back().er) {
  if (_np < 4 || (_np % 2) != 0) {
    throw_status_error(Status::error(
        ErrorCode::InvalidConfig,
        "sfs::frw::TwoLayerCubeTable: panels_per_edge must be even and >= 4"));
  }
  if (local_slabs.empty()) {
    throw_status_error(Status::error(
        ErrorCode::InvalidDielectric,
        "sfs::frw::TwoLayerCubeTable: local_slabs must not be empty"));
  }
  build_from_slabs(local_slabs, compute_gradients);
}

void TwoLayerCubeTable::build_from_slabs(std::span<const LocalDielectricSlab> local_slabs,
                                         bool compute_gradients) {
  double er_min = std::numeric_limits<double>::infinity();
  double er_max = 0.0;
  for (const auto& ls : local_slabs) {
    if (!(ls.er > 0.0)) {
      throw_status_error(Status::error(
          ErrorCode::InvalidDielectric,
          "sfs::frw::TwoLayerCubeTable: slab permittivity must be positive"));
    }
    er_min = std::min(er_min, ls.er);
    er_max = std::max(er_max, ls.er);
  }
  const double er_scale = std::sqrt(er_min * er_max);

  std::vector<SlabPiece> slabs;
  slabs.reserve(local_slabs.size());
  for (const auto& ls : local_slabs) {
    const double z0 = std::max(-0.5, ls.z0);
    const double z1 = std::min(+0.5, ls.z1);
    if (z1 <= z0 + 1e-12) continue;
    const double er_norm = ls.er / er_scale;
    if (!slabs.empty() && std::abs(z0 - slabs.back().z1) <= 1e-11 &&
        std::abs(er_norm - slabs.back().er) <= 1e-11 * std::max(1.0, er_norm)) {
      slabs.back().z1 = z1;
    } else {
      slabs.push_back({z0, z1, er_norm});
    }
  }
  if (slabs.empty()) {
    slabs.push_back({-0.5, +0.5, 1.0});
  } else {
    slabs.front().z0 = -0.5;
    slabs.back().z1 = +0.5;
  }

  std::vector<SlabPiece> rev_slabs;
  rev_slabs.reserve(slabs.size());
  for (auto it = slabs.rbegin(); it != slabs.rend(); ++it) {
    rev_slabs.push_back({-it->z1, -it->z0, it->er});
  }

  const double er_center = compute_center_er(slabs);

  std::vector<double> grid(static_cast<std::size_t>(_np + 1), 0.0);
  for (int idx = 0; idx <= _np; ++idx) {
    grid[static_cast<std::size_t>(idx)] = -0.5 + static_cast<double>(idx) * _inv_np;
  }

  const int n_tiles = _np * _np;
  const int total_panels = 6 * n_tiles;

  const int n_horiz = compute_gradients ? 23 : 14;
  const int n_z_modes = 2 * n_horiz;

  std::vector<double> cos_int(static_cast<std::size_t>(n_horiz * _np), 0.0);
  for (int a = 0; a < n_horiz; ++a) {
    const double m = static_cast<double>(2 * a + 1);
    const double inv_mpi = 1.0 / (m * kPi);
    for (int i = 0; i < _np; ++i) {
      cos_int[static_cast<std::size_t>(a * _np + i)] =
          (std::sin(m * kPi * grid[static_cast<std::size_t>(i + 1)]) -
           std::sin(m * kPi * grid[static_cast<std::size_t>(i)])) *
          inv_mpi;
    }
  }

  std::vector<double> sin_diff;
  if (compute_gradients) {
    sin_diff.assign(static_cast<std::size_t>(n_horiz * _np), 0.0);
    for (int idx_k = 0; idx_k < n_horiz; ++idx_k) {
      const double two_k_pi = 2.0 * static_cast<double>(idx_k + 1) * kPi;
      for (int i = 0; i < _np; ++i) {
        sin_diff[static_cast<std::size_t>(idx_k * _np + i)] =
            std::cos(two_k_pi * grid[static_cast<std::size_t>(i)]) -
            std::cos(two_k_pi * grid[static_cast<std::size_t>(i + 1)]);
      }
    }
  }

  const std::vector<EigenMode1D> z_modes =
      solve_sturm_liouville_modes(slabs, er_center, n_z_modes);

  std::vector<double> z_mode_int(static_cast<std::size_t>(n_z_modes * _np), 0.0);
  for (int l = 0; l < n_z_modes; ++l) {
    for (int iv = 0; iv < _np; ++iv) {
      z_mode_int[static_cast<std::size_t>(l * _np + iv)] = integrate_mode_on_interval(
          z_modes[static_cast<std::size_t>(l)],
          slabs,
          grid[static_cast<std::size_t>(iv)],
          grid[static_cast<std::size_t>(iv + 1)]);
    }
  }

  std::vector<double> zp_prob(static_cast<std::size_t>(n_tiles), 0.0);
  std::vector<double> zn_prob(static_cast<std::size_t>(n_tiles), 0.0);
  std::vector<double> zp_wz(compute_gradients ? static_cast<std::size_t>(n_tiles) : 0, 0.0);
  std::vector<double> zn_wz(compute_gradients ? static_cast<std::size_t>(n_tiles) : 0, 0.0);
  std::vector<double> zp_wx(compute_gradients ? static_cast<std::size_t>(n_tiles) : 0, 0.0);
  std::vector<double> zn_wx(compute_gradients ? static_cast<std::size_t>(n_tiles) : 0, 0.0);

  const int prob_iu_limit = (!compute_gradients && _use_xy_symmetry) ? _half_np : _np;
  const int prob_z_iv_limit = (!compute_gradients && _use_xy_symmetry) ? _half_np : _np;

  for (int a = 0; a < n_horiz; ++a) {
    const double m = static_cast<double>(2 * a + 1);
    for (int b = 0; b < n_horiz; ++b) {
      const double n = static_cast<double>(2 * b + 1);
      const double gamma = kPi * std::hypot(m, n);

      double val_top = 0.0, flux_top = 0.0;
      double val_bot = 0.0, flux_bot = 0.0;
      eval_z_top_at_center(slabs, gamma, val_top, flux_top);
      eval_z_bot_at_center(rev_slabs, gamma, val_bot, flux_bot);

      const double cp_top = 4.0 * val_top;
      const double cp_bot = 4.0 * val_bot;
      const double cwz_top = 4.0 * (flux_top / er_center);
      const double cwz_bot = 4.0 * (flux_bot / er_center);

      for (int iu = 0; iu < prob_iu_limit; ++iu) {
        const double cu = cos_int[static_cast<std::size_t>(a * _np + iu)];
        for (int iv = 0; iv < prob_z_iv_limit; ++iv) {
          const double w_uv = cu * cos_int[static_cast<std::size_t>(b * _np + iv)];
          const auto tid = static_cast<std::size_t>(iu * _np + iv);
          zp_prob[tid] += cp_top * w_uv;
          zn_prob[tid] += cp_bot * w_uv;
          if (compute_gradients) {
            zp_wz[tid] += cwz_top * w_uv;
            zn_wz[tid] += cwz_bot * w_uv;
          }
        }
      }
    }

    if (compute_gradients) {
      for (int idx_k = 0; idx_k < n_horiz; ++idx_k) {
        const double two_k = 2.0 * static_cast<double>(idx_k + 1);
        const double gamma = kPi * std::hypot(two_k, m);
        double val_top = 0.0, flux_top = 0.0;
        double val_bot = 0.0, flux_bot = 0.0;
        eval_z_top_at_center(slabs, gamma, val_top, flux_top);
        eval_z_bot_at_center(rev_slabs, gamma, val_bot, flux_bot);

        const double cwx_top = 4.0 * val_top;
        const double cwx_bot = 4.0 * val_bot;
        for (int iu = 0; iu < _np; ++iu) {
          const double su = sin_diff[static_cast<std::size_t>(idx_k * _np + iu)];
          for (int iv = 0; iv < _np; ++iv) {
            const double w_uv = su * cos_int[static_cast<std::size_t>(a * _np + iv)];
            const auto tid = static_cast<std::size_t>(iu * _np + iv);
            zp_wx[tid] += cwx_top * w_uv;
            zn_wx[tid] += cwx_bot * w_uv;
          }
        }
      }
    }
  }

  std::vector<double> side_prob(static_cast<std::size_t>(n_tiles), 0.0);
  std::vector<double> side_wz(compute_gradients ? static_cast<std::size_t>(n_tiles) : 0, 0.0);
  std::vector<double> xp_wx(compute_gradients ? static_cast<std::size_t>(n_tiles) : 0, 0.0);
  std::vector<double> yp_wx(compute_gradients ? static_cast<std::size_t>(n_tiles) : 0, 0.0);

  for (int l = 0; l < n_z_modes; ++l) {
    const EigenMode1D& zm = z_modes[static_cast<std::size_t>(l)];
    const bool has_val = std::abs(zm.val_center) > 1e-16;
    const bool has_eta = compute_gradients && (std::abs(zm.eta_center) > 1e-16);
    if (!has_val && !has_eta) continue;

    for (int b = 0; b < n_horiz; ++b) {
      const double n_pi = static_cast<double>(2 * b + 1) * kPi;
      const double gamma = std::hypot(zm.lambda, n_pi);
      const double em_half = std::exp(-0.5 * gamma);
      if (em_half < 1e-32) continue;
      const double em_full = em_half * em_half;
      const double sech_half = em_half / (1.0 + em_full);

      const double cp = 2.0 * zm.val_center * sech_half;
      const double cwz = compute_gradients ? (2.0 * zm.eta_center * sech_half) : 0.0;
      const double cwx_xp =
          (compute_gradients && has_val)
              ? (2.0 * zm.val_center * gamma * (em_half / (1.0 - em_full)))
              : 0.0;

      for (int iu = 0; iu < prob_iu_limit; ++iu) {
        const double cu = cos_int[static_cast<std::size_t>(b * _np + iu)];
        for (int iv = 0; iv < _np; ++iv) {
          const double w_uv = cu * z_mode_int[static_cast<std::size_t>(l * _np + iv)];
          const auto tid = static_cast<std::size_t>(iu * _np + iv);
          if (has_val) {
            side_prob[tid] += cp * w_uv;
            if (compute_gradients) {
              xp_wx[tid] += cwx_xp * w_uv;
            }
          }
          if (has_eta) {
            side_wz[tid] += cwz * w_uv;
          }
        }
      }
    }

    if (compute_gradients && has_val) {
      for (int idx_k = 0; idx_k < n_horiz; ++idx_k) {
        const double two_k_pi = 2.0 * static_cast<double>(idx_k + 1) * kPi;
        const double gamma = std::hypot(zm.lambda, two_k_pi);
        const double em_half = std::exp(-0.5 * gamma);
        if (em_half < 1e-32) continue;
        const double em_full = em_half * em_half;
        const double cwx_yp = 2.0 * zm.val_center * (em_half / (1.0 + em_full));

        for (int iu = 0; iu < _np; ++iu) {
          const double su = sin_diff[static_cast<std::size_t>(idx_k * _np + iu)];
          for (int iv = 0; iv < _np; ++iv) {
            const double w_uv = su * z_mode_int[static_cast<std::size_t>(l * _np + iv)];
            yp_wx[static_cast<std::size_t>(iu * _np + iv)] += cwx_yp * w_uv;
          }
        }
      }
    }
  }

  if (_use_xy_symmetry) {
    const int n_side_sym = _half_np * _np;
    const int n_quad = _half_np * _half_np;
    std::vector<double> sym_weights(static_cast<std::size_t>(n_side_sym + 2 * n_quad), 0.0);
    for (int iu = 0; iu < _half_np; ++iu) {
      for (int iv = 0; iv < _np; ++iv) {
        sym_weights[static_cast<std::size_t>(iu * _np + iv)] =
            8.0 * std::max(0.0, side_prob[static_cast<std::size_t>(iu * _np + iv)]);
      }
      for (int iv = 0; iv < _half_np; ++iv) {
        const auto q = static_cast<std::size_t>(iu * _half_np + iv);
        const auto tid = static_cast<std::size_t>(iu * _np + iv);
        sym_weights[static_cast<std::size_t>(n_side_sym) + q] = 4.0 * std::max(0.0, zn_prob[tid]);
        sym_weights[static_cast<std::size_t>(n_side_sym + n_quad) + q] = 4.0 * std::max(0.0, zp_prob[tid]);
      }
    }
    _surface_alias = build_alias_table(sym_weights);
  }

  if (!compute_gradients) {
    if (!_use_xy_symmetry) {
      std::vector<double> all_probs(static_cast<std::size_t>(total_panels), 0.0);
      auto panel_id = [&](AxisDir f, int iu, int iv) noexcept -> std::size_t {
        return static_cast<std::size_t>((static_cast<int>(f) * _np + iu) * _np + iv);
      };
      for (int iu = 0; iu < _np; ++iu) {
        for (int iv = 0; iv < _np; ++iv) {
          const auto tid = static_cast<std::size_t>(iu * _np + iv);
          all_probs[panel_id(AxisDir::XN, iu, iv)] = std::max(0.0, side_prob[tid]);
          all_probs[panel_id(AxisDir::XP, iu, iv)] = std::max(0.0, side_prob[tid]);
          all_probs[panel_id(AxisDir::YN, iu, iv)] = std::max(0.0, side_prob[tid]);
          all_probs[panel_id(AxisDir::YP, iu, iv)] = std::max(0.0, side_prob[tid]);
          all_probs[panel_id(AxisDir::ZN, iu, iv)] = std::max(0.0, zn_prob[tid]);
          all_probs[panel_id(AxisDir::ZP, iu, iv)] = std::max(0.0, zp_prob[tid]);
        }
      }
      _surface_alias = build_alias_table(all_probs);
    }
    return;
  }

  _panel_probs.assign(static_cast<std::size_t>(total_panels), 0.0);
  _panel_grad_z.assign(static_cast<std::size_t>(total_panels), 0.0);
  _panel_grad_x.assign(static_cast<std::size_t>(total_panels), 0.0);

  auto panel_id = [&](AxisDir f, int iu, int iv) noexcept -> std::size_t {
    return static_cast<std::size_t>((static_cast<int>(f) * _np + iu) * _np + iv);
  };

  for (int iu = 0; iu < _np; ++iu) {
    for (int iv = 0; iv < _np; ++iv) {
      const auto tid = static_cast<std::size_t>(iu * _np + iv);
      const auto id_xn = panel_id(AxisDir::XN, iu, iv);
      const auto id_xp = panel_id(AxisDir::XP, iu, iv);
      const auto id_yn = panel_id(AxisDir::YN, iu, iv);
      const auto id_yp = panel_id(AxisDir::YP, iu, iv);
      const auto id_zn = panel_id(AxisDir::ZN, iu, iv);
      const auto id_zp = panel_id(AxisDir::ZP, iu, iv);

      _panel_probs[id_xn] = std::max(0.0, side_prob[tid]);
      _panel_probs[id_xp] = std::max(0.0, side_prob[tid]);
      _panel_probs[id_yn] = std::max(0.0, side_prob[tid]);
      _panel_probs[id_yp] = std::max(0.0, side_prob[tid]);
      _panel_probs[id_zn] = std::max(0.0, zn_prob[tid]);
      _panel_probs[id_zp] = std::max(0.0, zp_prob[tid]);

      _panel_grad_z[id_xn] = side_wz[tid];
      _panel_grad_z[id_xp] = side_wz[tid];
      _panel_grad_z[id_yn] = side_wz[tid];
      _panel_grad_z[id_yp] = side_wz[tid];
      _panel_grad_z[id_zn] = zn_wz[tid];
      _panel_grad_z[id_zp] = zp_wz[tid];

      _panel_grad_x[id_xn] = -xp_wx[tid];
      _panel_grad_x[id_xp] = +xp_wx[tid];
      _panel_grad_x[id_yn] = yp_wx[tid];
      _panel_grad_x[id_yp] = yp_wx[tid];
      _panel_grad_x[id_zn] = zn_wx[tid];
      _panel_grad_x[id_zp] = zp_wx[tid];
    }
  }

  if (!_use_xy_symmetry) {
    _surface_alias = build_alias_table(_panel_probs);
  }

  double sum_z_pos = 0.0;
  double sum_z_neg = 0.0;
  double sum_x_pos = 0.0;
  double sum_x_neg = 0.0;

  for (int pid = 0; pid < total_panels; ++pid) {
    const auto p_idx = static_cast<std::size_t>(pid);
    const double wz = _panel_grad_z[p_idx];
    if (wz > 1e-15) {
      _z_grad_pos_panels.push_back(pid);
      sum_z_pos += wz;
      _z_grad_pos_cdf.push_back(sum_z_pos);
    } else if (wz < -1e-15) {
      _z_grad_neg_panels.push_back(pid);
      sum_z_neg += (-wz);
      _z_grad_neg_cdf.push_back(sum_z_neg);
    }

    const double wx = _panel_grad_x[p_idx];
    if (wx > 1e-15) {
      _x_grad_pos_panels.push_back(pid);
      sum_x_pos += wx;
      _x_grad_pos_cdf.push_back(sum_x_pos);
    } else if (wx < -1e-15) {
      _x_grad_neg_panels.push_back(pid);
      sum_x_neg += (-wx);
      _x_grad_neg_cdf.push_back(sum_x_neg);
    }
  }

  _k_unit_z = sum_z_pos + sum_z_neg;
  _k_unit_x = sum_x_pos + sum_x_neg;

  for (double& c : _z_grad_pos_cdf) c /= sum_z_pos;
  if (!_z_grad_pos_cdf.empty()) _z_grad_pos_cdf.back() = 1.0;
  build_cdf_hints(_z_grad_pos_cdf, _z_grad_pos_hints);

  for (double& c : _z_grad_neg_cdf) c /= sum_z_neg;
  if (!_z_grad_neg_cdf.empty()) _z_grad_neg_cdf.back() = 1.0;
  build_cdf_hints(_z_grad_neg_cdf, _z_grad_neg_hints);

  for (double& c : _x_grad_pos_cdf) c /= sum_x_pos;
  if (!_x_grad_pos_cdf.empty()) _x_grad_pos_cdf.back() = 1.0;
  build_cdf_hints(_x_grad_pos_cdf, _x_grad_pos_hints);

  for (double& c : _x_grad_neg_cdf) c /= sum_x_neg;
  if (!_x_grad_neg_cdf.empty()) _x_grad_neg_cdf.back() = 1.0;
  build_cdf_hints(_x_grad_neg_cdf, _x_grad_neg_hints);
}

Point3D TwoLayerCubeTable::local_panel_center(int panel_idx) const {
  const int n_tiles = _np * _np;
  if (panel_idx < 0 || panel_idx >= 6 * n_tiles) {
    throw_status_error(Status::error(
        ErrorCode::IndexOutOfRange,
        "sfs::frw::TwoLayerCubeTable::local_panel_center(): panel_idx out of range"));
  }
  const int face_id = panel_idx / n_tiles;
  const int rem = panel_idx - face_id * n_tiles;
  const int iu = rem / _np;
  const int iv = rem - iu * _np;
  const double um = -0.5 + (static_cast<double>(iu) + 0.5) * _inv_np;
  const double vm = -0.5 + (static_cast<double>(iv) + 0.5) * _inv_np;
  return local_face_uv_to_point(static_cast<AxisDir>(face_id), um, vm);
}

Point3D TwoLayerCubeTable::sample_surface_hop(Point3D center, double side_len, Rng& rng) const {
  constexpr double kInv2Pow26 = 1.0 / 67108864.0;
  AxisDir face = AxisDir::ZP;
  int iu = 0;
  int iv = 0;

  const int n_buckets = static_cast<int>(_surface_alias.size());
  const double u_scaled = rng.uniform01() * static_cast<double>(n_buckets);
  int slot = static_cast<int>(u_scaled);
  if (slot >= n_buckets) slot = n_buckets - 1;
  const double frac = u_scaled - static_cast<double>(slot);
  const AliasBucket& b = _surface_alias[static_cast<std::size_t>(slot)];
  const int sym_idx = static_cast<int>((frac < b.prob) ? b.primary : b.alias);

  const std::uint64_t rbits = rng.next_u64();
  const double u_jit = static_cast<double>((rbits >> 4) & 0x3FFFFFFULL) * kInv2Pow26;
  const double v_jit = static_cast<double>((rbits >> 30) & 0x3FFFFFFULL) * kInv2Pow26;

  if (_use_xy_symmetry) {
    const int n_side_sym = _half_np * _np;
    const int n_quad = _half_np * _half_np;
    if (sym_idx < n_side_sym) {
      face = static_cast<AxisDir>(rbits & 3ULL);
      const int iu_half = sym_idx / _np;
      iv = sym_idx - iu_half * _np;
      iu = (rbits & 4ULL) ? (_np - 1 - iu_half) : iu_half;
    } else {
      const int rem_z = sym_idx - n_side_sym;
      const bool is_zp = (rem_z >= n_quad);
      face = is_zp ? AxisDir::ZP : AxisDir::ZN;
      const int q_tid = is_zp ? (rem_z - n_quad) : rem_z;
      const int iu_half = q_tid / _half_np;
      const int iv_half = q_tid - iu_half * _half_np;
      iu = (rbits & 1ULL) ? (_np - 1 - iu_half) : iu_half;
      iv = (rbits & 2ULL) ? (_np - 1 - iv_half) : iv_half;
    }
  } else {
    const int n_tiles = _np * _np;
    const int face_id = sym_idx / n_tiles;
    const int rem = sym_idx - face_id * n_tiles;
    face = static_cast<AxisDir>(face_id);
    iu = rem / _np;
    iv = rem - iu * _np;
  }

  const double u = -0.5 + (static_cast<double>(iu) + u_jit) * _inv_np;
  const double v = -0.5 + (static_cast<double>(iv) + v_jit) * _inv_np;
  const Point3D lp = local_face_uv_to_point(face, u, v);

  return {
      center.x + side_len * lp.x,
      center.y + side_len * lp.y,
      center.z + side_len * lp.z,
  };
}

Point3D TwoLayerCubeTable::sample_first_hop_with_u(Point3D center,
                                                   double side_len,
                                                   AxisDir normal_dir,
                                                   bool positive_weight_half,
                                                   double u_cdf,
                                                   double u_jit,
                                                   double v_jit) const {
  const std::vector<double>* cdf_ptr = nullptr;
  const std::vector<int>* panels_ptr = nullptr;
  const std::array<int, kCdfHintBins + 1>* hints_ptr = nullptr;

  if (normal_dir == AxisDir::ZP) {
    cdf_ptr = positive_weight_half ? &_z_grad_neg_cdf : &_z_grad_pos_cdf;
    panels_ptr = positive_weight_half ? &_z_grad_neg_panels : &_z_grad_pos_panels;
    hints_ptr = positive_weight_half ? &_z_grad_neg_hints : &_z_grad_pos_hints;
  } else if (normal_dir == AxisDir::ZN) {
    cdf_ptr = positive_weight_half ? &_z_grad_pos_cdf : &_z_grad_neg_cdf;
    panels_ptr = positive_weight_half ? &_z_grad_pos_panels : &_z_grad_neg_panels;
    hints_ptr = positive_weight_half ? &_z_grad_pos_hints : &_z_grad_neg_hints;
  } else {
    cdf_ptr = positive_weight_half ? &_x_grad_neg_cdf : &_x_grad_pos_cdf;
    panels_ptr = positive_weight_half ? &_x_grad_neg_panels : &_x_grad_pos_panels;
    hints_ptr = positive_weight_half ? &_x_grad_neg_hints : &_x_grad_pos_hints;
  }

  const std::size_t sub_idx = lookup_cdf_with_hints(*cdf_ptr, *hints_ptr, u_cdf);
  const int pid = (*panels_ptr)[sub_idx];

  const int n_tiles = _np * _np;
  const int face_id = pid / n_tiles;
  const int rem = pid - face_id * n_tiles;
  const int iu = rem / _np;
  const int iv = rem - iu * _np;

  const double u = -0.5 + (static_cast<double>(iu) + u_jit) * _inv_np;
  const double v = -0.5 + (static_cast<double>(iv) + v_jit) * _inv_np;
  const Point3D lp = local_face_uv_to_point(static_cast<AxisDir>(face_id), u, v);

  Point3D rot = lp;
  switch (normal_dir) {
    case AxisDir::ZP:
    case AxisDir::ZN:
      rot = lp;
      break;
    case AxisDir::XP:
      rot = {+lp.x, +lp.y, +lp.z};
      break;
    case AxisDir::XN:
      rot = {-lp.x, -lp.y, +lp.z};
      break;
    case AxisDir::YP:
      rot = {-lp.y, +lp.x, +lp.z};
      break;
    case AxisDir::YN:
      rot = {+lp.y, -lp.x, +lp.z};
      break;
  }

  return {
      center.x + side_len * rot.x,
      center.y + side_len * rot.y,
      center.z + side_len * rot.z,
  };
}

LayeredGreenTableSet::LayeredGreenTableSet(const std::vector<DielectricPair>& pairs,
                                           int z_slots,
                                           int panels_per_edge,
                                           int num_threads)
    : _z_slots(z_slots) {
  if (pairs.empty()) {
    return;
  }

  const int active_threads =
#ifdef _OPENMP
      (num_threads > 0) ? num_threads : std::max(1, omp_get_max_threads());
#else
      1;
#endif
  (void)active_threads;

  static std::mutex cache_mutex;
  static std::unordered_map<std::string, std::unique_ptr<std::vector<TwoLayerCubeTable>>> cache;

  _pair_tables.resize(pairs.size(), nullptr);

  for (std::size_t i = 0; i < pairs.size(); ++i) {
    const double rho = pairs[i].er_above / pairs[i].er_below;
    const std::int64_t rho_key = static_cast<std::int64_t>(std::llround(rho * 1e6));
    const std::string key = std::to_string(panels_per_edge) + "_" + std::to_string(z_slots) +
                            "_" + std::to_string(rho_key);

    {
      std::lock_guard<std::mutex> lk(cache_mutex);
      const auto found = cache.find(key);
      if (found != cache.end()) {
        _pair_tables[i] = found->second.get();
        continue;
      }
    }

    auto built = std::make_unique<std::vector<TwoLayerCubeTable>>(
        static_cast<std::size_t>(z_slots));

    if (active_threads > 1) {
      #pragma omp parallel for schedule(dynamic) num_threads(active_threads)
      for (int k = 1; k < z_slots; ++k) {
        (*built)[static_cast<std::size_t>(k)] =
            TwoLayerCubeTable(1.0, rho, k, z_slots, panels_per_edge);
      }
    } else {
      for (int k = 1; k < z_slots; ++k) {
        (*built)[static_cast<std::size_t>(k)] =
            TwoLayerCubeTable(1.0, rho, k, z_slots, panels_per_edge);
      }
    }

    {
      std::lock_guard<std::mutex> lk(cache_mutex);
      auto [it, inserted] = cache.emplace(key, std::move(built));
      (void)inserted;
      _pair_tables[i] = it->second.get();
    }
  }
}

const TwoLayerCubeTable& LayeredGreenTableSet::table(int pair_id, int slot_k) const {
  return _pair_tables.at(static_cast<std::size_t>(pair_id))->at(static_cast<std::size_t>(slot_k));
}

StackMacroGreenBank::StackMacroGreenBank(const Scene3D& scene,
                                         const SpatialIndex3D& spatial_idx,
                                         int num_threads) {
  const auto& ifaces = spatial_idx.dielectric_interfaces();
  if (ifaces.size() < 2 || scene.dielectric_layers.empty()) {
    return;
  }

  std::vector<DielectricLayer> sorted = scene.dielectric_layers;
  std::sort(sorted.begin(), sorted.end(), [](const DielectricLayer& a, const DielectricLayer& b) {
    return a.z0 < b.z0;
  });

  std::vector<LocalDielectricSlab> world_slabs;
  world_slabs.reserve(sorted.size() + 4);
  constexpr double kInfZ = 1e12;
  world_slabs.push_back({-kInfZ, sorted.front().z0, sorted.front().er});
  for (const DielectricLayer& dl : sorted) {
    if (dl.z1 <= dl.z0 + 1e-11) continue;
    if (dl.z0 > world_slabs.back().z1 + 1e-9) {
      world_slabs.push_back({world_slabs.back().z1, dl.z0, scene.background_er});
    }
    if (std::abs(dl.er - world_slabs.back().er) <= 1e-9) {
      world_slabs.back().z1 = std::max(world_slabs.back().z1, dl.z1);
    } else {
      world_slabs.push_back({world_slabs.back().z1, dl.z1, dl.er});
    }
  }
  if (std::abs(scene.background_er - world_slabs.back().er) <= 1e-9) {
    world_slabs.back().z1 = +kInfZ;
  } else {
    world_slabs.push_back({world_slabs.back().z1, +kInfZ, scene.background_er});
  }

  const double z_if_min = ifaces.front().z;
  const double z_if_max = ifaces.back().z;
  const bool gnd_bot = spatial_idx.ground_bottom();
  const double gnd_z = spatial_idx.ground_z();
  const double base_z = gnd_bot ? std::min(gnd_z, z_if_min) : z_if_min;
  const double stack_span = std::max(1e-3, z_if_max - base_z);

  const int active_threads =
#ifdef _OPENMP
      (num_threads > 0) ? num_threads : std::max(1, omp_get_max_threads());
#else
      1;
#endif
  (void)active_threads;

  constexpr double kFracs[7] = {0.012, 0.023, 0.045, 0.090, 0.180, 0.360, 0.720};
  constexpr int kMacroPanels = 16;

  _levels.reserve(7);
  for (double frac : kFracs) {
    const double r_m = frac * stack_span;
    const double z_lo = gnd_bot ? (gnd_z + r_m) : (z_if_min - r_m);
    const double z_hi = z_if_max + r_m;
    if (z_hi <= z_lo + 1e-9) {
      continue;
    }

    const double target_dz = r_m / 8.0;
    const int n_intervals = std::max(1, static_cast<int>(std::ceil((z_hi - z_lo) / target_dz)));
    const double dz = (z_hi - z_lo) / static_cast<double>(n_intervals);
    const int n_pts = n_intervals + 1;

    MacroLevel lvl;
    lvl.half_side = r_m;
    lvl.z_min = z_lo;
    lvl.z_max = z_hi;
    lvl.inv_dz = 1.0 / dz;
    lvl.slot_to_table.assign(static_cast<std::size_t>(n_pts), 0);

    std::vector<std::vector<LocalDielectricSlab>> unique_profiles;
    std::unordered_map<std::string, int> profile_dedup;
    unique_profiles.reserve(static_cast<std::size_t>(n_pts));
    profile_dedup.reserve(static_cast<std::size_t>(n_pts));

    for (int idx = 0; idx < n_pts; ++idx) {
      const double zc = z_lo + static_cast<double>(idx) * dz;
      const double wa = zc - r_m;
      const double wb = zc + r_m;
      const double inv_len = 0.5 / r_m;

      std::vector<LocalDielectricSlab> local;
      local.reserve(world_slabs.size());
      for (const auto& ws : world_slabs) {
        const double ca = std::max(wa, ws.z0);
        const double cb = std::min(wb, ws.z1);
        if (cb <= ca + 1e-12) {
          continue;
        }
        const double lz0 = std::max(-0.5, (ca - zc) * inv_len);
        const double lz1 = std::min(+0.5, (cb - zc) * inv_len);
        if (lz1 <= lz0 + 1e-12) {
          continue;
        }
        if (!local.empty() && std::abs(ws.er - local.back().er) <= 1e-9) {
          local.back().z1 = lz1;
        } else {
          local.push_back({lz0, lz1, ws.er});
        }
      }
      if (local.empty()) {
        local.push_back({-0.5, +0.5, 1.0});
      } else {
        local.front().z0 = -0.5;
        local.back().z1 = +0.5;
      }

      const double er_base = local.front().er;
      std::string key;
      key.reserve(local.size() * 24);
      for (const auto& ls : local) {
        const auto q_z1 = static_cast<std::int64_t>(std::llround(ls.z1 * 100000.0));
        const auto q_rho = static_cast<std::int64_t>(std::llround((ls.er / er_base) * 100000.0));
        key.append(std::to_string(q_z1));
        key.push_back(':');
        key.append(std::to_string(q_rho));
        key.push_back(';');
      }

      auto [it, inserted] = profile_dedup.emplace(std::move(key), static_cast<int>(unique_profiles.size()));
      if (inserted) {
        unique_profiles.push_back(std::move(local));
      }
      lvl.slot_to_table[static_cast<std::size_t>(idx)] = it->second;
    }

    const int n_unique = static_cast<int>(unique_profiles.size());
    lvl.unique_tables.resize(static_cast<std::size_t>(n_unique));

    if (active_threads > 1 && n_unique > 1) {
      #pragma omp parallel for schedule(dynamic) num_threads(active_threads)
      for (int u = 0; u < n_unique; ++u) {
        lvl.unique_tables[static_cast<std::size_t>(u)] =
            TwoLayerCubeTable(unique_profiles[static_cast<std::size_t>(u)], kMacroPanels, /*compute_gradients=*/false);
      }
    } else {
      for (int u = 0; u < n_unique; ++u) {
        lvl.unique_tables[static_cast<std::size_t>(u)] =
            TwoLayerCubeTable(unique_profiles[static_cast<std::size_t>(u)], kMacroPanels, /*compute_gradients=*/false);
      }
    }

    _levels.push_back(std::move(lvl));
  }
}

bool StackMacroGreenBank::try_sample_macro_hop(Point3D cur,
                                               double r_obstacle,
                                               double r_two_layer,
                                               Rng& rng,
                                               Point3D& out_next) const noexcept {
  if (_levels.empty() || !(r_obstacle > 1.45 * r_two_layer)) {
    return false;
  }

  for (int m = static_cast<int>(_levels.size()) - 1; m >= 0; --m) {
    const MacroLevel& lvl = _levels[static_cast<std::size_t>(m)];
    if (lvl.half_side > r_obstacle) {
      continue;
    }
    if (lvl.half_side <= 1.35 * r_two_layer) {
      return false;
    }
    if (cur.z < lvl.z_min - 1e-9 || cur.z > lvl.z_max + 1e-9) {
      continue;
    }

    const int max_idx = static_cast<int>(lvl.slot_to_table.size()) - 1;
    const double t =
        std::clamp((cur.z - lvl.z_min) * lvl.inv_dz, 0.0, static_cast<double>(max_idx));
    int idx = static_cast<int>(std::floor(t));
    double alpha = 0.0;
    if (idx >= max_idx) {
      idx = max_idx;
    } else {
      alpha = t - static_cast<double>(idx);
    }

    const int chosen_slot =
        (alpha > 0.0 && rng.uniform01() < alpha) ? (idx + 1) : idx;
    const int tbl_idx = lvl.slot_to_table[static_cast<std::size_t>(chosen_slot)];
    out_next =
        lvl.unique_tables[static_cast<std::size_t>(tbl_idx)].sample_surface_hop(cur, 2.0 * lvl.half_side, rng);
    return true;
  }
  return false;
}

}  // namespace sfs::frw
