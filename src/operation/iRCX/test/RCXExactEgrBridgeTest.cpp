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
#include <barrier>
#include <cassert>
#include <cmath>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

#include "ExactEgrPreRouteRC.hpp"

namespace {
constexpr char kTable[] = R"(
FORMAT OPEN_CAPTAB
PROCESS SYNTHETIC
TEMP_C 25
BEGIN LAYER_RC
  METAL M1 .1 .1 .1 .1 .10 0 0 0
  METAL M2 .1 .1 .1 .1 .08 0 0 0
  METAL M3 .1 .1 .1 open .06 0 0 0
  VIA V12 M1 M2 2 .02 0 0
  VIA V23 M2 M3 1 .03 0 0
END LAYER_RC
BEGIN PREROUTE_CAP_TABLE
  LAYER M1
    open .1 .1  .02 0 0 .10
    open .1 inf .06 0 0 0
  END LAYER
  LAYER M2
    open .1 .1  .02 0 0 .10
    open .1 inf .06 0 0 0
  END LAYER
  LAYER M3
    open .1 .1  .02 0 0 .10
    open .1 inf .06 0 0 0
  END LAYER
END PREROUTE_CAP_TABLE
)";

void near(double actual, double expected)
{
  assert(std::abs(actual - expected) < 1e-10);
}
}  // namespace

int main()
{
  using namespace ircx;
  using namespace irt;
  ExactEgrDesignSpec spec;
  spec.die = {0, 0, 24000, 24000};
  spec.row_height = 1000;
  spec.layers = {{"M1", true, 200, 100, 100, 100, {{true, 100, 200, 120}}},
                 {"M2", true, 200, 100, 100, 100, {{true, 100, 200, 120}}},
                 {"M3", false, 200, 100, 100, 100, {{false, 100, 200, 120}}}};
  auto connect = [&](const char* name, int y1, int y2) {
    auto& net = spec.nets.emplace_back();
    net.net_id = static_cast<int>(spec.nets.size()) - 1;
    net.name = name;
    net.pins = {{"driver", 1000, y1, 0, true}, {"sink", 21000, y2, 0}};
  };
  connect("signal", 7100, 7100);
  connect("neighbor", 7300, 7300);
  connect("bend", 1300, 21300);
  auto session = ExactEgrSession::fromSpec(spec);
  session->buildInitial();

  PreRouteRCGridSpec grid;
  static_cast<PreRouteRCGrid&>(grid) = preRouteGrid(session->gridInfo());
  grid.nominal = {{0, .1, .1, .2}, {1, .1, .1, .2}, {2, .1, .1, .2}};
  std::istringstream table(kTable);
  const auto ctx = PreRouteRCContext::fromSpec(std::move(grid), table, 25);
  const auto signal = estimateExactEgrNetRC(ctx, *session, 0);
  assert(signal.c_switching_ff > 0 && signal.c_quiet_ff > 0);
  assert(signal.pin_access_vias == 2 && signal.wire_vias == 0);
  near(signal.total_r_ohm(), 20 * .08 / .1 + 2 * 2);
  const auto bare = estimateExactEgrNetRC(ctx, *session, 0, false);
  near(signal.total_c_ff() - bare.total_c_ff(), 2 * .02);

  for (int id : {0, 2}) {
    const auto lumped = estimateExactEgrNetRC(ctx, *session, id);
    const auto tree = buildExactEgrNetRCTree(ctx, *session, id);
    assert(tree.nodes.size() == tree.branches.size() + 1 && tree.pins.size() == 2);
    assert(tree.nodes.size() > static_cast<size_t>(session->getNetRoute(id).num_vertices + lumped.pin_access_vias));
    double r = 0, quiet = 0, switching = 0;
    int access = 0, vias = 0;
    for (const auto& branch : tree.branches) {
      r += branch.r_ohm;
      access += branch.kind == PreRouteRCBranchKind::kPinAccessVia;
      vias += branch.kind == PreRouteRCBranchKind::kWireVia;
    }
    assert(access == lumped.pin_access_vias && vias == lumped.wire_vias);
    if (id == 2)
      assert(vias > 0);
    for (const auto& pin : tree.pins) {
      const auto& terminal = tree.nodes.at(pin.node_idx);
      assert(terminal.layer == pin.physical_layer);
      near(terminal.c_total_ff(), .02 / 2);
    }
    for (const auto& node : tree.nodes) {
      quiet += node.c_quiet_ff;
      switching += node.c_switching_ff;
    }
    for (const auto& rc : {lumped, tree.summary}) {
      near(r, rc.total_r_ohm());
      near(quiet, rc.c_quiet_ff);
      near(switching, rc.c_switching_ff);
      near(quiet + switching, rc.total_c_ff());
    }
  }

  const auto reference = buildExactEgrNetRCTree(ctx, *session, 0);
  constexpr int reader_count = 4;
  std::barrier start(reader_count);
  std::vector<std::jthread> readers;
  for (int i = 0; i < reader_count; ++i) {
    readers.emplace_back([&] {
      start.arrive_and_wait();
      for (int pass = 0; pass < 10; ++pass) {
        const auto tree = buildExactEgrNetRCTree(ctx, *session, 0);
        assert(tree.nodes.size() == reference.nodes.size());
        for (size_t j = 0; j < tree.nodes.size(); ++j) {
          near(tree.nodes[j].c_quiet_ff, reference.nodes[j].c_quiet_ff);
          near(tree.nodes[j].c_switching_ff, reference.nodes[j].c_switching_ff);
        }
        near(estimateExactEgrNetRC(ctx, *session, 0).total_r_ohm(), signal.total_r_ohm());
      }
    });
  }
}
