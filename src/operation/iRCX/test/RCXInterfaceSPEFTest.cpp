// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include <algorithm>
#include <cfenv>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <sstream>

#include "GzipStream.h"
#include "json.hpp"
#include "support/InterfaceFixture.hpp"

namespace ircx::test {
namespace {

// Parse decimal digits, not doubles: this oracle must not repeat the writer's rounding or accumulate floating-point error.
std::uint64_t parseMicro(std::string value)
{
  const auto dot = value.find('.');
  require(dot != std::string::npos && dot > 0 && value.size() - dot == 7, "not a fixed-six SPEF value: " + value);
  value.erase(dot, 1);
  require(value.find_first_not_of("0123456789") == std::string::npos, "invalid SPEF digits: " + value);
  return std::stoull(value);
}

double expectedTotal(__uint128_t micro)
{
  // Convert the exact decimal sum once, even when the micro-unit count exceeds 2^53.
  std::string digits;
  do {
    digits.push_back(static_cast<char>('0' + micro % 10));
    micro /= 10;
  } while (micro != 0);
  std::reverse(digits.begin(), digits.end());
  return std::stod(digits + "e-6");
}

std::string checkCornerSummary(const std::filesystem::path& path, const nlohmann::json& entry)
{
  ecc::BufferedGzipInput input(path);
  require(input.is_open(), "cannot open " + path.string());
  std::uint64_t nets = 0, grounds = 0, couplings = 0, resistors = 0;
  __uint128_t ground = 0, coupling = 0, resistance = 0;
  std::string section;
  std::string records;
  bool ok = true;
  for (std::string line; input.getline(line, ok);) {
    if (line.starts_with("*D_NET ")) {
      ++nets;
    }
    if (nets != 0) {
      records += line + '\n';
    }
    if (line.starts_with('*')) {
      section = line;
    } else if (!line.empty() && (section == "*CAP" || section == "*RES")) {
      std::istringstream row(line.substr(0, line.find("//")));
      std::string index, node, third, fourth;
      require(bool(row >> index >> node >> third), "incomplete SPEF record: " + line);
      if (section == "*RES") {
        require(bool(row >> fourth), "missing SPEF resistance");
        ++resistors;
        resistance += parseMicro(fourth);
      } else if (row >> fourth) {
        ++couplings;
        coupling += parseMicro(fourth);
      } else {
        ++grounds;
        ground += parseMicro(third);
      }
    }
  }
  require(ok && input.finish(), "incomplete SPEF: " + path.string());
  const nlohmann::json expected = {{"net_count", nets},
                                   {"ground_capacitance_count", grounds},
                                   {"ground_capacitance_ff", expectedTotal(ground)},
                                   {"coupling_capacitance_count", couplings},
                                   {"coupling_capacitance_ff", expectedTotal(coupling)},
                                   {"total_capacitance_ff", expectedTotal(ground + coupling)},
                                   {"resistance_count", resistors},
                                   {"total_resistance_ohm", expectedTotal(resistance)}};
  for (const auto& [key, value] : expected.items()) {
    require(entry.at(key) == value && (!value.is_number_integer() || entry.at(key).is_number_unsigned()),
            path.string() + ": wrong " + key + ", expected " + value.dump() + ", got " + entry.at(key).dump());
  }
  return records;
}

std::vector<std::string> checkSummary(const std::filesystem::path& directory, bool compressed, const std::vector<std::string>& corners = {"TYPICAL_25C"})
{
  const auto summary = nlohmann::json::parse(std::ifstream(directory / "rcx_summary.json"));
  require(summary.at("schema_version").is_number_integer() && summary.at("schema_version") == 1 && summary.at("design") == "interface_test",
          "wrong RCX summary header");
  const auto& entries = summary.at("corners");
  require(entries.is_array() && entries.size() == corners.size(), "wrong number of RCX summary corners");
  std::vector<std::string> records;
  for (std::size_t i = 0; i < corners.size(); ++i) {
    const auto& entry = entries.at(i);
    const auto stem = "interface_test_" + corners[i];
    const auto file = stem + (compressed ? ".spef.gz" : ".spef");
    const auto path = directory / file;
    const auto size = std::filesystem::file_size(path);
    require(entry.at("corner") == corners[i] && entry.at("stem") == stem && entry.at("file") == file && entry.at("compressed") == compressed
                && entry.at("size_bytes").is_number_unsigned() && size > 0 && entry.at("size_bytes") == size,
            "wrong SPEF metadata for " + file);
    records.push_back(checkCornerSummary(path, entry));
  }
  return records;
}

void prepareSummaryNets(int32_t net_count)
{
  auto& database = RCXDM.getDatabase();
  auto& nets = database.get_layout_data().get_net_list();
  auto& topo = database.get_topo_pool();
  auto& corners = database.get_corner_data_list();
  corners.resize(2);
  corners[1].set_corner_name("FAST_0C");
  nets.resize(net_count + 1);
  topo = TopoPool{};
  topo.reserve(net_count + 1, 2 * net_count, net_count);
  for (int32_t i = 0; i <= net_count; ++i) {
    nets[i].set_net_idx(i);
    nets[i].set_net_name("n" + std::to_string(i));
    if (i == net_count) {
      topo.add_net({}, {});
      continue;
    }
    TopoEdge edge(i);
    edge.set_start_node_idx(2 * i);
    edge.set_end_node_idx(2 * i + 1);
    topo.add_net({TopoNode(i), TopoNode(i)}, {edge});
  }
  database.get_rc_data().init(2, net_count + 1, topo);
}

std::vector<std::string> writeAndCheckSummary(const std::filesystem::path& directory, bool compressed = false, int threads = 1)
{
  auto& config = RCXDM.getConfig();
  config.sw_temp_directory_path = directory.string();
  config.compress_spef = compressed;
  config.thread_number = threads;
  const int previous = std::fegetround();
  require(std::fesetround(FE_UPWARD) == 0, "cannot change rounding mode");
  SPEFWriter::getInst().write();
  require(std::fegetround() == FE_UPWARD, "writer did not restore rounding mode");
  std::fesetround(previous);
  return checkSummary(directory, compressed, {"TYPICAL_25C", "FAST_0C"});
}

void checkLargeSummaryTotals()
{
  // Both totals round up. Converting the micro-unit count first loses precision in the first
  // corner, and converting the whole ohms separately loses the fraction in the second.
  prepareSummaryNets(1002);
  auto& rc = RCXDM.getDatabase().get_rc_data();
  for (int32_t i = 0; i < 3; ++i) {
    rc.get_corner_net_resistance_list(CornerNetIdx(0, i))[0] = 9e12;
  }
  rc.get_corner_net_resistance_list(CornerNetIdx(0, 3))[0] = 0.001954;
  for (int32_t i = 0; i < 1001; ++i) {
    rc.get_corner_net_resistance_list(CornerNetIdx(1, i))[0] = 9e12;
  }
  rc.get_corner_net_resistance_list(CornerNetIdx(1, 1001))[0] = 1.1;
  TemporaryDirectory output("ircx-large-totals");
  writeAndCheckSummary(output.path());
}

void checkRoundingBoundaries()
{
  // Use both 512-net chunks. Keep the two opposite rounding errors in separate corner totals.
  prepareSummaryNets(1024);
  struct Sample
  {
    int32_t net;
    double value[2];
    const char* expected;
  };
  constexpr Sample samples[] = {{0, {2.5e-6, 3.5e-6}, "0.000003"},
                                {511, {0.0078125, 0.0078125}, "0.007812"},
                                {512, {0.0234375, 0.0234375}, "0.023438"},
                                {1023, {-0.0, -0.0}, "0.000000"}};
  auto& rc = RCXDM.getDatabase().get_rc_data();
  for (const auto& sample : samples) {
    for (int32_t corner : {0, 1}) {
      const CornerNetIdx index(corner, sample.net);
      // Each endpoint receives half the edge capacitance.
      rc.get_corner_net_ground_capacitance_list(index)[0] = 2 * sample.value[corner];
      rc.get_corner_net_resistance_list(index)[0] = sample.value[corner];
    }
  }
  rc.get_merged_coupling_capacitance_map()[CouplingKey(1, 2)] = {2.5e-6, 3.5e-6};

  for (bool compressed : {false, true}) {
    for (int threads : {1, 4}) {
      TemporaryDirectory output("ircx-rounding");
      const auto records = writeAndCheckSummary(output.path(), compressed, threads);
      for (int32_t corner : {0, 1}) {
        const auto& text = records[corner];
        for (const auto& sample : samples) {
          const double value = sample.value[corner];
          std::ostringstream reference;
          reference << std::fixed << std::setprecision(6) << (value == 0.0 ? 0.0 : value);
          require(reference.str() == sample.expected, "unexpected fixed-six reference for net " + std::to_string(sample.net));
          const auto net = "*" + std::to_string(sample.net + 1);
          if (value > 0.0) {
            const auto caps = "*CAP\n1 " + net + ":1 " + reference.str() + "\n2 " + net + ":2 " + reference.str() + "\n";
            require(text.find(caps) != std::string::npos, "wrong ground CAP rounding on " + net + ", expected " + reference.str());
          }
          const auto res = "*RES\n1 " + net + ":1 " + net + ":2 " + reference.str() + "\n";
          require(text.find(res) != std::string::npos, "wrong RES rounding on " + net + ", expected " + reference.str());
        }
        require(text.find("*CAP\n1 *2:1 *3:1 0.000003\n") != std::string::npos, "wrong coupling CAP rounding");
      }
    }
  }
}

void expectWriteFailure(const std::string& reason)
{
  try {
    SPEFWriter::getInst().write();
  } catch (const std::runtime_error& error) {
    require(std::string(error.what()).find(reason) != std::string::npos, std::string("unexpected SPEF error: ") + error.what());
    return;
  }
  throw std::runtime_error("expected SPEF write failure for " + reason);
}

void checkSummaryPreconditions()
{
  prepareSummaryNets(1);
  TemporaryDirectory output("ircx-summary-validation");
  auto& config = RCXDM.getConfig();
  config.sw_temp_directory_path = output.path().string();
  config.compress_spef = false;
  const auto path = output.path() / "rcx_summary.json";
  std::ofstream(path) << "{}\n";
  auto& corners = RCXDM.getDatabase().get_corner_data_list();
  corners[1].set_corner_name(corners[0].get_corner_name());
  expectWriteFailure("corner name");
  require(std::filesystem::exists(path), "invalid corner names deleted the previous summary");
  corners[1].set_corner_name("FAST_0C");

  // A nonempty directory makes removal fail even when the test runs with elevated permissions.
  std::filesystem::remove(path);
  std::filesystem::create_directory(path);
  std::ofstream(path / "entry") << "keep";
  expectWriteFailure(path.string());
  require(!std::filesystem::exists(output.path() / "interface_test_TYPICAL_25C.spef"), "published a corner despite summary removal failure");
}

void checkStaleSummary()
{
  prepareSummaryNets(1);
  TemporaryDirectory output("ircx-summary-rerun");
  auto& rc = RCXDM.getDatabase().get_rc_data();
  auto& ground = rc.get_corner_net_ground_capacitance_list(CornerNetIdx(0, 0))[0];
  ground = 4e-6;
  const auto records = writeAndCheckSummary(output.path());
  require(records[0].starts_with("*D_NET *1 0.000004\n"), "wrong initial corner capacitance");

  ground = 2.0;
  rc.get_corner_net_resistance_list(CornerNetIdx(1, 0))[0] = -1.0;
  expectWriteFailure("resistance");
  std::ifstream first(output.path() / "interface_test_TYPICAL_25C.spef");
  const std::string text(std::istreambuf_iterator<char>(first), {});
  require(text.find("\n*D_NET *1 2.000000\n") != std::string::npos, "first corner was not updated on rerun");
  require(!std::filesystem::exists(output.path() / "rcx_summary.json"), "stale summary survived a failed rerun");
}

void checkParallelSummary()
{
  // Fill a whole wave (64 x 512), then a partial chunk and a nodeless net that must not emit *D_NET.
  constexpr int32_t kNets = 32770;
  prepareSummaryNets(kNets);
  auto& rc = RCXDM.getDatabase().get_rc_data();
  auto& config = RCXDM.getConfig();
  for (int32_t i = 0; i < kNets; ++i) {
    rc.get_corner_net_ground_capacitance_list(CornerNetIdx(0, i))[0] = 0.24691356;
    rc.get_corner_net_resistance_list(CornerNetIdx(0, i))[0] = 1.23456789;
    // Exact binary ties round in opposite directions. Three maximum resistances overflow a 64-bit micro-ohm sum.
    rc.get_corner_net_ground_capacitance_list(CornerNetIdx(1, i))[0] = 0.015625;
    rc.get_corner_net_resistance_list(CornerNetIdx(1, i))[0] = i < 3 ? 9e12 : 0.00000049;
    if (i % 2 == 0) {
      rc.get_merged_coupling_capacitance_map()[CouplingKey(i, i + 1)] = {0.04567891, 0.0234375};
    }
  }

  std::vector<std::string> serial;
  for (bool compressed : {false, true}) {
    for (int threads : {1, 4}) {
      TemporaryDirectory output("ircx-summary");
      const auto records = writeAndCheckSummary(output.path(), compressed, threads);
      if (serial.empty()) {
        serial = records;
        const auto entries = nlohmann::json::parse(std::ifstream(output.path() / "rcx_summary.json")).at("corners");
        for (const auto& entry : entries) {
          require(entry.at("net_count") == kNets && entry.at("ground_capacitance_count") == 2 * kNets && entry.at("coupling_capacitance_count") == kNets
                      && entry.at("resistance_count") == kNets,
                  "missing or extra SPEF records");
        }
        require(entries[0].at("total_capacitance_ff") == kNets * (2 * 123457LL + 45679) / 1e6
                    && entries[0].at("total_resistance_ohm") == kNets * 1234568LL / 1e6 && entries[1].at("ground_capacitance_ff") == kNets * 2 * 7812 / 1e6
                    && entries[1].at("coupling_capacitance_ff") == kNets * 23438 / 1e6 && entries[1].at("total_resistance_ohm") == 27e12,
                "incorrect per-record fixed-six rounding");
      } else {
        require(records == serial, "serial, parallel, plain and gzip SPEF records differ");
      }
    }

    // Fail in the second corner, after the first has been published. No partial summary or temporary files may survive.
    TemporaryDirectory failed("ircx-summary-failure");
    config.sw_temp_directory_path = failed.path().string();
    config.compress_spef = compressed;
    config.thread_number = 4;
    // Exercise failure both among concurrent chunks and after a complete wave has reached the temporary stream.
    const CornerNetIdx bad_net(1, compressed ? kNets - 1 : 1025);
    auto& invalid = compressed ? rc.get_corner_net_ground_capacitance_list(bad_net)[0] : rc.get_corner_net_resistance_list(bad_net)[0];
    const auto saved = invalid;
    invalid = compressed ? std::numeric_limits<double>::quiet_NaN() : -1.0;
    expectWriteFailure(compressed ? "capacitance" : "resistance");
    invalid = saved;
    const auto first = failed.path() / (compressed ? "interface_test_TYPICAL_25C.spef.gz" : "interface_test_TYPICAL_25C.spef");
    require(std::filesystem::exists(first), "first SPEF was not published");
    for (const auto& file : std::filesystem::directory_iterator(failed.path())) {
      require(file.path() == first, "unexpected artifact after SPEF failure: " + file.path().string());
    }
  }
}

}  // namespace

bool hasUnescapedDollar(const std::string& text)
{
  bool in_quotes = false;
  for (std::size_t idx = 0; idx < text.size(); ++idx) {
    const char ch = text[idx];
    if (!in_quotes && ch == '/' && idx + 1 < text.size() && text[idx + 1] == '/') {
      return false;
    }
    if (ch == '"' && (idx == 0 || text[idx - 1] != '\\')) {
      in_quotes = !in_quotes;
      continue;
    }
    if (!in_quotes && ch == '$' && (idx == 0 || text[idx - 1] != '\\')) {
      return true;
    }
  }
  return false;
}

void checkSpefEscaping()
{
  require(RCXI.getSPEFName("state_8__$_OR__A_Y") == "state_8__\\$_OR__A_Y", "'$' in a flat name was not escaped");
  require(RCXI.getSPEFName("u_core.cnt_$_NAND__Y") == "u_core\\.cnt_\\$_NAND__Y", "'$' in a hierarchical name was not escaped");
  require(RCXI.getSPEFName("bus[0]_reg_p") == "bus\\[0\\]_reg_p", "literal brackets in a scalar name were not escaped");
  require(RCXI.getSPEFName("pre\\$escaped") == "pre\\$escaped", "already escaped '$' was escaped twice");

  InterfaceFixture fixture;
  fixture.prepare();
  fixture.addNet("state_8__$_OR__A_Y", 2000);
  fixture.addNet("u_core.cnt_$_NAND__Y", 3000);
  fixture.init();
  RCXI.runRCX();
  RCXI.destroyRCX();

  const std::filesystem::path spef_path = fixture.directory() / "output/spef_writer/interface_test_TYPICAL_25C.spef";
  std::ifstream spef(spef_path);
  require(spef.is_open(), "interface did not write the SPEF");
  bool found_flat = false;
  bool found_hier = false;
  for (std::string line; std::getline(spef, line);) {
    require(!hasUnescapedDollar(line), "SPEF contains an unescaped '$': " + line);
    require(line != "*PORTS", "SPEF must omit empty *PORTS section");
    require(line != "*CONN", "SPEF must omit pinless *CONN section");
    found_flat |= line.ends_with(" state_8__\\$_OR__A_Y");
    found_hier |= line.ends_with(" u_core\\.cnt_\\$_NAND__Y");
  }
  require(found_flat && found_hier, "SPEF name map is missing the escaped '$' nets");

  spef::SpefReader reader;
  require(reader.read(spef_path.string()), "SpefReader failed to parse emitted SPEF");
  reader.expandName();
  const spef::Exchange* exchange = reader.getSpefFile();
  require(exchange != nullptr && exchange->nets.size() == 3, "unexpected net count after SPEF round-trip");
  std::set<std::string> parsed_nets;
  for (const auto& parsed_net : exchange->nets) {
    parsed_nets.insert(parsed_net.name);
  }
  require(parsed_nets.count("n0") == 1 && parsed_nets.count("state_8__$_OR__A_Y") == 1 && parsed_nets.count("u_core.cnt_$_NAND__Y") == 1,
          "SpefReader did not unescape SPEF net names back to netlist identifiers");

  // Also cover sanitizing externally generated SPEF files in an output directory.
  const std::filesystem::path sanitize_dir = fixture.directory() / "sanitize_spef_dir/spef_writer";
  std::filesystem::create_directories(sanitize_dir);
  const std::filesystem::path raw_spef_path = sanitize_dir / "external_raw.spef";
  {
    std::ofstream raw_spef(raw_spef_path);
    require(raw_spef.is_open(), "cannot write raw SPEF fixture");
    raw_spef << "*SPEF \"IEEE 1481-1998\"\n"
             << "*DESIGN \"external_raw\"\n"
             << "*DIVIDER /\n"
             << "*DELIMITER :\n"
             << "*BUS_DELIMITER []\n"
             << "*T_UNIT 1.0 NS\n"
             << "*C_UNIT 1.0 FF\n"
             << "*R_UNIT 1.0 OHM\n"
             << "*L_UNIT 1.0 HENRY\n\n"
             << "*NAME_MAP\n"
             << "*782 state_8__$_OR__A_Y\n\n"
             << "*PORTS\n\n"
             << "*D_NET *782 1.0\n"
             << "*CONN\n"
             << "*N *782:1 *C 1.0 1.0\n"
             << "*CAP\n"
             << "1 *782:1 1.0\n"
             << "*RES\n"
             << "1 *782:1 *782:1 0.5\n"
             << "*END\n";
  }
  require(ircx::sanitizeSPEFDirectory(sanitize_dir.parent_path()), "directory SPEF sanitization failed");

  std::ifstream sanitized(raw_spef_path);
  require(sanitized.is_open(), "cannot reopen sanitized SPEF");
  bool found_sanitized_map = false;
  for (std::string line; std::getline(sanitized, line);) {
    require(!hasUnescapedDollar(line), "sanitized SPEF contains an unescaped '$': " + line);
    require(line != "*PORTS", "sanitized SPEF kept empty *PORTS section");
    require(line != "*CONN", "sanitized SPEF kept pinless *CONN section");
    found_sanitized_map |= (line == "*782 state_8__\\$_OR__A_Y");
  }
  require(found_sanitized_map, "sanitized SPEF missing escaped *NAME_MAP entry");

  spef::SpefReader sanitized_reader;
  require(sanitized_reader.read(raw_spef_path.string()), "SpefReader failed to parse sanitized SPEF");
  sanitized_reader.expandName();
  const spef::Exchange* sanitized_exchange = sanitized_reader.getSpefFile();
  require(sanitized_exchange != nullptr && sanitized_exchange->nets.size() == 1 && sanitized_exchange->nets.front().name == "state_8__$_OR__A_Y",
          "SpefReader round-trip failed on sanitized SPEF");

  // No-*NAME_MAP SPEF with escaped identifiers + report_geometry: true comment + *D_PNET / *PHYSICAL_PORTS.
  const std::filesystem::path no_map_spef = sanitize_dir / "no_name_map.spef";
  {
    std::ofstream out_stream(no_map_spef);
    require(out_stream.is_open(), "cannot write no_name_map SPEF fixture");
    out_stream << "*SPEF \"IEEE 1481-1998\"\n"
               << "*DESIGN \"no_map\"\n"
               << "*DIVIDER /\n"
               << "*DELIMITER :\n"
               << "*BUS_DELIMITER []\n"
               << "*T_UNIT 1.0 NS\n"
               << "*C_UNIT 1.0 FF\n"
               << "*R_UNIT 1.0 OHM\n"
               << "*L_UNIT 1.0 HENRY\n\n"
               << "*NAME_MAP\n"
               << "// empty name map comment\n\n"
               << "*PORTS\n\n"
               << "// *LAYER_MAP\n"
               << "// *1 M1\n\n"
               << "*D_NET flat_$_net 1.0\n"
               << "*CONN\n"
               << "*I u_cell:pin_$A I *C 1.0 1.0 // $llx=0\n"
               << "*CAP\n"
               << "1 u_cell:pin_$A 1.0\n"
               << "*RES\n"
               << "1 u_cell:pin_$A u_cell:pin_$A 0.5\n"
               << "*END\n\n"
               << "*PORTS\n"
               << "*PHYSICAL_PORTS\n"
               << "*END\n";
  }
  require(ircx::sanitizeSPEFFile(no_map_spef), "sanitizeSPEFFile failed on no_name_map.spef");

  std::ifstream no_map_in(no_map_spef);
  require(no_map_in.is_open(), "cannot reopen no_name_map.spef");
  bool saw_layer_map_comment = false;
  bool saw_geometry_comment = false;
  for (std::string line; std::getline(no_map_in, line);) {
    require(line != "*NAME_MAP", "empty *NAME_MAP followed by comment was not stripped");
    require(line != "*PORTS", "empty *PORTS followed by // *LAYER_MAP or *PHYSICAL_PORTS was not stripped");
    require(!hasUnescapedDollar(line), "no_name_map SPEF contains an unescaped '$': " + line);
    saw_layer_map_comment |= (line == "// *LAYER_MAP");
    saw_geometry_comment |= (line == "*I u_cell:pin_\\$A I *C 1.0 1.0 // $llx=0");
  }
  require(saw_layer_map_comment, "sanitizer stripped // *LAYER_MAP comment");
  require(saw_geometry_comment, "sanitizer altered trailing // $llx geometry comment or failed to escape *I pin");

  spef::SpefReader no_map_reader;
  require(no_map_reader.read(no_map_spef.string()), "SpefReader failed on no_name_map.spef");
  no_map_reader.expandName();
  const spef::Exchange* no_map_exchange = no_map_reader.getSpefFile();
  require(no_map_exchange != nullptr && no_map_exchange->nets.size() == 1 && no_map_exchange->nets.front().name == "flat_$_net"
              && no_map_exchange->nets.front().conns.size() == 1 && no_map_exchange->nets.front().conns.front().pin_port_name == "u_cell:pin_$A",
          "expandAllNames skipped unescaping when *NAME_MAP was empty");

  ircx::compare_spef::SpefReader cmp_reader;
  ircx::compare_spef::Data cmp_data;
  require(cmp_reader.read(no_map_spef.string(), cmp_data), "compare_spef::SpefReader failed on no_name_map.spef");
  require(cmp_data.nets.size() == 1 && cmp_data.nets.front().name == "flat_$_net" && cmp_data.nets.front().pins.size() == 1
              && cmp_data.nets.front().pins.front().name == "u_cell:pin_$A",
          "compare_spef::NameExpander failed to unescape non-indexed names");

  // Config-relative output sanitization must not depend on process CWD.
  const std::filesystem::path cfg_dir = fixture.directory() / "cfg_bundle";
  const std::filesystem::path rel_out = cfg_dir / "rel_out";
  std::filesystem::create_directories(rel_out);
  const std::filesystem::path cfg_spef = rel_out / "rel.spef";
  {
    std::ofstream s(cfg_spef);
    s << "*SPEF \"IEEE 1481-1998\"\n*DESIGN \"rel\"\n*DIVIDER /\n*DELIMITER :\n*BUS_DELIMITER []\n"
         "*T_UNIT 1.0 NS\n*C_UNIT 1.0 FF\n*R_UNIT 1.0 OHM\n*L_UNIT 1.0 HENRY\n*PORTS\n*D_NET sig_$x 1.0\n*CAP\n*RES\n*END\n";
  }
  const std::filesystem::path cfg_path = cfg_dir / "rcx.json";
  {
    std::ofstream s(cfg_path);
    s << "{\"output\": \"rel_out\"}\n";
  }
  const std::filesystem::path saved_cwd = std::filesystem::current_path();
  struct CwdRestorer
  {
    std::filesystem::path prev;
    ~CwdRestorer()
    {
      std::error_code ec;
      std::filesystem::current_path(prev, ec);
    }
  } restorer{saved_cwd};
  std::filesystem::current_path(fixture.directory());
  require(ircx::sanitizeSPEFOutputsForConfig(cfg_path), "sanitizeSPEFOutputsForConfig failed");
  std::ifstream cfg_in(cfg_spef);
  std::string cfg_line;
  bool saw_escaped_sig = false;
  while (std::getline(cfg_in, cfg_line)) {
    require(cfg_line != "*PORTS", "config-relative sanitizer missed empty *PORTS");
    saw_escaped_sig |= (cfg_line == "*D_NET sig_\\$x 1.0");
  }
  require(saw_escaped_sig, "config-relative sanitizer failed to escape relative output dir SPEF");
}

void checkGzipSpef()
{
  InterfaceFixture fixture;
  fixture.prepare();
  const auto config_path = fixture.directory() / "ircx.config";
  auto config = nlohmann::json::parse(std::ifstream(config_path));
  config["compress_spef"] = true;
  config["report_geometry"] = true;
  std::ofstream(config_path) << config;
  fixture.init();
  setenv("ECC_REPLAY_CAPTURE_DIR", fixture.directory().c_str(), 1);
  RCXI.runRCX();
  unsetenv("ECC_REPLAY_CAPTURE_DIR");
  RCXI.destroyRCX();

  const auto directory = fixture.directory() / "output/spef_writer";
  const std::string stem = "interface_test_TYPICAL_25C";
  const auto path = directory / (stem + ".spef.gz");
  auto read_bytes = [](const auto& file) {
    std::ifstream stream(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(stream), {});
  };
  checkSummary(directory, true);
  const auto bytes = read_bytes(path);
  require(bytes.starts_with("\x1f\x8b") && !std::filesystem::exists(directory / (stem + ".spef")), "missing gzip output");
  const auto display = read_bytes(directory / (stem + ".gdisplay"));
  require(display.starts_with("ECOSDSP1") && !std::filesystem::exists(directory / (stem + ".spef.gdisplay")), "wrong display path");
  uint32_t metadata_size = 0;
  for (unsigned i = 0; i < 4; ++i)
    metadata_size |= uint32_t{static_cast<uint8_t>(display.at(16 + i))} << (8 * i);
  const auto metadata = nlohmann::json::parse(display.substr(40, metadata_size));
  require(metadata.at("key") == "rcx:" + stem && metadata.at("label") == stem + " · SPEF extraction", "wrong display identity");

  spef::SpefReader reader;
  require(reader.read(path.string()), "compressed writer output failed to parse");
  const auto* exchange = reader.getSpefFile();
  require(exchange->nets.size() == 1 && !exchange->layer_map.empty(), "gzip lost nets or geometry annotations");
  const auto line = exchange->nets.front().line_no;
  ircx::compare_spef::Data data;
  require(ircx::compare_spef::SpefReader().read(path.string(), data) && data.nets.size() == 1, "compare SPEF rejected gzip");

  const auto bad = directory / "bad.spef.gz";
  std::ofstream(bad, std::ios::binary) << bytes.substr(0, bytes.size() - 1);
  require(!reader.read(bad.string()), "missing trailer accepted");
  auto corrupt = bytes;
  corrupt[corrupt.size() - 8] ^= 1;
  std::ofstream(bad, std::ios::binary) << corrupt;
  require(!reader.read(bad.string()), "incorrect gzip CRC accepted");
  std::ofstream(bad) << "*D_NET n 0\n*END\n";
  require(!reader.read(bad.string()), "plain file with gzip extension accepted");
  require(reader.read(path.string()) && reader.getSpefFile()->nets.front().line_no == line, "lexer state survived a failed read");
}

void checkSpefWriter(bool check_names)
{
  InterfaceFixture fixture;
  fixture.prepare();
  fixture.init();
  RCXI.runRCX();
  auto& database = RCXDM.getDatabase();
  const auto path = fixture.directory() / "output/spef_writer/interface_test_TYPICAL_25C.spef";
  auto write_spef = [&]() {
    ircx::SPEFWriter::initInst();
    ircx::SPEFWriter::getInst().write();
    ircx::SPEFWriter::destroyInst();
    std::ifstream in(path);
    require(in.is_open(), "writer did not produce SPEF");
    return std::string(std::istreambuf_iterator<char>(in), {});
  };

  if (check_names) {
    auto nodes = database.get_topo_pool().get_net_node_list(0);
    require(nodes.size() == 2, "writer fixture needs two nodes");
    nodes[0].set_pin_name(R"(port\:1)");
    nodes[1].set_pin_name(R"(u\.x:B[3])");
    auto& names = database.get_spef_name_data();
    names.get_port_name_list().push_back(R"(port\:1)");
    names.get_port_direction_list().push_back(ircx::Direction::kInput);
    ircx::Pin pin;
    pin.set_pin_name(R"(u\.x:B[3])");
    pin.set_direction(ircx::Direction::kInput);
    database.get_layout_data().get_net_list()[0].get_pin_list().push_back(pin);
    database.get_rc_data().get_corner_net_ground_capacitance_list(ircx::CornerNetIdx(0, 0)).at(0) = 2.0;
    const std::string text = write_spef();
    require(text.find("\n*3 u\\.x\n") != std::string::npos && text.find("*I *3:B[3] I") != std::string::npos && text.find("\n*D_NET *1 ") != std::string::npos
                && text.find("\n*PORTS\n\n*2 I\n") != std::string::npos && text.find("\n*CAP\n1 *2 ") != std::string::npos
                && text.find("\n2 *3:B[3] ") != std::string::npos && text.find("\n*RES\n1 *2 *3:B[3] ") != std::string::npos,
            "writer did not map the net, port and topology-only instance consistently");
    spef::SpefReader reader;
    require(reader.read(path.string()), "cannot read writer pin names");
    require(text.find("*P *2 I") != std::string::npos && text.find("*2 port\\:1") != std::string::npos,
            "writer dropped the port connection or changed its escaped colon");
    const auto& file = *reader.getSpefFile();
    const auto& net = file.nets.at(0);
    const auto& connections = net.conns;
    require(connections.size() == 2 && connections[0].pin_port_name == "*2" && connections[1].pin_port_name == "*3:B[3]",
            "reader lost a mapped terminal before expansion");
    reader.expandName();
    require(connections.size() == 2, "name expansion changed the connection count");
    const auto& port = connections[0];
    const auto& instance_pin = connections[1];
    require(port.conn_type == spef::ConnectionType::kExternal && port.pin_port_name == R"(port\:1)",
            "the literal colon in a mapped port was treated as a pin separator");
    require(instance_pin.conn_type == spef::ConnectionType::kInternal && instance_pin.pin_port_name == "u.x:B[3]",
            "mapped instance expansion changed the pin suffix");
    require(file.ports.at(0).name == port.pin_port_name && net.caps.at(0).node1 == port.pin_port_name && net.caps.at(1).node1 == instance_pin.pin_port_name
                && net.ress.at(0).node1 == port.pin_port_name && net.ress.at(0).node2 == instance_pin.pin_port_name,
            "port, connection and RC records disagree after name expansion");

    names.get_net_name_list().clear();
    names.get_port_name_list().clear();
    names.get_port_direction_list().clear();
    database.get_layout_data().get_net_list()[0].set_net_name("blk/u.$[2]");
    nodes[1].set_pin_name("");
    const auto topology_only = write_spef();
    require(topology_only.find("\n*1 blk/u\\.\\$[2]\n") != std::string::npos, "writer escaped the final bus index or dropped literal punctuation");
    require(topology_only.find("\n*D_NET *1 ") != std::string::npos && topology_only.find("\n*2 port\\:1\n") != std::string::npos
                && topology_only.find("\n*PORTS\n\n*2 B\n") != std::string::npos && topology_only.find("\n*P *2 B ") != std::string::npos
                && topology_only.find("\n*N *1:2 ") != std::string::npos && topology_only.find("\n1 *2 *1:2 ") != std::string::npos,
            "topology-only names were not mapped in all sections");

    // Backslash before identifier characters ('p\x', 'u\x:A') must round-trip without losing the literal backslash.
    nodes[0].set_pin_name(R"(p\x)");
    nodes[1].set_pin_name(R"(u\x:A)");
    database.get_layout_data().get_net_list()[0].set_net_name(R"(n\x)");
    const auto escaped_ident = write_spef();
    require(escaped_ident.find(R"(*P p\x B )") != std::string::npos && escaped_ident.find(R"(*I u\x:A B )") != std::string::npos,
            "writer lost literal backslash before identifier characters");
    spef::SpefReader ident_reader;
    require(ident_reader.read(path.string()), "cannot parse SPEF with backslash before identifier characters");
    ident_reader.expandName();
    const auto& ident_file = *ident_reader.getSpefFile();
    const auto& ident_net = ident_file.nets.at(0);
    require(ident_net.name == R"(n\x)" && ident_file.ports.size() == 1 && ident_file.ports.at(0).name == R"(p\x)" && ident_net.conns.size() == 2
                && ident_net.conns.at(0).pin_port_name == R"(p\x)" && ident_net.conns.at(1).pin_port_name == R"(u\x:A)"
                && ident_net.caps.at(0).node1 == R"(p\x)" && ident_net.ress.at(0).node1 == R"(p\x)" && ident_net.ress.at(0).node2 == R"(u\x:A)",
            "literal backslash before identifier characters did not round-trip intact");

    // Unnamed layout nets (with no topology nodes) must never produce an empty *NAME_MAP record.
    ircx::Net empty_net;
    empty_net.set_net_idx(1);
    empty_net.set_net_name("");
    database.get_layout_data().get_net_list().push_back(std::move(empty_net));
    database.get_topo_pool().add_net({}, {});
    const auto with_empty_net = write_spef();
    require(with_empty_net.find("*1 \n") == std::string::npos && with_empty_net.find("*2 \n") == std::string::npos,
            "writer emitted an empty *NAME_MAP entry for an unnamed net");
    spef::SpefReader empty_net_reader;
    require(empty_net_reader.read(path.string()), "SPEF with an unnamed nodeless net failed to parse");
  } else {
    auto& ground = database.get_rc_data().get_corner_net_ground_capacitance_list(ircx::CornerNetIdx(0, 0));
    require(ground.size() == 1, "writer fixture needs one capacitance edge");
    ground[0] = 2.0;
    database.get_rc_data().get_corner_net_resistance_list(CornerNetIdx(0, 0)).at(0) = 1.23456789;
    const std::string nonempty = write_spef();
    checkSummary(path.parent_path(), false);
    require(nonempty.find("\n*CAP\n") != std::string::npos && nonempty.find("\n*RES\n") != std::string::npos, "writer omitted a nonempty CAP or RES section");
    ground[0] = 0.0;
    const std::string zero_cap = write_spef();
    require(zero_cap.find("\n*CAP\n") == std::string::npos && zero_cap.find("\n*RES\n") != std::string::npos,
            "writer emitted an empty CAP section or dropped a nonempty RES section");
    const auto old_nodes = database.get_topo_pool().get_net_node_list(0);
    std::vector<ircx::TopoNode> nodes(old_nodes.begin(), old_nodes.end());
    ircx::TopoPool isolated;
    isolated.add_net(std::move(nodes), {});
    database.get_topo_pool() = std::move(isolated);
    const std::string no_edges = write_spef();
    require(no_edges.find("\n*D_NET ") != std::string::npos && no_edges.find("\n*CAP\n") == std::string::npos && no_edges.find("\n*RES\n") == std::string::npos,
            "writer emitted empty CAP/RES sections for a net without edges");
    checkSummary(path.parent_path(), false);
    unsetenv("ECC_REPLAY_CAPTURE_DIR");  // Display recording would force serial output.
    RCXDM.getConfig().report_geometry = false;
    SPEFWriter::initInst();
    checkSummaryPreconditions();
    checkStaleSummary();
    checkRoundingBoundaries();
    checkLargeSummaryTotals();
    checkParallelSummary();
    SPEFWriter::destroyInst();
  }
  RCXI.destroyRCX();
}

void checkSpefOpenAndPinOnlyNets()
{
  InterfaceFixture fixture;
  fixture.prepare();
  std::ofstream(fixture.directory() / "typical.captab")
      << "P M1 SUBSTRATE - .2\n-1 -1 1 0 0\n-1 .2 1 0 0\n.2 -1 1 0 0\n.2 .2 1 0 0\n";
  fixture.init();
  auto& database = RCXDM.getDatabase();
  auto& layout = database.get_layout_data();
  auto& nets = layout.get_net_list();
  const int32_t m1_layer = nets.front().get_segment_list().front().get_layer_idx();

  auto makePin = [](const std::string& name, Direction dir, int32_t layer_idx, std::optional<GTLRectInt> shape) {
    Pin pin;
    pin.set_pin_name(name);
    pin.set_direction(dir);
    if (shape.has_value()) {
      pin.get_layer_shape_list().emplace_back(layer_idx, *shape);
    }
    return pin;
  };
  auto appendNet = [&](const std::string& name) -> Net& {
    const int32_t idx = static_cast<int32_t>(nets.size());
    auto& net = nets.emplace_back();
    net.set_net_idx(idx);
    net.set_net_name(name);
    return net;
  };

  // 1. Open / unrouted net with routing-layer pin shapes (disjoint pins).
  {
    auto& net = appendNet("open_pin_metal_net");
    net.get_pin_list().push_back(makePin("u_drv_open:Y", Direction::kOutput, m1_layer, GTLRectInt(0, 2000, 400, 2200)));
    net.get_pin_list().push_back(makePin("u_ld_open:A", Direction::kInput, m1_layer, GTLRectInt(1600, 2000, 2000, 2200)));
  }

  // 2. Open / unrouted net with geometry-free / abstract pins (no routing shapes at all).
  {
    auto& net = appendNet("open_abstract_net");
    net.get_pin_list().push_back(makePin("u_abs_drv:Y", Direction::kOutput, -1, std::nullopt));
    net.get_pin_list().push_back(makePin("u_abs_ld:A", Direction::kInput, -1, std::nullopt));
  }

  // 3. Partially-routed multi-fanout net: drv + ld1 connected by M1 wire, ld2 unrouted.
  {
    auto& net = appendNet("partial_net");
    net.get_pin_list().push_back(makePin("u_part_drv:Y", Direction::kOutput, m1_layer, GTLRectInt(0, 2600, 200, 2800)));
    net.get_pin_list().push_back(makePin("u_part_ld1:A", Direction::kInput, m1_layer, GTLRectInt(1000, 2600, 1200, 2800)));
    net.get_pin_list().push_back(makePin("u_part_ld2:A", Direction::kInput, m1_layer, GTLRectInt(2400, 2600, 2800, 2800)));
    Segment seg;
    seg.set_layer_idx(m1_layer);
    seg.set_start_point(GTLPointInt(100, 2700));
    seg.set_end_point(GTLPointInt(1100, 2700));
    seg.set_shape(GTLRectInt(100, 2600, 1100, 2800));
    net.get_segment_list().push_back(seg);
  }

  // 4. Pin-only abutting/overlapping 2-pin net (no route segments, pins physically overlap on M1).
  {
    auto& net = appendNet("abut_pin_only_net");
    net.get_pin_list().push_back(makePin("u_abut_drv:Y", Direction::kOutput, m1_layer, GTLRectInt(0, 3200, 500, 3400)));
    net.get_pin_list().push_back(makePin("u_abut_ld:A", Direction::kInput, m1_layer, GTLRectInt(500, 3200, 1000, 3400)));
  }

  // 5. Routed net where two pins cover the exact same endpoint coordinate.
  {
    auto& net = appendNet("shared_endpoint_net");
    net.get_pin_list().push_back(makePin("u_sh_drv:Y", Direction::kOutput, m1_layer, GTLRectInt(0, 3600, 200, 3800)));
    net.get_pin_list().push_back(makePin("u_sh_ld1:A", Direction::kInput, m1_layer, GTLRectInt(900, 3600, 1200, 3800)));
    net.get_pin_list().push_back(makePin("u_sh_ld2:A", Direction::kInput, m1_layer, GTLRectInt(950, 3600, 1250, 3800)));
    Segment seg;
    seg.set_layer_idx(m1_layer);
    seg.set_start_point(GTLPointInt(100, 3700));
    seg.set_end_point(GTLPointInt(1050, 3700));
    seg.set_shape(GTLRectInt(100, 3600, 1050, 3800));
    net.get_segment_list().push_back(seg);
  }

  RCXI.runRCX();

  const auto spef_path = fixture.directory() / "output/spef_writer/interface_test_TYPICAL_25C.spef";
  spef::SpefReader reader;
  require(reader.read(spef_path.string()), "SpefReader failed to parse SPEF with open/partial/pin-only nets");
  reader.expandName();
  const auto* exchange = reader.getSpefFile();
  require(exchange != nullptr, "empty SPEF exchange");

  std::map<std::string, const spef::Net*> by_name;
  for (const auto& parsed_net : exchange->nets) {
    by_name.emplace(parsed_net.name, &parsed_net);
  }

  // 100% net conservation across all 6 nets (n0 + 5 test nets).
  const std::vector<std::string> expected_nets
      = {"n0", "open_pin_metal_net", "open_abstract_net", "partial_net", "abut_pin_only_net", "shared_endpoint_net"};
  require(by_name.size() == expected_nets.size(), "SPEF net count mismatch: got " + std::to_string(by_name.size()));
  for (const auto& name : expected_nets) {
    require(by_name.contains(name), "SPEF dropped *D_NET for " + name);
  }

  auto connPins = [](const spef::Net* parsed_net) {
    std::set<std::string> result;
    for (const auto& conn : parsed_net->conns) {
      if ((conn.conn_type == spef::ConnectionType::kInternal || conn.conn_type == spef::ConnectionType::kExternal)
          && conn.conn_direction != spef::ConnectionDirection::kInternal) {
        result.insert(conn.pin_port_name);
      }
    }
    return result;
  };
  auto pinsConnected = [](const spef::Net* parsed_net, const std::string& a, const std::string& b) {
    std::map<std::string, std::vector<std::string>> adj;
    for (const auto& res : parsed_net->ress) {
      adj[res.node1].push_back(res.node2);
      adj[res.node2].push_back(res.node1);
    }
    std::set<std::string> visited{a};
    std::vector<std::string> stack{a};
    while (!stack.empty()) {
      const std::string cur = stack.back();
      stack.pop_back();
      if (cur == b) {
        return true;
      }
      for (const auto& nxt : adj[cur]) {
        if (visited.insert(nxt).second) {
          stack.push_back(nxt);
        }
      }
    }
    return false;
  };

  // 100% pin conservation across every net.
  require(connPins(by_name.at("open_pin_metal_net")) == (std::set<std::string>{"u_drv_open:Y", "u_ld_open:A"}),
          "open_pin_metal_net dropped a pin");
  require(connPins(by_name.at("open_abstract_net")) == (std::set<std::string>{"u_abs_drv:Y", "u_abs_ld:A"}),
          "open_abstract_net dropped an abstract pin");
  require(connPins(by_name.at("partial_net"))
              == (std::set<std::string>{"u_part_drv:Y", "u_part_ld1:A", "u_part_ld2:A"}),
          "partial_net dropped an unrouted fanout pin");
  require(connPins(by_name.at("abut_pin_only_net")) == (std::set<std::string>{"u_abut_drv:Y", "u_abut_ld:A"}),
          "abut_pin_only_net dropped an abutting pin");
  require(connPins(by_name.at("shared_endpoint_net"))
              == (std::set<std::string>{"u_sh_drv:Y", "u_sh_ld1:A", "u_sh_ld2:A"}),
          "shared_endpoint_net dropped a co-located pin");

  // Physically connected nets must have valid *RES connectivity between all pins.
  require(pinsConnected(by_name.at("abut_pin_only_net"), "u_abut_drv:Y", "u_abut_ld:A"),
          "abut_pin_only_net lost electrical continuity between abutting pins");
  require(pinsConnected(by_name.at("shared_endpoint_net"), "u_sh_drv:Y", "u_sh_ld1:A")
              && pinsConnected(by_name.at("shared_endpoint_net"), "u_sh_drv:Y", "u_sh_ld2:A"),
          "shared_endpoint_net lost electrical continuity to co-located load pin");
  require(pinsConnected(by_name.at("partial_net"), "u_part_drv:Y", "u_part_ld1:A"),
          "partial_net lost connectivity on its routed branch");

  // Pin metal on open & partially-routed nets must retain positive extracted capacitance.
  require(by_name.at("open_pin_metal_net")->lcap > 0.0, "open_pin_metal_net lost pin-metal capacitance");
  require(by_name.at("partial_net")->lcap > 0.0, "partial_net lost capacitance");

  RCXI.destroyRCX();
}

}  // namespace ircx::test
