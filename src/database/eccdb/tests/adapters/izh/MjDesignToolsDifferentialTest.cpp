// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>
#include <vector>

#include <gtest/gtest.h>
#include <json.hpp>
#include <unistd.h>

#include "AntennaIdb.h"
#include "adapters/imj/MJInterfaceEccdb.h"
#include "EccdbCommands.h"
#include "MJInterface.hpp"
#include "database/Database.h"
#include "service/geometry/PhysicalDesignService.h"
#include "idm.h"

namespace {
namespace fs = std::filesystem;

class MjDesignToolsDifferentialTest : public testing::Test
{
 protected:
  void SetUp() override
  {
    auto pattern = (fs::current_path() / "imj-driver-XXXXXX").string();
    ASSERT_NE(mkdtemp(pattern.data()), nullptr);
    _work = pattern;
  }

  void TearDown() override
  {
    MJI.abortMJ();
    eccdb::adapters::bindMjSource(MJI, nullptr);
    dmInst->reset();
    fs::remove_all(_work);
  }

  static std::vector<std::string> readReport(const fs::path& run)
  {
    const auto path = run / "driver_analyzer/driver_report.rpt";
    std::ifstream report(path);
    if (!report) throw std::runtime_error("missing iMJ driver report: " + path.string());
    std::vector<std::string> lines;
    for (std::string line; std::getline(report, line);) {
      if (!line.empty()) lines.push_back(line);
    }
    std::sort(lines.begin(), lines.end());
    return lines;
  }

  fs::path copyChildDef(const fs::path& data, const std::string& cell)
  {
    std::ifstream input(data / (cell + ".def.in"));
    std::string contents{std::istreambuf_iterator<char>(input), {}};
    // Both engines get positive-area PG port shapes.
    for (const auto height : {50, 100}) {
      const auto high = std::to_string(height);
      const auto zero_width = "( 0 -" + high + " ) ( 0 " + high + " )";
      const auto positive_width = "( 0 -" + high + " ) ( 20 " + high + " )";
      size_t cursor = 0;
      while ((cursor = contents.find(zero_width, cursor)) != std::string::npos) {
        contents.replace(cursor, zero_width.size(), positive_width);
      }
    }
    const auto output = _work / (cell + ".def");
    std::ofstream(output) << contents;
    return output;
  }

  fs::path _work;
};

TEST_F(MjDesignToolsDifferentialTest, NativeDriverReportMatchesLegacy)
{
  const fs::path data = IMJ_DESIGN_TOOLS_FIXTURES;
  const auto tech = data / "tech.lef";
  const auto cells = data / "cell.lef";
  const auto def = data / "design.def.in";
  const auto legacy = _work / "legacy";
  ASSERT_TRUE(dmInst->readLef(std::vector<std::string>{tech.string()}, true));
  ASSERT_TRUE(dmInst->readLef(std::vector<std::string>{cells.string()}));
  ASSERT_TRUE(dmInst->readDef(def.string()));
  MJI.initMJ({{"-temp_directory_path", legacy.string()}});
  MJI.analyzeDriver();
  MJI.destroyMJ();
  dmInst->reset();

  auto database = eccdb::Database::open({.input = eccdb::LefDefInput{{tech, cells}, def}});
  const auto native = _work / "native";
  const nlohmann::json options{{"operation", "analyze_driver"}, {"temp_directory_path", native.string()}};
  ecc::scripting::runTool(database, "mj", {}, options.dump());
  const auto expected = readReport(legacy);
  const auto actual = readReport(native);
  EXPECT_NE(std::find(expected.begin(), expected.end(), "MultiDriverNets : 1"), expected.end());
  EXPECT_NE(std::find(expected.begin(), expected.end(), "ExcludedPGNets : 1"), expected.end());
  EXPECT_EQ(actual, expected);
}

TEST_F(MjDesignToolsDifferentialTest, NativeFlattenMatchesLegacyNestedPlacement)
{
  const fs::path data = IMJ_FLATTEN_FIXTURES;
  const auto tech = data / "tech.lef";
  const auto cells = data / "cell.lef";
  const auto def = data / "top_orient.def.in";
  const auto hierarchy = copyChildDef(data, "child").string() + " " + copyChildDef(data, "mid").string();
  ASSERT_TRUE(dmInst->readLef(std::vector<std::string>{tech.string()}, true));
  ASSERT_TRUE(dmInst->readLef(std::vector<std::string>{cells.string()}));
  ASSERT_TRUE(dmInst->readDef(def.string()));
  MJI.initMJ({{"-temp_directory_path", (_work / "legacy").string()}});
  MJI.flattenDef({{"-hierarchy", hierarchy}});
  MJI.destroyMJ();

  const std::map<idb::IdbOrient, eccdb::DesignOrientation> orientations{
      {idb::IdbOrient::kN_R0, eccdb::DesignOrientation::kN}, {idb::IdbOrient::kS_R180, eccdb::DesignOrientation::kS},
      {idb::IdbOrient::kE_R270, eccdb::DesignOrientation::kE}, {idb::IdbOrient::kW_R90, eccdb::DesignOrientation::kW},
      {idb::IdbOrient::kFN_MY, eccdb::DesignOrientation::kFN}, {idb::IdbOrient::kFS_MX, eccdb::DesignOrientation::kFS},
      {idb::IdbOrient::kFE_MY90, eccdb::DesignOrientation::kFE}, {idb::IdbOrient::kFW_MX90, eccdb::DesignOrientation::kFW}};
  using Placement = std::tuple<std::string, int32_t, int32_t, eccdb::DesignOrientation>;
  std::map<std::string, Placement> expected;
  for (auto* instance : dmInst->get_idb_design()->get_instance_list()->get_instance_list()) {
    auto* origin = instance->get_coordinate();
    expected.emplace(instance->get_name(), Placement{instance->get_cell_master()->get_name(), origin->get_x(),
                                                       origin->get_y(), orientations.at(instance->get_orient())});
  }
  dmInst->reset();

  auto database = eccdb::Database::open({.input = eccdb::LefDefInput{{tech, cells}, def}});
  const nlohmann::json options{{"operation", "flatten_def"}, {"hierarchy", hierarchy},
                              {"temp_directory_path", (_work / "native").string()}};
  ecc::scripting::runTool(database, "mj", {}, options.dump());
  const eccdb::PhysicalDesignService native(database.context());
  std::map<std::string, Placement> actual;
  native.forEachInstance([&](auto, const auto& instance, auto) {
    actual.emplace(instance.name, Placement{native.master(instance.master).name, instance.origin.x,
                                              instance.origin.y, instance.orientation});
  });
  ASSERT_FALSE(expected.empty());
  EXPECT_EQ(actual, expected);

  const auto connected_def = data / "top.def.in";
  const auto connected_hierarchy = hierarchy + " " + copyChildDef(data, "pass").string();
  const std::string pg = "{{VDD VDD VPWR} {VSS VSS VGND}}";
  ASSERT_TRUE(dmInst->readLef(std::vector<std::string>{tech.string()}, true));
  ASSERT_TRUE(dmInst->readLef(std::vector<std::string>{cells.string()}));
  ASSERT_TRUE(dmInst->readDef(connected_def.string()));
  MJI.initMJ({{"-temp_directory_path", (_work / "legacy-connected").string()}});
  MJI.flattenDef({{"-hierarchy", connected_hierarchy}, {"-pg_connect", pg}});
  MJI.destroyMJ();
  auto* old_design = dmInst->get_idb_design();
  using NetState = std::pair<bool, bool>;
  std::map<std::string, NetState> expected_connectivity;
  for (const auto* name : {"top_in", "top_out", "top_pass_in", "top_pass_out"}) {
    auto* net = old_design->get_net_list()->find_net(name);
    expected_connectivity[name] = {net != nullptr, net && !net->get_wire_list()->get_wire_list().empty()};
  }
  for (const auto* name : {"VDD", "VSS", "VDD_PASS_A", "VDD_PASS_B"}) {
    auto* net = old_design->get_special_net_list()->find_net(name);
    expected_connectivity[name] = {net != nullptr, net && !net->get_wire_list()->get_wire_list().empty()};
  }
  dmInst->reset();

  auto connected = eccdb::Database::open({.input = eccdb::LefDefInput{{tech, cells}, connected_def}});
  const nlohmann::json connected_options{{"operation", "flatten_def"}, {"hierarchy", connected_hierarchy},
      {"pg_connect", pg}, {"temp_directory_path", (_work / "native-connected").string()}};
  ecc::scripting::runTool(connected, "mj", {}, connected_options.dump());
  const eccdb::PhysicalDesignService layout(connected.context());
  for (const auto& [name, expected_state] : expected_connectivity) {
    const auto net = name.starts_with("top_") ? layout.findRegularNet(name) : layout.findSpecialNet(name);
    bool routed = false;
    if (net) layout.forEachNetWire(net, [&](auto, const auto&) { routed = true; });
    EXPECT_EQ((NetState{static_cast<bool>(net), routed}), expected_state) << name;
  }
}

TEST_F(MjDesignToolsDifferentialTest, NativeCutMatchesLegacyRetainedObjects)
{
  const fs::path data = IMJ_DESIGN_TOOLS_FIXTURES;
  const auto tech = data / "tech.lef";
  const auto cells = data / "cell.lef";
  const auto def = data / "design.def.in";
  const std::string rect = "2.5 2.5 12 12";
  ASSERT_TRUE(dmInst->readLef(std::vector<std::string>{tech.string()}, true));
  ASSERT_TRUE(dmInst->readLef(std::vector<std::string>{cells.string()}));
  ASSERT_TRUE(dmInst->readDef(def.string()));
  MJI.initMJ({{"-temp_directory_path", (_work / "legacy").string()}});
  MJI.cutDEF({{"-rect", rect}});
  MJI.destroyMJ();
  std::set<std::string> legacy_instances, legacy_ports, legacy_nets;
  for (auto* item : dmInst->get_idb_design()->get_instance_list()->get_instance_list()) legacy_instances.insert(item->get_name());
  for (auto* item : dmInst->get_idb_design()->get_io_pin_list()->get_pin_list()) legacy_ports.insert(item->get_pin_name());
  for (auto* item : dmInst->get_idb_design()->get_net_list()->get_net_list()) legacy_nets.insert(item->get_net_name());
  const auto design_name = dmInst->get_idb_design()->get_design_name();
  auto* bounds = dmInst->get_idb_layout()->get_die()->get_bounding_box();
  const eccdb::Rect die{bounds->get_low_x(), bounds->get_low_y(), bounds->get_high_x(), bounds->get_high_y()};
  dmInst->reset();

  auto database = eccdb::Database::open({.input = eccdb::LefDefInput{{tech, cells}, def}});
  const nlohmann::json options{{"operation", "cut_def"}, {"rect", rect},
      {"temp_directory_path", (_work / "native").string()}};
  ecc::scripting::runTool(database, "mj", {}, options.dump());
  const eccdb::PhysicalDesignService native(database.context());
  std::set<std::string> instances, ports, nets;
  native.forEachInstance([&](auto, const auto& value, auto) { instances.insert(value.name); });
  native.forEachBlockTerm([&](auto, const auto& value) { ports.insert(value.name); });
  native.forEachRegularNet([&](auto, const auto& value) { nets.insert(value.name); });
  EXPECT_EQ(native.designInfo().name, design_name);
  EXPECT_EQ(native.dieBounds(), die);
  EXPECT_EQ(instances, legacy_instances);
  EXPECT_EQ(ports, legacy_ports);
  EXPECT_EQ(nets, legacy_nets);
  database.writeDef(_work / "native-cut.def");
  auto reopened = eccdb::Database::open({.input = eccdb::LefDefInput{{tech, cells}, _work / "native-cut.def"}});
  EXPECT_EQ(eccdb::PhysicalDesignService(reopened.context()).dieBounds(), die);
}

TEST_F(MjDesignToolsDifferentialTest, NativeAntennaRepairMatchesLegacyViolationCounts)
{
  const fs::path data = IMJ_NATIVE_FIXTURES;
  const auto tech = data / "repair_tech.lef";
  const auto cells = data / "repair_cells.lef";
  const auto def = data / "repair.def.in";
  ASSERT_TRUE(dmInst->readLef(std::vector<std::string>{tech.string()}, true));
  ASSERT_TRUE(dmInst->readLef(std::vector<std::string>{cells.string()}));
  ASSERT_TRUE(dmInst->readDef(def.string()));
  MJI.initMJ({{"-temp_directory_path", (_work / "legacy").string()}});
  const auto baseline = imj::checkAntennaIdb({}, _work / "legacy-check.json");
  const auto legacy_path = _work / "legacy-repair.json";
  ASSERT_TRUE(MJI.repairAntenna({{"-diode", std::string("ANTENNA_DIODE")}, {"-step_json", legacy_path.string()}}));
  MJI.destroyMJ();
  dmInst->reset();

  auto database = eccdb::Database::open({.input = eccdb::LefDefInput{{tech, cells}, def}});
  eccdb::adapters::bindMjSource(MJI, &database.context());
  MJI.initMJ({{"-temp_directory_path", (_work / "native-check").string()}});
  MJI.checkAntenna({});
  const auto actual = MJI.lastAntennaSummary();
  MJI.destroyMJ();
  eccdb::adapters::bindMjSource(MJI, nullptr);
  EXPECT_GT(baseline.violation_count, 0u);
  EXPECT_EQ(actual.violation_count, baseline.violation_count);
  EXPECT_EQ(actual.violations, baseline.violations);

  const auto native_path = _work / "native-repair.json";
  const nlohmann::json options{{"operation", "repair_antenna"}, {"diode", "ANTENNA_DIODE"}, {"step_json", native_path.string()},
      {"temp_directory_path", (_work / "native").string()}};
  ecc::scripting::runTool(database, "mj", {}, options.dump());
  const auto legacy = nlohmann::json::parse(std::ifstream(legacy_path)).at("antenna_repair");
  const auto native = nlohmann::json::parse(std::ifstream(native_path)).at("antenna_repair");
  EXPECT_GT(legacy.at("violations_before").get<int>(), 0);
  EXPECT_EQ(legacy.at("violations_after"), 0);
  for (const auto key : {"violations_before", "violations_after", "diodes_inserted", "nets_repaired"}) {
    EXPECT_EQ(native.at(key), legacy.at(key)) << key;
  }
  RecordProperty("violations_before", native.at("violations_before").get<int>());
  RecordProperty("violations_after", native.at("violations_after").get<int>());
  RecordProperty("diodes_inserted", native.at("diodes_inserted").get<int>());
}

}  // namespace
