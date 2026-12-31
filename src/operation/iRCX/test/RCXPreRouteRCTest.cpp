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
#include <cassert>
#include <cmath>
#include <sstream>
#include <stdexcept>

#include "PreRouteRCEstimator.hpp"
#ifdef IRCX_HAS_PREROUTE_RC_CONTEXT
#include "IdbDesign.h"
#include "PreRouteRCContext.hpp"
#endif

namespace {
constexpr char kTable[] = R"(
FORMAT OPEN_CAPTAB
PROCESS SYNTHETIC
TEMP_C 25
BEGIN LAYER_RC
  METAL M1 .1 .1 .1 .1 .10 0 0 0
  METAL M2 .1 .1 .1 .1 .08 .003 .000002 .01
  METAL M3 .1 .1 .1 open .06 0 0 0
  VIA V12 M1 M2 2 .02 .001 0
  VIA V23 M2 M3 1 .03 0 0
END LAYER_RC
BEGIN PREROUTE_CAP_TABLE
  LAYER M1
    open .1 .1  .02 0 0 .10
    open .1 inf .06 0 0 0
  END LAYER
  LAYER M2
    open  .1 .1  .02 0 0 .10
    open  .1 inf .06 0 0 0
    open  .2 .1  .03 0 0 .11
    open  .2 inf .08 0 0 0
    below .1 .1  0 .06 0 .09
    below .1 inf 0 .10 0 0
    below .2 .1  0 .10 0 .10
    below .2 inf 0 .15 0 0
    above .1 .1  0 0 .06 .09
    above .1 inf 0 0 .10 0
    above .2 .1  0 0 .10 .10
    above .2 inf 0 0 .15 0
    both  .1 .1  0 .05 .05 .08
    both  .1 inf 0 .09 .09 0
    both  .2 .1  0 .09 .09 .09
    both  .2 inf 0 .14 .14 0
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
  std::istringstream input(kTable);
  const WireRule extra[] = {{1, .2, .2, .2}, {1, .4, .2, .2}};
  const auto rc = PreRouteRCEstimator::load(input, 125, {}, extra);
  const auto m2 = rc.nominalWire(1);
  const auto isolated = rc.wireRC(m2, 1, {});
  near(isolated.r_ohm, .08 * (1 + .003 * 100 + .000002 * 10000) / (.1 - 2 * .01));
  near(isolated.c_total_ff, .06);
  const auto dense = rc.wireRC(m2, 1, {1, 0, 0});
  near(dense.c_total_ff, .02 + 2 * .10);
  const auto coupled = rc.wireRC(m2, 1, {.5, .6, .4});
  assert(coupled.c_above_ff > 0 && coupled.c_below_ff > 0);
  assert(coupled.c_lateral_ff > 0 && coupled.c_lateral_ff < dense.c_lateral_ff);
  near(coupled.c_total_ff, coupled.c_ground_ff + coupled.c_above_ff + coupled.c_below_ff + 2 * coupled.c_lateral_ff);

  // Beyond the widest knot, only the isolated area term grows.
  near(rc.wireRC(rc.extraWire(1), 1, {}).c_total_ff, .08 + 2 * (.08 - .06));
  near(rc.wireRC(rc.extraWire(1), 1, {1, 0, 0}).c_lateral_ff, rc.wireRC(rc.extraWire(0), 1, {1, 0, 0}).c_lateral_ff);
  const auto via = rc.viaRC(rc.findVia("V12").value(), 2);
  near(via.r_ohm(), 2 * 1.1 / 2);
  near(via.c_ff(), .02);

  for (double width : {.02, .05}) {
    std::istringstream invalid(kTable);
    const WireRule narrow[] = {{1, width, .1, .2}};
    try {
      (void) PreRouteRCEstimator::load(invalid, 125, {}, narrow);
      assert(false && "Width must survive etching and meet the table minimum");
    } catch (const std::invalid_argument&) {
    }
  }

#ifdef IRCX_HAS_PREROUTE_RC_CONTEXT
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);
  design.get_units()->set_microns_dbu(100);
  auto metal = [&](const char* name) {
    auto* layer = static_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer(name, "ROUTING"));
    layer->set_width(10);
    layer->set_pitch({idb::IdbLayerOrientType::kBothXY, 20, 20});
    return layer;
  };
  auto* lower = metal("M1");
  layout.get_layers()->set_layer("V12", "CUT");
  metal("M2");
  layout.get_layers()->set_layer("V23", "CUT");
  auto* upper = metal("M3");

  auto place = [&](const char* name, int x, bool block) {
    auto* master = layout.get_cell_master_list()->set_cell_master(name);
    if (block)
      master->set_type(idb::CellMasterType::kBlock);
    master->set_width(100);
    master->set_height(100);
    auto* obs = master->add_obs()->add_obs_layer()->get_shape();
    obs->set_layer(block ? upper : lower);
    obs->add_rect(0, 0, 25, 100);
    auto* inst = design.get_instance_list()->add_instance(name);
    inst->set_cell_master(master);
    inst->set_status_placed();
    inst->set_orient(idb::IdbOrient::kN_R0, false);
    inst->set_coodinate(x, 0, false);
    inst->IdbObject::set_bounding_box(x, 0, x + 100, 100);
  };
  place("cell", 0, false);
  place("macro", 100, true);

  auto* nets = design.get_net_list();
  auto& rule = nets->get_non_default_rules()["wide"];
  rule.name = "wide";
  rule.layers.push_back({"M2", 20, {}, 20, {}});
  rule.min_cuts = {{"V12", 2}};
  nets->add_net("bus", idb::IdbConnectType::kSignal)->set_non_default_rule_name("wide");
  auto* shield = design.get_special_net_list()->add_net("rail")->get_wire_list()->add_wire();
  shield->set_wire_state(idb::IdbWiringStatement::kShield);
  shield->set_shield_name("bus");
  auto* rail = shield->add_segment();
  rail->set_layer(lower);
  rail->set_route_width(10);
  rail->add_point(0, 90);
  rail->add_point(200, 90);

  std::istringstream table(kTable);
  const auto ctx = PreRouteRCContext::fromIdb(&design, table, 125, {100, {0, 100, 200}, {0, 100}, {}});
  assert(ctx.pdnCoverageMean(0) > 0);
  near(ctx.cellMetalCoverage(0, 0, 0), .25);
  near(ctx.macroMetalMean(2), .125);
  assert(ctx.isNetShielded("bus") && ctx.wireIdForNet("bus", 1) == ctx.estimator().extraWire(0));

  struct Signal
  {
    Utilization sampleSegment(int, int, int, int, int) const { return {.5, 0, 0}; }
  };
  const PreRouteSegment wires[] = {{1, 50, 50, 150, 50}};
  const auto bus = ctx.estimateRoute("bus", wires, {0}, Signal{});
  near(bus.via_r_ohm, via.r_ohm());
  near(bus.via_c_ff, via.c_ff());
  near(bus.c_quiet_ff, bus.total_c_ff());
  assert(bus.c_switching_ff == 0);

  const auto signal = ctx.estimateRoute("bus", wires, {0}, Signal{}, false);
  const auto center = ctx.estimateSegment(1, 50, 50, 150, 50, ctx.wireIdForNet("bus", 1), Signal{});
  near(signal.wire.r_ohm, center.r_ohm);
  near(signal.wire.c_total_ff, center.c_total_ff * 1.2);
  assert(signal.c_quiet_ff > 0 && signal.c_switching_ff > 0);
  near(signal.c_quiet_ff + signal.c_switching_ff, signal.total_c_ff());
#endif
}
