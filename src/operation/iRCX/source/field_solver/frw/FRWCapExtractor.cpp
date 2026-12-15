#include "FRWCapExtractor.hpp"

#include <omp.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "DataManager.hpp"
#include "FieldStackAdapter.hpp"
#include "LayoutSceneBuilder.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "sfs/frw/CompiledScene3D.hpp"
#include "sfs/frw/FRW3DSolver.hpp"

namespace ircx::field_solver {

namespace {

struct DirectedEdgeCoupling
{
  int32_t dst_cond = -1;
  int32_t src_edge = -1;
  int32_t dst_edge = -1;
  double cap_ff = 0.0;
  double std_err_ff = 0.0;
};

struct PairKey
{
  int32_t first = -1;
  int32_t second = -1;

  bool operator==(const PairKey& o) const noexcept
  {
    return first == o.first && second == o.second;
  }

  bool operator<(const PairKey& o) const noexcept
  {
    return (first != o.first) ? (first < o.first) : (second < o.second);
  }
};

struct PairKeyHash
{
  std::size_t operator()(const PairKey& k) const noexcept
  {
    const std::uint64_t u =
        (static_cast<std::uint64_t>(static_cast<std::uint32_t>(k.first)) << 32) |
        static_cast<std::uint32_t>(k.second);
    return std::hash<std::uint64_t>{}(u);
  }
};

struct EdgePairDirAccum
{
  double cap_from_cond_lo = 0.0;
  double cap_from_cond_hi = 0.0;
};

struct NetPairAccum
{
  double cap_lo_to_hi = 0.0;
  double var_lo_to_hi = 0.0;
  double cap_hi_to_lo = 0.0;
  double var_hi_to_lo = 0.0;
  // Keyed by {edge_of_cond_lo, edge_of_cond_hi}
  std::unordered_map<PairKey, EdgePairDirAccum, PairKeyHash> edge_pairs;
};

struct SolvedGeometryResult
{
  // Per regular net -> per local edge ground capacitance (fF)
  std::vector<std::vector<double>> net_edge_ground_caps;
  // Merged reciprocal edge-pair coupling capacitances (fF)
  std::vector<std::tuple<int32_t, int32_t, int32_t, double>> merged_couplings;
  std::size_t total_walks = 0;
  std::size_t non_converged_nets = 0;
};

SolvedGeometryResult solveUniqueProcessGeometry(Database& database,
                                                const ProcessTechnology& tech,
                                                const FieldSolverConfig& fs_cfg,
                                                int32_t thread_num,
                                                int32_t corner_idx)
{
  SolvedGeometryResult out;
  LayoutData& layout_data = database.get_layout_data();
  TopoPool& topo_pool = database.get_topo_pool();
  const int32_t net_num = layout_data.get_regular_net_num();

  out.net_edge_ground_caps.resize(static_cast<std::size_t>(std::max(0, net_num)));
  for (int32_t net_idx = 0; net_idx < net_num; ++net_idx) {
    const std::size_t edge_cnt = topo_pool.get_net_edge_list(net_idx).size();
    out.net_edge_ground_caps[static_cast<std::size_t>(net_idx)].assign(edge_cnt, 0.0);
  }
  if (net_num <= 0) {
    return out;
  }

  // 1. Build FieldStack & 3D silicon Scene3D
  const FieldStack stack = FieldStackAdapter::buildFromLayerTable(tech, database.get_layer_table());
  LayoutScene3D layout_scene = LayoutSceneBuilder::build(database, stack, corner_idx);
  const int32_t num_conds = static_cast<int32_t>(layout_scene.scene.conductors.size());
  if (num_conds <= 0) {
    return out;
  }

  // 2. Compile CompiledScene3D once for the entire chip
  sfs::frw::FRWCompileConfig compile_cfg = fs_cfg.frw_compile;
  compile_cfg.exec.num_threads = std::max(1, thread_num);
  sfs::frw::CompiledScene3D compiled(std::move(layout_scene.scene), compile_cfg);

  RCXLOG.info(Loc::current(),
              "FRW CompiledScene3D ready: conductors=",
              compiled.num_conductors(),
              ", indexed_boxes=",
              compiled.num_indexed_boxes(),
              ", bvh_nodes=",
              compiled.num_bvh_nodes(),
              ", octree_leaves=",
              compiled.num_octree_leaves(),
              ", compile_ms=",
              compiled.setup_ms());

  // 3. Adaptive thread partitioning to avoid nested OpenMP oversubscription
  const int32_t total_threads = std::max(1, thread_num);
  int32_t outer_threads = 1;
  int32_t inner_threads = 1;
  if (num_conds >= 2 * total_threads) {
    outer_threads = total_threads;
    inner_threads = 1;
  } else {
    outer_threads = std::min(num_conds, total_threads);
    inner_threads = std::max(1, total_threads / std::max(1, outer_threads));
  }

  sfs::frw::FRWSolveConfig base_solve_cfg = fs_cfg.frw_solve;
  base_solve_cfg.report_subnode_couplings = true;
  base_solve_cfg.exec.num_threads = inner_threads;

  std::vector<std::vector<DirectedEdgeCoupling>> per_cond_couplings(static_cast<std::size_t>(num_conds));
  // Deterministic a-priori precision weight alpha_c = 1 / delta_c (fF^-1) derived solely from
  // conductor c's self-capacitance moments (C_cc, se_cc, N_c), completely uncorrelated with target hit counts.
  std::vector<double> per_cond_precision(static_cast<std::size_t>(num_conds), 0.0);
  std::vector<std::size_t> per_cond_walks(static_cast<std::size_t>(num_conds), 0);
  std::vector<uint8_t> per_cond_not_conv(static_cast<std::size_t>(num_conds), 0);
  std::string first_error;

#pragma omp parallel for schedule(dynamic) num_threads(outer_threads)
  for (int32_t cond_id = 0; cond_id < num_conds; ++cond_id) {
    try {
      const int32_t net_idx = layout_scene.cond_to_net[static_cast<std::size_t>(cond_id)];
      const OffsetRange edge_range = topo_pool.get_net_edge_range(net_idx);
      const int32_t edge_offset = edge_range.get_offset();
      const int32_t edge_count = edge_range.get_count();

      // Derive deterministic per-net seed so identical neighbor nets have independent MC streams,
      // and mildly scale max_walks ceiling for large multi-fanout trunk nets when error-driven stopping is active.
      sfs::frw::FRWSolveConfig net_cfg = base_solve_cfg;
      net_cfg.seed = base_solve_cfg.seed ^ (static_cast<std::uint64_t>(net_idx + 1) * 0x9E3779B97F4A7C15ULL);
      if (base_solve_cfg.target_rel_error > 0.0 || base_solve_cfg.target_coupling_rel_error > 0.0) {
        const auto& cond_blocks =
            compiled.scene().conductors[static_cast<std::size_t>(cond_id)].blocks;
        double active_metal_area = 0.0;
        for (const sfs::Box3D& b : cond_blocks) {
          const double dx = b.xr - b.xl;
          const double dy = b.yr - b.yl;
          const double dz = b.zr - b.zl;
          active_metal_area += 2.0 * (dx * dy + dy * dz + dz * dx);
        }
        if (active_metal_area > 15.0) {
          const double area_factor = std::clamp(std::sqrt(active_metal_area / 15.0), 1.0, 2.5);
          net_cfg.max_walks = std::max(
              net_cfg.min_walks,
              static_cast<std::size_t>(
                  std::llround(static_cast<double>(base_solve_cfg.max_walks) * area_factor)));
        }
      }

      sfs::frw::FRW3DSolver solver(net_cfg);
      const sfs::SolveResult res = solver.solve(compiled, cond_id);

      const double c_mm = std::max(0.0, res.total_self_capacitance());
      const double se_mm =
          (static_cast<std::size_t>(cond_id) < res.std_errors.size())
              ? std::max(0.0, res.std_errors[static_cast<std::size_t>(cond_id)])
              : 0.0;
      const std::size_t n_samples =
          net_cfg.use_antithetic ? (res.stats.num_walks / 2) : res.stats.num_walks;
      if (c_mm > 1e-15 && n_samples >= 1) {
        const double mean_sq_step =
            ((n_samples > 1) ? static_cast<double>(n_samples - 1) * se_mm * se_mm : 0.0) +
            c_mm * c_mm;
        const double delta_c = mean_sq_step / (static_cast<double>(n_samples) * c_mm);
        if (delta_c > 1e-30) {
          per_cond_precision[static_cast<std::size_t>(cond_id)] = 1.0 / delta_c;
        }
      }

      per_cond_walks[static_cast<std::size_t>(cond_id)] = res.stats.num_walks;
      if (!res.stats.converged) {
        per_cond_not_conv[static_cast<std::size_t>(cond_id)] = 1;
      }

      std::vector<double>& edge_gnd = out.net_edge_ground_caps[static_cast<std::size_t>(net_idx)];
      auto& directed_out = per_cond_couplings[static_cast<std::size_t>(cond_id)];

      for (const sfs::TagCoupling& tc : res.tag_couplings) {
        const int32_t local_src = tc.src_tag - edge_offset;
        if (local_src < 0 || local_src >= edge_count) {
          continue;
        }

        if (tc.dst_cond < 0) {
          // 0V sinks: Silicon Substrate (BoundaryGround), Power/Ground Rails (GroundShield), or Halo/FarField
          edge_gnd[static_cast<std::size_t>(local_src)] += -tc.capacitance;
        } else if (tc.dst_cond != cond_id && tc.dst_cond < num_conds) {
          const int32_t dst_net = layout_scene.cond_to_net[static_cast<std::size_t>(tc.dst_cond)];
          const OffsetRange dst_range = topo_pool.get_net_edge_range(dst_net);
          if (tc.dst_tag >= dst_range.get_offset() &&
              tc.dst_tag < dst_range.get_offset() + dst_range.get_count()) {
            directed_out.push_back(
                {tc.dst_cond, tc.src_tag, tc.dst_tag, -tc.capacitance, tc.std_error});
          } else {
            // Under PIN_CAP NONE, flux terminating on another net's internal standard-cell PIN shield_block
            // (dst_tag < 0) acts as AC-grounded cell pin/gate shielding rather than wire-to-wire CCAP.
            edge_gnd[static_cast<std::size_t>(local_src)] += -tc.capacitance;
          }
        }
      }
    } catch (const std::exception& e) {
#pragma omp critical
      {
        if (first_error.empty()) {
          first_error = e.what();
        }
      }
    }
  }

  if (!first_error.empty()) {
    RCXLOG.error(Loc::current(), "FRW capacitance extraction failed: ", first_error);
  }

  for (int32_t c = 0; c < num_conds; ++c) {
    out.total_walks += per_cond_walks[static_cast<std::size_t>(c)];
    out.non_converged_nets += per_cond_not_conv[static_cast<std::size_t>(c)];
  }

  // 4. Two-level BLUE reciprocal symmetrization:
  //    (a) Aggregate directed wire-to-wire couplings at the Net-Pair (c_lo, c_hi) level so
  //        significance gating is invariant to TopoEdge subdivision.
  //    (b) Weight C_{lo->hi} and C_{hi->lo} by deterministic a-priori precision weights
  //        (alpha_lo, alpha_hi), eliminating zero-hit 0.5x collapse on small-vs-large net pairs
  //        and empirical-variance Jensen downward bias on symmetric net pairs.
  std::unordered_map<PairKey, NetPairAccum, PairKeyHash> net_pair_map;
  for (int32_t src_cond = 0; src_cond < num_conds; ++src_cond) {
    for (const DirectedEdgeCoupling& dc : per_cond_couplings[static_cast<std::size_t>(src_cond)]) {
      if (dc.dst_cond == src_cond || dc.src_edge == dc.dst_edge) {
        continue;
      }
      const auto [c_lo, c_hi] = std::minmax(src_cond, dc.dst_cond);
      NetPairAccum& np = net_pair_map[{c_lo, c_hi}];
      if (src_cond == c_lo) {
        np.cap_lo_to_hi += dc.cap_ff;
        np.var_lo_to_hi += dc.std_err_ff * dc.std_err_ff;
        np.edge_pairs[{dc.src_edge, dc.dst_edge}].cap_from_cond_lo += dc.cap_ff;
      } else {
        np.cap_hi_to_lo += dc.cap_ff;
        np.var_hi_to_lo += dc.std_err_ff * dc.std_err_ff;
        np.edge_pairs[{dc.dst_edge, dc.src_edge}].cap_from_cond_hi += dc.cap_ff;
      }
    }
  }

  std::vector<PairKey> sorted_net_pairs;
  sorted_net_pairs.reserve(net_pair_map.size());
  for (const auto& [k, _] : net_pair_map) {
    sorted_net_pairs.push_back(k);
  }
  std::sort(sorted_net_pairs.begin(), sorted_net_pairs.end());

  // Require >= ~3 effective walk hits across the net pair (sqrt(2.56) = 1.6 sigma), rejecting
  // 1-hit (1.0 sigma) and 2-hit (1.41 sigma) stray coincidences while retaining genuine couplings.
  constexpr double kMinNetPairSnr = 1.6;
  const double min_ccap = std::max(0.0, fs_cfg.coupling_cap_threshold_ff);
  std::vector<double> unkept_net_ccap(static_cast<std::size_t>(std::max(0, net_num)), 0.0);
  std::vector<std::vector<double>> unkept_edge_ccap(static_cast<std::size_t>(std::max(0, net_num)));
  for (int32_t net_idx = 0; net_idx < net_num; ++net_idx) {
    unkept_edge_ccap[static_cast<std::size_t>(net_idx)].assign(
        topo_pool.get_net_edge_list(net_idx).size(), 0.0);
  }

  std::vector<std::pair<PairKey, double>> pos_edges;
  for (const PairKey& c_key : sorted_net_pairs) {
    const int32_t c_lo = c_key.first;
    const int32_t c_hi = c_key.second;
    const NetPairAccum& np = net_pair_map.at(c_key);

    const double alpha_lo = per_cond_precision[static_cast<std::size_t>(c_lo)];
    const double alpha_hi = per_cond_precision[static_cast<std::size_t>(c_hi)];
    double w_lo = 0.5;
    double w_hi = 0.5;
    if (alpha_lo + alpha_hi > 1e-30) {
      w_lo = alpha_lo / (alpha_lo + alpha_hi);
      w_hi = alpha_hi / (alpha_lo + alpha_hi);
    }

    const double c_net_sym = w_lo * np.cap_lo_to_hi + w_hi * np.cap_hi_to_lo;
    const double err_net_sym =
        std::sqrt(w_lo * w_lo * np.var_lo_to_hi + w_hi * w_hi * np.var_hi_to_lo);

    const int32_t net_lo = layout_scene.cond_to_net[static_cast<std::size_t>(c_lo)];
    const int32_t net_hi = layout_scene.cond_to_net[static_cast<std::size_t>(c_hi)];
    const int32_t offset_lo = topo_pool.get_net_edge_range(net_lo).get_offset();
    const int32_t offset_hi = topo_pool.get_net_edge_range(net_hi).get_offset();

    if (c_net_sym > min_ccap && (err_net_sym <= 1e-15 || c_net_sym >= kMinNetPairSnr * err_net_sym)) {
      pos_edges.clear();
      pos_edges.reserve(np.edge_pairs.size());
      double pos_edge_sum = 0.0;
      for (const auto& [e_key, ep] : np.edge_pairs) {
        const double c_edge_raw = w_lo * ep.cap_from_cond_lo + w_hi * ep.cap_from_cond_hi;
        if (c_edge_raw > 0.0) {
          pos_edges.emplace_back(e_key, c_edge_raw);
          pos_edge_sum += c_edge_raw;
        }
      }
      if (pos_edge_sum > 1e-18) {
        std::sort(pos_edges.begin(),
                  pos_edges.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        const double scale = c_net_sym / pos_edge_sum;
        for (const auto& [e_key, c_edge_raw] : pos_edges) {
          const double c_edge = c_edge_raw * scale;
          const auto [e_min, e_max] = std::minmax(e_key.first, e_key.second);
          const int32_t owner_net = topo_pool.get_edge(e_min).get_net_idx();
          out.merged_couplings.emplace_back(owner_net, e_min, e_max, c_edge);
        }
      }
    } else {
      // Fold signed unkept sub-threshold flux into ground without half-wave noise rectification
      unkept_net_ccap[static_cast<std::size_t>(net_lo)] += c_net_sym;
      unkept_net_ccap[static_cast<std::size_t>(net_hi)] += c_net_sym;
      for (const auto& [e_key, ep] : np.edge_pairs) {
        const double c_edge_sym = w_lo * ep.cap_from_cond_lo + w_hi * ep.cap_from_cond_hi;
        const int32_t loc_lo = e_key.first - offset_lo;
        if (loc_lo >= 0 &&
            static_cast<std::size_t>(loc_lo) < unkept_edge_ccap[static_cast<std::size_t>(net_lo)].size()) {
          unkept_edge_ccap[static_cast<std::size_t>(net_lo)][static_cast<std::size_t>(loc_lo)] += c_edge_sym;
        }
        const int32_t loc_hi = e_key.second - offset_hi;
        if (loc_hi >= 0 &&
            static_cast<std::size_t>(loc_hi) < unkept_edge_ccap[static_cast<std::size_t>(net_hi)].size()) {
          unkept_edge_ccap[static_cast<std::size_t>(net_hi)][static_cast<std::size_t>(loc_hi)] += c_edge_sym;
        }
      }
    }
  }

  // 5. Direct ground + signed unkept coupling conservation:
  //    TCAP(m) = GCAP(m) + sum_{k in K_m} C_mk^BLUE, preserving exact unbiased self-cap expectation
  //    while decoupling GCAP(m) from large-neighbor coupling MC variance.
  for (int32_t cond_id = 0; cond_id < num_conds; ++cond_id) {
    const int32_t net_idx = layout_scene.cond_to_net[static_cast<std::size_t>(cond_id)];
    std::vector<double>& edge_gnd = out.net_edge_ground_caps[static_cast<std::size_t>(net_idx)];
    const std::vector<double>& edge_unkept = unkept_edge_ccap[static_cast<std::size_t>(net_idx)];

    double raw_gnd_sum = 0.0;
    for (double g : edge_gnd) {
      raw_gnd_sum += g;
    }
    const double target_net_gnd =
        std::max(0.0, raw_gnd_sum + unkept_net_ccap[static_cast<std::size_t>(net_idx)]);

    double weight_sum = 0.0;
    for (std::size_t i = 0; i < edge_gnd.size(); ++i) {
      edge_gnd[i] = std::max(0.0, edge_gnd[i] + edge_unkept[i]);
      weight_sum += edge_gnd[i];
    }
    if (weight_sum > 1e-15 && target_net_gnd > 0.0) {
      const double scale = target_net_gnd / weight_sum;
      for (double& g : edge_gnd) {
        g *= scale;
      }
    } else if (!edge_gnd.empty()) {
      const double uniform_share = target_net_gnd / static_cast<double>(edge_gnd.size());
      for (double& g : edge_gnd) {
        g = uniform_share;
      }
    }
  }

  return out;
}

}  // namespace

void FRWCapExtractor::extract()
{
  Monitor monitor;
  RCXLOG.info(Loc::current(), "Starting FRW 3D field-solver capacitance extraction...");

  Database& database = RCXDM.getDatabase();
  const Config& config = RCXDM.getConfig();
  RCData& rc_data = database.get_rc_data();

  const int32_t corner_num = static_cast<int32_t>(database.get_corner_data_list().size());
  const int32_t net_num = database.get_layout_data().get_regular_net_num();
  const int32_t effective_threads = config.field_solver.resolveThreads(config.thread_number);

  if (rc_data.get_corner_num() != corner_num || rc_data.get_net_num() != net_num) {
    rc_data.init(corner_num, net_num, database.get_topo_pool());
  } else {
    rc_data.get_net_coupling_cap_entry_list().assign(net_num, {});
    rc_data.get_merged_coupling_capacitance_map().clear();
  }

  // Group corners by underlying ProcessTechnology pointer so temperature corners sharing
  // the same physical dielectric/conductor stack reuse the exact 3D electrostatic solution.
  std::map<const ProcessTechnology*, std::vector<int32_t>> tech_to_corners;
  for (int32_t corner_idx = 0; corner_idx < corner_num; ++corner_idx) {
    const ProcessTechnology* tech_ptr =
        database.get_corner_data_list()[static_cast<std::size_t>(corner_idx)].get_process_technology().get();
    tech_to_corners[tech_ptr].push_back(corner_idx);
  }

  for (const auto& [tech_ptr, corner_indices] : tech_to_corners) {
    const int32_t rep_corner_idx = corner_indices.empty() ? 0 : corner_indices.front();
    const SolvedGeometryResult solved = solveUniqueProcessGeometry(
        database, *tech_ptr, config.field_solver, effective_threads, rep_corner_idx);

    RCXLOG.info(Loc::current(),
                "FRW geometry corner solved: total_walks=",
                solved.total_walks,
                ", coupling_pairs=",
                solved.merged_couplings.size(),
                ", non_converged_nets=",
                solved.non_converged_nets);

    for (int32_t corner_idx : corner_indices) {
      for (int32_t net_idx = 0; net_idx < net_num; ++net_idx) {
        std::vector<double>& dst_gnd =
            rc_data.get_corner_net_ground_capacitance_list(CornerNetIdx(corner_idx, net_idx));
        const std::vector<double>& src_gnd = solved.net_edge_ground_caps[static_cast<std::size_t>(net_idx)];
        if (dst_gnd.size() == src_gnd.size()) {
          dst_gnd = src_gnd;
        }
      }
      for (const auto& [owner_net, e_min, e_max, cap_ff] : solved.merged_couplings) {
        rc_data.append_net_coupling_cap_entry(owner_net, e_min, e_max, corner_idx, cap_ff);
      }
    }
  }

  rc_data.merge_net_coupling_cap_entry_list();
  RCXLOG.info(Loc::current(), "Completed FRW 3D field-solver capacitance extraction", monitor.getStatsInfo());
}

}  // namespace ircx::field_solver
