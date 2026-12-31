// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include <omp.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <numeric>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "ExactEgr.hpp"

namespace {

using namespace irt;

void check(bool cond, const char* msg)
{
  if (!cond) {
    std::fprintf(stderr, "TEST FAILED: %s\n", msg);
    std::abort();
  }
}

bool isTreeGraph(int32_t nv, const std::vector<std::pair<int32_t, int32_t>>& edges)
{
  if (nv <= 0 || static_cast<int32_t>(edges.size()) != nv - 1) {
    return false;
  }
  std::vector<int32_t> parent(static_cast<size_t>(nv));
  std::iota(parent.begin(), parent.end(), 0);
  auto find = [&](int32_t x) {
    while (parent[x] != x) {
      x = parent[x] = parent[parent[x]];
    }
    return x;
  };
  for (const auto& [u, v] : edges) {
    const int32_t ru = find(u), rv = find(v);
    if (ru == rv) {
      return false;
    }
    parent[rv] = ru;
  }
  const int32_t r0 = find(0);
  for (int32_t i = 1; i < nv; ++i) {
    if (find(i) != r0) {
      return false;
    }
  }
  return true;
}

void assertValidTree(const ExactEgrNetRouteView& v, int32_t num_all_layers, bool check_expanded_via_tree = false)
{
  if (v.status == ExactEgrNetStatus::kExcluded) {
    return;
  }
  if (v.status == ExactEgrNetStatus::kCoincident) {
    check(v.num_edges == 0 && v.num_vertices >= 1, "coincident net must have >= 1 vertex and 0 edges");
    for (const auto& p : v.pins) {
      check(p.vertex_idx >= 0 && p.vertex_idx < v.num_vertices && p.access_layer == v.vertices[p.vertex_idx].layer, "invalid coincident pin attachment");
    }
    return;
  }
  check(v.status == ExactEgrNetStatus::kRouted && v.num_vertices >= 1 && v.num_edges == v.num_vertices - 1, "routed net must be a tree (E == V - 1)");
  for (int32_t i = 0; i < v.num_vertices; ++i) {
    check(v.vertices[i].layer >= 0 && v.vertices[i].layer < num_all_layers, "vertex layer OOB");
  }
  std::vector<std::pair<int32_t, int32_t>> native_edges;
  native_edges.reserve(static_cast<size_t>(v.num_edges));
  for (int32_t e = 0; e < v.num_edges; ++e) {
    const auto& ed = v.edges[e];
    check(ed.from >= 0 && ed.from < v.num_vertices && ed.to >= 0 && ed.to < v.num_vertices && ed.from != ed.to, "invalid edge endpoints");
    const auto& a = v.vertices[ed.from];
    const auto& b = v.vertices[ed.to];
    if (ed.kind == 0) {
      check(a.layer == b.layer && ((a.x_dbu == b.x_dbu) != (a.y_dbu == b.y_dbu)), "wire edge must be strictly orthogonal and non-zero");
    } else if (ed.kind == 1) {
      check(a.x_dbu == b.x_dbu && a.y_dbu == b.y_dbu && std::abs(a.layer - b.layer) == 1, "via must connect adjacent layers at same (x,y)");
    } else {
      check(false, "unknown edge kind");
    }
    native_edges.emplace_back(ed.from, ed.to);
  }
  check(isTreeGraph(v.num_vertices, native_edges), "native route must be a connected acyclic tree");
  for (const auto& p : v.pins) {
    check(p.vertex_idx >= 0 && p.vertex_idx < v.num_vertices && p.access_layer == v.vertices[p.vertex_idx].layer && p.physical_layer >= 0
              && p.physical_layer < num_all_layers,
          "invalid pin attachment");
  }
  if (!check_expanded_via_tree) {
    return;
  }

  using Key3 = std::tuple<int32_t, int32_t, int8_t>;
  std::map<Key3, int32_t> coord_to_id;
  auto intern = [&](const Key3& k) -> int32_t { return coord_to_id.emplace(k, static_cast<int32_t>(coord_to_id.size())).first->second; };
  for (int32_t i = 0; i < v.num_vertices; ++i) {
    const Key3 k{v.vertices[i].x_dbu, v.vertices[i].y_dbu, v.vertices[i].layer};
    check(!coord_to_id.count(k), "native vertices must have unique (x, y, layer)");
    intern(k);
  }
  std::set<std::pair<int32_t, int32_t>> expanded_edges;
  auto addEdge = [&](int32_t a, int32_t b) {
    check(a != b, "expanded coordinate self-loop edge");
    expanded_edges.insert(a < b ? std::make_pair(a, b) : std::make_pair(b, a));
  };
  for (int32_t i = 0; i < v.num_edges; ++i) {
    const auto& a = v.vertices[v.edges[i].from];
    const auto& b = v.vertices[v.edges[i].to];
    addEdge(intern({a.x_dbu, a.y_dbu, a.layer}), intern({b.x_dbu, b.y_dbu, b.layer}));
  }
  for (const auto& p : v.pins) {
    const auto& av = v.vertices[p.vertex_idx];
    for (int32_t l = std::min<int32_t>(p.physical_layer, p.access_layer), hi = std::max<int32_t>(p.physical_layer, p.access_layer); l < hi; ++l) {
      addEdge(intern({av.x_dbu, av.y_dbu, static_cast<int8_t>(l)}), intern({av.x_dbu, av.y_dbu, static_cast<int8_t>(l + 1)}));
    }
  }
  std::vector<std::pair<int32_t, int32_t>> exp_list(expanded_edges.begin(), expanded_edges.end());
  check(isTreeGraph(static_cast<int32_t>(coord_to_id.size()), exp_list), "expanded coordinate graph must be a connected acyclic tree");
}

ExactEgrDesignSpec makeBaseSpec(int32_t die_w, int32_t die_h)
{
  ExactEgrDesignSpec spec;
  spec.micron_dbu = 1000;
  spec.die = {0, 0, die_w, die_h};
  spec.row_height = 1400;
  auto addLayer = [&](const char* name, bool horiz) {
    ExactEgrLayerSpec l;
    l.name = name;
    l.horizontal = horiz;
    l.pitch = 200;
    l.min_width = 100;
    l.spacing = 100;
    l.track_offset = 100;
    const int32_t span = horiz ? die_h : die_w;
    l.track_grids.push_back({horiz, 100, 200, std::max(1, (span - 100) / 200 + 1)});
    spec.layers.push_back(std::move(l));
  };
  addLayer("M1", true);
  addLayer("M2", true);
  addLayer("M3", false);
  addLayer("M4", true);
  addLayer("M5", false);
  return spec;
}

void testIncrementalZeroDriftAndConcurrentTrial()
{
  auto spec = makeBaseSpec(84000, 84000);
  std::mt19937 rng(12345);
  std::uniform_int_distribution<int32_t> coord_dist(500, 83500);
  const int32_t init_nets = 200;
  for (int32_t i = 0; i < init_nets; ++i) {
    ExactEgrNetSpec ns;
    ns.net_id = i;
    ns.name = "n" + std::to_string(i);
    for (int32_t p = 0; p < 2 + (i % 5); ++p) {
      ns.pins.push_back({"p" + std::to_string(i) + "_" + std::to_string(p), coord_dist(rng), coord_dist(rng), 0, p == 0});
    }
    spec.nets.push_back(std::move(ns));
  }

  ExactEgrConfig cfg;
  cfg.num_threads = 4;
  auto session = ExactEgrSession::fromSpec(spec, cfg);
  session->buildInitial();
  check(session->verifyUsageZeroDrift(), "initial usage zero drift");

  // Concurrent read-only trialRouteNets calls must not mutate grid usage or epoch.
  const auto usage_before = session->usageSnapshot();
  const uint64_t epoch_before = session->currentEpoch();
  std::vector<ExactEgrNetUpdate> trials(1000);
  for (int32_t i = 0; i < 1000; ++i) {
    trials[i] = {i % init_nets,
                 "trial_" + std::to_string(i),
                 false,
                 false,
                 2,
                 -1,
                 -1,
                 0.0f,
                 {{"d", coord_dist(rng), coord_dist(rng), 0, true}, {"s", coord_dist(rng), coord_dist(rng), 0, false}}};
  }
  int32_t trial_ok = 0;
#pragma omp parallel for num_threads(8) reduction(+ : trial_ok)
  for (int32_t i = 0; i < 1000; ++i) {
    auto res = session->trialRouteNets({trials[i]});
    if (res.size() == 1 && (res[0].status == ExactEgrNetStatus::kRouted || res[0].status == ExactEgrNetStatus::kCoincident)) {
      ++trial_ok;
    }
  }
  check(trial_ok == 1000 && session->usageSnapshot() == usage_before && session->currentEpoch() == epoch_before,
        "concurrent trialRouteNets must succeed without mutating usage or epoch");

  // Mixed incremental ECO updates must maintain zero usage drift.
  int32_t next_id = init_nets;
  int32_t fastpath_hits = 0;
  std::vector<int32_t> active_ids(static_cast<size_t>(init_nets));
  std::iota(active_ids.begin(), active_ids.end(), 0);
  const auto& gi = session->gridInfo();
  for (int32_t step = 0; step < 10000; ++step) {
    const int32_t op = step % 5;
    if (op == 0 && !active_ids.empty()) {
      const int32_t nid = active_ids[step % active_ids.size()];
      const auto view = session->getNetRoute(nid);
      if (view.status == ExactEgrNetStatus::kRouted && !view.pins.empty()) {
        ExactEgrNetUpdate upd;
        upd.net_id = nid;
        upd.name = view.name;
        for (const auto& p : view.pins) {
          const int32_t nx = std::clamp(p.x_dbu + ((step & 1) ? 5 : -5), gi.x_edges[p.gx] + 2, gi.x_edges[p.gx + 1] - 2);
          upd.pins.push_back({p.name, nx, p.y_dbu, p.physical_layer, p.is_driver});
        }
        const auto u_snap = session->usageSnapshot();
        const auto st = session->applyChanges({}, {upd});
        fastpath_hits += st.same_gcell_fastpath_hits;
        if (st.same_gcell_fastpath_hits > 0) {
          check(session->usageSnapshot() == u_snap, "same-GCell fast path must not mutate usage");
        }
      }
    } else if (op == 1 && !active_ids.empty()) {
      const int32_t nid = active_ids[step % active_ids.size()];
      session->applyChanges({}, {{nid,
                                  "n" + std::to_string(nid),
                                  false,
                                  false,
                                  2,
                                  -1,
                                  -1,
                                  0.0f,
                                  {{"d", coord_dist(rng), coord_dist(rng), 0, true},
                                   {"s1", coord_dist(rng), coord_dist(rng), 0, false},
                                   {"s2", coord_dist(rng), coord_dist(rng), 0, false}}}});
    } else if (op == 2) {
      const int32_t nid = active_ids[step % active_ids.size()];
      const int32_t new_id = next_id++;
      const int32_t bx = coord_dist(rng), by = coord_dist(rng);
      std::vector<ExactEgrCellDelta> cds{{new_id, false, {}, 0, true, {bx, by, bx + 400, by + 1400}, 1}};
      session->applyChanges(
          {},
          {{nid, "n" + std::to_string(nid), false, false, 2, -1, -1, 0.0f, {{"d", coord_dist(rng), coord_dist(rng), 0, true}, {"buf:A", bx, by, 0, false}}},
           {new_id,
            "n" + std::to_string(new_id),
            false,
            false,
            2,
            -1,
            -1,
            0.0f,
            {{"buf:Y", bx + 100, by, 0, true}, {"s", coord_dist(rng), coord_dist(rng), 0, false}}}},
          &cds);
      active_ids.push_back(new_id);
    } else if (op == 3 && active_ids.size() > 150) {
      session->applyChanges({active_ids.back()}, {});
      active_ids.pop_back();
    } else {
      std::vector<ExactEgrNetUpdate> batch;
      for (int32_t b = 0; b < 4 && !active_ids.empty(); ++b) {
        const int32_t nid = active_ids[(step + b * 7) % active_ids.size()];
        batch.push_back({nid,
                         "n" + std::to_string(nid),
                         false,
                         false,
                         2,
                         -1,
                         -1,
                         0.0f,
                         {{"d", coord_dist(rng), coord_dist(rng), 0, true}, {"s", coord_dist(rng), coord_dist(rng), 0, false}}});
      }
      session->applyChanges({}, batch);
    }
  }
  int64_t max_diff = -1;
  int32_t neg_edges = -1;
  check(fastpath_hits > 500 && session->verifyUsageZeroDrift(&max_diff, &neg_edges) && max_diff == 0 && neg_edges == 0,
        "10k ECO stream must hit fastpath and maintain zero usage drift");
  for (int32_t nid : active_ids) {
    assertValidTree(session->getNetRoute(nid), 5);
  }
  std::printf("[PASS] testIncrementalZeroDriftAndConcurrentTrial (fastpath_hits=%d)\n", fastpath_hits);
}

void testDeterminismAndFullFlowStress()
{
  // Multi-thread determinism across normal nets, partial preroutes, macro OBS, RRR, and ECO updates.
  auto spec = makeBaseSpec(56000, 56000);
  std::mt19937 rng(777);
  std::uniform_int_distribution<int32_t> cd(1500, 54500);
  for (int32_t l = 1; l <= 4; ++l) {
    spec.static_obstacles.push_back({l, 22400, 22400, 30800, 30800, ExactEgrObstacleClass::kMacroObs});
  }
  for (int32_t i = 0; i < 15; ++i) {
    ExactEgrNetSpec ns;
    ns.net_id = i;
    ns.name = "pdet_" + std::to_string(i);
    ns.has_fixed_preroute = true;
    const int32_t y = 4000 + i * 3200;
    ns.pins = {{"d", 4000, y, 0, true, false, false, {{0, 3900, y - 100, 4100, y + 100}}},
               {"f1", 32000, y, 1, false, false, false, {{1, 31900, y - 100, 32100, y + 100}}},
               {"e1", 5000, std::min(54000, y + 6000), 0, false},
               {"e2", 34000, std::max(2000, y - 6000), 0, false}};
    ns.fixed_vias = {{4000, y, 0, 1, {3950, y - 50, 4050, y + 50}, {3950, y - 50, 4050, y + 50}, true}};
    ns.fixed_metal_rects = {{1, 3950, y - 50, 32050, y + 50}};
    spec.static_obstacles.push_back({1, 3950, y - 50, 32050, y + 50, ExactEgrObstacleClass::kPreroute});
    spec.nets.push_back(std::move(ns));
  }
  for (int32_t i = 15; i < 400; ++i) {
    ExactEgrNetSpec ns;
    ns.net_id = i;
    ns.name = "det_" + std::to_string(i);
    for (int32_t p = 0; p < 2 + (i % 5); ++p) {
      ns.pins.push_back({"p" + std::to_string(p), cd(rng), cd(rng), 0, p == 0});
    }
    spec.nets.push_back(std::move(ns));
  }
  std::vector<ExactEgrNetUpdate> big_batch;
  for (int32_t i = 0; i < 100; ++i) {
    const int32_t nid = 20 + i * 3;
    big_batch.push_back({nid,
                         "det_" + std::to_string(nid),
                         false,
                         false,
                         2,
                         -1,
                         -1,
                         0.0f,
                         {{"d", cd(rng), cd(rng), 0, true}, {"s1", cd(rng), cd(rng), 0, false}, {"s2", cd(rng), cd(rng), 0, false}}});
  }
  auto run = [&](int32_t threads) {
    ExactEgrConfig cfg;
    cfg.num_threads = threads;
    cfg.parallel_min_nets = 16;
    auto s = ExactEgrSession::fromSpec(spec, cfg);
    auto sum = s->buildInitial();
    s->applyChanges({16, 17, 19}, big_batch);
    return std::make_pair(std::move(s), sum);
  };
  auto [s1, sum1] = run(1);
  auto [s8, sum8] = run(8);
  auto [s16, sum16] = run(16);

  check(sum1.partial_preroute_nets == 15 && sum1.partial_fixed_tree_wl_um == sum16.partial_fixed_tree_wl_um && sum1.partial_gap_wl_um == sum16.partial_gap_wl_um
            && sum1.partial_fixed_tree_vias == sum16.partial_fixed_tree_vias && sum1.partial_gap_vias == sum16.partial_gap_vias,
        "1 vs 16 threads partial preroute summary must be bit-identical");
  check(s1->usageSnapshot() == s8->usageSnapshot() && s1->usageSnapshot() == s16->usageSnapshot(), "1 vs 8 vs 16 threads usage must be bit-identical");
  for (int32_t i = 0; i < s1->numNets(); ++i) {
    const auto v1 = s1->getNetRoute(i);
    const auto v16 = s16->getNetRoute(i);
    if (i < 15) {
      assertValidTree(v1, 5, /*check_expanded_via_tree=*/true);
    }
    check(v1.status == v16.status && v1.num_vertices == v16.num_vertices && v1.num_edges == v16.num_edges, "1 vs 16 threads route size mismatch");
    for (int32_t k = 0; k < v1.num_vertices; ++k) {
      check(v1.vertices[k].x_dbu == v16.vertices[k].x_dbu && v1.vertices[k].y_dbu == v16.vertices[k].y_dbu && v1.vertices[k].layer == v16.vertices[k].layer,
            "1 vs 16 threads vertex mismatch");
    }
    for (int32_t k = 0; k < v1.num_edges; ++k) {
      check(v1.edges[k].from == v16.edges[k].from && v1.edges[k].to == v16.edges[k].to && v1.edges[k].kind == v16.edges[k].kind,
            "1 vs 16 threads edge mismatch");
    }
  }
  s1->repairLocalOverflow({0, 0, 56000, 56000}, 64);
  check(s1->verifyUsageZeroDrift() && s16->verifyUsageZeroDrift(), "determinism & repair must have zero drift");

  // High-fanout 50k-pin net stress test.
  auto giant_spec = makeBaseSpec(700000, 700000);
  ExactEgrNetSpec giant;
  giant.net_id = 0;
  giant.name = "giant_50k";
  giant.pins.reserve(50000);
  std::mt19937 grng(42);
  std::uniform_int_distribution<int32_t> gd(1000, 699000);
  for (int32_t i = 0; i < 50000; ++i) {
    giant.pins.push_back({"g" + std::to_string(i), gd(grng), gd(grng), 0, i == 0});
  }
  giant_spec.nets.push_back(std::move(giant));
  ExactEgrConfig gcfg;
  gcfg.num_threads = 4;
  gcfg.max_routable_signal_fanout = 0;  // Disable default 4096 cap to stress-test L1-MST giant-net routing.
  auto gs = ExactEgrSession::fromSpec(giant_spec, gcfg);
  const double t0 = omp_get_wtime();
  const auto gsum = gs->buildInitial();
  const double ms = (omp_get_wtime() - t0) * 1000.0;
  check(gsum.routed_nets == 1 && gsum.giant_signal_nets == 1 && ms < 10000.0 && gs->verifyUsageZeroDrift(), "50k giant net must route quickly with zero drift");
  assertValidTree(gs->getNetRoute(0), 5);
  std::printf("[PASS] testDeterminismAndFullFlowStress (50k routed in %.1f ms)\n", ms);
}

void testIncrementalChecksumOverflowJournalAndSameGCellRefit()
{
  // Incremental checksum, overflow, rollback journal, and same-GCell refit test:
  // 1. O(1) usageChecksum() and totalOverflowTracks() stay exact vs queryCongestion()
  //    across buildInitial, cell blockage deltas, incremental upserts, repairLocalOverflow,
  //    and restoreNetRoutes.
  // 2. dirtyNetIds(prev_epoch) matches exact mutated nets via epoch_dirty_log.
  // 3. Same-GCell fast path refits cross-GCell trunk/leaf vertices to moved pin coordinates
  //    with zero usage drift.
  // 4. repairLocalOverflow(..., &pre_repair_routes) captures collateral routes so restoreNetRoutes
  //    reverts usageSnapshot() & usageChecksum() bit-for-bit.
  auto spec = makeBaseSpec(48000, 48000);
  // Create dense horizontal crossings in the center band to force nonzero overflow.
  for (int32_t i = 0; i < 64; ++i) {
    ExactEgrNetSpec ns;
    ns.net_id = i;
    ns.name = "ov_" + std::to_string(i);
    const int32_t y = 16000 + (i % 4) * 300;
    ns.pins.push_back({"d", 4000 + (i % 3) * 100, y, 0, true});
    ns.pins.push_back({"s", 42000 - (i % 3) * 100, y, 0, false});
    spec.nets.push_back(std::move(ns));
  }
  ExactEgrConfig cfg;
  cfg.num_threads = 4;
  cfg.reroute_rounds = 1;
  auto s = ExactEgrSession::fromSpec(spec, cfg);
  s->buildInitial();

  auto checkOverflowExact = [&](const char* tag) {
    const double fast_ov = s->totalOverflowTracks();
    const auto cong = s->queryCongestion(nullptr);
    check(std::abs(fast_ov - cong.total_overflow_tracks) <= 1e-9,
          (std::string("O(1) totalOverflowTracks mismatch at ") + tag).c_str());
  };
  checkOverflowExact("initial");

  // Same-GCell refit check: move both pins vertically within the same GCell and
  // verify vertices actually update to the new snapped Y coordinate with zero usage change.
  const auto& gi = s->gridInfo();
  const auto v0 = s->getNetRoute(0);
  check(v0.status == ExactEgrNetStatus::kRouted && v0.pins.size() == 2 && v0.num_vertices > 0,
        "net 0 must be routed");
  const int32_t gy0 = v0.pins[0].gy;
  const int32_t new_y = std::clamp(v0.pins[0].y_dbu + 400, gi.y_edges[gy0] + 4, gi.y_edges[gy0 + 1] - 4);
  if (new_y != v0.pins[0].y_dbu) {
    const uint64_t ep_before = s->currentEpoch();
    const uint64_t chk_before = s->usageChecksum();
    const auto u_before = s->usageSnapshot();
    ExactEgrNetUpdate upd;
    upd.net_id = 0;
    upd.name = v0.name;
    upd.pins.push_back({v0.pins[0].name, v0.pins[0].x_dbu, new_y, v0.pins[0].physical_layer, true});
    upd.pins.push_back({v0.pins[1].name, v0.pins[1].x_dbu, new_y, v0.pins[1].physical_layer, false});
    const auto st = s->applyChanges({}, {upd});
    check(st.same_gcell_fastpath_hits == 1, "same-GCell pin shift must hit fast path");
    check(s->usageSnapshot() == u_before && s->usageChecksum() == chk_before,
          "same-GCell refit must preserve exact usage & checksum");
    const auto v1 = s->getNetRoute(0);
    bool saw_new_y = false;
    for (int32_t k = 0; k < v1.num_vertices; ++k) {
      if (v1.vertices[k].y_dbu == new_y) saw_new_y = true;
    }
    check(saw_new_y, "same-GCell refit must update fitted trunk vertex Y to moved pin Y");
    const auto dirty = s->dirtyNetIds(ep_before);
    check(dirty.size() == 1 && dirty[0] == 0, "epoch_dirty_log dirtyNetIds must return {0}");
  }

  // Cell-blockage delta must keep O(1) totalOverflowTracks exact.
  const std::vector<ExactEgrCellDelta> cdeltas = {
      {1, false, {}, 0, true, {8000, 14000, 36000, 22000}, 4}};
  s->applyChanges({}, {}, &cdeltas);
  checkOverflowExact("after_cell_blockage");

  // RepairLocalOverflow pre-repair journal + exact rollback.
  const uint64_t chk_pre_rep = s->usageChecksum();
  const auto u_pre_rep = s->usageSnapshot();
  const double ov_pre_rep = s->totalOverflowTracks();
  const uint64_t ep_pre_rep = s->currentEpoch();
  std::vector<ExactEgrNetRoute> pre_routes;
  const auto rep_st = s->repairLocalOverflow({0, 0, 48000, 48000}, 16, &pre_routes);
  checkOverflowExact("after_repair");
  check(static_cast<int32_t>(pre_routes.size()) == rep_st.rerouted_nets,
        "pre_repair_routes_out must record every repaired net");
  if (rep_st.rerouted_nets > 0) {
    const auto rep_dirty = s->dirtyNetIds(ep_pre_rep);
    check(static_cast<int32_t>(rep_dirty.size()) == rep_st.rerouted_nets,
          "epoch_dirty_log must record every repaired net");
    check(s->restoreNetRoutes(pre_routes, {}), "restoreNetRoutes on pre_repair_routes must succeed");
    check(s->usageSnapshot() == u_pre_rep && s->usageChecksum() == chk_pre_rep,
          "restoring pre_repair_routes must revert usage & checksum bit-for-bit");
    check(std::abs(s->totalOverflowTracks() - ov_pre_rep) <= 1e-9,
          "restoring pre_repair_routes must revert O(1) overflow bit-for-bit");
  }
  check(s->verifyUsageZeroDrift(), "final session must have zero usage drift");
  std::printf("[PASS] testIncrementalChecksumOverflowJournalAndSameGCellRefit\n");
}

void testMaxRoutableSignalFanoutExclusionAndPostSplitRouting()
{
  // Verify default max_routable_signal_fanout (4096):
  // 1. Signal nets with <= 4096 pins are bit-identical whether a >4096 broadcast net is present or absent.
  // 2. A >4096 non-clock signal net is excluded during buildInitial (status=kExcluded, zero overflow/usage).
  // 3. Once split into <=32-pin subnets via applyChanges, 100% of resulting subnets route cleanly in 3D.
  auto base_spec = makeBaseSpec(80000, 80000);
  for (int32_t i = 0; i < 16; ++i) {
    ExactEgrNetSpec ns;
    ns.net_id = i;
    ns.name = "normal_" + std::to_string(i);
    const int32_t y = 4000 + i * 4000;
    ns.pins = {
        {"d_" + std::to_string(i), 4000, y, 0, true},
        {"s1_" + std::to_string(i), 36000, y, 0, false},
        {"s2_" + std::to_string(i), 72000, y + 1200, 0, false},
    };
    base_spec.nets.push_back(std::move(ns));
  }

  auto with_mega_spec = base_spec;
  ExactEgrNetSpec mega;
  mega.net_id = 16;
  mega.name = "mega_broadcast_5000";
  mega.pins.reserve(5000);
  std::mt19937 rng(777);
  std::uniform_int_distribution<int32_t> xd(2000, 78000);
  std::uniform_int_distribution<int32_t> yd(2000, 78000);
  for (int32_t i = 0; i < 5000; ++i) {
    mega.pins.push_back({"mp_" + std::to_string(i), xd(rng), yd(rng), 0, i == 0});
  }
  with_mega_spec.nets.push_back(std::move(mega));

  ExactEgrConfig cfg;
  cfg.num_threads = 2;
  check(cfg.max_routable_signal_fanout == 4096, "default max_routable_signal_fanout must be 4096");

  auto s_base = ExactEgrSession::fromSpec(base_spec, cfg);
  const auto sum_base = s_base->buildInitial();
  auto s_mega = ExactEgrSession::fromSpec(with_mega_spec, cfg);
  const auto sum_mega = s_mega->buildInitial();

  check(sum_mega.routed_nets == sum_base.routed_nets, "mega net must not be routed");
  check(sum_mega.excluded_nets == sum_base.excluded_nets + 1, "mega net must be counted as excluded");
  check(s_mega->getNetRoute(16).status == ExactEgrNetStatus::kExcluded, "mega net status must be kExcluded");
  check(s_mega->usageChecksum() == s_base->usageChecksum(), "excluded mega net must contribute zero grid demand");
  check(s_mega->usageSnapshot() == s_base->usageSnapshot(), "normal nets must remain bit-identical");
  check(std::abs(s_mega->totalOverflowTracks() - s_base->totalOverflowTracks()) <= 1e-9,
        "excluded mega net must contribute zero overflow");
  check(s_mega->verifyUsageZeroDrift(), "excluded mega net session must have zero drift");

  // Trial-routing a >4096 signal net must also return kExcluded without mutating usage.
  ExactEgrNetUpdate mega_upd;
  mega_upd.net_id = 16;
  mega_upd.name = "mega_broadcast_5000";
  mega_upd.pins.reserve(4100);
  for (int32_t i = 0; i < 4100; ++i) {
    mega_upd.pins.push_back({"tp_" + std::to_string(i), xd(rng), yd(rng), 0, i == 0});
  }
  const auto trial_res = s_mega->trialRouteNets({mega_upd});
  check(trial_res.size() == 1 && trial_res[0].status == ExactEgrNetStatus::kExcluded,
        "trialRouteNets on >4096 signal net must return kExcluded");

  // Simulate high-fanout synthesis splitting the mega net into 4 subnets of <=32 pins each.
  std::vector<ExactEgrNetUpdate> split_upserts;
  for (int32_t s = 0; s < 4; ++s) {
    ExactEgrNetUpdate sub;
    sub.net_id = (s == 0) ? 16 : (16 + s);
    sub.name = (s == 0) ? "mega_broadcast_5000" : ("mega_sub_" + std::to_string(s));
    sub.pins.reserve(16);
    for (int32_t k = 0; k < 16; ++k) {
      sub.pins.push_back({"sp_" + std::to_string(s) + "_" + std::to_string(k),
                          6000 + s * 16000 + k * 600, 8000 + k * 3600, 0, k == 0});
    }
    split_upserts.push_back(std::move(sub));
  }
  const auto app = s_mega->applyChanges({}, split_upserts);
  check(app.upserted_nets == 4, "all 4 post-split subnets must be upserted");
  for (int32_t s = 0; s < 4; ++s) {
    const int32_t nid = 16 + s;
    const auto view = s_mega->getNetRoute(nid);
    check(view.status == ExactEgrNetStatus::kRouted && view.num_edges > 0,
          "every post-split <=32-pin subnet must route cleanly in 3D");
  }
  check(s_mega->verifyUsageZeroDrift(), "post-split routing must maintain zero usage drift");
  std::printf("[PASS] testMaxRoutableSignalFanoutExclusionAndPostSplitRouting\n");
}

void test3DPinLocalTreeAndJogFlow()
{
  auto spec = makeBaseSpec(14000, 14000);
  // Use vertical M2 and horizontal M3 for the active pair.
  for (int layer : {1, 2}) {
    spec.layers[layer].horizontal = spec.layers[layer].track_grids.front().horizontal = layer == 2;
  }
  auto addNet = [&](const char* name, std::vector<ExactEgrPinSpec> pins) {
    auto& net = spec.nets.emplace_back();
    net.net_id = static_cast<int32_t>(spec.nets.size()) - 1;
    net.name = name;
    net.pins = std::move(pins);
  };
  addNet("local", {{"driver", 500, 6100, 1, true}, {"bend", 500, 7100, 2}, {"sink", 1500, 7100, 2}});
  addNet("bus", {{"driver", 1000, 1000, 2, true}, {"anchor", 1000, 1000, 2}, {"tap", 1800, 1100, 2}, {"sink", 6400, 1000, 2}});
  addNet("jog", {{"driver", 9400, 600, 1, true}, {"tap", 9800, 1000, 1}, {"anchor", 9400, 600, 1}, {"sink", 9400, 4000, 1}});
  auto& tap = spec.nets[1].pins[2];
  tap.has_access_box = true;
  tap.access_box = {1700, 980, 1900, 1220};

  ExactEgrConfig cfg;
  cfg.top_routing_layer = "M3";
  cfg.max_bottom_layer_wrong_way_pitches = 2;
  auto session = ExactEgrSession::fromSpec(spec, cfg);
  const auto summary = session->buildInitial();
  check(session->gridInfo().top_active_layer == 2 && summary.single_gcell_nets == 1, "expected one local net and M3 as the top layer");

  auto validate = [&spec](const ExactEgrNetRouteView& route) {
    check(route.status == ExactEgrNetStatus::kRouted, "expected a routed net");
    check(route.pins.size() == spec.nets.at(route.net_id).pins.size(), "every input pin must appear in the tree");
    assertValidTree(route, 5, true);
    for (int i = 0; i < route.num_vertices; ++i) {
      check(route.vertices[i].layer >= 1 && route.vertices[i].layer <= 2, "route escaped the active layer pair");
    }
    for (const auto& pin : route.pins) {
      const auto& v = route.vertices[pin.vertex_idx];
      check(v.x_dbu == pin.x_dbu && v.y_dbu == pin.y_dbu, "pin must attach at the fitted coordinates");
    }
  };
  auto hasWire = [](const ExactEgrNetRouteView& route, int layer, int xl, int yl, int xh, int yh) {
    for (int i = 0; i < route.num_edges; ++i) {
      const auto& edge = route.edges[i];
      const auto& a = route.vertices[edge.from];
      const auto& b = route.vertices[edge.to];
      if (edge.kind == 0 && a.layer == layer && std::min(a.x_dbu, b.x_dbu) == xl && std::max(a.x_dbu, b.x_dbu) == xh && std::min(a.y_dbu, b.y_dbu) == yl
          && std::max(a.y_dbu, b.y_dbu) == yh) {
        return true;
      }
    }
    return false;
  };

  const auto local = session->getNetRoute(0);
  validate(local);
  check(local.num_edges == 3 && hasWire(local, 1, 500, 6100, 500, 7100) && hasWire(local, 2, 500, 7100, 1500, 7100),
        "single-GCell tree must join its preferred-direction legs with one via");
  const auto bus = session->getNetRoute(1);
  validate(bus);
  check(bus.pins[2].x_dbu == 1800 && bus.pins[2].y_dbu == 1000, "tap must align to the trunk inside the access box");
  check(bus.num_edges == 2 && hasWire(bus, 2, 1000, 1000, 1800, 1000) && hasWire(bus, 2, 1800, 1000, 6400, 1000),
        "the copper tap must split the trunk without a stub");
  const auto jog = session->getNetRoute(2);
  validate(jog);
  check(hasWire(jog, 1, 9400, 600, 9400, 1000) && hasWire(jog, 1, 9400, 1000, 9400, 4000), "the projected tap must split the vertical trunk at its junction");
  check(hasWire(jog, 1, 9400, 1000, 9800, 1000), "two-pitch branch should reach the vertical trunk on M2");
  const auto usage = session->usageSnapshot();

  auto disabled = cfg;
  disabled.max_bottom_layer_wrong_way_pitches = 0;
  auto preferred = ExactEgrSession::fromSpec(spec, disabled);
  preferred->buildInitial();
  const auto lifted = preferred->getNetRoute(2);
  validate(lifted);
  check(hasWire(lifted, 2, 9400, 1000, 9800, 1000) && preferred->usageSnapshot() == usage, "disabling jogs must lift the branch without changing demand");

  // Move the tap one DBU past the pitch limit while keeping its GCell.
  auto& net = spec.nets[2];
  net.pins[1].x_dbu = 9801;
  ExactEgrNetUpdate update;
  update.net_id = net.net_id;
  update.name = net.name;
  update.pins = net.pins;
  const auto stats = session->applyChanges({}, {update});
  check(stats.same_gcell_fastpath_hits == 1 && session->usageSnapshot() == usage && session->verifyUsageZeroDrift(), "local refit changed grid demand");
  auto fresh = ExactEgrSession::fromSpec(spec, cfg);
  fresh->buildInitial();
  const auto refit = session->getNetRoute(2);
  const auto expected = fresh->getNetRoute(2);
  validate(refit);
  validate(expected);
  check(hasWire(refit, 2, 9400, 1000, 9801, 1000), "over-limit branch must move to M3");
  check(fresh->usageSnapshot() == usage && refit.num_vertices == expected.num_vertices && refit.num_edges == expected.num_edges
            && refit.pins.size() == expected.pins.size(),
        "refit and fresh routing disagree on demand or tree size");
  for (int i = 0; i < refit.num_vertices; ++i) {
    const auto& a = refit.vertices[i];
    const auto& b = expected.vertices[i];
    check(std::tie(a.x_dbu, a.y_dbu, a.layer) == std::tie(b.x_dbu, b.y_dbu, b.layer), "refit vertex differs from fresh routing");
  }
  for (int i = 0; i < refit.num_edges; ++i) {
    const auto& a = refit.edges[i];
    const auto& b = expected.edges[i];
    check(std::tie(a.from, a.to, a.kind) == std::tie(b.from, b.to, b.kind), "refit edge differs from fresh routing");
  }
  for (size_t i = 0; i < refit.pins.size(); ++i) {
    check(refit.pins[i].vertex_idx == expected.pins[i].vertex_idx, "refit pin attachment differs from fresh routing");
  }
  std::printf("[PASS] test3DPinLocalTreeAndJogFlow\n");
}

void testUtilizationSamplingFlow()
{
  const auto spec = makeBaseSpec(28000, 28000);
  ExactEgrConfig cfg;
  cfg.global_supply_scale = .5;
  auto session = ExactEgrSession::fromSpec(spec, cfg);
  session->buildInitial();
  auto sample = [](const ExactEgrUtilizationSampler& sampler) { return sampler.sampleSegment(1, 2000, 6000, 22000, 6000); };
  auto empty = [](ieda::routing::Utilization u) { return u.same == 0 && u.below == 0 && u.above == 0; };
  check(empty(sample(session->makeUtilizationSampler())), "supply derating must leave an empty chip unoccupied");

  ExactEgrNetUpdate wire;
  wire.net_id = 0;
  wire.name = "signal";
  wire.min_layer = wire.max_layer = 1;
  wire.pins = {{"driver", 2000, 6000, 0, true}, {"sink", 22000, 6000, 0}};
  session->applyChanges({}, {wire});
  const auto sampler = session->makeUtilizationSampler();
  const auto occupied = sample(sampler);
  check(occupied.same > 0 && occupied.below == 0, "committed wire must occupy the bottom active layer");
  check(empty(sample(session->makeUtilizationSampler(0))), "excluding the only net must remove all signal demand");

  // Cross the occupied row and compare the piecewise integral with the segment average.
  double length = 0, filled = 0, integral = 0;
  sampler.visitSegment(1, 6000, 0, 6000, 28000, [&](double um, auto u) {
    check(um > 0, "each visited interval must have positive length");
    length += um;
    if (u.same > 0) {
      filled += um;
    }
    integral += um * u.same;
  });
  check(std::abs(length - 28) < 1e-12 && filled > 0 && filled < length, "traversal must cover both empty and occupied cells");
  const auto mean = sampler.sampleSegment(1, 6000, 0, 6000, 28000);
  check(std::abs(integral - length * mean.same) < 1e-12, "piecewise utilization must conserve the segment integral");

  session->applyChanges({0}, {});
  try {
    (void) sample(sampler);
    check(false, "a sampler must expire when grid demand changes");
  } catch (const std::logic_error&) {
  }
  check(empty(sample(session->makeUtilizationSampler())) && session->verifyUsageZeroDrift(), "removing the wire must restore an empty grid");
  std::printf("[PASS] testUtilizationSamplingFlow\n");
}

}  // namespace

int main()
{
  testIncrementalZeroDriftAndConcurrentTrial();
  testDeterminismAndFullFlowStress();
  testIncrementalChecksumOverflowJournalAndSameGCellRefit();
  testMaxRoutableSignalFanoutExclusionAndPostSplitRouting();
  test3DPinLocalTreeAndJogFlow();
  testUtilizationSamplingFlow();
  std::printf("ALL ExactEgr C++ UNIT TESTS PASSED!\n");
  return 0;
}
