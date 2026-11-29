// SPDX-License-Identifier: MulanPSL-2.0
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <vector>

#include <gtest/gtest.h>
#include <json.hpp>
#include <unistd.h>
#include <zlib.h>

#include "EccdbCommands.h"
#include "RCXInterface.hpp"
#include "database/Database.h"
#include "idm.h"

namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;

constexpr std::string_view kLef = R"(
VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
MANUFACTURINGGRID 0.001 ;
LAYER MET1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
  SPACING 0.1 ;
END MET1
LAYER VIA1
  TYPE CUT ;
  SPACING 0.1 ;
END VIA1
LAYER MET2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
  SPACING 0.1 ;
END MET2
VIA V12 DEFAULT
  LAYER MET1 ;
    RECT -0.05 -0.05 0.05 0.05 ;
  LAYER VIA1 ;
    RECT -0.03 -0.03 0.03 0.03 ;
  LAYER MET2 ;
    RECT -0.05 -0.05 0.05 0.05 ;
END V12
END LIBRARY
)";

constexpr std::string_view kDef = R"(
VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN synthetic ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 10000 10000 ) ;
TRACKS Y 100 DO 50 STEP 200 LAYER MET1 MET2 ;
TRACKS X 100 DO 50 STEP 200 LAYER MET1 MET2 ;
PINS 2 ;
- A + NET n + DIRECTION INPUT + USE SIGNAL
  + LAYER MET1 ( -50 -50 ) ( 50 50 ) + FIXED ( 1100 1100 ) N ;
- Z + NET n + DIRECTION OUTPUT + USE SIGNAL
  + LAYER MET2 ( -50 -50 ) ( 50 50 ) + FIXED ( 5100 7100 ) N ;
END PINS
NETS 1 ;
- n ( PIN A ) ( PIN Z ) + USE SIGNAL
  + ROUTED MET1 ( 1100 1100 ) ( 5100 * ) V12
    NEW MET2 ( 5100 1100 ) ( * 7100 )
    NEW MET2 ( 5100 5100 ) RECT ( -75 -100 75 100 ) ;
END NETS
FILLS 1 ;
- LAYER MET1 RECT ( 6000 6000 ) ( 6400 6200 ) ;
END FILLS
END DESIGN
)";

class IrcxAdapterDifferentialTest : public testing::Test
{
 protected:
  void SetUp() override
  {
    auto pattern = (fs::current_path() / "ircx-parity-XXXXXX").string();
    if (!mkdtemp(pattern.data())) throw std::runtime_error("could not create RCX test directory");
    _work = pattern;
  }

  void TearDown() override
  {
    RCXI.abortRCX();
    dmInst->reset();
    fs::remove_all(_work);
  }

  fs::path write(std::string_view name, std::string_view contents)
  {
    const auto path = _work / name;
    std::ofstream(path) << contents;
    return path;
  }

  struct Totals
  {
    int nets = 0;
    int pins = 0;
    long double cap = 0;
    long double resistance = 0;
  };

  static Totals readSpef(const fs::path& path)
  {
    std::ifstream input(path);
    if (!input) throw std::runtime_error("missing SPEF: " + path.string());
    Totals totals;
    bool conn_section = false, res_section = false;
    for (std::string line; std::getline(input, line);) {
      std::istringstream row(line);
      std::string tag;
      if (!(row >> tag)) continue;
      if (tag == "*D_NET") {
        std::string name;
        long double cap = 0;
        if (!(row >> name >> cap)) throw std::runtime_error("invalid SPEF D_NET: " + line);
        ++totals.nets;
        totals.cap += cap;
      }
      if (tag == "*CONN" || tag == "*CAP" || tag == "*RES" || tag == "*END") {
        conn_section = tag == "*CONN";
        res_section = tag == "*RES";
      } else if (conn_section && (tag == "*I" || tag == "*P")) {
        ++totals.pins;
      } else if (res_section) {
        std::string from, to;
        long double resistance = 0;
        if (!(row >> from >> to >> resistance)) throw std::runtime_error("invalid SPEF resistance: " + line);
        totals.resistance += resistance;
      }
    }
    return totals;
  }

  void compare(const std::vector<fs::path>& lefs, const fs::path& def, Json config, const std::string& design_name)
  {
    std::vector<std::string> legacy_lefs;
    for (const auto& lef : lefs) legacy_lefs.push_back(lef.string());
    ASSERT_TRUE(dmInst->readLef(legacy_lefs, true));
    ASSERT_TRUE(dmInst->readDef(def.string()));
    const auto legacy = _work / "legacy";
    config["output"] = legacy.string();
    const auto legacy_config = write("legacy.json", config.dump());
    RCXI.initRCX({{"-config", legacy_config.string()}});
    RCXI.runRCX();
    RCXI.destroyRCX();
    dmInst->reset();

    auto database = eccdb::Database::open({.input = eccdb::LefDefInput{lefs, def}});
    const auto native = _work / "native";
    config["output"] = native.string();
    ecc::scripting::runTool(database, "rcx", write("native.json", config.dump()), "{}");

    unsigned files = 0;
    for (const auto& spef : fs::directory_iterator(legacy / "spef_writer")) {
      if (spef.path().extension() != ".spef") continue;
      ++files;
      const auto baseline = readSpef(spef.path());
      const auto actual = readSpef(native / "spef_writer" / spef.path().filename());
      ASSERT_GT(baseline.nets, 0);
      ASSERT_GT(baseline.pins, 0);
      ASSERT_GT(baseline.cap, 0);
      ASSERT_GT(baseline.resistance, 0);
      const auto cap_pct = 100 * std::abs(actual.cap - baseline.cap) / baseline.cap;
      const auto res_pct = 100 * std::abs(actual.resistance - baseline.resistance) / baseline.resistance;
      std::cout << std::setprecision(14) << design_name << "/" << spef.path().filename().string()
                << " legacy/native nets=" << baseline.nets << "/" << actual.nets
                << " pins=" << baseline.pins << "/" << actual.pins << " C(fF)=" << baseline.cap << "/" << actual.cap
                << " R(ohm)=" << baseline.resistance << "/" << actual.resistance
                << " C_diff_pct=" << cap_pct << " R_diff_pct=" << res_pct << "\n";
      EXPECT_EQ(actual.nets, baseline.nets);
      EXPECT_EQ(actual.pins, baseline.pins);
      EXPECT_LT(cap_pct, 0.1);
      EXPECT_LT(res_pct, 0.1);
    }
    unsigned expected = 0;
    for (const auto& corner : config.at("corners")) {
      expected += corner.value("temperature", Json::array({25})).size();
    }
    EXPECT_EQ(files, expected);
  }

 private:
  fs::path _work;
};

TEST_F(IrcxAdapterDifferentialTest, SyntheticRoutedGeometry)
{
  const fs::path fixtures = RCX_FIXTURES;
  Json config{{"thread_num", 2},
              {"mapping_file", write("layers.map", "MET1 M1\nMET2 M2\nVIA1 V1\n").string()},
              {"corners", Json::array({{{"name", "nominal"}, {"process_file", (fixtures / "nominal.itf").string()},
                                        {"captab_file", (fixtures / "nominal.captab").string()}}})}};
  compare({write("synthetic.lef", kLef)}, write("synthetic.def", kDef), config, "synthetic");
}

TEST_F(IrcxAdapterDifferentialTest, GcdIcs55V2)
{
  const fs::path root = "/tmp/wp01_gcd_ics55v2/gcd_proj/default";
  const fs::path def = root / "12_filler_ecc/output/gcd_filler.def.gz";
  const fs::path rcx_config = root / "12_filler_ecc/data/clock_tree/rcx_config.json";
  if (!fs::is_regular_file(def) || !fs::is_directory("/tmp/ics55_v2_pdk_root/techfile")) {
    GTEST_SKIP() << "GCD ICS55 v2 routed fixture and process files are required";
  }
  const auto db_config = Json::parse(std::ifstream(root / "config/db_ecc.json")).at("INPUT");
  auto config = Json::parse(std::ifstream(rcx_config));
  config["thread_num"] = 4;
  std::vector<fs::path> lefs{db_config.at("tech_lef_path").get<std::string>()};
  for (const auto& path : db_config.at("lef_paths")) lefs.emplace_back(path.get<std::string>());
  const auto plain_def = write("gcd.def", "");
  std::ofstream unpacked(plain_def, std::ios::binary);
  gzFile input = gzopen(def.c_str(), "rb");
  ASSERT_NE(input, nullptr);
  char buffer[32768];
  int read = 0;
  while ((read = gzread(input, buffer, sizeof buffer)) > 0) {
    unpacked.write(buffer, read);
  }
  ASSERT_EQ(gzclose(input), Z_OK);
  ASSERT_EQ(read, 0);
  unpacked.close();
  ASSERT_TRUE(unpacked);
  compare(lefs, plain_def, config, "gcd");
}
}  // namespace
