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
#include <algorithm>
#include <cassert>
#include <cmath>
#include <iostream>
#include <limits>
#include <numeric>

#include "FastEgr.hpp"

using namespace irt;

namespace {

void near(double a, double b, double eps = 1e-5)
{
  if (!std::isfinite(a) || !std::isfinite(b) || std::abs(a - b) > eps) {
    std::cerr << "expected " << b << ", got " << a << "\n";
    std::abort();
  }
}

template <class Fn>
void expectThrow(Fn&& fn)
{
  bool threw = false;
  try {
    fn();
  } catch (const std::invalid_argument&) {
    threw = true;
  }
  assert(threw);
}

FastEgrInitConfig config(int n = 5)
{
  FastEgrInitConfig c;
  c.grid_spec = {true, 0, 0, n * 10., n * 10., n, n};
  c.num_threads = 3;
  return c;
}

const std::vector<FastEgrStaticLayerSpec> layers{{true, 5, 0}, {false, 5, 0}};

struct Input
{
  std::vector<float> x, y;
  std::vector<int> u, v, net;
  int real = -1;
  std::vector<int> ignored;

  FastEgrResult run(FastEgrSession& s, FastEgrRefreshConfig cfg = {})
  {
    FastEgrExternalSteinerInput t{
        x.data(), y.data(), int(x.size()), u.data(), v.data(), net.data(), int(u.size()), real < 0 ? int(x.size()) : real, ignored.data(), int(ignored.size())};
    return s.refresh(nullptr, nullptr, 0, &t, cfg);
  }
};

void routingAndInflation()
{
  // Directional track clearance expansion with min_width.
  FastEgrInitConfig ic = config(1);
  ic.grid_spec.xh = ic.grid_spec.yh = 10;
  auto base_s = FastEgrSession::initSynthetic(ic, {{true, 1.0, 0.5, 0.0}, {false, 1.0, 0.5, 0.0}}, {{0, 0, 4, 10, 6, false}});
  auto exact_s = FastEgrSession::initSynthetic(ic, {{true, 1.0, 0.5, 0.5}, {false, 1.0, 0.5, 0.5}}, {{0, 0, 4, 10, 6, false}});
  FastEgrRefreshConfig rc;
  rc.num_iters = 0;
  rc.update_history = false;
  near(base_s->refresh(nullptr, nullptr, 0, nullptr, rc).fix_usage_h[0], 2.5);
  near(exact_s->refresh(nullptr, nullptr, 0, nullptr, rc).fix_usage_h[0], 3.5);

  // Macro-blocked L corners detour via soft-Z and remain net-order independent.
  auto bus_session = FastEgrSession::initSynthetic(config(9), layers, {{0, 40, 0, 50, 10, true}, {0, 40, 80, 50, 90, true}});
  Input bus{{5, 85}, {5, 85}, {}, {}, {}};
  for (int i = 0; i < 12; ++i) {
    bus.u.push_back(0);
    bus.v.push_back(1);
    bus.net.push_back(i);
  }
  auto z_cfg = fastEgrRefreshOptions({{"enable_congestion_z", true}, {"return_topology", true}});
  assert(z_cfg.enable_soft_z && z_cfg.resolvedNumIters() == kFastEgrDefaultSoftZIters);
  auto bus_r = bus.run(*bus_session, z_cfg);
  assert(bus_r.soft_z_edge_count == 12 && bus_r.macro_detour_edge_count == 12 && bus_r.z_edge_indices.size() == 12);
  near(bus_r.expected_bends, 24);
  near(bus_r.gr_wirelength, 1920, 1e-3);
  near(bus_r.wire_demand_h[4 * 9], 0);
  near(bus_r.wire_demand_h[4 * 9 + 8], 0);
  std::reverse(bus.net.begin(), bus.net.end());
  assert(bus.run(*bus_session, z_cfg).wire_demand_h == bus_r.wire_demand_h);

  // Congestion-driven soft-Z relieves congested L corners and lowers inflation overflow while conserving wirelength.
  auto s7 = FastEgrSession::initSynthetic(config(7), {{true, 2.5, 0}, {false, 2.5, 0}}, {});
  Input z_in{{5, 65}, {5, 65}, {}, {}, {}};
  for (int i = 0; i < 10; ++i) {
    z_in.u.push_back(0);
    z_in.v.push_back(1);
    z_in.net.push_back(i);
  }
  FastEgrRefreshConfig infl_cfg;
  infl_cfg.num_iters = 4;
  infl_cfg.update_history = false;
  infl_cfg.compute_inflation_map = true;
  auto l_only = z_in.run(*s7, infl_cfg);
  infl_cfg.enable_soft_z = true;
  auto with_z = z_in.run(*s7, infl_cfg);
  assert(with_z.soft_z_edge_count == 10 && with_z.inflation_ovfl_mean < l_only.inflation_ovfl_mean);
  near(with_z.gr_wirelength, l_only.gr_wirelength, 1e-3);
  assert(with_z.wire_demand_h[3 * 7] < l_only.wire_demand_h[3 * 7] - 1.0f);

  // Macro-blocked bins do not emit spurious inflation overflow.
  auto masked = FastEgrSession::initSynthetic(config(), layers, {{1, 10, 10, 20, 20, true}});
  Input crossing{{15, 15}, {12, 18}, {0}, {1}, {0}};
  infl_cfg.enable_soft_z = false;
  infl_cfg.num_iters = 0;
  auto blocked = crossing.run(*masked, infl_cfg);
  near(blocked.inflation_overflow[6], 0);
  near(blocked.overflow_v[6], .6);
}

void netlistAndIncremental()
{
  // Physical masters (PIN/OBS/PG + pin_access) + internal FLUTE + external pin-netlist & Steiner API parity.
  auto init = config(4);
  init.local_route_span_tracks = 2;
  const std::vector<FastEgrStaticLayerSpec> stack{{true, 1, 0}, {false, 1, 0}};
  FastEgrNetlist nl{{5, 15, 25, 35}, {5, 5, 25, 35}, {0, 0, 0, 0}, {0, 0, 0, 0}, {0, 1, 2, 3}, {0, 2, 4}, {1, 0, 1, 1}};
  nl.masters = {{{{0, -1, -1, 1, 1}, {0, 2, -1, 3, 1, false, true}}, {kFastEgrAccessH}}};
  nl.node_master = {0, 0, 0, 0};
  nl.pin_access.assign(4, kFastEgrAccessH);
  auto session = FastEgrSession::initSynthetic(init, stack, {{0, 0, 0, 40, 0.5, false, true}}, nl);
  FastEgrRefreshConfig cfg;
  cfg.compute_inflation_map = cfg.return_topology = true;
  const auto internal = session->refresh(nullptr, nullptr, 0, nullptr, cfg);
  assert(!internal.edge_from.empty() && internal.gr_num_vias >= 0 && internal.mov_usage_h[0] > 0 && internal.fix_usage_h[0] > 0);
  FastEgrExternalPinNetlistInput pins{nl.node_x.data(), nl.node_y.data(), 4, nl.pin_node.data(), 4, nl.offsets.data(), 2, nullptr, 0, nl.node_movable.data()};
  const auto ext_pins = session->refresh(nullptr, nullptr, 0, nullptr, cfg, &pins);
  assert(ext_pins.mov_usage_h == internal.mov_usage_h && ext_pins.wire_demand_h == internal.wire_demand_h && ext_pins.via_demand_h == internal.via_demand_h
         && ext_pins.inflation_overflow == internal.inflation_overflow);
  int u[]{0, 2, -1}, v[]{1, 3, 3}, net[]{0, 1, 3}, skip = 3;
  FastEgrExternalSteinerInput ext_st{pins.pin_x, pins.pin_y, 4, u, v, net, 3, 4, &skip, 1, pins.pin_movable};
  const auto ext_steiner = session->refresh(nullptr, nullptr, 0, &ext_st, cfg);
  assert(ext_steiner.mov_usage_h == internal.mov_usage_h && ext_steiner.wire_demand_h == internal.wire_demand_h
         && ext_steiner.via_demand_h == internal.via_demand_h);

  // High-degree net (> FLUTE cutoff) routes via MST.
  FastEgrNetlist mst_nl;
  for (int i = 0; i < 121; ++i) {
    mst_nl.pin_x.push_back(5 + 10 * (i / 11));
    mst_nl.pin_y.push_back(5 + 10 * (i % 11));
    mst_nl.pin_node.push_back(-1);
  }
  mst_nl.offsets = {0, 121};
  auto mst_r = FastEgrSession::initSynthetic(config(11), layers, {}, mst_nl)->refresh(nullptr, nullptr, 0, nullptr, cfg);
  assert(mst_r.edge_from.size() == 120 && mst_r.total_straight_edges == 120);
  near(mst_r.gr_wirelength, 1200);

  // Incremental warm-start history persistence, isolation, and reset.
  auto inc = FastEgrSession::initSynthetic(config(), layers, {{0, 0, 0, 50, 10, false}});
  Input d{{5, 45, 5, 45}, {5, 45, 45, 5}, {0, 2}, {1, 3}, {1, 9}, 3};
  FastEgrRefreshConfig c;
  c.num_iters = 1;
  auto first = d.run(*inc, c);
  assert(first.history_reset_triggered && first.hard_l_dir[0] == kFastEgrDirVFirst && first.hard_l_dir[1] == kFastEgrDirHFirst);
  FastEgrRefreshConfig probe_cfg;
  probe_cfg.update_history = false;
  Input{{15, 35}, {35, 15}, {0}, {1}, {2}}.run(*inc, probe_cfg);
  d.y[0] += 10;
  c.num_iters = 0;
  auto drift = d.run(*inc, c);
  assert(!drift.history_reset_triggered && drift.hard_l_dir[0] == kFastEgrDirVFirst);
  near(drift.moved_ratio, 0);
  d.y[0] -= 10;
  std::swap(d.x[0], d.x[1]);
  auto moved = d.run(*inc, c);
  assert(moved.history_reset_triggered && moved.hard_l_dir[0] == kFastEgrDirHFirst);
  near(moved.moved_ratio, 2. / 3);
  inc->resetHistory();
  assert(d.run(*inc, c).history_reset_triggered);
}

void edgeCasesAndValidation()
{
  FastEgrGrid g({false, 0.0, 0.0, 81.48, 81.48, 0, 0, 15}, 0.056, 0.056);
  assert(g.xToBin(81.48) == g.nx - 1);
  expectThrow([&] { g.xToBin(std::numeric_limits<double>::quiet_NaN()); });
  expectThrow([&] { (void) fastEgrInitOptions({{"bottom_routing_layer", static_cast<const char*>(nullptr)}}); });
  expectThrow([&] { (void) fastEgrInitOptions({{"local_route_span_tracks", std::string("nan")}}); });
  auto bad_init = config();
  bad_init.local_route_span_tracks = -1;
  expectThrow([&] { (void) FastEgrSession::initSynthetic(bad_init, layers, {}); });
  expectThrow([&] { (void) FastEgrSession::initSynthetic(config(), layers, {{0, 0, 0, std::numeric_limits<double>::infinity(), 10, false}}); });
  auto s = FastEgrSession::initSynthetic(config(3), layers, {}, FastEgrNetlist{{5.f, 25.f}, {5.f, 25.f}, {0.f, 0.f}, {0.f, 0.f}, {0, 1}, {0, 2}});
  FastEgrRefreshConfig bad_cfg;
  bad_cfg.num_iters = -1;
  expectThrow([&] { (void) s->refresh(nullptr, nullptr, 0, nullptr, bad_cfg); });
  Input bad_edge{{5, 25}, {5, 25}, {0}, {5}, {0}};
  expectThrow([&] { (void) bad_edge.run(*s); });
  assert(fastEgrRefreshOptions({}).resolvedNumIters() == kFastEgrDefaultSoftLIters);
  assert(fastEgrRefreshOptions({{"enable_soft_z", true}, {"num_iters", int32_t{2}}}).resolvedNumIters() == 2);
}

}  // namespace

int main()
{
  routingAndInflation();
  netlistAndIncremental();
  edgeCasesAndValidation();
  std::cout << "FastEGR verification passed\n";
}
