// SPDX-License-Identifier: MulanPSL-2.0
#include <unistd.h>

#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

#include "ReadParasitics.hpp"
#include "idm.h"
#include "network/Network.hpp"
#include "parasitics/Parasitics.hpp"

namespace {
void require(bool value, const char* message)
{
  if (!value)
    throw std::runtime_error(message);
}

void checkImport(const std::filesystem::path& file, const char* unit, const char* resistance_unit, double resistance_scale = 1.)
{
  // Both spellings use the same physical fF scale. Repeated CAP records must
  // sum before the 1 zF node floor; RES-only nodes need the same treatment.
  std::ofstream output(file);
  output << R"(*SPEF "IEEE 1481-1999"
*DESIGN "probe"
*DATE "test"
*VENDOR "test"
*PROGRAM "test"
*VERSION "1"
*DESIGN_FLOW "PIN_CAP NONE"
*DIVIDER /
*DELIMITER :
*BUS_DELIMITER [ ]
*T_UNIT 1 NS
*C_UNIT )"
         << unit << R"(
*R_UNIT )"
         << resistance_unit << R"(
*L_UNIT 1 HENRY
*D_NET n 2.0005
*CONN
*P in I
*I load:A I
*CAP
1 in 0
2 n:1 0.0000005
3 n:2 -0.001
4 n:3 0.00000075
5 n:3 0.00000075
6 n:4 2
7 load:A 0
8 n:6 0.0005
*RES
)";
  const std::array<const char*, 8> resistor_nodes{"in", "n:1", "n:2", "n:3", "n:4", "n:5", "n:6", "load:A"};
  const std::array<double, 7> resistances{-1., 0., .001, .009, .01, 10., .1};
  for (std::size_t index = 0; index < resistances.size(); ++index)
    output << index + 1 << ' ' << resistor_nodes[index] << ' ' << resistor_nodes[index + 1] << ' ' << resistances[index] / resistance_scale << '\n';
  output << "*END\n";
  output.close();
  require(dmInst->readSpef(file.string()), "SPEF fixture failed to parse");
  ista::Parasitics parasitics;
  ista::Network network;
  network.nets()["n"].set_pin_name_list({"in", "load:A"});
  ista::ReadParasitics reader(parasitics, network);
  for (int pass = 0; pass < 2; ++pass) {
    reader.read();
    auto& net = parasitics.nets().at("n");
    auto& nodes = net.get_node_map();
    require(nodes.size() == 8 && net.get_resistor_list().size() == 7, "import changed RC topology");
    for (const auto* name : {"in", "n:1", "n:2", "n:5", "load:A"})
      require(std::abs(nodes.at(name).get_capacitance() - 1e-9) < 1e-15, "missing, zero, negative or sub-zF node capacitance was not normalized");
    require(std::abs(nodes.at("n:3").get_capacitance() - 1.5e-9) < 1e-15, "node floor applied before summing duplicate CAP records");
    require(std::abs(nodes.at("n:4").get_capacitance() - .002) < 1e-15, "positive extracted capacitance changed");
    require(std::abs(nodes.at("n:6").get_capacitance() - 5e-7) < 1e-15, "sub-aF positive capacitance was inflated");
    double wire_cap = 0.;
    for (const auto& [name, node] : nodes)
      wire_cap += node.get_capacitance();
    require(std::abs(wire_cap - .0020005065) < 1e-15, "incorrect imported wire capacitance or repeated-read accumulation");
    const std::array<double, 7> expected_resistances{.01, .01, .01, .01, .01, 10., .1};
    for (std::size_t index = 0; index < expected_resistances.size(); ++index)
      require(std::abs(net.get_resistor_list()[index].get_resistance() - expected_resistances[index]) < 1e-12,
              "extracted resistance floor was not applied in physical ohms");
  }
}

void checkConnectivity(const std::filesystem::path& file)
{
  std::ofstream(file) << R"(*SPEF "IEEE 1481-1999"
*DESIGN "probe"
*DIVIDER /
*DELIMITER :
*BUS_DELIMITER [ ]
*T_UNIT 1 NS
*C_UNIT 1 PF
*R_UNIT 1 OHM
*L_UNIT 1 HENRY
*D_NET n 0.02
*CONN
*P in I
*I removed:A I
*CAP
1 in 0.01
2 removed:A 0.01
*RES
1 in removed:A 20
*END
)";
  require(dmInst->readSpef(file.string()), "stale SPEF fixture failed to parse");
  ista::Network network;
  network.nets()["n"].set_pin_name_list({"in", "block/load:A"});
  network.pins()["in"].set_is_port(true);
  network.pins()["block/load:A"].set_pin_name("A");
  ista::Parasitics parasitics;
  ista::ReadParasitics reader(parasitics, network);
  reader.read();
  require(parasitics.nets().empty(), "SPEF referencing a removed ECO pin was accepted");

  auto text = [&] {
    std::ifstream in(file);
    return std::string(std::istreambuf_iterator<char>(in), {});
  }();
  for (size_t pos = 0; (pos = text.find("removed:A", pos)) != std::string::npos; pos += 12)
    text.replace(pos, 9, "block/load/A");
  std::ofstream(file) << text;
  require(dmInst->readSpef(file.string()), "hierarchical SPEF fixture failed to parse");
  reader.read();
  require(parasitics.nets().contains("n"), "valid hierarchical pin separator was rejected");
  // Linking an assign can choose an internal net name while extraction keeps
  // the top-level port alias as *D_NET. All terminals still have to match.
  auto extracted = network.nets().extract("n");
  extracted.key() = "internal";
  network.nets().insert(std::move(extracted));
  text.replace(text.find("*D_NET n "), 9, "*D_NET in ");
  std::ofstream(file) << text;
  require(dmInst->readSpef(file.string()), "port-alias SPEF fixture failed to parse");
  network.pins()["in"].set_net_name("internal");
  reader.read();
  require(parasitics.nets().contains("internal") && !parasitics.nets().contains("in"), "top-level alias discarded a valid extracted RC network");
  require(parasitics.nets().at("internal").get_net_name() == "internal" && parasitics.nets().at("internal").get_resistor_list().size() == 1,
          "alias annotation changed the RC topology or lookup identity");
  network.nets()["internal"].set_pin_name_list({"in"});
  reader.read();
  require(parasitics.nets().empty(), "SPEF pin moved to another net retained stale parasitics");
}

void checkEscapedNamesAndCustomDelimiter(const std::filesystem::path& file)
{
  const auto run_case = [&](char delim) {
    const std::string d(1, delim);
    std::ofstream out(file);
    out << "*SPEF \"IEEE 1481-1998\"\n"
           "*DESIGN \"escape_test\"\n"
           "*DIVIDER /\n"
           "*DELIMITER "
        << d
        << "\n"
           "*BUS_DELIMITER [ ]\n"
           "*T_UNIT 1.0 PS\n"
           "*C_UNIT 1.0 FF\n"
           "*R_UNIT 1.0 OHM\n"
           "*L_UNIT 1.0 UH\n"
           "*NAME_MAP\n"
           "*1 data\\[0\\]\n"
           "*2 data[0]\n"
           "*3 scalar_inst\n"
           "*4 bus_inst\n"
           "*PORTS\n"
           "port\\[0\\] I\n"
           "port[0] I\n"
           "*D_NET *1 11.0\n"
           "*CONN\n"
           "*P port\\[0\\] I\n"
           "*I *3"
        << d
        << "D\\[0\\] I\n"
           "*CAP\n"
           "1 port\\[0\\] 4.0\n"
           "2 *3"
        << d
        << "D\\[0\\] 7.0\n"
           "*RES\n"
           "1 port\\[0\\] *3"
        << d
        << "D\\[0\\] 10.0\n"
           "*END\n"
           "*D_NET *2 29.0\n"
           "*CONN\n"
           "*P port[0] I\n"
           "*I *4"
        << d
        << "D[0] I\n"
           "*CAP\n"
           "1 port[0] 13.0\n"
           "2 *4"
        << d
        << "D[0] 16.0\n"
           "*RES\n"
           "1 port[0] *4"
        << d
        << "D[0] 20.0\n"
           "*END\n";
    out.close();

    spef::SpefReader reader;
    require(reader.read(file.string()), "escaped SPEF fixture failed to parse");
    reader.expandName();
    const auto* spef_file = reader.getSpefFile();
    require(spef_file != nullptr && spef_file->nets.size() == 2, "expected 2 nets in escaped SPEF fixture");
    require(spef_file->ports.size() == 2 && spef_file->ports[0].name == "port\\[0\\]" && spef_file->ports[1].name == "port[0]",
            "escaped port name collided with bus port");
    require(spef_file->nets[0].name == "data\\[0\\]" && spef_file->nets[1].name == "data[0]", "escaped scalar net collided with bus bit net");
    require(spef_file->nets[0].conns.size() == 2 && spef_file->nets[0].conns[1].pin_port_name == ("scalar_inst" + d + "D\\[0\\]"),
            "escaped instance pin expansion dropped suffix or escape");
    require(spef_file->nets[1].conns.size() == 2 && spef_file->nets[1].conns[1].pin_port_name == ("bus_inst" + d + "D[0]"),
            "bus instance pin expansion changed name");
    require(spef_file->nets[0].caps.size() == 2 && spef_file->nets[0].caps[0].node1 == "port\\[0\\]"
                && spef_file->nets[0].caps[1].node1 == ("scalar_inst" + d + "D\\[0\\]"),
            "escaped cap nodes did not preserve escapes or delimiter");
    require(spef_file->nets[0].ress.size() == 1 && spef_file->nets[0].ress[0].node1 == "port\\[0\\]"
                && spef_file->nets[0].ress[0].node2 == ("scalar_inst" + d + "D\\[0\\]"),
            "escaped res nodes did not preserve escapes or delimiter");
    require(
        spef_file->nets[1].caps.size() == 2 && spef_file->nets[1].caps[0].node1 == "port[0]" && spef_file->nets[1].caps[1].node1 == ("bus_inst" + d + "D[0]"),
        "bus cap nodes changed name");
    require(
        spef_file->nets[1].ress.size() == 1 && spef_file->nets[1].ress[0].node1 == "port[0]" && spef_file->nets[1].ress[0].node2 == ("bus_inst" + d + "D[0]"),
        "bus res nodes changed name");
  };
  run_case(':');
  run_case('|');
}

void checkEscapedNetworkMatching(const std::filesystem::path& file)
{
  // iRCX escapes embedded brackets such as Memory[0]_7__reg_p as
  // Memory\[0\]_7__reg_p in SPEF while iDB stores the unescaped Verilog name.
  // Exact matches must still win when both data\[0\] and data[0] exist.
  std::ofstream(file) << R"(*SPEF "IEEE 1481-1999"
*DESIGN "probe"
*DIVIDER /
*DELIMITER :
*BUS_DELIMITER [ ]
*T_UNIT 1 NS
*C_UNIT 1 FF
*R_UNIT 1 OHM
*L_UNIT 1 HENRY
*NAME_MAP
*1 icache\.data_0_ext\.Memory\[0\]_0_
*2 icache\.tag_ext\.Memory\[0\]_7__reg_p
*3 data\[0\]
*4 data[0]
*D_NET *1 18.0
*CONN
*P in I
*I *2:D I
*CAP
1 in 6.0
2 *1:1 4.0
3 *2:D 8.0
*RES
1 in *1:1 12.0
2 *1:1 *2:D 15.0
*END
*D_NET *3 10.0
*CONN
*P in I
*I drv:Y O
*CAP
1 in 4.0
2 drv:Y 6.0
*RES
1 in drv:Y 5.0
*END
*D_NET *4 20.0
*CONN
*P in I
*I bus_drv:Y O
*CAP
1 in 9.0
2 bus_drv:Y 11.0
*RES
1 in bus_drv:Y 7.0
*END
)";
  require(dmInst->readSpef(file.string()), "escaped network SPEF fixture failed to parse");
  ista::Network network;
  const std::string unescaped_net = "icache.data_0_ext.Memory[0]_0_";
  const std::string unescaped_pin = "icache.tag_ext.Memory[0]_7__reg_p:D";
  network.nets()[unescaped_net].set_pin_name_list({"in", unescaped_pin});
  network.nets()[R"(data\[0\])"].set_pin_name_list({"in", "drv:Y"});
  network.nets()["data[0]"].set_pin_name_list({"in", "bus_drv:Y"});
  ista::Parasitics parasitics;
  ista::ReadParasitics reader(parasitics, network);
  reader.read();

  require(parasitics.nets().contains(unescaped_net), "escaped SPEF net failed to resolve to unescaped timing net");
  auto& mem_net = parasitics.nets().at(unescaped_net);
  require(mem_net.get_node_map().contains(unescaped_pin), "escaped SPEF terminal was not aliased to network pin name");
  require(std::abs(mem_net.get_node_map().at(unescaped_pin).get_capacitance() - 0.008) < 1e-12,
          "escaped SPEF terminal capacitance was not accumulated onto network pin");
  require(mem_net.get_resistor_list().size() == 2 && mem_net.get_resistor_list()[1].get_sink_node() == unescaped_pin,
          "escaped SPEF resistor sink was not aliased to network pin");

  require(parasitics.nets().contains(R"(data\[0\])") && parasitics.nets().contains("data[0]"), "exact-match escaped scalar net collided with bus bit net");
  require(std::abs(parasitics.nets().at(R"(data\[0\])").get_lumped_capacitance() - 0.010) < 1e-12
              && std::abs(parasitics.nets().at("data[0]").get_lumped_capacitance() - 0.020) < 1e-12,
          "exact-match escaped scalar net and bus bit net swapped parasitics");

  // A genuinely stale escaped pin must still be rejected.
  network.nets()[unescaped_net].set_pin_name_list({"in"});
  reader.read();
  require(!parasitics.nets().contains(unescaped_net), "stale escaped SPEF pin was incorrectly accepted");
}
}  // namespace

int main()
{
  const auto directory = std::filesystem::temp_directory_path() / ("ista-read-parasitics-" + std::to_string(getpid()));
  std::filesystem::create_directories(directory);
  try {
    checkImport(directory / "net.spef", "1 FF", "1 OHM");
    checkImport(directory / "net.spef", "0.001 PF", "0.001 KOHM");
    checkImport(directory / "net.spef", "1 FF", "1 KOHM", 1000.);
    checkConnectivity(directory / "stale.spef");
    checkEscapedNamesAndCustomDelimiter(directory / "brackets.spef");
    checkEscapedNetworkMatching(directory / "escaped_network.spef");
  } catch (...) {
    std::filesystem::remove_all(directory);
    throw;
  }
  std::filesystem::remove_all(directory);
}
