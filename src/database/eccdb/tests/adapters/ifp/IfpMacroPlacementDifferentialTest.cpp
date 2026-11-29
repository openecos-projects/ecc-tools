// SPDX-License-Identifier: MulanPSL-2.0
#include <array>
#include <filesystem>
#include <fstream>
#include <tuple>

#include <gtest/gtest.h>
#include <json.hpp>
#include <unistd.h>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "adapters/ifp/FPInterfaceEccdb.h"
#include "database/Database.h"
#include "idm.h"

namespace {
namespace fs = std::filesystem;

class IfpMacroPlacementDifferentialTest : public testing::Test
{
 protected:
  void SetUp() override
  {
    auto pattern = (fs::current_path() / "ifp-macro-XXXXXX").string();
    ASSERT_NE(mkdtemp(pattern.data()), nullptr);
    _dir = pattern;
  }

  void TearDown() override
  {
    FPI.abortFP();
    eccdb::adapters::bindFpSource(FPI, nullptr);
    dmInst->reset();
    fs::remove_all(_dir);
  }

  fs::path write(std::string_view name, std::string_view input)
  {
    const auto path = _dir / name;
    std::ofstream(path) << input;
    return path;
  }

  static auto snapshot()
  {
    const auto& db = FPDM.getDatabase();
    const auto& macro = db.get_instance_list().at(0);
    const auto& box = macro.get_bounding_rect();
    const auto& pin = macro.get_pin_shape_list().at(0);
    const auto& net_pin = db.get_net_list().at(0).get_net_pin_list().at(0);
    return std::tuple{std::array{macro.get_x(), macro.get_y(), box.get_ll_x(), box.get_ll_y(), box.get_ur_x(), box.get_ur_y()},
                      macro.get_orient(), macro.get_fixed(), macro.is_placement_updated(),
                      std::array{pin.get_ll_x(), pin.get_ll_y(), pin.get_ur_x(), pin.get_ur_y()},
                      std::array{net_pin.get_x(), net_pin.get_y()}};
  }

  fs::path _dir;
};

TEST_F(IfpMacroPlacementDifferentialTest, JsonMacroFileOverridesDefPlacement)
{
  const auto lef = write("macro.lef", R"(
VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
 DATABASE MICRONS 1000 ;
END UNITS
MANUFACTURINGGRID 0.001 ;
LAYER M1
 TYPE ROUTING ;
 DIRECTION HORIZONTAL ;
 PITCH 0.2 ;
 WIDTH 0.1 ;
 SPACING 0.1 ;
END M1
SITE CORE
 CLASS CORE ;
 SIZE 1 BY 1 ;
END CORE
MACRO BLOCK
 CLASS BLOCK ;
 ORIGIN 0 0 ;
 SIZE 2 BY 1 ;
 PIN A
  DIRECTION INPUT ;
  USE SIGNAL ;
  PORT
   LAYER M1 ;
   RECT 0.1 0.2 0.5 0.6 ;
  END
 END A
END BLOCK
END LIBRARY
)");
  const auto def = write("top.def", R"(
VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 10000 10000 ) ;
ROW ROW0 CORE 0 0 N DO 10 BY 1 STEP 1000 0 ;
TRACKS Y 100 DO 50 STEP 200 LAYER M1 ;
COMPONENTS 1 ;
- macro BLOCK + PLACED ( 1000 2000 ) N ;
END COMPONENTS
NETS 1 ;
- a ( macro A ) ;
END NETS
END DESIGN
)");
  write("place.tcl", "placeInstance macro 5 4 R270\nsetInstancePlacementStatus -status fixed -name macro\n");
  auto config = nlohmann::json::parse(std::ifstream(IFP_TEST_CONFIG));
  config["ifp"]["temp_directory_path"] = "run";
  config["ifp"]["thread_number"] = 1;
  config["macro_placer"]["file_path"] = "place.tcl";
  config["pdn_generator"] = nlohmann::json::object();
  const auto path = write("ifp.json", config.dump());

  ASSERT_TRUE(dmInst->readLef({lef.string()}, true));
  ASSERT_TRUE(dmInst->readDef(def.string()));
  FPI.initFP({{"-config", path.string()}});
  const auto expected = snapshot();
  FPI.abortFP();
  dmInst->reset();
  auto db = eccdb::Database::open({.input = eccdb::LefDefInput{{lef}, def}});
  eccdb::adapters::bindFpSource(FPI, &db.context());
  FPI.initFP({{"-config", path.string()}});
  EXPECT_EQ(snapshot(), expected);
  EXPECT_EQ(std::get<0>(expected), (std::array{5000, 4000, 5000, 4000, 6000, 6000}));
  EXPECT_TRUE(std::get<2>(expected));
  FPI.abortFP();
  eccdb::adapters::bindFpSource(FPI, nullptr);
}

}  // namespace
