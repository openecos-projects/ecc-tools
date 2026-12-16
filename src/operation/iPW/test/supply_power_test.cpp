// SPDX-License-Identifier: MulanPSL-2.0
#include <gtest/gtest.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>

#include "DataManager.hpp"
#include "DelayCalculator.hpp"
#include "Lib.hh"
#include "LibParserCpp.hh"
#include "LibertySupplies.hpp"
#include "Logger.hpp"
#include "PowerAnalyzer.hpp"
#include "PowerReporter.hpp"
#include "PWInterface.hpp"
#include "SupplyPower.hpp"
#include "Utility.hpp"

namespace {

class SupplyPowerTest : public testing::Test
{
 protected:
  std::filesystem::path directory;
  std::unique_ptr<idb::LibLibrary> library;

  void SetUp() override
  {
    char pattern[] = "/tmp/ipw-supply-XXXXXX";
    directory = mkdtemp(pattern);
    const auto path = directory / "supply.lib";
    std::ofstream(path) << R"(library(test) {
      time_unit : "1ns"; capacitive_load_unit(1, pf);
      voltage_unit : "1V"; leakage_power_unit : "1mW"; nom_voltage : 3.3;
      voltage_map(CORE, 1.2); voltage_map(IO, 3.3); voltage_map(GND, 0);
      cell(PAD) {
        area : 1;
        pg_pin(VC) { pg_type : primary_power; voltage_name : CORE; }
        pg_pin(VI) { pg_type : primary_power; voltage_name : IO; }
        pg_pin(GC) { pg_type : primary_ground; voltage_name : GND; }
        pg_pin(GI) { pg_type : primary_ground; voltage_name : GND; }
        pin(C) { direction : input; related_power_pin : VC; related_ground_pin : GC; }
        pin(PAD) { direction : input; related_power_pin : VI; related_ground_pin : GI; }
        leakage_power() { related_pg_pin : VC; value : 3.0; }
        leakage_power() { related_pg_pin : VI; value : 7.0; }
      }
    })";
    idb::LibertyReader reader(path.c_str());
    ASSERT_TRUE(reader.readLib());
    ASSERT_TRUE(reader.linkLib());
    library = reader.takeLib();
    ipw::DataManager::initInst();
    ipw::PowerAnalyzer::initInst();
    ipw::PowerReporter::initInst();
    ipw::Utility::initInst();
  }

  void TearDown() override
  {
    ipw::PowerReporter::destroyInst();
    ipw::PowerAnalyzer::destroyInst();
    ipw::DataManager::destroyInst();
    ipw::Utility::destroyInst();
    std::filesystem::remove_all(directory);
  }
};

TEST_F(SupplyPowerTest, LibertyRailsDriveVoltageAndPerRailLeakageExport)
{
  auto* raw = library->findCell("PAD");
  ASSERT_NE(raw, nullptr);
  ASSERT_EQ(raw->get_cell_ports().size(), 2U);  // PG pins never enter signal topology.
  ipw::TimingCell cell;
  ipw::wrapLibertySupplies(cell, *raw);
  EXPECT_DOUBLE_EQ(cell.get_power_supplies().at("VC").voltage, 1.2);
  EXPECT_EQ(cell.get_power_supplies().at("VI").ground_pin, "GI");
  cell.get_port_map()["C"].set_related_power_pin("VC");
  EXPECT_EQ(ipw::resolvePowerSupply(cell, "", "C"), "VC");
  EXPECT_DOUBLE_EQ(ipw::supplyVoltage(cell, "VC"), 1.2);
  EXPECT_THROW(ipw::resolvePowerSupply(cell, "", "unknown"), std::runtime_error);

  PWI.wrapTimingCell(raw);
  auto& database = PWDM.getDatabase();
  auto& instance = database.get_instance_map()["io"];
  instance.set_instance_name("io");
  instance.set_cell_name("PAD");
  database.resizePowerWorkspace(database.get_workspace());
  PWPA.analyze();
  auto& result = database.get_instance_power_list().at(0);
  ASSERT_EQ(result.get_supply_power().size(), 2U);
  EXPECT_DOUBLE_EQ(result.get_supply_power().at("VC").power.get_leakage_power(), 0.003);
  EXPECT_DOUBLE_EQ(result.get_supply_power().at("VI").power.get_leakage_power(), 0.007);
  EXPECT_DOUBLE_EQ(result.get_power_value().get_total_power(), 0.01);
  PWDM.getConfig().pr_temp_directory_path = directory.string() + "/";
  PWPR.report();
  std::ifstream input(directory / "instance_power.tsv");
  std::string line;
  std::getline(input, line);
  EXPECT_EQ(line, "# iEMIR_INSTANCE_POWER_V2");
  std::getline(input, line);
  EXPECT_TRUE(line.ends_with("\tpower_pin\tground_pin"));
  double sum = 0.0;
  std::set<std::string> rails;
  while (std::getline(input, line)) {
    std::istringstream row(line);
    std::string name, pin, ground;
    double voltage, internal, switching, leakage, total, current;
    ASSERT_TRUE(
        static_cast<bool>(
            row >> name >> voltage >> internal >> switching >> leakage >> total >> current >> pin >> ground
        )
    );
    EXPECT_NEAR(voltage * current, total, 1E-15);
    sum += total;
    rails.insert(pin + "/" + ground);
  }
  EXPECT_EQ(rails, (std::set<std::string>{"VC/GC", "VI/GI"}));
  EXPECT_DOUBLE_EQ(sum, result.get_power_value().get_total_power());
}

TEST_F(SupplyPowerTest, PeakExportWritesPerRailPeaksWithExplicitReturns)
{
  auto* raw = library->findCell("PAD");
  ASSERT_NE(raw, nullptr);
  ipw::TimingCell cell;
  ipw::wrapLibertySupplies(cell, *raw);
  PWI.wrapTimingCell(raw);
  auto& database = PWDM.getDatabase();
  auto& instance = database.get_instance_map()["io"];
  instance.set_instance_name("io");
  instance.set_cell_name("PAD");
  database.resizePowerWorkspace(database.get_workspace());
  PWPA.analyze();
  ASSERT_EQ(database.get_instance_power_list().at(0).get_supply_power().size(), 2U);
  PWDM.getConfig().pr_temp_directory_path = directory.string() + "/";

  // 每轨峰值与实例总峰值取自不同窗口；导出必须用每轨值而不是总值摊分。
  auto& peak_summary = database.get_peak_power_summary();
  peak_summary.set_is_enabled(true);
  auto& instance_peak = peak_summary.getOrCreateInstancePeakValue(0);
  ipw::PowerValue aggregate;
  aggregate.add_leakage_power(0.02);
  instance_peak.update(aggregate, 0.0, 1.0, 0);
  ipw::PowerValue core_peak;
  core_peak.add_leakage_power(0.001);
  instance_peak.getOrCreateRailPeakValue("VC").update(core_peak, 0.0, 1.0, 0);
  ipw::PowerValue io_peak;
  io_peak.add_leakage_power(0.009);
  instance_peak.getOrCreateRailPeakValue("VI").update(io_peak, 1.0, 2.0, 1);

  PWPR.report();
  std::ifstream input(directory / "instance_power.tsv");
  std::string line;
  std::getline(input, line);
  EXPECT_EQ(line, "# iEMIR_INSTANCE_POWER_V3");
  std::getline(input, line);
  EXPECT_TRUE(line.ends_with("\tpower_pin\tground_pin"));
  std::map<std::string, std::array<double, 2>> rows;  // pin -> {voltage, total}
  std::map<std::string, std::string> grounds;
  double sum = 0.0;
  while (std::getline(input, line)) {
    std::istringstream row(line);
    std::string name, pin, ground;
    double voltage, internal, switching, leakage, total, current;
    ASSERT_TRUE(
        static_cast<bool>(
            row >> name >> voltage >> internal >> switching >> leakage >> total >> current >> pin >> ground
        )
    );
    EXPECT_EQ(name, "io");
    EXPECT_NEAR(voltage * current, total, 1E-15);
    rows[pin] = {voltage, total};
    grounds[pin] = ground;
    sum += total;
  }
  EXPECT_EQ(grounds, (std::map<std::string, std::string>{{"VC", "GC"}, {"VI", "GI"}}));
  EXPECT_DOUBLE_EQ(rows["VC"][0], 1.2);
  EXPECT_DOUBLE_EQ(rows["VC"][1], 0.001);
  EXPECT_DOUBLE_EQ(rows["VI"][0], 3.3);
  EXPECT_DOUBLE_EQ(rows["VI"][1], 0.009);
  EXPECT_DOUBLE_EQ(sum, 0.01);  // 每轨峰值之和，不是实例总峰值 0.02。
}

TEST_F(SupplyPowerTest, PeakExportKeepsLegacyShapeWithoutSupplyPins)
{
  auto* raw = library->findCell("PAD");
  ASSERT_NE(raw, nullptr);
  ipw::TimingCell cell;
  ipw::wrapLibertySupplies(cell, *raw);
  PWI.wrapTimingCell(raw);
  auto& database = PWDM.getDatabase();
  auto& instance = database.get_instance_map()["io"];
  instance.set_instance_name("io");
  instance.set_cell_name("PAD");
  database.resizePowerWorkspace(database.get_workspace());
  PWPA.analyze();
  database.get_instance_power_list().at(0).get_supply_power().clear();
  PWDM.getConfig().pr_temp_directory_path = directory.string() + "/";

  auto& peak_summary = database.get_peak_power_summary();
  peak_summary.set_is_enabled(true);
  ipw::PowerValue aggregate;
  aggregate.add_leakage_power(0.02);
  peak_summary.getOrCreateInstancePeakValue(0).update(aggregate, 0.0, 1.0, 0);

  PWPR.report();
  std::ifstream input(directory / "instance_power.tsv");
  std::string line;
  std::getline(input, line);
  EXPECT_EQ(line, "# iEMIR_INSTANCE_POWER_V1");
  std::getline(input, line);
  EXPECT_FALSE(line.ends_with("\tpower_pin\tground_pin"));
  std::getline(input, line);
  std::istringstream row(line);
  std::string name;
  double voltage, internal, switching, leakage, total, current;
  ASSERT_TRUE(static_cast<bool>(row >> name >> voltage >> internal >> switching >> leakage >> total >> current));
  EXPECT_EQ(name, "io");
  EXPECT_DOUBLE_EQ(total, 0.02);
  EXPECT_NEAR(voltage * current, total, 1E-15);
}

TEST(PeakPowerSummarySemantics, ResetClearsStalePeaksAndMergeCombinesRails)
{
  ipw::PeakPowerSummary summary;
  summary.resizeInstancePeakValueList(1);
  ipw::PowerValue high;
  high.add_leakage_power(0.5);
  auto& first = summary.getOrCreateInstancePeakValue(0);
  first.update(high, 0.0, 1.0, 0);
  ipw::PowerValue rail_high;
  rail_high.add_leakage_power(0.4);
  first.getOrCreateRailPeakValue("VC").update(rail_high, 0.0, 1.0, 0);

  summary.reset();
  EXPECT_EQ(summary.findInstancePeakValue(0), nullptr);
  ipw::PowerValue low;
  low.add_leakage_power(0.1);
  auto& second = summary.getOrCreateInstancePeakValue(0);
  second.update(low, 1.0, 2.0, 1);
  // 复位后 update 只与本轮值竞争；若残留 0.5，这里仍是 0.5。
  EXPECT_DOUBLE_EQ(second.get_power(), 0.1);
  EXPECT_EQ(second.findRailPeakValue("VC"), nullptr);

  ipw::PeakPowerSummary worker;
  worker.resizeInstancePeakValueList(1);
  auto& worker_peak = worker.getOrCreateInstancePeakValue(0);
  ipw::PowerValue core_peak;
  core_peak.add_leakage_power(0.02);
  worker_peak.getOrCreateRailPeakValue("VC").update(core_peak, 2.0, 3.0, 2);
  ipw::PowerValue io_peak;
  io_peak.add_leakage_power(0.03);
  worker_peak.getOrCreateRailPeakValue("VI").update(io_peak, 3.0, 4.0, 3);
  summary.mergeInstancePeakValues(worker);
  auto* merged = summary.findInstancePeakValue(0);
  ASSERT_NE(merged, nullptr);
  // 各轨独立合并：每轨保留自己的峰值窗口。
  ASSERT_NE(merged->findRailPeakValue("VC"), nullptr);
  ASSERT_NE(merged->findRailPeakValue("VI"), nullptr);
  EXPECT_DOUBLE_EQ(merged->findRailPeakValue("VC")->get_power(), 0.02);
  EXPECT_DOUBLE_EQ(merged->findRailPeakValue("VI")->get_power(), 0.03);
  EXPECT_EQ(merged->findRailPeakValue("VI")->get_window_index(), 3U);
}

TEST_F(SupplyPowerTest, InvalidGeometryDestinationPreservesDisplays)
{
  auto& config = PWDM.getConfig();
  config.pr_temp_directory_path = directory.string() + "/";
  const auto destination = directory / "geometry";
  std::filesystem::create_directory(destination);
  const auto unrelated = destination / "keep.txt";
  std::ofstream(unrelated) << "unrelated";
  const auto display = directory / "power-instances.gdisplay";
  std::ofstream(display) << "previous generation";
  config.replay_geometry_directory = destination.string();
  PWPR.report();
  std::ifstream input(display);
  std::string contents;
  std::getline(input, contents);
  EXPECT_EQ(contents, "previous generation");
  EXPECT_TRUE(std::filesystem::exists(unrelated));
  EXPECT_FALSE(std::filesystem::exists(directory / "total-power.gdisplay"));
  EXPECT_FALSE(std::filesystem::exists(directory / "geometry.tmp"));

  std::filesystem::remove(unrelated);
  PWPR.report();
  EXPECT_TRUE(std::filesystem::exists(destination / "metadata.json"));
  EXPECT_TRUE(std::filesystem::exists(directory / "total-power.gdisplay"));
}

TEST_F(SupplyPowerTest, RejectMissingVoltageAndPreserveUnknownGround)
{
  auto* raw = library->findCell("PAD");
  ipw::TimingCell cell;
  library->get_voltage_map().erase("CORE");
  EXPECT_THROW(ipw::wrapLibertySupplies(cell, *raw), std::runtime_error);
  library->get_voltage_map()["CORE"] = 1.2;
  raw->get_cell_ports().front()->set_related_ground_pin("");
  ipw::wrapLibertySupplies(cell, *raw);
  EXPECT_TRUE(cell.get_power_supplies().at("VC").ground_pin.empty());
}

TEST_F(SupplyPowerTest, VoltageUnitsAndPortMetadataSurviveMovesAndBusInheritance)
{
  library->set_voltage_unit_name("1mV");
  library->get_voltage_map()["CORE"] = 1200;
  library->get_voltage_map()["IO"] = 3300;
  ipw::TimingCell cell;
  ipw::wrapLibertySupplies(cell, *library->findCell("PAD"));
  EXPECT_DOUBLE_EQ(cell.get_power_supplies().at("VC").voltage, 1.2);
  idb::LibPort bus("B"), bit("B[0]");
  bus.set_related_power_pin("VC");
  bus.set_related_ground_pin("GC");
  bit.inheritBusAttributes(bus);
  idb::LibPort moved(std::move(bit));
  EXPECT_EQ(moved.get_related_power_pin(), "VC");
  EXPECT_EQ(moved.get_related_ground_pin(), "GC");
  idb::LibLibrary legacy("legacy");
  legacy.set_nom_voltage(1.0);
  idb::LibCell legacy_cell("gate", &legacy);
  ipw::TimingCell single;
  ipw::wrapLibertySupplies(single, legacy_cell);
  EXPECT_TRUE(single.get_power_supplies().empty());
  EXPECT_DOUBLE_EQ(ipw::supplyVoltage(single, ipw::resolvePowerSupply(single, "")), 1.0);
}

class GroundPowerTest : public SupplyPowerTest
{
 protected:
  void SetUp() override
  {
    SupplyPowerTest::SetUp();
    ipw::DelayCalculator::initInst();
    ipw::LogicExpression::invalidateThreadBddCache();
  }

  void TearDown() override
  {
    ipw::DelayCalculator::destroyInst();
    SupplyPowerTest::TearDown();
  }

  void loadCell(bool include_ground = true, bool include_bus = false)
  {
    const auto path = directory / "ground.lib";
    std::ofstream output(path);
    output << R"(library(ground_test) {
      time_unit : "1ns"; capacitive_load_unit(1, pf);
      voltage_unit : "1V"; nom_voltage : 1.2;
      voltage_map(CORE, 1.2); voltage_map(IO, 3.3); voltage_map(GND, 0);
      type(bus2) { base_type : array; data_type : bit; bit_width : 2; bit_from : 1; bit_to : 0; downto : true; }
      cell(REG) {
        pg_pin(VDD) { pg_type : primary_power; voltage_name : CORE; }
        pg_pin(VDDIO) { pg_type : primary_power; voltage_name : IO; }
        pg_pin(VSS) { pg_type : primary_ground; voltage_name : GND; }
        pg_pin(VSSIO) { pg_type : primary_ground; voltage_name : GND; }
        ff(IQ, IQN) { clocked_on : "CK"; next_state : "D"; }
        pin(D) { direction : input; related_power_pin : VDD; related_ground_pin : VSS; }
        leakage_power() { related_pg_pin : VDD; value : 3; }
        leakage_power() { related_pg_pin : VDDIO; value : 7; }
    )";
    if (include_ground) {
      output << R"(
        leakage_power() { related_pg_pin : VSS; value : 13; }
        leakage_power() { related_pg_pin : VSSIO; value : 17; }
      )";
    }
    auto write_pin
        = [&](const std::string& name, const std::string& power, const std::string& ground, double rise, double fall) {
            output << "pin(" << name << ") { direction : " << (name == "Q" ? "output" : "input") << ";\n"
                   << "related_power_pin : " << power << "; related_ground_pin : " << ground << ";\n";
            if (name == "CK")
              output << "clock : true;\n";
            if (name == "Q")
              output << "function : IQ;\n";
            for (const auto& rail : {power, ground}) {
              if (rail == ground && !include_ground)
                continue;
              output << "internal_power() { related_pg_pin : " << rail << ";\n";
              if (name == "Q")
                output << "related_pin : CK;\n";
              // Different ground values expose accidental addition or substitution.
              const double scale = rail == ground ? 3.0 : 1.0;
              output << "rise_power(scalar) { values(\"" << rise * scale << "\"); }\n"
                     << "fall_power(scalar) { values(\"" << fall * scale << "\"); } }\n";
            }
            output << "}\n";
          };
    write_pin("CK", "VDD", "VSS", 2, 4);
    write_pin("Q", "VDD", "VSS", 6, 8);
    write_pin("PAD", "VDDIO", "VSSIO", 10, 12);
    if (include_bus) {
      output << "bus(B) { bus_type : bus2;\n";
      write_pin("B[0]", "VDD", "VSS", 2, 4);
      write_pin("B[1]", "VDD", "VSS", 2, 4);
      output << "}\n";
    }
    output << "} }\n";
    output.close();
    idb::LibertyReader reader(path.c_str());
    ASSERT_TRUE(reader.readLib());
    ASSERT_TRUE(reader.linkLib());
    library = reader.takeLib();
    ASSERT_NE(rawCell(), nullptr);
  }

  idb::LibCell* rawCell() { return library->findCell("REG"); }
  auto& clockTables() { return rawCell()->get_cell_port_or_port_bus("CK")->get_internal_powers(); }

  void zeroClockTables(const std::string& rail)
  {
    for (auto& power : clockTables()) {
      if (power->get_related_pg_port() != rail)
        continue;
      for (int edge = 0; edge < 2; ++edge) {
        auto* table = power->get_power_table_model()->getTable(edge);
        for (auto& value : table->get_table_values()) {
          value = std::make_unique<idb::LibFloatValue>(0.0);
        }
      }
    }
  }

  void analyzeCell()
  {
    PWI.wrapTimingCell(rawCell());
    auto& database = PWDM.getDatabase();
    auto& instance = database.get_instance_map()["u"];
    instance.set_instance_name("u");
    instance.set_cell_name("REG");
    auto& cell = database.get_timing_library().get_cell_map().at("REG");
    for (auto& [name, port] : cell.get_port_map()) {
      auto& pin = database.get_pin_map()["u:" + name];
      pin.set_instance_name("u");
      pin.set_pin_name(name);
      pin.set_direction(port.get_is_output() ? ipw::PinDirection::kOutput : ipw::PinDirection::kInput);
      instance.get_pin_name_list().push_back("u:" + name);
    }
    PWI.wrapPowerIndex();
    database.get_timing_point_map()["u:CK"].set_is_clock_point(true);
    for (auto& [name, pin] : database.get_pin_map()) {
      auto& activity = database.getOrCreatePowerActivity(pin.get_index());
      activity.set_is_valid(true);
      activity.set_transition_density(name == "u:Q" ? 0.1 : 0.2);
      activity.set_static_probability(0.5);
    }
    PWPA.analyze();
  }

  void expectSupplyPower(double extra_bus_power = 0.0)
  {
    auto& database = PWDM.getDatabase();
    auto& result = database.get_instance_power_list().at(0);
    ASSERT_EQ(result.get_supply_power().size(), 2U);
    EXPECT_NEAR(result.get_power_value().get_internal_power(), 0.0035 + extra_bus_power, 1E-12);
    EXPECT_NEAR(result.get_power_value().get_leakage_power(), 0.010, 1E-12);
    EXPECT_NEAR(result.get_power_value().get_total_power(), 0.0135 + extra_bus_power, 1E-12);
    EXPECT_NEAR(result.get_supply_power().at("VDD").power.get_total_power(), 0.0043 + extra_bus_power, 1E-12);
    EXPECT_NEAR(result.get_supply_power().at("VDDIO").power.get_total_power(), 0.0092, 1E-12);
    EXPECT_EQ(result.get_supply_power().at("VDD").supply.ground_pin, "VSS");
    EXPECT_EQ(result.get_supply_power().at("VDDIO").supply.ground_pin, "VSSIO");
    EXPECT_DOUBLE_EQ(result.get_supply_power().at("VDDIO").supply.voltage, 3.3);
    EXPECT_NEAR(
        database.get_power_summary().get_group_power_map().at(ipw::PowerGroupType::kClockNetwork).get_internal_power(),
        0.0006,
        1E-12
    );
  }
};

TEST_F(GroundPowerTest, PowerSideTablesEstablishExpectedAccounting)
{
  loadCell(false);
  ASSERT_NO_THROW(analyzeCell());
  expectSupplyPower();
}

TEST_F(GroundPowerTest, MirroredGroundTablesDoNotChangePowerOrClockGroups)
{
  loadCell();
  ASSERT_NO_THROW(analyzeCell());
  expectSupplyPower();
}

TEST_F(GroundPowerTest, ZeroGroundLeakageDoesNotInheritSupplyLeakage)
{
  loadCell();
  for (auto& leakage : rawCell()->get_leakage_power_list()) {
    if (std::string(leakage->get_related_pg_port()).starts_with("VSS"))
      leakage->set_value(0);
  }
  ASSERT_NO_THROW(analyzeCell());
  expectSupplyPower();
}

TEST_F(GroundPowerTest, BusGroundTablesUseTheSameAccounting)
{
  loadCell(true, true);
  ASSERT_NO_THROW(analyzeCell());
  expectSupplyPower(0.0012);
}

TEST_F(GroundPowerTest, RejectGroundOnlyInternalPower)
{
  loadCell();
  std::erase_if(clockTables(), [](const auto& table) { return table->get_related_pg_port() == "VDD"; });
  EXPECT_THROW(PWI.wrapTimingCell(rawCell()), std::runtime_error);
}

TEST_F(GroundPowerTest, ZeroGroundOnlyInternalPowerIsIgnored)
{
  loadCell();
  zeroClockTables("VSS");
  std::erase_if(clockTables(), [](const auto& table) { return table->get_related_pg_port() == "VDD"; });
  ASSERT_NO_THROW(analyzeCell());
  const auto& power = PWDM.getDatabase().get_instance_power_list().at(0).get_power_value();
  EXPECT_NEAR(power.get_internal_power(), 0.0029, 1E-12);
  EXPECT_NEAR(power.get_total_power(), 0.0129, 1E-12);
}

TEST_F(GroundPowerTest, RejectGroundTablesWithDifferentConditions)
{
  loadCell();
  clockTables().back()->set_when("D");
  EXPECT_THROW(PWI.wrapTimingCell(rawCell()), std::runtime_error);
}

TEST_F(GroundPowerTest, AnotherReturnRailCannotCoverGroundPower)
{
  loadCell();
  clockTables().front()->set_related_pg_port("VDDIO");
  EXPECT_THROW(PWI.wrapTimingCell(rawCell()), std::runtime_error);
}

TEST_F(GroundPowerTest, RejectGroundOnlyLeakagePower)
{
  loadCell();
  std::erase_if(rawCell()->get_leakage_power_list(), [](const auto& table) {
    return std::string(table->get_related_pg_port()) == "VDD";
  });
  EXPECT_THROW(PWI.wrapTimingCell(rawCell()), std::runtime_error);
}

TEST_F(GroundPowerTest, RejectUnknownInternalPowerRail)
{
  loadCell(false);
  clockTables().front()->set_related_pg_port("UNKNOWN");
  EXPECT_THROW(analyzeCell(), std::runtime_error);
}

TEST_F(GroundPowerTest, RejectUnknownLeakageRail)
{
  loadCell(false);
  rawCell()->get_leakage_power_list().front()->set_related_pg_port("UNKNOWN");
  EXPECT_THROW(analyzeCell(), std::runtime_error);
}

TEST_F(GroundPowerTest, ZeroLeakageDoesNotHideUnknownRail)
{
  loadCell(false);
  auto& table = rawCell()->get_leakage_power_list().front();
  table->set_related_pg_port("UNKNOWN");
  table->set_value(0.0);
  EXPECT_THROW(analyzeCell(), std::runtime_error);
}

TEST_F(GroundPowerTest, ZeroInternalPowerDoesNotHideUnknownRail)
{
  loadCell(false);
  zeroClockTables("VDD");
  clockTables().front()->set_related_pg_port("UNKNOWN");
  EXPECT_THROW(analyzeCell(), std::runtime_error);
}

TEST_F(GroundPowerTest, ZeroPwellBiasTablesAreIgnoredWithoutBreakingSingleGroundReturn)
{
  const auto path = directory / "well_bias.lib";
  std::ofstream(path) << R"(library(well_bias_test) {
    time_unit : "1ns"; capacitive_load_unit(1, pf);
    voltage_unit : "1V"; leakage_power_unit : "1mW"; nom_voltage : 1.2;
    voltage_map(VDD, 1.2); voltage_map(VNW, 1.2); voltage_map(VPW, 0); voltage_map(VSS, 0);
    cell(INV) {
      area : 1;
      pg_pin(VDD) { pg_type : primary_power; voltage_name : VDD; }
      pg_pin(VNW) { pg_type : nwell; voltage_name : VNW; }
      pg_pin(VPW) { pg_type : pwell; voltage_name : VPW; }
      pg_pin(VSS) { pg_type : primary_ground; voltage_name : VSS; }
      leakage_power() { related_pg_pin : VDD; value : 3.0; }
      leakage_power() { related_pg_pin : VNW; value : 1.0; }
      leakage_power() { related_pg_pin : VPW; value : 0.0; }
      pin(A) {
        direction : input;
        related_power_pin : VDD;
        related_ground_pin : VSS;
        internal_power() {
          related_pg_pin : VDD;
          rise_power(scalar) { values("2.0"); }
          fall_power(scalar) { values("2.0"); }
        }
        internal_power() {
          related_pg_pin : VPW;
          rise_power(scalar) { values("0.0"); }
          fall_power(scalar) { values("0.0"); }
        }
      }
      pin(Y) { direction : output; function : "!A"; related_power_pin : VDD; related_ground_pin : VSS; }
    }
  })";
  idb::LibertyReader reader(path.c_str());
  ASSERT_TRUE(reader.readLib());
  ASSERT_TRUE(reader.linkLib());
  library = reader.takeLib();
  auto* raw = library->findCell("INV");
  ASSERT_NE(raw, nullptr);

  ipw::TimingCell wrapped;
  ASSERT_NO_THROW(ipw::wrapLibertySupplies(wrapped, *raw));
  EXPECT_EQ(wrapped.get_power_supplies().at("VDD").ground_pin, "VSS");
  EXPECT_EQ(wrapped.get_power_supplies().at("VNW").ground_pin, "VSS");
  EXPECT_TRUE(wrapped.get_ground_pins().contains("VPW"));

  ASSERT_NO_THROW(PWI.wrapTimingCell(raw));
  auto& database = PWDM.getDatabase();
  auto& instance = database.get_instance_map()["u0"];
  instance.set_instance_name("u0");
  instance.set_cell_name("INV");
  database.resizePowerWorkspace(database.get_workspace());
  PWPA.analyze();
  auto& result = database.get_instance_power_list().at(0);
  EXPECT_NEAR(result.get_supply_power().at("VDD").power.get_leakage_power(), 0.003, 1E-12);
  EXPECT_NEAR(result.get_supply_power().at("VNW").power.get_leakage_power(), 0.001, 1E-12);
  EXPECT_NEAR(result.get_power_value().get_leakage_power(), 0.004, 1E-12);
}

TEST_F(GroundPowerTest, RejectNonzeroUnmatchedPwellLeakage)
{
  const auto path = directory / "nonzero_pwell.lib";
  std::ofstream(path) << R"(library(nonzero_pwell_test) {
    time_unit : "1ns"; capacitive_load_unit(1, pf);
    voltage_unit : "1V"; leakage_power_unit : "1mW"; nom_voltage : 1.2;
    voltage_map(VDD, 1.2); voltage_map(VPW, 0); voltage_map(VSS, 0);
    cell(INV) {
      area : 1;
      pg_pin(VDD) { pg_type : primary_power; voltage_name : VDD; }
      pg_pin(VPW) { pg_type : pwell; voltage_name : VPW; }
      pg_pin(VSS) { pg_type : primary_ground; voltage_name : VSS; }
      leakage_power() { related_pg_pin : VDD; value : 3.0; }
      leakage_power() { related_pg_pin : VPW; value : 0.5; }
      pin(A) { direction : input; related_power_pin : VDD; related_ground_pin : VSS; }
      pin(Y) { direction : output; function : "!A"; related_power_pin : VDD; related_ground_pin : VSS; }
    }
  })";
  idb::LibertyReader reader(path.c_str());
  ASSERT_TRUE(reader.readLib());
  ASSERT_TRUE(reader.linkLib());
  library = reader.takeLib();
  auto* raw = library->findCell("INV");
  ASSERT_NE(raw, nullptr);
  EXPECT_THROW(PWI.wrapTimingCell(raw), std::runtime_error);
}

}  // namespace

int main(int argc, char** argv)
{
  ipw::Logger::initInst();
  testing::InitGoogleTest(&argc, argv);
  const int status = RUN_ALL_TESTS();
  ipw::PWInterface::destroyInst();
  ipw::Logger::destroyInst();
  return status;
}
