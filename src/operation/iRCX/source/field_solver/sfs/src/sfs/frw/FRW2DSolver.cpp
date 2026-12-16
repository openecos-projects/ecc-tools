#include "sfs/frw/FRW2DSolver.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <unordered_map>
#include <vector>

#ifdef _OPENMP
#include <omp.h>
#endif

#include "Rng.hpp"

namespace sfs::frw {

namespace {

struct WalkHit2D {
  int cid = -1;
  int tag = 0;
  CouplingSink sink = CouplingSink::FarFieldOrHalo;
  bool truncated = false;
};

struct TagKey2D {
  int src_tag = 0;
  int dst_cond = -1;
  int dst_tag = 0;
  CouplingSink sink = CouplingSink::SignalConductor;

  bool operator==(const TagKey2D&) const = default;
};

struct TagKey2DHash {
  std::size_t operator()(const TagKey2D& k) const noexcept {
    std::size_t h = static_cast<std::uint32_t>(k.src_tag);
    h ^= static_cast<std::size_t>(static_cast<std::uint32_t>(k.dst_cond + 2)) *
         0x9E3779B97F4A7C15ULL;
    h ^= static_cast<std::size_t>(static_cast<std::uint32_t>(k.dst_tag)) *
         0xBF58476D1CE4E5B9ULL;
    h ^= static_cast<std::size_t>(k.sink) * 0x94D049BB133111EBULL;
    return h ^ (h >> 29);
  }
};

struct StatAcc2D {
  double sum = 0.0;
  double sum_sq = 0.0;
};

}  // namespace

FRW2DSolver::FRW2DSolver(const FRWSolveConfig& config) : _config(config) {
  _config.validate();
}

FRW2DSolver::FRW2DSolver(const ParamTable& table) {
  _config.set_config(table);
}

void FRW2DSolver::set_config(const FRWSolveConfig& config) {
  config.validate();
  _config = config;
}

SolveResult FRW2DSolver::solve(const Scene2D& scene, int master_id) const {
  using Clock = std::chrono::steady_clock;
  const auto t_start = Clock::now();

  ensure_ok(check_support(scene));
  _config.validate();

  const int n_cond = static_cast<int>(scene.conductors.size());
  if (master_id < 0 || master_id >= n_cond) {
    throw_status_error(Status::error(
        ErrorCode::IndexOutOfRange,
        "sfs::frw::FRW2DSolver::solve(): master_id out of range"));
  }

  const bool ground_bottom = (scene.boundary.zl == BoundaryMode::Grounded);

  constexpr double kPi = std::numbers::pi;

  double z_min = std::numeric_limits<double>::infinity();
  double scene_xl = std::numeric_limits<double>::infinity();
  double scene_xr = -std::numeric_limits<double>::infinity();
  double scene_zr = -std::numeric_limits<double>::infinity();

  for (const DielectricLayer& layer : scene.dielectric_layers) {
    z_min = std::min(z_min, layer.z0);
    scene_zr = std::max(scene_zr, layer.z1);
  }
  for (const Conductor2D& cond : scene.conductors) {
    for (const Box2D& b : cond.blocks) {
      scene_xl = std::min(scene_xl, b.xl);
      scene_xr = std::max(scene_xr, b.xr);
      z_min = std::min(z_min, b.zl);
      scene_zr = std::max(scene_zr, b.zr);
    }
  }
  for (const Box2D& g : scene.ground_shields) {
    scene_xl = std::min(scene_xl, g.xl);
    scene_xr = std::max(scene_xr, g.xr);
    z_min = std::min(z_min, g.zl);
    scene_zr = std::max(scene_zr, g.zr);
  }
  const double cx_scene = 0.5 * (scene_xl + scene_xr);
  const double cz_scene = 0.5 * (z_min + scene_zr);
  const double kill_radius =
      _config.open_kill_radius_factor * std::max({scene_xr - scene_xl, scene_zr - z_min, 1.0});

  double m_xl = std::numeric_limits<double>::infinity();
  double m_xr = -std::numeric_limits<double>::infinity();
  double m_zl = std::numeric_limits<double>::infinity();
  double m_zr = -std::numeric_limits<double>::infinity();
  for (const Box2D& b : scene.conductors[master_id].blocks) {
    m_xl = std::min(m_xl, b.xl);
    m_xr = std::max(m_xr, b.xr);
    m_zl = std::min(m_zl, b.zl);
    m_zr = std::max(m_zr, b.zr);
  }

  double d_xn = 2.0 * _config.default_inflate;
  double d_xp = 2.0 * _config.default_inflate;
  double d_zn = 2.0 * _config.default_inflate;
  double d_zp = 2.0 * _config.default_inflate;

  if (ground_bottom) {
    d_zn = std::min(d_zn, m_zl - z_min);
  }

  auto clamp_by_obstacle = [&](const Box2D& o) {
    const double gap_xn = m_xl - o.xr;
    const double gap_xp = o.xl - m_xr;
    const double gap_zn = m_zl - o.zr;
    const double gap_zp = o.zl - m_zr;
    const double sep = std::max({gap_xn, gap_xp, gap_zn, gap_zp});
    if (sep > 0.0) {
      if (gap_xn == sep) d_xn = std::min(d_xn, gap_xn);
      if (gap_xp == sep) d_xp = std::min(d_xp, gap_xp);
      if (gap_zn == sep) d_zn = std::min(d_zn, gap_zn);
      if (gap_zp == sep) d_zp = std::min(d_zp, gap_zp);
    }
  };

  for (int cid = 0; cid < n_cond; ++cid) {
    if (cid == master_id) continue;
    for (const Box2D& o : scene.conductors[cid].blocks) {
      clamp_by_obstacle(o);
    }
  }
  for (const Box2D& g : scene.ground_shields) {
    clamp_by_obstacle(g);
  }

  const double gx_l = m_xl - 0.5 * d_xn;
  const double gx_r = m_xr + 0.5 * d_xp;
  const double gz_l = m_zl - 0.5 * d_zn;
  const double gz_r = m_zr + 0.5 * d_zp;

  const double gw = gx_r - gx_l;
  const double gh = gz_r - gz_l;
  const double perim = 2.0 * (gw + gh);

  const double eps = EPS0 * scene.dielectric_layers.front().er;
  const double F = eps * perim;

  const bool track_tags = _config.report_subnode_couplings;
  auto resolve_src_tag = [&](double x, double z) -> int {
    const auto& m_blks = scene.conductors[master_id].blocks;
    if (m_blks.size() == 1) {
      return m_blks.front().tag;
    }
    double best_d2 = std::numeric_limits<double>::infinity();
    int best_tag = m_blks.front().tag;
    for (const Box2D& b : m_blks) {
      const double dx = std::max({b.xl - x, 0.0, x - b.xr});
      const double dz = std::max({b.zl - z, 0.0, z - b.zr});
      const double d2 = dx * dx + dz * dz;
      if (d2 < best_d2) {
        best_d2 = d2;
        best_tag = b.tag;
      }
    }
    return best_tag;
  };

  struct GaussPoint2D {
    double x = 0.0;
    double z = 0.0;
    double theta_n = 0.0;
    int src_tag = 0;
  };

  auto sample_gaussian_point = [&](Rng& rng) -> GaussPoint2D {
    const double s = rng.uniform(0.0, perim);
    double px = 0.0;
    double pz = 0.0;
    double theta = 0.0;
    if (s < gw) {
      px = gx_l + s;
      pz = gz_l;
      theta = -0.5 * kPi;
    } else if (s < gw + gh) {
      px = gx_r;
      pz = gz_l + (s - gw);
      theta = 0.0;
    } else if (s < 2.0 * gw + gh) {
      px = gx_l + (s - gw - gh);
      pz = gz_r;
      theta = +0.5 * kPi;
    } else {
      const double dz = std::clamp(s - (2.0 * gw + gh), 0.0, gh);
      px = gx_l;
      pz = gz_l + dz;
      theta = kPi;
    }
    return {px, pz, theta, track_tags ? resolve_src_tag(px, pz) : 0};
  };

  struct FlatBox2D {
    Box2D box;
    int cid = -1;
    bool is_shield = false;
  };
  std::vector<FlatBox2D> flat_boxes;
  for (int cid = 0; cid < n_cond; ++cid) {
    for (const Box2D& b : scene.conductors[cid].blocks) {
      flat_boxes.push_back({b, cid, false});
    }
  }
  for (const Box2D& g : scene.ground_shields) {
    flat_boxes.push_back({g, -1, true});
  }

  struct CircleQuery2D {
    double radius = 0.0;
    int nearest_cid = -1;
    int nearest_tag = 0;
    CouplingSink sink = CouplingSink::BoundaryGround;
  };

  auto query_max_empty_circle = [&](double x, double z) -> CircleQuery2D {
    double min_r2 = std::numeric_limits<double>::infinity();
    int nearest_cid = -1;
    int nearest_tag = 0;
    CouplingSink sink = CouplingSink::FarFieldOrHalo;

    for (const FlatBox2D& fb : flat_boxes) {
      const double dx = std::max({fb.box.xl - x, 0.0, x - fb.box.xr});
      const double dz = std::max({fb.box.zl - z, 0.0, z - fb.box.zr});
      const double d2 = dx * dx + dz * dz;
      if (d2 < min_r2) {
        min_r2 = d2;
        nearest_cid = fb.cid;
        nearest_tag = fb.box.tag;
        sink = fb.is_shield ? CouplingSink::GroundShield : CouplingSink::SignalConductor;
      }
    }

    double min_r = std::sqrt(min_r2);
    if (ground_bottom) {
      const double dz_gnd = std::max(0.0, z - z_min);
      if (dz_gnd < min_r) {
        min_r = dz_gnd;
        nearest_cid = -1;
        nearest_tag = 0;
        sink = CouplingSink::BoundaryGround;
      }
    }
    return {min_r, nearest_cid, nearest_tag, sink};
  };

  const bool use_halo = (_config.halo_margin > 0.0);
  const double hm = std::max(_config.halo_margin, 2.5 * _config.default_inflate);
  const Box2D halo_box(m_xl - hm, ground_bottom ? (z_min - 1.0) : (m_zl - hm), m_xr + hm, m_zr + hm);

  const auto t_setup = Clock::now();

  auto trace_walk = [&](double x, double z, Rng& rng) -> WalkHit2D {
    for (int step = 0; step < _config.max_hops_per_walk; ++step) {
      if (use_halo &&
          (x < halo_box.xl || x > halo_box.xr || z < halo_box.zl || z > halo_box.zr)) {
        return {-1, 0, CouplingSink::FarFieldOrHalo, false};
      }
      if (std::hypot(x - cx_scene, z - cz_scene) > kill_radius) {
        return {-1, 0, CouplingSink::FarFieldOrHalo, false};
      }
      const CircleQuery2D q = query_max_empty_circle(x, z);
      if (q.radius <= _config.absorb_eps) {
        return {q.nearest_cid, q.nearest_tag, q.sink, false};
      }
      const double theta = 2.0 * kPi * rng.uniform01();
      x += q.radius * std::cos(theta);
      z += q.radius * std::sin(theta);
    }
    return {-1, 0, CouplingSink::FarFieldOrHalo, true};
  };

  const int max_threads = _config.exec.resolve_threads();

  std::vector<double> sum(static_cast<std::size_t>(n_cond), 0.0);
  std::vector<double> sum_sq(static_cast<std::size_t>(n_cond), 0.0);
  std::unordered_map<TagKey2D, StatAcc2D, TagKey2DHash> global_tag_acc;
  std::size_t total_truncated = 0;

  std::vector<std::vector<double>> thread_sums(static_cast<std::size_t>(max_threads));
  std::vector<std::vector<double>> thread_sum_sqs(static_cast<std::size_t>(max_threads));
  std::vector<std::unordered_map<TagKey2D, StatAcc2D, TagKey2DHash>> thread_tags(
      static_cast<std::size_t>(max_threads));
  std::vector<std::size_t> thread_truncated(static_cast<std::size_t>(max_threads), 0);

  for (int t = 0; t < max_threads; ++t) {
    const auto tz = static_cast<std::size_t>(t);
    thread_sums[tz].assign(static_cast<std::size_t>(n_cond), 0.0);
    thread_sum_sqs[tz].assign(static_cast<std::size_t>(n_cond), 0.0);
  }

  std::size_t total_samples = 0;
  std::size_t num_batches = 0;
  bool achieved_target = false;

  const std::size_t max_samples = std::max<std::size_t>(1, _config.max_walks);
  const std::size_t batch_sz = std::max<std::size_t>(64, _config.batch_size);

  while (total_samples < max_samples) {
    const std::size_t cur_batch = std::min(batch_sz, max_samples - total_samples);
    const std::size_t base_sid = total_samples;

    for (int t = 0; t < max_threads; ++t) {
      const auto tz = static_cast<std::size_t>(t);
      std::fill(thread_sums[tz].begin(), thread_sums[tz].end(), 0.0);
      std::fill(thread_sum_sqs[tz].begin(), thread_sum_sqs[tz].end(), 0.0);
      thread_truncated[tz] = 0;
      if (track_tags) {
        thread_tags[tz].clear();
      }
    }

    #pragma omp parallel if(max_threads > 1) num_threads(max_threads)
    {
      const int tid =
#ifdef _OPENMP
          (max_threads > 1) ? omp_get_thread_num() : 0;
#else
          0;
#endif
      const auto tz = static_cast<std::size_t>(tid);
      auto& local_sum = thread_sums[tz];
      auto& local_sum_sq = thread_sum_sqs[tz];
      auto& local_tag_acc = thread_tags[tz];
      std::size_t local_trunc = 0;

      #pragma omp for schedule(static)
      for (std::size_t i = 0; i < cur_batch; ++i) {
        Rng rng(_config.seed, static_cast<std::uint64_t>(base_sid + i));
        const GaussPoint2D gp = sample_gaussian_point(rng);
        const double R1 = query_max_empty_circle(gp.x, gp.z).radius;
        if (!(R1 > 0.0)) continue;

        const double w_mag = (4.0 * F) / (kPi * R1);
        const double alpha = std::asin(2.0 * rng.uniform01() - 1.0);
        const double theta_neg = gp.theta_n + alpha;

        if (_config.use_antithetic) {
          const double theta_pos = theta_neg + kPi;
          const WalkHit2D hit_neg =
              trace_walk(gp.x + R1 * std::cos(theta_neg), gp.z + R1 * std::sin(theta_neg), rng);
          const WalkHit2D hit_pos =
              trace_walk(gp.x + R1 * std::cos(theta_pos), gp.z + R1 * std::sin(theta_pos), rng);
          if (hit_neg.truncated) ++local_trunc;
          if (hit_pos.truncated) ++local_trunc;

          const double half_w = 0.5 * w_mag;
          const double half_w_sq = half_w * half_w;
          if (hit_pos.cid != hit_neg.cid) {
            if (hit_pos.cid >= 0) {
              local_sum[static_cast<std::size_t>(hit_pos.cid)] += half_w;
              local_sum_sq[static_cast<std::size_t>(hit_pos.cid)] += half_w_sq;
            }
            if (hit_neg.cid >= 0) {
              local_sum[static_cast<std::size_t>(hit_neg.cid)] -= half_w;
              local_sum_sq[static_cast<std::size_t>(hit_neg.cid)] += half_w_sq;
            }
          }

          if (track_tags &&
              !(hit_pos.cid == hit_neg.cid && hit_pos.tag == hit_neg.tag &&
                hit_pos.sink == hit_neg.sink)) {
            auto& acc_pos = local_tag_acc[{gp.src_tag, hit_pos.cid, hit_pos.tag, hit_pos.sink}];
            acc_pos.sum += half_w;
            acc_pos.sum_sq += half_w_sq;

            auto& acc_neg = local_tag_acc[{gp.src_tag, hit_neg.cid, hit_neg.tag, hit_neg.sink}];
            acc_neg.sum -= half_w;
            acc_neg.sum_sq += half_w_sq;
          }
        } else {
          const bool inward = (rng.uniform01() < 0.5);
          const double theta = inward ? (theta_neg + kPi) : theta_neg;
          const WalkHit2D hit =
              trace_walk(gp.x + R1 * std::cos(theta), gp.z + R1 * std::sin(theta), rng);
          if (hit.truncated) ++local_trunc;

          const double val = inward ? (+w_mag) : (-w_mag);
          if (hit.cid >= 0) {
            local_sum[static_cast<std::size_t>(hit.cid)] += val;
            local_sum_sq[static_cast<std::size_t>(hit.cid)] += val * val;
          }
          if (track_tags) {
            auto& acc = local_tag_acc[{gp.src_tag, hit.cid, hit.tag, hit.sink}];
            acc.sum += val;
            acc.sum_sq += val * val;
          }
        }
      }
      thread_truncated[tz] = local_trunc;
    }

    for (int t = 0; t < max_threads; ++t) {
      const auto tz = static_cast<std::size_t>(t);
      total_truncated += thread_truncated[tz];
      for (int j = 0; j < n_cond; ++j) {
        const auto jz = static_cast<std::size_t>(j);
        sum[jz] += thread_sums[tz][jz];
        sum_sq[jz] += thread_sum_sqs[tz][jz];
      }
      if (track_tags) {
        for (const auto& [k, v] : thread_tags[tz]) {
          auto& dst = global_tag_acc[k];
          dst.sum += v.sum;
          dst.sum_sq += v.sum_sq;
        }
      }
    }

    total_samples += cur_batch;
    ++num_batches;

    if (total_samples >= std::max<std::size_t>(2, _config.min_walks) &&
        (_config.target_rel_error > 0.0 || _config.target_coupling_rel_error > 0.0)) {
      const double n_d = static_cast<double>(total_samples);
      const double mean_cmm = sum[static_cast<std::size_t>(master_id)] / n_d;
      const double var_cmm =
          (sum_sq[static_cast<std::size_t>(master_id)] / n_d - mean_cmm * mean_cmm) / (n_d - 1.0);
      const double std_err_cmm = std::sqrt(std::max(0.0, var_cmm));

      bool ok = (mean_cmm > 0.0);
      if (ok && _config.target_rel_error > 0.0) {
        ok = (std_err_cmm <= _config.target_rel_error * mean_cmm);
      }
      if (ok && _config.target_coupling_rel_error > 0.0) {
        const double min_sig = _config.coupling_min_ratio * mean_cmm;
        for (int j = 0; j < n_cond; ++j) {
          if (j == master_id) continue;
          const double mean_j = sum[static_cast<std::size_t>(j)] / n_d;
          const double abs_j = std::abs(mean_j);
          if (abs_j >= min_sig) {
            const double var_j =
                (sum_sq[static_cast<std::size_t>(j)] / n_d - mean_j * mean_j) / (n_d - 1.0);
            const double se_j = std::sqrt(std::max(0.0, var_j));
            if (se_j > _config.target_coupling_rel_error * abs_j) {
              ok = false;
              break;
            }
          }
        }
      }
      if (ok) {
        achieved_target = true;
        break;
      }
    }
  }

  SolveResult res;
  res.master_id = master_id;
  res.capacitances.resize(static_cast<std::size_t>(n_cond), 0.0);
  res.std_errors.resize(static_cast<std::size_t>(n_cond), 0.0);

  const double n_d = static_cast<double>(total_samples);
  for (int j = 0; j < n_cond; ++j) {
    const auto jz = static_cast<std::size_t>(j);
    const double mean = sum[jz] / n_d;
    res.capacitances[jz] = mean;
    if (total_samples > 1) {
      const double var = (sum_sq[jz] / n_d - mean * mean) / (n_d - 1.0);
      res.std_errors[jz] = std::sqrt(std::max(0.0, var));
    }
  }

  if (track_tags) {
    res.tag_couplings.reserve(global_tag_acc.size());
    for (const auto& [k, acc] : global_tag_acc) {
      const double mean = acc.sum / n_d;
      double se = 0.0;
      if (total_samples > 1) {
        const double var = (acc.sum_sq / n_d - mean * mean) / (n_d - 1.0);
        se = std::sqrt(std::max(0.0, var));
      }
      res.tag_couplings.push_back({k.src_tag, k.dst_cond, k.dst_tag, mean, se, k.sink});
    }
    std::sort(res.tag_couplings.begin(),
              res.tag_couplings.end(),
              [](const TagCoupling& a, const TagCoupling& b) {
                if (a.src_tag != b.src_tag) return a.src_tag < b.src_tag;
                if (a.dst_cond != b.dst_cond) return a.dst_cond < b.dst_cond;
                if (a.dst_tag != b.dst_tag) return a.dst_tag < b.dst_tag;
                return static_cast<int>(a.sink) < static_cast<int>(b.sink);
              });
  }

  const auto t_end = Clock::now();
  const double cmm = res.capacitances[static_cast<std::size_t>(master_id)];
  const double se_cmm = res.std_errors[static_cast<std::size_t>(master_id)];

  res.stats.setup_ms = std::chrono::duration<double, std::milli>(t_setup - t_start).count();
  res.stats.solve_ms = std::chrono::duration<double, std::milli>(t_end - t_setup).count();
  res.stats.total_ms = std::chrono::duration<double, std::milli>(t_end - t_start).count();
  res.stats.num_walks = _config.use_antithetic ? (2 * total_samples) : total_samples;
  res.stats.iterations = num_batches;
  res.stats.achieved_error = (cmm > 0.0) ? (se_cmm / cmm) : 0.0;
  res.stats.truncated_walks = total_truncated;
  if (total_truncated > 0) {
    res.stats.warning_flags |= SolveWarning::kWalkHopsTruncated;
  }
  if ((_config.target_rel_error > 0.0 || _config.target_coupling_rel_error > 0.0) &&
      !achieved_target) {
    res.stats.converged = false;
    res.stats.warning_flags |= SolveWarning::kMaxWalksReached;
  } else {
    res.stats.converged = true;
  }
  return res;
}

}  // namespace sfs::frw
