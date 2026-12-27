// SPDX-License-Identifier: MulanPSL-2.0
#include <unistd.h>

#include <any>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>

#include "DRCInterface.hpp"
#include "idm.h"
#include "json.hpp"

namespace {

void require(bool condition, const std::string& message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void writeTextFile(const std::filesystem::path& path, const std::string& content)
{
  std::ofstream out(path);
  require(out.is_open(), "Failed to write " + path.string());
  out << content;
}

const char* kSynthLef = R"(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
MANUFACTURINGGRID 0.005 ;

LAYER M4
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.4 ;
  WIDTH 0.2 ;
  MINWIDTH 0.2 ;
  SPACING 0.2 ;
END M4

LAYER V4
  TYPE CUT ;
  SPACING 0.2 ;
END V4

LAYER M5
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.4 ;
  WIDTH 0.2 ;
  MINWIDTH 0.2 ;
  SPACING 0.2 ;
END M5

VIA VIA4_200 DEFAULT
  LAYER M4 ;
    RECT -0.10 -0.10 0.10 0.10 ;
  LAYER V4 ;
    RECT -0.10 -0.10 0.10 0.10 ;
  LAYER M5 ;
    RECT -0.10 -0.10 0.10 0.10 ;
END VIA4_200

SITE CORE
  CLASS CORE ;
  SIZE 0.4 BY 2.0 ;
END CORE

END LIBRARY
)";

nlohmann::json runCase(const std::filesystem::path& root, const std::string& case_name, const std::filesystem::path& lef_path,
                       const std::string& def_body)
{
  const auto case_dir = root / case_name;
  std::filesystem::create_directories(case_dir);
  const auto def_path = case_dir / (case_name + ".def");
  writeTextFile(def_path, def_body);

  dmInst->reset();
  require(dmInst->readLef({lef_path.string()}, true), "Failed to read synthetic LEF for " + case_name);
  require(dmInst->readDef(def_path.string()), "Failed to read synthetic DEF for " + case_name);

  std::map<std::string, std::any> config_map;
  config_map["-temp_directory_path"] = (case_dir.string() + "/");
  config_map["-thread_number"] = 1;
  DRCI.initDRC(config_map, true);
  DRCI.runDRC();
  DRCI.destroyDRC();

  std::ifstream input(case_dir / "drc_summary.json");
  require(input.is_open(), "Failed to open drc_summary.json for " + case_name);
  return nlohmann::json::parse(input).at("drc");
}

}  // namespace

int main()
{
  const auto root = std::filesystem::temp_directory_path() / ("idrc-exceptpgnet-" + std::to_string(getpid()));
  std::filesystem::create_directories(root);
  const auto lef_path = root / "tech.lef";
  writeTextFile(lef_path, kSynthLef);

  // Case 1: PG (SPECIALNET) M5 stripes crossing & adjacent to M5 + EXCEPTPGNET, PG V4 via inside V4 + EXCEPTPGNET,
  // and SLOTS/FILLS blockages -> MUST report 0 violations!
  const std::string def_pg_exempt = R"(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN pg_exempt ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 40000 40000 ) ;
TRACKS X 200 DO 100 STEP 400 LAYER M4 ;
TRACKS Y 200 DO 100 STEP 400 LAYER M4 ;
TRACKS X 200 DO 100 STEP 400 LAYER M5 ;
TRACKS Y 200 DO 100 STEP 400 LAYER M5 ;
BLOCKAGES 4 ;
    - LAYER M5 + EXCEPTPGNET RECT ( 4000 2000 ) ( 16000 10000 ) ;
    - LAYER V4 + EXCEPTPGNET RECT ( 4000 2000 ) ( 16000 10000 ) ;
    - LAYER M5 + SLOTS RECT ( 2000 4000 ) ( 18000 6000 ) ;
    - LAYER M5 + FILLS RECT ( 2000 4000 ) ( 18000 6000 ) ;
END BLOCKAGES
SPECIALNETS 1 ;
    - VDD
      + ROUTED M5 1000 + SHAPE STRIPE ( 2000 5000 ) ( 18000 * )
      NEW M5 1000 + SHAPE STRIPE ( 2000 1400 ) ( 18000 * )
      NEW M5 0 + SHAPE STRIPE ( 8000 5000 ) VIA4_200
      + USE POWER ;
END SPECIALNETS
END DESIGN
)";
  {
    const auto drc = runCase(root, "pg_exempt", lef_path, def_pg_exempt);
    require(drc.at("number") == 0, "Expected 0 DRC for PG stripes/via over EXCEPTPGNET/SLOTS/FILLS, got " + drc.dump());
  }

  // Case 2: Signal net crossing M5 + EXCEPTPGNET and placing a V4 via inside V4 + EXCEPTPGNET -> MUST report 1 M5 metal_short + 1 M4 cut_short!
  const std::string def_sig_blocked = R"(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN sig_blocked ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 40000 40000 ) ;
TRACKS X 200 DO 100 STEP 400 LAYER M4 ;
TRACKS Y 200 DO 100 STEP 400 LAYER M4 ;
TRACKS X 200 DO 100 STEP 400 LAYER M5 ;
TRACKS Y 200 DO 100 STEP 400 LAYER M5 ;
BLOCKAGES 2 ;
    - LAYER M5 + EXCEPTPGNET RECT ( 4000 2000 ) ( 16000 10000 ) ;
    - LAYER V4 + EXCEPTPGNET RECT ( 4000 2000 ) ( 16000 10000 ) ;
END BLOCKAGES
SPECIALNETS 1 ;
    - VDD
      + ROUTED M5 1000 + SHAPE STRIPE ( 2000 5000 ) ( 18000 * )
      + USE POWER ;
END SPECIALNETS
NETS 1 ;
    - sig_cross
      + ROUTED M5 ( 6000 8000 ) ( 12000 * )
      NEW M4 ( 10000 8000 ) VIA4_200
      + USE SIGNAL ;
END NETS
END DESIGN
)";
  {
    const auto drc = runCase(root, "sig_blocked", lef_path, def_sig_blocked);
    require(drc.at("distribution").contains("metal_short")
                && drc.at("distribution").at("metal_short").at("layers").at("M5").at("number") == 1,
            "Expected 1 M5 metal_short for signal wire in EXCEPTPGNET blockage, got " + drc.dump());
    require(drc.at("distribution").contains("cut_short")
                && drc.at("distribution").at("cut_short").at("layers").at("M4").at("number") == 1,
            "Expected 1 cut_short for signal via in V4 EXCEPTPGNET blockage, got " + drc.dump());
  }

  // Case 3: Explicit + SPACING on EXCEPTPGNET blockage applies to signal wire, NOT to PG stripe.
  const std::string def_except_spacing = R"(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN except_spacing ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 40000 40000 ) ;
TRACKS X 200 DO 100 STEP 400 LAYER M4 ;
TRACKS Y 200 DO 100 STEP 400 LAYER M4 ;
TRACKS X 200 DO 100 STEP 400 LAYER M5 ;
TRACKS Y 200 DO 100 STEP 400 LAYER M5 ;
BLOCKAGES 1 ;
    - LAYER M5 + EXCEPTPGNET + SPACING 300 RECT ( 22000 20000 ) ( 30000 26000 ) ;
END BLOCKAGES
SPECIALNETS 1 ;
    - VDD
      + ROUTED M5 1000 + SHAPE STRIPE ( 22000 19400 ) ( 30000 * )
      + USE POWER ;
END SPECIALNETS
NETS 1 ;
    - sig_near
      + ROUTED M5 ( 22000 26200 ) ( 30000 * )
      + USE SIGNAL ;
END NETS
END DESIGN
)";
  {
    const auto drc = runCase(root, "except_spacing", lef_path, def_except_spacing);
    require(drc.at("number") == 1 && drc.at("distribution").contains("parallel_run_length_spacing")
                && drc.at("distribution").at("parallel_run_length_spacing").at("layers").at("M5").at("number") == 1,
            "Expected exactly 1 M5 spacing violation (signal only, PG exempt) for EXCEPTPGNET + SPACING, got " + drc.dump());
  }

  // Case 4: Non-EXCEPTPGNET blockage on M5 overlapped by PG stripe -> MUST still report metal_short!
  const std::string def_hard_blk = R"(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN hard_blk ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 40000 40000 ) ;
TRACKS X 200 DO 100 STEP 400 LAYER M4 ;
TRACKS Y 200 DO 100 STEP 400 LAYER M4 ;
TRACKS X 200 DO 100 STEP 400 LAYER M5 ;
TRACKS Y 200 DO 100 STEP 400 LAYER M5 ;
BLOCKAGES 1 ;
    - LAYER M5 RECT ( 4000 2000 ) ( 16000 10000 ) ;
END BLOCKAGES
SPECIALNETS 1 ;
    - VDD
      + ROUTED M5 1000 + SHAPE STRIPE ( 2000 5000 ) ( 18000 * )
      + USE POWER ;
END SPECIALNETS
END DESIGN
)";
  {
    const auto drc = runCase(root, "hard_blk", lef_path, def_hard_blk);
    require(drc.at("number") == 1 && drc.at("distribution").contains("metal_short")
                && drc.at("distribution").at("metal_short").at("layers").at("M5").at("number") == 1,
            "Expected 1 M5 metal_short for PG stripe crossing non-EXCEPTPGNET blockage, got " + drc.dump());
  }

  dmInst->reset();
  std::filesystem::remove_all(root);
  std::cout << "PASS: idrc_except_pgnet_test (all 4 E2E DEF/LEF cases passed)\n";
  return 0;
}
