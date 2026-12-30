// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the License at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "CapLibraryBuilder.hpp"

#include <omp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <stdexcept>
#include <string>
#include <vector>

#include "CharacterizationScene.hpp"
#include "FieldStackAdapter.hpp"
#include "signoff/CapResponse.hpp"
#include "signoff/TensorInterpolation.hpp"

namespace ircx::field_solver::signoff {
namespace {

using ircx::signoff::ContextId;
using ircx::signoff::forEachContext;
using ircx::signoff::ResponseKind;

const char* presetTag(SamplingPreset preset)
{
  switch (preset) {
    case SamplingPreset::kAccurate:
      return "accurate";
    case SamplingPreset::kCompact:
      return "compact";
    case SamplingPreset::kFast:
      return "fast";
  }
  return "compact";
}

struct BuilderState
{
  const FieldStack& stack;
  const CapLibraryBuildOptions& options;
  ircx::signoff::CapLibrary& lib;
  GlobalPairAndScreenAxes gaxes;
  std::vector<LayerSamplingGrid> grids;
  double max_res = 0.0;
  double max_closure = 0.0;

  template <typename Fn>
  void runParallel(std::size_t count, Fn&& fn)
  {
    if (count == 0) return;
    std::atomic<bool> has_error{false};
    std::string first_error;
#pragma omp parallel num_threads(options.num_threads)
    {
      double local_res = 0.0;
      double local_closure = 0.0;
#pragma omp for schedule(dynamic, 4)
      for (std::size_t i = 0; i < count; ++i) {
        if (has_error.load(std::memory_order_relaxed)) continue;
        try {
          fn(i, local_res, local_closure);
        } catch (const std::exception& ex) {
#pragma omp critical
          {
            if (first_error.empty()) first_error = ex.what();
            has_error.store(true, std::memory_order_relaxed);
          }
        }
      }
#pragma omp critical
      {
        max_res = std::max(max_res, local_res);
        max_closure = std::max(max_closure, local_closure);
      }
    }
    if (has_error.load(std::memory_order_relaxed)) {
      throw std::runtime_error("CapLibraryBuilder: " + first_error);
    }
  }
};

// =========================================================================
// Stage A: Base contexts (kIsolated, kLateralSide, kLateralInteraction)
// =========================================================================
void buildBaseStage(BuilderState& st, CharacterizationReport* report)
{
  struct IsoJob
  {
    std::size_t ctx_idx = 0;
    std::size_t wi = 0;
    BaseSceneSpec spec;
    SolvedBaseRow result;
  };
  struct SideJob
  {
    std::size_t ctx_idx = 0;
    std::size_t wi = 0;
    std::size_t gi = 0;
    std::size_t wni = 0;
    BaseSceneSpec spec;
    SolvedBaseRow result;
  };
  struct JointJob
  {
    std::size_t ctx_idx = 0;
    bool is_5d = false;
    std::size_t wi = 0;
    std::size_t gli = 0;
    std::size_t wnli = 0;
    std::size_t gri = 0;
    std::size_t wnri = 0;
    BaseSceneSpec spec;
    SolvedBaseRow result;
  };
  struct BaseContextWork
  {
    ContextId ctx;
    ircx::signoff::ContextAreaCoeff area;
    bool joint_5d = false;
    std::vector<SolvedBaseRow> iso_rows;
    std::vector<SolvedBaseRow> side_rows;
  };

  const std::size_t n_layers = st.stack.routing_layers.size();
  std::vector<BaseContextWork> contexts;
  forEachContext(ResponseKind::kIsolated, n_layers, [&](ContextId ctx) {
    BaseContextWork work;
    work.ctx = ctx;
    work.area = computeContextAreaCoeff(st.stack, ctx);
    work.joint_5d = requires5DJointResidual(st.stack, ctx, st.options.preset);
    const auto& grid = st.grids[ctx.master];
    work.iso_rows.resize(grid.master_widths.size());
    work.side_rows.resize(grid.master_widths.size() * grid.side_gaps.size() * grid.side_neighbor_widths.size());
    st.lib.area_coeffs.push_back(work.area);
    contexts.push_back(std::move(work));
  });

  std::vector<IsoJob> iso_jobs;
  std::vector<SideJob> side_jobs;
  std::vector<JointJob> joint_jobs;
  std::size_t joint_5d_count = 0;

  for (std::size_t ci = 0; ci < contexts.size(); ++ci) {
    const auto& cw = contexts[ci];
    const auto m = cw.ctx.master;
    const auto& g = st.grids[m];

    for (std::size_t wi = 0; wi < g.master_widths.size(); ++wi) {
      iso_jobs.push_back(
          {ci,
           wi,
           {m, cw.ctx.lower, cw.ctx.upper, g.master_widths[wi], std::nullopt, std::nullopt, st.options.apply_side_tangent},
           {}});
    }
    for (std::size_t wi = 0; wi < g.master_widths.size(); ++wi) {
      for (std::size_t gi = 0; gi < g.side_gaps.size(); ++gi) {
        for (std::size_t wni = 0; wni < g.side_neighbor_widths.size(); ++wni) {
          ircx::signoff::LateralNeighbor left_nb{g.side_neighbor_widths[wni], g.side_gaps[gi]};
          side_jobs.push_back(
              {ci,
               wi,
               gi,
               wni,
               {m, cw.ctx.lower, cw.ctx.upper, g.master_widths[wi], left_nb, std::nullopt, st.options.apply_side_tangent},
               {}});
        }
      }
    }

    const std::size_t nwj = g.joint_w_indices.size();
    const std::size_t ngj = g.joint_g_indices.size();
    if (cw.joint_5d) {
      ++joint_5d_count;
      const std::size_t nwnj = g.joint_wn_indices.size();
      const std::size_t n_side_states = ngj * nwnj;
      for (std::size_t wi = 0; wi < nwj; ++wi) {
        const double mw = g.master_widths[g.joint_w_indices[wi]];
        for (std::size_t sL = 0; sL < n_side_states; ++sL) {
          const std::size_t gli = sL / nwnj;
          const std::size_t wnli = sL % nwnj;
          const ircx::signoff::LateralNeighbor lnb{g.side_neighbor_widths[g.joint_wn_indices[wnli]],
                                                   g.side_gaps[g.joint_g_indices[gli]]};
          for (std::size_t sR = sL; sR < n_side_states; ++sR) {
            const std::size_t gri = sR / nwnj;
            const std::size_t wnri = sR % nwnj;
            const ircx::signoff::LateralNeighbor rnb{g.side_neighbor_widths[g.joint_wn_indices[wnri]],
                                                     g.side_gaps[g.joint_g_indices[gri]]};
            joint_jobs.push_back({ci,
                                  true,
                                  wi,
                                  gli,
                                  wnli,
                                  gri,
                                  wnri,
                                  {m, cw.ctx.lower, cw.ctx.upper, mw, lnb, rnb, st.options.apply_side_tangent},
                                  {}});
          }
        }
      }
    } else {
      const std::size_t nom_wn_idx = std::min<std::size_t>(1, g.side_neighbor_widths.size() - 1);
      const double wn_ref = g.side_neighbor_widths[nom_wn_idx];
      for (std::size_t wi = 0; wi < nwj; ++wi) {
        const double mw = g.master_widths[g.joint_w_indices[wi]];
        for (std::size_t gli = 0; gli < ngj; ++gli) {
          const ircx::signoff::LateralNeighbor lnb{wn_ref, g.side_gaps[g.joint_g_indices[gli]]};
          for (std::size_t gri = gli; gri < ngj; ++gri) {
            const ircx::signoff::LateralNeighbor rnb{wn_ref, g.side_gaps[g.joint_g_indices[gri]]};
            joint_jobs.push_back({ci,
                                  false,
                                  wi,
                                  gli,
                                  nom_wn_idx,
                                  gri,
                                  nom_wn_idx,
                                  {m, cw.ctx.lower, cw.ctx.upper, mw, lnb, rnb, st.options.apply_side_tangent},
                                  {}});
          }
        }
      }
    }
  }

  st.runParallel(iso_jobs.size(), [&](std::size_t i, double& lres, double& lclo) {
    iso_jobs[i].result = solveBaseScene(st.stack, iso_jobs[i].spec, st.options.fdm_config);
    lres = std::max(lres, iso_jobs[i].result.achieved_error);
    lclo = std::max(lclo, iso_jobs[i].result.charge_closure_error);
  });
  st.runParallel(side_jobs.size(), [&](std::size_t i, double& lres, double& lclo) {
    side_jobs[i].result = solveBaseScene(st.stack, side_jobs[i].spec, st.options.fdm_config);
    lres = std::max(lres, side_jobs[i].result.achieved_error);
    lclo = std::max(lclo, side_jobs[i].result.charge_closure_error);
  });
  st.runParallel(joint_jobs.size(), [&](std::size_t i, double& lres, double& lclo) {
    joint_jobs[i].result = solveBaseScene(st.stack, joint_jobs[i].spec, st.options.fdm_config);
    lres = std::max(lres, joint_jobs[i].result.achieved_error);
    lclo = std::max(lclo, joint_jobs[i].result.charge_closure_error);
  });

  for (const auto& j : iso_jobs) contexts[j.ctx_idx].iso_rows[j.wi] = j.result;
  for (const auto& j : side_jobs) {
    const auto& g = st.grids[contexts[j.ctx_idx].ctx.master];
    contexts[j.ctx_idx].side_rows[(j.wi * g.side_gaps.size() + j.gi) * g.side_neighbor_widths.size() + j.wni] = j.result;
  }

  for (std::size_t ci = 0; ci < contexts.size(); ++ci) {
    const auto& cw = contexts[ci];
    const auto m = cw.ctx.master;
    const auto& g = st.grids[m];

    auto iso_tbl = st.lib.makeTensor(ResponseKind::kIsolated, cw.ctx, {g.master_widths});
    iso_tbl.payload.reserve(g.master_widths.size() * iso_tbl.channels());
    for (std::size_t wi = 0; wi < g.master_widths.size(); ++wi) {
      const double w = g.master_widths[wi];
      const auto& r = cw.iso_rows[wi];
      iso_tbl.payload.push_back(static_cast<float>(r.c_ref - cw.area.area_ref_ff_per_um2 * w));
      iso_tbl.payload.push_back(
          static_cast<float>(cw.ctx.lower == ContextId::kSubstrate ? 0.0 : (r.c_below - cw.area.area_below_ff_per_um2 * w)));
      iso_tbl.payload.push_back(
          static_cast<float>(cw.ctx.upper == ContextId::kOpen ? 0.0 : (r.c_above - cw.area.area_above_ff_per_um2 * w)));
    }
    st.lib.tensors.push_back(std::move(iso_tbl));

    auto side_tbl
        = st.lib.makeTensor(ResponseKind::kLateralSide, cw.ctx, {g.master_widths, g.side_gaps, g.side_neighbor_widths});
    const std::size_t nw = g.master_widths.size();
    const std::size_t ng = g.side_gaps.size();
    const std::size_t nwn = g.side_neighbor_widths.size();
    side_tbl.payload.reserve(nw * ng * nwn * side_tbl.channels());
    for (std::size_t wi = 0; wi < nw; ++wi) {
      const auto& iso_r = cw.iso_rows[wi];
      for (std::size_t gi = 0; gi < ng; ++gi) {
        for (std::size_t wni = 0; wni < nwn; ++wni) {
          const auto& sr = cw.side_rows[(wi * ng + gi) * nwn + wni];
          side_tbl.payload.push_back(static_cast<float>(sr.c_ref - iso_r.c_ref));
          side_tbl.payload.push_back(
              static_cast<float>(cw.ctx.lower == ContextId::kSubstrate ? 0.0 : (sr.c_below - iso_r.c_below)));
          side_tbl.payload.push_back(
              static_cast<float>(cw.ctx.upper == ContextId::kOpen ? 0.0 : (sr.c_above - iso_r.c_above)));
          side_tbl.payload.push_back(static_cast<float>(std::max(0.0, sr.c_left)));
        }
      }
    }
    st.lib.tensors.push_back(std::move(side_tbl));
  }

  std::vector<ircx::signoff::TensorTable> joint_tables(contexts.size());
  for (std::size_t ci = 0; ci < contexts.size(); ++ci) {
    const auto& cw = contexts[ci];
    const auto m = cw.ctx.master;
    const auto& g = st.grids[m];
    auto subset = [](const auto& values, const auto& indices) {
      std::vector<double> samples;
      samples.reserve(indices.size());
      for (const auto idx : indices) samples.push_back(values[idx]);
      return samples;
    };
    const auto widths = subset(g.master_widths, g.joint_w_indices);
    const auto gaps = subset(g.side_gaps, g.joint_g_indices);
    auto& jt = joint_tables[ci];
    if (cw.joint_5d) {
      const auto neighbors = subset(g.side_neighbor_widths, g.joint_wn_indices);
      jt = st.lib.makeTensor(ResponseKind::kLateralInteraction, cw.ctx, {widths, gaps, neighbors, gaps, neighbors});
    } else {
      jt = st.lib.makeTensor(ResponseKind::kLateralInteraction, cw.ctx, {widths, gaps, gaps});
    }
    jt.payload.resize(jt.expectedValues(st.lib.axes));
  }

  for (const auto& j : joint_jobs) {
    const auto& cw = contexts[j.ctx_idx];
    const auto& g = st.grids[cw.ctx.master];
    const std::size_t ng = g.side_gaps.size();
    const std::size_t nwn = g.side_neighbor_widths.size();
    const std::size_t wi_full = g.joint_w_indices[j.wi];
    const std::size_t gli_full = g.joint_g_indices[j.gli];
    const std::size_t gri_full = g.joint_g_indices[j.gri];
    const std::size_t wnli_full = j.is_5d ? g.joint_wn_indices[j.wnli] : j.wnli;
    const std::size_t wnri_full = j.is_5d ? g.joint_wn_indices[j.wnri] : j.wnri;

    const auto& iso_r = cw.iso_rows[wi_full];
    const auto& sL = cw.side_rows[(wi_full * ng + gli_full) * nwn + wnli_full];
    const auto& sR = cw.side_rows[(wi_full * ng + gri_full) * nwn + wnri_full];
    const auto& clr = j.result;

    const float j_ref = static_cast<float>(clr.c_ref - sL.c_ref - sR.c_ref + iso_r.c_ref);
    const float j_below = static_cast<float>(
        cw.ctx.lower == ContextId::kSubstrate ? 0.0 : (clr.c_below - sL.c_below - sR.c_below + iso_r.c_below));
    const float j_above = static_cast<float>(
        cw.ctx.upper == ContextId::kOpen ? 0.0 : (clr.c_above - sL.c_above - sR.c_above + iso_r.c_above));
    const float j_lat_l = static_cast<float>(clr.c_left - sL.c_left);
    const float j_lat_r = static_cast<float>(clr.c_right - sR.c_left);

    auto& payload = joint_tables[j.ctx_idx].payload;
    const std::size_t ngj = g.joint_g_indices.size();
    auto write_entry = [&](std::size_t idx, float jl, float jr) {
      payload[idx + 0] = j_ref;
      payload[idx + 1] = j_below;
      payload[idx + 2] = j_above;
      payload[idx + 3] = jl;
      payload[idx + 4] = jr;
    };
    if (j.is_5d) {
      const std::size_t nwnj = g.joint_wn_indices.size();
      const std::size_t idx_fwd = ((((j.wi * ngj + j.gli) * nwnj + j.wnli) * ngj + j.gri) * nwnj + j.wnri) * 5;
      const std::size_t idx_mir = ((((j.wi * ngj + j.gri) * nwnj + j.wnri) * ngj + j.gli) * nwnj + j.wnli) * 5;
      write_entry(idx_fwd, j_lat_l, j_lat_r);
      if (idx_mir != idx_fwd) write_entry(idx_mir, j_lat_r, j_lat_l);
    } else {
      const std::size_t idx_fwd = ((j.wi * ngj + j.gli) * ngj + j.gri) * 5;
      const std::size_t idx_mir = ((j.wi * ngj + j.gri) * ngj + j.gli) * 5;
      write_entry(idx_fwd, j_lat_l, j_lat_r);
      if (idx_mir != idx_fwd) write_entry(idx_mir, j_lat_r, j_lat_l);
    }
  }
  for (auto& jt : joint_tables) st.lib.tensors.push_back(std::move(jt));

  if (report != nullptr) {
    report->base_contexts = contexts.size();
    report->isolated_solves = iso_jobs.size();
    report->side_solves = side_jobs.size();
    report->joint_solves = joint_jobs.size();
    report->joint_5d_contexts = joint_5d_count;
  }
}

// =========================================================================
// Stage B: Cross-layer finite conductors (kLayerPair, kLayerPairSide, kLayerPairInteraction)
// =========================================================================
void buildPairStage(BuilderState& st, CharacterizationReport* report)
{
  const std::size_t n_layers = st.stack.routing_layers.size();
  if (n_layers < 2) return;

  struct PairJob
  {
    std::size_t ctx_idx = 0;
    std::size_t wi = 0;
    std::size_t vi = 0;
    std::size_t xii = 0;
    PairSceneSpec spec;
    SolvedPairRow result;
  };
  struct PairSideJob
  {
    std::size_t ctx_idx = 0;
    std::size_t wi = 0;
    std::size_t vi = 0;
    std::size_t xii = 0;
    std::size_t gi = 0;
    PairSceneSpec spec;
    SolvedPairRow result;
  };
  struct PairBothJob
  {
    std::size_t ctx_idx = 0;
    std::size_t xii = 0;
    std::size_t gli = 0;
    std::size_t gri = 0;
    PairSceneSpec spec;
    SolvedPairRow result;
  };
  struct PairContextWork
  {
    ContextId ctx;
    bool adjacent = false;
    double vgap = 0.0;
    std::size_t pair_tensor_idx = 0;
    std::size_t side_tensor_idx = 0;
  };

  std::vector<PairContextWork> pair_contexts;
  forEachContext(ResponseKind::kLayerPair, n_layers, [&](ContextId ctx) {
    const auto lo = std::min(ctx.master, ctx.other);
    const auto hi = std::max(ctx.master, ctx.other);
    const double gap = std::max(st.stack.routing_layers[hi].z0 - st.stack.routing_layers[lo].z1, 1e-4);
    pair_contexts.push_back({ctx, hi == lo + 1, gap, 0, 0});
  });

  // 1. Primary 3D kLayerPair(W, V, |xi|)
  std::vector<PairJob> pair_jobs;
  for (std::size_t pci = 0; pci < pair_contexts.size(); ++pci) {
    const auto& pc = pair_contexts[pci];
    const auto& gm = st.grids[pc.ctx.master];
    const auto& gv = st.grids[pc.ctx.other];
    for (std::size_t wi = 0; wi < gm.pair_widths.size(); ++wi) {
      for (std::size_t vi = 0; vi < gv.pair_widths.size(); ++vi) {
        for (std::size_t xii = 0; xii < st.gaxes.pair_xi_abs.size(); ++xii) {
          const double off
              = ircx::signoff::offsetAbsFromXi(st.gaxes.pair_xi_abs[xii], gm.pair_widths[wi], gv.pair_widths[vi], pc.vgap);
          PairSceneSpec ps;
          ps.base = {pc.ctx.master,
                     pc.ctx.lower,
                     pc.ctx.upper,
                     gm.pair_widths[wi],
                     std::nullopt,
                     std::nullopt,
                     st.options.apply_side_tangent};
          ps.other_idx = pc.ctx.other;
          ps.other_width_um = gv.pair_widths[vi];
          ps.offset_um = off;
          pair_jobs.push_back({pci, wi, vi, xii, ps, {}});
        }
      }
    }
  }
  st.runParallel(pair_jobs.size(), [&](std::size_t i, double& lres, double& lclo) {
    pair_jobs[i].result = solvePairScene(st.stack, pair_jobs[i].spec, st.options.fdm_config);
    lres = std::max(lres, pair_jobs[i].result.achieved_error);
    lclo = std::max(lclo, pair_jobs[i].result.charge_closure_error);
  });

  for (std::size_t pci = 0; pci < pair_contexts.size(); ++pci) {
    auto& pc = pair_contexts[pci];
    const auto& gm = st.grids[pc.ctx.master];
    const auto& gv = st.grids[pc.ctx.other];
    auto tbl = st.lib.makeTensor(ResponseKind::kLayerPair, pc.ctx, {gm.pair_widths, gv.pair_widths, st.gaxes.pair_xi_abs});
    tbl.payload.resize(tbl.expectedValues(st.lib.axes));
    pc.pair_tensor_idx = st.lib.tensors.size();
    st.lib.tensors.push_back(std::move(tbl));
  }
  for (const auto& pj : pair_jobs) {
    const auto& pc = pair_contexts[pj.ctx_idx];
    const auto& gv = st.grids[pc.ctx.other];
    const std::size_t nxi = st.gaxes.pair_xi_abs.size();
    const std::size_t idx = ((pj.wi * gv.pair_widths.size() + pj.vi) * nxi + pj.xii) * 4;
    auto& pay = st.lib.tensors[pc.pair_tensor_idx].payload;
    const auto& b = pj.result.base;
    const auto& f = pj.result.with_finite;
    pay[idx + 0] = static_cast<float>(std::max(0.0, pj.result.c_finite));
    pay[idx + 1] = static_cast<float>(b.c_ref - f.c_ref);
    pay[idx + 2] = static_cast<float>(pc.ctx.lower == ContextId::kSubstrate ? 0.0 : (b.c_below - f.c_below));
    pay[idx + 3] = static_cast<float>(pc.ctx.upper == ContextId::kOpen ? 0.0 : (b.c_above - f.c_above));
  }

  // 2. Single-side lateral shielding kLayerPairSide(W, V, xi_signed, g_s) for adjacent pairs
  std::vector<PairSideJob> pair_side_jobs;
  for (std::size_t pci = 0; pci < pair_contexts.size(); ++pci) {
    const auto& pc = pair_contexts[pci];
    if (!pc.adjacent) continue;
    const auto& gm = st.grids[pc.ctx.master];
    const auto& gv = st.grids[pc.ctx.other];
    const double wn_nom = st.stack.routing_layers[pc.ctx.master].nominal_width;
    for (std::size_t wi = 0; wi < gm.pair_side_widths.size(); ++wi) {
      for (std::size_t vi = 0; vi < gv.pair_side_widths.size(); ++vi) {
        for (std::size_t xii = 0; xii < st.gaxes.pair_xi_signed.size(); ++xii) {
          const double xi_s = st.gaxes.pair_xi_signed[xii];
          const double off_abs
              = ircx::signoff::offsetAbsFromXi(std::abs(xi_s), gm.pair_side_widths[wi], gv.pair_side_widths[vi], pc.vgap);
          const double off = (xi_s < 0.0) ? -off_abs : off_abs;
          for (std::size_t gi = 0; gi < gm.pair_side_gaps.size(); ++gi) {
            PairSceneSpec ps;
            ps.base = {pc.ctx.master,
                       pc.ctx.lower,
                       pc.ctx.upper,
                       gm.pair_side_widths[wi],
                       ircx::signoff::LateralNeighbor{wn_nom, gm.pair_side_gaps[gi]},
                       std::nullopt,
                       st.options.apply_side_tangent};
            ps.other_idx = pc.ctx.other;
            ps.other_width_um = gv.pair_side_widths[vi];
            ps.offset_um = off;
            pair_side_jobs.push_back({pci, wi, vi, xii, gi, ps, {}});
          }
        }
      }
    }
  }
  st.runParallel(pair_side_jobs.size(), [&](std::size_t i, double& lres, double& lclo) {
    pair_side_jobs[i].result = solvePairScene(st.stack, pair_side_jobs[i].spec, st.options.fdm_config);
    lres = std::max(lres, pair_side_jobs[i].result.achieved_error);
    lclo = std::max(lclo, pair_side_jobs[i].result.charge_closure_error);
  });

  for (std::size_t pci = 0; pci < pair_contexts.size(); ++pci) {
    auto& pc = pair_contexts[pci];
    if (!pc.adjacent) continue;
    const auto& gm = st.grids[pc.ctx.master];
    const auto& gv = st.grids[pc.ctx.other];
    auto tbl = st.lib.makeTensor(ResponseKind::kLayerPairSide, pc.ctx,
                                 {gm.pair_side_widths, gv.pair_side_widths, st.gaxes.pair_xi_signed, gm.pair_side_gaps});
    tbl.payload.resize(tbl.expectedValues(st.lib.axes));
    pc.side_tensor_idx = st.lib.tensors.size();
    st.lib.tensors.push_back(std::move(tbl));
  }
  for (const auto& psj : pair_side_jobs) {
    const auto& pc = pair_contexts[psj.ctx_idx];
    const auto& gm = st.grids[pc.ctx.master];
    const auto& gv = st.grids[pc.ctx.other];
    const double w = gm.pair_side_widths[psj.wi];
    const double v = gv.pair_side_widths[psj.vi];
    const double xi_abs = std::abs(st.gaxes.pair_xi_signed[psj.xii]);
    std::array<double, 4> p0{};
    const std::array<double, 3> p0_coord{w, v, xi_abs};
    ircx::signoff::evaluateTensor(st.lib, st.lib.tensors[pc.pair_tensor_idx], p0_coord, p0);

    const double cf0 = std::max(0.0, p0[0]);
    const double rf = (cf0 > 1e-12) ? std::clamp(psj.result.c_finite / cf0, 0.0, 1.0) : 1.0;
    const auto& b = psj.result.base;
    const auto& f = psj.result.with_finite;
    const double d_ref = b.c_ref - f.c_ref;
    const double d_below = (pc.ctx.lower == ContextId::kSubstrate) ? 0.0 : (b.c_below - f.c_below);
    const double d_above = (pc.ctx.upper == ContextId::kOpen) ? 0.0 : (b.c_above - f.c_above);
    const double d_lat = b.c_left - f.c_left;

    const std::size_t nxi = st.gaxes.pair_xi_signed.size();
    const std::size_t ng = gm.pair_side_gaps.size();
    const std::size_t idx = (((psj.wi * gv.pair_side_widths.size() + psj.vi) * nxi + psj.xii) * ng + psj.gi) * 5;
    auto& pay = st.lib.tensors[pc.side_tensor_idx].payload;
    pay[idx + 0] = static_cast<float>(rf);
    pay[idx + 1] = static_cast<float>(d_ref - p0[1]);
    pay[idx + 2] = static_cast<float>(d_below - p0[2]);
    pay[idx + 3] = static_cast<float>(d_above - p0[3]);
    pay[idx + 4] = static_cast<float>(d_lat);
  }

  // 3. Two-sided shielding joint interaction kLayerPairInteraction(|xi|, g_L, g_R) for adjacent pairs
  std::vector<PairBothJob> pair_both_jobs;
  for (std::size_t pci = 0; pci < pair_contexts.size(); ++pci) {
    const auto& pc = pair_contexts[pci];
    if (!pc.adjacent) continue;
    const auto& gm = st.grids[pc.ctx.master];
    const double w_nom = st.stack.routing_layers[pc.ctx.master].nominal_width;
    const double v_nom = st.stack.routing_layers[pc.ctx.other].nominal_width;
    for (std::size_t xii = 0; xii < st.gaxes.pair_both_xi_abs.size(); ++xii) {
      const double off = ircx::signoff::offsetAbsFromXi(st.gaxes.pair_both_xi_abs[xii], w_nom, v_nom, pc.vgap);
      for (std::size_t gli = 0; gli < gm.pair_both_gaps.size(); ++gli) {
        for (std::size_t gri = 0; gri < gm.pair_both_gaps.size(); ++gri) {
          if (xii == 0 && gri < gli) continue;
          PairSceneSpec ps;
          ps.base = {pc.ctx.master,
                     pc.ctx.lower,
                     pc.ctx.upper,
                     w_nom,
                     ircx::signoff::LateralNeighbor{w_nom, gm.pair_both_gaps[gli]},
                     ircx::signoff::LateralNeighbor{w_nom, gm.pair_both_gaps[gri]},
                     st.options.apply_side_tangent};
          ps.other_idx = pc.ctx.other;
          ps.other_width_um = v_nom;
          ps.offset_um = off;
          pair_both_jobs.push_back({pci, xii, gli, gri, ps, {}});
        }
      }
    }
  }
  st.runParallel(pair_both_jobs.size(), [&](std::size_t i, double& lres, double& lclo) {
    pair_both_jobs[i].result = solvePairScene(st.stack, pair_both_jobs[i].spec, st.options.fdm_config);
    lres = std::max(lres, pair_both_jobs[i].result.achieved_error);
    lclo = std::max(lclo, pair_both_jobs[i].result.charge_closure_error);
  });

  std::vector<std::size_t> both_tensor_idx(pair_contexts.size(), 0);
  for (std::size_t pci = 0; pci < pair_contexts.size(); ++pci) {
    const auto& pc = pair_contexts[pci];
    if (!pc.adjacent) continue;
    const auto& gm = st.grids[pc.ctx.master];
    auto tbl = st.lib.makeTensor(ResponseKind::kLayerPairInteraction, pc.ctx,
                                 {st.gaxes.pair_both_xi_abs, gm.pair_both_gaps, gm.pair_both_gaps});
    tbl.payload.resize(tbl.expectedValues(st.lib.axes));
    both_tensor_idx[pci] = st.lib.tensors.size();
    st.lib.tensors.push_back(std::move(tbl));
  }
  for (const auto& pbj : pair_both_jobs) {
    const auto& pc = pair_contexts[pbj.ctx_idx];
    const auto& gm = st.grids[pc.ctx.master];
    const double w_nom = st.stack.routing_layers[pc.ctx.master].nominal_width;
    const double v_nom = st.stack.routing_layers[pc.ctx.other].nominal_width;
    const double xi_abs = st.gaxes.pair_both_xi_abs[pbj.xii];
    const double gl = gm.pair_both_gaps[pbj.gli];
    const double gr = gm.pair_both_gaps[pbj.gri];

    std::array<double, 4> p0{};
    const std::array<double, 3> p0_c{w_nom, v_nom, xi_abs};
    ircx::signoff::evaluateTensor(st.lib, st.lib.tensors[pc.pair_tensor_idx], p0_c, p0);

    std::array<double, 5> sl{}, sr{};
    const std::array<double, 4> sl_c{w_nom, v_nom, +xi_abs, gl};
    const std::array<double, 4> sr_c{w_nom, v_nom, -xi_abs, gr};
    ircx::signoff::evaluateTensor(st.lib, st.lib.tensors[pc.side_tensor_idx], sl_c, sl);
    ircx::signoff::evaluateTensor(st.lib, st.lib.tensors[pc.side_tensor_idx], sr_c, sr);

    const double cf0 = std::max(0.0, p0[0]);
    const double rf_prod = std::clamp(sl[0], 0.0, 1.0) * std::clamp(sr[0], 0.0, 1.0);
    const double rf_actual = (cf0 > 1e-12) ? std::clamp(pbj.result.c_finite / cf0, 0.0, 1.0) : rf_prod;
    const auto& b = pbj.result.base;
    const auto& f = pbj.result.with_finite;
    const float r_j = static_cast<float>(rf_actual - rf_prod);
    const float d_ref_j = static_cast<float>((b.c_ref - f.c_ref) - (p0[1] + sl[1] + sr[1]));
    const float d_below_j = static_cast<float>(
        pc.ctx.lower == ContextId::kSubstrate ? 0.0 : ((b.c_below - f.c_below) - (p0[2] + sl[2] + sr[2])));
    const float d_above_j
        = static_cast<float>(pc.ctx.upper == ContextId::kOpen ? 0.0 : ((b.c_above - f.c_above) - (p0[3] + sl[3] + sr[3])));
    const float d_lat_l_j = static_cast<float>((b.c_left - f.c_left) - sl[4]);
    const float d_lat_r_j = static_cast<float>((b.c_right - f.c_right) - sr[4]);

    const std::size_t ng = gm.pair_both_gaps.size();
    auto& pay = st.lib.tensors[both_tensor_idx[pbj.ctx_idx]].payload;
    auto write6 = [&](std::size_t idx, float jl, float jr) {
      pay[idx + 0] = r_j;
      pay[idx + 1] = d_ref_j;
      pay[idx + 2] = d_below_j;
      pay[idx + 3] = d_above_j;
      pay[idx + 4] = jl;
      pay[idx + 5] = jr;
    };
    const std::size_t idx_fwd = ((pbj.xii * ng + pbj.gli) * ng + pbj.gri) * 6;
    write6(idx_fwd, d_lat_l_j, d_lat_r_j);
    if (pbj.xii == 0 && pbj.gli != pbj.gri) {
      const std::size_t idx_mir = ((pbj.xii * ng + pbj.gri) * ng + pbj.gli) * 6;
      write6(idx_mir, d_lat_r_j, d_lat_l_j);
    }
  }

  if (report != nullptr) {
    report->pair_contexts = pair_contexts.size();
    report->pair_solves = pair_jobs.size();
    report->pair_side_solves = pair_side_jobs.size();
    report->pair_both_solves = pair_both_jobs.size();
  }
}

// =========================================================================
// Stage C: Single-screen kTransmission & two-screen kTransmissionInteraction
// =========================================================================
void buildTransmissionStage(BuilderState& st, CharacterizationReport* report)
{
  const std::size_t n_layers = st.stack.routing_layers.size();
  if (n_layers < 3) return;

  struct TransmissionJob
  {
    std::size_t tbl_idx = 0;
    std::size_t flat_idx = 0;
    std::uint16_t layer_a = 0;
    std::uint16_t layer_b = 0;
    std::uint16_t screen1 = 0;
    std::uint16_t screen2 = ContextId::kNone;
    double cov1 = 0.0;
    double cov2 = 0.0;
    double alignment = 0.5;
    double pitch_over_h = 1.5;
    double value = 1.0;
  };

  std::vector<TransmissionJob> tra_jobs;
  std::size_t tra_ctx_count = 0;
  forEachContext(ResponseKind::kTransmission, n_layers, [&](ContextId ctx) {
    auto tbl = st.lib.makeTensor(ResponseKind::kTransmission, ctx, {st.gaxes.transmission_cov, st.gaxes.pitch_over_h});
    const std::size_t nc = st.gaxes.transmission_cov.size();
    const std::size_t np = st.gaxes.pitch_over_h.size();
    tbl.payload.assign(nc * np, 1.0f);
    const std::size_t tidx = st.lib.tensors.size();
    for (std::size_t ci = 0; ci < nc; ++ci) {
      const double cov = st.gaxes.transmission_cov[ci];
      for (std::size_t pi = 0; pi < np; ++pi) {
        const std::size_t flat = ci * np + pi;
        if (cov <= 0.0) {
          tbl.payload[flat] = 1.0f;
        } else if (cov >= 1.0) {
          tbl.payload[flat] = 0.0f;
        } else {
          tra_jobs.push_back({tidx, flat, ctx.master, ctx.other, ctx.screen1, ContextId::kNone, cov, 0.0, 0.5,
                              st.gaxes.pitch_over_h[pi], 1.0});
        }
      }
    }
    st.lib.tensors.push_back(std::move(tbl));
    ++tra_ctx_count;
  });
  st.runParallel(tra_jobs.size(), [&](std::size_t i, double& lres, double& lclo) {
    auto& tj = tra_jobs[i];
    tj.value = solveTransmissionFactor(st.stack, tj.layer_a, tj.layer_b, tj.screen1, tj.cov1, tj.screen2, 0.0, 0.5,
                                       tj.pitch_over_h, st.options.fdm_config, &lres, &lclo);
  });
  for (const auto& tj : tra_jobs) {
    st.lib.tensors[tj.tbl_idx].payload[tj.flat_idx] = static_cast<float>(tj.value);
  }

  st.lib.buildIndices();

  std::vector<TransmissionJob> tra2_jobs;
  const double mid_pitch_h = st.gaxes.pitch_over_h[st.gaxes.pitch_over_h.size() / 2];
  forEachContext(ResponseKind::kTransmissionInteraction, n_layers, [&](ContextId ctx) {
    auto tbl = st.lib.makeTensor(ResponseKind::kTransmissionInteraction, ctx,
                                 {st.gaxes.two_screen_cov, st.gaxes.two_screen_cov, st.gaxes.two_screen_align});
    const std::size_t nc = st.gaxes.two_screen_cov.size();
    const std::size_t na = st.gaxes.two_screen_align.size();
    tbl.payload.assign(nc * nc * na, 1.0f);
    const std::size_t tidx = st.lib.tensors.size();
    for (std::size_t c1i = 0; c1i < nc; ++c1i) {
      const double c1 = st.gaxes.two_screen_cov[c1i];
      for (std::size_t c2i = 0; c2i < nc; ++c2i) {
        const double c2 = st.gaxes.two_screen_cov[c2i];
        for (std::size_t ai = 0; ai < na; ++ai) {
          const std::size_t flat = (c1i * nc + c2i) * na + ai;
          if (c1 <= 0.0 || c2 <= 0.0) {
            tbl.payload[flat] = 1.0f;
          } else {
            tra2_jobs.push_back({tidx, flat, ctx.master, ctx.other, ctx.screen1, ctx.screen2, c1, c2,
                                 st.gaxes.two_screen_align[ai], mid_pitch_h, 1.0});
          }
        }
      }
    }
    st.lib.tensors.push_back(std::move(tbl));
    ++tra_ctx_count;
  });
  st.runParallel(tra2_jobs.size(), [&](std::size_t i, double& lres, double& lclo) {
    auto& tj = tra2_jobs[i];
    tj.value = solveTransmissionFactor(st.stack, tj.layer_a, tj.layer_b, tj.screen1, tj.cov1, tj.screen2, tj.cov2,
                                       tj.alignment, tj.pitch_over_h, st.options.fdm_config, &lres, &lclo);
  });
  for (const auto& tj : tra2_jobs) {
    const double t1
        = ircx::signoff::evaluateTransmission(st.lib, tj.layer_a, tj.layer_b, tj.screen1, tj.cov1, tj.pitch_over_h);
    const double t2
        = ircx::signoff::evaluateTransmission(st.lib, tj.layer_a, tj.layer_b, tj.screen2, tj.cov2, tj.pitch_over_h);
    const double prod = t1 * t2;
    const double ratio = (prod > 1e-6) ? std::clamp(tj.value / prod, 0.0, 4.0) : 1.0;
    st.lib.tensors[tj.tbl_idx].payload[tj.flat_idx] = static_cast<float>(ratio);
  }

  if (report != nullptr) {
    report->transmission_contexts = tra_ctx_count;
    report->transmission_solves = tra_jobs.size() + tra2_jobs.size();
  }
}

}  // namespace

ircx::signoff::CapLibrary CapLibraryBuilder::build(const itf::Technology& process, const CapLibraryBuildOptions& options,
                                                   CharacterizationReport* report)
{
  const FieldStack stack = FieldStackAdapter::build(process, /*layer_map=*/nullptr);
  return buildFromStack(stack, options, report);
}

ircx::signoff::CapLibrary CapLibraryBuilder::buildFromStack(const FieldStack& stack, const CapLibraryBuildOptions& options,
                                                            CharacterizationReport* report)
{
  using Clock = std::chrono::steady_clock;
  const auto t0 = Clock::now();

  if (stack.capacitance_issue)
    throw std::runtime_error("CapLibraryBuilder: " + *stack.capacitance_issue);
  if (stack.routing_layers.empty()) {
    throw std::runtime_error("CapLibraryBuilder: process stack contains no routing layers");
  }
  if (!(options.lateral_window_um > 0.0) || options.num_threads < 1) {
    throw std::invalid_argument("CapLibraryBuilder: invalid window or thread count");
  }
  ircx::signoff::CapLibrary lib;
  lib.header.lateral_window_um = options.lateral_window_um;
  lib.header.half_node_scale = stack.geometry_scale;
  lib.header.background_er = stack.background_er;
  lib.header.process_fingerprint = FieldStackAdapter::processFingerprint(stack);
  lib.header.sampling_preset = presetTag(options.preset);
  lib.header.solver_info = "sfs::fdm::FDM2DSolver";

  const std::size_t n_layers = stack.routing_layers.size();
  lib.layers.reserve(n_layers);

  BuilderState st{stack, options, lib, buildGlobalPairAndScreenAxes(options.preset),
                  std::vector<LayerSamplingGrid>(n_layers)};

  for (std::size_t m = 0; m < n_layers; ++m) {
    const FieldLayer& fl = stack.routing_layers[m];
    lib.layers.push_back({fl.process_name, fl.wmin, fl.smin, fl.nominal_width, fl.z0, fl.z1, fl.side_tangent});
    st.grids[m] = buildLayerSamplingGrid(fl, options.lateral_window_um, options.preset);
  }

  if (report != nullptr) *report = CharacterizationReport{};
  buildBaseStage(st, report);
  buildPairStage(st, report);
  buildTransmissionStage(st, report);

  lib.validate();
  lib.buildIndices();

  if (report != nullptr) {
    report->max_residual = st.max_res;
    report->max_charge_closure = st.max_closure;
    report->wall_seconds = std::chrono::duration<double>(Clock::now() - t0).count();
  }
  return lib;
}

}  // namespace ircx::field_solver::signoff
