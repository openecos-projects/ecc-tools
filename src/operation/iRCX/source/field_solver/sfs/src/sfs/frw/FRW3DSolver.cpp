#include "sfs/frw/FRW3DSolver.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <utility>
#include <vector>

#ifdef _OPENMP
#include <omp.h>
#endif

#include "CompiledScene3DImpl.hpp"
#include "GaussianSurface.hpp"
#include "GreenTable.hpp"
#include "LayeredGreenTable.hpp"
#include "Rng.hpp"
#include "SpatialIndex.hpp"

namespace sfs::frw {

namespace {

Point3D reflect_across_normal_plane(Point3D center, Point3D p_out, AxisDir normal_dir) {
  switch (normal_dir) {
    case AxisDir::XN:
    case AxisDir::XP:
      return {2.0 * center.x - p_out.x, p_out.y, p_out.z};
    case AxisDir::YN:
    case AxisDir::YP:
      return {p_out.x, 2.0 * center.y - p_out.y, p_out.z};
    case AxisDir::ZN:
    case AxisDir::ZP:
      return {p_out.x, p_out.y, 2.0 * center.z - p_out.z};
  }
  return p_out;
}

struct WalkHit {
  int cid = -1;
  int tag = 0;
  CouplingSink sink = CouplingSink::FarFieldOrHalo;
  bool truncated = false;
};

WalkHit make_obstacle_hit(const CubeQueryResult& obs) noexcept {
  if (obs.hit_ground) {
    if (obs.hit_ground_shield) {
      return {-1, obs.nearest_tag, CouplingSink::GroundShield, false};
    }
    return {-1, 0, CouplingSink::BoundaryGround, false};
  }
  if (obs.nearest_cond_id >= 0) {
    return {obs.nearest_cond_id, obs.nearest_tag, CouplingSink::SignalConductor, false};
  }
  return {-1, 0, CouplingSink::FarFieldOrHalo, false};
}

struct TagKey {
  int src_tag = 0;
  int dst_cond = -1;
  int dst_tag = 0;
  CouplingSink sink = CouplingSink::SignalConductor;

  bool operator==(const TagKey&) const = default;
};

struct TagKeyHash {
  std::size_t operator()(const TagKey& k) const noexcept {
    std::size_t h = static_cast<std::uint32_t>(k.src_tag);
    h ^= static_cast<std::size_t>(static_cast<std::uint32_t>(k.dst_cond + 2)) *
         0x9E3779B97F4A7C15ULL;
    h ^= static_cast<std::size_t>(static_cast<std::uint32_t>(k.dst_tag)) *
         0xBF58476D1CE4E5B9ULL;
    h ^= static_cast<std::size_t>(k.sink) * 0x94D049BB133111EBULL;
    return h ^ (h >> 29);
  }
};

struct StatAcc {
  double sum = 0.0;
  double sum_sq = 0.0;
};

constexpr int kSparseCondThreshold = 512;

std::size_t next_pow2_clamped(std::size_t x, std::size_t lo_pow2, std::size_t hi_pow2) noexcept {
  std::size_t p = lo_pow2;
  while (p < x && p < hi_pow2) {
    p <<= 1u;
  }
  return p;
}

inline std::size_t hash_int_key(int k) noexcept {
  std::uint64_t h = static_cast<std::uint32_t>(k) * 0x9E3779B97F4A7C15ULL;
  return static_cast<std::size_t>(h ^ (h >> 29));
}

class FlatIntStatMap {
 public:
  struct Entry {
    int key = -1;
    int pad = 0;
    StatAcc val{};
  };

  explicit FlatIntStatMap(std::size_t init_cap_pow2 = 64) {
    std::size_t cap = 16;
    while (cap < init_cap_pow2) cap <<= 1u;
    _entries.resize(cap);
    _used.reserve(cap * 5 / 8 + 1);
  }

  void clear() noexcept {
    for (std::uint32_t pos : _used) {
      _entries[pos].key = -1;
    }
    _used.clear();
  }

  bool empty() const noexcept { return _used.empty(); }
  std::size_t size() const noexcept { return _used.size(); }
  const std::vector<std::uint32_t>& used_slots() const noexcept { return _used; }
  const Entry& entry_at(std::uint32_t pos) const noexcept { return _entries[pos]; }

  void add(int key, double s, double sq) {
    if ((_used.size() + 1) * 8 > _entries.size() * 5) {
      rehash(_entries.size() * 2);
    }
    const std::size_t mask = _entries.size() - 1;
    std::size_t pos = hash_int_key(key) & mask;
    while (true) {
      Entry& e = _entries[pos];
      if (e.key == key) {
        e.val.sum += s;
        e.val.sum_sq += sq;
        return;
      }
      if (e.key == -1) {
        e.key = key;
        e.val = {s, sq};
        _used.push_back(static_cast<std::uint32_t>(pos));
        return;
      }
      pos = (pos + 1) & mask;
    }
  }

  const StatAcc* find(int key) const noexcept {
    if (_used.empty()) return nullptr;
    const std::size_t mask = _entries.size() - 1;
    std::size_t pos = hash_int_key(key) & mask;
    while (true) {
      const Entry& e = _entries[pos];
      if (e.key == key) return &e.val;
      if (e.key == -1) return nullptr;
      pos = (pos + 1) & mask;
    }
  }

 private:
  void rehash(std::size_t new_cap) {
    std::vector<Entry> old_entries = std::move(_entries);
    std::vector<std::uint32_t> old_used = std::move(_used);
    _entries.assign(new_cap, Entry{});
    _used.clear();
    _used.reserve(new_cap * 5 / 8 + 1);
    const std::size_t mask = new_cap - 1;
    for (std::uint32_t old_pos : old_used) {
      const Entry& oe = old_entries[old_pos];
      std::size_t pos = hash_int_key(oe.key) & mask;
      while (_entries[pos].key != -1) {
        pos = (pos + 1) & mask;
      }
      _entries[pos] = oe;
      _used.push_back(static_cast<std::uint32_t>(pos));
    }
  }

  std::vector<Entry> _entries;
  std::vector<std::uint32_t> _used;
};

class FlatTagStatMap {
 public:
  static constexpr int kEmptyCond = std::numeric_limits<int>::min();

  struct Entry {
    TagKey key{0, kEmptyCond, 0, CouplingSink::SignalConductor};
    StatAcc val{};
  };

  explicit FlatTagStatMap(std::size_t init_cap_pow2 = 128) {
    std::size_t cap = 16;
    while (cap < init_cap_pow2) cap <<= 1u;
    _entries.resize(cap);
    _used.reserve(cap * 5 / 8 + 1);
  }

  void clear() noexcept {
    for (std::uint32_t pos : _used) {
      _entries[pos].key.dst_cond = kEmptyCond;
    }
    _used.clear();
  }

  bool empty() const noexcept { return _used.empty(); }
  std::size_t size() const noexcept { return _used.size(); }
  const std::vector<std::uint32_t>& used_slots() const noexcept { return _used; }
  const Entry& entry_at(std::uint32_t pos) const noexcept { return _entries[pos]; }

  void add(const TagKey& key, double s, double sq) {
    if ((_used.size() + 1) * 8 > _entries.size() * 5) {
      rehash(_entries.size() * 2);
    }
    const std::size_t mask = _entries.size() - 1;
    std::size_t pos = TagKeyHash{}(key) & mask;
    while (true) {
      Entry& e = _entries[pos];
      if (e.key.dst_cond == kEmptyCond) {
        e.key = key;
        e.val = {s, sq};
        _used.push_back(static_cast<std::uint32_t>(pos));
        return;
      }
      if (e.key == key) {
        e.val.sum += s;
        e.val.sum_sq += sq;
        return;
      }
      pos = (pos + 1) & mask;
    }
  }

 private:
  void rehash(std::size_t new_cap) {
    std::vector<Entry> old_entries = std::move(_entries);
    std::vector<std::uint32_t> old_used = std::move(_used);
    _entries.assign(new_cap, Entry{});
    _used.clear();
    _used.reserve(new_cap * 5 / 8 + 1);
    const std::size_t mask = new_cap - 1;
    for (std::uint32_t old_pos : old_used) {
      const Entry& oe = old_entries[old_pos];
      std::size_t pos = TagKeyHash{}(oe.key) & mask;
      while (_entries[pos].key.dst_cond != kEmptyCond) {
        pos = (pos + 1) & mask;
      }
      _entries[pos] = oe;
      _used.push_back(static_cast<std::uint32_t>(pos));
    }
  }

  std::vector<Entry> _entries;
  std::vector<std::uint32_t> _used;
};

}  // namespace

FRW3DSolver::FRW3DSolver(const FRWSolveConfig& solve_config,
                         const FRWCompileConfig& compile_config)
    : _solve_config(solve_config), _compile_config(compile_config) {
  _solve_config.validate();
  _compile_config.validate();
}

FRW3DSolver::FRW3DSolver(const ParamTable& solve_table) {
  _solve_config.set_config(solve_table);
}

void FRW3DSolver::set_config(const FRWSolveConfig& config) {
  config.validate();
  _solve_config = config;
}

void FRW3DSolver::set_compile_config(const FRWCompileConfig& compile_config) {
  compile_config.validate();
  _compile_config = compile_config;
}

void FRW3DSolver::set_scene(const Scene3D& scene) {
  _bound_scene.emplace(scene, _compile_config);
}

void FRW3DSolver::set_scene(Scene3D&& scene) {
  _bound_scene.emplace(std::move(scene), _compile_config);
}

SolveResult FRW3DSolver::solve_bound(int master_id) const {
  if (!has_bound_scene()) {
    throw_status_error(Status::error(
        ErrorCode::UninitializedState,
        "sfs::frw::FRW3DSolver::solve_bound(): no scene bound via set_scene()"));
  }
  return solve(*_bound_scene, master_id);
}

SolveResult FRW3DSolver::solve(const Scene3D& scene, int master_id) const {
  using Clock = std::chrono::steady_clock;
  const auto t0 = Clock::now();
  CompiledScene3D compiled(scene, _compile_config);
  SolveResult res = solve(compiled, master_id, _solve_config);
  const double end_to_end_ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
  res.stats.setup_ms += compiled.setup_ms();
  res.stats.total_ms = end_to_end_ms;
  return res;
}

SolveResult FRW3DSolver::solve(const CompiledScene3D& compiled, int master_id) const {
  return solve(compiled, master_id, _solve_config);
}

SolveResult FRW3DSolver::solve(const CompiledScene3D& compiled,
                               int master_id,
                               const ParamTable& override_table) const {
  FRWSolveConfig custom_cfg = _solve_config;
  custom_cfg.set_config(override_table);
  return solve(compiled, master_id, custom_cfg);
}

SolveResult FRW3DSolver::solve(const CompiledScene3D& compiled,
                               int master_id,
                               const FRWSolveConfig& cfg) const {
  using Clock = std::chrono::steady_clock;
  const auto t_start = Clock::now();

  if (!compiled._impl) {
    throw_status_error(Status::error(
        ErrorCode::InvalidGeometry,
        "sfs::frw::FRW3DSolver::solve(): empty CompiledScene3D"));
  }
  cfg.validate();

  const auto& impl = *compiled._impl;
  const Scene3D& scene = impl.scene;
  const int n_cond = static_cast<int>(scene.conductors.size());
  if (master_id < 0 || master_id >= n_cond) {
    throw_status_error(Status::error(
        ErrorCode::IndexOutOfRange,
        "sfs::frw::FRW3DSolver::solve(): master_id out of range"));
  }

  const SpatialIndex3D& spatial_idx = impl.spatial_idx;
  const UnitCubeGreenTable& gtable = *impl.homo_table;

  GaussianSurface3D gauss_surf(
      scene, master_id, impl.ground_bottom, cfg.default_inflate, &spatial_idx);
  if (gauss_surf.empty()) {
    SolveResult empty_res;
    empty_res.master_id = master_id;
    empty_res.capacitances.assign(static_cast<std::size_t>(n_cond), 0.0);
    empty_res.std_errors.assign(static_cast<std::size_t>(n_cond), 0.0);
    const auto t_now = Clock::now();
    empty_res.stats.setup_ms = std::chrono::duration<double, std::milli>(t_now - t_start).count();
    empty_res.stats.total_ms = empty_res.stats.setup_ms;
    empty_res.stats.converged = true;
    return empty_res;
  }

  const bool use_layered = impl.has_layered_tables;
  const LayeredGreenTableSet* layered_ptr = use_layered ? &(*impl.layered_tables) : nullptr;
  const StackMacroGreenBank* macro_ptr =
      (use_layered && impl.macro_tables.has_value() && !impl.macro_tables->empty())
          ? &(*impl.macro_tables)
          : nullptr;
  const int active_z_slots = impl.compile_cfg.diel_z_slots;

  const bool use_halo = (cfg.halo_margin > 0.0);
  Box3D halo_box{};
  if (use_halo) {
    const auto& m_cond = scene.conductors[static_cast<std::size_t>(master_id)];
    const auto& m_blks = m_cond.blocks;
    Box3D mb = m_blks.front();
    auto expand_halo_bounds = [&](const Box3D& b) {
      mb.xl = std::min(mb.xl, b.xl);
      mb.yl = std::min(mb.yl, b.yl);
      mb.zl = std::min(mb.zl, b.zl);
      mb.xr = std::max(mb.xr, b.xr);
      mb.yr = std::max(mb.yr, b.yr);
      mb.zr = std::max(mb.zr, b.zr);
    };
    for (std::size_t k = 1; k < m_blks.size(); ++k) {
      expand_halo_bounds(m_blks[k]);
    }
    for (const Box3D& s : m_cond.shield_blocks) {
      expand_halo_bounds(s);
    }
    const double hm = std::max(cfg.halo_margin, 2.5 * cfg.default_inflate);
    halo_box = Box3D(
        mb.xl - hm,
        mb.yl - hm,
        impl.ground_bottom ? (spatial_idx.ground_z() - 1.0) : (mb.zl - hm),
        mb.xr + hm,
        mb.yr + hm,
        mb.zr + hm);
  }

  const double flux_F = gauss_surf.total_flux_factor();
  const double k_unit_homo = gtable.k_unit();
  const bool track_tags = cfg.report_subnode_couplings;
  const bool use_sparse_acc = (n_cond > kSparseCondThreshold);

  const auto t_setup = Clock::now();

  auto outside_halo = [&](Point3D pt) noexcept -> bool {
    return use_halo &&
           (pt.x < halo_box.xl || pt.x > halo_box.xr || pt.y < halo_box.yl || pt.y > halo_box.yr ||
            pt.z < halo_box.zl || pt.z > halo_box.zr);
  };

  auto trace_markov_walk = [&](Point3D cur, Rng& rng) -> WalkHit {
    if (!use_layered) {
      for (int step = 0; step < cfg.max_hops_per_walk; ++step) {
        if (outside_halo(cur)) {
          return {-1, 0, CouplingSink::FarFieldOrHalo, false};
        }
        const CubeQueryResult q = spatial_idx.query_max_empty_cube(cur);
        if (q.escaped) {
          return {-1, 0, CouplingSink::FarFieldOrHalo, false};
        }
        if (q.half_side <= cfg.absorb_eps) {
          return make_obstacle_hit(q);
        }
        cur = gtable.sample_surface_hop(cur, 2.0 * q.half_side, rng);
      }
      return {-1, 0, CouplingSink::FarFieldOrHalo, true};
    }

    for (int step = 0; step < cfg.max_hops_per_walk; ++step) {
      if (outside_halo(cur)) {
        return {-1, 0, CouplingSink::FarFieldOrHalo, false};
      }
      const TransitionCubeQuery tq = spatial_idx.query_transition_cube(cur, active_z_slots);
      if (tq.raw_obstacle.escaped) {
        return {-1, 0, CouplingSink::FarFieldOrHalo, false};
      }
      if (tq.raw_obstacle.half_side <= cfg.absorb_eps) {
        return make_obstacle_hit(tq.raw_obstacle);
      }
      if (macro_ptr != nullptr &&
          macro_ptr->try_sample_macro_hop(
              cur, tq.raw_obstacle.half_side, tq.base.half_side, rng, cur)) {
        continue;
      }
      const double side_len = 2.0 * std::max(tq.base.half_side, 1e-12);
      if (!tq.is_layered) {
        cur = gtable.sample_surface_hop(cur, side_len, rng);
      } else {
        const int slot = (tq.blend_alpha > 0.0 && rng.uniform01() < tq.blend_alpha)
                             ? tq.slot_hi
                             : tq.slot_lo;
        cur = layered_ptr->table(tq.pair_id, slot).sample_surface_hop(cur, side_len, rng);
      }
    }
    return {-1, 0, CouplingSink::FarFieldOrHalo, true};
  };

  const int max_threads = cfg.exec.resolve_threads();
  const std::size_t n_master_blks = scene.conductors[static_cast<std::size_t>(master_id)].blocks.size();
  const std::size_t init_tag_cap =
      track_tags ? next_pow2_clamped(n_master_blks * 16u, 64u, 1024u) : 16u;

  std::vector<double> sum(use_sparse_acc ? 0 : static_cast<std::size_t>(n_cond), 0.0);
  std::vector<double> sum_sq(use_sparse_acc ? 0 : static_cast<std::size_t>(n_cond), 0.0);
  FlatIntStatMap global_sparse_acc(use_sparse_acc ? 128u : 16u);
  FlatTagStatMap global_tag_acc(track_tags ? std::max<std::size_t>(128u, init_tag_cap * 2u) : 16u);
  std::size_t total_truncated = 0;

  std::vector<std::vector<double>> thread_sums(static_cast<std::size_t>(max_threads));
  std::vector<std::vector<double>> thread_sum_sqs(static_cast<std::size_t>(max_threads));
  std::vector<FlatIntStatMap> thread_sparse;
  std::vector<FlatTagStatMap> thread_tags;
  thread_sparse.reserve(static_cast<std::size_t>(max_threads));
  thread_tags.reserve(static_cast<std::size_t>(max_threads));
  std::vector<std::size_t> thread_truncated(static_cast<std::size_t>(max_threads), 0);

  for (int t = 0; t < max_threads; ++t) {
    const auto tz = static_cast<std::size_t>(t);
    thread_sparse.emplace_back(use_sparse_acc ? 64u : 16u);
    thread_tags.emplace_back(init_tag_cap);
    if (!use_sparse_acc) {
      thread_sums[tz].assign(static_cast<std::size_t>(n_cond), 0.0);
      thread_sum_sqs[tz].assign(static_cast<std::size_t>(n_cond), 0.0);
    }
  }

  std::size_t total_samples = 0;
  std::size_t num_batches = 0;
  bool achieved_target = false;

  const std::size_t max_samples = std::max<std::size_t>(1, cfg.max_walks);
  const std::size_t batch_sz = std::max<std::size_t>(64, cfg.batch_size);

  while (total_samples < max_samples) {
    const std::size_t cur_batch = std::min(batch_sz, max_samples - total_samples);
    const std::size_t base_sid = total_samples;

    for (int t = 0; t < max_threads; ++t) {
      const auto tz = static_cast<std::size_t>(t);
      if (use_sparse_acc) {
        thread_sparse[tz].clear();
      } else {
        std::fill(thread_sums[tz].begin(), thread_sums[tz].end(), 0.0);
        std::fill(thread_sum_sqs[tz].begin(), thread_sum_sqs[tz].end(), 0.0);
      }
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
      auto& local_sparse_acc = thread_sparse[tz];
      auto& local_tag_acc = thread_tags[tz];
      std::size_t local_trunc = 0;

      auto add_cond_sample = [&](int cid, double val, double val_sq) {
        if (use_sparse_acc) {
          local_sparse_acc.add(cid, val, val_sq);
        } else {
          local_sum[static_cast<std::size_t>(cid)] += val;
          local_sum_sq[static_cast<std::size_t>(cid)] += val_sq;
        }
      };

      #pragma omp for schedule(static)
      for (std::size_t i = 0; i < cur_batch; ++i) {
        Rng rng(cfg.seed, static_cast<std::uint64_t>(base_sid + i));

        const GaussSample3D pt0 = gauss_surf.sample_point(rng);
        if (!pt0.active) continue;
        TransitionCubeQuery tq1{};
        if (use_layered) {
          tq1 = spatial_idx.query_transition_cube(pt0.pos, active_z_slots);
        } else {
          tq1.raw_obstacle = spatial_idx.query_max_empty_cube(pt0.pos);
          tq1.base = tq1.raw_obstacle;
        }
        const double L1 = 2.0 * tq1.base.half_side;
        if (!(L1 > 0.0)) continue;

        double w_mag = 0.0;
        const TwoLayerCubeTable* first_layered_tbl = nullptr;

        if (!tq1.is_layered) {
          w_mag = (flux_F * k_unit_homo) / L1;
        } else {
          const TwoLayerCubeTable& tbl_lo = layered_ptr->table(tq1.pair_id, tq1.slot_lo);
          const TwoLayerCubeTable& tbl_hi = layered_ptr->table(tq1.pair_id, tq1.slot_hi);
          const double k_lo = tbl_lo.k_unit(pt0.normal_dir);
          const double k_hi = tbl_hi.k_unit(pt0.normal_dir);
          const double alpha = tq1.blend_alpha;
          const double k_eff = (1.0 - alpha) * k_lo + alpha * k_hi;
          w_mag = (flux_F * k_eff) / L1;

          const bool pick_hi =
              (alpha > 0.0) && (rng.uniform01() < (alpha * k_hi) / std::max(k_eff, 1e-30));
          first_layered_tbl = pick_hi ? &tbl_hi : &tbl_lo;
        }

        if (cfg.use_antithetic) {
          Point3D r1_neg{};
          Point3D r1_pos{};

          if (first_layered_tbl == nullptr) {
            r1_neg = gtable.sample_first_hop(
                pt0.pos, L1, pt0.normal_dir, /*positive_weight_half=*/false, rng);
            r1_pos = reflect_across_normal_plane(pt0.pos, r1_neg, pt0.normal_dir);
          } else {
            const double u_cdf = rng.uniform01();
            const double u_jit = rng.uniform01();
            const double v_jit = rng.uniform01();
            r1_neg = first_layered_tbl->sample_first_hop_with_u(
                pt0.pos, L1, pt0.normal_dir, /*positive_weight_half=*/false, u_cdf, u_jit, v_jit);
            r1_pos = first_layered_tbl->sample_first_hop_with_u(
                pt0.pos, L1, pt0.normal_dir, /*positive_weight_half=*/true, u_cdf, u_jit, v_jit);
          }

          const WalkHit hit_neg = trace_markov_walk(r1_neg, rng);
          const WalkHit hit_pos = trace_markov_walk(r1_pos, rng);
          if (hit_neg.truncated) ++local_trunc;
          if (hit_pos.truncated) ++local_trunc;

          const double half_w = 0.5 * w_mag;
          const double half_w_sq = half_w * half_w;
          if (hit_pos.cid != hit_neg.cid) {
            if (hit_pos.cid >= 0) {
              add_cond_sample(hit_pos.cid, +half_w, half_w_sq);
            }
            if (hit_neg.cid >= 0) {
              add_cond_sample(hit_neg.cid, -half_w, half_w_sq);
            }
          }

          if (track_tags &&
              !(hit_pos.cid == hit_neg.cid && hit_pos.tag == hit_neg.tag &&
                hit_pos.sink == hit_neg.sink)) {
            local_tag_acc.add({pt0.src_tag, hit_pos.cid, hit_pos.tag, hit_pos.sink}, +half_w, half_w_sq);
            local_tag_acc.add({pt0.src_tag, hit_neg.cid, hit_neg.tag, hit_neg.sink}, -half_w, half_w_sq);
          }
        } else {
          const bool pos_half = (rng.uniform01() < 0.5);
          const Point3D r1 =
              (first_layered_tbl == nullptr)
                  ? gtable.sample_first_hop(pt0.pos, L1, pt0.normal_dir, pos_half, rng)
                  : first_layered_tbl->sample_first_hop(pt0.pos, L1, pt0.normal_dir, pos_half, rng);
          const WalkHit hit = trace_markov_walk(r1, rng);
          if (hit.truncated) ++local_trunc;

          const double val = pos_half ? (+w_mag) : (-w_mag);
          if (hit.cid >= 0) {
            add_cond_sample(hit.cid, val, val * val);
          }
          if (track_tags) {
            local_tag_acc.add({pt0.src_tag, hit.cid, hit.tag, hit.sink}, val, val * val);
          }
        }
      }
      thread_truncated[tz] = local_trunc;
    }

    std::vector<std::pair<int, StatAcc>> sorted_sparse;
    for (int t = 0; t < max_threads; ++t) {
      const auto tz = static_cast<std::size_t>(t);
      total_truncated += thread_truncated[tz];
      if (use_sparse_acc) {
        if (!thread_sparse[tz].empty()) {
          sorted_sparse.clear();
          sorted_sparse.reserve(thread_sparse[tz].size());
          for (std::uint32_t pos : thread_sparse[tz].used_slots()) {
            const auto& e = thread_sparse[tz].entry_at(pos);
            sorted_sparse.emplace_back(e.key, e.val);
          }
          std::sort(sorted_sparse.begin(),
                    sorted_sparse.end(),
                    [](const auto& a, const auto& b) { return a.first < b.first; });
          for (const auto& [cid, acc] : sorted_sparse) {
            global_sparse_acc.add(cid, acc.sum, acc.sum_sq);
          }
        }
      } else {
        for (int j = 0; j < n_cond; ++j) {
          const auto jz = static_cast<std::size_t>(j);
          sum[jz] += thread_sums[tz][jz];
          sum_sq[jz] += thread_sum_sqs[tz][jz];
        }
      }
      if (track_tags) {
        for (std::uint32_t pos : thread_tags[tz].used_slots()) {
          const auto& e = thread_tags[tz].entry_at(pos);
          global_tag_acc.add(e.key, e.val.sum, e.val.sum_sq);
        }
      }
    }

    total_samples += cur_batch;
    ++num_batches;

    if (total_samples >= std::max<std::size_t>(2, cfg.min_walks) &&
        (cfg.target_rel_error > 0.0 || cfg.target_coupling_rel_error > 0.0)) {
      const double n_d = static_cast<double>(total_samples);
      double master_s = 0.0;
      double master_sq = 0.0;
      if (use_sparse_acc) {
        const StatAcc* m_acc = global_sparse_acc.find(master_id);
        if (m_acc != nullptr) {
          master_s = m_acc->sum;
          master_sq = m_acc->sum_sq;
        }
      } else {
        master_s = sum[static_cast<std::size_t>(master_id)];
        master_sq = sum_sq[static_cast<std::size_t>(master_id)];
      }
      const double mean_cmm = master_s / n_d;
      const double var_cmm = (master_sq / n_d - mean_cmm * mean_cmm) / (n_d - 1.0);
      const double std_err_cmm = std::sqrt(std::max(0.0, var_cmm));

      bool ok = (mean_cmm > 0.0);
      if (ok && cfg.target_rel_error > 0.0) {
        ok = (std_err_cmm <= cfg.target_rel_error * mean_cmm);
      }
      if (ok && cfg.target_coupling_rel_error > 0.0) {
        const double min_sig = cfg.coupling_min_ratio * mean_cmm;
        if (use_sparse_acc) {
          for (std::uint32_t pos : global_sparse_acc.used_slots()) {
            const auto& e = global_sparse_acc.entry_at(pos);
            const int cid = e.key;
            const StatAcc& acc = e.val;
            if (cid == master_id) continue;
            const double mean_j = acc.sum / n_d;
            const double abs_j = std::abs(mean_j);
            if (abs_j >= min_sig) {
              const double var_j = (acc.sum_sq / n_d - mean_j * mean_j) / (n_d - 1.0);
              const double se_j = std::sqrt(std::max(0.0, var_j));
              if (se_j > cfg.target_coupling_rel_error * abs_j) {
                ok = false;
                break;
              }
            }
          }
        } else {
          for (int j = 0; j < n_cond; ++j) {
            if (j == master_id) continue;
            const double mean_j = sum[static_cast<std::size_t>(j)] / n_d;
            const double abs_j = std::abs(mean_j);
            if (abs_j >= min_sig) {
              const double var_j =
                  (sum_sq[static_cast<std::size_t>(j)] / n_d - mean_j * mean_j) / (n_d - 1.0);
              const double se_j = std::sqrt(std::max(0.0, var_j));
              if (se_j > cfg.target_coupling_rel_error * abs_j) {
                ok = false;
                break;
              }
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
  res.capacitances.assign(static_cast<std::size_t>(n_cond), 0.0);
  res.std_errors.assign(static_cast<std::size_t>(n_cond), 0.0);

  const double n_d = static_cast<double>(total_samples);
  if (use_sparse_acc) {
    for (std::uint32_t pos : global_sparse_acc.used_slots()) {
      const auto& e = global_sparse_acc.entry_at(pos);
      const int cid = e.key;
      const StatAcc& acc = e.val;
      const double mean = acc.sum / n_d;
      res.capacitances[static_cast<std::size_t>(cid)] = mean;
      if (total_samples > 1) {
        const double var = (acc.sum_sq / n_d - mean * mean) / (n_d - 1.0);
        res.std_errors[static_cast<std::size_t>(cid)] = std::sqrt(std::max(0.0, var));
      }
    }
  } else {
    for (int j = 0; j < n_cond; ++j) {
      const auto jz = static_cast<std::size_t>(j);
      const double mean = sum[jz] / n_d;
      res.capacitances[jz] = mean;
      if (total_samples > 1) {
        const double var = (sum_sq[jz] / n_d - mean * mean) / (n_d - 1.0);
        res.std_errors[jz] = std::sqrt(std::max(0.0, var));
      }
    }
  }

  if (track_tags) {
    res.tag_couplings.reserve(global_tag_acc.size());
    for (std::uint32_t pos : global_tag_acc.used_slots()) {
      const auto& e = global_tag_acc.entry_at(pos);
      const TagKey& k = e.key;
      const StatAcc& acc = e.val;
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
  res.stats.num_walks = cfg.use_antithetic ? (2 * total_samples) : total_samples;
  res.stats.iterations = num_batches;
  res.stats.achieved_error = (cmm > 0.0) ? (se_cmm / cmm) : 0.0;
  res.stats.truncated_walks = total_truncated;
  if (total_truncated > 0) {
    res.stats.warning_flags |= SolveWarning::kWalkHopsTruncated;
  }
  if ((cfg.target_rel_error > 0.0 || cfg.target_coupling_rel_error > 0.0) && !achieved_target) {
    res.stats.converged = false;
    res.stats.warning_flags |= SolveWarning::kMaxWalksReached;
  } else {
    res.stats.converged = true;
  }
  return res;
}

std::vector<SolveResult> FRW3DSolver::solve_all(const CompiledScene3D& compiled,
                                                bool symmetrize) const {
  const int n_cond = static_cast<int>(compiled.num_conductors());
  std::vector<SolveResult> rows(static_cast<std::size_t>(n_cond));
  for (int m = 0; m < n_cond; ++m) {
    rows[static_cast<std::size_t>(m)] = solve(compiled, m, _solve_config);
  }

  if (symmetrize && n_cond > 1) {
    for (int i = 0; i < n_cond; ++i) {
      for (int j = i + 1; j < n_cond; ++j) {
        const double cij = rows[i].capacitances[j];
        const double cji = rows[j].capacitances[i];
        const double v_ij = rows[i].std_errors[j] * rows[i].std_errors[j];
        const double v_ji = rows[j].std_errors[i] * rows[j].std_errors[i];

        double c_sym = 0.5 * (cij + cji);
        double se_sym = 0.5 * std::hypot(rows[i].std_errors[j], rows[j].std_errors[i]);
        if (v_ij > 1e-30 && v_ji > 1e-30) {
          c_sym = (v_ji * cij + v_ij * cji) / (v_ij + v_ji);
          se_sym = std::sqrt((v_ij * v_ji) / (v_ij + v_ji));
        }
        c_sym = std::min(0.0, c_sym);
        rows[i].capacitances[j] = c_sym;
        rows[j].capacitances[i] = c_sym;
        rows[i].std_errors[j] = se_sym;
        rows[j].std_errors[i] = se_sym;
      }
    }
  }
  return rows;
}

}  // namespace sfs::frw
