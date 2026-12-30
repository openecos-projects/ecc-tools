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
#include <sys/wait.h>
#include <unistd.h>

#include "support/ResistanceFixture.hpp"

namespace ircx::test {

std::vector<Test> wireTests()
{
  return {
      {"later etch stages see the cross-section the earlier ones produced", [] {
         ResistanceFixture fixture;
         fixture.loadProcess(R"(CONDUCTOR metal1 { THICKNESS=.1 RPSQ=.12
           ETCH_VS_WIDTH_AND_SPACING { WIDTHS {.2} VALUES {.01} }
           ETCH_VS_WIDTH_AND_SPACING { SPACINGS {.1 .12} VALUES {0 .01} }
         })");
         // Both facing walls retreat by .01, so the second stage reads gap .12.
         fixture.addGeometry(false, 100, 200, false, false, true);
         fixture.extractAndExpect(.12 / .16);
       }},
      {"special wires participate in the same etch stages", [] {
         ResistanceFixture fixture;
         fixture.defer_geometry = true;
         fixture.loadProcess(R"(CONDUCTOR metal1 { THICKNESS=.1 RPSQ=.12
           ETCH_VS_WIDTH_AND_SPACING { WIDTHS {.2} VALUES {.01} }
           ETCH_VS_WIDTH_AND_SPACING { SPACINGS {.1 .12} VALUES {0 .01} }
         })");
         fixture.addGeometry(false, 100, 200, false, false, true);
         auto& database = RCXDM.getDatabase();
         auto& topology = database.get_topo_pool();
         TopoEdge special;
         special.set_layer_idx(0);
         special.set_shape(GTLRectInt(0, 500, 1000, 700));
         topology.add_special_edge_list({special});
         auto& interval = database.get_net_env_list()[1].get_edge_interval_list(0)[0];
         interval.set_upper_adjacent_edge(&topology.get_special_edge_pool()[0]);
         interval.set_upper_spacing(300);
         EdgeEnvInterval special_interval;
         special_interval.set_start_coord(0);
         special_interval.set_end_coord(1000);
         special_interval.set_lower_adjacent_edge(&topology.get_net_edge_list(1)[0]);
         special_interval.set_lower_spacing(300);
         database.get_special_edge_env_list() = {{special_interval}};
         for (int pass = 0; pass < 2; ++pass) {
           RCXVP.process();
           RCXRE.extract();
           auto& rc = RCXDM.getDatabase().get_rc_data();
           expectNear(rc.get_corner_net_resistance_list({0, 0}).at(0), .12 / .16);
           expectNear(rc.get_corner_net_resistance_list({0, 1}).at(0), .12 / .16);
         }
       }},
      {"an isolated special wire does not invalidate regular net geometry", [] {
         ResistanceFixture fixture;
         fixture.defer_geometry = true;
         fixture.loadProcess("CONDUCTOR metal1 {THICKNESS=.1 RPSQ=.12 ETCH=.02}");
         fixture.addGeometry();
         TopoEdge isolated;
         isolated.set_layer_idx(0);
         isolated.set_shape(GTLRectInt(0,10000,1000,10010));
         RCXDM.getDatabase().get_topo_pool().add_special_edge_list({isolated});
         RCXDM.getDatabase().get_special_edge_env_list().resize(1);
         RCXVP.process();
         fixture.extractAndExpect(.75);
       }},
      {"an outer neighbor changes the later etch over only half the master", [] {
         ResistanceFixture fixture;
         fixture.defer_geometry = true;
         fixture.loadProcess(R"(CONDUCTOR metal1 {THICKNESS=.1 RPSQ=.12
           ETCH_VS_WIDTH_AND_SPACING {SPACINGS {.1 .3} VALUES {.01 .03}}
           ETCH_VS_WIDTH_AND_SPACING {WIDTHS {.16 .18} VALUES {.01 .02}}
           ETCH_VS_WIDTH_AND_SPACING {SPACINGS {.15 .16} VALUES {0 .01}}})");
         fixture.addGeometry();
         auto& database = RCXDM.getDatabase();
         auto& topology = database.get_topo_pool();
         auto* master = &topology.get_net_edge_list(0)[0];
         auto* neighbor = &topology.get_net_edge_list(1)[0];
         neighbor->set_shape(GTLRectInt(0, -400, 1000, -200));
         TopoEdge upper, outer;
         upper.set_layer_idx(0); outer.set_layer_idx(0);
         upper.set_shape(GTLRectInt(0, 200, 1000, 400));
         outer.set_shape(GTLRectInt(500, -700, 1000, -500));
         topology.add_special_edge_list({upper, outer});
         auto* upper_edge = &topology.get_special_edge_pool()[0];
         auto* outer_edge = &topology.get_special_edge_pool()[1];
         auto interval = [](int32_t start, int32_t end, TopoEdge* lower, TopoEdge* upper) {
           EdgeEnvInterval value;
           value.set_start_coord(start); value.set_end_coord(end);
           value.set_lower_adjacent_edge(lower); value.set_upper_adjacent_edge(upper);
           value.set_lower_spacing(300); value.set_upper_spacing(300);
           return value;
         };
         database.get_net_env_list().assign(2, NetEnv{});
         database.get_net_env_list()[0].append_edge_interval_list({interval(0, 1000, neighbor, upper_edge)});
         database.get_net_env_list()[1].append_edge_interval_list({interval(0, 500, nullptr, master), interval(500, 1000, outer_edge, master)});
         database.get_special_edge_env_list() = {{interval(0, 1000, master, nullptr)}, {interval(500, 1000, nullptr, neighbor)}};
         RCXVP.process();
         RCXRE.extract();
         // The final stage sees the .16 lower gap only over the second half.
         expectNear(database.get_rc_data().get_corner_net_resistance_list({0, 0}).at(0), .06 / .14 + .06 / .13);
         const auto intervals = database.get_corner_net_etch_profile_pool().get_item({0, 0}).get_edge_interval_list(0);
         require(intervals.size() == 2, "the outer neighbor boundary did not reach the master");
         expectNear(intervals[0].get_end_coord(), .5);
         expectNear(intervals[1].get_start_coord(), .5);
         expectNear(intervals[0].get_resistance_geometry().width, .14);
         expectNear(intervals[1].get_resistance_geometry().width, .13);
       }},
      {"capacitance etch preserves drawn and resistance geometry", [] {
         ResistanceFixture fixture;
         fixture.loadProcess("CONDUCTOR metal1 { THICKNESS=.1 RPSQ=.12 CAPACITIVE_ONLY_ETCH=.02 }");
         fixture.addGeometry();
         const auto& interval = RCXDM.getDatabase().get_corner_net_etch_profile_pool().get_item({0, 0}).get_edge_interval_list(0)[0];
         expectNear(interval.get_width(), .2);
         fixture.extractAndExpect(.6);
       }},
      {"interval geometry uses database centers and half widths", [] {
         ResistanceFixture fixture;
         fixture.defer_geometry = true;
         fixture.loadProcess("CONDUCTOR metal1 { THICKNESS=.1 RPSQ=.12 }");
         fixture.addGeometry(false, 100, 200, false, false, true);
         auto& database = RCXDM.getDatabase();
         database.get_topo_pool().get_net_edge_list(0)[0].set_shape(GTLRectInt(0, -50, 1000, 50));
         database.get_topo_pool().get_net_edge_list(1)[0].set_shape(GTLRectInt(0, 50, 1000, 151));
         database.get_net_env_list()[0].get_edge_interval_list(0)[0].set_upper_spacing(100);
         database.get_net_env_list()[1].get_edge_interval_list(0)[0].set_lower_spacing(100);
         RCXVP.process();
         const auto& upper = database.get_corner_net_etch_profile_pool().get_item({0, 1}).get_edge_interval_list(0)[0];
         expectNear(upper.get_center(), .1005);
         expectNear(upper.get_width(), .101);
         expectNear(upper.get_lower_spacing(), 0);
       }},
      {"no scalar etch", [] { checkWire("RPSQ=0.12", 0.6); }},
      {"resistive shrink", [] { checkWire("RPSQ=0.12 RESISTIVE_ONLY_ETCH=0.02", 0.75); }},
      {"resistive expansion", [] { checkWire("RPSQ=0.12 RESISTIVE_ONLY_ETCH=-0.025", 0.48); }},
      {"scale before scalar etch", [] { checkWire("RPSQ=0.12 RESISTIVE_ONLY_ETCH=0.02", 1.0, 0.5); }},
      {"vertical reversed wire", [] { checkWire("RPSQ=0.12 RESISTIVE_ONLY_ETCH=0.02", 0.75, 1.0, 25.0, true, true); }},
      {"common plus resistive etch", [] { checkWire("RPSQ=0.12 ETCH=0.005 RESISTIVE_ONLY_ETCH=0.02", 0.8); }},
      {"silicon width for RHO", [] { checkWire("RHO=0.012 RESISTIVE_ONLY_ETCH=0.02", 0.75); }},
      {"silicon width for RPSQ table", [] {
         checkWire("RESISTIVE_ONLY_ETCH=0.02 RPSQ_VS_SI_WIDTH { (0.16,0.08) (0.20,0.12) }", 0.5);
       }},
      {"sheet resistance stays linear in width", [] { checkWire("RPSQ_VS_SI_WIDTH { (0.1,0.08) (0.3,0.16) }", 0.6); }},
      {"silicon width for temperature table", [] {
         checkWire("RPSQ=0.12 RESISTIVE_ONLY_ETCH=0.02 CRT_VS_SI_WIDTH { (0.16,0.002,0) (0.20,0.004,0) }", 0.9, 1.0, 125.0);
       }},
      {"exclude capacitance only etch", [] {
         checkWire(R"(RPSQ=0.12 RESISTIVE_ONLY_ETCH=0.02 CAPACITIVE_ONLY_ETCH=0.05
           ETCH_VS_WIDTH_AND_SPACING CAPACITIVE_ONLY { WIDTHS {0.2} SPACINGS {0.1} VALUES {0.03} })", 0.75);
       }},
      {"sequential tables before scalar etch", [] {
         // At width .18 the second table interpolates to .01 per side.
         checkWire(R"(RPSQ=0.12 RESISTIVE_ONLY_ETCH=0.02
           ETCH_VS_WIDTH_AND_SPACING { WIDTHS {0.2} SPACINGS {0.1} VALUES {0.01} }
           ETCH_VS_WIDTH_AND_SPACING RESISTIVE_ONLY { WIDTHS {0.16 0.20} SPACINGS {0.1} VALUES {0.005 0.015} })", 1.0);
       }},
      {"fill spacing metadata does not replace wire geometry", [] {
         // The declared sidewall expansion gives width .22 and R=.12/.22.
         checkWire(R"(RPSQ=0.12 FILL_SPACING=0.01
           ETCH_VS_WIDTH_AND_SPACING { WIDTHS {0.2} SPACINGS {0.1} VALUES {-0.01} })", 0.12 / 0.22);
       }},
      {"wire expansion is independent of fill spacing metadata", [] {
         // The declared sidewall expansion gives width .22 regardless of the fill metadata.
         checkWire(R"(RPSQ=0.12 FILL_SPACING=0.5
           ETCH_VS_WIDTH_AND_SPACING { WIDTHS {0.2} SPACINGS {0.1} VALUES {-0.01} })", 0.12 / 0.22);
       }},
      {"stdcell collinear pin pads clip resistance while top-level ports keep full span", [] {
         ResistanceFixture fixture;
         fixture.loadProcess("CONDUCTOR metal1 { THICKNESS=0.1 RPSQ=0.12 }");
         fixture.addGeometry(false, 100, 200, false, false, true);
         auto& database = RCXDM.getDatabase();
         auto& net_list = database.get_layout_data().get_net_list();

         // Net 0: 1.0um wire [0, 1000] x [-100, 100] with two collinear stdcell pins u1:Y [-100, 350] and u2:A [750, 1100]
         // Exposed span = [350, 750] = 0.400um -> R = 0.12 * 0.4 / 0.2 = 0.24 ohm.
         Pin p1;
         p1.set_pin_name("u1:Y");
         LayerShape ls1;
         ls1.set_layer_idx(0);
         ls1.set_shape(GTLRectInt(-100, -100, 350, 100));
         p1.get_layer_shape_list().push_back(ls1);
         Pin p2;
         p2.set_pin_name("u2:A");
         LayerShape ls2;
         ls2.set_layer_idx(0);
         ls2.set_shape(GTLRectInt(750, -100, 1100, 100));
         p2.get_layer_shape_list().push_back(ls2);
         net_list[0].get_pin_list().push_back(p1);
         net_list[0].get_pin_list().push_back(p2);

         // Net 1: 1.0um wire [0, 1000] x [200, 400] with top-level IO port "io_in" (no ':') -> unclipped R = 0.60 ohm.
         Pin io_port;
         io_port.set_pin_name("io_in");
         LayerShape ls_port;
         ls_port.set_layer_idx(0);
         ls_port.set_shape(GTLRectInt(-100, 200, 350, 400));
         io_port.get_layer_shape_list().push_back(ls_port);
         net_list[1].get_pin_list().push_back(io_port);

         RCXRE.extract();
         expectNear(database.get_rc_data().get_corner_net_resistance_list({0, 0}).at(0), 0.24);
         expectNear(database.get_rc_data().get_corner_net_resistance_list({0, 1}).at(0), 0.60);
       }},
      {"stdcell interior jog and <=1-square abutting pin bridge use 1e-3 ohm floor", [] {
         ResistanceFixture fixture;
         fixture.defer_geometry = true;
         fixture.loadProcess("CONDUCTOR metal1 { THICKNESS=0.1 RPSQ=0.12 }");
         fixture.addGeometry(false, 100, 200, false, false, false);
         auto& database = RCXDM.getDatabase();
         auto& net_list = database.get_layout_data().get_net_list();

         // Net 0: completely inside collinear stdcell pin u1:Y [-50, 1050] -> 1e-3 ohm floor.
         Pin p_full;
         p_full.set_pin_name("u1:Y");
         LayerShape ls_full;
         ls_full.set_layer_idx(0);
         ls_full.set_shape(GTLRectInt(-50, -100, 1050, 100));
         p_full.get_layer_shape_list().push_back(ls_full);
         net_list[0].get_pin_list().push_back(p_full);

         // Net 1: 0.40um horizontal bridge [0, 400] (width 0.20um) between two perpendicular vertical pin bars
         // [-100, 100] and [300, 500] (clear gap = 200 DBU <= width 200 DBU) -> 1e-3 ohm floor.
         database.get_topo_pool().get_node(2).set_point(GTLPointInt(0, 300));
         database.get_topo_pool().get_node(3).set_point(GTLPointInt(400, 300));
         auto& edge1 = database.get_topo_pool().get_net_edge_list(1)[0];
         edge1.set_start_node_idx(2);
         edge1.set_end_node_idx(3);
         edge1.set_shape(GTLRectInt(0, 200, 400, 400));
         database.get_net_env_list()[1].get_edge_interval_list(0)[0].set_end_coord(400);
         Pin p_left;
         p_left.set_pin_name("u2:Y");
         LayerShape ls_l;
         ls_l.set_layer_idx(0);
         ls_l.set_shape(GTLRectInt(-100, 100, 100, 600));
         p_left.get_layer_shape_list().push_back(ls_l);
         Pin p_right;
         p_right.set_pin_name("u3:A");
         LayerShape ls_r;
         ls_r.set_layer_idx(0);
         ls_r.set_shape(GTLRectInt(300, 100, 500, 600));
         p_right.get_layer_shape_list().push_back(ls_r);
         net_list[1].get_pin_list().push_back(p_left);
         net_list[1].get_pin_list().push_back(p_right);

         RCXVP.process();
         RCXRE.extract();
         expectNear(database.get_rc_data().get_corner_net_resistance_list({0, 0}).at(0), 1e-3);
         expectNear(database.get_rc_data().get_corner_net_resistance_list({0, 1}).at(0), 1e-3);
       }},
      {"collinear short exit neck before L-turn and via landing 0.425-square spreading", [] {
         ResistanceFixture fixture;
         fixture.defer_geometry = true;
         fixture.loadProcess(
             "CONDUCTOR metal1 { THICKNESS=0.2 RPSQ=0.0914 } "
             "CONDUCTOR metal2 { THICKNESS=0.2 RPSQ=0.0914 } "
             "VIA via1 { FROM=metal1 TO=metal2 AREA=0.0081 RPV=2.0 }",
             0.9);
         auto& database = RCXDM.getDatabase();
         auto& layout = database.get_layout_data();
         database.get_layer_table().register_design_layer(2, "M2");

         layout.get_net_list().assign(2, Net{});
         auto& pool = database.get_topo_pool();
         pool = TopoPool{};
         database.get_net_env_list().assign(2, NetEnv{});

         // Net 0: Vertical exit neck (0,0)->(0,220) (width 100) exiting collinear pin [0,-300..85]
         //        and turning horizontally (0,220)->(500,220). Exposed neck = 135 DBU = 1.35 sq -> 0.12339 Ohm.
         {
           std::vector<TopoNode> nodes(3, TopoNode(0));
           nodes[0].set_point(GTLPointInt(0, 0));
           nodes[1].set_point(GTLPointInt(0, 220));
           nodes[2].set_point(GTLPointInt(500, 220));

           TopoEdge e0(0);
           e0.set_layer_idx(0);
           e0.set_start_node_idx(0);
           e0.set_end_node_idx(1);
           e0.set_shape(GTLRectInt(-50, -50, 50, 270));

           TopoEdge e1(0);
           e1.set_layer_idx(0);
           e1.set_start_node_idx(1);
           e1.set_end_node_idx(2);
           e1.set_shape(GTLRectInt(-50, 170, 550, 270));

           pool.add_net(std::move(nodes), {e0, e1});

           EdgeEnvInterval iv0;
           iv0.set_start_coord(0);
           iv0.set_end_coord(220);
           EdgeEnvInterval iv1;
           iv1.set_start_coord(0);
           iv1.set_end_coord(500);
           database.get_net_env_list()[0].append_edge_interval_list({iv0});
           database.get_net_env_list()[0].append_edge_interval_list({iv1});

           Pin p_out;
           p_out.set_pin_name("u_drv:Y");
           LayerShape ls;
           ls.set_layer_idx(0);
           ls.set_shape(GTLRectInt(-50, -300, 50, 85));
           p_out.get_layer_shape_list().push_back(ls);
           layout.get_net_list()[0].get_pin_list().push_back(p_out);
         }

         // Net 1: 600 DBU horizontal jumper (0,0)->(600,0) (width 100) terminated by two vias at global nodes 3 and 4.
         //        6.00 nominal squares + 2 * 0.425 via-landing squares = 6.85 * 0.0914 = 0.62609 Ohm.
         {
           std::vector<TopoNode> nodes(4, TopoNode(1));
           nodes[0].set_point(GTLPointInt(0, 0));
           nodes[1].set_point(GTLPointInt(600, 0));
           nodes[2].set_point(GTLPointInt(0, 0));
           nodes[3].set_point(GTLPointInt(600, 0));

           TopoEdge ew(1);
           ew.set_layer_idx(0);
           ew.set_start_node_idx(0);
           ew.set_end_node_idx(1);
           ew.set_shape(GTLRectInt(-50, -50, 650, 50));

           TopoEdge ev0(1);
           ev0.set_layer_idx(1);
           ev0.set_start_node_idx(2);
           ev0.set_end_node_idx(0);
           ev0.set_via_name("v_lo");
           ev0.set_shape(GTLRectInt(-50, -50, 50, 50));

           TopoEdge ev1(1);
           ev1.set_layer_idx(1);
           ev1.set_start_node_idx(1);
           ev1.set_end_node_idx(3);
           ev1.set_via_name("v_hi");
           ev1.set_shape(GTLRectInt(550, -50, 650, 50));

           pool.add_net(std::move(nodes), {ew, ev0, ev1});
           for (TopoEdge& e : pool.get_net_edge_list(1)) {
             e.set_start_node_idx(pool.get_node_idx(1, e.get_start_node_idx()));
             e.set_end_node_idx(pool.get_node_idx(1, e.get_end_node_idx()));
           }

           EdgeEnvInterval ivw;
           ivw.set_start_coord(0);
           ivw.set_end_coord(600);
           database.get_net_env_list()[1].append_edge_interval_list({ivw});
           database.get_net_env_list()[1].append_edge_interval_list({});
           database.get_net_env_list()[1].append_edge_interval_list({});
         }

         RCXVP.process();
         RCXRE.extract();
         expectNear(database.get_rc_data().get_corner_net_resistance_list({0, 0}).at(0), 0.12339);
         expectNear(database.get_rc_data().get_corner_net_resistance_list({0, 1}).at(0), 0.62609);
       }},
  };
}

std::vector<Test> viaTests()
{
  return {
      {"reference area", [] { checkVia("AREA=0.01 RPV=4", 4.0, 100, 100); }},
      {"larger rectangular cut", [] { checkVia("AREA=0.01 RPV=4", 2.0); }},
      {"smaller cut", [] { checkVia("AREA=0.01 RPV=4", 8.0, 50, 100); }},
      {"squared geometry scale", [] { checkVia("AREA=0.01 RPV=4", 8.0, 100, 200, 0.5); }},
      {"temperature after area conversion", [] { checkVia("AREA=0.01 RPV=4 CRT1=0.002 CRT2=0.00001", 2.6, 100, 200, 1.0, 125.0); }},
      {"area after resistance etch", [] {
         checkVia(R"(AREA=0.01 RPV=4
           ETCH_VS_WIDTH_AND_LENGTH RESISTIVE_ONLY { WIDTHS {0.1} LENGTHS {0.2} VALUES {(0.025,0.01)} })", 3.3333333333333333);
       }},
      {"ignore capacitance only via etch", [] {
         checkVia(R"(AREA=0.01 RPV=4
           ETCH_VS_WIDTH_AND_LENGTH CAPACITIVE_ONLY { WIDTHS {0.1} LENGTHS {0.2} VALUES {(0.025,0.01)} })", 2.0);
       }},
      {"area table is not scaled again", [] { checkVia("AREA=0.01 RPV_VS_AREA { (0.01,4) (0.02,3) (0.04,1.5) }", 3.0); }},
      {"via conductance uses adjacent area entries", [] { checkVia("AREA=0.01 RPV_VS_AREA { (0.005,6) (0.01,4) (0.03,2) }", 8.0 / 3.0); }},
  };
}

std::vector<Test> invalidTests()
{
  return {
      {"collapsed wire", [] {
         ResistanceFixture fixture;
         fixture.defer_geometry = true;
         fixture.loadProcess("CONDUCTOR metal1 { THICKNESS=0.1 RPSQ=0.12 RESISTIVE_ONLY_ETCH=0.1 }");
         fixture.addGeometry();
         fixture.expectInvalidGeometry();
       }},
      {"zero cut area", [] {
         ResistanceFixture fixture;
         fixture.loadProcess("VIA via1 { AREA=0.01 RPV=4 }");
         fixture.addGeometry(true, 0, 200);
         fixture.expectInvalidGeometry();
       }},
      {"missing reference area", [] {
         ResistanceFixture fixture;
         fixture.loadProcess("VIA via1 { RPV=4 }");
         fixture.addGeometry(true);
         fixture.expectInvalidGeometry();
       }},
      {"nonpositive reference area", [] {
         ResistanceFixture fixture;
         try { fixture.loadProcess("VIA via1 { AREA=-0.01 RPV=4 }"); }
         catch (const std::exception&) { return; }
         throw std::runtime_error("invalid reference area accepted by loader");
       }},
      {"nonfinite reference area", [] {
         ResistanceFixture fixture;
         fixture.loadProcess("VIA via1 { AREA=0.01 RPV=4 }");
         auto& corner = RCXDM.getDatabase().get_corner_data_list()[0];
         auto model = std::make_shared<itf::Technology>(*corner.get_process_technology());
         model->vias[0].area = std::numeric_limits<double>::infinity();
         corner.set_process_technology(std::move(model));
         fixture.addGeometry(true);
         fixture.expectInvalidGeometry();
       }},
  };
}

void checkExistingScaledGeometry(double scale)
{
  ResistanceFixture fixture;
  fixture.loadProcess(R"(CONDUCTOR metal1 { THICKNESS=0.1 RHO=0.02
    ETCH_VS_WIDTH_AND_SPACING { WIDTHS {0.05 0.4} SPACINGS {0.05 0.5} VALUES {0.02 0.02 0.02 0.02} } })");
  auto& corner = RCXDM.getDatabase().get_corner_data_list()[0];
  auto model = std::make_shared<itf::Technology>(*corner.get_process_technology());
  model->globals.half_node_scale = scale;
  corner.set_process_technology(std::move(model));
  fixture.defer_geometry = !std::isfinite(scale) || scale <= 0;
  fixture.addGeometry();
  if (!std::isfinite(scale) || scale <= 0.0) {
    fixture.expectInvalidGeometry();
  } else {
    // Independent hand-calculated expectations for the existing scale cases (one micron wire).
    const std::map<double, double> expected{{0.9, 1.2857142857142858}, {0.73, 1.3773584905660377}, {1.0, 1.25}};
    fixture.extractAndExpect(expected.at(scale));
  }
}

}  // namespace ircx::test

int main(int argc, char** argv)
{
  using namespace ircx;
  using namespace ircx::test;
  setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);
  try {
    const std::string group = argc > 1 ? argv[1] : "0.9";
    std::vector<Test> tests;
    if (group == "logger_exit") {
      // A child exercises the normal CLI contract without terminating this test.
      ResistanceFixture fixture;
      int output[2];
      if (pipe(output) != 0)
        throw std::runtime_error("pipe failed");
      std::cout.flush();
      const auto child = fork();
      if (child < 0)
        throw std::runtime_error("fork failed");
      if (child == 0) {
        close(output[0]);
        if (dup2(output[1], STDOUT_FILENO) < 0)
          _exit(99);
        close(output[1]);
        unsetenv("ECC_LOGGER_THROW_ON_ERROR");
        fixture.loadConfiguration("[");
        _exit(0);
      }
      close(output[1]);
      std::string log;
      char buffer[1024];
      for (ssize_t size; (size = read(output[0], buffer, sizeof(buffer))) > 0;)
        log.append(buffer, size);
      close(output[0]);
      int status = 0;
      if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != EXIT_FAILURE
          || log.find("Invalid JSON in config file") == std::string::npos || log.find("Error") == std::string::npos)
        throw std::runtime_error("CLI failure did not log and exit through the common logger");
      return EXIT_SUCCESS;
    }
    if (group == "nominal_density") {
      for (double scale : {1.0, 0.9}) {
        for (bool vertical : {false, true}) {
          ResistanceFixture fixture;
          fixture.defer_geometry = true;
          fixture.loadProcess(R"(CONDUCTOR metal1 { THICKNESS=2 RHO=0.4
            POLYNOMIAL_BASED_THICKNESS_VARIATION {
              DENSITY_POLYNOMIAL_ORDERS={2} WIDTH_POLYNOMIAL_ORDERS={0}
              POLYNOMIAL_COEFFICIENTS={1} DENSITY_BOUNDS_VS_WIDTH={(0.2 0 1)}
            } })", scale);
          auto& layout = RCXDM.getDatabase().get_layout_data();
          layout.get_routing_layer_map()[0] = RoutingLayer{};
          Patch metal;
          metal.set_layer_idx(0);
          metal.set_shape(vertical ? GTLRectInt(-25000,-24500,25000,25500) : GTLRectInt(-24500,-25000,25500,25000));
          layout.get_net_list()[0].get_patch_list().push_back(metal);
          fixture.addGeometry(false,100,200,vertical,true);
          RCXVP.process();
          // At scale 1 the window loses up to .5 um of metal at either end.
          // The scaled patch fits entirely inside every window at scale .9.
          fixture.extractAndExpect(scale == 1 ? 100 * (std::atan(1.) - std::atan(.99)) : 1. / (1. + .81 * .81));
        }
      }
      return EXIT_SUCCESS;
    }
    if (group == "interval_process") {
      tests = intervalProcessTests();
    } else if (group == "process_input") {
      tests = processInputTests();
    } else if (group == "wire_etch") {
      tests = wireTests();
    } else if (group == "via_area") {
      tests = viaTests();
    } else if (group == "invalid_geometry") {
      tests = invalidTests();
    } else {
      checkExistingScaledGeometry(std::stod(group));
      return EXIT_SUCCESS;
    }
    return runTests(tests);
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return EXIT_FAILURE;
  }
}
