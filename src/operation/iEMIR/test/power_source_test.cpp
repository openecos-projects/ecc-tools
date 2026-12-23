// SPDX-License-Identifier: MulanPSL-2.0
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>

#include "Design.hpp"
#include "GridBuilder.hpp"
#include "PowerSources.hpp"
#include "Reports.hpp"
#include "Technology.hpp"

namespace {
using namespace iemir;

void require(bool condition, const std::string& message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void expectFailure(const std::function<void()>& action, const std::string& detail)
{
  bool failed = false;
  try {
    action();
  } catch (const std::exception& error) {
    failed = true;
    require(std::string(error.what()).find(detail) != std::string::npos,
            "missing error context '" + detail + "' in: " + error.what());
  }
  require(failed, "accepted invalid supply input: " + detail);
}

Technology makeTestTech()
{
  Technology tech;
  MetalRule m1;
  m1.name = "M1";
  m1.resistance_per_square = 0.1;  // 100 DBU length / 10 DBU width = 10 squares -> 1.0 ohm
  tech.addMetalRule(m1);
  ViaRule v1;
  v1.name = "V1";
  v1.resistance_per_cut = 1.0;
  tech.addViaRule(v1);
  return tech;
}

Design makeWireDesign(const std::vector<std::string>& net_names)
{
  Design design;
  design.name = "source_test";
  design.micron_dbu = 1000;
  design.layer_names[1] = "M1";
  design.layer_names[2] = "M2";
  for (const auto& name : net_names) {
    PhysicalNet net;
    net.name = name;
    net.type = NetType::kPower;
    net.wires.push_back(WireSegment{1, "M1", {0, 0}, {100, 0}, 10, true});
    design.nets.push_back(std::move(net));
  }
  return design;
}

PowerSource makeSource(const std::string& name, const std::string& net)
{
  return PowerSource{name, {50, 2}, "M1", net};
}

void checkIORails()
{
  Design design;
  design.micron_dbu = 1000;
  design.layer_names[1] = "M1";
  design.instance_name_to_id = {{"pad_a", 1}, {"pad_b", 2}};
  PhysicalNet net;
  net.name = "IOVDD";
  net.pin_shapes = {{1, "PWR", 1, {1000, 2000}, {500, 1500, 1500, 2500}}, {2, "PWR", 1, {4000, 2000}, {3500, 1500, 4500, 2500}}};
  design.nets.push_back(net);
  const std::vector<PowerSource> pads = {{"pad_a:rail", {1000, 2000}, "M1", net.name}, {"pad_b:rail", {4000, 2000}, "M1", net.name}};
  const std::array<double, 4> rail{0, 1.5, 5, 2.5};
  addIORailConductors(design, pads, {});
  require(design.nets.front().wires.empty(), "Missing IO rails must not create conductors");
  expectFailure([&] { addIORailConductors(design, pads, {{"missing", rail}}); }, "matching PLOC");
  expectFailure([&] { addIORailConductors(design, pads, {{"pad_a:rail", {0, 1.4, 5, 2.5}}}); }, "centred");
  expectFailure([&] { addIORailConductors(design, pads, {{"pad_a:rail", {0, 1.5001, 5, 2.5}}}); }, "Off-grid");
  expectFailure([&] { addIORailConductors(design, pads, {{"pad_a:rail", rail}, {"pad_b:rail", {2, 1.5, 6, 2.5}}}); }, "Overlapping");
  auto wrong = pads;
  wrong[0].location = pads[1].location;
  expectFailure([&] { addIORailConductors(design, wrong, {{"pad_a:rail", rail}}); }, "own PG pin");
  design.nets.push_back(net);
  design.nets.back().name = "IOVSS";
  expectFailure([&] { addIORailConductors(design, pads, {{"pad_a:rail", rail}}); }, "touches a PG pin");
  design.nets.pop_back();
  addIORailConductors(design, pads, {{"pad_a:rail", rail}, {"pad_b:rail", rail}});
  const auto& wires = design.nets.front().wires;
  require(wires.size() == 1 && wires.front().start == Point{0, 2000} && wires.front().end == Point{5000, 2000} && wires.front().width == 1000,
          "Two supply pads on one run should produce one conductor");
  expectFailure([&] { addIORailConductors(design, pads, {{"pad_a:rail", rail}}); }, "original core contact");

  Design corner = design;
  corner.nets.front().wires.clear();
  const std::array<double, 4> upright{3.5, 0, 4.5, 7};
  addIORailConductors(corner, pads, {{"pad_a:rail", rail}, {"pad_b:rail", upright}});
  require(corner.nets.front().wires.size() == 2, "Perpendicular runs of the same PG net may meet at a corner");

  Design shared;
  shared.micron_dbu = 1000;
  shared.layer_names = {{1, "M1"}, {2, "M2"}};
  shared.instance_name_to_id = {{"pad_a", 1}};
  net.wires.push_back({2, "M2", {1000, 3000}, {1000, 5000}, 200});
  net.pin_shapes.push_back({1, "PWR", 2, {1000, 3000}, {900, 2900, 1100, 3100}});
  shared.nets.push_back(net);
  const PowerSource tap{"pad_a:rail", {1000, 2000}, "M1", net.name};
  const PowerSource core{"pad_a", {1000, 3000}, "M2", net.name};
  expectFailure([&] { addIORailConductors(shared, {tap}, {{tap.name, rail}}); }, "original core contact");
  shared.nets.front().pin_shapes.back().pin_name = "OTHER";
  expectFailure([&] { addIORailConductors(shared, {tap, core}, {{tap.name, rail}}); }, "same PG terminal");
  shared.nets.front().pin_shapes.back().pin_name = "PWR";
  addIORailConductors(shared, {tap, core}, {{tap.name, rail}});
  require(shared.nets.front().wires.size() == 2, "Shared pad must retain original core conductor");
}

void checkSourceReader(const std::filesystem::path& directory)
{
  const auto file = directory / "sources.ploc";
  auto readOne = [&](const std::string& text, int32_t dbu = 1000) {
    std::ofstream(file) << text;
    return readPlocFiles({file}, dbu);
  };

  auto records = readOne("# source coordinates in microns\n"
                         "bump17 0.025 -0.005 M1 VDD_A # explicit network\n"
                         "bump18 0.05 0.002 M1 VDD_B\n");
  require(records.size() == 2, "incorrect source record count");
  require(records[0].name == "bump17" && records[0].net_name == "VDD_A"
              && records[0].location.x == 25 && records[0].location.y == -5,
          "explicit net/DBU coordinates not preserved");
  require(records[1].net_name == "VDD_B", "second net not preserved");

  records = readOne("*PLOC\nbump17 0.025 -0.005 M1 VDD_A\n*PLOC\nbump18 0.05 0 M1 VDD_B\n");
  require(records.size() == 2, "absolute-only sections lost");

  for (const auto* marker : {"*PAD", "*PCELL", "*PAD_PSS", "*PLOC_PSS"}) {
    expectFailure([&] { readOne(std::string(marker) + "\nu0 2 3 M1 VDD\n"); }, "unsupported source section");
  }

  const auto other = directory / "other.ploc";
  std::ofstream(file) << "src_a 1 2 M1 VDD\n";
  std::ofstream(other) << "src_b 3 4 M1 VSS\n";
  records = readPlocFiles({file, other}, 1000);
  require(records.size() == 2 && records[0].net_name == "VDD" && records[1].net_name == "VSS",
          "multi-file PLOC reading failed");

  std::ofstream(other) << "src_a 3 4 M1 VSS\n";
  expectFailure([&] { readPlocFiles({file, other}, 1000); }, "duplicate supply source name");

  std::ofstream(other) << "# empty second file\n";
  expectFailure([&] { readPlocFiles({file, other}, 1000); }, "other.ploc: no supply contacts");
  expectFailure([&] { readPlocFiles({}, 1000); }, "No supply contact files");

  // Reject legacy 6-column net=NAME and invalid coordinate/column counts.
  for (const char* invalid : {
           "s nan 0 M1 VDD\n", "s inf 0 M1 VDD\n", "s 1e100 0 M1 VDD\n", "s 2147483.648 0 M1 VDD\n",
           "s -2147483.649 0 M1 VDD\n", "s 1um 0 M1 VDD\n", "s 0 0 M1\n",
           "s 0 0 M1 POWER net=VDD\n", "s 0 0 M1 POWER r=1\n", "s 0 0 M1 VDD unexpected\n"}) {
    expectFailure([&] { readOne(invalid); }, "line 1");
  }
  expectFailure([&] { readOne("s 0 0 M1 VDD_A\ns 1 0 M1 VDD_A\n"); }, "line 2");
  expectFailure([&] { readOne("# no sources\n"); }, "no supply");
  expectFailure([&] { readOne("s 0 0 M1 VDD_A\n", 0); }, "units");
  expectFailure([&] { readPlocFiles({directory / "missing.ploc"}, 1000); }, "missing.ploc");
}

void checkContactDiagnostics(const std::filesystem::path& directory)
{
  const auto tech = makeTestTech();
  const auto report = directory / "source_connections.csv";
  auto readText = [&] {
    std::ifstream input(report);
    require(input.good(), "supply connection diagnostics missing");
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
  };

  auto design = makeWireDesign({"VDD"});
  auto grid = buildPowerGrid(design, tech, {makeSource("projected", "VDD")}, 25.0);
  require(grid.nets.size() == 1 && grid.nets[0].edges.size() == 2, "supply contact did not split wire");
  require(std::abs(grid.nets[0].edges[0].resistance_ohm + grid.nets[0].edges[1].resistance_ohm - 1.0) < 1e-12,
          "supply contact changed total wire resistance");
  writeSourceConnectionsDiagnostic(report, grid.source_contacts);
  auto text = readText();
  require(text.find("requested_x_dbu,requested_y_dbu,node_id,node_x_dbu,node_y_dbu,displacement_dbu,contact_kind,element_index") != std::string::npos,
          "diagnostics lack contact coordinates");
  require(text.find("projected,VDD,M1,50,2,2,50,0,2,wire,0\n") != std::string::npos,
          "diagnostics do not describe accepted projection");

  // Two wire segments meeting at the contact remain a single ideal node.
  design.nets[0].wires[0].end.x = 50;
  design.nets[0].wires.push_back(WireSegment{1, "M1", {50, 0}, {100, 0}, 10, true});
  grid = buildPowerGrid(design, tech, {makeSource("shared", "VDD")}, 25.0);
  writeSourceConnectionsDiagnostic(report, grid.source_contacts);
  text = readText();
  require(text.find("projected") == std::string::npos, "diagnostics retained previous build");
  require(std::count(text.begin(), text.end(), '\n') == 3, "shared endpoint should report both attached wires");
  require(grid.nets[0].source_node_ids.size() == 1, "shared contact created extra ideal sources");

  grid = buildPowerGrid(design, tech, {makeSource("pad,\"17\"", "VDD")}, 25.0);
  writeSourceConnectionsDiagnostic(report, grid.source_contacts);
  require(readText().find("\"pad,\"\"17\"\"\",VDD,") != std::string::npos, "source identity not CSV escaped");

  auto bad = makeSource("wrong_layer", "VDD");
  bad.layer_name = "MISSING_LAYER";
  expectFailure([&] { buildPowerGrid(design, tech, {bad}, 25.0); }, "MISSING_LAYER");

  bad = makeSource("unconnected", "VDD");
  bad.location.y = 20;
  expectFailure([&] { buildPowerGrid(design, tech, {bad}, 25.0); }, "unconnected");

  // Via source on bottom vs top side.
  Design via_design;
  via_design.name = "via_source";
  via_design.micron_dbu = 1000;
  via_design.layer_names[1] = "M1";
  via_design.layer_names[2] = "M2";
  PhysicalNet vnet;
  vnet.name = "VDD";
  vnet.type = NetType::kPower;
  vnet.vias.push_back(PhysicalVia{"V1_0", "M1", "M2", "V1", 1, 2, {50, 0}, 1, 0.01, {}});
  via_design.nets.push_back(std::move(vnet));
  for (bool top : {false, true}) {
    PowerSource src{"via_supply", {50, 0}, top ? "M2" : "M1", "VDD"};
    grid = buildPowerGrid(via_design, tech, {src}, 25.0);
    writeSourceConnectionsDiagnostic(report, grid.source_contacts);
    require(readText().find(top ? "via_supply,VDD,M2,50,0,1,50,0,0,via_top,0\n"
                                : "via_supply,VDD,M1,50,0,0,50,0,0,via_bottom,0\n") != std::string::npos,
            "via source audit selected wrong side");
  }
}

}  // namespace

int main()
{
  const auto directory = std::filesystem::temp_directory_path() / ("iemir_supply_" + std::to_string(getpid()));
  std::filesystem::create_directories(directory);
  int result = 0;
  try {
    const auto tech = makeTestTech();
    auto design = makeWireDesign({"VDD_A", "VDD_B"});
    auto grid = buildPowerGrid(design, tech, {makeSource("bump17", "VDD_A")}, 25.0);
    require(grid.nets.size() == 1 && grid.nets[0].net_name == "VDD_A", "explicit source drove another domain");
    require(grid.nets[0].source_node_ids.size() == 1, "missing ideal contact");

    expectFailure([&] { buildPowerGrid(design, tech, {makeSource("bump17", "VDD_A"), makeSource("missing", "ABSENT")}, 25.0); },
                  "ABSENT");
    expectFailure([&] { buildPowerGrid(design, tech, {makeSource("empty_net", "")}, 25.0); }, "explicit PG net");

    checkIORails();
    checkSourceReader(directory);
    checkContactDiagnostics(directory);
    std::cout << "Supply source tests passed\n";
  } catch (const std::exception& error) {
    std::cerr << "Supply source test failed: " << error.what() << '\n';
    result = 1;
  }
  std::filesystem::remove_all(directory);
  return result;
}
