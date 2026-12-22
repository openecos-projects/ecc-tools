// SPDX-License-Identifier: MulanPSL-2.0

#include <algorithm>
#include <array>
#include <cassert>
#include <fstream>
#include <set>
#include <tuple>

#include "DataManager.hpp"
#include "Logger.hpp"
#include "RoutingTestSupport.hpp"
#include "database/Database.h"
#include "design/DesignStore.h"
#include "service/routing/RoutingService.h"

namespace {
using namespace irt;

void writeFixture(const std::filesystem::path& lef, const std::filesystem::path& def)
{
  std::ofstream(lef) << R"(VERSION 5.8 ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
MANUFACTURINGGRID 0.001 ;
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 2 ;
  WIDTH 1 ;
  SPACING 1 ;
END M1
LAYER V1
  TYPE CUT ;
  SPACING 0.05 SAMENET ;
  SPACING 0.1 ;
  SPACING 0.15 ADJACENTCUTS 2 WITHIN 0.4 ;
END V1
LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 2 ;
  WIDTH 1 ;
  SPACING 1 ;
END M2
MAXVIASTACK 1 RANGE M1 M2 ;
VIA V12 DEFAULT
  LAYER M1 ;
    RECT -0.5 -0.5 0.5 0.5 ;
  LAYER V1 ;
    RECT -0.4 -0.1 -0.2 0.1 ;
    RECT 0.2 -0.1 0.4 0.1 ;
  LAYER M2 ;
    RECT -0.5 -0.5 0.5 0.5 ;
END V12
VIA SPLIT
  LAYER M1 ;
    RECT -0.5 -0.5 -0.1 0.5 ;
    RECT 0.1 -0.5 0.5 0.5 ;
  LAYER V1 ;
    RECT -0.4 -0.1 -0.2 0.1 ;
    RECT 0.2 -0.1 0.4 0.1 ;
  LAYER M2 ;
    RECT -0.5 -0.5 0.5 0.5 ;
END SPLIT
SITE CORE
  CLASS CORE ;
  SIZE 1 BY 1 ;
  SYMMETRY X Y ;
END CORE
END LIBRARY
)";
  std::ofstream(def) << R"(VERSION 5.8 ;
DESIGN fixed_routes ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 100000 100000 ) ;
ROW ROW0 CORE 0 0 N DO 100 BY 1 STEP 1000 0 ;
TRACKS X 2000 DO 49 STEP 2000 LAYER M1 M2 ;
TRACKS Y 2000 DO 49 STEP 2000 LAYER M1 M2 ;
PINS 6 ;
- A + NET open_net + DIRECTION INPUT + LAYER M1 ( -100 -100 ) ( 100 100 ) + PLACED ( 50000 10000 ) N ;
- B + NET open_net + DIRECTION OUTPUT + VIA SPLIT ( 0 5000 ) + LAYER M2 ( -100 -100 ) ( 100 100 ) + PLACED ( 60000 10000 ) N ;
- C + NET closed_net + DIRECTION INPUT + LAYER M1 ( -100 -100 ) ( 100 100 ) + PLACED ( 50000 20000 ) N ;
- D + NET closed_net + DIRECTION OUTPUT + LAYER M2 ( -100 -100 ) ( 100 100 ) + PLACED ( 60000 20000 ) N ;
- E + NET mixed_net + DIRECTION INPUT + LAYER M1 ( -100 -100 ) ( 100 100 ) + PLACED ( 50000 30000 ) N ;
- F + NET mixed_net + DIRECTION OUTPUT + LAYER M2 ( -100 -100 ) ( 100 100 ) + PLACED ( 60000 30000 ) N ;
END PINS
NETS 3 ;
- closed_net ( PIN C ) ( PIN D ) + USE SIGNAL
  + FIXED M1 ( 50000 20000 ) ( 60000 20000 0 ) + COVER M1 ( 60000 20000 ) V12 ;
- mixed_net ( PIN E ) ( PIN F ) + USE SIGNAL
  + FIXED M1 ( 50000 30000 ) ( 60000 30000 0 ) + ROUTED M1 ( 60000 30000 ) ( 65000 30000 ) ;
- open_net ( PIN A ) ( PIN B ) + USE SIGNAL
  + FIXED M1 ( 50000 10000 ) ( 60000 10000 0 ) NEW M1 ( 70000 10000 ) ( 75000 10000 ) ;
END NETS
END DESIGN
)";
}

using Box = std::tuple<int, int, int, int, int>;
Box box(const EXTLayerRect& shape)
{
  return {shape.get_layer_idx(), shape.get_real_ll_x(), shape.get_real_ll_y(), shape.get_real_ur_x(), shape.get_real_ur_y()};
}

void checkProjection(eccdb::Database& database)
{
  Logger::initInst();
  const irt::test::ScopedRoutingSource source(database.context());
  DataManager::initInst();
  RTI.wrapDatabase();
  auto& rt = RTDM.getDatabase();
  // Conditional cut rules must not become the default spacing used by PA.
  const auto& cut_layers = rt.get_cut_layer_list();
  assert(cut_layers.size() == 1 && cut_layers.front().get_curr_spacing() == 100);
  assert((rt.get_max_via_stack_routing_range() == std::pair{0, 1}));
  auto& nets = rt.get_net_list();
  // A complete fixed path and a mixed routing solution are preserved. A lone
  // trunk has no connection to the M2 port until a via bridges the layers.
  assert(nets.size() == 1 && nets.front().get_net_name() == "open_net");
  auto& pins = nets.front().get_pin_list();
  assert(pins.size() == 2);
  const auto pin = std::ranges::find_if(pins, [](auto& p) { return p.get_pin_name() == "A"; });
  assert(pin != pins.end());
  const auto output = std::ranges::find_if(pins, [](auto& p) { return p.get_pin_name() == "B"; });
  assert(output != pins.end());
  const auto& pad = output->get_routing_shape_list();
  assert(std::ranges::count(pad, Box{0, 59500, 14500, 59900, 15500}, box) == 1);
  assert(std::ranges::count(pad, Box{0, 60100, 14500, 60500, 15500}, box) == 1);
  assert(std::ranges::count(pad, Box{0, 59500, 14500, 60500, 15500}, box) == 0);
  const Box extension{0, 49500, 9500, 60000, 10500};
  assert(std::ranges::count(pin->get_routing_shape_list(), extension, box) == 1);

  std::multiset<Box> metal;
  for (const auto& shape : rt.get_routing_obstacle_list()) {
    metal.insert(box(shape));
    if (box(shape) == Box{0, 69500, 9500, 75500, 10500}) {
      assert(shape.get_net_idx() == 0);
    }
  }
  // The disconnected fixed leg keeps the dense active-net index. Both via
  // landings and the two separate cuts belong to the preserved fixed path.
  assert(metal.count(extension) == 0);
  assert(metal.count({0, 69500, 9500, 75500, 10500}) == 1);
  assert(metal.count({0, 49500, 19500, 60000, 20500}) == 1);
  assert(metal.count({0, 59500, 19500, 60500, 20500}) == 1);
  assert(metal.count({1, 59500, 19500, 60500, 20500}) == 1);
  assert(metal.count({0, 49500, 29500, 60000, 30500}) == 1);
  assert(metal.count({0, 59500, 29500, 65500, 30500}) == 1);
  std::multiset<Box> cuts;
  for (const auto& shape : rt.get_cut_obstacle_list()) {
    cuts.insert(box(shape));
  }
  assert((cuts == std::multiset<Box>{{0, 59600, 19900, 59800, 20100}, {0, 60200, 19900, 60400, 20100}}));
}

void checkRoutedClear(eccdb::Database& database)
{
  eccdb::RoutingService service(database.context());
  const auto net = service.design().netlistStorage().findRegularNet("closed_net");
  const auto before = service.snapshot(net);
  assert(before.wires.size() == 2);
  using Status = eccdb::DesignWireStatus;
  const auto fixed = std::ranges::find(before.wires, Status::kFixed, &eccdb::NetRouteWireSnapshot::status);
  const auto cover = std::ranges::find(before.wires, Status::kCover, &eccdb::NetRouteWireSnapshot::status);
  assert(fixed != before.wires.end() && cover != before.wires.end());
  const auto routed = service.replaceRouted(net, fixed->shapes);
  assert(routed && service.snapshot(net).wires.size() == 3);
  const std::array clear{eccdb::RoutedNetResult{.net = net, .outcome = eccdb::RoutedResultOutcome::kClear}};
  static_cast<void>(service.commitRoutedResults(clear));
  assert(!service.contains(routed));
  assert(service.wire(fixed->wire).status == Status::kFixed);
  assert(service.wire(cover->wire).status == Status::kCover);
  assert(service.snapshot(net).wires.size() == 2);
}
}  // namespace

int main()
{
  const irt::test::FixtureDirectory workspace;
  const auto lef = workspace.path / "fixture.lef";
  const auto def = workspace.path / "fixture.def";
  writeFixture(lef, def);
  auto database = eccdb::Database::open({.input = eccdb::LefDefInput{{lef}, def}});
  checkProjection(database);
  checkRoutedClear(database);
  database.writeDef(workspace.path / "fixed.def");
  auto reopened = eccdb::Database::open({.input = eccdb::LefDefInput{{lef}, workspace.path / "fixed.def"}});
  checkProjection(reopened);
}
