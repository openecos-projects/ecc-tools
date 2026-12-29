// SPDX-License-Identifier: MulanPSL-2.0
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#include "PlaceDB.h"
#include "PlaceoptSession.h"

namespace {

namespace fs = std::filesystem;

void require(bool cond, const std::string& msg)
{
  if (!cond) {
    throw std::runtime_error("test_placeopt_writeback_double failed: " + msg);
  }
}

void writeFile(const fs::path& path, const std::string& text)
{
  std::ofstream ofs(path);
  if (!ofs) {
    throw std::runtime_error("cannot write " + path.string());
  }
  ofs << text;
}

}  // namespace

int main()
{
  const fs::path tmp = fs::temp_directory_path() / ("test_placeopt_writeback_double_" + std::to_string(::getpid()));
  std::error_code ec;
  fs::remove_all(tmp, ec);
  fs::create_directories(tmp, ec);

  const fs::path tech_lef = tmp / "tech.lef";
  const fs::path cell_lef = tmp / "cells.lef";
  const fs::path def_file = tmp / "design.def";
  const fs::path out_def = tmp / "out.def";
  const fs::path db_json = tmp / "db.json";

  writeFile(tech_lef, R"(VERSION 5.8 ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
END M1
SITE core
  CLASS CORE ;
  SIZE 0.2 BY 1.8 ;
END core
END LIBRARY
)");

  writeFile(cell_lef, R"(VERSION 5.8 ;
MACRO BUF_X1
  CLASS CORE ;
  SIZE 0.4 BY 1.8 ;
  SITE core ;
  PIN A
    DIRECTION INPUT ;
    PORT LAYER M1 ; RECT 0.0 0.0 0.1 0.1 ; END
  END A
  PIN Y
    DIRECTION OUTPUT ;
    PORT LAYER M1 ; RECT 0.3 0.0 0.4 0.1 ; END
  END Y
END BUF_X1
MACRO SRAM_1K
  CLASS BLOCK ;
  SIZE 4.0 BY 5.4 ;
  PIN D
    DIRECTION INPUT ;
    PORT LAYER M1 ; RECT 0.0 0.0 0.2 0.2 ; END
  END D
END SRAM_1K
END LIBRARY
)");

  // Coordinates > 2^24 (16,777,216 DBU) where float32 ULP is 2 or 4 DBU.
  // 25,000,001 and 34,321,510 are both unrepresentable in float32.
  writeFile(def_file, R"(VERSION 5.8 ;
DESIGN large_die_writeback ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 34321510 34450254 ) ( 34361510 34457454 ) ;
ROW ROW_0 core 34321510 34450254 N DO 200 BY 1 STEP 200 0 ;
ROW ROW_1 core 34321510 34452054 FS DO 200 BY 1 STEP 200 0 ;
ROW ROW_2 core 34321510 34453854 N DO 200 BY 1 STEP 200 0 ;
ROW ROW_3 core 34321510 34455654 FS DO 200 BY 1 STEP 200 0 ;
COMPONENTS 4 ;
  - u_a BUF_X1 + PLACED ( 34321510 34450254 ) N ;
  - u_b BUF_X1 + PLACED ( 34322510 34452054 ) FS ;
  - u_mac SRAM_1K + UNPLACED ;
  - u_fix BUF_X1 + FIXED ( 34351510 34455654 ) FS ;
END COMPONENTS
PINS 0 ;
END PINS
NETS 0 ;
END NETS
END DESIGN
)");

  writeFile(db_json, "{\"INPUT\":{\"tech_lef_path\":\"" + tech_lef.string()
                         + "\",\"lef_paths\":[\"" + cell_lef.string() + "\"],\"def_path\":\""
                         + def_file.string() + "\"}}");

  require(ecc_placeopt_native::initConfig({db_json, "", ""}), "initConfig");
  require(ecc_placeopt_native::initTechLef(tech_lef), "initTechLef");
  require(ecc_placeopt_native::initLef({cell_lef}), "initLef");
  require(ecc_placeopt_native::readDef(def_file), "readDef");

  python_interface::PlaceDBOptions opts;
  opts.with_sta = false;
  python_interface::PlaceDB db = ecc_placeopt_native::buildPlaceDB(opts);

  const int32_t num_movable = db.num_nodes - db.num_terminals - db.num_terminal_NIs;
  require(num_movable == 3, "expected 3 movable instances");

  std::unordered_map<std::string, int32_t> id_by_name;
  for (int32_t i = 0; i < num_movable; ++i) {
    id_by_name[db.node_names[i]] = i;
  }

  // Write exact non-float32-representable coordinates > 34M DBU via double overload.
  std::vector<double> wx(num_movable, 0.0);
  std::vector<double> wy(num_movable, 0.0);
  const int32_t ia = id_by_name.at("u_a");
  const int32_t ib = id_by_name.at("u_b");
  const int32_t im = id_by_name.at("u_mac");

  wx[ia] = 34321510.0;  // float32 rounds to 34321512 (+2 DBU)
  wy[ia] = 34450254.0;  // ROW_0 (N); float32 rounds to 34450256 -> would jump to ROW_1 (FS)!
  wx[ib] = 34321710.0;
  wy[ib] = 34453854.0;  // ROW_2 (N)
  wx[im] = 34335510.0;
  wy[im] = 34450254.0;

  ecc_placeopt_native::writePlacementBack(wx, wy);
  ecc_placeopt_native::syncPlacementFromIdb(db);

  require(db.node_x[ia] == 34321510, "u_a x must be exact 34321510, got " + std::to_string(db.node_x[ia]));
  require(db.node_y[ia] == 34450254, "u_a y must be exact 34450254, got " + std::to_string(db.node_y[ia]));
  require(db.node_orient[ia] == "N" || db.node_orient[ia] == "N_R0",
          "u_a on ROW_0 must keep N orientation, got " + db.node_orient[ia]);

  require(db.node_x[ib] == 34321710, "u_b x must be exact 34321710, got " + std::to_string(db.node_x[ib]));
  require(db.node_y[ib] == 34453854, "u_b y must be exact 34453854, got " + std::to_string(db.node_y[ib]));
  require(db.node_orient[ib] == "N" || db.node_orient[ib] == "N_R0",
          "u_b on ROW_2 must keep N orientation, got " + db.node_orient[ib]);

  // Move u_a to FS row (ROW_1) and verify exact FS assignment.
  wy[ia] = 34452054.0;
  ecc_placeopt_native::writePlacementBack(wx, wy);
  ecc_placeopt_native::syncPlacementFromIdb(db);
  require(db.node_y[ia] == 34452054, "u_a y must be exact 34452054, got " + std::to_string(db.node_y[ia]));
  require(db.node_orient[ia] == "FS" || db.node_orient[ia] == "FS_MX",
          "u_a on ROW_1 must have FS orientation, got " + db.node_orient[ia]);

  // Verify double overload of writeMacroPlacementBack preserves exact > 2^24 DBU coords.
  wx[im] = 34337511.0;  // odd coordinate > 34M DBU (float32 ULP = 4)
  wy[im] = 34452055.0;  // odd coordinate > 34M DBU
  const std::size_t macro_updates = ecc_placeopt_native::writeMacroPlacementBack(db, wx, wy);
  require(macro_updates == db.macro_writeback_candidates.size(), "macro update count mismatch");
  if (macro_updates > 0) {
    ecc_placeopt_native::syncPlacementFromIdb(db);
    require(db.node_x[im] == 34337511, "u_mac x must be exact 34337511, got " + std::to_string(db.node_x[im]));
    require(db.node_y[im] == 34452055, "u_mac y must be exact 34452055, got " + std::to_string(db.node_y[im]));
  }

  // Verify NaN coordinate rejection leaves design intact.
  bool threw_nan = false;
  try {
    auto bad_y = wy;
    bad_y[ia] = std::numeric_limits<double>::quiet_NaN();
    ecc_placeopt_native::writePlacementBack(wx, bad_y);
  } catch (const std::invalid_argument&) {
    threw_nan = true;
  }
  require(threw_nan, "writePlacementBack(double) must reject NaN coordinates");

  require(ecc_placeopt_native::saveDef(out_def), "saveDef");
  ecc_placeopt_native::resetData();
  fs::remove_all(tmp, ec);
  std::cout << "test_placeopt_writeback_double: all assertions passed\n";
  return 0;
}
