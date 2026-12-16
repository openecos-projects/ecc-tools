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
         // The same process steps give .22 regardless of the fill metadata.
         checkWire(R"(RPSQ=0.12 FILL_SPACING=0.5
           ETCH_VS_WIDTH_AND_SPACING { WIDTHS {0.2} SPACINGS {0.1} VALUES {-0.01} })", 0.12 / 0.22);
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
         auto model = std::make_shared<ProcessTechnology>(*corner.get_process_technology());
         model->vias[0].set_area(std::numeric_limits<double>::infinity());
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
  auto model = std::make_shared<ProcessTechnology>(*corner.get_process_technology());
  model->geometry_scale = scale;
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
