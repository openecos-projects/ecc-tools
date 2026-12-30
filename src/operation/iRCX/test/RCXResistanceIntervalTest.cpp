// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND.
// ***************************************************************************************
#include "support/ResistanceFixture.hpp"

#include "DensityGeometry.hpp"

namespace ircx::test {

namespace {

const std::string density_polynomial = R"(
  POLYNOMIAL_BASED_THICKNESS_VARIATION {
    DENSITY_POLYNOMIAL_ORDERS {1} WIDTH_POLYNOMIAL_ORDERS {0}
    POLYNOMIAL_COEFFICIENTS {1} DENSITY_BOUNDS_VS_WIDTH {(.2 0 1)}
  })";

void addDensityRectangle()
{
  auto& layout = RCXDM.getDatabase().get_layout_data();
  layout.get_routing_layer_map()[0] = RoutingLayer{};
  Patch metal;
  metal.set_layer_idx(0);
  // All 500 square microns remain inside the moving window along the wire.
  metal.set_shape(GTLRectInt(80500, 93750, 120500, 106250));
  layout.get_net_list()[0].get_patch_list().push_back(metal);
}

// Same 50 um window, but the rectangle height sets the analytic fraction.  A
// 10.2 um height gives D=.204 and a 10.3 um height gives D=.206; both must reach
// the polynomial unrounded, so the pair pins the fraction itself rather than any
// step the value might be snapped to.
void addDensityRectangleOfHeight(int height_dbu)
{
  auto& layout = RCXDM.getDatabase().get_layout_data();
  layout.get_routing_layer_map()[0] = RoutingLayer{};
  Patch metal;
  metal.set_layer_idx(0);
  metal.set_shape(GTLRectInt(74500, 100000 - height_dbu / 2, 126500, 100000 + height_dbu / 2));
  layout.get_net_list()[0].get_patch_list().push_back(metal);
}

// Both 0.2 um tracks cross the full 50 um window. One is split into
// overlapping pieces to exercise the union of the physical layout metal.
void addDensityTracks()
{
  auto& layout = RCXDM.getDatabase().get_layout_data();
  layout.get_routing_layer_map()[0] = RoutingLayer{};
  for (const GTLRectInt& rect : {GTLRectInt(-30000, -100, 500, 100), GTLRectInt(0, -100, 31000, 100),
                                 GTLRectInt(-30000, 200, 31000, 400)})
    layout.get_density_metal_shapes().emplace_back(0, rect);
}

void translateDensityQuery()
{
  auto& db = RCXDM.getDatabase();
  for (int net = 0; net < 2; ++net) {
    auto& edge = db.get_topo_pool().get_net_edge_list(net)[0];
    edge.set_shape(GTLRectInt(100000, 99900, 101000, 100100));
    db.get_topo_pool().get_node(edge.get_start_node_idx()).set_point(GTLPointInt(100000, 100000));
    db.get_topo_pool().get_node(edge.get_end_node_idx()).set_point(GTLPointInt(101000, 100000));
    auto& interval = db.get_net_env_list()[net].get_edge_interval_list(0)[0];
    interval.set_start_coord(100000);
    interval.set_end_coord(101000);
  }
}

}  // namespace

std::vector<Test> intervalProcessTests()
{
  return {
      {"density covers adjacent representable positions across a window breakpoint", [] {
         const double end = std::nextafter(1.0, 2.0);
         auto metal = MetalDensity::build(std::vector<DensityRect>{{0, 0, 3, 1}});
         require(bool(metal), "cannot build the density index");
         itf::Conductor conductor;
         conductor.thickness = .1;
         auto& model = conductor.thickness_polynomial.emplace();
         model.density_window = 2;
         model.density_orders = {0};
         model.width_orders = {0};
         model.coefficients = {{0}};
         const process::WireGeometryInput wire{&conductor, 0, .1, {}};
         const std::array<process::EffectiveWireSegment, 1> etched{{{0, .75, end, {.1, .1}}}};
         const auto result = finalizeDensityGeometry(wire, etched, true, &*metal, nullptr, itf::EffectDomain::kResistance);
         require(bool(result), result ? "" : result.error);
         require(result->size() == 2 && result->back().start == 1.0 && result->back().end == end,
                 "density profile lost the final interval");
         const auto& density = result->back().drawn_density;
         require(density && density->first == .5 && density->second == .5,
                 "density endpoints on the last interval do not match the moving window");
       }},
      {"density uses micrometres once at a nonzero position", [] {
         ResistanceFixture fixture;
         fixture.mapping_text = "M1 M1\nV1 via1\n";
         fixture.defer_geometry = true;
         fixture.loadProcess("CONDUCTOR M1 { THICKNESS=.1 RHO=.012 " + density_polynomial + "}");
         addDensityRectangle();
         fixture.addGeometry();
         translateDensityQuery();
         RCXVP.process();
         // Area 500 um^2 in a 2500 um^2 window gives D=.2, t=.12.
         fixture.extractAndExpect(.5);
       }},
      {"resistance integrates a moving density window independently of interval boundaries", [] {
         for (bool split : {false, true}) {
           ResistanceFixture fixture;
           fixture.defer_geometry = true;
           fixture.loadProcess("CONDUCTOR metal1 { THICKNESS=.1 RHO=.012 DENSITY_BOX_WEIGHTING_FACTOR {(2,1)} "
                               + density_polynomial + "}");
           fixture.addGeometry();
           auto& db = RCXDM.getDatabase();
           db.get_layout_data().get_routing_layer_map()[0] = RoutingLayer{};
           db.get_layout_data().get_density_metal_shapes().emplace_back(0, GTLRectInt(1000,-1000,2000,1000));
           if (split) {
             for (auto& net : db.get_net_env_list()) {
               EdgeEnvInterval left = net.get_edge_interval_list(0)[0], right = left;
               left.set_end_coord(500);
               right.set_start_coord(500);
               net = NetEnv{};
               net.append_edge_interval_list({left, right});
             }
           }
           RCXVP.process();
           // D(x)=x/2 on [0,1]. Integrate .6/(1+x/2) ohms per micron.
           fixture.extractAndExpect(1.2 * std::log(1.5));
         }
       }},
      {"minimum spacing preserves the measured longitudinal interval", [] {
         ResistanceFixture fixture;
         fixture.defer_geometry = true;
         fixture.loadProcess("CONDUCTOR metal1 { THICKNESS=.1 RPSQ=.1 WMIN=.1 SMIN=.1 }");
         fixture.addGeometry(false, 100, 200, false, false, true);
         auto& database = RCXDM.getDatabase();
         auto& facing = database.get_net_env_list()[0].get_edge_interval_list(0)[0];
         facing.set_start_coord(200);
         facing.set_end_coord(800);
         auto& open = database.get_net_env_list()[1].get_edge_interval_list(0)[0];
         open.set_lower_adjacent_edge(nullptr);
         open.set_start_coord(200);
         open.set_end_coord(800);
         RCXVP.process();
         const auto& stretched = database.get_corner_net_etch_profile_pool().get_item({0, 0}).get_edge_interval_list(0);
         const auto& untouched = database.get_corner_net_etch_profile_pool().get_item({0, 1}).get_edge_interval_list(0);
         expectNear(stretched[0].get_start_coord(), .2);
         expectNear(stretched[0].get_end_coord(), .8);
         expectNear(untouched[0].get_start_coord(), .2);
         expectNear(untouched[0].get_end_coord(), .8);
       }},
      {"density uses the complete process layer mapping", [] {
         ResistanceFixture fixture;
         fixture.defer_geometry = true;
         fixture.loadProcess("CONDUCTOR metal1 { THICKNESS=.1 RHO=.012 " + density_polynomial + "}");
         addDensityRectangle();
         fixture.addGeometry();
         translateDensityQuery();
         RCXVP.process();
         fixture.extractAndExpect(.5);
       }},
      {"scaled density shapes and query share coordinates with a fixed window", [] {
         ResistanceFixture fixture;
         fixture.defer_geometry = true;
         fixture.loadProcess("CONDUCTOR metal1 { THICKNESS=.1 RHO=.012 " + density_polynomial + "}", .5);
         addDensityRectangle();
         fixture.addGeometry();
         translateDensityQuery();
         RCXVP.process();
         // Area scales by .25; D=.05, t=.105, L/W remains 5.
         fixture.extractAndExpect(.5714285714285714);
       }},
      {"density is available when only a later corner needs it", [] {
         ResistanceFixture fixture;
         fixture.defer_geometry = true;
         fixture.writeProcess("first.itf", "CONDUCTOR metal1 { THICKNESS=.1 RHO=.012 }");
         fixture.writeProcess("second.itf", "CONDUCTOR metal1 { THICKNESS=.1 RHO=.012 " + density_polynomial + "}");
         fixture.loadConfiguration(R"([{"name":"FIRST","process_file":"first.itf","captab_file":"fixture.captab","temperature":[25]},
           {"name":"SECOND","process_file":"second.itf","captab_file":"fixture.captab","temperature":[25]}])");
         addDensityRectangle();
         fixture.addGeometry();
         translateDensityQuery();
         for (int pass = 0; pass < 2; ++pass) {
           RCXVP.process();
           RCXRE.extract();
           auto& rc = RCXDM.getDatabase().get_rc_data();
           expectNear(rc.get_corner_net_resistance_list({0, 0}).at(0), .6);
           expectNear(rc.get_corner_net_resistance_list({1, 0}).at(0), .5);
         }
       }},
      {"density geometry uses each corner's scale", [] {
         ResistanceFixture fixture;
         fixture.defer_geometry = true;
         const auto conductor = "CONDUCTOR metal1 { THICKNESS=.1 RHO=.012 " + density_polynomial + "}";
         fixture.writeProcess("first.itf", "HALF_NODE_SCALE_FACTOR=1\n" + conductor);
         fixture.writeProcess("second.itf", "HALF_NODE_SCALE_FACTOR=.5\n" + conductor, "scaled.captab");
         fixture.loadConfiguration(R"([{"name":"FIRST","process_file":"first.itf","captab_file":"fixture.captab","temperature":[25]},
           {"name":"SECOND","process_file":"second.itf","captab_file":"scaled.captab","temperature":[25]}])");
         addDensityRectangle();
         fixture.addGeometry();
         translateDensityQuery();
         RCXVP.process();
         RCXRE.extract();
         auto& rc = RCXDM.getDatabase().get_rc_data();
         expectNear(rc.get_corner_net_resistance_list({0, 0}).at(0), .5);
         expectNear(rc.get_corner_net_resistance_list({1, 0}).at(0), .5714285714285714);
       }},
      {"drawn density reaches the polynomial unrounded below .205", [] {
         ResistanceFixture fixture;
         fixture.mapping_text = "M1 M1\nV1 via1\n";
         fixture.defer_geometry = true;
         fixture.loadProcess("CONDUCTOR M1 { THICKNESS=.1 RHO=.012 " + density_polynomial + "}");
         addDensityRectangleOfHeight(10200);
         fixture.addGeometry();
         translateDensityQuery();
         RCXVP.process();
         // D=.204 gives t=.1*(1+.204)=.1204, so R=.06/.1204.
         fixture.extractAndExpect(.06 / .1204);
       }},
      {"drawn density reaches the polynomial unrounded above .205", [] {
         ResistanceFixture fixture;
         fixture.mapping_text = "M1 M1\nV1 via1\n";
         fixture.defer_geometry = true;
         fixture.loadProcess("CONDUCTOR M1 { THICKNESS=.1 RHO=.012 " + density_polynomial + "}");
         addDensityRectangleOfHeight(10300);
         fixture.addGeometry();
         translateDensityQuery();
         RCXVP.process();
         // D=.206 gives t=.1*(1+.206)=.1206, so R=.06/.1206.
         fixture.extractAndExpect(.06 / .1206);
       }},
      {"capacitive etch does not supply resistance polynomial width", [] {
         ResistanceFixture fixture;
         fixture.mapping_text = "M1 M1\nV1 via1\n";
         fixture.loadProcess(R"(CONDUCTOR M1 { THICKNESS=.1 RHO=.012 CAPACITIVE_ONLY_ETCH=.02
           POLYNOMIAL_BASED_THICKNESS_VARIATION {
             DENSITY_POLYNOMIAL_ORDERS {0} SI_WIDTH_POLYNOMIAL_ORDERS {1}
             POLYNOMIAL_COEFFICIENTS {1} DENSITY_BOUNDS_VS_WIDTH {(.2 0 1)}
           } })");
         addDensityRectangle();
         fixture.addGeometry();
         fixture.extractAndExpect(.5);
       }},
      {"nonpositive polynomial thickness fails extraction", [] {
         ResistanceFixture fixture;
         fixture.mapping_text = "M1 M1\nV1 via1\n";
         fixture.defer_geometry = true;
         fixture.loadProcess(R"(CONDUCTOR M1 { THICKNESS=.1 RHO=.012
           POLYNOMIAL_BASED_THICKNESS_VARIATION {
             DENSITY_POLYNOMIAL_ORDERS {0} WIDTH_POLYNOMIAL_ORDERS {0}
             POLYNOMIAL_COEFFICIENTS {-2} DENSITY_BOUNDS_VS_WIDTH {(.2 0 1)}
           } })");
         addDensityRectangle();
         fixture.addGeometry();
         fixture.expectInvalidGeometry();
       }},
      {"fabricated density uses the union of layout metal in the window", [] {
         ResistanceFixture fixture;
         fixture.defer_geometry = true;
         fixture.loadProcess("USE_SI_DENSITY=YES\nCONDUCTOR metal1 { THICKNESS=.1 RHO=.012 " + density_polynomial + "}");
         fixture.addGeometry(false, 100, 200, false, false, true);
         addDensityTracks();
         fixture.expectFabricatedDensity(.4 / 50);
       }},
      {"fabricated density includes the etched widths of both tracks", [] {
         ResistanceFixture fixture;
         fixture.defer_geometry = true;
         fixture.loadProcess("USE_SI_DENSITY=YES\nCONDUCTOR metal1 { THICKNESS=.1 RHO=.012"
                             " ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.2} SPACINGS {.1} VALUES {.01}} " + density_polynomial + "}");
         fixture.addGeometry(false, 100, 200, false, false, true);
         addDensityTracks();
         fixture.expectFabricatedDensity(.36 / 50);
       }},
      {"fabricated density counts the intersection of etched tracks once", [] {
         ResistanceFixture fixture;
         fixture.defer_geometry = true;
         fixture.loadProcess("USE_SI_DENSITY=YES\nCONDUCTOR metal1 { THICKNESS=.1 RHO=.012"
                             " ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.2} SPACINGS {.1} VALUES {-.06}} " + density_polynomial + "}");
         fixture.addGeometry();
         addDensityTracks();
         // Each width grows to .32 um, with .02 um of shared metal.
         fixture.expectFabricatedDensity(.62 / 50);
       }},
      {"fabricated density moves exterior walls and hole boundaries", [] {
         for (const bool expand : {false, true}) {
           ResistanceFixture fixture;
           fixture.defer_geometry = true;
           fixture.loadProcess("USE_SI_DENSITY=YES\nCONDUCTOR metal1 { THICKNESS=.1 RHO=.012 ETCH="
                               + std::string(expand ? "-.02 " : ".02 ") + density_polynomial + "}");
           fixture.addGeometry();
           auto& layout = RCXDM.getDatabase().get_layout_data();
           layout.get_routing_layer_map()[0] = RoutingLayer{};
           for (const auto& rect : {GTLRectInt(-2000,-2000,2000,-1000), GTLRectInt(-2000,1000,2000,2000),
                                    GTLRectInt(-2000,-1000,-1000,1000), GTLRectInt(1000,-1000,2000,1000)})
             layout.get_density_metal_shapes().emplace_back(0, rect);
           // Outer and inner square sides move by .04 um in opposite directions.
           fixture.expectFabricatedDensity((expand ? 12.48 : 11.52) / 2500);
         }
       }},
      {"successive spacing tables preserve narrow metal beside a partial neighbor", [] {
         ResistanceFixture fixture;
         fixture.defer_geometry = true;
         const std::string stage = " ETCH_VS_WIDTH_AND_SPACING {SPACINGS {.1 .3} VALUES {0 .01}} ";
         fixture.loadProcess("USE_SI_DENSITY=YES\nCONDUCTOR metal1 {THICKNESS=.1 RHO=.012 ETCH=.002 "
                             + stage + stage + density_polynomial + "}");
         fixture.addGeometry();
         auto& layout = RCXDM.getDatabase().get_layout_data();
         layout.get_routing_layer_map()[0] = RoutingLayer{};
         layout.get_density_metal_shapes().emplace_back(0, GTLRectInt(0,0,400,100));
         layout.get_density_metal_shapes().emplace_back(0, GTLRectInt(100,200,300,300));
         // The lower rectangle has a raised section under its neighbor after the two stages.
         fixture.expectFabricatedDensity((.356*.056 + .176*.02 + .156*.076) / 2500);
       }},
      {"only the facing walls etch when the open-side table entry is zero", [] {
         ResistanceFixture fixture;
         fixture.defer_geometry = true;
         fixture.loadProcess("USE_SI_DENSITY=YES\nCONDUCTOR metal1 { THICKNESS=.1 RHO=.012"
                             " ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.1 2.0} SPACINGS {.1 1.9} VALUES {.01 0 0 0}} "
                             + density_polynomial + "}");
         fixture.addGeometry(false, 100, 200, false, false, true);
         addDensityTracks();
         // At W=.2 and S=.1 the facing side loses .01 * (2-.2)/(2-.1).
         fixture.expectFabricatedDensity((.4 - 2 * .01 * 1.8 / 1.9) / 50);
       }},
      {"etch tables keep feeding their result back into both indexes", [] {
         ResistanceFixture fixture;
         fixture.loadProcess(R"(CONDUCTOR metal1 {THICKNESS=.1 RPSQ=.12
           ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.2} VALUES {.01}}
           ETCH_VS_WIDTH_AND_SPACING {SPACINGS {.1 .12} VALUES {0 .01}}})");
         fixture.addGeometry(false, 100, 200, false, false, true);
         // The first stage opens the gap to .12. Each side loses .01 again.
         fixture.extractAndExpect(.12 / .16);
       }},
      {"a scalar ETCH applies after every etch table", [] {
         // The tables narrow the wire first and the scalar ETCH then narrows what
         // they produced; the tables never see the scalar, because they are
         // indexed by the geometry that reaches them.
         ResistanceFixture fixture;
         fixture.loadProcess(R"(CONDUCTOR metal1 {THICKNESS=.1 RPSQ=.12 ETCH=.02
           ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.2} VALUES {.01}}})");
         fixture.addGeometry(false, 100, 200, false, false, true);
         // Width .2 - 2*.01 from the table, then - 2*.02 from the scalar = .14,
         // so the sheet resistance .12 over .14 is .8571428571428571.
         fixture.extractAndExpect(.8571428571428571);
       }},
      {"missing neighbors use the widest spacing endpoint", [] {
         // An open side is not a side at zero spacing: the table clamps at or
         // below its first entry, so a small sentinel would read the tightest
         // spacing and invert the physics.  An open side therefore reads the
         // widest entry, where the pull-back saturates.
         checkWire(R"(RPSQ=.12 ETCH_VS_WIDTH_AND_SPACING {SPACINGS {.1 .3} VALUES {.01 .03}})",
                   .8571428571428571);
       }},
      {"a density basis alone does not demand density", [] {
         // A constant table on a fabricated basis never reads a density, so it must
         // extract exactly like the same table on a drawn basis: no density index,
         // no approximation switch, same resistance.
         const std::string constant = R"( POLYNOMIAL_BASED_THICKNESS_VARIATION {
           DENSITY_POLYNOMIAL_ORDERS {0} WIDTH_POLYNOMIAL_ORDERS {0} POLYNOMIAL_COEFFICIENTS {0} })";
         double drawn = 0, fabricated = 0;
         for (const bool fabricated_basis : {false, true}) {
           ResistanceFixture fixture;
           fixture.loadProcess(std::string(fabricated_basis ? "USE_SI_DENSITY=YES\n" : "") + "CONDUCTOR metal1 { THICKNESS=.1 RHO=.012 "
                               + constant + "}");
           fixture.addGeometry();
           RCXVP.process();
           RCXRE.extract();
           const auto& resistance = RCXDM.getDatabase().get_rc_data().get_corner_net_resistance_list(ircx::CornerNetIdx(0, 0));
           if (resistance.empty()) throw std::runtime_error("constant thickness extraction produced no resistance");
           (fabricated_basis ? fabricated : drawn) = resistance.front();
         }
         if (!(drawn > 0) || std::abs(drawn - fabricated) > 1e-12)
           throw std::runtime_error("a constant thickness table changed with the density basis: drawn "
                                    + std::to_string(drawn) + ", fabricated " + std::to_string(fabricated));
       }},
      {"a sidewall angle leaves the fabricated fraction alone", [] {
         ResistanceFixture fixture;
         fixture.mapping_text = "M1 M1\nV1 via1\n";
         fixture.defer_geometry = true;
         fixture.loadProcess("USE_SI_DENSITY=YES\nCONDUCTOR M1 { THICKNESS=.1 RHO=.012 SIDE_TANGENT=.2"
                             " ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.2} SPACINGS {.1} VALUES {.01}} " + density_polynomial + "}");
         fixture.addGeometry(false, 100, 200, false, false, true);
         addDensityTracks();
         fixture.expectFabricatedDensity(.36 / 50);
       }},
      {"shared table geometry applies common scalar and own domain table", [] {
         ResistanceFixture fixture;
         fixture.loadProcess(R"(CONDUCTOR metal1 {THICKNESS=.1 RPSQ=.12 ETCH=.005 RESISTIVE_ONLY_ETCH=.005
           ETCH_VS_WIDTH_AND_SPACING RESISTIVE_ONLY {WIDTHS {.2} VALUES {.01}}
           ETCH_VS_WIDTH_AND_SPACING CAPACITIVE_ONLY {WIDTHS {.2} VALUES {.02}}})");
         fixture.addGeometry();
         const auto& interval = RCXDM.getDatabase().get_corner_net_etch_profile_pool().get_item({0,0}).get_edge_interval_list(0)[0];
         // Resistance keeps its own table and both applicable scalar terms.
         expectNear(interval.get_width(), .2);
         expectNear(interval.get_resistance_geometry().width, .16);
         expectNear(interval.get_resistance_geometry().thickness, .1);
         fixture.extractAndExpect(.75);
       }},
      {"width-spacing sheet resistance works with and without polynomial thickness", [] {
         const std::string body = R"(CONDUCTOR metal1 {THICKNESS=.1
           RPSQ_VS_WIDTH_AND_SPACING {WIDTHS {.1 .3} VALUES {.08 .16}})";
         const std::string constant = R"( POLYNOMIAL_BASED_THICKNESS_VARIATION {
           DENSITY_POLYNOMIAL_ORDERS {0} WIDTH_POLYNOMIAL_ORDERS {0} WIDTH_RANGES {.1}
           POLYNOMIAL_COEFFICIENTS {0} POLYNOMIAL_COEFFICIENTS {0} })";
         for (bool has_polynomial : {false, true}) {
           ResistanceFixture fixture;
           fixture.loadInput(body + (has_polynomial ? constant : "") + "}");
           fixture.addGeometry();
           fixture.extractAndExpect(.6);
         }
       }},
      {"native via scalar resistance scales with cut area", [] {
         ResistanceFixture fixture;
         fixture.loadInput("VIA via1 {AREA=.01 RPV=4}");
         fixture.addGeometry(true, 100, 200);
         fixture.extractAndExpect(2);
       }},
  };
}

}  // namespace ircx::test
