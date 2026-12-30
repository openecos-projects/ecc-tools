// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <cfenv>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "DataManager.hpp"
#include "GzipStream.h"
#include "LayerTable.hpp"
#include "LayoutData.hpp"
#include "Logger.hpp"
#include "SPEFSanitizer.hpp"
#include "SPEFWriter.hpp"
#include "SpefParser.hh"
#include "TopoPool.hpp"
#include "Utility.hpp"
#include "builder/PlotSpefModelBuilder.hh"
#include "config/PlotSpefConfig.hh"
#include "json.hpp"
#include "model/PlotSpefModel.hh"
#include "reader/SpefReader.hh"
#include "select/PlotSpefSelect.hh"
#include "support/TestSupport.hpp"
#include "topology/SpefTopologyBuilder.hh"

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

void checkWriterSummary()
{
  Logger::initInst();
  Utility::initInst();
  DataManager::initInst();
  auto& database = RCXDM.getDatabase();
  database.set_design_name("interface_test");
  database.get_layout_data().set_dbu_per_micron(1000);
  auto& config = RCXDM.getConfig();
  auto& nets = database.get_layout_data().get_net_list();
  auto& topo = database.get_topo_pool();
  auto& rc = database.get_rc_data();
  auto& corners = database.get_corner_data_list();
  unsetenv("ECC_REPLAY_CAPTURE_DIR");  // Display recording would force serial output.
  config.report_geometry = false;
  SPEFWriter::initInst();

  // Rewriting a single corner with no edges must also replace the previous totals.
  corners.resize(1);
  corners[0].set_corner_name("TYPICAL_25C");
  nets.resize(1);
  nets[0].set_net_idx(0);
  nets[0].set_net_name("n0");
  config.thread_number = 1;
  config.compress_spef = false;
  {
    TemporaryDirectory output("ircx-single-corner");
    config.sw_temp_directory_path = output.path().string();
    TopoEdge edge(0);
    edge.set_start_node_idx(0);
    edge.set_end_node_idx(1);
    topo.add_net({TopoNode(0), TopoNode(0)}, {edge});
    rc.init(1, 1, topo);
    rc.get_corner_net_ground_capacitance_list(CornerNetIdx(0, 0))[0] = 2.0;
    rc.get_corner_net_resistance_list(CornerNetIdx(0, 0))[0] = 1.23456789;
    SPEFWriter::getInst().write();
    const auto records = checkSummary(output.path(), false).front();
    require(records.find("\n*CAP\n") != std::string::npos && records.find("\n*RES\n") != std::string::npos, "missing CAP or RES section");

    topo = TopoPool{};
    topo.add_net({TopoNode(0)}, {});
    rc.init(1, 1, topo);
    SPEFWriter::getInst().write();
    const auto isolated = checkSummary(output.path(), false).front();
    require(isolated.starts_with("*D_NET ") && isolated.find("\n*CAP\n") == std::string::npos && isolated.find("\n*RES\n") == std::string::npos,
            "unexpected sections on a net without edges");
  }

  checkSummaryPreconditions();
  checkStaleSummary();
  checkRoundingBoundaries();
  checkLargeSummaryTotals();
  checkParallelSummary();
  SPEFWriter::destroyInst();
  DataManager::destroyInst();
  Utility::destroyInst();
  Logger::destroyInst();
}

}  // namespace
}  // namespace ircx::test

namespace {

using ircx::test::require;

const std::string kHeader = R"(*SPEF "IEEE 1481-1999"
*DESIGN "spef_regression"
*DATE "2026-11-25"
*VENDOR "iEDA"
*PROGRAM "iRCX"
*VERSION "test"
*DESIGN_FLOW "PIN_CAP NONE"
*DIVIDER /
*DELIMITER :
*BUS_DELIMITER [ ]
*T_UNIT 1 NS
*C_UNIT 1 FF
*R_UNIT 1 OHM
*L_UNIT 1 HENRY
)";

class Fixture
{
 public:
  auto writeRaw(const std::string& content, const std::string& filename = "custom.spef") const -> std::filesystem::path
  {
    const auto path = _temporary.path() / filename;
    std::ofstream out(path);
    out.exceptions(std::ios::failbit | std::ios::badbit);
    out << content;
    return path;
  }
  auto write(const std::string& body) const -> std::filesystem::path
  {
    return writeRaw(kHeader + body, "test.spef");
  }
  static auto read(const std::filesystem::path& path) -> std::string
  {
    std::ifstream in(path);
    require(in.is_open(), "cannot read SPEF fixture");
    return {std::istreambuf_iterator<char>(in), {}};
  }
  auto sanitize(const std::string& body) const -> std::string
  {
    const auto path = write(body);
    require(ircx::sanitizeSPEFFile(path), "SPEF sanitization failed");
    const auto result = read(path);
    require(ircx::sanitizeSPEFFile(path), "second SPEF sanitization failed");
    require(read(path) == result, "SPEF sanitization is not idempotent");
    return result;
  }

 private:
  ircx::test::TemporaryDirectory _temporary{"ircx-spef"};
};

void checkDecode()
{
  // IEEE 1481-1999 9.3.3.2: consume the escape prefix, not the escaped character.
  require(spef::removeEscapes(R"(n\\x)") == R"(n\x)", "decoder lost a literal backslash");
  require(spef::removeEscapes(R"(n\\\$x)") == R"(n\$x)", "decoder mishandled an odd backslash run");
  require(spef::removeEscapes(R"(\A\_\$\\)") == R"(A_$\)", "decoder mishandled consecutive escape pairs");
  spef::Exchange exchange("test.spef");
  exchange.index_to_name_map[1] = "inst";
  require(spef::expandName(exchange, R"(*1:p\\x)") == R"(inst:p\\x)", "indexed pin suffix lost its escaped backslash");

  Fixture fixture;
  const auto path = fixture.write(R"(*D_NET n\\x 1
*CONN
*I inst:p\\x I
*CAP
1 inst:p\\x 1
*END
)");
  spef::SpefReader reader;
  require(reader.read(path.string()), "cannot parse escaped names");
  reader.expandName();
  const auto& net = reader.getSpefFile()->nets.at(0);
  require(net.name == R"(n\\x)" && net.conns.at(0).pin_port_name == R"(inst:p\\x)"
              && net.caps.at(0).node1 == R"(inst:p\\x)",
          "SPEF reader changed name identity");
  ircx::compare_spef::SpefReader compare_reader;
  ircx::compare_spef::Data data;
  require(compare_reader.read(path.string(), data), "compare reader rejected escaped names");
  require(data.nets.at(0).name == R"(n\x)" && data.nets.at(0).pins.at(0).name == R"(inst:p\x)",
          "compare reader changed name identity");
}

void checkNames()
{
  // Literal punctuation and structural bus delimiters have different roles (9.3.1.2 / 9.3.3.1).
  const std::vector<std::pair<std::string, std::string>> cases{
      {"sig-1", R"(sig\-1)"}, {"a@b", R"(a\@b)"}, {"bus[0]_reg_p", R"(bus\[0\]_reg_p)"},
      {"bus[0]", "bus[0]"}, {"u[1]/q[2]", R"(u\[1\]/q[2])"}, {"u.foo[3]", R"(u\.foo[3])"},
      {R"(a\/[0])", R"(a\/[0])"},
      {"bus[-1]", R"(bus[\-1])"}, {"a[0][1]", R"(a\[0\][1])"},
      {"gen[9]/unit", R"(gen\[9\]/unit)"}, {"test[2", R"(test\[2)"}, {"test[-]", R"(test\[\-\])"},
      {R"(bus\[0\])", R"(bus\[0\])"}, {"a[-2]/b[-1]", R"(a\[\-2\]/b[\-1])"},
      {R"(bus\[0])", R"(bus\[0\])"}, {R"(bus[0\])", R"(bus\[0\])"},
      {"pin:1", R"(pin\:1)"}, {"sig_$x", R"(sig_\$x)"}, {R"(pre\$escaped)", R"(pre\$escaped)"},
      {R"(n\\x)", R"(n\\x)"}, {R"(tail\)", R"(tail\\)"},
      {R"(a!#%&`()*+,.;<=>?@^'{|}~"z)", R"(a\!\#\%\&\`\(\)\*\+\,\.\;\<\=\>\?\@\^\'\{\|\}\~\"z)"},
  };
  for (const auto& [input, expected] : cases) {
    require(ircx::escapeSPEFName(input) == expected, "incorrect SPEF escaping for " + input);
    require(ircx::escapeSPEFName(expected) == expected, "SPEF escaping is not idempotent for " + input);
  }
}

void checkComments()
{
  Fixture fixture;
  const std::vector<std::string> bodies{
      "*NAME_MAP\n/* legal $ comment */\n*1 n\n*D_NET *1 0\n*END\n",
      "*NAME_MAP /* comment */\n/* block starts\n*END\n*CAP\n// $ still a block comment\n*/ *1 n\n*D_NET *1 0\n*END\n",
      "*PORTS\np I\n*D_NET n 0\n*CONN\n/* comment */ *P p I\n*END\n",
      "*PORTS\np I\n*D_NET n 0\n*CONN /* starts\n*END\n*/ *P p I\n*END\n",
  };
  for (const auto& body : bodies) {
    require(fixture.sanitize(body) == kHeader + body, "sanitizer changed a valid commented section");
  }
  const std::string escaped = fixture.sanitize(
      "*NAME_MAP\n/* $keep\n*END\n*/ *1 n$x // $geometry=1\n*D_NET *1 0\n*END\n");
  require(escaped == kHeader + "*NAME_MAP\n/* $keep\n*END\n*/ *1 n\\$x // $geometry=1\n*D_NET *1 0\n*END\n",
          "sanitizer modified comment text or missed code after a block comment");
}

void checkEmptySections()
{
  Fixture fixture;
  auto result = fixture.sanitize("*D_NET n 0\n*CAP\n*RES\n*END\n");
  require(result.find("*CAP") == std::string::npos && result.find("*RES") == std::string::npos,
          "sanitizer kept empty CAP/RES sections");
  const std::string nonempty = "*D_NET n 1\n*CAP /* cap */\n/* value */ 1 n:1 1\n*RES\n// resistance\n1 n:1 n:2 2\n*END\n";
  require(fixture.sanitize(nonempty) == kHeader + nonempty, "sanitizer removed nonempty CAP/RES records");
  result = fixture.sanitize("*NAME_MAP /* map starts\nmap ends */\n*PORTS // ports\n*D_NET n 0\n"
                            "*CONN /* conn */\n*N n:1 *C 0 0 /* node starts\nnode ends */\n"
                            "*CAP /* cap starts\ncap ends */\n*RES // res\n*END\n");
  for (const auto* keyword : {"*NAME_MAP", "*PORTS", "*CONN", "*N n:1", "*CAP", "*RES"}) {
    require(result.find(keyword) == std::string::npos, "empty commented section retained: " + std::string(keyword));
  }
  for (const auto* comment : {"/* map starts\nmap ends */", "// ports", "/* conn */", "/* node starts\nnode ends */",
                            "/* cap starts\ncap ends */", "// res"}) {
    require(result.find(comment) != std::string::npos, "removing an empty section damaged a comment");
  }
}

void checkConsumers(bool topology_only)
{
  Fixture fixture;
  const auto path = fixture.write(R"(*D_NET n\\x 0
*CONN
*I n\\x:1 I *C 0 0 // $layer=1
*I n\\x:2 O *C 1 0 // $layer=1
*RES
1 n\\x:1 n\\x:2 2 // $layer=1 $llx=0 $lly=0 $urx=1 $ury=0.1
*END
)");
  if (!topology_only) {
    spef::SpefReader reader;
    require(reader.read(path.string()), "cannot parse consumer fixture");
    reader.expandName();
    ircx::plot_spef::Config config;
    config.spef_file = path.string();
    config.net_name = R"(n\\x)";
    config.output_resistance = true;
    const auto model = ircx::plot_spef::ModelBuilder().build(*reader.getSpefFile(), config);
    require(model.nets.at(0).resistors.at(0).has_box, "plot geometry scan decoded a name twice");
    config.spef_file += ".gz";
    ecc::GzipOutputStream gzip(config.spef_file);
    gzip << Fixture::read(path);
    require(gzip.finish() && reader.read(config.spef_file), "cannot read gzip plot fixture");
    reader.expandName();
    const auto compressed = ircx::plot_spef::ModelBuilder().build(*reader.getSpefFile(), config);
    require(compressed.nets.at(0).resistors.at(0).has_box, "gzip plot lost resistor geometry");
    const auto visible = ircx::plot_spef::makeVisibleObjects(model, *reader.getSpefFile(), config);
    require(visible.netVisible(0) && visible.nets.at(0).resistorVisible(0), "plot filter decoded a name twice");
    return;
  }

  ircx::LayoutData layout;
  layout.set_dbu_per_micron(1000);
  ircx::Net net;
  net.set_net_idx(0);
  net.set_net_name(R"(n\\x)");
  layout.get_net_list().push_back(net);
  ircx::LayerTable layers;
  layers.register_design_layer(1, "M1");
  ircx::TopoPool topology;
  require(ircx::run_rcx_from_topology::SpefTopologyBuilder(topology).build(layout, layers, path.string(), true),
          "topology import decoded an expanded net name twice");
  require(topology.get_net_node_list(0).size() == 2 && topology.get_net_edge_list(0).size() == 1,
          "topology import lost escaped-name nodes or edges");
}

void checkTopologyBusAndContact()
{
  Fixture fixture;
  const auto path = fixture.write(R"(*D_NET block/data\[0\] 0
*CONN
*I u:data\[0\] I *C 0 0 // $lvl=1
*N block/data\[0\]:1 *C 0 1 // $lvl=1
*RES
1 u:data\[0\] block/data\[0\]:1 0.001 // $lvl=1 $l=0 $w=0
*END
*D_NET block/data[0] 0
*CONN
*I u:data[0] I *C 0 0 // $lvl=1
*N block/data[0]:1 *C 1 0 // $lvl=1
*RES
1 u:data[0] block/data[0]:1 2 // $lvl=1 $llx=0 $lly=0 $urx=1 $ury=0.1
*END
)");
  ircx::LayoutData layout;
  layout.set_dbu_per_micron(1000);
  layout.get_routing_layer_map()[1] = ircx::RoutingLayer{};
  ircx::LayerTable layers;
  layers.register_design_layer(1, "M1");
  for (const std::string name : {R"(data\[0\])", "data[0]"}) {
    ircx::Net net;
    net.set_net_idx(static_cast<int32_t>(layout.get_net_list().size()));
    net.set_net_name("block/" + name);
    ircx::Pin pin;
    pin.set_pin_name("u:" + name);
    net.get_pin_list().push_back(std::move(pin));
    layout.get_net_list().push_back(std::move(net));
  }

  ircx::TopoPool topology;
  require(ircx::run_rcx_from_topology::SpefTopologyBuilder(topology).build(layout, layers, path.string(), true),
          "could not import distinct literal and bus names");
  for (int index = 0; index < 2; ++index) {
    const auto nodes = topology.get_net_node_list(index);
    const auto edges = topology.get_net_edge_list(index);
    require(nodes.size() == 2 && nodes[0].get_pin_name() == layout.get_net_list()[index].get_pin_list()[0].get_pin_name(),
            "topology import changed a literal or bus pin identity");
    require(edges.size() == 1 && edges[0].get_is_contact() == (index == 0), "topology import changed the resistor edge kind");
  }
}

void checkTopologyCustomDelimiters()
{
  Fixture fixture;
  auto makeLayout = []() {
    ircx::LayoutData layout;
    layout.set_dbu_per_micron(1000);
    layout.get_routing_layer_map()[1] = ircx::RoutingLayer{};
    ircx::Net net;
    net.set_net_idx(0);
    net.set_net_name("blk/bus[2]");
    ircx::Pin pin;
    pin.set_pin_name("blk/u0:D[2]");
    net.get_pin_list().push_back(std::move(pin));
    layout.get_net_list().push_back(std::move(net));
    return layout;
  };
  ircx::LayerTable layers;
  layers.register_design_layer(1, "M1");

  // 1. Custom *DIVIDER / *DELIMITER / *BUS_DELIMITER matching layout names.
  const auto custom_path = fixture.writeRaw(R"(*SPEF "IEEE 1481-1999"
*DESIGN "custom_delim"
*DATE "2026-12-16"
*VENDOR "iEDA"
*PROGRAM "iRCX"
*VERSION "test"
*DESIGN_FLOW "PIN_CAP NONE"
*DIVIDER .
*DELIMITER /
*BUS_DELIMITER < >
*T_UNIT 1 NS
*C_UNIT 1 FF
*R_UNIT 1 OHM
*L_UNIT 1 HENRY
*D_NET blk.bus<2> 0
*CONN
*I blk.u0/D<2> I *C 0 0 // $lvl=1
*N blk.bus<2>/1 *C 1 0 // $lvl=1
*RES
1 blk.u0/D<2> blk.bus<2>/1 2 // $lvl=1 $llx=0 $lly=0 $urx=1 $ury=0.1
*END
)",
                                            "custom_delim.spef");
  {
    auto layout = makeLayout();
    ircx::TopoPool topology;
    require(ircx::run_rcx_from_topology::SpefTopologyBuilder(topology).build(layout, layers, custom_path.string(), true),
            "topology import failed with custom SPEF delimiters");
    const auto nodes = topology.get_net_node_list(0);
    require(nodes.size() == 2 && nodes[0].get_pin_name() == "blk/u0:D[2]",
            "custom-delimiter topology import lost canonical pin name");
  }

  // 2. Mismatched *BUS_DELIMITER <> header with square-bracket names in body.
  const auto mismatched_path = fixture.writeRaw(R"(*SPEF "IEEE 1481-1999"
*DESIGN "mismatched_bus"
*DATE "2026-12-16"
*VENDOR "iEDA"
*PROGRAM "iRCX"
*VERSION "test"
*DESIGN_FLOW "PIN_CAP NONE"
*DIVIDER /
*DELIMITER :
*BUS_DELIMITER < >
*T_UNIT 1 NS
*C_UNIT 1 FF
*R_UNIT 1 OHM
*L_UNIT 1 HENRY
*D_NET blk/bus[2] 0
*CONN
*I blk/u0:D[2] I *C 0 0 // $lvl=1
*N blk/bus[2]:1 *C 1 0 // $lvl=1
*RES
1 blk/u0:D[2] blk/bus[2]:1 2 // $lvl=1 $llx=0 $lly=0 $urx=1 $ury=0.1
*END
)",
                                                "mismatched_bus.spef");
  {
    auto layout = makeLayout();
    ircx::TopoPool topology;
    require(ircx::run_rcx_from_topology::SpefTopologyBuilder(topology).build(layout, layers, mismatched_path.string(), true),
            "topology import failed to disambiguate square bus indices under <> header");
    const auto nodes = topology.get_net_node_list(0);
    require(nodes.size() == 2 && nodes[0].get_pin_name() == "blk/u0:D[2]",
            "bus-disambiguated topology import lost canonical pin name");
  }

  // 3. Ambiguous duplicate layout net key must be rejected cleanly.
  {
    auto layout = makeLayout();
    ircx::Net duplicate;
    duplicate.set_net_idx(1);
    duplicate.set_net_name("blk/bus[2]");
    layout.get_net_list().push_back(std::move(duplicate));
    ircx::TopoPool topology;
    require(!ircx::run_rcx_from_topology::SpefTopologyBuilder(topology).build(layout, layers, custom_path.string(), true),
            "topology import accepted an ambiguous duplicate layout net");
  }

  // 4. Ambiguous duplicate pin key under strict mode must be rejected cleanly.
  {
    auto layout = makeLayout();
    ircx::Pin duplicate_pin;
    duplicate_pin.set_pin_name("blk/u0:D[2]");
    layout.get_net_list()[0].get_pin_list().push_back(std::move(duplicate_pin));
    ircx::TopoPool topology;
    require(!ircx::run_rcx_from_topology::SpefTopologyBuilder(topology).build(layout, layers, custom_path.string(), true),
            "topology import accepted an ambiguous duplicate pin in strict mode");
  }

  // 5. Structural *DIVIDER '.' must NOT match a literal escaped dot ('blk\.net') when 'blk/net' is absent.
  const auto dot_divider_path = fixture.writeRaw(R"(*SPEF "IEEE 1481-1999"
*DESIGN "dot_divider_no_fold"
*DATE "2026-12-17"
*VENDOR "iEDA"
*PROGRAM "iRCX"
*VERSION "test"
*DESIGN_FLOW "PIN_CAP NONE"
*DIVIDER .
*DELIMITER :
*BUS_DELIMITER [ ]
*T_UNIT 1 NS
*C_UNIT 1 FF
*R_UNIT 1 OHM
*L_UNIT 1 HENRY
*D_NET blk.net 0
*CONN
*N blk.net:1 *C 0 0 // $lvl=1
*N blk.net:2 *C 1 0 // $lvl=1
*RES
1 blk.net:1 blk.net:2 2 // $lvl=1 $llx=0 $lly=0 $urx=1 $ury=0.1
*END
)",
                                                 "dot_divider_no_fold.spef");
  {
    ircx::LayoutData layout;
    layout.set_dbu_per_micron(1000);
    layout.get_routing_layer_map()[1] = ircx::RoutingLayer{};
    ircx::Net literal_dot;
    literal_dot.set_net_idx(0);
    literal_dot.set_net_name(R"(blk\.net)");
    layout.get_net_list().push_back(std::move(literal_dot));
    ircx::TopoPool topology;
    require(!ircx::run_rcx_from_topology::SpefTopologyBuilder(topology).build(layout, layers, dot_divider_path.string(), true),
            "structural '.' divider falsely matched a literal escaped-dot net");
  }

  // 6. Escaped identifier character ('bus\x') must NOT fold into 'busx'.
  const auto literal_backslash_path = fixture.write(R"(*D_NET bus\x 0
*CONN
*N bus\x:1 *C 0 0 // $lvl=1
*N bus\x:2 *C 1 0 // $lvl=1
*RES
1 bus\x:1 bus\x:2 2 // $lvl=1 $llx=0 $lly=0 $urx=1 $ury=0.1
*END
)");
  {
    ircx::LayoutData layout;
    layout.set_dbu_per_micron(1000);
    layout.get_routing_layer_map()[1] = ircx::RoutingLayer{};
    ircx::Net plain;
    plain.set_net_idx(0);
    plain.set_net_name("busx");
    layout.get_net_list().push_back(std::move(plain));
    ircx::TopoPool topology;
    require(!ircx::run_rcx_from_topology::SpefTopologyBuilder(topology).build(layout, layers, literal_backslash_path.string(), true),
            "literal backslash before identifier char falsely folded into plain net");
  }

  // 7. Mismatched <> header with signed square-bracket bus indices ('[-1]').
  const auto signed_bus_path = fixture.writeRaw(R"(*SPEF "IEEE 1481-1999"
*DESIGN "signed_bus"
*DATE "2026-12-17"
*VENDOR "iEDA"
*PROGRAM "iRCX"
*VERSION "test"
*DESIGN_FLOW "PIN_CAP NONE"
*DIVIDER /
*DELIMITER :
*BUS_DELIMITER < >
*T_UNIT 1 NS
*C_UNIT 1 FF
*R_UNIT 1 OHM
*L_UNIT 1 HENRY
*D_NET blk/bus[\-1] 0
*CONN
*I blk/u0:D[\-1] I *C 0 0 // $lvl=1
*N blk/bus[\-1]:1 *C 1 0 // $lvl=1
*RES
1 blk/u0:D[\-1] blk/bus[\-1]:1 2 // $lvl=1 $llx=0 $lly=0 $urx=1 $ury=0.1
*END
)",
                                                "signed_bus.spef");
  {
    ircx::LayoutData layout;
    layout.set_dbu_per_micron(1000);
    layout.get_routing_layer_map()[1] = ircx::RoutingLayer{};
    ircx::Net net;
    net.set_net_idx(0);
    net.set_net_name("blk/bus[-1]");
    ircx::Pin pin;
    pin.set_pin_name("blk/u0:D[-1]");
    net.get_pin_list().push_back(std::move(pin));
    layout.get_net_list().push_back(std::move(net));
    ircx::TopoPool topology;
    require(ircx::run_rcx_from_topology::SpefTopologyBuilder(topology).build(layout, layers, signed_bus_path.string(), true),
            "topology import failed on signed square bus index under <> header");
    const auto nodes = topology.get_net_node_list(0);
    require(nodes.size() == 2 && nodes[0].get_pin_name() == "blk/u0:D[-1]",
            "signed square bus index lost canonical pin name");
  }

  // 8. Mixed <> and [] pins in the same SPEF must be rejected rather than silently dropping pins.
  const auto mixed_bus_path = fixture.writeRaw(R"(*SPEF "IEEE 1481-1999"
*DESIGN "mixed_bus"
*DATE "2026-12-17"
*VENDOR "iEDA"
*PROGRAM "iRCX"
*VERSION "test"
*DESIGN_FLOW "PIN_CAP NONE"
*DIVIDER /
*DELIMITER :
*BUS_DELIMITER < >
*T_UNIT 1 NS
*C_UNIT 1 FF
*R_UNIT 1 OHM
*L_UNIT 1 HENRY
*D_NET blk/plain 0
*CONN
*I blk/u0:D<1> I *C 0 0 // $lvl=1
*I blk/u0:D[2] O *C 1 0 // $lvl=1
*RES
1 blk/u0:D<1> blk/u0:D[2] 2 // $lvl=1 $llx=0 $lly=0 $urx=1 $ury=0.1
*END
)",
                                               "mixed_bus.spef");
  {
    ircx::LayoutData layout;
    layout.set_dbu_per_micron(1000);
    layout.get_routing_layer_map()[1] = ircx::RoutingLayer{};
    ircx::Net net;
    net.set_net_idx(0);
    net.set_net_name("blk/plain");
    ircx::Pin pin1;
    pin1.set_pin_name("blk/u0:D[1]");
    ircx::Pin pin2;
    pin2.set_pin_name("blk/u0:D[2]");
    net.get_pin_list().push_back(std::move(pin1));
    net.get_pin_list().push_back(std::move(pin2));
    layout.get_net_list().push_back(std::move(net));
    ircx::TopoPool topology_strict;
    require(!ircx::run_rcx_from_topology::SpefTopologyBuilder(topology_strict).build(layout, layers, mixed_bus_path.string(), true),
            "strict topology import accepted mixed <> and [] pin bus syntax");
    ircx::TopoPool topology_nonstrict;
    require(!ircx::run_rcx_from_topology::SpefTopologyBuilder(topology_nonstrict).build(layout, layers, mixed_bus_path.string(), false),
            "non-strict topology import accepted mixed <> and [] pin bus syntax");
  }

  // 9. Non-strict mode: an unrelated missing net must not disable [] fallback, and net order must not affect ambiguity checks.
  const auto nonstrict_fallback_path = fixture.writeRaw(R"(*SPEF "IEEE 1481-1999"
*DESIGN "nonstrict_fallback"
*DATE "2026-12-17"
*VENDOR "iEDA"
*PROGRAM "iRCX"
*VERSION "test"
*DESIGN_FLOW "PIN_CAP NONE"
*DIVIDER /
*DELIMITER :
*BUS_DELIMITER < >
*T_UNIT 1 NS
*C_UNIT 1 FF
*R_UNIT 1 OHM
*L_UNIT 1 HENRY
*D_NET missing_net 0
*CONN
*N missing_net:1 *C 0 0 // $lvl=1
*N missing_net:2 *C 1 0 // $lvl=1
*RES
1 missing_net:1 missing_net:2 2 // $lvl=1 $llx=0 $lly=0 $urx=1 $ury=0.1
*END
*D_NET blk/bus[2] 0
*CONN
*I blk/u0:D[2] I *C 0 0 // $lvl=1
*N blk/bus[2]:1 *C 1 0 // $lvl=1
*RES
1 blk/u0:D[2] blk/bus[2]:1 2 // $lvl=1 $llx=0 $lly=0 $urx=1 $ury=0.1
*END
)",
                                                        "nonstrict_fallback.spef");
  {
    auto layout = makeLayout();
    ircx::TopoPool topology;
    require(ircx::run_rcx_from_topology::SpefTopologyBuilder(topology).build(layout, layers, nonstrict_fallback_path.string(), false),
            "non-strict topology import failed [] fallback when an unrelated missing net appeared first");
    const auto nodes = topology.get_net_node_list(0);
    require(nodes.size() == 2 && nodes[0].get_pin_name() == "blk/u0:D[2]",
            "non-strict fallback lost canonical pin name");
  }

  const auto order_a_path = fixture.writeRaw(R"(*SPEF "IEEE 1481-1999"
*DESIGN "order_a"
*DATE "2026-12-17"
*VENDOR "iEDA"
*PROGRAM "iRCX"
*VERSION "test"
*DESIGN_FLOW "PIN_CAP NONE"
*DIVIDER /
*DELIMITER :
*BUS_DELIMITER < >
*T_UNIT 1 NS
*C_UNIT 1 FF
*R_UNIT 1 OHM
*L_UNIT 1 HENRY
*D_NET missing_net 0
*CONN
*N missing_net:1 *C 0 0 // $lvl=1
*N missing_net:2 *C 1 0 // $lvl=1
*RES
1 missing_net:1 missing_net:2 2 // $lvl=1 $llx=0 $lly=0 $urx=1 $ury=0.1
*END
*D_NET blk/plain 0
*CONN
*I blk/u0:D<1> I *C 0 0 // $lvl=1
*I blk/u0:D[2] O *C 1 0 // $lvl=1
*RES
1 blk/u0:D<1> blk/u0:D[2] 2 // $lvl=1 $llx=0 $lly=0 $urx=1 $ury=0.1
*END
)",
                                             "order_a.spef");
  const auto order_b_path = fixture.writeRaw(R"(*SPEF "IEEE 1481-1999"
*DESIGN "order_b"
*DATE "2026-12-17"
*VENDOR "iEDA"
*PROGRAM "iRCX"
*VERSION "test"
*DESIGN_FLOW "PIN_CAP NONE"
*DIVIDER /
*DELIMITER :
*BUS_DELIMITER < >
*T_UNIT 1 NS
*C_UNIT 1 FF
*R_UNIT 1 OHM
*L_UNIT 1 HENRY
*D_NET blk/plain 0
*CONN
*I blk/u0:D<1> I *C 0 0 // $lvl=1
*I blk/u0:D[2] O *C 1 0 // $lvl=1
*RES
1 blk/u0:D<1> blk/u0:D[2] 2 // $lvl=1 $llx=0 $lly=0 $urx=1 $ury=0.1
*END
*D_NET missing_net 0
*CONN
*N missing_net:1 *C 0 0 // $lvl=1
*N missing_net:2 *C 1 0 // $lvl=1
*RES
1 missing_net:1 missing_net:2 2 // $lvl=1 $llx=0 $lly=0 $urx=1 $ury=0.1
*END
)",
                                             "order_b.spef");
  {
    ircx::LayoutData layout;
    layout.set_dbu_per_micron(1000);
    layout.get_routing_layer_map()[1] = ircx::RoutingLayer{};
    ircx::Net net;
    net.set_net_idx(0);
    net.set_net_name("blk/plain");
    ircx::Pin pin1;
    pin1.set_pin_name("blk/u0:D[1]");
    ircx::Pin pin2;
    pin2.set_pin_name("blk/u0:D[2]");
    net.get_pin_list().push_back(std::move(pin1));
    net.get_pin_list().push_back(std::move(pin2));
    layout.get_net_list().push_back(std::move(net));
    ircx::TopoPool topo_a;
    ircx::TopoPool topo_b;
    require(!ircx::run_rcx_from_topology::SpefTopologyBuilder(topo_a).build(layout, layers, order_a_path.string(), false)
                && !ircx::run_rcx_from_topology::SpefTopologyBuilder(topo_b).build(layout, layers, order_b_path.string(), false),
            "mixed-syntax rejection depended on net ordering in non-strict mode");
  }
}

}  // namespace

int main(int argc, char** argv)
{
  try {
    const std::string scenario = argc > 1 ? argv[1] : "decode";
    if (scenario == "summary") {
      ircx::test::checkWriterSummary();
    } else if (scenario == "decode") {
      checkDecode();
    } else if (scenario == "names") {
      checkNames();
    } else if (scenario == "comments") {
      checkComments();
    } else if (scenario == "empty_sections") {
      checkEmptySections();
    } else if (scenario == "plot_names") {
      checkConsumers(false);
    } else if (scenario == "topology_names") {
      checkConsumers(true);
      checkTopologyBusAndContact();
      checkTopologyCustomDelimiters();
    } else {
      throw std::runtime_error("unknown SPEF scenario: " + scenario);
    }
    std::cout << "PASS: " << scenario << '\n';
    return EXIT_SUCCESS;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return EXIT_FAILURE;
  }
}
