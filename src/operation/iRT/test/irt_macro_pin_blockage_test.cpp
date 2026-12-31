// SPDX-License-Identifier: MulanPSL-2.0
#include <unistd.h>

#include <any>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>

#include "DRCInterface.hpp"
#include "RTInterface.hpp"
#include "idm.h"
#include "json.hpp"

namespace {

void require(bool condition, const std::string& message)
{
  if (!condition) {
    throw std::runtime_error("irt_macro_pin_blockage_test failed: " + message);
  }
}

void writeTextFile(const std::filesystem::path& path, const std::string& content)
{
  std::ofstream out(path);
  require(out.is_open(), "Failed to write " + path.string());
  out << content;
}

// Generic 5-metal synthetic technology & macro library modeling:
// 1. Tight U-shaped macro OBS notches (410 nm x 180 nm) around M2/M3 signal pins with OBS SPACING 0.125 (IRT-P0-01),
// 2. Full-macro M4 OBS (SPACING 0.150), making M5 the sole remaining active layer (IRT-P0-02) with a signal pin on M5,
// 3. Componentless DEF BLOCKAGES - LAYER M5 + EXCEPTPGNET over both macros (IRT-P0-03 & DRC-03).
const char* kSynthLef = R"(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
MANUFACTURINGGRID 0.005 ;

SITE CORE_SITE
  CLASS CORE ;
  SYMMETRY Y ;
  SIZE 0.200 BY 1.800 ;
END CORE_SITE

LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.200 ;
  OFFSET 0.100 ;
  WIDTH 0.100 ;
  MINWIDTH 0.100 ;
  AREA 0.040 ;
  SPACINGTABLE
    PARALLELRUNLENGTH 0.0
      WIDTH 0.000 0.100
      WIDTH 1.000 0.400 ;
END M1

LAYER V1
  TYPE CUT ;
  SPACING 0.100 ;
END V1

LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.200 ;
  OFFSET 0.100 ;
  WIDTH 0.100 ;
  MINWIDTH 0.100 ;
  AREA 0.040 ;
  SPACINGTABLE
    PARALLELRUNLENGTH 0.0
      WIDTH 0.000 0.100
      WIDTH 1.000 0.400 ;
END M2

LAYER V2
  TYPE CUT ;
  SPACING 0.100 ;
END V2

LAYER M3
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.200 ;
  OFFSET 0.100 ;
  WIDTH 0.100 ;
  MINWIDTH 0.100 ;
  AREA 0.040 ;
  SPACINGTABLE
    PARALLELRUNLENGTH 0.0
      WIDTH 0.000 0.100
      WIDTH 1.000 0.400 ;
END M3

LAYER V3
  TYPE CUT ;
  SPACING 0.100 ;
END V3

LAYER M4
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.200 ;
  OFFSET 0.100 ;
  WIDTH 0.100 ;
  MINWIDTH 0.100 ;
  AREA 0.040 ;
  SPACINGTABLE
    PARALLELRUNLENGTH 0.0
      WIDTH 0.000 0.100
      WIDTH 1.000 0.400 ;
END M4

LAYER V4
  TYPE CUT ;
  SPACING 0.150 ;
END V4

LAYER M5
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.400 ;
  OFFSET 0.200 ;
  WIDTH 0.200 ;
  MINWIDTH 0.200 ;
  AREA 0.080 ;
  SPACINGTABLE
    PARALLELRUNLENGTH 0.0
      WIDTH 0.000 0.200
      WIDTH 1.500 0.600 ;
END M5

VIA VIA12_DEF DEFAULT
  LAYER M1 ; RECT -0.080 -0.050 0.080 0.050 ;
  LAYER V1 ; RECT -0.045 -0.045 0.045 0.045 ;
  LAYER M2 ; RECT -0.050 -0.080 0.050 0.080 ;
END VIA12_DEF

VIA VIA23_DEF DEFAULT
  LAYER M2 ; RECT -0.050 -0.080 0.050 0.080 ;
  LAYER V2 ; RECT -0.045 -0.045 0.045 0.045 ;
  LAYER M3 ; RECT -0.080 -0.050 0.080 0.050 ;
END VIA23_DEF

VIA VIA34_DEF DEFAULT
  LAYER M3 ; RECT -0.080 -0.050 0.080 0.050 ;
  LAYER V3 ; RECT -0.045 -0.045 0.045 0.045 ;
  LAYER M4 ; RECT -0.050 -0.080 0.050 0.080 ;
END VIA34_DEF

VIA VIA45_DEF DEFAULT
  LAYER M4 ; RECT -0.050 -0.100 0.050 0.100 ;
  LAYER V4 ; RECT -0.050 -0.050 0.050 0.050 ;
  LAYER M5 ; RECT -0.100 -0.100 0.100 0.100 ;
END VIA45_DEF

MACRO STD_BUF
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 1.200 BY 1.800 ;
  SYMMETRY X Y ;
  SITE CORE_SITE ;
  PIN A
    DIRECTION INPUT ;
    USE SIGNAL ;
    PORT
      LAYER M2 ; RECT 0.250 0.300 0.350 1.500 ;
    END
  END A
  PIN Y
    DIRECTION OUTPUT ;
    USE SIGNAL ;
    PORT
      LAYER M2 ; RECT 0.850 0.300 0.950 1.500 ;
    END
  END Y
END STD_BUF

MACRO MEM_BLOCK_8P
  CLASS BLOCK ;
  ORIGIN 0 0 ;
  SIZE 16.000 BY 10.000 ;
  SYMMETRY X Y R90 ;
  PIN P0
    DIRECTION OUTPUT ; USE SIGNAL ;
    PORT
      LAYER M2 ; RECT 1.200 0.000 1.610 0.180 ;
      LAYER M3 ; RECT 1.200 0.000 1.610 0.180 ;
    END
  END P0
  PIN P1
    DIRECTION INPUT ; USE SIGNAL ;
    PORT
      LAYER M2 ; RECT 2.400 0.000 2.810 0.180 ;
      LAYER M3 ; RECT 2.400 0.000 2.810 0.180 ;
    END
  END P1
  PIN P2
    DIRECTION OUTPUT ; USE SIGNAL ;
    PORT
      LAYER M2 ; RECT 3.600 0.000 4.010 0.180 ;
      LAYER M3 ; RECT 3.600 0.000 4.010 0.180 ;
    END
  END P2
  PIN P3
    DIRECTION INPUT ; USE SIGNAL ;
    PORT
      LAYER M2 ; RECT 4.800 0.000 5.210 0.180 ;
      LAYER M3 ; RECT 4.800 0.000 5.210 0.180 ;
    END
  END P3
  PIN P4
    DIRECTION OUTPUT ; USE SIGNAL ;
    PORT
      LAYER M2 ; RECT 6.000 0.000 6.410 0.180 ;
      LAYER M3 ; RECT 6.000 0.000 6.410 0.180 ;
    END
  END P4
  PIN P5
    DIRECTION INPUT ; USE SIGNAL ;
    PORT
      LAYER M2 ; RECT 7.200 0.000 7.610 0.180 ;
      LAYER M3 ; RECT 7.200 0.000 7.610 0.180 ;
    END
  END P5
  PIN TOP_SIG
    DIRECTION OUTPUT ; USE SIGNAL ;
    PORT
      LAYER M5 ; RECT 10.000 0.000 10.800 0.600 ;
    END
  END TOP_SIG
  OBS
    LAYER M1 ;
      SPACING 0.125 ;
      RECT 0.000 0.000 16.000 10.000 ;
    LAYER M2 ;
      SPACING 0.125 ;
      RECT 0.000 0.180 16.000 10.000 ;
      RECT 0.000 0.000 1.200 0.180 ;
      RECT 1.610 0.000 2.400 0.180 ;
      RECT 2.810 0.000 3.600 0.180 ;
      RECT 4.010 0.000 4.800 0.180 ;
      RECT 5.210 0.000 6.000 0.180 ;
      RECT 6.410 0.000 7.200 0.180 ;
      RECT 7.610 0.000 16.000 0.180 ;
    LAYER M3 ;
      SPACING 0.125 ;
      RECT 0.000 0.180 16.000 10.000 ;
      RECT 0.000 0.000 1.200 0.180 ;
      RECT 1.610 0.000 2.400 0.180 ;
      RECT 2.810 0.000 3.600 0.180 ;
      RECT 4.010 0.000 4.800 0.180 ;
      RECT 5.210 0.000 6.000 0.180 ;
      RECT 6.410 0.000 7.200 0.180 ;
      RECT 7.610 0.000 16.000 0.180 ;
    LAYER M4 ;
      SPACING 0.150 ;
      RECT 0.000 0.000 16.000 10.000 ;
  END
END MEM_BLOCK_8P

END LIBRARY
)";

std::string buildSynthDef()
{
  std::ostringstream out;
  out << R"(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN macro_notch_sole_blk ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 40000 40000 ) ;
ROW ROW_0 CORE_SITE 4000 17600 N DO 160 BY 1 STEP 200 0 ;
ROW ROW_1 CORE_SITE 4000 19400 FS DO 160 BY 1 STEP 200 0 ;
TRACKS X 100 DO 199 STEP 200 LAYER M1 ;
TRACKS Y 100 DO 199 STEP 200 LAYER M1 ;
TRACKS X 100 DO 199 STEP 200 LAYER M2 ;
TRACKS Y 100 DO 199 STEP 200 LAYER M2 ;
TRACKS X 100 DO 199 STEP 200 LAYER M3 ;
TRACKS Y 100 DO 199 STEP 200 LAYER M3 ;
TRACKS X 100 DO 199 STEP 200 LAYER M4 ;
TRACKS Y 100 DO 199 STEP 200 LAYER M4 ;
TRACKS X 200 DO 99 STEP 400 LAYER M5 ;
TRACKS Y 200 DO 99 STEP 400 LAYER M5 ;
GCELLGRID X 0 DO 20 STEP 2000 ;
GCELLGRID Y 0 DO 20 STEP 2000 ;
COMPONENTS 6 ;
  - u_mem_top MEM_BLOCK_8P + FIXED ( 12000 26000 ) N ;
  - u_mem_bot MEM_BLOCK_8P + FIXED ( 12000 4000 ) FS ;
  - u_buf0 STD_BUF + PLACED ( 8000 17600 ) N ;
  - u_buf1 STD_BUF + PLACED ( 14000 17600 ) N ;
  - u_buf2 STD_BUF + PLACED ( 20000 17600 ) N ;
  - u_buf3 STD_BUF + PLACED ( 26000 17600 ) N ;
END COMPONENTS
BLOCKAGES 2 ;
  - LAYER M5 + EXCEPTPGNET RECT ( 12000 26000 ) ( 28000 36000 ) ;
  - LAYER M5 + EXCEPTPGNET RECT ( 12000 4000 ) ( 28000 14000 ) ;
END BLOCKAGES
SPECIALNETS 1 ;
  - VDD
    + ROUTED M5 800 + SHAPE STRIPE ( 4000 30000 ) ( 36000 * )
    NEW M5 800 + SHAPE STRIPE ( 4000 9000 ) ( 36000 * )
    + USE POWER ;
END SPECIALNETS
NETS 9 ;
  - n0 ( u_mem_top P0 ) ( u_mem_bot P1 ) + USE SIGNAL ;
  - n1 ( u_mem_bot P0 ) ( u_mem_top P1 ) + USE SIGNAL ;
  - n2 ( u_mem_top P2 ) ( u_buf0 A ) + USE SIGNAL ;
  - n3 ( u_buf0 Y ) ( u_mem_bot P3 ) + USE SIGNAL ;
  - n4 ( u_mem_top P4 ) ( u_buf1 A ) + USE SIGNAL ;
  - n5 ( u_buf1 Y ) ( u_mem_top P3 ) + USE SIGNAL ;
  - n6 ( u_mem_bot P4 ) ( u_buf2 A ) + USE SIGNAL ;
  - n7 ( u_buf2 Y ) ( u_mem_top P5 ) ( u_mem_bot P5 ) + USE SIGNAL ;
  - n8 ( u_mem_top TOP_SIG ) ( u_buf3 A ) ( u_mem_bot TOP_SIG ) + USE SIGNAL ;
END NETS
END DESIGN
)";
  return out.str();
}

}  // namespace

int main()
{
  const auto root = std::filesystem::temp_directory_path() / ("irt-macro-pin-blk-" + std::to_string(getpid()));
  std::filesystem::create_directories(root);
  const auto lef_path = root / "tech_macro.lef";
  const auto def_path = root / "design.def";
  writeTextFile(lef_path, kSynthLef);
  writeTextFile(def_path, buildSynthDef());

  dmInst->reset();
  require(dmInst->readLef({lef_path.string()}, true), "Failed to read synthetic LEF");
  require(dmInst->readDef(def_path.string()), "Failed to read synthetic DEF");

  std::map<std::string, std::any> rt_config;
  rt_config["-temp_directory_path"] = (root / "rt_tmp").string() + "/";
  rt_config["-thread_number"] = 2;
  rt_config["-bottom_routing_layer"] = std::string("M2");
  rt_config["-top_routing_layer"] = std::string("M5");
  rt_config["-output_inter_result"] = 0;

  RTI.initRT(rt_config);
  RTI.runRT();
  RTI.destroyRT();

  auto* idb_design = dmInst->get_idb_def_service()->get_design();
  require(idb_design != nullptr && idb_design->get_net_list() != nullptr, "Missing IDB net list after routing");
  for (idb::IdbNet* net : idb_design->get_net_list()->get_net_list()) {
    require(net != nullptr && net->get_wire_list() != nullptr && net->get_wire_list()->get_num() > 0,
            "Expected routed wires on signal net " + (net ? net->get_net_name() : "<null>"));
  }

  const auto drc_dir = root / "drc_tmp";
  std::filesystem::create_directories(drc_dir);
  std::map<std::string, std::any> drc_config;
  drc_config["-temp_directory_path"] = drc_dir.string() + "/";
  drc_config["-thread_number"] = 2;
  DRCI.initDRC(drc_config, true);
  DRCI.runDRC();
  DRCI.destroyDRC();

  std::ifstream drc_in(drc_dir / "drc_summary.json");
  require(drc_in.is_open(), "Failed to open drc_summary.json");
  const auto drc = nlohmann::json::parse(drc_in).at("drc");
  require(drc.at("number") == 0, "Expected 0 signoff DRC violations after macro-pin + sole-layer blockage routing, got " + drc.dump());

  dmInst->reset();
  std::filesystem::remove_all(root);
  std::cout << "PASS: irt_macro_pin_blockage_test (all 9 macro-notch & sole-layer blockage nets routed with 0 DRCs)\n";
  return 0;
}
