// SPDX-License-Identifier: MulanPSL-2.0
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "DataManager.hpp"
#include "DelayCalculator.hpp"
#include "InstancePowerReader.hpp"
#include "Lib.hh"
#include "LibParserCpp.hh"
#include "LibertySupplies.hpp"
#include "Logger.hpp"
#include "PowerAnalyzer.hpp"
#include "PowerDatasetWriter.hpp"
#include "PowerPropagator.hpp"
#include "PowerReporter.hpp"
#include "PWInterface.hpp"
#include "SupplyPower.hpp"
#include "Utility.hpp"
#include "idm.h"

namespace {

class SupplyPowerTest : public testing::Test
{
 protected:
  std::filesystem::path directory;
  std::unique_ptr<idb::LibLibrary> library;

  void SetUp() override
  {
    setUpWithLibrary(R"(library(test) {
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
    })");
  }

  void setUpWithLibrary(std::string_view contents)
  {
    char pattern[] = "/tmp/ipw-supply-XXXXXX";
    directory = mkdtemp(pattern);
    const auto path = directory / "supply.lib";
    std::ofstream(path) << contents;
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
  const auto dataset = ipw::PowerDatasetWriter(directory).publishAverage(0.0, 0.0);
  const auto windows = iemir::InstancePowerReader::readWindowIndex(dataset.path.string());
  ASSERT_EQ(windows.size(), 1U);
  EXPECT_EQ(windows[0].mode, ecc::PowerMode::kAverage);
  const auto records = iemir::InstancePowerReader::read(dataset.path.string(), windows.front());
  double sum = 0.0;
  std::set<std::string> rails;
  for (const auto& row : records) {
    EXPECT_NEAR(row.voltage * row.averageCurrent(), row.totalPower(), 1E-15);
    sum += row.totalPower();
    rails.insert(row.power_pin + "/" + row.ground_pin);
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

class PeakSupplyTest : public SupplyPowerTest
{
 protected:
  std::string previous_vcd_path;

  void SetUp() override
  {
    setUpWithLibrary(R"(library(peak) {
      time_unit : "1ns"; capacitive_load_unit(1, pf);
      voltage_unit : "1V"; leakage_power_unit : "1mW"; nom_voltage : 3.3;
      voltage_map(CORE, 1.2); voltage_map(IO, 3.3); voltage_map(GND, 0);
      cell(PAD) {
        pg_pin(VC) { pg_type : primary_power; voltage_name : CORE; }
        pg_pin(VI) { pg_type : primary_power; voltage_name : IO; }
        pg_pin(GC) { pg_type : primary_ground; voltage_name : GND; }
        pg_pin(GI) { pg_type : primary_ground; voltage_name : GND; }
        pin(A) { direction : input; related_power_pin : VC; related_ground_pin : GC;
          internal_power() { related_pg_pin : VC;
            rise_power(scalar) { values("-15.0"); }
            fall_power(scalar) { values("-15.0"); }
          }
        }
        leakage_power() { related_pg_pin : VC; when : "A"; value : 5.0; }
        leakage_power() { related_pg_pin : VC; when : "!A"; value : 2.0; }
        pin(B) { direction : input; related_power_pin : VI; related_ground_pin : GI;
          internal_power() { related_pg_pin : VI;
            rise_power(scalar) { values("10.0"); }
            fall_power(scalar) { values("10.0"); }
          }
        }
        leakage_power() { related_pg_pin : VI; value : 1.0; }
      }
      cell(SINGLE) {
        pg_pin(VC) { pg_type : primary_power; voltage_name : CORE; }
        pg_pin(GC) { pg_type : primary_ground; voltage_name : GND; }
        pg_pin(GI) { pg_type : primary_ground; voltage_name : GND; }
        pin(A) { direction : input; related_power_pin : VC;
          internal_power() { related_pg_pin : VC;
            rise_power(scalar) { values("-10.0"); }
            fall_power(scalar) { values("-10.0"); }
          }
        }
        leakage_power() { related_pg_pin : VC; value : 1.0; }
      }
      cell(MACRO) { cell_leakage_power : 0.5; }
      cell(LEGACY) { pin(A) { direction : input; } cell_leakage_power : 0.5; }
    })");
    ipw::DelayCalculator::initInst();
    ipw::LogicExpression::invalidateThreadBddCache();
    previous_vcd_path = dmInst->get_config().get_vcd_path();
    dmInst->get_config().set_vcd_path((directory / "activity.vcd").string());
    PWDM.getConfig().pr_temp_directory_path = directory.string() + "/";
    PWDM.getConfig().include_initial_x_transitions = false;
    auto& database = PWDM.getDatabase();
    database.set_design_name("top");
    database.get_timing_constraint().get_clock_map()["clk"].set_period(10.0);
  }

  void TearDown() override
  {
    dmInst->get_config().set_vcd_path(previous_vcd_path);
    ipw::DelayCalculator::destroyInst();
    SupplyPowerTest::TearDown();
  }

  void addInstance(const std::string& name, const std::string& cell_name)
  {
    auto* raw = library->findCell(cell_name.c_str());
    ASSERT_NE(raw, nullptr);
    PWI.wrapTimingCell(raw);
    auto& database = PWDM.getDatabase();
    auto& instance = database.get_instance_map()[name];
    instance.set_instance_name(name);
    instance.set_cell_name(cell_name);
    auto& cell = database.get_timing_library().get_cell_map().at(cell_name);
    for (const auto& [port, unused] : cell.get_port_map()) {
      const auto pin_name = name + ":" + port;
      auto& pin = database.get_pin_map()[pin_name];
      pin.set_instance_name(name);
      pin.set_pin_name(port);
      pin.set_direction(ipw::PinDirection::kInput);
      pin.set_net_name(port);
      instance.get_pin_name_list().push_back(pin_name);
      database.get_net_map()[port].get_pin_name_list().push_back(pin_name);
    }
  }

  void writeSingleWindow()
  {
    std::ofstream(directory / "activity.vcd") << "$timescale 1ns $end\n$scope module top $end\n$var wire 1 ! A $end\n"
                                                 "$upscope $end\n$enddefinitions $end\n#0\n0!\n#1\n1!\n#9\n0!\n#10\n";
  }

  std::vector<iemir::InstancePowerRecord> readExport(const ecc::PowerDataset& data, std::size_t index = 0)
  {
    const auto windows = iemir::InstancePowerReader::readWindowIndex(data.path.string());
    EXPECT_EQ(windows.size(), data.window_count);
    EXPECT_EQ(windows.at(index).mode, data.mode);
    return iemir::InstancePowerReader::read(data.path.string(), windows.at(index));
  }
};

TEST_F(PeakSupplyTest, PeakStatisticsKeepActualWindowAndReturnOfEachRail)
{
  addInstance("io", "PAD");
  addInstance("macro", "MACRO");
  PWI.wrapPowerIndex();
  std::ofstream(directory / "activity.vcd")
      << "$timescale 1ns $end\n$scope module top $end\n$var wire 1 ! A $end\n$var wire 1 % B $end\n"
         "$upscope $end\n$enddefinitions $end\n#0\n0!\n0%\n#1\n1!\n#9\n0!\n#10\n#12\n1%\n#18\n0%\n#20\n";

  // VC has -3 mW internal and 4.4 mW leakage in window 0. Comparing the raw
  // 1.4 mW with window 1's 2 mW would select the wrong window for current injection.
  for (int threads : {1, 2}) {
    SCOPED_TRACE(threads);
    PWDM.getConfig().thread_number = threads;
    const auto power = PWI.runPW(ecc::PowerMode::kWindowed, 10);
    const auto rows = readExport(power);
    ASSERT_EQ(rows.size(), 3U);
    EXPECT_EQ(rows[0].instance_name, "io");
    EXPECT_EQ(rows[0].power_pin, "VC");
    EXPECT_EQ(rows[0].ground_pin, "GC");
    EXPECT_DOUBLE_EQ(rows[0].voltage, 1.2);
    EXPECT_DOUBLE_EQ(rows[0].internal_power, 0.0);
    EXPECT_NEAR(rows[0].totalPower(), 0.0044, 1E-15);
    EXPECT_NEAR(rows[0].averageCurrent(), 0.0044 / 1.2, 1E-15);
    EXPECT_EQ(rows[1].power_pin, "VI");
    EXPECT_EQ(rows[1].ground_pin, "GI");
    EXPECT_DOUBLE_EQ(rows[1].voltage, 3.3);
    EXPECT_NEAR(rows[1].totalPower(), 0.001, 1E-15);
    EXPECT_EQ(rows[2].instance_name, "macro");
    EXPECT_TRUE(rows[2].power_pin.empty());
    EXPECT_NEAR(rows[2].totalPower(), 0.0005, 1E-15);

    const auto peaks = directory / "power_peaks.tsv";
    std::ifstream stats(peaks);
    std::string line;
    ASSERT_TRUE(std::getline(stats, line));
    ASSERT_TRUE(std::getline(stats, line));
    EXPECT_TRUE(line.starts_with("io\tVC\tGC\t0\t0\t10\t"));
    EXPECT_NEAR(std::stod(line.substr(line.rfind('\t') + 1)), 0.0044, 1E-15);
    ASSERT_TRUE(std::getline(stats, line));
    EXPECT_TRUE(line.starts_with("io\tVI\tGI\t1\t10\t20\t"));
    EXPECT_NEAR(std::stod(line.substr(line.rfind('\t') + 1)), 0.003, 1E-15);
    EXPECT_THROW(iemir::InstancePowerReader::readWindowIndex(peaks.string()), std::runtime_error);

    const auto& summary = PWDM.getDatabase().get_peak_power_summary();
    const auto* io = summary.findInstancePeakValue(0);
    ASSERT_NE(io, nullptr);
    ASSERT_NE(io->findRailPeakValue("VC"), nullptr);
    ASSERT_NE(io->findRailPeakValue("VI"), nullptr);
    EXPECT_EQ(io->findRailPeakValue("VC")->get_window_index(), 0U);
    EXPECT_EQ(io->findRailPeakValue("VI")->get_window_index(), 1U);
    // The design waveform still measures simultaneous, signed power.
    ASSERT_EQ(summary.get_window_list().size(), 2U);
    EXPECT_NEAR(summary.get_window_list()[0].power, 0.0029, 1E-15);
    EXPECT_NEAR(summary.get_total_peak_value().get_power(), 0.0055, 1E-15);
  }
}

TEST_F(PeakSupplyTest, InvalidWindowsPreserveTheLastSuccessfulAnalysis)
{
  addInstance("io", "PAD");
  PWI.wrapPowerIndex();
  writeSingleWindow();
  PWDM.getConfig().thread_number = 2;
  auto& summary = PWDM.getDatabase().get_peak_power_summary();
  const auto average = PWI.runPW();
  EXPECT_THROW(PWI.runPW(ecc::PowerMode::kWindowed, 11), std::invalid_argument);
  EXPECT_FALSE(summary.get_is_enabled());
  EXPECT_EQ(readExport(average).size(), 2U);

  const auto dataset = PWI.runPW(ecc::PowerMode::kWindowed, 10);
  const auto peak = summary.get_total_peak_value().get_power();
  for (double duration : {0.5, 11.0}) {
    EXPECT_THROW(PWI.runPW(ecc::PowerMode::kWindowed, duration), std::invalid_argument);
    EXPECT_TRUE(summary.get_is_enabled());
    EXPECT_EQ(summary.get_window_list().size(), 1U);
    EXPECT_EQ(summary.get_total_peak_value().get_window_index(), 0U);
    EXPECT_EQ(summary.get_total_peak_value().get_power(), peak);
    EXPECT_EQ(readExport(dataset).size(), 2U);
  }
}

TEST_F(PeakSupplyTest, RejectsInvalidVcdTimestampsWithoutPublishingPartialData)
{
  addInstance("gate", "LEGACY");
  PWI.wrapPowerIndex();
  PWDM.getConfig().thread_number = 2;
  for (const auto* timestamps : {"#-1\n0!\n#10\n", "#0\n0!\n#10\n#9\n", "#0\n0!\n#9223372036854775808\n"}) {
    SCOPED_TRACE(timestamps);
    std::ofstream(directory / "activity.vcd") << "$timescale 1ns $end\n$scope module top $end\n$var wire 1 ! A $end\n"
                                                 "$upscope $end\n$enddefinitions $end\n"
                                               << timestamps;
    try {
      PWI.runPW(ecc::PowerMode::kWindowed, 10);
      FAIL() << "Accepted an invalid VCD timestamp";
    } catch (const std::invalid_argument& error) {
      EXPECT_NE(std::string(error.what()).find("timestamp"), std::string::npos);
    }
    EXPECT_FALSE(std::filesystem::exists(directory / "power.tsv"));
  }
}

TEST_F(PeakSupplyTest, FailedReportAndIncompleteWindowsDoNotPublishDatasets)
{
  addInstance("gate", "LEGACY");
  PWI.wrapPowerIndex();
  writeSingleWindow();
  PWDM.getConfig().thread_number = 1;
  const auto dataset = directory / "power.tsv";
  EXPECT_THROW(ipw::PowerDatasetWriter(directory).publishWindows(0), std::invalid_argument);
  EXPECT_THROW(ipw::PowerDatasetWriter(directory).publishWindows(1), std::runtime_error);
  EXPECT_FALSE(std::filesystem::exists(dataset));
  const auto peaks = directory / "power_peaks.tsv";
  std::filesystem::create_directory(peaks);
  EXPECT_THROW(PWI.runPW(ecc::PowerMode::kWindowed, 10), std::runtime_error);
  EXPECT_FALSE(std::filesystem::exists(dataset));
  std::filesystem::remove(peaks);
  EXPECT_EQ(PWI.runPW(ecc::PowerMode::kWindowed, 10).path, dataset);
}

TEST_F(PeakSupplyTest, WindowExportPreservesSimultaneousLoadsAndSkipsPartialTail)
{
  addInstance("io", "PAD");
  addInstance("macro", "MACRO");
  PWI.wrapPowerIndex();
  std::ofstream(directory / "activity.vcd")
      << "$timescale 1ns $end\n$scope module top $end\n$var wire 1 ! A $end\n$var wire 1 % B $end\n"
         "$upscope $end\n$enddefinitions $end\n#0\n0!\n0%\n#1\n1!\n#9\n0!\n#10\n#12\n1%\n#18\n0%\n#20\n#21\n1!\n#22\n";
  EXPECT_THROW(PWI.runPW(ecc::PowerMode::kAverage, 10), std::invalid_argument);
  EXPECT_THROW(PWI.runPW(ecc::PowerMode::kWindowed), std::invalid_argument);
  std::string serial;
  for (int threads : {1, 2}) {
    SCOPED_TRACE(threads);
    PWDM.getConfig().thread_number = threads;
    const auto data = PWI.runPW(ecc::PowerMode::kWindowed, 10);
    std::ifstream input(data.path);
    const std::string contents((std::istreambuf_iterator<char>(input)), {});
    if (threads == 1)
      serial = contents;
    EXPECT_EQ(contents, serial);
    const auto windows = iemir::InstancePowerReader::readWindowIndex(data.path.string());
    ASSERT_EQ(windows.size(), 2U);
    for (std::size_t i = 0; i < windows.size(); ++i) {
      EXPECT_EQ(windows[i].index, i);
      EXPECT_DOUBLE_EQ(windows[i].begin_ns, i * 10.0);
      EXPECT_DOUBLE_EQ(windows[i].end_ns, (i + 1) * 10.0);
      EXPECT_EQ(windows[i].row_count, 3U);
      const auto rows = iemir::InstancePowerReader::read(data.path.string(), windows[i]);
      ASSERT_EQ(rows.size(), 3U);
      EXPECT_EQ(rows[0].power_pin, "VC");
      EXPECT_EQ(rows[0].ground_pin, "GC");
      EXPECT_NEAR(rows[0].averageCurrent(), (i == 0 ? 0.0044 : 0.002) / 1.2, 1E-15);
      EXPECT_EQ(rows[1].ground_pin, "GI");
      EXPECT_NEAR(rows[1].averageCurrent(), (i == 0 ? 0.001 : 0.003) / 3.3, 1E-15);
      EXPECT_EQ(rows[2].instance_name, "macro");
      EXPECT_TRUE(rows[2].power_pin.empty());
      EXPECT_NEAR(rows[2].totalPower(), 0.0005, 1E-15);
    }
  }
}

TEST_F(PeakSupplyTest, SingleSupplyWithTwoGroundsLeavesReturnBlankForNetBinding)
{
  addInstance("io", "SINGLE");
  addInstance("macro", "MACRO");
  PWI.wrapPowerIndex();
  writeSingleWindow();

  // A negative raw total (-2 mW internal + 1 mW leakage) must retain the leakage.
  // The second worker gets no complete window.
  PWDM.getConfig().thread_number = 2;
  const auto power = PWI.runPW(ecc::PowerMode::kWindowed, 10);
  const auto rows = readExport(power);
  ASSERT_EQ(rows.size(), 2U);
  EXPECT_EQ(rows[0].power_pin, "VC");
  EXPECT_TRUE(rows[0].ground_pin.empty());
  EXPECT_DOUBLE_EQ(rows[0].voltage, 1.2);
  EXPECT_NEAR(rows[0].leakage_power, 0.001, 1E-15);
  EXPECT_NEAR(rows[0].averageCurrent(), 0.001 / 1.2, 1E-15);
  EXPECT_EQ(rows[1].instance_name, "macro");
  EXPECT_DOUBLE_EQ(rows[1].voltage, 3.3);
  EXPECT_NEAR(rows[1].totalPower(), 0.0005, 1E-15);
  const auto& design_peak = PWDM.getDatabase().get_peak_power_summary().get_total_peak_value();
  EXPECT_NEAR(design_peak.get_power(), -0.0005, 1E-15);
  EXPECT_DOUBLE_EQ(design_peak.get_end_time(), 10.0);
}

TEST_F(PeakSupplyTest, SingleSupplyKeepsDeclaredReturn)
{
  library->findCell("SINGLE")->get_cell_ports().front()->set_related_ground_pin("GC");
  addInstance("io", "SINGLE");
  PWI.wrapPowerIndex();
  writeSingleWindow();
  PWDM.getConfig().thread_number = 1;
  const auto rows = readExport(PWI.runPW(ecc::PowerMode::kWindowed, 10));
  ASSERT_EQ(rows.size(), 1U);
  EXPECT_EQ(rows[0].power_pin, "VC");
  EXPECT_EQ(rows[0].ground_pin, "GC");
  EXPECT_DOUBLE_EQ(rows[0].voltage, 1.2);
}

TEST_F(PeakSupplyTest, GenericLoadUsesSameSchemaWithoutSupplyPins)
{
  addInstance("core", "LEGACY");
  PWI.wrapPowerIndex();
  writeSingleWindow();
  PWDM.getConfig().thread_number = 1;
  const auto rows = readExport(PWI.runPW(ecc::PowerMode::kWindowed, 10));
  ASSERT_EQ(rows.size(), 1U);
  EXPECT_TRUE(rows[0].power_pin.empty());
  EXPECT_TRUE(rows[0].ground_pin.empty());
  EXPECT_DOUBLE_EQ(rows[0].voltage, 3.3);
  EXPECT_NEAR(rows[0].totalPower(), 0.0005, 1E-15);
}

TEST_F(PeakSupplyTest, AveragedRunAfterPeakReplacesWindowResults)
{
  addInstance("io", "PAD");
  PWI.wrapPowerIndex();
  // The average flow has an annotation on B. The peak VCD touches only A.
  vcd::VcdSignalActivity activity;
  activity.set_transition_density(0.2);
  activity.set_static_probability(0.5);
  ASSERT_EQ(ipw::PowerPropagator::annotateVcdActivity({{"top/B", activity}}), 1U);
  writeSingleWindow();
  PWDM.getConfig().thread_number = 1;
  const auto first = PWI.runPW(ecc::PowerMode::kWindowed, 10);
  ASSERT_EQ(readExport(first).size(), 2U);
  const auto average = PWI.runPW(ecc::PowerMode::kAverage);
  EXPECT_NE(average.path, first.path);
  EXPECT_FALSE(std::filesystem::exists(directory / "power_peaks.tsv"));
  EXPECT_EQ(readExport(first).size(), 2U);
  const auto rows = readExport(average);
  ASSERT_EQ(rows.size(), 2U);
  EXPECT_EQ(rows[1].power_pin, "VI");
  EXPECT_NEAR(rows[1].totalPower(), 0.003, 1E-15);
  EXPECT_TRUE(PWDM.getDatabase().get_peak_power_summary().get_window_list().empty());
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

  // Conflicting explicit related_ground_pin values for the same power pin must throw
  // instead of silently collapsing to an unspecified return.
  raw->get_cell_ports().front()->set_related_ground_pin("GC");
  raw->get_cell_ports().back()->set_related_power_pin("VC");
  raw->get_cell_ports().back()->set_related_ground_pin("GI");
  ipw::TimingCell conflict_cell;
  EXPECT_THROW(ipw::wrapLibertySupplies(conflict_cell, *raw), std::runtime_error);

  // Even when a port omits related_power_pin on a single-power cell, its related_ground_pin
  // still applies to that sole supply and conflicts with any other port's ground pin.
  raw->get_supply_pins().erase("VI");
  raw->get_cell_ports().back()->set_related_power_pin("");
  ipw::TimingCell implicit_conflict_cell;
  EXPECT_THROW(ipw::wrapLibertySupplies(implicit_conflict_cell, *raw), std::runtime_error);

  raw->get_cell_ports().front()->set_related_ground_pin("");
  ipw::TimingCell implicit_single_ground;
  ipw::wrapLibertySupplies(implicit_single_ground, *raw);
  EXPECT_EQ(implicit_single_ground.get_power_supplies().at("VC").ground_pin, "GI");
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
          value = 0.0;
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
