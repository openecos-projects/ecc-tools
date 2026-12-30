// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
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
      {"cache distinguishes files and shares canonical paths",
       [] {
         ResistanceFixture fixture;
         fixture.writeProcess("a", "CONDUCTOR metal1 {THICKNESS=.1 RPSQ=.12}");
         fixture.writeProcess("b", "CONDUCTOR metal1 {THICKNESS=.1 RPSQ=.24}");
         fixture.loadConfiguration(R"([{"name":"A","process_file":"a","captab_file":"fixture.captab"},
           {"name":"B","process_file":"b","captab_file":"fixture.captab"},
           {"name":"C","process_file":"./a","captab_file":"fixture.captab"}])");
         const auto& corners = RCXDM.getDatabase().get_corner_data_list();
         if (corners[0].get_process_technology() == corners[1].get_process_technology()
             || corners[0].get_process_technology() != corners[2].get_process_technology())
           throw std::runtime_error("cache ignored canonical process source");
         expectNear(corners[1].get_process_conductor_list()[0].sheet_resistance, .24);
       }},
      {"extensionless process_file works and missing or legacy itf_file inputs fail",
       [] {
         ResistanceFixture fixture;
         fixture.loadInput("CONDUCTOR metal1 {THICKNESS=.1 RPSQ=.12}", "process");
         for (const auto& corner : {R"([{"name":"A","captab_file":"fixture.captab"}])",
                                   R"([{"name":"A","itf_file":"process","captab_file":"fixture.captab"}])",
                                   R"([{"name":"A","process_file":"missing","captab_file":"fixture.captab"}])"}) {
           bool failed = false;
           try {
             fixture.loadConfiguration(corner);
           } catch (const std::exception&) {
             failed = true;
           }
           if (!failed)
             throw std::runtime_error("missing or legacy source accepted");
         }
       }},
      {"used layers without a matching model cannot produce zero resistance",
       [] {
         for (bool via : {false, true}) {
           ResistanceFixture fixture;
           fixture.defer_geometry = true;
           fixture.loadInput("CONDUCTOR unused {THICKNESS=.1 RPSQ=.12}");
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
             fixture.loadInput(std::string("CONDUCTOR metal1 {THICKNESS=.1 RPSQ=.12} VIA via1 {AREA=.01 RPV=4 FROM=metal1 TO=") + upper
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
         fixture.loadInput("CONDUCTOR metal1 {THICKNESS=.1 RPSQ=.12} CONDUCTOR metal2 {THICKNESS=.1 RPSQ=.12} "
                           "VIA via1 {AREA=.01 RPV=4 FROM=metal1 TO=metal2}");
         fixture.addGeometry(true, 100, 100);
         fixture.extractAndExpect(4);
       }},
      {"via references can resolve through mapped LEF routing layers",
       [] {
         ResistanceFixture fixture;
         fixture.addRoutingLayer("M1");
         fixture.addRoutingLayer("M2");
         fixture.loadInput("VIA via1 {AREA=.01 RPV=4 FROM=metal1 TO=metal2}");
         fixture.addGeometry(true, 100, 100);
         fixture.extractAndExpect(4);
       }},
      {"multiple temperatures share immutable technology",
       [] {
         ResistanceFixture fixture;
         fixture.writeProcess("process.data", "CONDUCTOR metal1 {THICKNESS=.1 RPSQ=.12}");
         fixture.loadConfiguration(R"([{"name":"A","process_file":"process.data","captab_file":"fixture.captab","temperature":[25,125]},
                                       {"name":"B","process_file":"process.data","captab_file":"fixture.captab"}])");
         const auto& corners = RCXDM.getDatabase().get_corner_data_list();
         if (corners.size() != 3 || corners[0].get_process_technology() != corners[1].get_process_technology()
             || corners[0].get_process_technology() != corners[2].get_process_technology())
           throw std::runtime_error("source not shared");
         expectNear(corners[1].get_tmpr(), 125);
       }},
      {"failed load preserves state and corrected input retries",
       [] {
         ResistanceFixture fixture;
         fixture.loadInput("CONDUCTOR metal1 {THICKNESS=.1 RPSQ=.12}");
         const auto original = RCXDM.getDatabase().get_corner_data_list()[0].get_process_technology();
         const auto original_layers = RCXDM.getDatabase().get_layer_table().get_design_idx_to_name_map();
         bool failed = false;
         try {
           fixture.loadInput("CONDUCTOR metal1 {THICKNESS=.1 RPSQ=broken}");
         } catch (const std::exception&) {
           failed = true;
         }
         if (!failed || RCXDM.getDatabase().get_corner_data_list()[0].get_process_technology() != original
             || RCXDM.getDatabase().get_layer_table().get_design_idx_to_name_map() != original_layers)
           throw std::runtime_error("failed load changed published state");
         fixture.loadInput("CONDUCTOR metal1 {THICKNESS=.1 RPSQ=.24}");
         expectNear(RCXDM.getDatabase().get_corner_data_list()[0].get_process_conductor_list()[0].sheet_resistance, .24);
         if (RCXDM.getDatabase().get_layout_data().get_regular_net_num() != 2)
           throw std::runtime_error("retry duplicated design data");
       }},
      {"malformed configuration uses the common logger and preserves state",
       [] {
         ResistanceFixture fixture;
         fixture.loadInput("CONDUCTOR metal1 {THICKNESS=.1 RPSQ=.12}");
         const auto model = RCXDM.getDatabase().get_corner_data_list()[0].get_process_technology();
         for (const auto& corners :
              {std::string("["), std::string("null"), std::string("[7]"),
               std::string(R"([{"name":7,"process_file":"process.data","captab_file":"fixture.captab"}])"),
               std::string(R"([{"name":"A","process_file":7,"captab_file":"fixture.captab"}])"),
               std::string(R"([{"name":"A","process_file":"process.data","captab_file":"fixture.captab","temperature":["hot"]}])")}) {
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
      {"temperature requires an array container",
       [] {
         ResistanceFixture fixture;
         fixture.writeProcess("process.data", "CONDUCTOR metal1 {THICKNESS=.1 RPSQ=.12}");
         bool failed = false;
         try {
           fixture.loadConfiguration(R"([{"name":"A","process_file":"process.data","captab_file":"fixture.captab","temperature":25}])");
         } catch (const std::runtime_error&) {
           failed = true;
         }
         if (!failed)
           throw std::runtime_error("invalid configuration container accepted");
       }},
      {"ITF through neutral path",
       [] {
         ResistanceFixture fixture;
         fixture.loadInput("CONDUCTOR metal1 { THICKNESS=0.1 RPSQ=0.12 RESISTIVE_ONLY_ETCH=0.02 }");
         fixture.addGeometry();
         fixture.extractAndExpect(0.75);
       }},
      {"legacy non-ITF syntax is rejected even with ITF extension",
       [] {
         ResistanceFixture fixture;
         bool failed = false;
         try {
           fixture.loadInput("metal metal1 { Thickness .1 Resistance .12 }", "legacy.itf");
         } catch (const std::exception&) {
           failed = true;
         }
         if (!failed)
           throw std::runtime_error("legacy non-ITF process file was accepted");
       }},
      {"ITF temperature coefficient through process_file",
       [] {
         ResistanceFixture fixture;
         fixture.loadInput("CONDUCTOR metal1 { THICKNESS=.1 RPSQ=.12 T0=25 CRT1=.003 }", "process", 125);
         fixture.addGeometry();
         fixture.extractAndExpect(0.78);
       }},
      {"ITF single-axis resistance etch",
       [] {
         ResistanceFixture fixture;
         fixture.loadInput(R"(CONDUCTOR metal1 { THICKNESS=.1 RPSQ=.12
           ETCH_VS_WIDTH_AND_SPACING RESISTIVE_ONLY { WIDTHS {.2} VALUES {.02} } })");
         fixture.addGeometry();
         fixture.extractAndExpect(0.75);
       }},
      {"ITF width-spacing sheet resistance table",
       [] {
         ResistanceFixture fixture;
         fixture.loadInput(R"(CONDUCTOR metal1 { THICKNESS=.1
           RPSQ_VS_WIDTH_AND_SPACING { WIDTHS {.1 .3} VALUES {.08 .16} } })");
         fixture.addGeometry();
         fixture.extractAndExpect(0.6);
       }},
      {"empty, missing, and non-string mapping_file are rejected cleanly",
       [] {
         ResistanceFixture fixture;
         fixture.loadInput("CONDUCTOR metal1 {THICKNESS=.1 RPSQ=.12}");
         TemporaryDirectory temp("ircx-invalid-map");
         {
           writeSignoffFixture(temp.path() / "process.itf", temp.path() / "fixture.captab",
                                "CONDUCTOR metal1 {THICKNESS=.1 RPSQ=.12}");
         }
         for (const auto& [name, payload] : std::vector<std::pair<std::string, std::string>>{
                  {"empty_map.json",
                   R"({"thread_num":1,"output":"out","mapping_file":"","corners":[{"name":"A","process_file":"process.itf","captab_file":"fixture.captab"}]})"},
                  {"missing_map.json",
                   R"({"thread_num":1,"output":"out","corners":[{"name":"A","process_file":"process.itf","captab_file":"fixture.captab"}]})"},
                  {"non_string_map.json",
                   R"({"thread_num":1,"output":"out","mapping_file":123,"corners":[{"name":"A","process_file":"process.itf","captab_file":"fixture.captab"}]})"},
              }) {
           {
             std::ofstream cfg(temp.path() / name);
             cfg << payload;
           }
           bool failed = false;
           try {
             RCXI.initRCX(std::map<std::string, std::any>{{"-config", (temp.path() / name).string()}});
           } catch (const std::runtime_error& error) {
             failed = std::string(error.what()).find("mapping_file") != std::string::npos;
           }
           if (!failed)
             throw std::runtime_error("invalid mapping_file config was accepted: " + name);
         }
       }},
      {"via coverage cannot fall back to scalar resistance during extraction",
       [] {
         for (const std::string entry :
              {"RPV_VS_COVERAGE {VIA_SIZE {.1 .1} COV_X {.2} COV_Y {.2} VALUES {3}}", "RPV_VS_SI_COVERAGE {VIA_SIZE {.1 .1} COV_X {.2} COV_Y {.2} VALUES {3}}",
               "VIA_COVERAGE {VIA_SIZE (.1 .2 .1 .2) {MODE {LANDING (0 0 0 0 0 0) COVERAGE (0 0 0 0 0 0)}}}"}) {
           ResistanceFixture fixture;
           fixture.loadInput("VIA via1 {AREA=.01 RPV=4 " + entry + "}");
           fixture.addGeometry(true, 100, 100);
           bool failed = false;
           try {
             fixture.extractAndExpect(4.0);
           } catch (const std::runtime_error& error) {
             failed = std::string(error.what()).find(entry.substr(0, entry.find(' '))) != std::string::npos;
           }
           require(failed, "ignored via coverage during resistance extraction");
         }
       }},
      {"resistance extraction rejects missing wire mask assignments",
       [] {
         ResistanceFixture fixture;
         fixture.loadInput(
             "CONDUCTOR metal1 {THICKNESS=.1 RPSQ=.12 ETCH_VS_WIDTH_AND_SPACING RESISTIVE_ONLY "
             "{NUMBER_OF_MASKS=1 MASKS(1,1) {WIDTHS {.1} SPACINGS {.1} VALUES {.01}}}}");
         bool failed = false;
         try {
           fixture.addGeometry();
           fixture.extractAndExpect(.6);
         } catch (const std::runtime_error& error) {
           failed = std::string(error.what()).find("ETCH_VS_WIDTH_AND_SPACING") != std::string::npos;
         }
         require(failed, "ignored mask-dependent resistance");
       }},
      {"deferred via model fails cleanly during extraction",
       [] {
         ResistanceFixture fixture;
         fixture.loadInput("VIA via1 { RPV_VS_NUM {{1 4} {2 2}} }");
         fixture.addGeometry(true, 100, 100);
         bool failed = false;
         try {
           fixture.extractAndExpect(0.0);
         } catch (const std::runtime_error& error) {
           failed = std::string(error.what()).find("RPV_VS_NUM") != std::string::npos;
         }
         if (!failed)
           throw std::runtime_error("deferred via model did not fail during extraction");
       }},
      {"ITF reference cut via",
       [] {
         ResistanceFixture fixture;
         fixture.loadInput("VIA via1 { AREA=.01 RPV=4 }");
         fixture.addGeometry(true, 100, 100);
         fixture.extractAndExpect(4.0);
       }},
  };
}

}  // namespace ircx::test
