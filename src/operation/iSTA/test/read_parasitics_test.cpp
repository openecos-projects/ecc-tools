#include <map>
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
  // sum without adding charge to zero-capacitance or resistor-only nodes.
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
  const std::array<double, 7> resistances{1e-8, 0., .001, .009, .01, 10., .1};
  for (std::size_t index = 0; index < resistances.size(); ++index)
    output << index + 1 << ' ' << resistor_nodes[index] << ' ' << resistor_nodes[index + 1] << ' ' << resistances[index] / resistance_scale << '\n';
  output << "*END\n";
  output.close();
  dmInst->get_config().set_spef_path(file.string());
  require(dmInst->readSpef(file.string()), "SPEF fixture failed to parse");
  ista::Parasitics parasitics;
  ista::Network network;
  network.nets()["n"].set_pin_name_list({"in", "load:A"});
  ista::ReadParasitics reader(parasitics, network);
  for (int pass = 0; pass < 2; ++pass) {
    reader.read();
    auto& net = parasitics.nets().at("n");
    const auto caps=net.nodeCapacitances();
    const std::map<std::string,ista::RcNodeId> ids{{"in",0},{"load:A",1},{"n:1",2},{"n:2",3},{"n:3",4},{"n:4",5},{"n:5",6},{"n:6",7}};
    require(net.node_count() == 8 && net.resistors().size() == 7, "import changed RC topology");
    for (const auto* name : {"in", "n:2", "n:5", "load:A"})
      require(caps.at(ids.at(name)) == 0., "missing or nonpositive node capacitance acquired artificial charge");
    require(std::abs(caps.at(ids.at("n:1")) - 5e-10) < 1e-15, "small positive node capacitance was inflated");
    require(std::abs(caps.at(ids.at("n:3")) - 1.5e-9) < 1e-15, "duplicate CAP records were not summed");
    require(std::abs(caps.at(ids.at("n:4")) - .002) < 1e-15, "positive extracted capacitance changed");
    require(std::abs(caps.at(ids.at("n:6")) - 5e-7) < 1e-15, "sub-aF positive capacitance was inflated");
    double wire_cap = 0.;
    for (const double cap : caps) wire_cap += cap;
    require(std::abs(wire_cap - .002000502) < 1e-15, "incorrect imported wire capacitance or repeated-read accumulation");
    const std::array<double, 7> expected_resistances{1e-8, 0., .001, .009, .01, 10., .1};
    for (std::size_t index = 0; index < expected_resistances.size(); ++index)
      require(std::abs(net.resistors()[index].get_resistance() - expected_resistances[index]) < 1e-12,
              "physical resistance changed during unit conversion");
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
  network.pins()["block/load:A"].set_pin_name(network.strings(), "A");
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
  network.pins()["in"].set_net_name(network.strings(), "internal");
  reader.read();
  require(parasitics.nets().contains("internal") && !parasitics.nets().contains("in"), "top-level alias discarded a valid extracted RC network");
  require(parasitics.nets().at("internal").get_net_name() == "internal" && parasitics.nets().at("internal").resistors().size() == 1,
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
  require(mem_net.pinNode(unescaped_pin) != ista::kRcGround, "escaped SPEF terminal was not aliased to network pin name");
  require(std::abs(mem_net.nodeCapacitances().at(mem_net.pinNode(unescaped_pin)) - 0.008) < 1e-12,
          "escaped SPEF terminal capacitance was not accumulated onto network pin");
  require(mem_net.resistors().size() == 2 && mem_net.resistors()[1].v == mem_net.pinNode(unescaped_pin),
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

void checkTerminalBinding(const std::filesystem::path& file)
{
  ista::Network network;
  network.nets()["top[0]/net"].set_pin_name_list({"in", "q[0]_reg:D"});
  network.nets()["other"].set_pin_name_list({"bad:D"});
  network.pins()["in"].set_is_port(true);
  network.pins()["q[0]_reg:D"].set_net_name(network.strings(), "top[0]/net");
  network.pins()["bad:D"].set_net_name(network.strings(), "other");
  ista::Parasitics parasitics;
  ista::ReadParasitics reader(parasitics, network);
  const auto read = [&](const std::string& conn, const std::string& cap, const std::string& res) {
    std::ofstream(file) << R"(*SPEF "IEEE 1481-1999"
*DESIGN "probe"
*DIVIDER /
*DELIMITER |
*BUS_DELIMITER []
*C_UNIT 1 FF
*R_UNIT 1 OHM
*NAME_MAP
*1 top\[0\]/net
*2 q\[0\]_reg
*PORTS
in I
*D_NET *1 21
)" << conn << "*CAP\n1 in 10\n2 "
                        << cap << " 8\n3 bad|D *1|1 3\n*RES\n1 in *1|1 30\n2 " << res << " 40\n*END\n";
    require(dmInst->readSpef(file.string()), "cannot parse terminal fixture");
    reader.read();
  };
  for (const auto* conn : {"*CONN\n*P in I\n*I *2|D I\n", "", "*CONN\n*P in I\n*I bad|D I\n"}) {
    read(conn, "q[0]_reg|D", "*1|1 *2|D");
    require(parasitics.nets().size() == 1, "valid mapped RC endpoints were discarded");
    auto& net = parasitics.nets().at("top[0]/net");
    const auto caps = net.nodeCapacitances();
    require(net.node_count() == 3 && std::abs(caps.at(net.pinNode("q[0]_reg:D")) - .008) < 1e-12,
            "mixed direct/mapped pins did not receive the same node capacitance");
    auto& resistors = net.resistors();
    require(resistors.size() == 2 && resistors.back().v == net.pinNode("q[0]_reg:D") && std::abs(caps.at(resistors.front().v) - .003) < 1e-12,
            "resistor or reversed coupling was bound to a foreign node");
  }
  const std::string conn = "*CONN\n*P in I\n*I *2|D I\n";
  read(conn, "bad|D", "*1|1 *2|D");
  require(parasitics.nets().empty(), "foreign ground CAP was accepted");
  read(conn, "*2|D", "*1|1 bad|D");
  require(parasitics.nets().empty(), "foreign resistor endpoint was accepted");
  read(conn, "*2|D", "*1|2 *2|D");
  require(parasitics.nets().contains("top[0]/net") && parasitics.nets().at("top[0]/net").resistors().size() == 2,
          "broken branches must retain their resistors for balanced delay");
  read("*CONN\n*P in I\n*I bad|D I\n", "*2|D", "*1|2 *2|D");
  require(parasitics.nets().empty(), "incomplete resistors cannot establish conflicting terminal identity");
  read(conn, "*2|D", "*1|1 *2x|D");
  require(parasitics.nets().empty(), "malformed map index was partially consumed");
  read(conn, "*2|D", "*1|1 *99|D");
  require(parasitics.nets().empty(), "unknown map index was accepted");
  read(conn, "*2|D", R"(*1|1 q[0]_reg\/D)");
  require(parasitics.nets().empty(), "escaped slash was used as a pin boundary");
  read("*CONN\n*P in I\n*I q[0]_reg\\/D I\n", R"(q[0]_reg\/D)", R"(*1|1 q[0]_reg\/D)");
  require(parasitics.nets().contains("top[0]/net")
              && parasitics.nets().at("top[0]/net").resistors().back().v == parasitics.nets().at("top[0]/net").pinNode("q[0]_reg:D"),
          "a complete instance path confirmed by CONN was rejected");
  read(conn, "*2|D", "*1|1 *2|D 40\n3 *1|7 *1|8");
  auto& island = parasitics.nets().at("top[0]/net");
  require(island.resistors().size() == 3 && island.node_count() == 5, "floating resistor island was lost during import");
  read(conn + "*N *1|7 *C 2 3\n*N *1|1 *C 4 5\n", "*2|D", "*1|1 *2|D");
  auto& located = parasitics.nets().at("top[0]/net");
  require(located.node_count() == 3 && located.resistors()[0].v == located.resistors()[1].u,
          "an unused coordinate created a floating RC node or a connected node lost its identity");

  network.pins()["q[0]_reg:1"].set_net_name(network.strings(), "other");
  read(conn, "*2|D", "*1|1 *2|D 40\n3 *1|1 *2|1");
  require(parasitics.nets().empty(), "foreign numeric pin was mistaken for a wire node");

  auto linked = network.nets().extract("top[0]/net");
  linked.key() = "physical";
  network.nets().insert(std::move(linked));
  network.pins()["q[0]_reg:D"].set_net_name(network.strings(), "physical");
  network.setNetSegments({{"top[0]/net", {"top[0]/net", "top[0]/", "physical", {}, {}}}});
  read(conn, "*2|D", "*1|1 *2|D");
  require(parasitics.nets().contains("physical"), "verified hierarchical net alias was discarded");
}

void checkNetIdentity(const std::filesystem::path& file)
{
  ista::Network network;
  network.nets()["data[0]"].set_pin_name_list({"in", "b:D"});
  network.nets()[R"(data\[0\])"].set_pin_name_list({"in2", "s:D"});
  ista::Parasitics parasitics;
  ista::ReadParasitics reader(parasitics, network);
  const auto section = [](const std::string& name, const std::string& port, const std::string& pin, int cap) {
    return "*D_NET " + name + " " + std::to_string(cap) + "\n*CONN\n*P " + port + " I\n*I " + pin + " I\n*CAP\n1 x:1 " + std::to_string(cap) + "\n*RES\n1 "
           + port + " x:1 20\n2 x:1 " + pin + " 80\n*END\n";
  };
  const auto read = [&](const std::string& body) {
    std::ofstream(file) << R"(*SPEF "IEEE 1481-1999"
*DESIGN "probe"
*DIVIDER /
*DELIMITER :
*BUS_DELIMITER [ ]
*C_UNIT 1 FF
*R_UNIT 1 OHM
*NAME_MAP
*1 data[0]
*2 data\[0\]
*3 data\[\0\]
*4 \data\[0\]
)" << body;
    require(dmInst->readSpef(file.string()), "cannot parse net identity fixture");
    reader.read();
  };
  for (bool mapped : {false, true}) {
    const auto bus = mapped ? "*1" : "data[0]";
    const auto scalar = mapped ? "*2" : R"(data\[0\])";
    read(section(bus, "in", "b:D", 20) + section(scalar, "in2", "s:D", 21));
    require(parasitics.nets().size() == 2 && std::abs(parasitics.nets().at(R"(data\[0\])").get_lumped_capacitance() - .021) < 1e-12,
            "bus bit and escaped scalar were merged");
    read(section(scalar, "in", "b:D", 20) + section(bus, "in2", "s:D", 21));
    require(parasitics.nets().empty(), "exact name conflict incorrectly retried another spelling");
  }
  for (const auto& name : {R"(data\[0\])", "*3"}) {
    read(section(name, "in", "b:D", 20));
    require(parasitics.nets().contains("data[0]"), "ordinary bracket escapes were read as a literal scalar");
  }
  network.nets().erase(R"(data\[0\])");
  read(section("*4", "in", "b:D", 20));
  require(parasitics.nets().empty(), "combined two incompatible decodings of one map entry");
  const auto a = section("*1", "in", "b:D", 21);
  const auto b = section(R"(data\[0\])", "in", "b:D", 71);
  for (const auto& body : {a + b, b + a}) {
    read(body);
    auto& net = parasitics.nets().at("data[0]");
    auto& resistors = net.resistors();
    require(std::abs(net.get_lumped_capacitance() - .092) < 1e-12 && net.node_count() == 4 && resistors.size() == 4 && resistors[0].v != resistors[2].v,
            "repeated sections overwrote RC or shorted independent internal nodes");
  }

  // A flattened bus bit can also be reached through a scalar spelling.
  // Unlike compatible sections above, these describe different loads.
  network.nets()["data[0]"].set_pin_name_list({"in", "b:D", "s:D"});
  const auto alias = section("*2", "in", "s:D", 32);
  const auto checkWinner = [&](const std::string& body, double expected) {
    read(body);
    auto& net = parasitics.nets().at("data[0]");
    require(std::abs(net.get_lumped_capacitance() - expected) < 1e-12 && net.pinNode("b:D") != ista::kRcGround && net.pinNode("s:D") == ista::kRcGround,
            "a conflicting alias displaced the exact net or its compatible sections");
  };
  checkWinner(alias + a, .021);
  checkWinner(a + alias, .021);
  checkWinner(alias + b + a, .092);
  checkWinner(a + b + alias, .092);
  const auto conflict = section("data[0]", "in", "s:D", 45);
  for (const auto& body : {a + conflict, conflict + a, alias + conflict + a}) {
    read(body);
    require(parasitics.nets().empty(), "equally strong conflicting sections were bound by file order");
  }
  read(section("*1", "in", "removed:D", 22) + alias);
  require(parasitics.nets().at("data[0]").pinNode("s:D") != ista::kRcGround, "a stale exact section blocked a valid fallback");
}

void checkMappedBackslashes(const std::filesystem::path& file)
{
  ista::Network network;
  ista::Parasitics parasitics;
  ista::ReadParasitics reader(parasitics, network);
  const auto read = [&](const std::string& net, const std::string& instance) {
    const auto pin = instance + "|A";
    std::ofstream(file) << R"(*SPEF "IEEE 1481-1999"
*DESIGN "probe"
*DIVIDER /
*DELIMITER |
*BUS_DELIMITER []
*C_UNIT 1 FF
*R_UNIT 1 OHM
*NAME_MAP
*1 lone\2
*2 cell\3
*3 lone2
*4 cell3
*D_NET )" << net << " 8\n*CONN\n*P in I\n*I "
                        << pin << " I\n*CAP\n1 " << pin << " 8\n*RES\n1 in " << pin << " 15\n*END\n";
    require(dmInst->readSpef(file.string()), "cannot parse literal backslash fixture");
    reader.read();
  };
  const std::string literal = R"(lone\2)";
  const std::string sink = R"(cell\3:A)";
  network.nets()[literal].set_pin_name_list({"in", sink});
  read("*1", "*2");
  require(parasitics.nets().contains(literal), "mapped net lost the only linked spelling");
  auto& net = parasitics.nets().at(literal);
  require(net.resistors().at(0).v == net.pinNode(sink) && std::abs(net.nodeCapacitances().at(net.pinNode(sink)) - .008) < 1e-12,
          "mapped pin fallback did not reach all RC endpoints");
  read("*3", "*2");
  require(parasitics.nets().empty(), "an unrelated map entry borrowed a net's backslash");
  read("*1", "*4");
  require(parasitics.nets().empty(), "an unrelated map entry borrowed a pin's backslash");
  network.nets()["lone2"].set_pin_name_list({"in", "cell3:A"});
  read("*1", "*2");
  require(parasitics.nets().contains("lone2"), "literal spelling displaced a linked mapped name");
  read(literal, R"(cell\3)");
  require(parasitics.nets().contains(literal), "a direct name was decoded as a map value");
}

void checkReaderRecovery(const std::filesystem::path& file)
{
  std::ofstream(file) << "*SPEF \"IEEE 1481-1999\"\n*DESIGN \"probe\"\n*BUS_DELIMITER\n";
  spef::SpefReader reader;
  require(!reader.read(file.string()), "an empty bus delimiter must fail parsing");
  std::ofstream(file) << "*BUS_DELIMITER /* interrupted header\n";
  require(!reader.read(file.string()), "an incomplete header must fail parsing");
  std::ofstream(file) << "*SPEF \"IEEE 1481-1999\"\n*D_NET recovered 0\n*END\n";
  require(reader.read(file.string()) && reader.getSpefFile()->nets.size() == 1 && reader.getSpefFile()->nets.front().name == "recovered",
          "lexer state from a failed parse affected the next SPEF file");
}

void checkMappedIdentifiers(const std::filesystem::path& file)
{
  ista::Network network;
  network.nets()["n<2>"].set_pin_name_list({"blk/u:Y", "cell.foo:A"});
  std::ofstream(file) << R"(*SPEF "IEEE 1481-1999"
*DESIGN "probe"
*DIVIDER .
*DELIMITER |
*BUS_DELIMITER <>
*C_UNIT 1 FF
*R_UNIT 1 OHM
*NAME_MAP
*1 n<2>
*2 blk.u
*3 cell.foo
*D_NET *1 8
*CONN
*I *2|Y O
*I *3|A I
*CAP
1 *3|A 8
*RES
1 *2|Y *3|A 15
*END
)";
  require(dmInst->readSpef(file.string()), "cannot parse mapped hierarchy fixture");
  ista::Parasitics parasitics;
  ista::ReadParasitics(parasitics, network).read();
  require(parasitics.nets().contains("n<2>"), "a mapped identifier was prematurely converted to a bus bit or a hierarchy path");
  const auto& net = parasitics.nets().at("n<2>");
  const auto& resistor = net.resistors().at(0);
  require(resistor.u == net.pinNode("blk/u:Y") && resistor.v == net.pinNode("cell.foo:A"), "mapped hierarchy or literal dot lost");
}

void checkNameSources(const std::filesystem::path& file)
{
  std::ofstream(file) << R"(*SPEF "IEEE 1481-1999"
*DESIGN "probe"
*DIVIDER /
*DELIMITER :
*BUS_DELIMITER < >
*C_UNIT 1 FF
*R_UNIT 1 OHM
*NAME_MAP
*1 p\lain
*2 cell\:u
*3 in<0>
*PORTS
*3 I
*D_NET *1 10
*CONN
*P *3 I
*I *2:A I
*CAP
1 *3 4
2 cell\:u:A 3
3 *1:1 other:7 3
*END
*D_NET p\lain 11
*CONN
*I *2:A I
*END
*D_NET bit\<0\> 12
*END
*D_NET n\:part 13
*END
*D_NET n:part 14
*END
*D_NET n\\x 15
*END
*D_NET pin 16
*CONN
*I *2:\B I
*END
)";
  require(dmInst->readSpef(file.string()), "cannot parse direct and mapped names");
  auto* spef = dmInst->get_spef_reader();
  spef->expandName();
  const auto& port = spef->getSpefFile()->ports.at(0);
  require(port.name == "in<0>" && port.origin.mapped_prefix_length == port.name.size(), "lost mapped port identity on repeated expansion");
  ista::Network network;
  network.nets()["plain"].set_pin_name_list({"in[0]", "cell:u:A"});
  network.nets()["pin"].set_pin_name_list({"cell:u:B"});
  for (const auto* name : {"bit[0]", "n:part", R"(n\x)"})
    network.nets()[name].set_pin_name_list({});
  ista::Parasitics parasitics;
  ista::ReadParasitics(parasitics, network).read();
  require(parasitics.nets().size() == 3 && parasitics.nets().contains(R"(n\x)") && parasitics.nets().contains("n:part"),
          "literal separator, alternate bus syntax or backslash changed identity");
  const auto& net = parasitics.nets().at("plain");
  const auto& coupling = net.capacitors().at(2);
  require(net.pinNode("in[0]") != ista::kRcGround && net.pinNode("cell:u:A") != ista::kRcGround && net.node_count() == 3 && coupling.u != net.pinNode("in[0]")
              && coupling.u != net.pinNode("cell:u:A") && coupling.v == ista::kRcExternal,
          "coupling-only local node, literal colon or mapped port was misidentified");
  require(std::abs(net.nodeCapacitances().at(coupling.u) - .003) < 1e-12, "coupling-only node lost its capacitance");
}
}  // namespace

void checkInputOwnership(const std::filesystem::path& file)
{
  checkImport(file, "1 FF", "1 OHM");
  ista::Network network;
  network.nets()["n"].set_pin_name_list({"in", "load:A"});
  const auto* reader = dmInst->get_spef_reader();
  require(reader && reader->getSpefFile(), "platform did not retain parsed SPEF");
  const auto* input = reader->getSpefFile();
  std::filesystem::remove(file);
  ista::Parasitics converted;
  ista::ReadParasitics(converted, network).read();
  require(dmInst->get_spef_reader() == reader && reader->getSpefFile() == input, "STA replaced the platform SPEF reader");
  require(input->nets.size() == 1 && input->nets.front().name == "n" && input->nets.front().ress.size() == 7
              && input->nets.front().caps.at(5).res_or_cap == 2. && reader->getSpefCapUnit() == "1 FF",
          "STA consumed or rescaled the shared SPEF input");
  require(converted.get_spef_file_path() == file.string() && converted.get_capacitive_unit() == "1 PF"
              && converted.get_resistance_unit() == "1 OHM",
          "compact parasitics lost input provenance or normalized units");
  auto copy = converted;
  copy.nets().at("n").setGroundCapacitance(5,9.);
  dmInst->resetData();
  const auto& net = converted.nets().at("n");
  const auto caps=net.nodeCapacitances();
  require(net.pinNode("load:A") != ista::kRcGround && net.node_count() == 8
              && std::abs(caps.at(5) - .002) < 1e-15,
          "converted node identity or values depended on input/copy lifetime");
  const auto& resistors = converted.nets().at("n").resistors();
  require(resistors.size() == 7, "input release changed converted resistors");
  auto independent = converted;
  require(independent.nets().at("n").resistors().front().u == 0,
          "converted resistor endpoints depended on input lifetime");
}

void checkMergedCoupling(const std::filesystem::path& file)
{
  // The second section adds a node before the first in lexical order. Both
  // external references must see the final numbering regardless of file order.
  const std::string header = R"(*SPEF "IEEE 1481-1999"
*DIVIDER /
*DELIMITER |
*C_UNIT 1 PF
*R_UNIT 1 OHM
*NAME_MAP
*1 victim
*2 aggressor
)";
  const std::string first = R"(*D_NET *1 0.1
*CAP
1 *1|9 0.1
*RES
1 src *1|9 1
2 *1|9 dst 2
*END
)";
  const std::string other = R"(*D_NET *2 0.3
*CAP
1 *1|9 *2|3 0.1
2 *2|3 *1|1 0.2
*RES
1 out *2|3 3
*END
)";
  const std::string second = R"(*D_NET *1 0.2
*CAP
1 *1|1 0.2
*RES
1 src *1|1 4
2 *1|1 dst 5
*END
)";
  ista::Network network;
  network.nets()["victim"].set_pin_name_list({"src", "dst"});
  network.nets()["aggressor"].set_pin_name_list({"out"});
  for (const auto& body : {other + first + second, first + other + second, first + second + other}) {
    std::ofstream(file) << header << body;
    require(dmInst->readSpef(file.string()), "cannot load repeated coupled sections");
    ista::Parasitics output;
    ista::ReadParasitics(output, network).read();
    const auto& victim = output.nets().at("victim");
    const auto& aggressor = output.nets().at("aggressor");
    require(victim.node_count() == 4 && victim.resistors().size() == 4 && aggressor.node_count() == 2, "coupled sections changed local topology");
    for (std::size_t i = 0; i < 2; ++i) {
      const auto& branch = aggressor.capacitors().at(i);
      require(branch.u == aggressor.resistors()[0].v && (branch.v & ista::kRcExternal) && branch.v != ista::kRcGround,
              "reversed coupling lost its local endpoint");
      const auto& ref = aggressor.externalNodes().at(branch.v & ~ista::kRcExternal);
      require(aggressor.netName(ref.net) == "victim" && ref.node == victim.resistors()[2 * i].v, "coupling used a pre-merge node ID");
    }
    require(std::abs(aggressor.totalCapacitance() - .3) < 1e-12, "local coupling capacitance counted twice");
  }
}

void checkCompactContract(const std::filesystem::path& file)
{
  dmInst->resetData();
  std::ofstream(file) << R"(*SPEF "IEEE 1481-1999"
*DIVIDER /
*DELIMITER :
*C_UNIT 1 PF
*R_UNIT 1 OHM
*D_NET first 0.7
*CONN
*P source I
*P load O
*CAP
1 first:7 0.1
2 first:7 second:9 0.2
3 source first:7 0.05
*RES
1 source first:7 10
2 first:7 load 20
*END
*D_NET second 0.5
*CONN
*P other I
*P sink O
*CAP
1 second:9 0.3
2 second:9 first:7 0.2
*RES
1 other second:9 30
2 second:9 sink 40
*END
)";
  ista::Network network;
  network.nets()["first"].set_pin_name_list({"source","load"});
  network.nets()["second"].set_pin_name_list({"other","sink"});
  dmInst->get_config().set_spef_path(file.string());
  ista::Parasitics output;
  ista::ReadParasitics reader(output, network);
  reader.read();
  require(output.nets().empty(), "a configured path alone triggered SPEF parsing");
  require(dmInst->readSpef(file.string()), "compact SPEF failed to parse");
  reader.read();
  require(output.nets().size()==2,"compact import lost a net");
  const auto& first=output.nets().at("first");
  const auto& second=output.nets().at("second");
  require(first.node_count()==3 && first.pins().size()==2,"foreign/internal nodes entered pin bindings or local graph");
  require(first.capacitors().size()==3 && first.capacitors()[0].v==ista::kRcGround,"ground branch was not preserved");
  const auto& coupling=first.capacitors()[1];
  require((coupling.v & ista::kRcExternal) && coupling.v!=ista::kRcGround,"coupling endpoint was collapsed into ground");
  const auto& endpoint=first.externalNodes().at(coupling.v & ~ista::kRcExternal);
  require(first.netName(endpoint.net)=="second" && endpoint.node==second.resistors()[0].v,"forward coupling identity was not resolved");
  const auto& backward=second.externalNodes().at(second.capacitors()[1].v & ~ista::kRcExternal);
  require(second.netName(backward.net)=="first" && backward.node==first.resistors()[0].v,"backward coupling identity changed");
  require(network.strings().size()==7,"internal SPEF names survived import in the session string table");
  require(std::abs(first.nodeCapacitances()[first.resistors()[0].v]-.35)<1e-15,"analysis adapter changed local coupling load");
  std::ofstream(file) << "*SPEF \"IEEE 1481-1999\"\n*BUS_DELIMITER\n";
  reader.read();
  require(output.nets().size() == 2, "STA reopened a modified SPEF file");
  require(!dmInst->readSpef(file.string()), "platform deferred invalid SPEF syntax");
  bool failed = false;
  try {
    reader.read();
  } catch (const std::runtime_error&) {
    failed = true;
  }
  require(failed && output.nets().size() == 2 && output.nets().at("first").capacitors().size() == 3,
          "failed SPEF read replaced existing parasitics");

  std::ofstream(file) << "*SPEF \"IEEE 1481-1999\"\n*D_NET first 1\n*RES\n1 source load -1\n*END\n";
  require(dmInst->readSpef(file.string()), "negative resistance fixture failed to parse");
  failed = false;
  try {
    reader.read();
  } catch (const std::invalid_argument&) {
    failed = true;
  }
  require(failed && output.nets().size() == 2 && output.nets().at("first").capacitors().size() == 3,
          "failed conversion committed partial parasitics");
  dmInst->resetData();
  reader.read();
  require(output.nets().empty(), "STA reused parasitics after the platform reader was reset");
  dmInst->get_config().set_spef_path("");
}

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
    checkTerminalBinding(directory / "terminals.spef");
    checkNetIdentity(directory / "identity.spef");
    checkNameSources(directory / "sources.spef");
    checkMappedBackslashes(directory / "mapped_backslashes.spef");
    checkMappedIdentifiers(directory / "mapped_identifiers.spef");
    checkReaderRecovery(directory / "recovery.spef");
    checkInputOwnership(directory / "owned.spef");
    checkCompactContract(directory / "compact.spef");
    checkMergedCoupling(directory / "merged.spef");
  } catch (...) {
    std::filesystem::remove_all(directory);
    throw;
  }
  std::filesystem::remove_all(directory);
}
