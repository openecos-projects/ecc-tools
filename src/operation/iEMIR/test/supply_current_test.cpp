// SPDX-License-Identifier: MulanPSL-2.0
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>

#include "DeviceLayerPins.hpp"
#include "InstancePowerReader.hpp"
#include "Logger.hpp"
#include "SupplyCurrent.hpp"

namespace {
using namespace iemir;

PowerGraph graph(const std::string& name, PowerNetType type, const std::string& pin)
{
  PowerGraph result;
  result.set_net_name(name);
  result.set_net_type(type);
  result.get_instance_node_id_list_map()[0] = {0, 1};
  result.get_instance_pin_node_id_list_map()[{0, pin}] = {0, 1};
  result.get_instance_pin_node_weight_map()[{0, pin}] = {{0, 1.0}, {1, 3.0}};
  return result;
}

TEST(SupplyCurrent, MultiVoltagePadSharesCoreRailWithoutDuplicatingCurrent)
{
  std::map<uint64_t, InstancePower> powers;
  powers[0].get_supply_currents() = {{"VC", {"GC", 1.2, 0.002}}, {"VI", {"GI", 3.3, 0.003}}};
  powers[0].set_average_current(0.005);
  powers[1].set_voltage(1.2);  // Generic core cell shares VC.
  auto core = graph("core", PowerNetType::kPower, "VC");
  core.get_instance_node_id_list_map()[1] = {2};
  auto io = graph("io", PowerNetType::kPower, "VI");
  auto core_ground = graph("core_gnd", PowerNetType::kGround, "GC");
  auto io_ground = graph("io_gnd", PowerNetType::kGround, "GI");
  EXPECT_DOUBLE_EQ(graphSourceVoltage(core, powers), 1.2);
  EXPECT_DOUBLE_EQ(graphSourceVoltage(io, powers), 3.3);
  EXPECT_DOUBLE_EQ(graphSourceVoltage(core_ground, powers), 0.0);
  IAModel core_model, io_model, core_return, io_return;
  buildSupplyCurrent(core, 0, powers[0], core_model);
  buildSupplyCurrent(io, 0, powers[0], io_model);
  buildSupplyCurrent(core_ground, 0, powers[0], core_return);
  buildSupplyCurrent(io_ground, 0, powers[0], io_return);
  EXPECT_EQ(core_model.get_node_current_map(), (std::map<std::size_t, double>{{0, -0.0005}, {1, -0.0015}}));
  EXPECT_DOUBLE_EQ(core_model.get_pin_mapped_current() + io_model.get_pin_mapped_current(), 0.005);
  EXPECT_DOUBLE_EQ(core_return.get_pin_mapped_current() + io_return.get_pin_mapped_current(), 0.005);
  for (auto node : {0U, 1U}) {
    EXPECT_DOUBLE_EQ(core_model.get_node_current_map().at(node), -core_return.get_node_current_map().at(node));
    EXPECT_DOUBLE_EQ(io_model.get_node_current_map().at(node), -io_return.get_node_current_map().at(node));
  }
  EXPECT_DOUBLE_EQ(core_model.get_generic_current(), 0.0);
  powers[1].set_voltage(3.3);
  EXPECT_THROW(graphSourceVoltage(core, powers), std::runtime_error);  // Real short/mismatched rail still fails.
  auto absent = graph("unknown", PowerNetType::kPower, "other");
  EXPECT_THROW(graphSourceVoltage(absent, powers), std::runtime_error);
}

class SupplyFileTest : public testing::Test
{
 protected:
  std::filesystem::path directory;
  const std::string header = "# mode=average\n" + std::string(ecc::kPowerColumns) + "\n";
  void SetUp() override
  {
    auto pattern = (std::filesystem::temp_directory_path() / "iemir-supply-XXXXXX").string();
    ASSERT_NE(mkdtemp(pattern.data()), nullptr);
    directory = pattern;
  }
  void TearDown() override { std::filesystem::remove_all(directory); }
  auto read(const std::string& data, const std::map<std::string, std::string>& returns = {})
  {
    const auto path = (directory / "power.tsv").string();
    std::ofstream(path) << header << data;
    const auto windows = InstancePowerReader::readWindowIndex(path);
    return InstancePowerReader::read(path, windows.at(0), returns);
  }
};

TEST_F(SupplyFileTest, WindowIndexRejectsGapsInvalidTimesAndMissingRows)
{
  const auto path = (directory / "power.tsv").string();
  auto load = [&](const std::string& rows) {
    std::ofstream(path) << "# mode=windowed\n" << ecc::kPowerColumns << '\n' << rows;
    return InstancePowerReader::readWindowIndex(path);
  };
  const std::string gate = "\tgate\t\t\t1.2\t0\t0\t0.0012\n";
  const std::string first = "0\t0\t5" + gate;
  EXPECT_THROW(load(""), std::runtime_error);
  EXPECT_THROW(load("0\t0\t0" + gate), std::runtime_error);
  EXPECT_THROW(load("0\t0\tnan" + gate), std::runtime_error);
  EXPECT_THROW(load("0\t\t" + gate), std::runtime_error);
  EXPECT_THROW(load(first + "2\t5\t10" + gate), std::runtime_error);
  EXPECT_THROW(load(first + "1\t6\t10" + gate), std::runtime_error);
  EXPECT_THROW(load(first + "1\t4\t10" + gate), std::runtime_error);
  EXPECT_THROW(load(first + "0\t0\t4" + gate), std::runtime_error);
  EXPECT_THROW(load(first + "1\t5\t10" + gate + "1\t5\t10" + gate), std::runtime_error);
  EXPECT_THROW(load(first + "1junk\t5\t10" + gate), std::runtime_error);
  auto windows = load(first + "1\t5\t10" + gate);
  ASSERT_EQ(windows.size(), 2U);
  EXPECT_EQ(windows[1].index, 1U);
  EXPECT_DOUBLE_EQ(windows[1].begin_ns, 5.0);
  EXPECT_DOUBLE_EQ(InstancePowerReader::read(path, windows[1]).front().averageCurrent(), 0.001);
  EXPECT_THROW(read("1\t0\t5" + gate), std::runtime_error);
}

TEST_F(SupplyFileTest, AcceptsRepresentableSubnormalLoadsAndRejectsInvalidValues)
{
  auto load = [&](const std::string& value) { return read("0\t\t\tgate\t\t\t1\t0\t" + value + "\t0\n"); };
  EXPECT_EQ(load("1e-310").front().switching_power, 1e-310);
  EXPECT_EQ(load("4.9406564584124654e-324").front().averageCurrent(), std::numeric_limits<double>::denorm_min());
  for (const auto* bad : {"-1e-310", "1e-999", "1e400", "nan", "inf", "2x", ""}) {
    EXPECT_THROW(load(bad), std::runtime_error) << bad;
  }
}

TEST_F(SupplyFileTest, DerivesPowerAndCurrentFromComponentsAndRejectsInvalidLoads)
{
  const std::string core = "0\t\t\tIO\tVC\tGC\t1.2\t0\t0\t0.0024\n";
  const std::string io = "0\t\t\tIO\tVI\tGI\t3.3\t0\t0\t0.0099\n";
  auto records = read(core + io + "0\t\t\tgate\t\t\t1.2\t0\t0\t0.0012\n");
  ASSERT_EQ(records.size(), 3U);
  EXPECT_EQ(records[0].power_pin, "VC");
  EXPECT_EQ(records[1].ground_pin, "GI");
  EXPECT_TRUE(records[2].power_pin.empty());
  EXPECT_NEAR(records[0].totalPower() + records[1].totalPower(), 0.0123, 1E-15);
  EXPECT_NEAR(records[0].averageCurrent(), 0.002, 1E-15);
  EXPECT_NEAR(records[1].averageCurrent(), 0.003, 1E-15);
  EXPECT_THROW(read(core + core), std::runtime_error);
  EXPECT_THROW(read(core + "0\t\t\tIO\t\t\t1.2\t0\t0\t0\n"), std::runtime_error);
  EXPECT_THROW(read("0\t\t\tIO\tVC\t\t1.2\t0\t0\t0.0024\n"), std::runtime_error);
  EXPECT_THROW(read("0\t\t\tIO\tVC\tGC\t1.2\t0\t0\t0.0024\t0.003\n"), std::runtime_error);
  EXPECT_THROW(read("0\t\t\tIO\tVC\tGC\tnan\t0\t0\t0\n"), std::runtime_error);
  EXPECT_THROW(read("0\t\t\tIO\tVC\tGC\t0\t0\t0\t0\n"), std::runtime_error);
  EXPECT_THROW(read("0\t\t\tIO\tVC\tGC\t1\t-1\t0\t0\n"), std::runtime_error);
  EXPECT_THROW(read("0\t\t\tIO\tVC\tGC\t1\t1e308\t1e308\t0\n"), std::runtime_error);
}

TEST_F(SupplyFileTest, ExplicitReturnsFillOnlyMissingLibertyMetadata)
{
  const std::string data
      = "0\t\t\tpad\tVC\t\t1.2\t0\t0\t0.0024\n"
        "0\t\t\tio\tVC\tlocal_ground\t1.2\t0\t0\t0.0024\n";
  auto rows = read(data, {{"VC", "GC"}});
  ASSERT_EQ(rows.size(), 2U);
  EXPECT_EQ(rows[0].ground_pin, "GC");
  EXPECT_EQ(rows[1].ground_pin, "local_ground");
  EXPECT_THROW(read(data, {{"VC", ""}}), std::runtime_error);
}

TEST_F(SupplyFileTest, UnselectedRailsAreReportedButMissingDefContactsFail)
{
  Database database;
  database.get_instance_power_map()[0].get_supply_currents() = {{"VC", {"GC", 1.2, 0.002}}, {"VI", {"GI", 3.3, 0.003}}};
  for (const auto& pin_name : {"VC", "GC", "VI", "GI"}) {
    const auto type = pin_name[0] == 'V' ? PowerNetType::kPower : PowerNetType::kGround;
    auto& net = database.get_power_net_map()[pin_name];
    net.set_type(type);
    PowerPin pin;
    pin.set_pin_name(std::string("io:") + pin_name);
    net.get_pin_list().push_back(pin);
    net.get_pin_has_geometry()[{0, pin_name}] = true;
    if (pin_name[1] == 'C') {
      database.get_power_graph_map()[pin_name] = graph(pin_name, type, pin_name);
    }
  }
  const auto report = directory / "coverage.tsv";
  unsetenv("ECC_EMIR_FULL_REPORTS");
  EXPECT_NO_THROW(reportSupplyCoverage(database, report.string()));
  EXPECT_FALSE(std::filesystem::exists(report));
  EXPECT_TRUE(std::filesystem::exists(directory / "coverage.rpt"));
  setenv("ECC_EMIR_FULL_REPORTS", "1", 1);
  EXPECT_NO_THROW(reportSupplyCoverage(database, report.string()));
  unsetenv("ECC_EMIR_FULL_REPORTS");
  std::ifstream input(report);
  std::string contents((std::istreambuf_iterator<char>(input)), {});
  EXPECT_NE(contents.find("\tVI\tGI\t0\t0\n"), std::string::npos);
  database.get_power_net_map().erase("VI");
  EXPECT_THROW(reportSupplyCoverage(database, report.string()), std::runtime_error);
  EXPECT_THROW(reportSupplyCoverage(database, report.string(), true), std::runtime_error);
}

TEST_F(SupplyFileTest, ExploratoryModeReportsUnmappedPinsWithoutInventingCurrentContacts)
{
  for (const auto& missing : {"VC", "GC"}) {
    SCOPED_TRACE(missing);
    Database database;
    auto& power = database.get_instance_power_map()[0];
    power.get_supply_currents() = {{"VC", {"GC", 1.2, 0.002}}};
    for (const auto& pin : {"VC", "GC"}) {
      const auto type = pin[0] == 'V' ? PowerNetType::kPower : PowerNetType::kGround;
      auto& net = database.get_power_net_map()[pin];
      net.set_type(type);
      net.get_pin_has_geometry()[{0, pin}] = true;
      database.get_power_graph_map()[pin] = graph(pin, type, pin);
    }
    auto& unmapped_graph = database.get_power_graph_map().at(missing);
    unmapped_graph.get_instance_pin_node_id_list_map().clear();
    const auto report = directory / "supply_coverage.tsv";
    unsetenv("ECC_EMIR_FULL_REPORTS");
    EXPECT_THROW(reportSupplyCoverage(database, report.string()), std::runtime_error);
    EXPECT_NO_THROW(reportSupplyCoverage(database, report.string(), true));
    EXPECT_FALSE(std::filesystem::exists(report));
    setenv("ECC_EMIR_FULL_REPORTS", "1", 1);
    EXPECT_NO_THROW(reportSupplyCoverage(database, report.string(), true));
    unsetenv("ECC_EMIR_FULL_REPORTS");

    std::ifstream input(directory / "supply_coverage.rpt");
    std::map<std::string, double> summary;
    for (std::string line; std::getline(input, line);) {
      if (line.starts_with('#')) continue;
      std::istringstream row(line);
      std::string key;
      double value;
      ASSERT_TRUE(row >> key >> value);
      summary[key] = value;
    }
    const bool missing_power = missing[0] == 'V';
    EXPECT_EQ(summary, (std::map<std::string, double>{
                           {"allow_unmapped_pg_pins", 1},
                           {"total_explicit_supply_power_w", 1.2 * 0.002},
                           {"power_side_analyzed_w", missing_power ? 0.0 : 1.2 * 0.002},
                           {"incomplete_supply_power_w", 1.2 * 0.002},
                           {"unmapped_power_current_a", missing_power ? 0.002 : 0.0},
                           {"unmapped_ground_current_a", missing_power ? 0.0 : 0.002},
                           {"supplies_without_both_contacts", 1}}));
    std::ifstream coverage(report);
    std::string rows((std::istreambuf_iterator<char>(coverage)), {});
    EXPECT_NE(rows.find(missing_power ? "\tVC\tGC\t0\t1\n" : "\tVC\tGC\t1\t0\n"), std::string::npos);
    EXPECT_TRUE(unmapped_graph.get_instance_pin_node_id_list_map().empty());
    IAModel omitted, retained;
    buildSupplyCurrent(unmapped_graph, 0, power, omitted);
    buildSupplyCurrent(database.get_power_graph_map().at(missing_power ? "GC" : "VC"), 0, power, retained);
    EXPECT_TRUE(omitted.get_node_current_map().empty());
    EXPECT_DOUBLE_EQ(omitted.get_pin_mapped_current(), 0.0);
    EXPECT_DOUBLE_EQ(retained.get_pin_mapped_current(), 0.002);
    EXPECT_DOUBLE_EQ(power.get_supply_currents().at("VC").current, 0.002);
  }
}

TEST(SupplyCurrent, DeviceLayerPinUsesOnlyDefConnectedSameNetContacts)
{
  auto core = graph("core", PowerNetType::kPower, "VC");
  PowerNet net;
  net.get_pin_has_geometry() = {{{0, "VC"}, true}, {{0, "BIAS"}, false}, {{0, "disconnected_metal"}, true}, {{1, "isolated"}, false}};
  connectDeviceLayerPins(core, net);
  EXPECT_EQ(core.get_instance_pin_node_id_list_map().at({0, "BIAS"}), (std::vector<std::size_t>{0, 1}));
  EXPECT_FALSE(core.get_instance_pin_node_id_list_map().contains({0, "disconnected_metal"}));
  EXPECT_FALSE(core.get_instance_pin_node_id_list_map().contains({1, "isolated"}));
  EXPECT_FALSE(core.get_instance_pin_node_id_list_map().contains({0, "other_net"}));
}

}  // namespace

int main(int argc, char** argv)
{
  iemir::Logger::initInst();
  testing::InitGoogleTest(&argc, argv);
  const int status = RUN_ALL_TESTS();
  iemir::Logger::destroyInst();
  return status;
}
