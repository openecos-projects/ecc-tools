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
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************

#include <algorithm>
#include <fstream>
#include <memory>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "Fixtures.hpp"
#include "IdbBlockages.h"
#include "IdbInstance.h"
#include "IdbNet.h"
#include "IdbObs.h"
#include "IdbPins.h"
#include "IdbRegularWire.h"
#include "IdbSpecialNet.h"
#include "IdbSpecialWire.h"
#include "IdbTerm.h"
#include "IdbViaMaster.h"
#include "IdbVias.h"
#include "PDNGenerator.hpp"
#include "PGGeometry.hpp"
#include "idb/PGNetValidation.hpp"
#include "Utility.hpp"
#include "def_read.h"
#include "def_write.h"
#include "idm.h"

namespace ifp {

namespace {

struct CutViaFixture
{
  idb::IdbLefService* previous_lef = dmInst->get_idb_lef_service();
  idb::IdbDefService* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def{lef.get_layout()};

  explicit CutViaFixture(const std::string& directory)
  {
    dmInst->set_idb_lef_service(&lef);
    dmInst->set_idb_def_service(&def);
    FPInterface::destroyInst();
    initFixture(directory);
    lef.get_layout()->set_manufacture_grid(1);
    addIDBViaRule(lef, "M3", "V3", "M4");
    addIDBViaRule(lef, "M4", "V4", "M5");
  }

  ~CutViaFixture()
  {
    FPInterface::destroyInst();
    dmInst->set_idb_def_service(previous_def);
    dmInst->set_idb_lef_service(previous_lef);
  }

  idb::IdbLayerCut* cut(const std::string& name) { return dynamic_cast<idb::IdbLayerCut*>(lef.get_layout()->get_layers()->find_layer(name)); }
  idb::IdbVias* vias() { return def.get_design()->get_via_list(); }
};

PGSegment cutViaSegment(const std::string& top, int32_t size)
{
  PGSegment via;
  via.set_type(PGSegmentType::kVia);
  via.set_bottom_layer_name("M3");
  via.set_top_layer_name(top);
  via.set_start_coord(1000, 2000);
  via.set_via_width(size);
  via.set_via_height(size);
  return via;
}

bool testCutObstructions(const std::string& directory)
{
  CutViaFixture fixture(directory);
  auto* master = fixture.lef.get_layout()->get_cell_master_list()->set_cell_master("CUT_OBS");
  master->set_type("BLOCK");
  master->set_width(800);
  master->set_height(600);
  auto* obs = master->add_obs(nullptr);
  auto* metal = fixture.cut("V3")->get_via_rule()->get_layer_bottom();
  auto* routing_shape = obs->add_obs_layer()->get_shape();
  routing_shape->set_layer(metal);
  routing_shape->add_rect(10, 20, 30, 40);
  auto* cut_shape = obs->add_obs_layer()->get_shape();
  cut_shape->set_layer(fixture.cut("V3"));
  cut_shape->add_rect(30, 100, 100, 160);
  cut_shape->add_rect(200, 250, 300, 350);
  auto* other = obs->add_obs_layer()->get_shape();
  other->set_layer(fixture.cut("V4"));
  other->add_rect(400, 20, 450, 70);
  obs->add_obs_layer();  // Missing layer.
  auto* empty = obs->add_obs_layer();
  auto* saved_shape = empty->get_shape();
  empty->set_shape(nullptr);
  auto property = std::make_shared<idb::macro::MacroProperty>();
  property->add_obs_spacing({metal, 35});
  property->add_obs_spacing({fixture.cut("V3"), 85});
  property->add_obs_spacing({fixture.cut("V4"), -1});
  master->set_macro_property(property);
  FPI.wrapCellMasterMap();
  empty->set_shape(saved_shape);

  const auto& cell = FPDM.getDatabase().get_cell_master_map().at("CUT_OBS");
  const auto& cuts = cell.get_cut_obstruction_shapes();
  bool passed = check(cell.get_obstruction_shapes().size() == 1 && cell.get_obstruction_shapes()[0].get_layer_name() == "M3"
                          && cell.get_obs_only_shapes().size() == 1 && cell.get_obs_only_shapes()[0].get_obs_spacing() == 35,
                      "Routing blockage lists must contain only the M3 OBS and preserve its spacing");
  passed = check(cuts.size() == 3 && cuts[0].get_layer_name() == "V3" && cuts[1].get_obs_spacing() == 85 && cuts[2].get_layer_name() == "V4"
                     && cuts[2].get_obs_spacing() == 0 && InstancePinShape().get_obs_spacing() == 0,
                 "Cut OBS must retain every rectangle with nonnegative per-layer spacing")
           && passed;
  Instance instance;
  instance.set_coord(1000, 2000);
  instance.set_width(cell.get_width());
  instance.set_height(cell.get_height());
  instance.set_orient(PlacementOrientation::kW);
  const auto placed = FPI.getPlacedShapes(instance, cuts);
  return check(placed.size() == 3 && placed[0].get_layer_name() == "V3" && placed[0].get_obs_spacing() == 85 && placed[0].get_ll_x() == 1440
                   && placed[0].get_ll_y() == 2030 && placed[0].get_ur_x() == 1500 && placed[0].get_ur_y() == 2100 && cuts[0].get_ll_x() == 30,
               "Rotating and translating cut OBS must preserve spacing and leave the master unchanged")
         && passed;
}

bool testPinCutImport(const std::string& directory)
{
  CutViaFixture fixture(directory);
  auto* master = fixture.lef.get_layout()->get_cell_master_list()->set_cell_master("PIN_CUTS");
  master->set_type("BLOCK");
  master->set_width(1000);
  master->set_height(1000);
  auto* signal = master->add_term("DATA");
  signal->set_type(idb::IdbConnectType::kSignal);
  auto* metal = signal->add_port()->add_layer_shape();
  metal->set_layer(fixture.cut("V3")->get_via_rule()->get_layer_bottom());
  metal->add_rect(10, 20, 30, 60);
  auto* direct = signal->add_port()->add_layer_shape();
  direct->set_layer(fixture.cut("V3"));
  direct->add_rect(200, 250, 290, 340);
  auto* supply = master->add_term("PWR");
  supply->set_type(idb::IdbConnectType::kPower);
  auto* port = supply->add_port();
  port->set_port_class(idb::IdbPortClass::kCore);
  auto segment = cutViaSegment("M5", 400);
  segment.set_via_height(200);
  auto* embedded = FPI.buildIDBVia("PORT_VIA", fixture.cut("V4"), segment);
  if (!check(embedded != nullptr, "Expected a two-cut port via")) {
    return false;
  }
  embedded->set_coordinate(500, 700);
  port->add_via(embedded);
  FPI.wrapCellMasterMap();
  const auto& cell = FPDM.getDatabase().get_cell_master_map().at("PIN_CUTS");
  const auto& cuts = cell.get_pin_cut_shapes();
  bool passed = check(cuts.size() == 1 && cuts[0].get_pin_name() == "DATA" && cuts[0].get_port_idx() == 1 && cuts[0].get_layer_name() == "V3"
                          && cuts[0].get_ll_x() == 200 && cuts[0].get_ur_y() == 340,
                      "Direct pin cuts must preserve the signal name and port index");
  auto* db_instance = fixture.def.get_design()->get_instance_list()->add_instance("rotated");
  db_instance->set_cell_master(master);
  db_instance->set_orient(idb::IdbOrient::kW_R90, false);
  db_instance->set_coodinate(1000, 2000, false);
  auto* pin = db_instance->get_pin("PWR");
  pin->set_port_vias();
  Instance instance;
  instance.set_coord(1000, 2000);
  instance.set_width(cell.get_width());
  instance.set_height(cell.get_height());
  instance.set_orient(PlacementOrientation::kW);
  const auto placed = FPI.getPlacedPinCutShapes(instance, cell);
  if (!check(cell.get_pin_via_cuts().size() == 2 && pin->get_via_list().size() == 1 && placed.size() == 3
                 && placed[0] == PlanarRect(1660, 2200, 1750, 2290),
             "A rotated instance must rotate the direct cut and retain both embedded cuts")) {
    return false;
  }
  auto actual = pin->get_via_list().front()->get_cut_layer_shape();
  if (!check(actual.get_rect_list_num() == 2 && placed[1].get_ll_y() == placed[2].get_ll_y(), "The IDB pin via must stay horizontal after R90")) {
    return false;
  }
  for (int i = 0; i < 2; ++i) {
    const auto* rect = actual.get_rect(i);
    const auto& cut = placed[i + 1];
    passed = check(cut.get_pin_name() == "PWR" && cut.is_core_port() && cut.get_port_idx() == 0 && cut.get_layer_name() == "V4"
                       && cut == PlanarRect(rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y()),
                   "Each embedded cut must match IDB at the rotated center and preserve port metadata")
             && passed;
  }
  return check(cell.get_cut_obstruction_shapes().empty() && cell.get_obs_only_shapes().empty() && cell.get_obstruction_shapes().size() == 1
                   && cell.get_signal_pin_shapes().size() == 1 && cell.get_pg_pin_shapes().empty()
                   && cell.get_pin_centers_dbu().at("DATA") == std::make_pair(20.0, 40.0),
               "Pin cuts must stay separate from routing, pin centers and OBS")
         && passed;
}

bool testDesignCutObstacles(const std::string& directory)
{
  CutViaFixture fixture(directory);
  auto* design = fixture.def.get_design();
  auto* layer = fixture.cut("V3");
  auto* master = fixture.lef.get_layout()->get_cell_master_list()->set_cell_master("CUT_PORT");
  master->set_type("BLOCK");
  master->set_width(500);
  master->set_height(500);
  auto* port = master->add_term("A")->add_port()->add_layer_shape();
  port->set_layer(layer);
  port->add_rect(100, 0, 200, 100);
  auto* instance = design->get_instance_list()->add_instance("U1");
  instance->set_cell_master(master);
  instance->set_orient(idb::IdbOrient::kN_R0, false);
  instance->set_coodinate(1000, 2000, false);
  instance->get_pin("A")->set_port_layer_shape();
  auto* blockages = design->get_blockage_list();
  auto* component = blockages->add_blockage_routing("V3");
  component->set_instance(instance);
  component->set_layer(layer);
  component->set_min_spacing(75);
  component->add_rect(1000, 2000, 1300, 2100);
  auto* other = blockages->add_blockage_routing("V4");
  other->set_layer(fixture.cut("V4"));
  other->add_rect(1000, 2000, 1300, 2100);
  auto* metal = blockages->add_blockage_routing("M3");
  metal->set_layer(layer->get_via_rule()->get_layer_bottom());
  metal->add_rect(0, 0, 300, 100);

  auto segment = cutViaSegment("M4", 200);
  auto* via = FPI.buildIDBVia("WIRE_VIA", layer, segment);
  if (!check(via != nullptr, "Expected one cut per wire via")) {
    return false;
  }
  auto add_via = [&](auto* net, int32_t x) {
    auto* wire_segment = net->get_wire_list()->add_wire()->add_segment();
    wire_segment->set_is_via(true);
    wire_segment->copy_via(via)->set_coordinate(x, 500);
    return wire_segment;
  };
  add_via(design->get_net_list()->add_net("DATA", idb::IdbConnectType::kSignal), 500);
  add_via(design->get_special_net_list()->add_net("VDD"), 1000)->set_via_array({2, 1, 400, 0});
  add_via(design->get_special_net_list()->add_net("VSS"), 2000);
  const auto obstacles = FPI.getDesignCutObstacles({"VSS", "DATA"});
  auto contains = [&](const std::string& name, const std::string& net, PlanarRect rect, int32_t spacing = 0) {
    return std::any_of(obstacles.begin(), obstacles.end(), [&](const auto& obstacle) {
      return obstacle.layer_name == name && obstacle.net_name == net && obstacle.rect == rect && obstacle.obs_spacing == spacing;
    });
  };
  bool passed = check(contains("V3", "", {1000, 2000, 1100, 2100}, 75) && contains("V3", "", {1200, 2000, 1300, 2100}, 75)
                          && contains("V4", "", {1000, 2000, 1300, 2100}),
                      "Only the component's matching cut pin must be removed from the blockage, preserving spacing");
  return check(obstacles.size() == 6 && contains("V3", "DATA", {455, 455, 545, 545}) && contains("V3", "VDD", {955, 455, 1045, 545})
                   && contains("V3", "VDD", {1355, 455, 1445, 545}) && FPI.getDesignCutObstacles({}).size() == 7,
               "Design cuts must include regular wires and all retained special via array members, excluding replaced special nets and metal")
         && passed;
}

bool testCutLayerRules(const std::string& directory)
{
  CutViaFixture fixture(directory);
  const std::vector<std::string> names{"V3", "V4"};
  bool passed = check(FPI.getPGViaCutLayerNames("M3", "M5") == names && FPI.getPGViaCutLayerNames("M5", "M3") == names
                          && FPI.getPGViaCutLayerNames("M4", "M5") == std::vector<std::string>{"V4"},
                      "Cut layers must follow technology order for either endpoint order");
  passed = check(FPI.getPGViaCutLayerNames("V3", "M5").empty() && FPI.getPGViaCutLayerNames("M3", "M3").empty()
                     && FPI.getPGViaCutLayerNames("missing", "M5").empty() && FPI.getCutLayerSpacing("M3") == 0 && FPI.getCutLayerSpacing("missing") == 0,
                 "Invalid endpoints and non-cut spacing queries must be harmless")
           && passed;

  auto add_spacing = [](idb::IdbLayerCut* cut, int32_t value, bool same_net) {
    auto* rule = new idb::IdbLayerCutSpacing(value);
    rule->set_has_same_net(same_net);
    cut->add_spacing(rule);
    return rule;
  };
  auto* v3 = fixture.cut("V3");
  passed = check(!idb::IdbLayerCutSpacing(100).get_has_same_net(), "An unset SAMENET flag must default to false") && passed;
  add_spacing(v3, 900, false)->set_adjacent_cuts(idb::IdbLayerCutSpacing::AdjacentCuts(3, 1200));
  add_spacing(v3, 800, true)->set_adjacent_cuts(idb::IdbLayerCutSpacing::AdjacentCuts(3, 1200));
  passed = check(FPI.getCutLayerSpacing("V3") == 0 && !FPI.getCutLayerSpacingRule("V3").has_same_net,
                 "ADJACENTCUTS alone must not set unconditional pair spacing or SAMENET")
           && passed;
  add_spacing(v3, 130, false);
  add_spacing(v3, 150, false);
  passed = check(FPI.getCutLayerSpacing("V3") == 150 && FPI.getCutLayerSpacing("V3", true) == 150,
                 "The strongest base spacing must apply to both nets without SAMENET")
           && passed;
  auto* same = add_spacing(v3, 150, true);
  passed = check(FPI.getCutLayerSpacingRule("V3").has_same_net, "SAMENET remains explicit even when it equals the base distance") && passed;
  same->set_spacing(120);
  passed = check(FPI.getCutLayerSpacing("V3") == 150 && FPI.getCutLayerSpacing("V3", true) == 120, "SAMENET must override only same-net spacing") && passed;
  auto segment = cutViaSegment("M4", 590);
  segment.set_via_height(160);
  const auto cuts = FPI.getPGViaCutShapes(segment);
  passed = check(cuts.size() == 3 && cuts[1].get_ll_x() - cuts[0].get_ll_x() == 210, "Via pitch must use the applicable spacing after conditional rules")
           && passed;

  using Table = idb::cutlayer::Lef58SpacingTable;
  auto* v4 = fixture.cut("V4");
  auto table = std::make_shared<Table>();
  Table::CutClass classes;
  classes.add_class_name1(Table::ClassName("C"));
  classes.add_class_name2(Table::ClassName("C"));
  classes.add_cut_spacing_row({Table::CutSpacing(135, 300)});
  table->set_cutclass(std::move(classes));
  Table::Prl prl;
  prl.set_prl(-40);
  table->set_prl(prl);
  auto interlayer = std::make_shared<Table>(*table);
  interlayer->set_layer(Table::Layer{});
  v4->add_lef58_spacing_table(interlayer);
  v4->add_lef58_spacing_table(std::make_shared<Table>());
  passed = check(FPI.getCutLayerSpacing("V4") == 0, "Empty and inter-layer tables must not supply a base spacing") && passed;
  v4->add_lef58_spacing_table(table);
  v4->add_lef58_spacing_table(interlayer);
  const auto limits = FPI.getCutLayerSpacingRule("V4");
  passed = check(limits.diff_net == 135 && limits.same_net == 135 && !limits.has_same_net && limits.prl == -40 && limits.prl_spacing == 300,
                 "The same-layer table must supply signed PRL, conditional spacing and base spacing")
           && passed;
  const auto ordinary = FPI.getCutLayerSpacingRule("V3");
  passed = check(ordinary.diff_net == 150 && ordinary.same_net == 120 && ordinary.has_same_net && ordinary.prl == -1 && ordinary.prl_spacing == -1,
                 "Ordinary cut spacing must leave PRL disabled")
           && passed;
  auto array = cutViaSegment("M5", 400);
  array.set_bottom_layer_name("M4");
  passed = check(FPI.getIDBViaGeometry(v4, array).cut_col_num == 1, "Parallel cuts must respect the LEF58 window when SAMENET is absent") && passed;
  add_spacing(v4, 0, true);
  passed = check(FPI.getCutLayerSpacingRule("V4").has_same_net && FPI.getIDBViaGeometry(v4, array).cut_col_num == 2,
                 "An explicit SAMENET rule supersedes the PRL window for internal cuts")
           && passed;
  return check(FPI.getCutLayerSpacing("V4") == 135 && FPI.getCutLayerSpacing("V4", true) == 0 && FPI.getCutLayerSpacingRule("V4").prl_spacing == 300,
               "LEF58 base spacing must coexist with explicit zero SAMENET and exclude the PRL spacing")
         && passed;
}

bool matchesStackCuts(const PGSegment& segment, const std::vector<InstancePinShape>& cuts, const std::vector<idb::IdbVia*>& stack)
{
  size_t idx = 0;
  for (auto* via : stack) {
    auto shape = via->get_cut_layer_shape();
    const int32_t dx = segment.get_start_x() - via->get_coordinate()->get_x();
    const int32_t dy = segment.get_start_y() - via->get_coordinate()->get_y();
    for (const auto* rect : shape.get_rect_list()) {
      if (idx >= cuts.size() || cuts[idx].get_layer_name() != shape.get_layer()->get_name() || cuts[idx].get_ll_x() != dx + rect->get_low_x()
          || cuts[idx].get_ll_y() != dy + rect->get_low_y() || cuts[idx].get_ur_x() != dx + rect->get_high_x()
          || cuts[idx].get_ur_y() != dy + rect->get_high_y()) {
        return false;
      }
      ++idx;
    }
  }
  return idx == cuts.size();
}

bool testViaCutPlans(const std::string& directory)
{
  CutViaFixture fixture(directory);
  auto* array = fixture.cut("V3")->get_array_spacing();
  array->set_cut_spacing(110);
  array->set_array_cut_num(1);
  array->set_array_value(0, 2, 300);
  auto single = cutViaSegment("M4", 800);
  auto multi = cutViaSegment("M5", 800);
  bool passed = check(FPI.getPGViaCutCount(single) == 4 && FPI.getPGViaCutCount(multi) == 20 && fixture.vias()->get_via_list().empty(),
                      "Counting must exclude patterned-out slots across the stack without publishing masters");
  const auto single_cuts = FPI.getPGViaCutShapes(single);
  const auto metals = FPI.getPGViaShapes(multi);
  const auto cuts = FPI.getPGViaCutShapes(multi);
  passed = check(fixture.vias()->get_via_list().empty(), "Metal and cut probes must never register via masters") && passed;
  passed = check(metals.size() == 4 && metals[0].get_layer_name() == "M3" && metals[1].get_layer_name() == "M4" && metals[2].get_layer_name() == "M4"
                     && metals[3].get_layer_name() == "M5",
                 "Routing-only consumers must receive both pads of each transition and no cuts")
           && passed;
  passed = check(single_cuts.size() == 4 && single_cuts[0].get_ll_x() == 655 && single_cuts[0].get_ll_y() == 1655
                     && single_cuts[3].get_ll_x() == 1055 && single_cuts[3].get_ll_y() == 2055,
                 "A 4x4 array with every second row and column omitted must have four occupied slots")
           && passed;
  auto* built = FPI.buildIDBVia("V3_800x800", fixture.cut("V3"), single);
  passed = check(built != nullptr && matchesStackCuts(single, single_cuts, {built}), "Single-layer preview must match the built PATTERN cuts") && passed;
  const auto stack = FPI.getPGViaStack(multi);
  passed = check(stack.size() == 2 && stack[0] == built && cuts.size() == 20 && cuts[3].get_layer_name() == "V3" && cuts[4].get_layer_name() == "V4"
                     && matchesStackCuts(multi, cuts, stack),
                 "M3-M5 must reuse V3 and match every V3 and V4 cut in the built stack")
           && passed;
  multi.set_start_coord(3500, 4400);
  passed = check(matchesStackCuts(multi, FPI.getPGViaCutShapes(multi), stack) && FPI.getPGViaStack(multi) == stack && fixture.vias()->get_num_via() == 2,
                 "A cached plan must translate to a new center without duplicating masters")
           && passed;
  multi.set_cut_layer_name("V3");
  return check(FPI.getPGViaCutCount(multi) == 0 && FPI.getPGViaCutShapes(multi).empty() && FPI.getPGViaShapes(multi).empty()
                   && FPI.getPGViaStack(multi).empty(),
               "An explicit single cut layer must not select a cached multi-layer stack")
         && passed;
}

idb::IdbVia* addFixedV3(CutViaFixture& fixture, int32_t second_x, int32_t second_y)
{
  auto* existing = fixture.vias()->add_via("V3_400x400");
  existing->set_coordinate(120, 240);
  auto* master = existing->get_instance();
  master->set_type_fixed();
  auto fixed = [&](const std::string& name) {
    auto* layer = master->add_fixed(name);
    layer->set_layer(fixture.lef.get_layout()->get_layers()->find_layer(name));
    return layer;
  };
  fixed("M3")->add_rect(-185, -180, 185, 180);
  auto* cut = fixed("V3");
  cut->add_rect(-145, -145, -55, -55);
  cut->add_rect(second_x, second_y, second_x + 90, second_y + 90);
  fixed("M4")->add_rect(-185, -180, 185, 180);
  master->set_via_shape();
  return existing;
}

bool testExistingViaCuts(const std::string& directory)
{
  CutViaFixture fixture(directory);
  auto segment = cutViaSegment("M4", 400);
  auto* existing = addFixedV3(fixture, 55, 55);
  const auto cuts = FPI.getPGViaCutShapes(segment);
  const auto stack = FPI.getPGViaStack(segment);
  bool passed = check(stack.size() == 1 && stack[0] == existing && cuts.size() == 2 && cuts[0].get_ll_x() == 855 && cuts[1].get_ur_y() == 2145
                          && matchesStackCuts(segment, cuts, stack) && fixture.vias()->get_num_via() == 1,
                      "A compatible sparse DEF via must supply its actual cuts relative to the requested center");
  idb::IdbDefService other(fixture.lef.get_layout());
  dmInst->set_idb_def_service(&other);
  const auto fresh_cuts = FPI.getPGViaCutShapes(segment);
  const auto fresh_stack = FPI.getPGViaStack(segment);
  passed = check(fresh_cuts.size() == 4 && fresh_stack.size() == 1 && fresh_stack[0] != existing && matchesStackCuts(segment, fresh_cuts, fresh_stack),
                 "Switching DEF designs on one layout must invalidate cached cut geometry and via pointers")
           && passed;
  dmInst->set_idb_def_service(&fixture.def);
  return passed;
}

bool testFixedViaSpacing(const std::string& directory)
{
  CutViaFixture fixture(directory);
  auto segment = cutViaSegment("M4", 400);
  auto* layer = fixture.cut("V3");
  layer->add_spacing(new idb::IdbLayerCutSpacing(140));
  auto* same = new idb::IdbLayerCutSpacing(50);
  same->set_has_same_net(true);
  layer->add_spacing(same);
  bool passed = true;
  for (const auto& [gap, spacing] : std::vector<std::pair<int32_t, int32_t>>{{-10, 0}, {0, 0}, {1, 0}, {49, 50}, {50, 50}}) {
    fixture.vias()->reset();
    same->set_spacing(spacing);
    auto* fixed = addFixedV3(fixture, -55 + gap, -145);
    const bool legal = gap > 0 && gap >= spacing;
    const auto count = FPI.getPGViaCutCount(segment);
    const auto cuts = FPI.getPGViaCutShapes(segment);
    passed = check(count == (legal ? 2u : 4u) && cuts.size() == count && fixture.vias()->get_num_via() == 1,
                   "Count and preview must reject overlapping, touching and underspaced fixed cuts")
             && passed;
    const auto stack = FPI.getPGViaStack(segment);
    passed = check(stack.size() == 1 && matchesStackCuts(segment, cuts, stack) && fixture.vias()->find_via("V3_400x400") == fixed
                       && (legal ? stack[0] == fixed : stack[0] != fixed && stack[0]->get_name() == "V3_400x400_IFP_1"),
                   "Only a fixed master meeting same-net spacing may be reused")
             && passed;
  }
  return passed;
}

bool testViaCacheReset(const std::string& directory)
{
  CutViaFixture fixture(directory);
  auto segment = cutViaSegment("M4", 400);
  auto* vias = fixture.vias();
  auto large = cutViaSegment("M4", 1000000);
  bool passed = check(FPI.getPGViaCutCount(large) == 25000000 && vias->get_num_via() == 0, "Large unpatterned arrays must support count-only probes");
  passed = check(FPI.getPGViaCutShapes(segment).size() == 4 && vias->get_num_via() == 0, "Initial preview must use the regular 2x2 array") && passed;
  auto* sparse = addFixedV3(fixture, 55, 55);
  passed = check(FPI.getPGViaCutCount(segment) == 2 && FPI.getPGViaCutShapes(segment).size() == 2 && FPI.getPGViaStack(segment) == std::vector{sparse},
                 "A sparse master inserted after a preview must supersede cached generated cuts")
           && passed;
  vias->reset();
  const auto cuts = FPI.getPGViaCutShapes(segment);
  passed = check(cuts.size() == 4 && FPI.getPGViaCutCount(segment) == 4 && vias->get_via_list().empty(), "Reset must discard the old sparse geometry")
           && passed;
  const auto rebuilt = FPI.getPGViaStack(segment);
  passed = check(rebuilt.size() == 1 && vias->get_via_list() == rebuilt && matchesStackCuts(segment, cuts, rebuilt),
                 "After an in-place reset the stack must contain only newly registered live masters")
           && passed;
  vias->reset();
  auto* replacement = addFixedV3(fixture, 55, -145);
  const auto replaced = FPI.getPGViaCutShapes(segment);
  return check(replaced.size() == 2 && replaced.back().get_ll_y() == 1855 && FPI.getPGViaStack(segment) == std::vector{replacement},
               "A same-size reset and refill must also refresh both the pointer and the cut positions")
         && passed;
}

bool testViaRuleCache(const std::string& directory)
{
  CutViaFixture fixture(directory);
  auto segment = cutViaSegment("M5", 800);
  auto* layer = fixture.cut("V4");
  auto* spacing = new idb::IdbLayerCutSpacing(110);
  layer->add_spacing(spacing);
  auto matches = [&](size_t count) {
    return FPI.getPGViaCutCount(segment) == count && FPI.getPGViaCutShapes(segment).size() == count && fixture.vias()->get_via_list().empty();
  };
  bool passed = check(matches(32) && FPI.getPGViaMinSpan("M3", "M5") == 170, "Both unmodified layers must have a full 4x4 array");
  auto* array = layer->get_array_spacing();
  array->set_cut_spacing(110);
  array->set_array_cut_num(1);
  array->set_array_value(0, 2, 300);
  passed = check(matches(20), "A new upper-layer PATTERN must replace the cached dense preview") && passed;
  array->set_array_value(0, 2, 110);
  passed = check(matches(32), "Editing the same ARRAYSPACING entry must restore the dense preview") && passed;
  spacing->set_spacing(160);
  passed = check(matches(25), "Editing the cut spacing in place must recompute the upper transition") && passed;
  auto* rule = layer->get_via_rule();
  rule->set_spacing(350, 350);
  passed = check(matches(20), "Changing the via rule pitch must invalidate cached counts and shapes") && passed;
  rule->get_enclosure_bottom()->set_overhang_1(200);
  rule->get_enclosure_bottom()->set_overhang_2(200);
  passed = check(matches(17) && FPI.getPGViaMinSpan("M3", "M5") == 490, "An enclosure edit must update the fit and the minimum usable span") && passed;

  const auto before = FPI.getPGViaStack(segment);
  auto* lower = fixture.cut("V3")->get_array_spacing();
  lower->set_cut_spacing(110);
  lower->set_array_cut_num(1);
  lower->set_array_value(0, 2, 300);
  const auto cuts = FPI.getPGViaCutShapes(segment);
  const auto after = FPI.getPGViaStack(segment);
  return check(before.size() == 2 && after.size() == 2 && before[0] != after[0] && before[1] == after[1] && cuts.size() == 5
                   && FPI.getPGViaCutCount(segment) == 5 && matchesStackCuts(segment, cuts, after),
               "A published dense master must not hide a newly required cut pattern")
         && passed;
}

bool testFixedViaGrid(const std::string& directory)
{
  CutViaFixture fixture(directory);
  fixture.lef.get_layout()->set_manufacture_grid(5);
  auto segment = cutViaSegment("M4", 400);
  bool passed = true;
  for (const auto& [x, y] : std::vector<std::pair<int32_t, int32_t>>{{54, 55}, {55, 54}, {55, 55}}) {
    fixture.vias()->reset();
    auto* fixed = addFixedV3(fixture, x, y);
    const bool aligned = x == 55 && y == 55;
    const auto cuts = FPI.getPGViaCutShapes(segment);
    const auto count = FPI.getPGViaCutCount(segment);
    const auto stack = FPI.getPGViaStack(segment);
    passed = check(count == (aligned ? 2u : 4u) && cuts.size() == count && stack.size() == 1 && matchesStackCuts(segment, cuts, stack)
                       && (aligned ? stack[0] == fixed : stack[0] != fixed && stack[0]->get_name() == "V3_400x400_IFP_1"),
                   "Only a fixed via with every cut edge on the manufacturing grid may be reused")
             && passed;
  }
  return passed;
}

bool testCutGrid(const std::string& directory)
{
  CutViaFixture fixture(directory);
  fixture.lef.get_layout()->set_manufacture_grid(5);
  auto* rule = fixture.cut("V3")->get_via_rule();
  rule->set_spacing(205, 203);
  bool passed = true;
  for (const auto& [size, expected] : std::vector<std::pair<int32_t, size_t>>{{400, 4}, {365, 1}, {600, 9}, {405, 4}}) {
    if (size == 405) {
      // Odd cut size in grid units needs an odd pitch for a two-cut span.
      rule->set_cut_rect(-45, -45, 50, 50);
      rule->set_spacing(200, 200);
    }
    auto segment = cutViaSegment("M4", size);
    const auto count = FPI.getPGViaCutCount(segment);
    const auto cuts = FPI.getPGViaCutShapes(segment);
    const auto stack = FPI.getPGViaStack(segment);
    passed = check(count == expected && cuts.size() == count && stack.size() == 1 && matchesStackCuts(segment, cuts, stack),
                   "Odd pitch parity must retain the largest centered array that fits the footprint")
             && passed;
    for (const auto& cut : cuts) {
      passed = check(cut.get_ll_x() % 5 == 0 && cut.get_ll_y() % 5 == 0 && cut.get_ur_x() % 5 == 0 && cut.get_ur_y() % 5 == 0,
                     "All four cut edges must lie on the manufacturing grid")
               && passed;
    }
  }
  return passed;
}

bool testViaNameCollisions(const std::string& directory)
{
  CutViaFixture fixture(directory);
  auto segment = cutViaSegment("M4", 400);
  auto smaller = cutViaSegment("M4", 200);
  auto* v3 = fixture.cut("V3");
  auto* wrong_layer = FPI.buildIDBVia("V3_400x400", fixture.cut("V4"), segment);
  auto* wrong_size = FPI.buildIDBVia("V3_400x400_IFP_1", v3, smaller);
  auto* wrong_rule = FPI.buildIDBVia("V3_400x400_IFP_2", v3, segment);
  if (!check(wrong_layer && wrong_size && wrong_rule, "Collision fixture must contain three existing DEF masters")) {
    return false;
  }
  wrong_rule->get_instance()->get_master_generate()->set_rule_name("UNRELATED");
  const auto cuts = FPI.getPGViaCutShapes(segment);
  bool passed = check(fixture.vias()->get_num_via() == 3 && cuts.size() == 4 && cuts[0].get_layer_name() == "V3",
                      "A probe must ignore incompatible names without modifying DEF");
  const auto stack = FPI.getPGViaStack(segment);
  passed = check(stack.size() == 1 && stack[0] != wrong_layer && stack[0] != wrong_size && stack[0] != wrong_rule && matchesStackCuts(segment, cuts, stack)
                     && FPI.getIDBVia(v3, segment) == stack[0] && FPI.buildIDBVia("V3_400x400", v3, segment) == stack[0] && fixture.vias()->get_num_via() == 4,
                 "Stack and direct builders must agree on one compatible master after name collisions")
           && passed;
  return check(fixture.vias()->find_via("V3_400x400") == wrong_layer && wrong_layer->get_cut_layer_shape().get_layer() == fixture.cut("V4")
                   && wrong_size->get_cut_layer_shape().get_rect_list_num() == 1
                   && wrong_rule->get_instance()->get_master_generate()->get_rule_name() == "UNRELATED",
               "Existing DEF masters must survive name collisions unchanged")
         && passed;
}

bool testFailedUpperTransition(const std::string& directory)
{
  CutViaFixture fixture(directory);
  auto segment = cutViaSegment("M5", 400);
  auto* vias = fixture.vias();
  vias->add_via("UNRELATED");
  const auto before = vias->get_via_list();
  fixture.cut("V4")->get_via_rule()->get_layer_top()->set_area(200000);
  bool passed = check(FPI.getIDBViaGeometry(fixture.cut("V3"), segment).cut_row_num > 0 && FPI.getIDBViaGeometry(fixture.cut("V4"), segment).cut_row_num == 0,
                      "Only the upper transition should fail the AREA rule");
  passed = check(FPI.getPGViaStack(segment).empty() && vias->get_via_list() == before && vias->get_num_via() == before.size(),
                 "Failing the upper transition must not publish the valid lower master")
           && passed;
  return check(FPI.getPGViaCutCount(segment) == 0 && FPI.getPGViaShapes(segment).empty() && FPI.getPGViaCutShapes(segment).empty()
                   && vias->get_via_list() == before,
               "Neither geometry query may expose a partial stack")
         && passed;
}

bool testActualViaOverlap(const std::string& directory)
{
  initPlacementHaloFixture(directory);
  addLine("VDD", "MET4", PGSegmentType::kStripe, 150000, 819500, 150000, 900000, 1000);
  addLine("VDD", "MET5", PGSegmentType::kStripe, 0, 819000, 400000, 819000, 1000);
  addConnect("MET4", "MET5");
  FPPG.generate();
  bool passed = check(!hasVia("VDD", "MET4", "MET5", 150000, 819000), "Zero-overlap via must not be generated");

  initPlacementHaloFixture(directory);
  addLine("VDD", "MET4", PGSegmentType::kStripe, 150000, 818500, 150000, 900000, 1000);
  addLine("VDD", "MET5", PGSegmentType::kStripe, 0, 819000, 400000, 819000, 1000);
  addConnect("MET4", "MET5");
  FPPG.generate();
  passed = check(hasVia("VDD", "MET4", "MET5", 150000, 819000), "Positive-overlap via must be generated") && passed;
  return passed;
}

bool testOverlappingViaStacks(const std::string& directory)
{
  initPlacementHaloFixture(directory);
  addVia("VDD", "MET1", "MET2", 10000, 10000, 1000, 160);
  addVia("VDD", "MET1", "MET2", 10000, 9960, 1000, 100);
  FPDM.getDatabase().get_pg_segment_list().back().mark_followpin_via();
  addVia("VDD", "MET4", "MET5", 20000, 20000, 1000, 1000);
  addVia("VDD", "MET4", "MET5", 20250, 20000, 500, 1000);
  FPPG.generate();

  int32_t via1_count = 0;
  int32_t via4_count = 0;
  for (PGSegment& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_type() != PGSegmentType::kVia) {
      continue;
    }
    if (segment.get_bottom_layer_name() == "MET1" && segment.get_top_layer_name() == "MET2") {
      ++via1_count;
      if (!check(segment.get_via_width() == 1000 && segment.get_via_height() == 170 && segment.get_start_x() == 10000 && segment.get_start_y() == 9995
                     && segment.is_followpin_via(),
                 "Overlapping VIA1 stacks must merge to their union and preserve followpin-via flag")) {
        return false;
      }
    } else if (segment.get_bottom_layer_name() == "MET4" && segment.get_top_layer_name() == "MET5") {
      ++via4_count;
      if (!check(segment.get_via_width() == 1000 && segment.get_via_height() == 1000 && segment.get_start_x() == 20000 && segment.get_start_y() == 20000,
                 "Contained VIA4 stack must merge into the enclosing stack")) {
        return false;
      }
    }
  }
  return check(via1_count == 1, "Expected one merged VIA1 stack") && check(via4_count == 1, "Expected one merged VIA4 stack");
}

bool testViaMergeObstacles(const std::string& directory)
{
  bool passed = true;
  for (const bool use_obs : {false, true}) {
    initPlacementHaloFixture(directory);
    auto& db = FPDM.getDatabase();
    addVia("VDD", "MET4", "MET5", 10000, 10000, 1000, 200);
    addVia("VDD", "MET4", "MET5", 10000, 10200, 500, 400);
    // The obstacle is outside both individual footprints and inside their bounding box.
    if (use_obs) {
      auto& master = db.get_cell_master_map()["OBS_PAD"];
      master.set_pad(true);
      auto& obs = master.get_obstruction_shapes().emplace_back();
      obs.set_layer_name("MET5");
      obs.set_rect(0, 0, 100, 100);
      auto& cell = db.get_instance_list().emplace_back();
      cell.set_name("obs");
      cell.set_master_name("OBS_PAD");
      cell.set_coord(10350, 10250);
      cell.set_width(100);
      cell.set_height(100);
      cell.set_orient(PlacementOrientation::kN);
      cell.set_placed(true);
    } else {
      addLine("VSS", "MET5", PGSegmentType::kIoWire, 10350, 10300, 10450, 10300, 100);
    }
    FPPG.generate();
    passed = check(hasVia("VDD", "MET4", "MET5", 10000, 10000) && hasVia("VDD", "MET4", "MET5", 10000, 10200),
                   use_obs ? "Via merge must respect cell OBS" : "Via merge must avoid a cross-net short")
             && passed;
  }
  return passed;
}

bool testMacroCrossingViaLandings(const std::string& directory)
{
  auto* previous_lef = dmInst->get_idb_lef_service();
  auto* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();

  addIDBViaRule(lef, "M99", "VIA_MACRO_TEST", "M10");
  auto* cut = static_cast<idb::IdbLayerCut*>(lef.get_layout()->get_layers()->find_layer("VIA_MACRO_TEST"));
  auto* rule = cut->get_via_rule();
  rule->set_cut_rect(-360, -360, 360, 360);
  rule->set_spacing(2000, 2000);
  rule->get_enclosure_bottom()->set_overhang_1(200);
  rule->get_enclosure_bottom()->set_overhang_2(100);
  rule->get_enclosure_top()->set_overhang_1(1000);
  rule->get_enclosure_top()->set_overhang_2(40);

  initFixture(directory);
  FPDM.getConfig().pg_require_connected_pins = false;
  addConnect("M99", "M10");
  addLine("VDD_A", "M10", PGSegmentType::kStripe, 10000, 3000, 10000, 25000, 12000);

  Instance macro;
  macro.set_name("macro");
  macro.set_macro(true);
  macro.set_placed(true);
  macro.set_bounding_rect(3000, 2300, 21000, 17000);
  InstancePinShape pin;
  pin.set_pin_name("PWR");
  pin.set_layer_name("M99");
  pin.set_rect(13800, 9500, 19000, 11500);
  macro.get_pin_shape_list().push_back(pin);
  pin.set_port_idx(1);
  pin.set_rect(13800, 13000, 19000, 13600);
  macro.get_pin_shape_list().push_back(pin);
  pin.set_port_idx(2);
  pin.set_rect(15400, 15000, 20500, 17000);
  macro.get_pin_shape_list().push_back(pin);
  pin.set_port_idx(3);
  pin.set_rect(3000, 5500, 17000, 7500);
  macro.get_pin_shape_list().push_back(pin);
  pin.set_port_idx(4);
  pin.set_rect(3000, 2300, 17000, 4300);
  macro.get_pin_shape_list().push_back(pin);
  FPDM.getDatabase().get_instance_name_to_idx_map()[macro.get_name()] = static_cast<int32_t>(FPDM.getDatabase().get_instance_list().size());
  FPDM.getDatabase().get_instance_list().push_back(macro);

  FPPG.generate();
  bool passed = check(def.get_design()->get_via_list()->get_via_list().empty(), "Speculative macro crossing probes must not register unused VIAS masters");
  passed = check(hasVia("VDD_A", "M99", "M10", 14640, 10500), "A narrow macro pin must connect where both via enclosures fit") && passed;
  std::vector<std::pair<int32_t, size_t>> arrays;
  for (auto& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_type() == PGSegmentType::kVia) {
      passed = check(segment.is_macro_pin_via(), "Every macro crossing via must be protected from via-stack merging") && passed;
      const auto stack = FPI.getPGViaStack(segment);
      if (stack.size() == 1) {
        arrays.emplace_back(segment.get_start_y() / 2000, stack.front()->get_cut_layer_shape().get_rect_list().size());
      }
    }
  }
  std::sort(arrays.begin(), arrays.end());
  passed = check(arrays == std::vector<std::pair<int32_t, size_t>>{{1, 5}, {3, 6}, {5, 1}},
                 "Macro crossings must pack six cuts in the stripe body, five at the tip, and one at the narrow edge")
           && passed;

  FPInterface::destroyInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

bool testOffCenterMacroViaPreservesStripeEnd(const std::string& directory)
{
  auto* previous_lef = dmInst->get_idb_lef_service();
  auto* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();

  // Asymmetric upper-layer via rule (cut 360x360, pitch 1000, bottom 100/50, top 500/20).
  addIDBViaRule(lef, "M99", "VIA_UPPER", "M10");
  lef.get_layout()->set_manufacture_grid(1);
  auto* cut = static_cast<idb::IdbLayerCut*>(lef.get_layout()->get_layers()->find_layer("VIA_UPPER"));
  auto* rule = cut->get_via_rule();
  rule->set_cut_rect(-180, -180, 180, 180);
  rule->set_spacing(1000, 1000);
  rule->get_enclosure_bottom()->set_overhang_1(100);
  rule->get_enclosure_bottom()->set_overhang_2(50);
  rule->get_enclosure_top()->set_overhang_1(500);
  rule->get_enclosure_top()->set_overhang_2(20);

  initFixture(directory);
  FPDM.getDatabase().set_micron_dbu(1000);
  FPDM.getDatabase().set_manufacture_grid(1);
  FPDM.getDatabase().get_core().set_rect(140000, 140000, 20205000, 320000);
  FPDM.getConfig().pg_require_connected_pins = false;
  addConnect("M99", "M10");

  // Off-center edge stripe (685 DBU overlap -> VIA_UPPER_460x1360 at x=20037657) and
  // full-body stripe (6000 DBU overlap -> VIA_UPPER_6000x1360 at x=20067000).
  addLine("VDD_A", "M10", PGSegmentType::kStripe, 20035000, 140000, 20035000, 320000, 6000);
  FPDM.getDatabase().get_pg_segment_list().back().set_generated(true);
  addLine("VDD_A", "M10", PGSegmentType::kStripe, 20067000, 140000, 20067000, 320000, 6000);
  FPDM.getDatabase().get_pg_segment_list().back().set_generated(true);

  Instance macro;
  macro.set_name("u_macro_edge");
  macro.set_macro(true);
  macro.set_placed(true);
  macro.set_bounding_rect(20034800, 140000, 20205000, 310600);
  InstancePinShape pin;
  pin.set_pin_name("PWR");
  pin.set_layer_name("M99");
  pin.set_rect(20037315, 142500, 20198285, 143500);
  macro.get_pin_shape_list().push_back(pin);
  pin.set_rect(20037315, 302500, 20198285, 303500);
  macro.get_pin_shape_list().push_back(pin);
  FPDM.getDatabase().get_instance_name_to_idx_map()[macro.get_name()] = static_cast<int32_t>(FPDM.getDatabase().get_instance_list().size());
  FPDM.getDatabase().get_instance_list().push_back(macro);

  FPPG.generate();

  bool passed = check(def.get_design()->get_via_list()->get_via_list().empty(), "Generating macro crossings must not leak rejected candidate via masters");
  int32_t edge_begin = -1;
  int32_t edge_end = -1;
  int32_t body_begin = -1;
  int32_t body_end = -1;
  int32_t via_count = 0;
  for (auto& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_type() == PGSegmentType::kStripe && segment.get_layer_name() == "M10") {
      if (segment.get_start_x() == 20035000) {
        edge_begin = segment.get_start_y();
        edge_end = segment.get_end_y();
      } else if (segment.get_start_x() == 20067000) {
        body_begin = segment.get_start_y();
        body_end = segment.get_end_y();
      }
    } else if (segment.get_type() == PGSegmentType::kVia) {
      ++via_count;
      passed = check(segment.is_macro_pin_via(), "All macro crossing vias must carry the macro-pin-via flag") && passed;
    }
  }
  passed = check(via_count == 4, "Expected four macro crossing vias across both stripes") && passed;
  passed = check(edge_begin == 142320 && edge_end == 303680, "Trimming must retain the full top-layer enclosure of off-center macro vias at both stripe ends")
           && passed;
  passed = check(body_begin == 142320 && body_end == 303680, "Trimming must retain the full top-layer enclosure of centered 6-cut macro vias at both stripe ends")
           && passed;

  // Directly verify adjustPGLineSegmentListByViaEnclosure also rescues an
  // off-center stripe whose endpoints were stopped at the via centers.
  for (auto& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_type() == PGSegmentType::kStripe && segment.get_layer_name() == "M10" && segment.get_start_x() == 20035000) {
      segment.set_start_y(143000);
      segment.set_end_y(303000);
    }
  }
  FPI.resetPGViaAdjustment();
  FPI.adjustPGLineSegmentListByViaEnclosure();
  for (auto& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_type() == PGSegmentType::kStripe && segment.get_layer_name() == "M10" && segment.get_start_x() == 20035000) {
      passed
          = check(segment.get_start_y() == 142320 && segment.get_end_y() == 303680, "Enclosure adjustment must extend stripes for off-center vias") && passed;
    }
  }

  // A narrow via pad clears the foreign wire, but the full stripe would not.
  auto& segments = FPDM.getDatabase().get_pg_segment_list();
  addLine("VSS_B", "M10", PGSegmentType::kStripe, 20032500, 142000, 20032500, 142700, 400);
  for (auto& line : segments) {
    if (line.is_line() && line.get_start_x() == 20035000) {
      line.set_start_y(303000);
      line.set_end_y(143000);
    }
  }
  FPI.resetPGViaAdjustment();
  FPI.adjustPGLineSegmentListByViaEnclosure();
  for (const auto& line : segments) {
    if (line.is_line() && line.get_start_x() == 20035000) {
      passed = check(line.get_end_y() == 143000 && line.get_start_y() == 303680,
                     "A blocked increment must preserve the clipped endpoint and allow the opposite end to grow") && passed;
    }
  }
  segments.pop_back();
  FPI.resetPGViaAdjustment();

  def.get_design()->get_special_net_list()->add_net("VDD_A");
  FPI.outputPGSegmentList();
  std::set<std::string> exported_vias;
  for (auto* via : def.get_design()->get_via_list()->get_via_list()) {
    exported_vias.insert(via->get_name());
  }
  passed = check(exported_vias == std::set<std::string>{"VIA_UPPER_460x1360", "VIA_UPPER_6000x1360"},
                 "Exported VIAS list must contain only the committed macro via masters without rejected probes")
           && passed;

  FPInterface::destroyInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

bool testLayerCrossingViaFitsWithinStripes(const std::string& directory)
{
  auto* previous_lef = dmInst->get_idb_lef_service();
  auto* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();

  // Asymmetric upper-layer via rule: cut 360x360, pitch 1000, bottom 100/50, top 500/20.
  addIDBViaRule(lef, "M99", "VIA_UPPER", "M10");
  lef.get_layout()->set_manufacture_grid(5);
  auto* cut = static_cast<idb::IdbLayerCut*>(lef.get_layout()->get_layers()->find_layer("VIA_UPPER"));
  auto* rule = cut->get_via_rule();
  rule->set_cut_rect(-180, -180, 180, 180);
  rule->set_spacing(1000, 1000);
  rule->get_enclosure_bottom()->set_overhang_1(100);
  rule->get_enclosure_bottom()->set_overhang_2(50);
  rule->get_enclosure_top()->set_overhang_1(500);
  rule->get_enclosure_top()->set_overhang_2(20);

  initFixture(directory);
  FPDM.getDatabase().set_micron_dbu(1000);
  FPDM.getDatabase().set_manufacture_grid(5);
  FPDM.getDatabase().get_core().set_rect(100000, 100000, 600000, 1800000);
  addConnect("M99", "M10");

  // Vertical M10 stripe [368000, 374000] x [1500000, 1717500] (width 6000) crossed by:
  // 1) y=1605000: 1000x1000 right-edge overlap
  // 2) y=1621000: 500x1000 tight right-edge overlap (requires rotated bottom + top enclosure)
  // 3) y=1717000: 1000x1000 flush at the top end of M10 (requires center shifting inside both stripes)
  // 4) y=1650000: 995 DBU of overlap has an off-grid midpoint, so the via center must snap.
  addLine("VSS_B", "M10", PGSegmentType::kStripe, 371000, 1500000, 371000, 1717500, 6000);
  addLine("VSS_B", "M99", PGSegmentType::kStripe, 373000, 1605000, 500000, 1605000, 1000);
  addLine("VSS_B", "M99", PGSegmentType::kStripe, 373500, 1621000, 500000, 1621000, 1000);
  addLine("VSS_B", "M99", PGSegmentType::kStripe, 373000, 1717000, 500000, 1717000, 1000);
  addLine("VSS_B", "M99", PGSegmentType::kStripe, 373005, 1650000, 500000, 1650000, 1000);

  FPPG.generate();

  std::vector<PGSegment> lines;
  std::vector<PGSegment> vias;
  for (const PGSegment& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.is_line()) {
      lines.push_back(segment);
    } else if (segment.get_type() == PGSegmentType::kVia) {
      vias.push_back(segment);
    }
  }

  bool passed = check(vias.size() == 4, "All four partial stripe crossings must receive legal vias");
  bool found_edge_crossing_via = false;
  for (PGSegment& via : vias) {
    passed = check(via.get_start_x() % 5 == 0 && via.get_start_y() % 5 == 0, "Each crossing via must land on the 5 DBU manufacturing grid") && passed;
    if (via.get_start_x() == 373500 && via.get_start_y() == 1605000) {
      found_edge_crossing_via = true;
      passed = check(via.get_via_width() == 1000 && via.get_via_height() == 1360,
                     "1000x1000 right-edge crossing must orient the asymmetric top enclosure along the vertical stripe")
               && passed;
    }
    const auto shapes = FPI.getPGViaShapes(via);
    passed = check(shapes.size() == 2, "Each crossing via must resolve both bottom and top enclosure shapes") && passed;
    for (const auto& shape : shapes) {
      bool contained = false;
      for (const auto& line : lines) {
        if (line.get_net_name() == via.get_net_name() && line.get_layer_name() == shape.get_layer_name() && line.get_ll_x() <= shape.get_ll_x()
            && shape.get_ur_x() <= line.get_ur_x() && line.get_ll_y() <= shape.get_ll_y() && shape.get_ur_y() <= line.get_ur_y()) {
          contained = true;
          break;
        }
      }
      passed = check(contained, "Every via enclosure must stay strictly inside its landing stripe without lateral or end overhang") && passed;
    }
  }
  passed = check(found_edge_crossing_via, "Expected centered 1000x1360 via at the 1000x1000 right-edge crossing") && passed;

  FPInterface::destroyInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

bool testIoWireSkipsLayerVia(const std::string& directory)
{
  idb::IdbLefService* previous_lef = dmInst->get_idb_lef_service();
  idb::IdbDefService* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();

  addIDBViaRule(lef, "M99", "VIA_IO_TEST", "M10");
  initFixture(directory);
  addConnect("M99", "M10");

  // A crossing IO wire must stay a same-layer connection.
  addLine("VDD_A", "M99", PGSegmentType::kStripe, 1000, 10000, 20000, 10000, 1000);
  addLine("VDD_A", "M10", PGSegmentType::kIoWire, 10000, 9000, 10000, 11000, 1000);
  // A regular stripe crossing still receives its layer-connect via.
  addLine("VSS_B", "M99", PGSegmentType::kStripe, 1000, 5000, 20000, 5000, 1000);
  addLine("VSS_B", "M10", PGSegmentType::kStripe, 15000, 4000, 15000, 6000, 1000);

  FPPG.generate();

  bool io_via = false;
  bool regular_via = false;
  for (PGSegment& segment : FPDM.getDatabase().get_pg_segment_list()) {
    if (segment.get_type() != PGSegmentType::kVia) {
      continue;
    }
    const bool crosses = (segment.get_bottom_layer_name() == "M99" && segment.get_top_layer_name() == "M10")
                         || (segment.get_bottom_layer_name() == "M10" && segment.get_top_layer_name() == "M99");
    if (!crosses) {
      continue;
    }
    io_via = io_via || segment.get_net_name() == "VDD_A";
    regular_via = regular_via || segment.get_net_name() == "VSS_B";
  }

  bool passed = check(!io_via, "Layer connect must not insert vias on IO-core connection wires");
  passed = check(regular_via, "Layer connect must keep vias for regular PG stripe crossings") && passed;

  FPInterface::destroyInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

}  // namespace

bool testPDNVias(const std::string& directory)
{
  bool passed = true;
  passed = testCutObstructions(directory) && passed;
  passed = testPinCutImport(directory) && passed;
  passed = testDesignCutObstacles(directory) && passed;
  passed = testCutLayerRules(directory) && passed;
  passed = testViaCutPlans(directory) && passed;
  passed = testExistingViaCuts(directory) && passed;
  passed = testFixedViaSpacing(directory) && passed;
  passed = testViaCacheReset(directory) && passed;
  passed = testViaRuleCache(directory) && passed;
  passed = testFixedViaGrid(directory) && passed;
  passed = testCutGrid(directory) && passed;
  passed = testViaNameCollisions(directory) && passed;
  passed = testFailedUpperTransition(directory) && passed;
  passed = testActualViaOverlap(directory) && passed;
  passed = testOverlappingViaStacks(directory) && passed;
  passed = testViaMergeObstacles(directory) && passed;
  passed = testMacroCrossingViaLandings(directory) && passed;
  passed = testOffCenterMacroViaPreservesStripeEnd(directory) && passed;
  passed = testLayerCrossingViaFitsWithinStripes(directory) && passed;
  passed = testIoWireSkipsLayerVia(directory) && passed;
  return passed;
}

namespace {

bool checkPGExport(const std::string& directory, idb::IdbLefService& lef, idb::IdbDefService& def, int32_t rail_width)
{
  idb::IdbDesign* design = def.get_design();
  design->set_design_name("PG_EXPORT");
  design->get_units()->set_microns_dbu(1000);
  lef.get_layout()->get_units()->set_microns_dbu(1000);
  lef.get_layout()->get_die()->add_point(0, 0);
  lef.get_layout()->get_die()->add_point(30000, 30000);
  for (std::string name : {"VDD_A", "VSS_B", "DATA"}) {
    design->get_net_list()->add_net(name, idb::IdbConnectType::kSignal);
  }

  idb::IdbCellMaster* master = lef.get_layout()->get_cell_master_list()->set_cell_master("TEST_MACRO");
  master->set_type("BLOCK");
  master->set_width(1000);
  master->set_height(1000);
  master->add_term("PWR");
  idb::IdbInstance* macro = design->get_instance_list()->add_instance("macro");
  macro->set_cell_master(master);
  macro->set_orient(idb::IdbOrient::kN_R0);
  macro->set_status_fixed();
  macro->set_coodinate(24000, 24000);
  idb::IdbRouteHalo* route_halo = macro->set_route_halo();
  route_halo->set_route_distance(100);
  route_halo->set_layer_bottom(lef.get_layout()->get_layers()->find_layer("M99"));
  route_halo->set_layer_top(lef.get_layout()->get_layers()->find_layer("M10"));

  // Verilog may connect a supply pin as an ordinary wire.  The shadow NETS
  // entry must be removed once the PG net owns that terminal.
  design->connectInstancePinToNet("macro", "PWR", "VDD_A");
  for (PGNet& pg_net : FPDM.getDatabase().get_pg_net_list()) {
    if (pg_net.get_name() == "VDD_A") {
      pg_net.add_instance_pin("macro", "PWR");
    }
  }

  FPI.outputPGNetList();
  FPI.outputPGNetList();
  bool passed = check(design->get_net_list()->get_num() == 1 && design->get_net_list()->find_net("DATA") != nullptr
                          && design->get_net_list()->find_net("VDD_A") == nullptr,
                      "PG export must remove empty and fully covered shadow nets and preserve unrelated signal nets")
                && check(design->get_special_net_list()->get_num() == 2, "Repeated PG binding must not duplicate special nets");
  idb::IdbSpecialNet* exported_power = design->get_special_net_list()->find_net("VDD_A");
  passed = check(exported_power != nullptr && exported_power->get_instance_pin_list()->contains("PWR", "macro"),
                 "Covered shadow terminal must survive on the exported SPECIALNETS net")
           && passed;
  for (PGSegment& segment : FPDM.getDatabase().get_pg_segment_list()) {
    segment.set_generated(true);
  }
  FPI.outputPGSegmentList();
  std::string path = directory + "/pg_export.def";
  idb::DefWrite writer(&def);
  passed = check(writer.writeDb(path.c_str()), "PG regression DEF must be written") && passed;
  std::ifstream file(path);
  std::string line;
  while (std::getline(file, line)) {
    passed = check(line.find("ROUTEHALO") == std::string::npos, "DEF must not reintroduce unsupported ROUTEHALO output") && passed;
  }

  idb::IdbDefService reloaded(lef.get_layout());
  idb::DefRead reader(&reloaded);
  passed = check(reader.createDb(path.c_str()), "Exported PG DEF must read back successfully") && passed;
  passed = check(reloaded.get_design()->get_special_net_list()->get_num() == 2, "DEF round-trip must preserve both PG nets") && passed;
  for (idb::IdbSpecialNet* original : design->get_special_net_list()->get_net_list()) {
    idb::IdbSpecialNet* net = reloaded.get_design()->get_special_net_list()->find_net(original->get_net_name());
    passed = check(net != nullptr, "DEF round-trip lost a PG net") && passed;
    if (net == nullptr) {
      continue;
    }
    idb::IdbConnectType expected_type = net->get_net_name() == "VDD_A" ? idb::IdbConnectType::kPower : idb::IdbConnectType::kGround;
    passed = check(net->get_connect_type() == expected_type, "DEF round-trip must preserve POWER/GROUND types") && passed;
    passed
        = check(reloaded.get_design()->get_net_list()->find_net(net->get_net_name()) == nullptr, "DEF NETS and SPECIALNETS must not share PG names") && passed;
    passed = check(net->get_segment_num() == original->get_segment_num() && net->get_segment_num() > 0 && net->get_via_num() == original->get_via_num()
                       && net->get_via_num() > 0,
                   "DEF round-trip must preserve routed PG segments and vias")
             && passed;
    int32_t rail_count = 0;
    for (idb::IdbSpecialWire* wire : net->get_wire_list()->get_wire_list()) {
      for (idb::IdbSpecialWireSegment* segment : wire->get_segment_list()) {
        if (segment->is_follow_pin()) {
          rail_count++;
          passed = check(segment->get_route_width() == rail_width, "DEF round-trip must preserve configured follow-pin width") && passed;
        }
      }
    }
    passed = check(rail_count == 1, "DEF must retain the follow-pin rail on each PG net") && passed;
  }
  return passed;
}

bool testConfiguredRailWidth(const std::string& directory)
{
  idb::IdbLefService* previous_lef = dmInst->get_idb_lef_service();
  idb::IdbDefService* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();

  addIDBViaRule(lef, "M99", "VIA_TEST", "M10");
  lef.get_layout()->set_manufacture_grid(5);

  // A 170-by-160 via is legal; its square span must not widen a 160 DBU rail.
  bool passed = check(FPI.getPGViaMinSize("M99", "M10") == std::make_pair(170, 160), "Asymmetric via fixture must be active");
  passed = check(FPI.getPGViaMinSpan("M99", "M10") == 170, "Via square span must differ from the required rail width") && passed;
  for (int32_t configured_width : {160, 161}) {
    initFixture(directory);
    Database& database = FPDM.getDatabase();
    database.set_micron_dbu(1000);
    database.set_manufacture_grid(5);
    Row row;
    row.set_rect(1001, 2003, 21001, 22003);
    row.set_y(2003);
    row.set_orient(PlacementOrientation::kN);
    database.get_row_list().push_back(row);
    PGRail rail;
    rail.set_layer_name("M99");
    rail.set_width_micron(configured_width / 1000.0);
    FPDM.getConfig().pg_rail_list.push_back(rail);
    addLine("VSS_B", "M10", PGSegmentType::kStripe, 5001, 2003, 5001, 22003, 1000);
    addLine("VDD_A", "M10", PGSegmentType::kStripe, 15001, 2003, 15001, 22003, 1000);
    addConnect("M99", "M10");
    FPI.resetPGViaAdjustment();
    FPPG.generate();

    int32_t expected_width = FPUTIL.alignUp(configured_width, 5);
    int32_t rail_count = 0;
    int32_t via_count = 0;
    for (PGSegment& segment : database.get_pg_segment_list()) {
      if (segment.get_type() == PGSegmentType::kFollowPin) {
        rail_count++;
        passed = check(segment.get_width() == expected_width, "Follow-pin rail must retain its grid-aligned configured width") && passed;
      } else if (segment.get_type() == PGSegmentType::kStripe) {
        passed = check(segment.get_width() == 1000, "Rail connection must not change stripe width") && passed;
      } else if (segment.get_type() == PGSegmentType::kVia) {
        via_count++;
        // Integer DBU edges use half-width on each side of the rail centerline.
        passed = check(segment.get_via_height() == 2 * (expected_width / 2), "Rail via height must match the rail overlap, not the square via span") && passed;
        passed = check(FPI.getPGViaStack(segment).size() == 1, "Rail must retain a legal generated via") && passed;
        for (InstancePinShape& shape : FPI.getPGViaShapes(segment)) {
          passed = check(shape.get_height() <= expected_width, "Via enclosure must fit the rail transverse width") && passed;
        }
      }
    }
    passed = check(rail_count == 2 && via_count == 2, "Both VDD and VSS rails must remain connected") && passed;
    if (configured_width == 160) {
      passed = checkPGExport(directory, lef, def, expected_width) && passed;
    }
  }

  FPInterface::destroyInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

bool testAdjacentCutSpacing(const std::string& directory)
{
  idb::IdbLefService* previous_lef = dmInst->get_idb_lef_service();
  idb::IdbDefService* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();
  initFixture(directory);
  lef.get_layout()->get_units()->set_microns_dbu(1000);
  def.get_design()->get_units()->set_microns_dbu(1000);
  lef.get_layout()->get_die()->add_point(0, 0);
  lef.get_layout()->get_die()->add_point(10000, 10000);
  def.get_design()->set_design_name("adjacent_cut_spacing");
  lef.get_layout()->set_manufacture_grid(5);
  addIDBViaRule(lef, "MET1", "VIA1", "MET2");
  idb::IdbLayerCut* cut = dynamic_cast<idb::IdbLayerCut*>(lef.get_layout()->get_layers()->find_layer("VIA1"));
  // The rule pitch (0.2) equals cut + plain spacing, so only ADJACENTCUTS can widen it.
  addIDBViaRule(lef, "MET2", "VIA2", "MET3");
  idb::IdbLayerCut* plain_cut = dynamic_cast<idb::IdbLayerCut*>(lef.get_layout()->get_layers()->find_layer("VIA2"));
  auto add_spacing_to = [](idb::IdbLayerCut* layer, int32_t spacing, bool same_net, int32_t adjacent_cuts, int32_t within) {
    auto* rule = new idb::IdbLayerCutSpacing(spacing);
    rule->set_has_same_net(same_net);
    if (adjacent_cuts > 0) {
      rule->set_adjacent_cuts(idb::IdbLayerCutSpacing::AdjacentCuts(adjacent_cuts, within));
    }
    layer->add_spacing(rule);
  };
  auto add_spacing
      = [&](int32_t spacing, bool same_net, int32_t adjacent_cuts, int32_t within) { add_spacing_to(cut, spacing, same_net, adjacent_cuts, within); };
  auto geometry_on = [&](idb::IdbLayerCut* layer, int32_t width, int32_t height) {
    PGSegment segment;
    segment.set_bottom_layer_name(layer->get_via_rule()->get_layer_bottom()->get_name());
    segment.set_top_layer_name(layer->get_via_rule()->get_layer_top()->get_name());
    segment.set_via_width(width);
    segment.set_via_height(height);
    return FPI.getIDBViaGeometry(layer, segment);
  };
  auto geometry_of = [&](int32_t width, int32_t height) { return geometry_on(cut, width, height); };
  auto is_array = [](const PGViaGeometry& g, int32_t rows, int32_t cols, int32_t pitch) {
    return g.cut_row_num == rows && g.cut_col_num == cols && g.cut_pitch_x == pitch && g.cut_pitch_y == pitch;
  };

  bool passed = true;
  // A different-net spacing listed first must not widen a same-net array.
  add_spacing(130, false, 0, 0);
  add_spacing(110, true, 0, 0);
  passed = check(is_array(geometry_of(1000, 1000), 5, 5, 200), "Same-net arrays use the SAMENET spacing, not the first rule") && passed;

  // SPACING 0.13 ADJACENTCUTS 3 WITHIN 0.14
  add_spacing(130, false, 3, 140);
  passed = check(is_array(geometry_of(1000, 1000), 4, 4, 220), "A dense array widens to the ADJACENTCUTS spacing") && passed;
  passed = check(is_array(geometry_of(1000, 400), 2, 4, 220), "A two-row array has cuts with three close neighbours") && passed;
  passed = check(is_array(geometry_of(1000, 160), 1, 5, 200), "A single row keeps the plain pitch: two neighbours only") && passed;

  // Plain SPACING listed before ADJACENTCUTS, as most tech LEFs order them.
  add_spacing_to(plain_cut, 110, false, 0, 0);
  add_spacing_to(plain_cut, 130, false, 3, 140);
  passed = check(is_array(geometry_on(plain_cut, 1000, 1000), 4, 4, 220), "ADJACENTCUTS applies whatever the rule order") && passed;
  passed = check(is_array(geometry_on(plain_cut, 1000, 160), 1, 5, 200), "The plain spacing still sets the single-row pitch") && passed;

  // The generated via and its cached shapes must use the widened pitch.
  PGSegment segment;
  segment.set_bottom_layer_name("MET1");
  segment.set_top_layer_name("MET2");
  segment.set_via_width(1000);
  segment.set_via_height(1000);
  const std::vector<idb::IdbVia*> stack = FPI.getPGViaStack(segment);
  passed = check(stack.size() == 1, "The dense array must still produce a via") && passed;
  if (stack.size() == 1) {
    auto* generate = stack.front()->get_instance()->get_master_generate();
    passed = check(generate->get_cut_spcing_x() == 130 && generate->get_cut_spcing_y() == 130, "DEF CUTSPACING must be the ADJACENTCUTS spacing") && passed;
    passed = check(generate->get_cut_rows() == 4 && generate->get_cut_cols() == 4, "DEF ROWCOL must match the widened array") && passed;
  }
  for (InstancePinShape& shape : FPI.getPGViaShapes(segment)) {
    passed = check(shape.get_width() <= 1000 && shape.get_height() <= 1000, "Widened array shapes must stay inside the footprint") && passed;
  }

  FPInterface::destroyInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

bool testViaMinimumArea(const std::string& directory)
{
  idb::IdbLefService* previous_lef = dmInst->get_idb_lef_service();
  idb::IdbDefService* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();
  initFixture(directory);
  lef.get_layout()->get_units()->set_microns_dbu(1000);
  def.get_design()->get_units()->set_microns_dbu(1000);
  lef.get_layout()->get_die()->add_point(0, 0);
  lef.get_layout()->get_die()->add_point(10000, 10000);
  def.get_design()->set_design_name("via_min_area");
  for (int32_t layer_idx = 1; layer_idx < 5; layer_idx++) {
    addIDBViaRule(lef, "MET" + std::to_string(layer_idx), "VIA" + std::to_string(layer_idx), "MET" + std::to_string(layer_idx + 1));
    idb::IdbLayerCut* cut = dynamic_cast<idb::IdbLayerCut*>(lef.get_layout()->get_layers()->find_layer("VIA" + std::to_string(layer_idx)));
    cut->get_via_rule()->get_enclosure_bottom()->set_overhang_2(5);
    cut->get_via_rule()->get_enclosure_top()->set_overhang_2(5);
    cut->get_via_rule()->get_layer_bottom()->set_area(52000);
    cut->get_via_rule()->get_layer_top()->set_area(52000);
  }

  bool passed = true;
  idb::IdbLayerCut* cut = dynamic_cast<idb::IdbLayerCut*>(lef.get_layout()->get_layers()->find_layer("VIA2"));
  for (int32_t grid : {1, 5}) {
    lef.get_layout()->set_manufacture_grid(grid);
    for (bool rotate : {false, true}) {
      PGSegment segment;
      segment.set_bottom_layer_name("MET1");
      segment.set_top_layer_name("MET4");
      segment.set_via_width(rotate ? 160 : 400);
      segment.set_via_height(rotate ? 400 : 160);
      PGViaGeometry geometry = FPI.getIDBViaGeometry(cut, segment);
      int32_t width = 90 + (geometry.cut_col_num - 1) * 200 + 2 * geometry.bottom_enclosure_x;
      int32_t height = 90 + (geometry.cut_row_num - 1) * 200 + 2 * geometry.bottom_enclosure_y;
      passed = check(geometry.cut_row_num * geometry.cut_col_num == 2, "Area repair must preserve the narrow two-cut array") && passed;
      passed = check(width * height >= 52000 && width <= segment.get_via_width() && height <= segment.get_via_height(),
                     "Via metal must meet AREA without leaving the original footprint")
               && passed;
      passed = check(geometry.bottom_enclosure_x % grid == 0 && geometry.bottom_enclosure_y % grid == 0, "Enclosure growth must use the manufacturing grid")
               && passed;
      passed = check((rotate ? width : height) == (grid == 1 ? 142 : 150), "Only the deficient pad dimension should grow") && passed;
      const auto pads = FPI.getPGViaShapes(segment);
      passed = check(pads.size() == 6 && pads.front().get_width() == width && pads.front().get_height() == height,
                     "Cached metal dimensions must reflect changes in manufacturing grid")
               && passed;
      passed = check(geometry.top_enclosure_x == geometry.bottom_enclosure_x && geometry.top_enclosure_y == geometry.bottom_enclosure_y,
                     "Both via pads must meet the same fixture area rule")
               && passed;
    }
  }
  lef.get_layout()->set_manufacture_grid(1);
  PGSegment narrow;
  narrow.set_bottom_layer_name("MET1");
  narrow.set_top_layer_name("MET4");
  narrow.set_via_width(400);
  narrow.set_via_height(100);
  passed = check(FPI.getPGViaStack(narrow).empty(), "An infeasible pad must not produce an undersized via stack") && passed;
  narrow.set_via_height(160);
  passed = check(FPI.getPGViaStack(narrow).size() == 3, "Area repair must retain all three vias in the rail-to-stripe stack") && passed;
  for (InstancePinShape& shape : FPI.getPGViaShapes(narrow)) {
    passed = check(shape.get_width() * shape.get_height() >= 52000 && shape.get_width() <= 400 && shape.get_height() <= 160,
                   "Cached/exported shapes must use the repaired area and stay inside the footprint")
             && passed;
  }
  narrow.set_via_width(1000);
  PGViaGeometry wide = FPI.getIDBViaGeometry(cut, narrow);
  passed = check(wide.cut_row_num == 1 && wide.cut_col_num == 5 && wide.bottom_enclosure_x == 40 && wide.bottom_enclosure_y == 5 && wide.top_enclosure_x == 40
                     && wide.top_enclosure_y == 5,
                 "Existing legal wide vias must remain unchanged")
           && passed;

  int32_t enclosure_x = 40;
  int32_t enclosure_y = 5;
  narrow.set_via_width(200);
  narrow.set_via_height(300);
  passed = check(FPI.adjustIDBViaEnclosureArea(cut->get_via_rule()->get_layer_bottom(), 90, 90, narrow, enclosure_x, enclosure_y)
                     && (90 + 2 * enclosure_x) * (90 + 2 * enclosure_y) >= 52000 && 90 + 2 * enclosure_x <= 200 && 90 + 2 * enclosure_y <= 300,
                 "Repair may use both axes when neither one-axis extension fits")
           && passed;

  std::string path = directory + "/via_area.def";
  idb::DefWrite writer(&def);
  passed = check(writer.writeDb(path.c_str()), "Via area fixture must export to DEF") && passed;
  idb::IdbDefService reloaded(lef.get_layout());
  idb::DefRead reader(&reloaded);
  passed = check(reader.createDb(path.c_str()), "Via area fixture must read back from DEF") && passed;
  idb::IdbVia* via = reloaded.get_design()->get_via_list()->find_via("VIA2_400x160");
  passed = check(via != nullptr, "DEF round-trip must retain the repaired via") && passed;
  if (via != nullptr) {
    idb::IdbRect rect = via->get_bottom_layer_shape().get_bounding_box();
    passed = check(rect.get_width() == 370 && rect.get_height() == 142, "DEF round-trip must preserve repaired enclosure dimensions") && passed;
  }

  initFloatingRailFixture(directory, 100);
  addLine("VDD", "MET4", PGSegmentType::kStripe, 42000, 38000, 42000, 60500, 400);
  addLine("VDD", "MET5", PGSegmentType::kStripe, 43950, 48000, 44050, 48000, 100);
  FPPG.generate();
  passed = check(!hasVia("VDD", "MET1", "MET4", 42000, 40000) && hasVia("VDD", "MET1", "MET4", 44000, 40000) && hasVia("VDD", "MET4", "MET5", 44000, 60000),
                 "Skip rejected rail and supply via stacks and use a legal crossing")
           && passed;

  FPInterface::destroyInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

bool testFollowpinViaObsClearance(const std::string& directory)
{
  idb::IdbLefService* previous_lef = dmInst->get_idb_lef_service();
  idb::IdbDefService* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();
  initFixture(directory);
  lef.get_layout()->get_units()->set_microns_dbu(1000);
  def.get_design()->get_units()->set_microns_dbu(1000);
  lef.get_layout()->set_manufacture_grid(5);
  lef.get_layout()->get_die()->add_point(0, 0);
  lef.get_layout()->get_die()->add_point(20000, 20000);
  def.get_design()->set_design_name("via_obs_clearance");
  for (int32_t layer_idx = 1; layer_idx < 5; layer_idx++) {
    addIDBViaRule(lef, "MET" + std::to_string(layer_idx), "VIA" + std::to_string(layer_idx), "MET" + std::to_string(layer_idx + 1));
    idb::IdbLayerCut* cut = dynamic_cast<idb::IdbLayerCut*>(lef.get_layout()->get_layers()->find_layer("VIA" + std::to_string(layer_idx)));
    cut->get_via_rule()->get_enclosure_bottom()->set_overhang_2(5);
    cut->get_via_rule()->get_enclosure_top()->set_overhang_2(5);
    cut->get_via_rule()->get_layer_bottom()->set_area(52000);
    cut->get_via_rule()->get_layer_top()->set_area(52000);
  }
  auto* met2 = dynamic_cast<idb::IdbLayerRouting*>(lef.get_layout()->get_layers()->find_layer("MET2"));
  auto* met2_spacing = new idb::IdbLayerSpacing();
  met2_spacing->set_spacing_type(idb::IdbLayerSpacingType::kSpacingDefault);
  met2_spacing->set_min_spacing(100);
  met2->get_spacing_list()->add_spacing(met2_spacing);

  idb::IdbCellMaster* cell_a = lef.get_layout()->get_cell_master_list()->set_cell_master("STD_OBS_A");
  cell_a->set_type(idb::CellMasterType::kCore);
  cell_a->set_width(1000);
  cell_a->set_height(1800);
  idb::IdbObs* obs_a = cell_a->add_obs(nullptr);
  idb::IdbObsLayer* obs_a_layer = obs_a->add_obs_layer(nullptr);
  obs_a_layer->get_shape()->set_layer(met2);
  obs_a_layer->get_shape()->set_type_rect();
  obs_a_layer->get_shape()->add_rect(100, 235, 900, 500);

  idb::IdbCellMaster* cell_b = lef.get_layout()->get_cell_master_list()->set_cell_master("STD_OBS_B");
  cell_b->set_type(idb::CellMasterType::kCore);
  cell_b->set_width(1000);
  cell_b->set_height(1800);
  idb::IdbObs* obs_b = cell_b->add_obs(nullptr);
  idb::IdbObsLayer* obs_b_layer = obs_b->add_obs_layer(nullptr);
  obs_b_layer->get_shape()->set_layer(met2);
  obs_b_layer->get_shape()->set_type_rect();
  obs_b_layer->get_shape()->add_rect(100, 150, 900, 400);

  bool passed = check(FPI.getCoreObsMaxViaHeight(met2, 1000) == 100, "MET2 core OBS at y=150 with spacing=100 must cap followpin via height to 100 DBU");

  PGSegment followpin_via;
  followpin_via.set_bottom_layer_name("MET1");
  followpin_via.set_top_layer_name("MET4");
  followpin_via.set_via_width(1000);
  followpin_via.set_via_height(300);
  followpin_via.mark_followpin_via();

  const auto followpin_cuts = FPI.getPGViaCutShapes(followpin_via);
  const std::vector<idb::IdbVia*> fp_stack = FPI.getPGViaStack(followpin_via);
  passed = check(followpin_cuts.size() == 20 && matchesStackCuts(followpin_via, followpin_cuts, fp_stack),
                 "Followpin plans must apply the row cap to both transitions touching MET2")
           && passed;
  passed = check(fp_stack.size() == 3, "Capped followpin via stack must still emit all three vias") && passed;
  if (fp_stack.size() == 3) {
    passed = check(fp_stack[0]->get_name() == "VIA1_1000x100" && fp_stack[1]->get_name() == "VIA2_1000x100" && fp_stack[2]->get_name() == "VIA3_1000x300",
                   "Only cuts touching constrained MET2 should be capped; VIA3 must stay 300 DBU")
             && passed;
    idb::IdbRect met2_rect = fp_stack[1]->get_bottom_layer_shape().get_bounding_box();
    passed
        = check(met2_rect.get_high_y() == 50 && 150 - met2_rect.get_high_y() >= 100, "Capped VIA2 MET2 pad must clear y=150 core OBS by >= 100 DBU") && passed;
  }

  PGSegment stripe_via;
  stripe_via.set_bottom_layer_name("MET1");
  stripe_via.set_top_layer_name("MET4");
  stripe_via.set_via_width(1000);
  stripe_via.set_via_height(300);
  const auto stripe_cuts = FPI.getPGViaCutShapes(stripe_via);
  const std::vector<idb::IdbVia*> stripe_stack = FPI.getPGViaStack(stripe_via);
  passed = check(stripe_cuts.size() == 30 && matchesStackCuts(stripe_via, stripe_cuts, stripe_stack),
                 "Identically sized stripe vias must use uncapped cut plans")
           && passed;
  passed = check(stripe_stack.size() == 3 && stripe_stack[1]->get_name() == "VIA2_1000x300", "Non-followpin vias must remain uncapped at 300 DBU") && passed;

  PGSegment narrow_fp_via;
  narrow_fp_via.set_bottom_layer_name("MET1");
  narrow_fp_via.set_top_layer_name("MET4");
  narrow_fp_via.set_via_width(400);
  narrow_fp_via.set_via_height(160);
  narrow_fp_via.mark_followpin_via();
  const std::vector<idb::IdbVia*> narrow_stack = FPI.getPGViaStack(narrow_fp_via);
  passed = check(narrow_stack.size() == 3 && narrow_stack[1]->get_name() == "VIA2_400x160",
                 "Narrow stripe where OBS cap violates AREA must fall back to the legal 160 DBU pad")
           && passed;

  idb::IdbCellMaster* cell_c = lef.get_layout()->get_cell_master_list()->set_cell_master("STD_EDGE_OBS");
  cell_c->set_type(idb::CellMasterType::kCore);
  cell_c->set_width(1000);
  cell_c->set_height(1800);
  idb::IdbObs* obs_c = cell_c->add_obs(nullptr);
  idb::IdbObsLayer* obs_c_layer = obs_c->add_obs_layer(nullptr);
  obs_c_layer->get_shape()->set_layer(met2);
  obs_c_layer->get_shape()->set_type_rect();
  obs_c_layer->get_shape()->add_rect(100, 140, 900, 1800);
  passed = check(FPI.getCoreObsMaxViaHeight(met2, 1000) == 80, "Interior OBS edge on a boundary-touching rect must still cap followpin via height") && passed;

  auto* met3 = dynamic_cast<idb::IdbLayerRouting*>(lef.get_layout()->get_layers()->find_layer("MET3"));
  auto prl_table = std::make_shared<idb::IdbParallelSpacingTable>(2, 2);
  prl_table->set_width(0, 0);
  prl_table->set_width(1, 500);
  prl_table->set_parallel_length(0, 0);
  prl_table->set_parallel_length(1, 500);
  prl_table->set_spacing(0, 0, 100);
  prl_table->set_spacing(0, 1, 100);
  prl_table->set_spacing(1, 0, 100);
  prl_table->set_spacing(1, 1, 400);
  auto spacing_table = std::make_shared<idb::IdbLayerSpacingTable>();
  spacing_table->set_parallel(prl_table);
  met3->set_spacing_table(spacing_table);

  idb::IdbCellMaster* cell_pin = lef.get_layout()->get_cell_master_list()->set_cell_master("STD_PIN_PRL");
  cell_pin->set_type(idb::CellMasterType::kCore);
  cell_pin->set_width(1000);
  cell_pin->set_height(1800);
  idb::IdbTerm* sig_term = cell_pin->add_term(nullptr);
  sig_term->set_name("RN");
  sig_term->set_type("SIGNAL");
  idb::IdbLayerShape* sig_shape = sig_term->add_port(nullptr)->add_layer_shape(nullptr);
  sig_shape->set_layer(met3);
  sig_shape->set_type_rect();
  sig_shape->add_rect(100, 150, 900, 250);
  for (const char* pg_name : {"VDD", "VNW"}) {
    idb::IdbTerm* pg_term = cell_pin->add_term(nullptr);
    pg_term->set_name(pg_name);
    pg_term->set_type("POWER");
    idb::IdbLayerShape* pg_shape = pg_term->add_port(nullptr)->add_layer_shape(nullptr);
    pg_shape->set_layer(met3);
    pg_shape->set_type_rect();
    pg_shape->add_rect(0, 20, 1000, 80);
  }
  passed = check(FPI.getCoreObsMaxViaHeight(met3, 1000) == 100,
                 "Signal PIN must cap followpin via height while ignoring PDN pins and using min(via_width, via_height) for PRL")
           && passed;

  idb::IdbCellMaster* cell_wide = lef.get_layout()->get_cell_master_list()->set_cell_master("STD_WIDE_PRL");
  cell_wide->set_type(idb::CellMasterType::kCore);
  cell_wide->set_width(1000);
  cell_wide->set_height(1800);
  idb::IdbLayerShape* wide_shape = cell_wide->add_obs(nullptr)->add_obs_layer(nullptr)->get_shape();
  wide_shape->set_layer(met3);
  wide_shape->set_type_rect();
  // Decompose the 800x600 wide shape into two abutting 400x600 slices (< 500 DBU individually).
  wide_shape->add_rect(100, 440, 500, 1040);
  wide_shape->add_rect(500, 440, 900, 1040);
  passed = check(FPI.getCoreObsMaxViaHeight(met3, 1000) == 80, "Abutting wide core OBS slices (>500 DBU merged) must enforce the wider PRL spacing tier")
           && passed;

  // Interior shape at dist_y == 80 <= base_spacing (100) must clamp to 2*grid (10) instead of 0 (uncapped),
  // and resolveEffectiveViaSegment must shrink multi-row 1000x300 followpin vias down to 1-row 1000x100.
  idb::IdbCellMaster* cell_close = lef.get_layout()->get_cell_master_list()->set_cell_master("STD_CLOSE_OBS");
  cell_close->set_type(idb::CellMasterType::kCore);
  cell_close->set_width(1000);
  cell_close->set_height(1800);
  idb::IdbLayerShape* close_shape = cell_close->add_obs(nullptr)->add_obs_layer(nullptr)->get_shape();
  close_shape->set_layer(met2);
  close_shape->set_type_rect();
  close_shape->add_rect(100, 80, 900, 300);
  passed = check(FPI.getCoreObsMaxViaHeight(met2, 1000) == 10, "Near-edge MET2 OBS within base spacing must return positive minimum cap") && passed;
  PGSegment tall_fp_via;
  tall_fp_via.set_bottom_layer_name("MET1");
  tall_fp_via.set_top_layer_name("MET4");
  tall_fp_via.set_via_width(1000);
  tall_fp_via.set_via_height(320);
  tall_fp_via.mark_followpin_via();
  const std::vector<idb::IdbVia*> close_stack = FPI.getPGViaStack(tall_fp_via);
  passed = check(close_stack.size() == 3 && close_stack[0]->get_name() == "VIA1_1000x100" && close_stack[1]->get_name() == "VIA2_1000x100"
                     && close_stack[2]->get_name() == "VIA3_1000x100",
                 "Multi-row followpin via near <=base_spacing or <1-cut-cap OBS must shrink to single-row 100 DBU instead of staying uncapped")
           && passed;

  FPInterface::destroyInst();
  dmInst->set_idb_lef_service(previous_lef);
  dmInst->set_idb_def_service(previous_def);
  return passed;
}

bool testPrePdnDefRoundTripShadowPGNet(const std::string& directory)
{
  idb::IdbLefService lef;
  idb::IdbDefService pre_pdn_def(lef.get_layout());
  auto* pre_design = pre_pdn_def.get_design();
  pre_design->set_design_name("PRE_PDN_SHADOW");
  pre_design->get_units()->set_microns_dbu(1000);
  lef.get_layout()->get_units()->set_microns_dbu(1000);
  lef.get_layout()->get_die()->add_point(0, 0);
  lef.get_layout()->get_die()->add_point(20000, 20000);

  auto* master = lef.get_layout()->get_cell_master_list()->set_cell_master("IO_PAD");
  master->set_type("PAD");
  master->set_width(1000);
  master->set_height(1000);
  master->add_term("VDD");
  auto* pad = pre_design->get_instance_list()->add_instance("u_pad");
  pad->set_cell_master(master);
  pad->set_orient(idb::IdbOrient::kN_R0);
  pad->set_status_fixed();
  pad->set_coodinate(1000, 1000);

  for (const std::string name : {"VDD", "VSS", "DATA"}) {
    pre_design->get_net_list()->add_net(name, idb::IdbConnectType::kSignal);
  }
  pre_design->connectInstancePinToNet("u_pad", "VDD", "VDD");

  // Simulate pre_floorplan -> DEF -> post_floorplan where explicit Verilog PG
  // wires are serialized into NETS and reloaded with has_regular_def_section().
  const std::string pre_def_path = directory + "/pre_pdn_shadow.def";
  idb::DefWrite writer(&pre_pdn_def);
  bool passed = check(writer.writeDb(pre_def_path.c_str()), "Pre-PDN shadow DEF must be written");

  idb::IdbDefService post_def(lef.get_layout());
  idb::DefRead reader(&post_def);
  passed = check(reader.createDb(pre_def_path.c_str()), "Pre-PDN shadow DEF must reload") && passed;

  auto* post_design = post_def.get_design();
  auto* reloaded_vdd = post_design->get_net_list()->find_net("VDD");
  passed = check(reloaded_vdd != nullptr && reloaded_vdd->has_regular_def_section()
                     && post_design->get_special_net_list()->find_net("VDD") == nullptr,
                 "Reloaded pre-PDN DEF must mark VDD with has_regular_def_section() before PDN")
           && passed;

  auto* previous_lef = dmInst->get_idb_lef_service();
  auto* previous_def = dmInst->get_idb_def_service();
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&post_def);
  FPInterface::destroyInst();
  initFixture(directory);
  FPDM.getConfig().core_power_net = "VDD";
  FPDM.getConfig().core_ground_net = "VSS";
  FPDM.getDatabase().get_pg_net_list().clear();
  PGNet vdd_net;
  vdd_net.set_name("VDD");
  vdd_net.set_type(PGNetType::kPower);
  vdd_net.add_instance_pin("u_pad", "VDD");
  PGNet vss_net;
  vss_net.set_name("VSS");
  vss_net.set_type(PGNetType::kGround);
  FPDM.getDatabase().get_pg_net_list().push_back(vdd_net);
  FPDM.getDatabase().get_pg_net_list().push_back(vss_net);

  FPI.outputPGNetList();
  passed = check(post_design->get_net_list()->find_net("VDD") == nullptr && post_design->get_net_list()->find_net("VSS") == nullptr
                     && post_design->get_net_list()->find_net("DATA") != nullptr,
                 "Post-PDN export must remove reloaded shadow PG NETS and keep unrelated signal NETS")
           && passed;
  auto* special_vdd = post_design->get_special_net_list()->find_net("VDD");
  passed = check(special_vdd != nullptr && special_vdd->get_instance_pin_list()->contains("VDD", "u_pad"),
                 "Reloaded shadow PG terminal must migrate onto exported SPECIALNETS VDD")
           && passed;

  // Negative check: an existing SPECIALNETS VDD (POWER) plus a regular NETS VDD (SIGNAL)
  // must still be rejected as a SPECIALNETS/NETS name conflict.
  auto* conflict_net = post_design->get_net_list()->add_net("VDD", idb::IdbConnectType::kSignal);
  conflict_net->set_has_regular_def_section();
  bool conflict_rejected = false;
  try {
    validateSupplyName(*post_design, "VDD", idb::IdbConnectType::kPower);
  } catch (const std::runtime_error& error) {
    conflict_rejected = std::string(error.what()).find("SPECIALNETS/NETS name conflict") != std::string::npos;
  }
  passed = check(conflict_rejected, "Existing SPECIALNETS + regular SIGNAL NETS with same PG name must still be rejected") && passed;

  FPInterface::destroyInst();
  dmInst->set_idb_lef_service(previous_lef);
  dmInst->set_idb_def_service(previous_def);
  return passed;
}

bool testDedicatedViaCutsAndEnclosureIdempotence(const std::string& directory)
{
  auto* previous_lef = dmInst->get_idb_lef_service();
  auto* previous_def = dmInst->get_idb_def_service();
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_lef_service(&lef);
  dmInst->set_idb_def_service(&def);
  FPInterface::destroyInst();

  auto* layout = lef.get_layout();
  layout->set_manufacture_grid(5);
  layout->get_units()->set_microns_dbu(1000);
  auto* layers = layout->get_layers();
  auto* m4 = dynamic_cast<idb::IdbLayerRouting*>(layers->set_layer("MET4", "ROUTING"));
  layers->add_routing_layer(m4);
  m4->set_order(7);
  m4->set_direction(idb::IdbLayerDirection::kVertical);
  m4->set_min_width(100);
  m4->set_area(52000);
  auto* m5 = dynamic_cast<idb::IdbLayerRouting*>(layers->set_layer("MET5", "ROUTING"));
  layers->add_routing_layer(m5);
  m5->set_order(9);
  m5->set_direction(idb::IdbLayerDirection::kHorizontal);
  m5->set_min_width(100);
  m5->set_area(52000);
  auto* v4 = dynamic_cast<idb::IdbLayerCut*>(layers->set_layer("VIA4", "CUT"));
  layers->add_cut_layer(v4);
  v4->set_order(8);
  v4->set_width(90);
  v4->add_spacing(new idb::IdbLayerCutSpacing(110));
  auto* rule = layout->get_via_rule_list()->add_via_rule_generate("MET5_MET4");
  rule->set_layer_bottom(m4);
  rule->set_layer_cut(v4);
  rule->set_layer_top(m5);
  rule->set_cut_rect(-45, -45, 45, 45);
  rule->set_spacing(130, 130);
  rule->get_enclosure_bottom()->set_overhang_1(40);
  rule->get_enclosure_bottom()->set_overhang_2(5);
  rule->get_enclosure_top()->set_overhang_1(40);
  rule->get_enclosure_top()->set_overhang_2(5);
  v4->set_via_rule_default(rule);
  v4->set_via_rule(rule);

  initFixture(directory);
  bool passed = true;

  // 1. 4.0 x 1.7 um PAD bar overlap yields 20x9 = 180 cuts and intermediate smaller arrays without polluting VIAS.
  const PlanarRect pad_bar(0, 0, 22420, 1700);
  const PlanarRect upper_wire(9210, 0, 13210, 10000);
  const PlanarRect overlap(9210, 0, 13210, 1700);
  const auto landings = enumerateContainedViaLandings("MET4", pad_bar, "MET5", upper_wire, overlap, 5, 2);
  passed = check(!landings.empty() && landings.front().cut_count == 180,
                 "4.0 x 1.7 um VIA4 overlap must yield 20x9 = 180 cuts as top candidate")
           && passed;
  passed = check(landings.size() >= 2 && landings[1].cut_count < 180 && landings[1].cut_count >= 2,
                 "enumerateContainedViaLandings must expose intermediate multi-cut step-down arrays")
           && passed;
  passed = check(def.get_design()->get_via_list()->get_num_via() == 0,
                 "Speculative cut/shape queries must not register VIAS entries into the IDB design")
           && passed;

  // 2. Speculative getPGViaCutShapes() matches materialized buildIDBVia() cut count exactly.
  PGSegment via;
  via.set_net_name("PLL_AVDD");
  via.set_type(PGSegmentType::kVia);
  via.set_bottom_layer_name("MET4");
  via.set_top_layer_name("MET5");
  via.set_start_coord(landings.front().x, landings.front().y);
  via.set_end_coord(landings.front().x, landings.front().y);
  via.set_via_width(landings.front().width);
  via.set_via_height(landings.front().height);
  via.set_generated(true);
  const auto speculative_cuts = FPI.getPGViaCutShapes(via);
  const auto stack = FPI.getPGViaStack(via);
  passed = check(stack.size() == 1 && static_cast<int32_t>(speculative_cuts.size()) == 180
                     && stack.front()->get_cut_layer_shape().get_rect_list().size() == speculative_cuts.size(),
                 "Speculative via cut shapes must exactly match materialized IDB via cuts")
           && passed;

  // 3. applyViaEnclosureAdjustment() is idempotent on mitered L-bend + via candidate.
  PGSegment leg_v;
  leg_v.set_net_name("PLL_AVDD");
  leg_v.set_layer_name("MET5");
  leg_v.set_type(PGSegmentType::kIoWire);
  leg_v.set_width(4000);
  leg_v.set_start_coord(landings.front().x, 0);
  leg_v.set_end_coord(landings.front().x, 22000);
  leg_v.set_generated(true);
  PGSegment leg_h;
  leg_h.set_net_name("PLL_AVDD");
  leg_h.set_layer_name("MET5");
  leg_h.set_type(PGSegmentType::kIoWire);
  leg_h.set_width(4000);
  leg_h.set_start_coord(landings.front().x - 2000, 20000);
  leg_h.set_end_coord(50000, 20000);
  leg_h.set_generated(true);
  std::vector<PGSegment> cand{leg_v, leg_h, via};
  FPI.applyViaEnclosureAdjustment(cand);
  auto cand_again = cand;
  FPI.applyViaEnclosureAdjustment(cand_again);
  passed = check(cand[0].get_start_y() == cand_again[0].get_start_y() && cand[0].get_end_y() == cand_again[0].get_end_y()
                     && cand[1].get_start_x() == cand_again[1].get_start_x() && cand[1].get_end_x() == cand_again[1].get_end_x(),
                 "applyViaEnclosureAdjustment must be idempotent on dedicated L-bend + via candidates")
           && passed;

  FPInterface::destroyInst();
  dmInst->set_idb_def_service(previous_def);
  dmInst->set_idb_lef_service(previous_lef);
  return passed;
}

}  // namespace

bool testPDNViaExport(const std::string& directory)
{
  bool passed = true;
  passed = testConfiguredRailWidth(directory) && passed;
  passed = testViaMinimumArea(directory) && passed;
  passed = testAdjacentCutSpacing(directory) && passed;
  passed = testFollowpinViaObsClearance(directory) && passed;
  passed = testPrePdnDefRoundTripShadowPGNet(directory) && passed;
  passed = testDedicatedViaCutsAndEnclosureIdempotence(directory) && passed;
  return passed;
}

}  // namespace ifp
