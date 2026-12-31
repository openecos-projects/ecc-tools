// SPDX-License-Identifier: MulanPSL-2.0
#include <cmath>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "Analysis.hpp"
#include "Design.hpp"
#include "GridBuilder.hpp"
#include "IdbAdapter.hpp"
#include "Technology.hpp"
#include "idm.h"

namespace {
using namespace iemir;

void require(bool condition, const std::string& message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}

int64_t wireAreaDbu2(const WireSegment& wire)
{
  const int64_t len = std::abs(static_cast<int64_t>(wire.end.x) - static_cast<int64_t>(wire.start.x))
                      + std::abs(static_cast<int64_t>(wire.end.y) - static_cast<int64_t>(wire.start.y));
  return len * static_cast<int64_t>(wire.width);
}

void checkSpecialNetsRectPolygonAndDefaultWidth()
{
  idb::IdbLefService lef_service;
  idb::IdbLayout* layout = lef_service.get_layout();
  auto* met1 = dynamic_cast<idb::IdbLayerRouting*>(layout->get_layers()->set_layer("MET1", "ROUTING"));
  require(met1 != nullptr, "cannot create MET1 routing layer");
  met1->set_type(idb::IdbLayerType::kLayerRouting);
  met1->set_width(200);
  met1->set_direction("HORIZONTAL");
  layout->get_layers()->add_routing_layer(met1);

  idb::IdbDefService def_service(layout);
  auto* idb_design = def_service.get_design();
  idb_design->set_design_name("specialnets_shapes_test");
  idb_design->get_units()->set_microns_dbu(1000);

  auto* vdd = idb_design->get_special_net_list()->add_net("VDD");
  vdd->set_connect_type(idb::IdbConnectType::kPower);
  auto* wire = vdd->get_wire_list()->add_wire();

  // 1. Default-width (route_width == 0) horizontal stripe: x in [0, 4000], y = 300, layer width = 200.
  //    Exact area = 4000 * 200 = 800,000 DBU^2.
  auto* seg_default_w = wire->add_segment();
  seg_default_w->set_layer(met1);
  seg_default_w->set_route_width(0);
  seg_default_w->add_point(0, 300);
  seg_default_w->add_point(4000, 300);
  const int64_t area_default_w = 4000LL * 200LL;

  // 2. Standalone DEF SPECIALNETS + RECT patch: [4000, 0, 5000, 600] (abutting stripe at x = 4000).
  //    Exact area = 1000 * 600 = 600,000 DBU^2.
  auto* seg_rect = wire->add_segment();
  seg_rect->set_layer(met1);
  seg_rect->set_is_rect(true);
  seg_rect->add_point(4000, 0);
  seg_rect->set_delta_rect(4000, 0, 5000, 600);
  const int64_t area_rect = 1000LL * 600LL;

  // 3. L-shaped DEF SPECIALNETS + POLYGON abutting the + RECT along x = 5000:
  //    [5000, 0, 7000, 400] U [5000, 400, 6000, 1000].
  //    Exact area = 2000 * 400 + 1000 * 600 = 1,400,000 DBU^2.
  auto* seg_l_poly = wire->add_segment();
  seg_l_poly->set_layer(met1);
  seg_l_poly->set_polygon({
      {5000, 0},
      {7000, 0},
      {7000, 400},
      {6000, 400},
      {6000, 1000},
      {5000, 1000},
  });
  const int64_t area_l_poly = 2000LL * 400LL + 1000LL * 600LL;

  // 4. T-shaped DEF SPECIALNETS + POLYGON with parallel side-abutting horizontal tiles:
  //    [7000, 0, 9000, 400] U [7400, 400, 8600, 800].
  //    Exact area = 2000 * 400 + 1200 * 400 = 1,280,000 DBU^2.
  auto* seg_t_poly = wire->add_segment();
  seg_t_poly->set_layer(met1);
  seg_t_poly->set_polygon({
      {7000, 0},
      {9000, 0},
      {9000, 400},
      {8600, 400},
      {8600, 800},
      {7400, 800},
      {7400, 400},
      {7000, 400},
  });
  const int64_t area_t_poly = 2000LL * 400LL + 1200LL * 400LL;

  // 5. Routed segment with path-attached DEFIPATH_RECT landing pad:
  //    Routed path x in [9000, 10000], y = 200, width = 200 -> area = 200,000 DBU^2
  //    + attached rect [10000, 100, 10500, 300] -> area = 100,000 DBU^2.
  auto* seg_path_and_rect = wire->add_segment();
  seg_path_and_rect->set_layer(met1);
  seg_path_and_rect->set_route_width(200);
  seg_path_and_rect->add_point(9000, 200);
  seg_path_and_rect->add_point(10000, 200);
  seg_path_and_rect->set_is_rect(true);
  seg_path_and_rect->set_delta_rect(10000, 100, 10500, 300);
  const int64_t area_path_and_rect = 1000LL * 200LL + 500LL * 200LL;

  const std::size_t expected_wire_count = 1U + 1U + seg_l_poly->get_metal_rects().size()
                                          + seg_t_poly->get_metal_rects().size() + 2U;
  const int64_t expected_total_area = area_default_w + area_rect + area_l_poly + area_t_poly + area_path_and_rect;

  // Connect the fixture to dmInst with guaranteed restore on scope exit.
  auto* saved_lef = dmInst->get_idb_lef_service();
  auto* saved_def = dmInst->get_idb_def_service();
  struct RestoreDm
  {
    idb::IdbLefService* lef;
    idb::IdbDefService* def;
    ~RestoreDm()
    {
      dmInst->set_idb_lef_service(lef);
      dmInst->set_idb_def_service(def);
    }
  } restore{saved_lef, saved_def};
  dmInst->set_idb_lef_service(&lef_service);
  dmInst->set_idb_def_service(&def_service);

  Design design = extractDesignFromIdb();
  require(design.nets.size() == 1U && design.nets[0].name == "VDD", "expected single extracted VDD net");
  auto& extracted_vdd = design.nets[0];

  require(extracted_vdd.wires.size() == expected_wire_count,
          "extracted wire count mismatch: expected " + std::to_string(expected_wire_count) + ", got "
              + std::to_string(extracted_vdd.wires.size()));

  // Default-width wire must resolve to layer width 200 (not 0).
  require(extracted_vdd.wires.front().width == 200,
          "default-width specialnet segment did not resolve to layer width 200");

  int64_t extracted_area = 0;
  for (const WireSegment& w : extracted_vdd.wires) {
    require(w.width > 0, "extracted wire has non-positive width");
    extracted_area += wireAreaDbu2(w);
  }
  require(extracted_area == expected_total_area,
          "metal area conservation violated: expected " + std::to_string(expected_total_area) + " DBU^2, got "
              + std::to_string(extracted_area) + " DBU^2");

  // Place a load pin on the T-polygon's upper stem [7800, 500, 8200, 700] and a second load on the
  // path-attached rect [10100, 150, 10400, 250]; source PLOC sits at (0, 300) on the default-width stripe.
  // Full connectivity proves every shape (default-width stripe -> + RECT -> L-polygon -> T-polygon parallel tiles ->
  // path + attached rect) is electrically bridged in GridBuilder!
  extracted_vdd.pin_connections[{1, "VDD"}] = {true, true, true};
  extracted_vdd.pin_shapes.push_back(PinShape{1, "VDD", met1->get_id(), {8000, 600}, {7800, 500, 8200, 700}});
  extracted_vdd.pin_connections[{2, "VDD"}] = {true, true, true};
  extracted_vdd.pin_shapes.push_back(PinShape{2, "VDD", met1->get_id(), {10250, 200}, {10100, 150, 10400, 250}});

  Technology tech;
  MetalRule m1;
  m1.name = "MET1";
  m1.resistance_per_square = 0.1;
  m1.has_em_rule = true;
  m1.em_limit_ma_per_um = 1.0;
  tech.addMetalRule(m1);

  const std::vector<PowerSource> sources = {{"S0", {0, 300}, "MET1", "VDD"}};
  const PowerGrid grid = buildPowerGrid(design, tech, sources, 25.0);
  require(grid.nets.size() == 1U, "power grid missing VDD");
  require(grid.nets[0].instance_pin_nodes.at({1, "VDD"}).size() >= 1U, "load on T-polygon upper stem not connected");
  require(grid.nets[0].instance_pin_nodes.at({2, "VDD"}).size() >= 1U, "load on path-attached rect not connected");

  FrameLoads loads;
  loads.instances[1] = GenericLoad{1.0, 0.001};
  loads.instances[2] = GenericLoad{1.0, 0.001};
  PreparedIR prepared = prepareIR(grid, SolverConfig{});
  const Snapshot snap = solveIRSnapshot(design, grid, prepared, loads, false);
  require(snap.nets.size() == 1U && snap.nets[0].max_drop_v > 0.0 && snap.nets[0].max_drop_v < 0.05,
          "unexpected IR drop across rect/polygon PG network: " + std::to_string(snap.nets[0].max_drop_v));
}

}  // namespace

int main()
{
  try {
    checkSpecialNetsRectPolygonAndDefaultWidth();
    std::cout << "PASS: iemir_idb_adapter_specialnets_test\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "idb_adapter_specialnets_test failed: " << error.what() << "\n";
    return 1;
  }
}
