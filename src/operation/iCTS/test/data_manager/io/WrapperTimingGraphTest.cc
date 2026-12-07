// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
/**
 * @file WrapperTimingGraphTest.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-09-26
 * @brief Regression test for disconnected DEF nets in the timing graph snapshot.
 */

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "IdbDesign.h"
#include "IdbEnum.h"
#include "IdbLayout.h"
#include "IdbNet.h"
#include "data_manager/io/Wrapper.hh"
#include "gtest/gtest.h"
#include "idm.h"

namespace icts_test {
namespace {

auto writeText(const std::filesystem::path& path, const std::string& content) -> bool
{
  std::ofstream out(path);
  return out.good() && (out << content).good();
}

struct ScopedTempDir
{
  std::filesystem::path dir;
  explicit ScopedTempDir(const std::string& name)
  {
    const char* tmp_env = std::getenv("TMPDIR");
    const std::filesystem::path base = tmp_env != nullptr ? std::filesystem::path(tmp_env) : std::filesystem::temp_directory_path();
    dir = base / name;
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
  }
  ~ScopedTempDir()
  {
    dmInst->reset();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
};

TEST(WrapperTimingGraphTest, EmptySignalNetDoesNotInvalidateGraph)
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);
  ASSERT_NE(design.get_net_list(), nullptr);
  auto* net = design.get_net_list()->add_net("disconnected_alias", idb::IdbConnectType::kSignal);
  ASSERT_NE(net, nullptr);
  ASSERT_EQ(net->get_pin_number(), 0);

  icts::Wrapper wrapper;
  wrapper.set_idb_layout(&layout);
  wrapper.set_idb_design(&design);
  const auto graph = wrapper.collectTimingGraph();
  EXPECT_TRUE(graph.complete()) << graph.diagnostic;
  EXPECT_TRUE(graph.nets.empty());
}

TEST(WrapperTimingGraphTest, DeadSourcePinCombinationalArcIsSkipped)
{
  const ScopedTempDir sandbox("icts_wrapper_timing_graph_s3b");
  const auto tech_lef = sandbox.dir / "tech.lef";
  const auto cell_lef = sandbox.dir / "cells.lef";
  const auto lib_path = sandbox.dir / "cells.lib";
  const auto def_path = sandbox.dir / "design.def";

  ASSERT_TRUE(writeText(tech_lef, R"lef(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.1 ;
  WIDTH 0.05 ;
  RESISTANCE RPERSQ 0.1 ;
  CAPACITANCE CPERSQDIST 0.001 ;
  EDGECAPACITANCE 0.0001 ;
END M1
LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.1 ;
  WIDTH 0.05 ;
  RESISTANCE RPERSQ 0.1 ;
  CAPACITANCE CPERSQDIST 0.001 ;
  EDGECAPACITANCE 0.0001 ;
END M2
SITE CORE_SITE
  CLASS CORE ;
  SIZE 0.1 BY 1 ;
  SYMMETRY X Y ;
END CORE_SITE
END LIBRARY
)lef"));

  ASSERT_TRUE(writeText(cell_lef, R"lef(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
MACRO FAx1
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 1 BY 1 ;
  SITE CORE_SITE ;
  PIN A
    DIRECTION INPUT ;
    USE SIGNAL ;
    PORT
      LAYER M1 ;
      RECT 0.1 0.1 0.2 0.2 ;
    END
  END A
  PIN CON
    DIRECTION OUTPUT ;
    USE SIGNAL ;
    PORT
      LAYER M1 ;
      RECT 0.4 0.1 0.5 0.2 ;
    END
  END CON
  PIN SN
    DIRECTION OUTPUT ;
    USE SIGNAL ;
    PORT
      LAYER M1 ;
      RECT 0.8 0.1 0.9 0.2 ;
    END
  END SN
END FAx1
END LIBRARY
)lef"));

  ASSERT_TRUE(writeText(lib_path, R"lib(library (s3b_test) {
  time_unit : "1ns";
  capacitive_load_unit (1, pf);
  voltage_unit : "1V";
  current_unit : "1mA";
  pulling_resistance_unit : "1kohm";
  leakage_power_unit : "1nW";
  nom_voltage : 1.0;
  lu_table_template (delay_template) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1 ("0.01, 1.0");
    index_2 ("0.01, 1.0");
  }
  cell (FAx1) {
    area : 1.0;
    pin (A) { direction : input; capacitance : 0.01; }
    pin (CON) {
      direction : output;
      function : "A";
      timing () {
        related_pin : "A";
        timing_sense : positive_unate;
        timing_type : combinational;
        cell_rise (delay_template) { index_1 ("0.01, 1.0"); index_2 ("0.01, 1.0"); values ("0.01, 0.02", "0.02, 0.03"); }
        cell_fall (delay_template) { index_1 ("0.01, 1.0"); index_2 ("0.01, 1.0"); values ("0.01, 0.02", "0.02, 0.03"); }
        rise_transition (delay_template) { index_1 ("0.01, 1.0"); index_2 ("0.01, 1.0"); values ("0.02, 0.03", "0.03, 0.04"); }
        fall_transition (delay_template) { index_1 ("0.01, 1.0"); index_2 ("0.01, 1.0"); values ("0.02, 0.03", "0.03, 0.04"); }
      }
    }
    pin (SN) {
      direction : output;
      function : "A";
      timing () {
        related_pin : "A";
        timing_sense : positive_unate;
        timing_type : combinational;
        cell_rise (delay_template) { index_1 ("0.01, 1.0"); index_2 ("0.01, 1.0"); values ("0.01, 0.02", "0.02, 0.03"); }
        cell_fall (delay_template) { index_1 ("0.01, 1.0"); index_2 ("0.01, 1.0"); values ("0.01, 0.02", "0.02, 0.03"); }
        rise_transition (delay_template) { index_1 ("0.01, 1.0"); index_2 ("0.01, 1.0"); values ("0.02, 0.03", "0.03, 0.04"); }
        fall_transition (delay_template) { index_1 ("0.01, 1.0"); index_2 ("0.01, 1.0"); values ("0.02, 0.03", "0.03, 0.04"); }
      }
      timing () {
        related_pin : "CON";
        timing_sense : positive_unate;
        timing_type : combinational;
        cell_rise (delay_template) { index_1 ("0.01, 1.0"); index_2 ("0.01, 1.0"); values ("0.01, 0.02", "0.02, 0.03"); }
        cell_fall (delay_template) { index_1 ("0.01, 1.0"); index_2 ("0.01, 1.0"); values ("0.01, 0.02", "0.02, 0.03"); }
        rise_transition (delay_template) { index_1 ("0.01, 1.0"); index_2 ("0.01, 1.0"); values ("0.02, 0.03", "0.03, 0.04"); }
        fall_transition (delay_template) { index_1 ("0.01, 1.0"); index_2 ("0.01, 1.0"); values ("0.02, 0.03", "0.03, 0.04"); }
      }
    }
  }
}
)lib"));

  ASSERT_TRUE(writeText(def_path, R"def(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN s3b_fa ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 4000 4000 ) ;
ROW r0 CORE_SITE 0 0 N DO 40 BY 1 STEP 100 0 ;
COMPONENTS 1 ;
- u_fa FAx1 + PLACED ( 1000 0 ) N ;
END COMPONENTS
PINS 2 ;
- in_p + NET in_net + DIRECTION INPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 10 10 ) + PLACED ( 0 0 ) N ;
- out_p + NET out_net + DIRECTION OUTPUT + USE SIGNAL + LAYER M1 ( 0 0 ) ( 10 10 ) + PLACED ( 3000 0 ) N ;
END PINS
NETS 2 ;
- in_net ( PIN in_p ) ( u_fa A ) + USE SIGNAL ;
- out_net ( u_fa SN ) ( PIN out_p ) + USE SIGNAL ;
END NETS
END DESIGN
)def"));

  dmInst->reset();
  auto& db_config = dmInst->get_config();
  const auto old_lib_paths = db_config.get_lib_paths();
  const auto old_routing_layer = db_config.get_routing_layer_1st();
  db_config.set_lib_paths({lib_path.string()});
  db_config.set_routing_layer_1st("M1");
  ASSERT_TRUE(dmInst->readLef({tech_lef.string()}, true));
  ASSERT_TRUE(dmInst->readLef({cell_lef.string()}, false));
  ASSERT_TRUE(dmInst->readDef(def_path.string()));
  ASSERT_TRUE(dmInst->readLib({lib_path.string()}));

  icts::Wrapper wrapper;
  wrapper.init(dmInst->get_idb_builder());
  const auto graph = wrapper.collectTimingGraph();
  db_config.set_lib_paths(old_lib_paths);
  db_config.set_routing_layer_1st(old_routing_layer);
  EXPECT_TRUE(graph.complete()) << graph.diagnostic;
  EXPECT_EQ(graph.unsupported_arc_count, 0U);
  EXPECT_EQ(graph.arcs.size(), 1U);
}

}  // namespace
}  // namespace icts_test
