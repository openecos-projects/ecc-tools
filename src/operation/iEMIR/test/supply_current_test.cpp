// SPDX-License-Identifier: MulanPSL-2.0
#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>

#include "Analysis.hpp"
#include "GridBuilder.hpp"
#include "InstancePowerReader.hpp"
#include "Reports.hpp"

namespace {
using namespace iemir;

NetGrid makeNetGrid(const std::string& name, NetType type, const std::string& pin)
{
  NetGrid g;
  g.net_name = name;
  g.net_type = type;
  g.nodes.push_back(GridNode{0, 1, {0, 0}, false});
  g.nodes.push_back(GridNode{1, 1, {100, 0}, false});
  g.nodes.push_back(GridNode{2, 1, {200, 0}, false});
  g.instance_nodes[0] = {0, 1};
  g.instance_pin_nodes[{0, pin}] = {0, 1};
  return g;
}

TEST(SupplyCurrent, MultiVoltagePadSharesCoreRailWithoutDuplicatingCurrent)
{
  FrameLoads loads;
  loads.instances[0] = std::vector<SupplyLoad>{{"VC", "GC", 1.2, 0.002}, {"VI", "GI", 3.3, 0.003}};
  loads.instances[1] = GenericLoad{1.2, 0.001};

  PowerGrid grid;
  auto core = makeNetGrid("core", NetType::kPower, "VC");
  core.instance_nodes[1] = {2};
  auto io = makeNetGrid("io", NetType::kPower, "VI");
  auto core_ground = makeNetGrid("core_gnd", NetType::kGround, "GC");
  auto io_ground = makeNetGrid("io_gnd", NetType::kGround, "GI");
  grid.nets = {core, io, core_ground, io_ground};

  EXPECT_DOUBLE_EQ(resolveNetSourceVoltage(grid.nets[0], loads), 1.2);
  EXPECT_DOUBLE_EQ(resolveNetSourceVoltage(grid.nets[1], loads), 3.3);
  EXPECT_DOUBLE_EQ(resolveNetSourceVoltage(grid.nets[2], loads), 0.0);

  std::vector<double> core_i, io_i, core_gnd_i, io_gnd_i;
  double core_pin = 0, core_gen = 0, io_pin = 0, io_gen = 0, cg_pin = 0, cg_gen = 0, ig_pin = 0, ig_gen = 0;
  buildNetCurrentVector(grid, grid.nets[0], loads, core_i, core_pin, core_gen);
  buildNetCurrentVector(grid, grid.nets[1], loads, io_i, io_pin, io_gen);
  buildNetCurrentVector(grid, grid.nets[2], loads, core_gnd_i, cg_pin, cg_gen);
  buildNetCurrentVector(grid, grid.nets[3], loads, io_gnd_i, ig_pin, ig_gen);

  EXPECT_DOUBLE_EQ(core_i[0], -0.001);
  EXPECT_DOUBLE_EQ(core_i[1], -0.001);
  EXPECT_DOUBLE_EQ(core_i[2], -0.001);
  EXPECT_DOUBLE_EQ(core_pin + io_pin, 0.005);
  EXPECT_DOUBLE_EQ(cg_pin + ig_pin, 0.005);
  EXPECT_DOUBLE_EQ(core_gen, 0.001);
  for (std::size_t node : {0U, 1U}) {
    EXPECT_DOUBLE_EQ(core_i[node], -core_gnd_i[node]);
    EXPECT_DOUBLE_EQ(io_i[node], -io_gnd_i[node]);
  }

  loads.instances[1] = GenericLoad{3.3, 0.001};
  EXPECT_THROW(resolveNetSourceVoltage(grid.nets[0], loads), std::runtime_error);
  auto absent = makeNetGrid("unknown", NetType::kPower, "other");
  EXPECT_THROW(resolveNetSourceVoltage(absent, loads), std::runtime_error);

  // Order-independent voltage spread check: three values stepping by 8e-7 V span 1.6e-6 V (> 1e-6 V).
  NetGrid drift_net;
  drift_net.net_name = "VDD_DRIFT";
  drift_net.net_type = NetType::kPower;
  drift_net.nodes = {GridNode{0, 1, {0, 0}, false}, GridNode{1, 1, {10, 0}, false}, GridNode{2, 1, {20, 0}, false}};
  drift_net.instance_nodes[10] = {0};
  drift_net.instance_nodes[20] = {1};
  drift_net.instance_nodes[30] = {2};
  FrameLoads drift_loads;
  drift_loads.instances[10] = GenericLoad{1.0000000, 0.001};
  drift_loads.instances[20] = GenericLoad{1.0000008, 0.001};
  drift_loads.instances[30] = GenericLoad{1.0000016, 0.001};
  EXPECT_THROW(resolveNetSourceVoltage(drift_net, drift_loads), std::runtime_error);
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
  EXPECT_THROW(read(data, {{"VC", ""}}), std::invalid_argument);
}

TEST_F(SupplyFileTest, UnselectedRailsAreReportedButMissingDefContactsFail)
{
  Design design;
  design.instance_id_to_name[0] = "io0";
  PowerGrid grid;
  for (const auto* pin_name : {"VC", "GC", "VI", "GI"}) {
    const auto type = pin_name[0] == 'V' ? NetType::kPower : NetType::kGround;
    PhysicalNet net;
    net.name = pin_name;
    net.type = type;
    net.pin_has_geometry[{0, pin_name}] = true;
    design.nets.push_back(std::move(net));
    if (pin_name[1] == 'C') {
      grid.nets.push_back(makeNetGrid(pin_name, type, pin_name));
    }
  }
  FrameLoads loads;
  loads.instances[0] = std::vector<SupplyLoad>{{"VC", "GC", 1.2, 0.002}, {"VI", "GI", 3.3, 0.003}};

  const auto cov = computeSupplyCoverage(design, grid, loads, false);
  EXPECT_EQ(cov.supplies_without_both_contacts, 1U);
  ASSERT_EQ(cov.gaps.size(), 1U);
  EXPECT_EQ(cov.gaps[0].power_net, "VI");
  EXPECT_EQ(cov.gaps[0].ground_net, "GI");
  EXPECT_FALSE(cov.gaps[0].power_analyzed);
  EXPECT_FALSE(cov.gaps[0].ground_analyzed);

  const auto rpt = directory / "supply_coverage.rpt";
  const auto gaps = directory / "supply_gaps.tsv";
  writeSupplyCoverageReport(rpt, cov);
  writeSupplyGapsDiagnostic(gaps, cov);
  EXPECT_TRUE(std::filesystem::exists(rpt));
  EXPECT_TRUE(std::filesystem::exists(gaps));

  design.nets.erase(std::remove_if(design.nets.begin(), design.nets.end(), [](const auto& n) { return n.name == "VI"; }),
                    design.nets.end());
  EXPECT_THROW(computeSupplyCoverage(design, grid, loads, false), std::runtime_error);
  EXPECT_THROW(computeSupplyCoverage(design, grid, loads, true), std::runtime_error);
}

TEST_F(SupplyFileTest, ExploratoryModeReportsUnmappedPinsWithoutInventingCurrentContacts)
{
  for (const auto* missing : {"VC", "GC"}) {
    SCOPED_TRACE(missing);
    Design design;
    design.instance_id_to_name[0] = "io0";
    PowerGrid grid;
    for (const auto* pin : {"VC", "GC"}) {
      const auto type = pin[0] == 'V' ? NetType::kPower : NetType::kGround;
      PhysicalNet net;
      net.name = pin;
      net.type = type;
      net.pin_has_geometry[{0, pin}] = true;
      design.nets.push_back(std::move(net));
      grid.nets.push_back(makeNetGrid(pin, type, pin));
    }
    grid.findNet(missing)->instance_pin_nodes.clear();
    FrameLoads loads;
    loads.instances[0] = std::vector<SupplyLoad>{{"VC", "GC", 1.2, 0.002}};

    EXPECT_THROW(computeSupplyCoverage(design, grid, loads, false), std::runtime_error);
    const auto cov = computeSupplyCoverage(design, grid, loads, true);
    const auto rpt = directory / "supply_coverage.rpt";
    const auto gaps = directory / "supply_gaps.tsv";
    writeSupplyCoverageReport(rpt, cov);
    writeSupplyGapsDiagnostic(gaps, cov);

    std::ifstream input(rpt);
    std::map<std::string, double> summary;
    for (std::string line; std::getline(input, line);) {
      if (line.starts_with('#')) {
        continue;
      }
      std::istringstream row(line);
      std::string key;
      double value = 0.0;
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

    std::ifstream gap_stream(gaps);
    std::string gap_text((std::istreambuf_iterator<char>(gap_stream)), {});
    EXPECT_NE(gap_text.find(missing_power ? "\tVC\tGC\t0\t1\n" : "\tVC\tGC\t1\t0\n"), std::string::npos);

    std::vector<double> omitted_i, retained_i;
    double om_pin = 0, om_gen = 0, ret_pin = 0, ret_gen = 0;
    buildNetCurrentVector(grid, *grid.findNet(missing), loads, omitted_i, om_pin, om_gen);
    buildNetCurrentVector(grid, *grid.findNet(missing_power ? "GC" : "VC"), loads, retained_i, ret_pin, ret_gen);
    EXPECT_DOUBLE_EQ(om_pin, 0.0);
    EXPECT_DOUBLE_EQ(ret_pin, 0.002);
  }
}

TEST(SupplyCurrent, DeviceLayerPinUsesOnlyDefConnectedSameNetContacts)
{
  auto core = makeNetGrid("core", NetType::kPower, "VC");
  PhysicalNet net;
  net.pin_has_geometry = {{{0, "VC"}, true}, {{0, "BIAS"}, false}, {{0, "disconnected_metal"}, true}, {{1, "isolated"}, false}};
  connectDeviceLayerPins(net, core);
  EXPECT_EQ(core.instance_pin_nodes.at({0, "BIAS"}), (std::vector<std::size_t>{0, 1}));
  EXPECT_FALSE(core.instance_pin_nodes.contains({0, "disconnected_metal"}));
  EXPECT_FALSE(core.instance_pin_nodes.contains({1, "isolated"}));
  EXPECT_FALSE(core.instance_pin_nodes.contains({0, "other_net"}));
}

}  // namespace

int main(int argc, char** argv)
{
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
