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
#include <cassert>
#include <cmath>
#include <future>
#include <iostream>
#include <numeric>

#include "FastEgr.hpp"
#include "flute.h"
using namespace irt;
namespace {
void near(double a, double b, double eps = 1e-5)
{
  if (std::abs(a - b) > eps) {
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
void gridAndSupply()
{
  FastEgrGrid g({true, 100, -40, 160, 0, 3, 2}, 5, 7);
  assert(g.xToBin(119.99) == 0 && g.xToBin(120) == 1 && g.yToBin(-19) == 1 && g.xToBin(-100) == 0);
  std::vector<double> weights{1, 2, 3, 4, 5, 6};
  auto h = g.prefix(true, weights, 2), v = g.prefix(false, weights, 2);
  near(g.cost(true, 110, 145, 1, h), .5 * 2 + 4 + .25 * 6);
  near(g.cost(false, -35, -25, 2, v), 2.5);
  near(g.cost(false, -25, -5, 2, v), .25 * 5 + .75 * 6);
  near(g.cost(true, 50, 99, 1, h), 0);
  FastEgrGrid aligned({false, -2, 8, 30, 34, 0, 0, 3}, 3, 4);
  assert(aligned.x_edges == std::vector<double>({-2, 7, 16, 25, 30}));
  assert(aligned.y_edges == std::vector<double>({8, 20, 32, 34}));
  assert(aligned.xToBin(25) == 3);
  std::vector<FastEgrStaticLayerSpec> l{{true, 5, 2}, {false, 4, 0}, {true, 10, 0}};
  std::vector<FastEgrStaticObsRect> rects{{0, 100, -35, 160, -32}, {0, 100, -35, 160, -32}, {1, 100, -40, 115, -35}, {1, 105, -40, 120, -35}};
  auto r = FastEgrSupplyBuilder::buildFromSynthetic(g, l, rects, 2);
  near(r.raw_capacity_h[0], 6);
  near(r.raw_capacity_v[0], 5);
  near(r.fix_usage_h[0], 1);
  near(r.bottom_avail_ratio[0], .75);
  near(r.fix_usage_v[0], 1.25);
  assert(!r.macro_block_v[0]);
  rects.push_back({1, 100, -23, 120, -22, true});
  rects.push_back({2, 105, -40, 106, -20, true});
  r = FastEgrSupplyBuilder::buildFromSynthetic(g, l, rects);
  near(r.fix_usage_v[0], 5);
  assert(r.macro_block_v[0] && !r.macro_block_h[0]);
  near(r.fix_usage_h[0], 3);
  near(r.bottom_avail_ratio[1], 1);
}
void strippingAndEquilibrium()
{
  auto s = FastEgrSession::initSynthetic(config(), layers, {});
  Input data{{2, 38, 38, 7}, {5, 5, 35, 8}, {0, 0, 0, 0}, {1, 2, 2, 3}, {0, 0, 0, 1}};
  FastEgrRefreshConfig c;
  c.num_iters = 0;
  c.mov_pin_weight = 0;
  auto r = data.run(*s, c);
  assert(r.total_straight_edges == 2 && r.total_diagonal_edges == 2);
  // Independent unstripped reference: rasterize both half-weight Ls plus the straight
  // leg, then cap the entire first net once. Add the other single-bin net separately.
  for (int i = 0; i < 5; ++i) {
    for (int j = 0; j < 5; ++j) {
      auto overlap = [](int bin, float a, float b) { return std::max(0.f, std::min(b, (bin + 1) * 10.f) - std::max(a, bin * 10.f)) / 10; };
      float dx = overlap(i, 2, 38), dy = overlap(j, 5, 35);
      float h = std::min(1.f, dx * ((j == 0) * 2 + (j == 3))) + (i == 0 && j == 0 ? .5f : 0);
      float v = std::min(1.f, dy * ((i == 0) + (i == 3))) + (i == 0 && j == 0 ? .3f : 0);
      near(r.wire_demand_h[i * 5 + j], h);
      near(r.wire_demand_v[i * 5 + j], v);
    }
  }
  Input sym{{5, 45}, {5, 45}, {0, 0, 0, 0, 0}, {1, 1, 1, 1, 1}, {0, 1, 2, 3, 4}};
  c.num_iters = 3;
  auto a = sym.run(*s, c);
  std::reverse(sym.net.begin(), sym.net.end());
  auto b = sym.run(*s, c);
  for (size_t i = 0; i < a.soft_l_prob.size(); ++i) {
    near(a.soft_l_prob[i], .5);
    near(b.soft_l_prob[i], .5);
  }
  for (size_t i = 0; i < 25; ++i) {
    near(a.wire_demand_h[i], b.wire_demand_h[i]);
    near(a.wire_demand_v[i], b.wire_demand_v[i]);
    near(a.overflow_h[i], b.overflow_h[i]);
    near(a.overflow_v[i], b.overflow_v[i]);
  }
  assert(a.num_overflow_nets == 5 && a.h_util_max > 1);
  sym.ignored = {2};
  auto skipped = sym.run(*s, c);
  assert(skipped.hard_l_dir[2] == kFastEgrDirUnknown && skipped.total_diagonal_edges == 4);
  sym.v[1] = 2;
  expectThrow([&] { sym.run(*s, c); });
}
void paddingEdges()
{
  auto s = FastEgrSession::initSynthetic(config(), {{true, 5, 0}}, {});
  assert(s->get_bottom_layer_name().empty() && s->get_top_layer_name().empty());
  assert(s->get_active_h_layers() == 1 && s->get_active_v_layers() == 0);
  FastEgrRefreshConfig cfg;
  cfg.num_iters = 0;
  Input clean{{5, 45}, {5, 45}, {0}, {1}, {0}};
  auto reference = clean.run(*s, cfg);
  assert(reference.v_util_max == 0 && reference.v_util_top1pct == 0);
  for (int net : {0, INT32_MAX}) {
    Input padded{{5, 45, 25}, {5, 45, 25}, {-1, 0, 2, 2, 2}, {2, 1, -1, 0, 1}, {net, net, net, -1, 1}, 3, {1}};
    auto r = padded.run(*s, cfg);
    assert((r.hard_l_dir == std::vector<int8_t>{kFastEgrDirUnknown, reference.hard_l_dir[0], kFastEgrDirUnknown, kFastEgrDirUnknown, kFastEgrDirUnknown}));
    assert((r.soft_l_prob == std::vector<float>{-1, .5f, -1, -1, -1}));
    assert(r.total_diagonal_edges == 1 && r.total_straight_edges == 0 && r.num_overflow_nets == reference.num_overflow_nets);
    assert(r.mov_usage_h == reference.mov_usage_h && r.wire_demand_h == reference.wire_demand_h && r.wire_demand_v == reference.wire_demand_v
           && r.via_demand_h == reference.via_demand_h && r.overflow_h == reference.overflow_h);
  }
  Input pad{{5}, {5}, {-1}, {0}, {INT32_MAX}};
  auto r = pad.run(*s, cfg);
  assert(r.total_diagonal_edges == 0 && r.total_straight_edges == 0 && r.num_overflow_nets == 0);
  for (auto* demand : {&r.mov_usage_h, &r.wire_demand_h, &r.wire_demand_v, &r.via_demand_h}) {
    assert(std::all_of(demand->begin(), demand->end(), [](float d) { return d == 0; }));
  }

  auto reject = [&](int from, int to, int net) {
    pad.u[0] = from;
    pad.v[0] = to;
    pad.net[0] = net;
    expectThrow([&] { pad.run(*s, cfg); });
  };
  reject(-2, -1, 0);
  reject(-1, -2, 0);
  reject(1, -1, 0);
  reject(-1, 1, 0);
  reject(-1, -1, -2);
}
void macroZ()
{
  Input d{{15, 45}, {15, 45}, {0}, {1}, {0}};
  auto c = config(6);
  FastEgrRefreshConfig f;
  f.return_topology = true;
  f.mov_pin_weight = 0;
  auto s = FastEgrSession::initSynthetic(c, layers, {{1, 10, 20, 20, 30, true}, {1, 40, 20, 50, 30, true}});
  auto r = d.run(*s, f);
  assert(r.macro_detour_edge_count == 1 && r.z_edge_indices == std::vector<int>{0} && r.z_seg_edge_idx.size() == 3);
  for (auto* a : {&r.z_seg_x1, &r.z_seg_y1, &r.z_seg_x2, &r.z_seg_y2}) {
    for (float v : *a) {
      assert(v >= 15 && v <= 45);
    }
  }
  near(r.z_seg_x1[0], 15);
  near(r.z_seg_y2[2], 45);
  near(r.wire_demand_v[1 * 6 + 2], 0);
  near(r.wire_demand_v[4 * 6 + 2], 0);
  near(std::accumulate(r.via_demand_h.begin(), r.via_demand_h.end(), 0.), f.via_weight);
  s = FastEgrSession::initSynthetic(c, layers, {{1, 10, 10, 50, 50, true}, {0, 10, 10, 50, 50, true}});
  r = d.run(*s, f);
  assert(r.macro_detour_edge_count == 0 && r.z_edge_indices.empty() && r.num_overflow_nets == 1);
  for (int x = 0; x < 6; ++x) {
    for (int y = 0; y < 6; ++y) {
      if (x < 1 || x > 4 || y < 1 || y > 4) {
        near(r.wire_demand_h[x * 6 + y] + r.wire_demand_v[x * 6 + y], 0);
      }
    }
  }
}
void macroZFarChannel()
{
  // Interior columns 1..48 have stride 3. Only column 48 has vertical capacity.
  auto s = FastEgrSession::initSynthetic(config(50), layers, {{1, 0, 0, 480, 500, true}, {1, 490, 0, 500, 500, true}});
  Input edge{{5, 495}, {5, 495}, {0}, {1}, {0}};
  FastEgrRefreshConfig f;
  f.return_topology = true;
  auto r = edge.run(*s, f);
  assert(r.macro_detour_edge_count == 1 && r.z_seg_edge_idx.size() == 3);
  near(r.z_seg_x1[1], 485);
  near(r.z_seg_x2[1], 485);
  near(r.z_seg_y1[1], 5);
  near(r.z_seg_y2[1], 495);
}
void mixedMacroPdnBlockage()
{
  auto c = config(6);
  std::vector<FastEgrStaticLayerSpec> stack{{false, 2, 0}, {false, 2, 0}};
  std::vector<FastEgrStaticObsRect> rects{{0, 0, 0, 10, 10, false}, {1, 0, 0, 10, 10, false}};
  // Block the vertical leg of each L. Solid OBS covers layer 0, and alternating OBS and PDN stripes fill layer 1.
  for (double x : {10., 40.}) {
    rects.push_back({0, x, 20, x + 10, 30, true});
    for (int stripe = 0; stripe < 4; ++stripe) {
      rects.push_back({1, x + stripe * 2.5, 20, x + (stripe + 1) * 2.5, 30, stripe % 2 == 0});
    }
  }
  auto s = FastEgrSession::initSynthetic(c, stack, rects);
  Input edge{{15, 45}, {15, 45}, {0}, {1}, {0}};
  FastEgrRefreshConfig f;
  f.enable_macro_inbox_z = true;
  auto r = edge.run(*s, f);
  for (int bin : {1 * 6 + 2, 4 * 6 + 2}) {
    near(r.fix_usage_v[bin], r.raw_capacity_v[bin]);
    assert(r.macro_block_v[bin] == 1);
  }
  near(r.fix_usage_v[0], r.raw_capacity_v[0]);
  assert(r.macro_block_v[0] == 0);
  assert(r.macro_detour_edge_count == 1);
}
void historyAndWarmStart()
{
  auto s = FastEgrSession::initSynthetic(config(), layers, {{0, 0, 0, 50, 10, false}});
  Input d{{5, 45, 5, 45}, {5, 45, 45, 5}, {0, 2}, {1, 3}, {INT32_MAX, 9}, 3};
  FastEgrRefreshConfig c;
  c.eta = 1;
  c.num_iters = 1;
  c.mov_pin_weight = 0;
  auto first = d.run(*s, c);
  assert(first.history_reset_triggered && first.hard_l_dir[0] == 1 && first.hard_l_dir[1] == 0);
  std::swap(d.u[0], d.u[1]);
  std::swap(d.v[0], d.v[1]);
  std::swap(d.net[0], d.net[1]);
  d.x.push_back(44);
  d.y.push_back(6);
  d.v[0] = 4;
  c.num_iters = 0;
  auto second = d.run(*s, c);
  near(second.soft_l_prob[0], .5);
  near(second.soft_l_prob[1], .5);
  assert(!second.history_reset_triggered && second.hard_l_dir[0] == 0 && second.hard_l_dir[1] == 1);
  near(second.flip_ratio, 0);
  // A Steiner endpoint can be renumbered independently of both its position and the edge id.
  Input steiner{{5, 45}, {5, 45}, {0}, {1}, {3}, 1};
  FastEgrRefreshConfig biased = c;
  biased.num_iters = 1;
  auto steiner_session = FastEgrSession::initSynthetic(config(), layers, {{0, 0, 0, 50, 10, false}});
  assert(steiner.run(*steiner_session, biased).hard_l_dir[0] == kFastEgrDirVFirst);
  steiner.x.push_back(44);
  steiner.y.push_back(44);
  steiner.v[0] = 2;
  assert(steiner.run(*steiner_session, c).hard_l_dir[0] == kFastEgrDirVFirst);
  steiner.x[2] = 10;
  steiner.y[2] = 12;
  assert(steiner.run(*steiner_session, c).hard_l_dir[0] == kFastEgrDirHFirst);
  d.y[0] += 10;  // One bin of drift retains the previous direction.
  auto drift = d.run(*s, c);
  near(drift.moved_ratio, 0);
  assert(!drift.history_reset_triggered && drift.hard_l_dir[1] == kFastEgrDirVFirst);
  d.y[0] -= 10;
  std::swap(d.x[0], d.x[1]);  // Two of three real pins move four bins.
  auto moved = d.run(*s, c);
  assert(moved.history_reset_triggered && moved.hard_l_dir[1] == 0);
  near(moved.moved_ratio, 2. / 3);
  c.reset_history = true;
  assert(d.run(*s, c).history_reset_triggered);
  c.reset_history = false;
  s->resetHistory();
  assert(d.run(*s, c).history_reset_triggered);
}
void reversedEdgeHysteresis()
{
  for (float shift : {0.f, .25f}) {
    auto s = FastEgrSession::initSynthetic(config(), layers, {});
    // A left-to-right real-pin pair and a right-to-left Steiner pair.
    Input d{{5, 25, 45, 25}, {5, 25, 15, 35}, {0, 2}, {1, 3}, {0, 1}, 2};
    FastEgrRefreshConfig c;
    c.num_iters = 0;  // At p = 0.5 an unmatched edge would choose H-first both times.
    c.reset_history = false;
    auto first = d.run(*s, c);
    // Move only the from endpoints' x coordinates, preserving the first H-first bends.
    for (int u : d.u) {
      d.x[u] += shift;
    }
    d.u.swap(d.v);
    auto second = d.run(*s, c);
    assert(!second.history_reset_triggered && second.flip_ratio == 0.f);
    for (size_t e = 0; e < d.u.size(); ++e) {
      near(second.soft_l_prob[e], .5);
      assert(first.hard_l_dir[e] == kFastEgrDirHFirst);
      assert(second.hard_l_dir[e] == 1 - first.hard_l_dir[e]);
    }
  }
}
void movableAndFlute()
{
  FastEgrNetlist nets{{10, 35, 25}, {10, 35, 15}, {0, 0, 0, 0, 0, 0, 0}, {0, 0, 0, 0, 0, 0, 0}, {0, 1, 0, 1, 2, 0, 0}, {0, 2, 5, 7}};
  auto run = [&](bool horizontal) {
    std::vector<FastEgrStaticLayerSpec> stack{{horizontal, 5, 0}, {!horizontal, 5, 0}, {horizontal, 5, 0}};
    auto s = FastEgrSession::initSynthetic(config(), stack, {{0, 0, 0, 10, 5}, {1, 0, 0, 10, 5}}, nets);
    assert(s->get_bottom_layer_horizontal() == horizontal);
    FastEgrRefreshConfig c;
    c.return_topology = true;
    auto r = s->refresh(nets.node_x.data(), nets.node_y.data(), 3, nullptr, c);
    assert(r.steiner_x.size() >= 7 && r.edge_from.size() >= 3 && r.edge_from.size() == r.hard_l_dir.size());
    assert(std::count(r.edge_net_id.begin(), r.edge_net_id.end(), 0) == 1 && std::count(r.edge_net_id.begin(), r.edge_net_id.end(), 1) >= 2);
    assert(std::count(r.edge_net_id.begin(), r.edge_net_id.end(), 2) == 0);
    const auto& bottom = horizontal ? r.mov_usage_h : r.mov_usage_v;
    const auto& orth = horizontal ? r.mov_usage_v : r.mov_usage_h;
    // Four coincident pins on a bin corner contribute one pin to each neighbor.
    near(bottom[0], 1 - std::exp(-1.25 / 2));  // Half available bottom layer.
    near(bottom[1], 2 * (1 - std::exp(-1.25 / 2)));
    near(orth[0], .10);
    near(orth[1], .10);

    c.mov_pin_weight = 100;
    auto dense = s->refresh(nullptr, nullptr, 0, nullptr, c);
    near((horizontal ? dense.mov_usage_h : dense.mov_usage_v)[0], 1);   // One free bottom track.
    near((horizontal ? dense.mov_usage_v : dense.mov_usage_h)[0], .5);  // Half the free orthogonal tracks.
    c.mov_pin_weight = 0;
    auto disabled = s->refresh(nullptr, nullptr, 0, nullptr, c);
    for (int i = 0; i < 25; ++i) {
      near(disabled.mov_usage_h[i], 0);
      near(disabled.mov_usage_v[i], 0);
    }
    c.mov_pin_weight = 1;
    c.ignore_net_degree = 2;
    c.include_mov_usage_in_solver = false;
    auto second = s->refresh(nullptr, nullptr, 0, nullptr, c);
    assert(second.edge_net_id.size() == 1);
    float expected_h_util_max = 0.0f;
    for (int i = 0; i < 25; ++i) {
      const float no_mov_total = second.fix_usage_h[i] + second.wire_demand_h[i] + second.via_demand_h[i];
      near(second.overflow_h[i], std::max(0.0f, no_mov_total - second.raw_capacity_h[i]));
      if (second.raw_capacity_h[i] > 1e-6f) {
        expected_h_util_max = std::max(expected_h_util_max, no_mov_total / second.raw_capacity_h[i]);
      }
    }
    near(second.h_util_max, expected_h_util_max);
  };
  auto other = std::async(std::launch::async, run, false);
  run(true);
  other.get();
  std::future<void> teardown;
  {
    Flute::LutLease batch;
    std::promise<void> started;
    auto ready = started.get_future();
    teardown = std::async(std::launch::async, [&started] {
      started.set_value();
      Flute::deleteLUT();
    });
    ready.get();
    assert(teardown.wait_for(std::chrono::milliseconds(10)) == std::future_status::timeout);
  }
  teardown.get();
  Flute::deleteLUT();
  run(true);
  Flute::deleteLUT();
}
void externalPinNetlist()
{
  FastEgrNetlist nl{{5, 45, 15, 35, 25}, {5, 45, 25, 15, 35}, {0, 0, 0, 0, 0}, {0, 0, 0, 0, 0}, {2, 0, 1, 4, 3}, {0, 3, 5}};
  auto s = FastEgrSession::initSynthetic(config(), layers, {}, nl);
  FastEgrRefreshConfig c;
  c.compute_inflation_map = c.reset_history = c.return_topology = true;
  auto ref = s->refresh(nullptr, nullptr, 0, nullptr, c);
  FastEgrExternalPinNetlistInput pins{nl.node_x.data(), nl.node_y.data(), 5, nl.pin_node.data(), 5, nl.offsets.data(), 2};
  auto run = [&] { return s->refresh(nullptr, nullptr, 0, nullptr, c, &pins); };
  for (int limit : {100, 0}) {
    c.ignore_net_degree = limit;
    auto r = run();
    assert(r.edge_net_id == ref.edge_net_id && r.mov_usage_h == ref.mov_usage_h && r.wire_demand_h == ref.wire_demand_h && r.wire_demand_v == ref.wire_demand_v
           && r.inflation_overflow == ref.inflation_overflow);
    assert(std::equal(nl.node_x.begin(), nl.node_x.end(), r.steiner_x.begin()));
    assert(s->refresh(nullptr, nullptr, 0, nullptr, c).edge_net_id == ref.edge_net_id);
    near(r.elapsed_ms, r.prep_ms + r.topo_ms + r.solver_ms + r.output_ms);
    assert(r.topo_ms > 0);
  }
  int skip = 1;
  uint8_t movable[]{1, 0, 1, 1, 1};
  pins.ignored_net_ids = &skip;
  pins.num_ignored_nets = 1;
  pins.pin_movable = movable;
  auto r = run();
  assert(!r.edge_net_id.empty() && std::count(r.edge_net_id.begin(), r.edge_net_id.end(), 1) == 0);
  assert(r.mov_usage_h[0] > 0 && r.mov_usage_h[7] > 0);
  for (int i : {24, 16, 13}) {
    near(r.mov_usage_h[i], 0);
  }
  nl.offsets[1] = 6;
  expectThrow(run);
  nl.offsets[1] = 3;
  nl.pin_node[4] = 5;
  expectThrow(run);
  nl.pin_node[4] = 3;
  nl.node_y[1] = NAN;
  expectThrow(run);
}

void isolatedHistory()
{
  auto make = [] { return FastEgrSession::initSynthetic(config(), layers, {{0, 0, 0, 50, 10}}); };
  auto ref = make(), s = make();
  Input edge{{5, 45}, {5, 45}, {0}, {1}, {0}};
  FastEgrRefreshConfig c;
  c.num_iters = 1;
  c.eta = 1;
  auto a = edge.run(*ref, c), b = edge.run(*s, c);
  assert(a.hard_l_dir == b.hard_l_dir && b.hard_l_dir[0] == kFastEgrDirVFirst);
  Input probe{{15, 35, 25}, {35, 15, 25}, {0}, {1}, {2}};
  FastEgrRefreshConfig inflation_cfg;
  inflation_cfg.compute_inflation_map = true;
  inflation_cfg.update_history = false;
  probe.run(*s, inflation_cfg);
  c.num_iters = 0;
  a = edge.run(*ref, c);
  b = edge.run(*s, c);
  assert(a.hard_l_dir == b.hard_l_dir && b.hard_l_dir[0] == kFastEgrDirVFirst && !b.history_reset_triggered);
  near(a.flip_ratio, b.flip_ratio);
  near(a.moved_ratio, b.moved_ratio);
}

void softOutboxAndPinVia()
{
  constexpr int size = 13, center = 6, cross_row = 6, nets = 12;
  auto bus_session = FastEgrSession::initSynthetic(config(size), layers, {{1, 60, 50, 70, 80, true}});
  Input bus{{65, 65, 65, 65}, {5, 105, 15, 115}, {}, {}, {}};
  for (int i = 0; i < nets; ++i) {
    bus.u.push_back(i % 3 == 0 ? 2 : 0);
    bus.v.push_back(bus.u.back() + 1);
    bus.net.push_back(i);
  }
  FastEgrRefreshConfig c;
  c.enable_macro_outbox_u = c.return_topology = true;
  c.update_history = false;
  c.outbox_u_max_channels = 1;
  c.outbox_u_tau = 2;
  auto narrow = bus.run(*bus_session, c);
  c.outbox_u_max_channels = 6;
  c.num_iters = 0;
  auto initial = bus.run(*bus_session, c);
  double partition = 0;
  for (int d = 1; d <= 6; ++d) {
    partition += 2 * std::exp(-2. * c.outbox_detour_len_penalty * d / c.outbox_u_tau);
  }
  for (int x = 0; x < size; ++x) {
    if (x != center) {
      near(initial.wire_demand_v[x * size + cross_row], nets * std::exp(-2. * c.outbox_detour_len_penalty * std::abs(x - center) / c.outbox_u_tau) / partition);
    }
  }
  c.num_iters = 3;
  auto soft = bus.run(*bus_session, c);
  assert(soft.outbox_detour_edge_count == nets && soft.z_edge_indices.size() == nets);
  double crossing = 0, horizontal_length = 0;
  int used = 0;
  for (int x = 0; x < size; ++x) {
    double w = soft.wire_demand_v[x * size + cross_row];
    crossing += w;
    horizontal_length += 2 * std::abs(x - center) * w;
    used += w > 1e-5;
  }
  near(soft.wire_demand_v[center * size + cross_row], 0);
  near(crossing, nets);
  assert(used == 12);
  auto peak = [](const auto& v) { return *std::max_element(v.begin(), v.end()); };
  assert(peak(soft.wire_demand_v) < peak(narrow.wire_demand_v));
  near(std::accumulate(soft.wire_demand_v.begin(), soft.wire_demand_v.end(), 0.), 10 * nets, 1e-4);
  near(std::accumulate(soft.wire_demand_h.begin(), soft.wire_demand_h.end(), 0.), horizontal_length, 1e-4);
  near(soft.gr_num_vias, nets);
  std::reverse(bus.net.begin(), bus.net.end());
  auto reversed = bus.run(*bus_session, c);
  for (int i = 0; i < size * size; ++i) {
    near(soft.wire_demand_h[i], reversed.wire_demand_h[i]);
    near(soft.wire_demand_v[i], reversed.wire_demand_v[i]);
    near(soft.via_demand_h[i], reversed.via_demand_h[i]);
  }
  for (int x = 0; x < size; ++x) {
    double vias = 0;
    for (int y = 0; y < size; ++y) {
      vias += reversed.via_demand_h[x * size + y];
    }
    near(vias, c.via_weight * reversed.wire_demand_v[x * size + cross_row]);
  }

  // A blocked diagonal receives its first outbox distribution after the inbox-Z search.
  auto diagonal_session = FastEgrSession::initSynthetic(config(), layers, {{1, 10, 20, 30, 30, true}});
  Input blocked{{15, 25}, {5, 45}, {0}, {1}, {0}};
  c.num_iters = 1;
  c.eta = 0;
  auto diagonal = blocked.run(*diagonal_session, c);
  near(diagonal.gr_num_vias, 1);
  assert(diagonal.outbox_detour_edge_count == 1);
  int representative = diagonal_session->get_grid().xToBin(diagonal.z_seg_x1.at(1));
  for (int x : {0, 3, 4}) {
    float flow = diagonal.wire_demand_v[x * 5 + 2];
    assert(flow > 0 && flow <= diagonal.wire_demand_v[representative * 5 + 2]);
  }

  // Pin-via calibration increases post-solver via demand and inflation_overflow without perturbing solver probabilities.
  Input edge{{5, 45}, {5, 45}, {0}, {1}, {0}};
  edge.x.resize(11, 45);
  edge.y.resize(11, 5);
  for (bool bottom_h : {true, false}) {
    auto layer_pair = layers;
    if (!bottom_h) {
      std::reverse(layer_pair.begin(), layer_pair.end());
    }
    auto s = FastEgrSession::initSynthetic(config(), layer_pair, {});
    FastEgrRefreshConfig cfg;
    cfg.num_iters = 1;
    cfg.eta = 1;
    cfg.compute_inflation_map = true;
    cfg.include_mov_usage_in_solver = cfg.update_history = false;
    auto legacy = edge.run(*s, cfg);
    cfg.pin_via_bottom_coeff = 2;
    cfg.pin_via_orth_coeff = 1.6f;
    for (float weight : {.25f, 0.f}) {
      cfg.via_weight = weight;
      auto result = edge.run(*s, cfg);
      near(result.soft_l_prob[0], .5);
      near(result.gr_num_vias, legacy.gr_num_vias);
      for (int i = 0; i < 25; ++i) {
        float pins = (i == 0 || i == 24) ? 1 : (i == 20 ? 9 : 0);
        float half_bends = (i == 4 || i == 20) ? .25f : 0;
        near(result.via_demand_h[i], (bottom_h ? 2.f : 1.6f) * std::sqrt(pins + half_bends));
        near(result.via_demand_v[i], (bottom_h ? 1.6f : 2.f) * std::sqrt(pins + half_bends));
      }
      if (weight == .25f) {
        assert(result.inflation_overflow[20] > legacy.inflation_overflow[20]);
      }
    }
  }
  auto one_axis = FastEgrSession::initSynthetic(config(), {{true, 5, 0}}, {});
  c.pin_via_orth_coeff = 1.6f;
  c.via_weight = .25f;
  auto fallback = edge.run(*one_axis, c);
  near(fallback.gr_num_vias, .5);
  near(std::accumulate(fallback.via_demand_h.begin(), fallback.via_demand_h.end(), 0.), .5 * c.via_weight);
  near(std::accumulate(fallback.via_demand_v.begin(), fallback.via_demand_v.end(), 0.), 0);
}

void inflationMaps()
{
  FastEgrRefreshConfig c;
  c.compute_inflation_map = true;
  c.include_mov_usage_in_solver = false;
  c.num_iters = 0;
  auto masked = FastEgrSession::initSynthetic(config(), layers, {{1, 10, 10, 20, 20, true}});
  near(masked->get_bottom_layer_pitch(), 5);
  Input crossing{{15, 15}, {12, 18}, {0}, {1}, {0}};
  c.mask_macro_blocked_overflow = false;
  auto unmasked = crossing.run(*masked, c);
  assert(unmasked.inflation_overflow[6] > 0 && unmasked.num_overflow_nets == 1);
  c.mask_macro_blocked_overflow = true;
  auto blocked = crossing.run(*masked, c);
  near(blocked.inflation_overflow[6], 0);
  assert(blocked.num_overflow_nets == 0 && blocked.est_shorts == 0);
  // With one track reserved, raw H, effective H and pooled H/V have three distinct denominators.
  auto reserved = FastEgrSession::initSynthetic(config(), layers, {{0, 10, 10, 20, 15}});
  Input long_nets{{5, 25}, {15, 15}, {0, 0, 0, 0, 0, 0}, {1, 1, 1, 1, 1, 1}, {0, 1, 2, 3, 4, 5}};
  for (int mode : {0, 1, 2}) {
    c.inflation_congestion_mode = mode;
    near(long_nets.run(*reserved, c).inflation_overflow[6], mode == 0 ? 2.5 : (mode == 1 ? 5. : .75));
  }
  for (int mode : {0, 1, 2}) {
    c.inflation_congestion_mode = mode;
    near(long_nets.run(*masked, c).inflation_overflow[6], 2);
  }
}
void exactClearanceCongestionZAndTrunkSpread()
{
  // Directional exact_track_clearance: pad_perp = spacing + 0.5 * min_width vs spacing / 2.
  FastEgrInitConfig ic = config(1);
  ic.grid_spec.xh = ic.grid_spec.yh = 10;
  std::vector<FastEgrStaticLayerSpec> spec{{true, 1.0, 0.5, 0.5}, {false, 1.0, 0.5, 0.5}};
  auto base_s = FastEgrSession::initSynthetic(ic, spec, {{0, 0, 4, 10, 6, false}});
  ic.exact_track_clearance = true;
  auto exact_s = FastEgrSession::initSynthetic(ic, spec, {{0, 0, 4, 10, 6, false}});
  FastEgrRefreshConfig rc;
  rc.num_iters = 0;
  rc.update_history = false;
  auto r_base = base_s->refresh(nullptr, nullptr, 0, nullptr, rc);
  auto r_ex = exact_s->refresh(nullptr, nullptr, 0, nullptr, rc);
  near(r_base.fix_usage_h[0], 2.5);
  near(r_ex.fix_usage_h[0], 3.5);

  // Congestion-driven monotonic Z-shape shifts demand from congested L corners to interior channels.
  auto s7 = FastEgrSession::initSynthetic(config(7), {{true, 2.5, 0}, {false, 2.5, 0}}, {});
  Input z_in{{5, 65}, {5, 65}, {}, {}, {}};
  for (int i = 0; i < 10; ++i) {
    z_in.u.push_back(0);
    z_in.v.push_back(1);
    z_in.net.push_back(i);
  }
  FastEgrRefreshConfig zc;
  zc.num_iters = 4;
  zc.update_history = false;
  zc.mov_pin_weight = 0;
  zc.compute_inflation_map = true;
  auto l_only = z_in.run(*s7, zc);
  zc.enable_congestion_z = true;
  zc.congestion_z_max_channels = 6;
  zc.congestion_z_tau = 2.0f;
  auto with_z = z_in.run(*s7, zc);
  assert(with_z.congestion_z_edge_count == 10);
  near(with_z.gr_wirelength, l_only.gr_wirelength, 1e-3);
  assert(with_z.wire_demand_h[3 * 7 + 0] < l_only.wire_demand_h[3 * 7 + 0] - 1.0f);
  assert(with_z.inflation_ovfl_mean < l_only.inflation_ovfl_mean);
  double interior_l = 0, interior_z = 0;
  for (int x = 1; x <= 5; ++x) {
    for (int y = 1; y <= 5; ++y) {
      interior_l += l_only.wire_demand_h[x * 7 + y] + l_only.wire_demand_v[x * 7 + y];
      interior_z += with_z.wire_demand_h[x * 7 + y] + with_z.wire_demand_v[x * 7 + y];
    }
  }
  near(interior_l, 0.0);
  assert(interior_z > 5.0);

  // Outbox-U trunk spreading distributes leg-1 demand across lateral rows while preserving wirelength.
  auto sm = FastEgrSession::initSynthetic(config(11), {{true, 2.5, 0}, {false, 2.5, 0}}, {{1, 30, 40, 80, 70, true}});
  Input ub_in{{55, 55}, {5, 95}, {}, {}, {}};
  for (int i = 0; i < 12; ++i) {
    ub_in.u.push_back(0);
    ub_in.v.push_back(1);
    ub_in.net.push_back(i);
  }
  FastEgrRefreshConfig uc;
  uc.num_iters = 4;
  uc.update_history = false;
  uc.mov_pin_weight = 0;
  uc.enable_macro_outbox_u = true;
  uc.outbox_u_max_channels = 4;
  uc.outbox_u_tau = 2.0f;
  auto u_base = ub_in.run(*sm, uc);
  uc.outbox_u_trunk_spread = 3;
  auto u_spread = ub_in.run(*sm, uc);
  assert(u_spread.wire_demand_h[4 * 11 + 0] < u_base.wire_demand_h[4 * 11 + 0] - 1.0f);
  assert(u_spread.wire_demand_h[4 * 11 + 1] > 0.5f && u_spread.wire_demand_h[4 * 11 + 2] > 0.5f);
  near(u_spread.gr_wirelength, u_base.gr_wirelength, 5.0);

  // solver_use_eff_cap penalizes partially blocked bins more strongly than raw capacity.
  auto sp = FastEgrSession::initSynthetic(config(5), {{true, 2.5, 0}, {false, 2.5, 0}}, {{0, 10, 0, 40, 7.5, false}});
  Input ep{{5, 45}, {5, 45}, {}, {}, {}};
  for (int i = 0; i < 4; ++i) {
    ep.u.push_back(0);
    ep.v.push_back(1);
    ep.net.push_back(i);
  }
  FastEgrRefreshConfig ec;
  ec.num_iters = 1;
  ec.tau = 4.0f;
  ec.update_history = false;
  ec.mov_pin_weight = 0;
  auto raw_r = ep.run(*sp, ec);
  ec.solver_use_eff_cap = true;
  auto eff_r = ep.run(*sp, ec);
  assert(eff_r.soft_l_prob[0] < raw_r.soft_l_prob[0]);

  // exempt_endpoint_macro_block allows pins on a macro boundary to exit without self-blockage.
  auto sb = FastEgrSession::initSynthetic(config(5), {{true, 2.5, 0}, {false, 2.5, 0}}, {{1, 10, 20, 40, 40, true}});
  Input mp{{35, 5}, {25, 5}, {0}, {1}, {0}};
  FastEgrRefreshConfig mc;
  mc.num_iters = 0;
  mc.update_history = false;
  mc.mov_pin_weight = 0;
  auto trapped = mp.run(*sb, mc);
  near(trapped.soft_l_prob[0], 1.0);
  mc.exempt_endpoint_macro_block = true;
  auto freed = mp.run(*sb, mc);
  near(freed.soft_l_prob[0], 0.5);
}
void netOverflowExport()
{
  // Directional per-net overflow export (return_net_overflow).
  {
    auto s = FastEgrSession::initSynthetic(config(5), {{true, 5.0, 0}, {false, 5.0, 0}}, {});
    // cap_h = cap_v = 2 tracks per bin.
    // Nets 0..3: horizontal across y=0 (x=5..45) -> H overflow only.
    // Nets 4..7: vertical along x=4 (y=15..45) -> V overflow only.
    // Net 8: isolated short horizontal net at y=4 (x=5..15) -> 0 overflow.
    // Net 9: short 1-bin local horizontal net inside the congested y=0 corridor (x=15..25).
    Input e{{2, 48, 45, 45, 5, 15, 15, 25}, {5, 5, 12, 48, 45, 45, 5, 5}, {}, {}, {}};
    for (int i = 0; i < 4; ++i) {
      e.u.push_back(0);
      e.v.push_back(1);
      e.net.push_back(i);
    }
    for (int i = 4; i < 8; ++i) {
      e.u.push_back(2);
      e.v.push_back(3);
      e.net.push_back(i);
    }
    e.u.push_back(4);
    e.v.push_back(5);
    e.net.push_back(8);
    e.u.push_back(6);
    e.v.push_back(7);
    e.net.push_back(9);
    FastEgrRefreshConfig c;
    c.num_iters = 1;
    c.mov_pin_weight = 0;
    c.update_history = false;
    auto r_off = e.run(*s, c);
    assert(r_off.net_overflow_h.empty() && r_off.net_overflow_v.empty());
    c.return_net_overflow = true;
    auto r_on = e.run(*s, c);
    assert(r_on.net_overflow_h.size() == 10 && r_on.net_overflow_v.size() == 10);
    for (int i = 0; i < 4; ++i) {
      assert(r_on.net_overflow_h[i] > 1.0f && r_on.net_overflow_v[i] == 0.f);
    }
    for (int i = 4; i < 8; ++i) {
      assert(r_on.net_overflow_v[i] > 0.5f && r_on.net_overflow_h[i] == 0.f);
    }
    assert(r_on.net_overflow_h[8] == 0.f && r_on.net_overflow_v[8] == 0.f);
    assert(r_on.net_overflow_h[9] > 0.f && r_on.net_overflow_v[9] == 0.f);

    // Passthrough-only (interior_only=true): short 1-bin net 9 becomes strictly 0, while long nets remain positive.
    c.net_overflow_interior_only = true;
    auto r_int = e.run(*s, c);
    assert(r_int.net_overflow_h[9] == 0.f && r_int.net_overflow_v[9] == 0.f);
    for (int i = 0; i < 4; ++i) {
      assert(r_int.net_overflow_h[i] > 0.f && r_int.net_overflow_h[i] < r_on.net_overflow_h[i]);
    }
    for (int i = 4; i < 8; ++i) {
      assert(r_int.net_overflow_v[i] > 0.f && r_int.net_overflow_v[i] < r_on.net_overflow_v[i]);
    }

    // Span threshold (min_span_bins=4): vertical nets (span=3) drop to 0, horizontal nets (span=4) stay positive.
    c.net_overflow_min_span_bins = 4;
    auto r_span = e.run(*s, c);
    for (int i = 0; i < 4; ++i) {
      assert(r_span.net_overflow_h[i] > 0.f);
    }
    for (int i = 4; i < 8; ++i) {
      assert(r_span.net_overflow_v[i] == 0.f);
    }
  }

  // Sparse net-ID compaction scatters net_overflow_h/v back to original net IDs.
  {
    auto s = FastEgrSession::initSynthetic(config(5), {{true, 5.0, 0}, {false, 5.0, 0}}, {});
    Input sparse{{2, 48}, {5, 5}, {0, 0, 0, 0}, {1, 1, 1, 1}, {70000, 70001, 70002, 70003}};
    FastEgrRefreshConfig c;
    c.num_iters = 1;
    c.mov_pin_weight = 0;
    c.return_net_overflow = true;
    c.update_history = false;
    auto r = sparse.run(*s, c);
    assert(r.net_overflow_h.size() == 70004 && r.net_overflow_v.size() == 70004);
    assert(r.net_overflow_h[0] == 0.f && r.net_overflow_h[70000] > 1.0f && r.net_overflow_h[70003] > 1.0f);
    sparse.net[0] = (1 << 24);
    expectThrow([&] { sparse.run(*s, c); });
  }
}

void edgeCasesAndValidation()
{
  // Non-uniform grid rounding avoids zero-width trailing bins.
  FastEgrGrid fp_grid({false, 0.0, 0.0, 81.48, 81.48, 0, 0, 15}, 0.056, 0.056);
  for (size_t i = 1; i < fp_grid.x_edges.size(); ++i) {
    assert(fp_grid.x_edges[i] > fp_grid.x_edges[i - 1]);
  }
  assert(fp_grid.xToBin(81.48) == fp_grid.nx - 1);
  auto fp_sup = FastEgrSupplyBuilder::buildFromSynthetic(fp_grid, {{true, 0.056, 0}, {false, 0.056, 0}}, {});
  for (float c : fp_sup.raw_capacity_h) {
    assert(std::isfinite(c) && c > 0);
  }

  // Input validation across grid, options, supply, refresh, and thread-count fallback.
  expectThrow([&] { fp_grid.xToBin(std::numeric_limits<double>::quiet_NaN()); });
  expectThrow([&] {
    FastEgrOptions opts;
    opts["bottom_routing_layer"] = static_cast<const char*>(nullptr);
    (void) fastEgrInitOptions(opts);
  });
  expectThrow([&] { (void) fastEgrRefreshOptions({{"eta", std::string("nan")}}); });
  expectThrow([&] { (void) fastEgrRefreshOptions({{"eta", std::string("1e40")}}); });
  expectThrow([&] {
    FastEgrNetlist bad{{0.f}, {std::numeric_limits<float>::quiet_NaN()}, {0.f}, {0.f}, {0}, {0, 1}};
    (void) FastEgrSession::initSynthetic(config(), layers, {}, bad);
  });
  expectThrow([&] { (void) FastEgrSession::initSynthetic(config(), layers, {{0, 0, 0, std::numeric_limits<double>::infinity(), 10, false}}); });
  {
    auto s = FastEgrSession::initSynthetic(config(3), layers, {}, FastEgrNetlist{{5.f, 25.f}, {5.f, 25.f}, {0.f, 0.f}, {0.f, 0.f}, {0, 1}, {0, 2}});
    for (auto mutator : std::initializer_list<void (*)(FastEgrRefreshConfig&)>{
             [](FastEgrRefreshConfig& c) { c.w_ovfl = -1.f; },
             [](FastEgrRefreshConfig& c) { c.w_ovfl = std::numeric_limits<float>::quiet_NaN(); },
             [](FastEgrRefreshConfig& c) { c.flute_accuracy = 19; },
             [](FastEgrRefreshConfig& c) { c.via_weight = -0.1f; },
         }) {
      FastEgrRefreshConfig bad_cfg;
      mutator(bad_cfg);
      expectThrow([&] { (void) s->refresh(nullptr, nullptr, 0, nullptr, bad_cfg); });
    }
    FastEgrGrid g({true, 0, 0, 20, 20, 2, 2}, 1, 1);
    assert(g.prefix(true, std::vector<double>(4, 1.0), 0).size() == 6);
    assert(FastEgrSupplyBuilder::buildFromSynthetic(g, layers, {}, 0).raw_capacity_h.size() == 4);
    FastEgrRefreshConfig ok;
    ok.num_iters = 0;
    s->refresh(nullptr, nullptr, 0, nullptr, ok);
    Input no_real{{5, 25}, {5, 25}, {0}, {1}, {0}, 0};
    assert(no_real.run(*s, ok).history_reset_triggered);
  }

  // solver_use_eff_cap stays finite under extreme overflow.
  {
    auto s = FastEgrSession::initSynthetic(config(5), {{true, 10.0, 0}, {false, 10.0, 0}}, {{0, 0, 0, 50, 9.999, false}});
    Input flood{{5, 45}, {5, 45}, {}, {}, {}};
    for (int i = 0; i < 400; ++i) {
      flood.u.push_back(0);
      flood.v.push_back(1);
      flood.net.push_back(i);
    }
    FastEgrRefreshConfig c;
    c.num_iters = 3;
    c.solver_use_eff_cap = true;
    c.eff_cap_floor_ratio = 1e-6f;
    c.compute_inflation_map = true;
    c.enable_congestion_z = true;
    c.update_history = false;
    auto r = flood.run(*s, c);
    for (float v : r.wire_demand_h) {
      assert(std::isfinite(v));
    }
    for (float v : r.wire_demand_v) {
      assert(std::isfinite(v));
    }
    for (float v : r.inflation_overflow) {
      assert(std::isfinite(v));
    }
    for (float p : r.soft_l_prob) {
      assert(std::isfinite(p) && p >= 0.f && p <= 1.f);
    }
  }

  // Non-square grid Inbox-Z topology export stays in bounds.
  {
    FastEgrInitConfig ic;
    ic.grid_spec = {true, 0, 0, 50, 180, 5, 18};
    ic.num_threads = 2;
    auto s = FastEgrSession::initSynthetic(ic, {{true, 2.5, 0}, {false, 2.5, 0}}, {{1, 10, 120, 20, 160, true}, {1, 30, 120, 40, 160, true}});
    Input ns{{15, 35}, {115, 165}, {0}, {1}, {0}};
    FastEgrRefreshConfig c;
    c.num_iters = 3;
    c.return_topology = true;
    c.update_history = false;
    auto r = ns.run(*s, c);
    assert(r.macro_detour_edge_count == 1 && !r.z_seg_x1.empty());
    for (float x : r.z_seg_x1) {
      assert(std::isfinite(x) && x >= 0.f && x <= 50.f);
    }
    for (float y : r.z_seg_y1) {
      assert(std::isfinite(y) && y >= 0.f && y <= 180.f);
    }
  }

  // Outbox-U trunk spreading preserves mass and avoids blocked side/middle legs.
  {
    auto sm = FastEgrSession::initSynthetic(config(11), {{true, 2.5, 0}, {false, 2.5, 0}},
                                            {{1, 30, 40, 80, 70, true}, {0, 60, 10, 90, 20, true}, {1, 20, 10, 30, 20, true}});
    Input ub{{55, 55}, {5, 105}, {}, {}, {}};
    for (int i = 0; i < 16; ++i) {
      ub.u.push_back(0);
      ub.v.push_back(1);
      ub.net.push_back(i);
    }
    FastEgrRefreshConfig uc;
    uc.num_iters = 4;
    uc.update_history = false;
    uc.mov_pin_weight = 0;
    uc.enable_macro_outbox_u = true;
    uc.outbox_u_max_channels = 6;
    uc.outbox_u_tau = 2.0f;
    uc.outbox_u_trunk_spread = 4;
    auto r = ub.run(*sm, uc);
    double v_cross = 0;
    for (int x = 0; x < 11; ++x) {
      v_cross += r.wire_demand_v[x * 11 + 5];
    }
    near(v_cross, 16.0, 1e-3);
    for (int x = 6; x <= 8; ++x) {
      near(r.wire_demand_h[x * 11 + 1], 0.0);
    }
    near(r.wire_demand_v[2 * 11 + 1], 0.0);
  }

  // Outbox-U respects exempt_endpoint_macro_block.
  {
    auto s = FastEgrSession::initSynthetic(config(5), {{true, 2.5, 0}, {false, 2.5, 0}}, {{1, 20, 10, 30, 40, true}});
    Input e{{25, 25}, {15, 45}, {0}, {1}, {0}};
    FastEgrRefreshConfig c;
    c.num_iters = 1;
    c.enable_macro_outbox_u = true;
    c.outbox_u_tau = 0;
    c.exempt_endpoint_macro_block = true;
    c.mov_pin_weight = 0;
    c.update_history = false;
    auto r = e.run(*s, c);
    assert(r.outbox_detour_edge_count == 1);
    near(r.wire_demand_v[2 * 5 + 2], 0.0);
  }

  // 2-pin net with folded Outbox-U detour (ca==cb) caps per-net bin demand at <= 1.0.
  {
    auto sm = FastEgrSession::initSynthetic(config(7), {{true, 2.5, 0}, {false, 2.5, 0}}, {{1, 30, 20, 40, 50, true}});
    Input folded{{35, 35}, {15, 55}, {0}, {1}, {0}};
    FastEgrRefreshConfig c;
    c.num_iters = 3;
    c.mov_pin_weight = 0;
    c.update_history = false;
    c.enable_macro_outbox_u = true;
    c.outbox_u_max_channels = 4;
    c.outbox_u_tau = 2.0f;
    c.outbox_u_trunk_spread = 3;
    auto r = folded.run(*sm, c);
    for (size_t i = 0; i < r.wire_demand_h.size(); ++i) {
      assert(r.wire_demand_h[i] <= 1.0f + 1e-5f);
      assert(r.wire_demand_v[i] <= 1.0f + 1e-5f);
    }
  }

  // updateCongestionZ with congestion_z_max_channels=12 preserves L-route mass when eta=0.
  {
    auto s = FastEgrSession::initSynthetic(config(9), {{true, 2.5, 0}, {false, 2.5, 0}}, {});
    Input z{{5, 85}, {5, 85}, {}, {}, {}};
    for (int i = 0; i < 10; ++i) {
      z.u.push_back(0);
      z.v.push_back(1);
      z.net.push_back(i);
    }
    FastEgrRefreshConfig c;
    c.num_iters = 1;
    c.eta = 0.f;
    c.mov_pin_weight = 0;
    c.update_history = false;
    c.enable_congestion_z = true;
    c.congestion_z_max_channels = 12;
    auto r = z.run(*s, c);
    assert(r.congestion_z_edge_count == 10);
    near(r.wire_demand_h[4 * 9 + 4] + r.wire_demand_v[4 * 9 + 4], 0.0, 1e-5);
    near(r.wire_demand_h[4 * 9 + 0], 5.0, 1e-4);
  }

  // Non-null empty node_x pointer with nodes=0 in external mode still splats external pins.
  {
    auto s = FastEgrSession::initSynthetic(config(), layers, {});
    float dummy = 0.f;
    Input e{{5, 45}, {5, 45}, {0}, {1}, {0}};
    FastEgrExternalSteinerInput t{e.x.data(), e.y.data(), 2, e.u.data(), e.v.data(), e.net.data(), 1, 2, nullptr, 0};
    FastEgrRefreshConfig c;
    c.num_iters = 0;
    auto ref = s->refresh(nullptr, nullptr, 0, &t, c);
    auto empty_ptr = s->refresh(&dummy, &dummy, 0, &t, c);
    assert(empty_ptr.mov_usage_h == ref.mov_usage_h && ref.mov_usage_h[0] > 0);
  }

  // findInBoxZ with exempt_endpoint_macro_block ignores Z-routes whose entire interior is macro-blocked.
  {
    auto s = FastEgrSession::initSynthetic(config(5), layers, {{0, 0, 0, 50, 50, true}, {1, 0, 0, 50, 50, true}});
    Input e{{5, 45}, {5, 45}, {0}, {1}, {0}};
    FastEgrRefreshConfig c;
    c.num_iters = 1;
    c.exempt_endpoint_macro_block = true;
    c.enable_macro_inbox_z = true;
    c.enable_macro_outbox_u = false;
    c.update_history = false;
    auto r = e.run(*s, c);
    assert(r.macro_detour_edge_count == 0);
  }

  // Inverted/empty obstacle rect with positive spacing produces zero fixed usage.
  {
    auto sup = FastEgrSupplyBuilder::buildFromSynthetic(FastEgrGrid({true, 0, 0, 10, 10, 1, 1}, 1, 1), {{true, 1.0, 2.0, 1.0}},
                                                        {{0, 5, 5, 5, 8, false}, {0, 7, 2, 3, 8, false}});
    near(sup.fix_usage_h[0], 0.0);
  }

  // V-only stack est_shorts includes via_demand_v.
  {
    auto s = FastEgrSession::initSynthetic(config(3), {{false, 5.0, 0}}, {});
    Input e{{5, 25}, {5, 25}, {}, {}, {}};
    for (int i = 0; i < 6; ++i) {
      e.u.push_back(0);
      e.v.push_back(1);
      e.net.push_back(i);
    }
    FastEgrRefreshConfig c;
    c.num_iters = 0;
    c.pin_via_bottom_coeff = 2.0f;
    c.update_history = false;
    auto r = e.run(*s, c);
    assert(r.via_demand_h[0] == 0.f && r.via_demand_v[0] > 0.f);
    assert(r.est_shorts > 0.0);
  }
}
}  // namespace
int main()
{
  externalPinNetlist();
  isolatedHistory();
  softOutboxAndPinVia();
  inflationMaps();
  exactClearanceCongestionZAndTrunkSpread();
  netOverflowExport();
  edgeCasesAndValidation();
  gridAndSupply();
  strippingAndEquilibrium();
  paddingEdges();
  macroZ();
  macroZFarChannel();
  mixedMacroPdnBlockage();
  historyAndWarmStart();
  reversedEdgeHysteresis();
  movableAndFlute();
  std::cout << "FastEGR verification passed\n";
}
