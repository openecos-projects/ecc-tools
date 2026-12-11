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

namespace ircx::test {

std::vector<Test> processInputTests()
{
  return {
      {"sectioned maps retain conducting pairs and ignore nonconductive sections",
       [] {
         ResistanceFixture fixture;
         fixture.mapping_text = "conducting_layers\nM1 metal1 # routing\nM2 metal2\nvia_layers\nV1 via1\n"
                                "marker_layers\nMARK ignored\nremove_layers\nPO\nCT\n";
         fixture.loadProcess("CONDUCTOR metal1 { THICKNESS=.1 RPSQ=.12 }");
         fixture.addGeometry();
         fixture.extractAndExpect(.6);
         const auto& mapping = RCXDM.getDatabase().get_layer_table().get_design_name_to_process_name_map();
         if (mapping.size() != 3 || mapping.contains("MARK"))
           throw std::runtime_error("nonconductive mapping was imported");
       }},
      {"cache distinguishes files and accepts the obsolete extension spelling",
       [] {
         ResistanceFixture fixture;
         fixture.writeProcess("a", "metal metal1 {Thickness .1 Resistance .12}");
         fixture.writeProcess("b", "metal metal1 {Thickness .1 Resistance .24}");
         fixture.loadConfiguration(R"([{"name":"A","process_file":"a","captab_file":"zero.captab"},
           {"name":"B","process_file":"b","captab_file":"zero.captab"},
           {"name":"C","process_file":"a","captab_file":"zero.captab","process_options":{"extensions":["dielectric_surface_fields"]}}])");
         const auto& corners = RCXDM.getDatabase().get_corner_data_list();
         if (corners[0].get_process_technology() == corners[1].get_process_technology()
             || corners[0].get_process_technology() != corners[2].get_process_technology())
           throw std::runtime_error("cache ignored source/options");
         expectNear(corners[1].get_process_conductor_list()[0].get_sheet_resistance(), .24);
       }},
      {"equivalent aliases and extensionless paths work, missing inputs fail",
       [] {
         ResistanceFixture fixture;
         fixture.loadInput("metal metal1 {Thickness .1 Resistance .12}", "process");
         fixture.loadConfiguration(R"([{"name":"A","process_file":"process","itf_file":"./process","captab_file":"zero.captab"}])");
         for (const auto& corner : {R"([{"name":"A","captab_file":"zero.captab"}])",
                                   R"([{"name":"A","process_file":"missing","captab_file":"zero.captab"}])"}) {
           bool failed = false;
           try {
             fixture.loadConfiguration(corner);
           } catch (const std::exception&) {
             failed = true;
           }
           if (!failed)
             throw std::runtime_error("missing source accepted");
         }
       }},
      {"used layers without a matching model cannot produce zero resistance",
       [] {
         for (bool via : {false, true}) {
           ResistanceFixture fixture;
           fixture.defer_geometry = true;
           fixture.loadInput("metal unused {Thickness .1 Resistance .12}");
           fixture.addGeometry(via);
           fixture.expectInvalidGeometry();
         }
       }},
      {"via connections are checked at design binding",
       [] {
         for (const auto& upper : {"missing", "metal1"}) {
           ResistanceFixture fixture;
           bool failed = false;
           try {
             fixture.loadInput(std::string("metal metal1 {Thickness .1 Resistance .12} via via1 {Area .01 Resistance 4 LOWERLAYER metal1 UPPERLAYER ") + upper
                               + "}");
           } catch (const std::exception&) {
             failed = true;
           }
           if (!failed)
             throw std::runtime_error("invalid via connection accepted");
         }
       }},
      {"unmapped contact definitions do not prevent routing layer extraction",
       [] {
         ResistanceFixture fixture;
         fixture.loadInput(
             "CONDUCTOR metal1 {THICKNESS=.1 RPSQ=.12} "
             "CONDUCTOR diffusion {LAYER_TYPE=DIFFUSION THICKNESS=.1 RPSQ=10} "
             "VIA contact {FROM=SUBSTRATE TO=diffusion RPV=.000001}");
         const auto& process = RCXDM.getDatabase().get_corner_data_list()[0];
         if (process.get_process_via_list().size() != 1)
           throw std::runtime_error("unmapped contact definition was discarded");
         fixture.addGeometry();
         fixture.extractAndExpect(.6);
       }},
      {"via connections may name process conductors",
       [] {
         ResistanceFixture fixture;
         fixture.loadInput("metal metal1 {Thickness .1 Resistance .12} metal metal2 {Thickness .1 Resistance .12} "
                           "via via1 {Area .01 Resistance 4 LOWERLAYER metal1 UPPERLAYER metal2}");
         fixture.addGeometry(true, 100, 100);
         fixture.extractAndExpect(4);
       }},
      {"via references can resolve through mapped LEF routing layers",
       [] {
         ResistanceFixture fixture;
         fixture.addRoutingLayer("M1");
         fixture.addRoutingLayer("M2");
         fixture.loadInput("via via1 {Area .01 Resistance 4 LOWERLAYER metal1 UPPERLAYER metal2}");
         fixture.addGeometry(true, 100, 100);
         fixture.extractAndExpect(4);
       }},
      {"multiple temperatures share immutable technology",
       [] {
         ResistanceFixture fixture;
         fixture.writeProcess("process.data", "metal metal1 {Thickness .1 Resistance .12}");
         fixture.loadConfiguration(R"([{"name":"A","process_file":"process.data","captab_file":"zero.captab","temperature":[25,125]},
                                       {"name":"B","process_file":"process.data","captab_file":"zero.captab"}])");
         const auto& corners = RCXDM.getDatabase().get_corner_data_list();
         if (corners.size() != 3 || corners[0].get_process_technology() != corners[1].get_process_technology()
             || corners[0].get_process_technology() != corners[2].get_process_technology())
           throw std::runtime_error("source not shared");
         expectNear(corners[1].get_tmpr(), 125);
       }},
      {"failed load preserves state and corrected input retries",
       [] {
         ResistanceFixture fixture;
         fixture.loadInput("metal metal1 {Thickness .1 Resistance .12}");
         const auto original = RCXDM.getDatabase().get_corner_data_list()[0].get_process_technology();
         const auto original_layers = RCXDM.getDatabase().get_layer_table().get_design_idx_to_name_map();
         bool failed = false;
         try {
           fixture.loadInput("metal metal1 {Thickness .1 Resistance broken}");
         } catch (const std::exception&) {
           failed = true;
         }
         if (!failed || RCXDM.getDatabase().get_corner_data_list()[0].get_process_technology() != original
             || RCXDM.getDatabase().get_layer_table().get_design_idx_to_name_map() != original_layers)
           throw std::runtime_error("failed load changed published state");
         fixture.loadInput("metal metal1 {Thickness .1 Resistance .24}");
         expectNear(RCXDM.getDatabase().get_corner_data_list()[0].get_process_conductor_list()[0].get_sheet_resistance(), .24);
         if (RCXDM.getDatabase().get_layout_data().get_regular_net_num() != 2)
           throw std::runtime_error("retry duplicated design data");
       }},
      {"malformed configuration uses the common logger and preserves state",
       [] {
         ResistanceFixture fixture;
         fixture.loadInput("metal metal1 {Thickness .1 Resistance .12}");
         const auto model = RCXDM.getDatabase().get_corner_data_list()[0].get_process_technology();
         for (const auto& corners :
              {std::string("["), std::string("null"), std::string("[7]"),
               std::string(R"([{"name":7,"process_file":"process.data","captab_file":"zero.captab"}])"),
               std::string(R"([{"name":"A","process_file":7,"captab_file":"zero.captab"}])"),
               std::string(R"([{"name":"A","process_file":"process.data","captab_file":"zero.captab","temperature":["hot"]}])"),
               std::string(R"([{"name":"A","process_file":"process.data","captab_file":"zero.captab","process_options":{"extensions":[7]}}])")}) {
           bool logged_error = false;
           try {
             fixture.loadConfiguration(corners);
           } catch (const std::runtime_error& error) {
             logged_error = std::string(error.what()).size() > 0;
           }
           if (!logged_error)
             throw std::runtime_error("configuration failure bypassed common logger");
           if (RCXDM.getDatabase().get_corner_data_list()[0].get_process_technology() != model)
             throw std::runtime_error("failed configuration replaced previous model");
         }
       }},
      {"process options and temperature require documented containers",
       [] {
         ResistanceFixture fixture;
         fixture.writeProcess("process.data", "metal metal1 {Thickness .1 Resistance .12}");
         for (const auto& tail : {R"("temperature":25)", R"("process_options":{"extensions":"dielectric_surface_fields"})"}) {
           bool failed = false;
           try {
             fixture.loadConfiguration(std::string(R"([{"name":"A","process_file":"process.data","captab_file":"zero.captab",)") + tail + "}]");
           } catch (const std::runtime_error&) {
             failed = true;
           }
           if (!failed)
             throw std::runtime_error("invalid configuration container accepted");
         }
       }},
      {"conflicting input aliases fail without replacing model",
       [] {
         ResistanceFixture fixture;
         fixture.loadInput("metal metal1 {Thickness .1 Resistance .12}");
         const auto original = RCXDM.getDatabase().get_corner_data_list()[0].get_process_technology();
         bool failed = false;
         try {
           fixture.loadConfiguration(R"([{"name":"A","process_file":"process.data","itf_file":"other.data","captab_file":"zero.captab"}])");
         } catch (const std::exception&) {
           failed = true;
         }
         if (!failed || RCXDM.getDatabase().get_corner_data_list()[0].get_process_technology() != original)
           throw std::runtime_error("conflicting aliases accepted");
       }},

      {"ITF through neutral path",
       [] {
         ResistanceFixture fixture;
         fixture.loadInput("CONDUCTOR metal1 { THICKNESS=0.1 RPSQ=0.12 RESISTIVE_ONLY_ETCH=0.02 }");
         fixture.addGeometry();
         fixture.extractAndExpect(0.75);
       }},
      {"Tech content with ITF extension",
       [] {
         ResistanceFixture fixture;
         fixture.loadInput("# CONDUCTOR and = in this comment are not syntax\nmetal metal1 { Thickness .1 Resistance .12 }", "wrong.itf");
         fixture.addGeometry();
         fixture.extractAndExpect(0.6);
       }},
      {"Tech through legacy path alias",
       [] {
         ResistanceFixture fixture;
         fixture.loadInput("metal metal1 { Thickness .1 Resistance .12 Tnom 25 Coeff_RT1 .003 }", "process", true, 125);
         fixture.addGeometry();
         fixture.extractAndExpect(0.78);
       }},
      {"Tech single-axis resistance etch",
       [] {
         ResistanceFixture fixture;
         fixture.loadInput(R"(metal metal1 { Thickness .1 Resistance .12
           ETCH_VS_WIDTH_AND_SPACING RESISTIVE_ONLY { WIDTHS {.2} VALUES {{.02}} } })");
         fixture.addGeometry();
         fixture.extractAndExpect(0.75);
       }},
      {"Tech resistance scalar fallback retained",
       [] {
         ResistanceFixture fixture;
         fixture.loadInput(R"(metal metal1 { Thickness .1 Resistance 99
           RPSQ_VS_WIDTH_AND_SPACING { WIDTHS {.1 .3} VALUES {{.08} {.16}} } })");
         fixture.addGeometry();
         fixture.extractAndExpect(495);
       }},
      {"Tech reference cut",
       [] {
         ResistanceFixture fixture;
         fixture.loadInput("via via1 { Area .01 Resistance 4 }");
         fixture.addGeometry(true, 100, 100);
         fixture.extractAndExpect(4.0);
       }},
  };
}

}  // namespace ircx::test
