// SPDX-License-Identifier: MulanPSL-2.0
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <unordered_map>

#include "PlaceDB.h"
#include "PlaceDBGeometry.h"
#include "PlaceoptSession.h"

namespace {

namespace fs = std::filesystem;

void require(bool cond, const std::string& msg)
{
  if (!cond) {
    throw std::runtime_error("test_placedb_pin_direct failed: " + msg);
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
  const fs::path tmp = fs::temp_directory_path() / ("test_placedb_pin_direct_" + std::to_string(::getpid()));
  std::error_code ec;
  fs::remove_all(tmp, ec);
  fs::create_directories(tmp, ec);

  const fs::path tech_lef = tmp / "tech.lef";
  const fs::path cell_lef = tmp / "cells.lef";
  const fs::path def_file = tmp / "design.def";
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
  SIZE 0.2 BY 2.0 ;
END core
END LIBRARY
)");

  writeFile(cell_lef, R"(VERSION 5.8 ;
MACRO BUF_X1
  CLASS CORE ;
  SIZE 0.4 BY 2.0 ;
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
MACRO BI_X1
  CLASS CORE ;
  SIZE 0.4 BY 2.0 ;
  SITE core ;
  PIN IO
    DIRECTION INOUT ;
    PORT LAYER M1 ; RECT 0.1 0.0 0.2 0.1 ; END
  END IO
END BI_X1
END LIBRARY
)");

  writeFile(def_file, R"(VERSION 5.8 ;
DESIGN pin_dir_demo ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 10000 10000 ) ;
ROW ROW_0 core 0 0 N DO 50 BY 1 STEP 200 0 ;
ROW ROW_1 core 0 2000 FS DO 50 BY 1 STEP 200 0 ;
COMPONENTS 2 ;
  - u_buf BUF_X1 + PLACED ( 400 2000 ) FS ;
  - u_bi BI_X1 + PLACED ( 1200 0 ) N ;
END COMPONENTS
PINS 3 ;
  - in_p + NET n_in + DIRECTION INPUT + PLACED ( 0 0 ) N ;
  - out_p + NET n_out + DIRECTION OUTPUT + PLACED ( 10000 0 ) N ;
  - io_p + NET n_io + DIRECTION INOUT + PLACED ( 5000 0 ) N ;
END PINS
NETS 3 ;
  - n_in ( PIN in_p ) ( u_buf A ) ;
  - n_out ( u_buf Y ) ( PIN out_p ) ;
  - n_io ( u_bi IO ) ( PIN io_p ) ;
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

  auto checkDirections = [&](const char* phase) {
    require(db.pin_names.size() == db.pin_direct.size(), std::string(phase) + ": pin_direct size mismatch");
    std::unordered_map<std::string, std::string> by_name;
    for (std::size_t i = 0; i < db.pin_names.size(); ++i) {
      by_name[db.pin_names[i]] = db.pin_direct[i];
    }
    require(by_name.at("u_buf:A") == "INPUT", std::string(phase) + ": u_buf:A must be INPUT, got " + by_name.at("u_buf:A"));
    require(by_name.at("u_buf:Y") == "OUTPUT", std::string(phase) + ": u_buf:Y must be OUTPUT, got " + by_name.at("u_buf:Y"));
    require(by_name.at("u_bi:IO") == "INOUT", std::string(phase) + ": u_bi:IO must be INOUT, got " + by_name.at("u_bi:IO"));
    require(by_name.at("in_p") == "INPUT", std::string(phase) + ": in_p must be INPUT, got " + by_name.at("in_p"));
    require(by_name.at("out_p") == "OUTPUT", std::string(phase) + ": out_p must be OUTPUT, got " + by_name.at("out_p"));
    require(by_name.at("io_p") == "INOUT", std::string(phase) + ": io_p must be INOUT, got " + by_name.at("io_p"));
  };

  checkDirections("buildPlaceDB");

  // syncPlacementFromIdb must preserve real pin I/O directions (never overwrite with FS_MX/N_R0).
  ecc_placeopt_native::syncPlacementFromIdb(db);
  checkDirections("syncPlacementFromIdb");

  ecc_placeopt_native::resetData();
  fs::remove_all(tmp, ec);
  std::cout << "test_placedb_pin_direct: all assertions passed\n";
  return 0;
}
