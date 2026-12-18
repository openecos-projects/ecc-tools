#include "GreenTable.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <span>
#include <stdexcept>

namespace sfs::frw {

namespace {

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

}  // namespace

UnitCubeGreenTable::UnitCubeGreenTable(int panels_per_edge)
    : _np(std::max(2, panels_per_edge)),
      _half_np(_np / 2),
      _use_quad_symmetry((_np & 1) == 0),
      _inv_np(1.0 / static_cast<double>(_np)) {
  constexpr double kPi = std::numbers::pi;
  constexpr int kNumModes = 23;

  std::vector<double> grid(static_cast<std::size_t>(_np + 1), 0.0);
  for (int i = 0; i <= _np; ++i) {
    grid[static_cast<std::size_t>(i)] = -0.5 + static_cast<double>(i) * _inv_np;
  }

  std::vector<double> cos_int(static_cast<std::size_t>(kNumModes * _np), 0.0);
  for (int a = 0; a < kNumModes; ++a) {
    const double m = static_cast<double>(2 * a + 1);
    const double inv_mpi = 1.0 / (m * kPi);
    for (int i = 0; i < _np; ++i) {
      cos_int[static_cast<std::size_t>(a * _np + i)] =
          (std::sin(m * kPi * grid[static_cast<std::size_t>(i + 1)]) -
           std::sin(m * kPi * grid[static_cast<std::size_t>(i)])) *
          inv_mpi;
    }
  }

  std::vector<double> sin_diff(static_cast<std::size_t>(kNumModes * _np), 0.0);
  for (int idx_k = 0; idx_k < kNumModes; ++idx_k) {
    const double two_k_pi = 2.0 * static_cast<double>(idx_k + 1) * kPi;
    for (int i = 0; i < _np; ++i) {
      sin_diff[static_cast<std::size_t>(idx_k * _np + i)] =
          std::cos(two_k_pi * grid[static_cast<std::size_t>(i)]) -
          std::cos(two_k_pi * grid[static_cast<std::size_t>(i + 1)]);
    }
  }

  const int n_tiles = _np * _np;
  std::vector<double> tile_prob(static_cast<std::size_t>(n_tiles), 0.0);
  std::vector<double> tile_w_top(static_cast<std::size_t>(n_tiles), 0.0);
  std::vector<double> tile_w_side(static_cast<std::size_t>(n_tiles), 0.0);

  for (int a = 0; a < kNumModes; ++a) {
    const double m = static_cast<double>(2 * a + 1);
    for (int b = 0; b < kNumModes; ++b) {
      const double n = static_cast<double>(2 * b + 1);
      const double gamma = kPi * std::hypot(m, n);
      const double em_half = std::exp(-0.5 * gamma);
      const double em_full = em_half * em_half;

      const double coeff_p = 4.0 * (em_half / (1.0 + em_full));
      const double coeff_w_top = 4.0 * gamma * (em_half / (1.0 - em_full));

      for (int iu = 0; iu < _np; ++iu) {
        const double cu = cos_int[static_cast<std::size_t>(a * _np + iu)];
        for (int iv = 0; iv < _np; ++iv) {
          const double cu_cv = cu * cos_int[static_cast<std::size_t>(b * _np + iv)];
          const auto tid = static_cast<std::size_t>(iu * _np + iv);
          tile_prob[tid] += coeff_p * cu_cv;
          tile_w_top[tid] += coeff_w_top * cu_cv;
        }
      }
    }

    for (int idx_k = 0; idx_k < kNumModes; ++idx_k) {
      const double two_k = 2.0 * static_cast<double>(idx_k + 1);
      const double gamma = kPi * std::hypot(m, two_k);
      const double em_half = std::exp(-0.5 * gamma);
      const double em_full = em_half * em_half;
      const double coeff_w_side = 4.0 * (em_half / (1.0 + em_full));

      for (int iu = 0; iu < _np; ++iu) {
        const double cu = cos_int[static_cast<std::size_t>(a * _np + iu)];
        for (int iv = 0; iv < _np; ++iv) {
          tile_w_side[static_cast<std::size_t>(iu * _np + iv)] +=
              coeff_w_side * cu * sin_diff[static_cast<std::size_t>(idx_k * _np + iv)];
        }
      }
    }
  }

  const int total_panels = 6 * n_tiles;
  _panel_probs.reserve(static_cast<std::size_t>(total_panels));
  _panel_grad_z.reserve(static_cast<std::size_t>(total_panels));

  const AxisDir faces[6] = {
      AxisDir::XN, AxisDir::XP, AxisDir::YN, AxisDir::YP, AxisDir::ZN, AxisDir::ZP,
  };

  double sum_neg_w = 0.0;
  double sum_pos_w = 0.0;

  for (AxisDir f : faces) {
    for (int iu = 0; iu < _np; ++iu) {
      for (int iv = 0; iv < _np; ++iv) {
        const auto tid = static_cast<std::size_t>(iu * _np + iv);
        const int pid = static_cast<int>(_panel_probs.size());

        const double p_val = std::max(0.0, tile_prob[tid]);
        double w_val = 0.0;
        if (f == AxisDir::ZP) {
          w_val = +tile_w_top[tid];
        } else if (f == AxisDir::ZN) {
          w_val = -tile_w_top[tid];
        } else {
          w_val = tile_w_side[tid];
        }

        _panel_probs.push_back(p_val);
        _panel_grad_z.push_back(w_val);

        if (w_val > 1e-15) {
          _neg_w_panels.push_back(pid);
          sum_neg_w += w_val;
          _neg_w_cdf.push_back(sum_neg_w);
        } else if (w_val < -1e-15) {
          _pos_w_panels.push_back(pid);
          sum_pos_w += (-w_val);
          _pos_w_cdf.push_back(sum_pos_w);
        }
      }
    }
  }

  _k_unit = sum_neg_w + sum_pos_w;

  for (double& c : _neg_w_cdf) c /= sum_neg_w;
  if (!_neg_w_cdf.empty()) _neg_w_cdf.back() = 1.0;
  build_cdf_hints(_neg_w_cdf, _neg_w_hints);

  for (double& c : _pos_w_cdf) c /= sum_pos_w;
  if (!_pos_w_cdf.empty()) _pos_w_cdf.back() = 1.0;
  build_cdf_hints(_pos_w_cdf, _pos_w_hints);

  if (_use_quad_symmetry) {
    std::vector<double> quad_weights(static_cast<std::size_t>(_half_np * _half_np), 0.0);
    for (int iu = 0; iu < _half_np; ++iu) {
      for (int iv = 0; iv < _half_np; ++iv) {
        quad_weights[static_cast<std::size_t>(iu * _half_np + iv)] =
            std::max(0.0, tile_prob[static_cast<std::size_t>(iu * _np + iv)]);
      }
    }
    _surface_alias = build_alias_table(quad_weights);
  } else {
    _surface_alias = build_alias_table(_panel_probs);
  }
}

Point3D UnitCubeGreenTable::local_panel_center(int panel_idx) const {
  const int n_tiles = _np * _np;
  if (panel_idx < 0 || panel_idx >= 6 * n_tiles) {
    throw std::out_of_range("UnitCubeGreenTable::local_panel_center(): panel_idx out of range");
  }
  const int face_id = panel_idx / n_tiles;
  const int rem = panel_idx - face_id * n_tiles;
  const int iu = rem / _np;
  const int iv = rem - iu * _np;
  const double um = -0.5 + (static_cast<double>(iu) + 0.5) * _inv_np;
  const double vm = -0.5 + (static_cast<double>(iv) + 0.5) * _inv_np;
  return local_face_uv_to_point(static_cast<AxisDir>(face_id), um, vm);
}

Point3D UnitCubeGreenTable::sample_surface_hop(Point3D center, double side_len, Rng& rng) const {
  constexpr double kInv2Pow26 = 1.0 / 67108864.0;
  AxisDir face = AxisDir::ZP;
  int iu = 0;
  int iv = 0;

  const std::uint64_t rbits = rng.next_u64();
  const double u_jit = static_cast<double>((rbits >> 4) & 0x3FFFFFFULL) * kInv2Pow26;
  const double v_jit = static_cast<double>((rbits >> 30) & 0x3FFFFFFULL) * kInv2Pow26;

  if (_use_quad_symmetry) {
    const int n_quad = static_cast<int>(_surface_alias.size());
    const int total_slots = 6 * n_quad;
    const double u_scaled = rng.uniform01() * static_cast<double>(total_slots);
    int slot = static_cast<int>(u_scaled);
    if (slot >= total_slots) slot = total_slots - 1;
    const double frac = u_scaled - static_cast<double>(slot);

    const int face_id = slot / n_quad;
    const int bucket_id = slot - face_id * n_quad;
    const AliasBucket& b = _surface_alias[static_cast<std::size_t>(bucket_id)];
    const int q_tid = static_cast<int>((frac < b.prob) ? b.primary : b.alias);

    const int iu_half = q_tid / _half_np;
    const int iv_half = q_tid - iu_half * _half_np;
    face = static_cast<AxisDir>(face_id);
    iu = (rbits & 1ULL) ? (_np - 1 - iu_half) : iu_half;
    iv = (rbits & 2ULL) ? (_np - 1 - iv_half) : iv_half;
  } else {
    const int n_all = static_cast<int>(_surface_alias.size());
    const double u_scaled = rng.uniform01() * static_cast<double>(n_all);
    int slot = static_cast<int>(u_scaled);
    if (slot >= n_all) slot = n_all - 1;
    const double frac = u_scaled - static_cast<double>(slot);
    const AliasBucket& b = _surface_alias[static_cast<std::size_t>(slot)];
    const int pid = static_cast<int>((frac < b.prob) ? b.primary : b.alias);

    const int n_tiles = _np * _np;
    const int face_id = pid / n_tiles;
    const int rem = pid - face_id * n_tiles;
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

Point3D UnitCubeGreenTable::sample_first_hop(Point3D center,
                                             double side_len,
                                             AxisDir normal_dir,
                                             bool positive_weight_half,
                                             Rng& rng) const {
  const std::vector<double>& cdf = positive_weight_half ? _pos_w_cdf : _neg_w_cdf;
  const std::vector<int>& panel_ids = positive_weight_half ? _pos_w_panels : _neg_w_panels;
  const auto& hints = positive_weight_half ? _pos_w_hints : _neg_w_hints;

  const double u_cdf = rng.uniform01();
  const std::size_t sub_idx = lookup_cdf_with_hints(cdf, hints, u_cdf);
  const int pid = panel_ids[sub_idx];

  const int n_tiles = _np * _np;
  const int face_id = pid / n_tiles;
  const int rem = pid - face_id * n_tiles;
  const int iu = rem / _np;
  const int iv = rem - iu * _np;

  constexpr double kInv2Pow26 = 1.0 / 67108864.0;
  const std::uint64_t rbits = rng.next_u64();
  const double u_jit = static_cast<double>(rbits & 0x3FFFFFFULL) * kInv2Pow26;
  const double v_jit = static_cast<double>((rbits >> 26) & 0x3FFFFFFULL) * kInv2Pow26;

  const double u = -0.5 + (static_cast<double>(iu) + u_jit) * _inv_np;
  const double v = -0.5 + (static_cast<double>(iv) + v_jit) * _inv_np;
  const Point3D lp = local_face_uv_to_point(static_cast<AxisDir>(face_id), u, v);

  Point3D rot{};
  switch (normal_dir) {
    case AxisDir::ZP: rot = {+lp.x, +lp.y, +lp.z}; break;
    case AxisDir::ZN: rot = {+lp.x, -lp.y, -lp.z}; break;
    case AxisDir::XP: rot = {+lp.z, +lp.y, -lp.x}; break;
    case AxisDir::XN: rot = {-lp.z, +lp.y, +lp.x}; break;
    case AxisDir::YP: rot = {+lp.x, +lp.z, -lp.y}; break;
    case AxisDir::YN: rot = {+lp.x, -lp.z, +lp.y}; break;
  }

  return {
      center.x + side_len * rot.x,
      center.y + side_len * rot.y,
      center.z + side_len * rot.z,
  };
}

}  // namespace sfs::frw
