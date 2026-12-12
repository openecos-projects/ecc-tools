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
#include "support/InterfaceFixture.hpp"

namespace ircx::test {

void checkPatternGridInput(const std::string& scenario)
{
  InterfaceFixture fixture;
  fixture.prepare();
  const std::string grid = "P M1 SUBSTRATE - .2\n"
                           "-1 -1 8 0 0\n-1 .2 5 0 3\n.2 -1 5 3 0\n.2 .2 2 3 3\n";
  const std::string v2_grid = "IRCX_PATTERN_GRID_V2\nP M1 SUBSTRATE - .2\n"
                              "-1 -1 8 0 0 0 0\n-1 .2 5 0 3 0 0\n.2 -1 5 3 0 0 0\n.2 .2 2 3 3 0 0\n";
  const std::string a_table = "A metal1 OVER SUBSTRATE\n.1 0 2\n2 0 3\n";
  const std::string b_table = "B metal1 OVER SUBSTRATE UNDER metal2\n.1 0 2\n2 0 3\n";
  const bool invalid = scenario.starts_with("reject_");
  std::ofstream(fixture.directory() / "typical.captab")
      << (scenario == "reject_a" ? a_table : scenario == "reject_b" ? b_table
          : scenario == "reject_empty" ? "" : scenario == "reject_mixed" ? grid + a_table
          : scenario == "reject_v2" ? v2_grid : grid);
  if (scenario == "override" || scenario == "override_corners" || scenario == "override_v2") {
    const auto path = fixture.directory() / "explicit-grid.captab";
    std::ofstream(path) << (scenario == "override_v2" ? v2_grid
        : "P M1 SUBSTRATE - .2\n-1 -1 4 0 0\n-1 .2 4 0 0\n.2 -1 4 0 0\n.2 .2 4 0 0\n");
    setenv("IRCX_PATTERN_GRID", path.c_str(), 1);
  }
  if (scenario == "corners" || scenario == "override_corners") {
    std::ofstream(fixture.directory() / "other.captab")
        << "P M1 SUBSTRATE - .2\n-1 -1 4 0 0\n-1 .2 4 0 0\n.2 -1 4 0 0\n.2 .2 4 0 0\n";
    std::ofstream(fixture.directory() / "ircx.config") << R"({
      "thread_num": 2, "output":"output", "mapping_file":"mapping.map",
      "corners":[
        {"name":"TYPICAL", "process_file":"typical.itf", "captab_file":"typical.captab", "temperature":[25,125]},
        {"name":"OTHER", "process_file":"typical.itf", "captab_file":"other.captab"}]
    })";
  }
  if (scenario == "overlap") fixture.addNet("n1", 1050);
  if (scenario == "coupling" || scenario == "corners") fixture.addNet("n1", 1400);
  if (scenario == "process_names") {
    auto process_grid = grid;
    process_grid.replace(process_grid.find("M1"), 2, "metal1");
    std::ofstream(fixture.directory() / "typical.captab") << process_grid;
  }
  if (invalid) {
    bool rejected = false;
    try {
      fixture.init();
    } catch (const std::runtime_error& error) {
      rejected = std::string(error.what()).find("grid") != std::string::npos;
    }
    require(rejected, "non-P captab input must fail during initialization: " + scenario);
    return;
  }
  fixture.init();
  if (scenario == "process_names") {
    bool rejected = false;
    try {
      RCXI.runRCX();
    } catch (const std::runtime_error& error) {
      rejected = std::string(error.what()).find("missing pattern grid context: M1|SUBSTRATE|-") != std::string::npos;
    }
    require(rejected, "captab must use design layer names without a process-name fallback");
    return;
  }
  if (scenario == "removed_mode") setenv("IRCX_MULTI_MODE", "off", 1);
  if (scenario == "removed_prebuilt") setenv("IRCX_MULTI_MODE", "prebuilt", 1);
  if (scenario == "removed_rank") setenv("IRCX_MULTI_RANK", "3", 1);
  if (scenario == "removed_table") setenv("IRCX_PATTERN_TABLE", "unused.captab", 1);
  if (scenario == "removed_interlayer") setenv("IRCX_XLAYER_TABLE", "unused.captab", 1);
  if (scenario == "override_corners" || scenario == "override_v2" || scenario.starts_with("removed_")) {
    bool rejected = false;
    try {
      RCXI.runRCX();
    } catch (const std::runtime_error& error) {
      const std::string diagnostic(error.what());
      rejected = diagnostic.find(scenario == "override_corners" ? "exactly one process corner"
                                 : scenario == "override_v2" ? "grid"
                                 : scenario == "removed_interlayer" ? "remove IRCX_XLAYER_TABLE" : "PatternGrid") != std::string::npos;
    }
    require(rejected, "unsupported extraction setting did not fail explicitly: " + scenario);
    return;
  }
  RCXI.runRCX();
  auto& database = RCXDM.getDatabase();
  const int corners = scenario == "corners" ? 3 : 1;
  require(database.get_corner_data_list().size() == static_cast<std::size_t>(corners), "unexpected number of P-grid corners");
  for (int corner = 0; corner < corners; ++corner) {
    for (int net = 0; net < database.get_layout_data().get_regular_net_num(); ++net) {
      const auto& ground = database.get_rc_data().get_corner_net_ground_capacitance_list(ircx::CornerNetIdx(corner, net));
      // The 1 um route has 0.1 um metal extensions at both ends.
      const double expected = scenario == "override" || corner == 2 ? 4.8 : scenario == "coupling" || scenario == "corners" ? 6.0 : 9.6;
      require(ground.size() == 1 && std::isfinite(ground.front()) && std::abs(ground.front() - expected) < 1e-10,
              "unexpected P-grid capacitance: got " + (ground.empty() ? std::string("no edges") : std::to_string(ground.front())));
    }
  }
  if (scenario == "coupling" || scenario == "corners") {
    const auto& coupling = database.get_rc_data().get_merged_coupling_capacitance_map();
    require(coupling.size() == 1, "grid coupling must be assembled once per reciprocal pair");
    for (int corner = 0; corner < corners; ++corner)
      require(std::abs(coupling.begin()->second.at(corner) - (corner == 2 ? 0.0 : 3.6)) < 1e-10,
              "coupling used the wrong corner grid");
  }
  RCXI.destroyRCX();
}

void checkGridGeometry(const std::string& scenario)
{
  InterfaceFixture fixture;
  fixture.prepare();
  const bool invalid_taper = scenario == "grid_invalid_taper";
  fixture.addNet("n1", invalid_taper ? 1205 : 1400);
  const bool invalid_resistance = scenario == "grid_invalid_resistive_etch";
  const bool expanded_resistance = scenario == "grid_expanding_resistive_etch";
  const bool invalid_capacitance = scenario == "grid_invalid_capacitive_width" || scenario == "grid_invalid_capacitive_gap";
  const bool scaled = scenario == "grid_scaled_geometry";
  const bool capacitive_etch = scenario == "grid_capacitive_etch" || scaled;
  // Drawn width and gap are .2 um. Each domain changes its own geometry.
  std::ofstream(fixture.directory() / "typical.itf")
      << "HALF_NODE_SCALE_FACTOR=" << (scaled ? ".5" : "1")
      << "\nCONDUCTOR metal1 { THICKNESS=" << (invalid_taper ? ".2 SIDE_TANGENT=.1" : ".1")
      << " RPSQ=0.12 RESISTIVE_ONLY_ETCH="
      << (invalid_taper ? "0 CAPACITIVE_ONLY_ETCH=0"
          : invalid_resistance ? "0.15 CAPACITIVE_ONLY_ETCH=0"
          : expanded_resistance ? "-0.05 CAPACITIVE_ONLY_ETCH=0"
          : scenario == "grid_invalid_capacitive_width" ? "0.02 CAPACITIVE_ONLY_ETCH=.15"
          : scenario == "grid_invalid_capacitive_gap" ? "0.02 CAPACITIVE_ONLY_ETCH=-.15"
          : "0.02 CAPACITIVE_ONLY_ETCH=.01") << " }\n";
  {
    const double tight = .12, nominal = .2, wide = .22;
    std::ofstream table(fixture.directory() / "typical.captab");
    for (double width : {.08, .18, .2}) {
      table << "P M1 SUBSTRATE - " << width << '\n';
      for (double lower : {-1., tight, nominal, wide}) for (double upper : {-1., tight, nominal, wide}) {
        const auto addition = [=](double gap) { return gap < 0 ? 0 : gap == tight ? .5 : gap == nominal ? 1 : 2; };
        const auto coupling = [=](double gap) { return gap < 0 ? 0 : gap == tight ? 2 : gap == nominal ? 3 : 4; };
        table << lower << ' ' << upper << ' ' << (width == .08 ? 2 : width == .18 ? 4 : 6) + addition(lower) + addition(upper)
              << ' ' << coupling(lower) << ' ' << coupling(upper) << '\n';
      }
    }
  }
  fixture.init();
  const auto path = fixture.directory() / "output/spef_writer/interface_test_TYPICAL_25C.spef";
  if (invalid_resistance || invalid_capacitance || invalid_taper) {
    bool rejected = false;
    try {
      RCXI.runRCX();
    } catch (const std::runtime_error& error) {
      const std::string message = error.what();
      rejected = invalid_taper ? message.find("sidewalls overlap") != std::string::npos
          : invalid_resistance ? message.find("invalid resistance wire width after ETCH/RESISTIVE_ONLY_ETCH") != std::string::npos
          : message.find("capacitance") != std::string::npos;
    }
    require(rejected, "invalid domain geometry was accepted");
    require(!std::filesystem::exists(path), "invalid geometry published a SPEF");
    return;
  }

  RCXI.runRCX();
  auto& rc = RCXDM.getDatabase().get_rc_data();
  for (int net = 0; net < 2; ++net) {
    const auto& resistance = rc.get_corner_net_resistance_list(ircx::CornerNetIdx(0, net));
    // The resistance-only expansion changes R, while the capacitive grid stays unchanged.
    const double expected_resistance = scaled ? 1.0 : expanded_resistance ? 0.4 : 0.75;
    require(resistance.size() == 1 && std::abs(resistance.front() - expected_resistance) < 1e-10,
            "P-grid resistance mismatched: actual=" + std::to_string(resistance.empty() ? -1.0 : resistance.front())
                + " expected=" + std::to_string(expected_resistance));
    const auto& ground = rc.get_corner_net_ground_capacitance_list(ircx::CornerNetIdx(0, net));
    // This fixture checks the current capacitance query convention: changing
    // HALF_NODE_SCALE_FACTOR leaves its capacitance values unchanged.
    // It covers per-piece etch at nominal thickness; table-axis compatibility,
    // variable thickness, and tapered cross sections need separate validation.
    const double expected_ground = capacitive_etch ? 7.2 : 8.4;
    require(ground.size() == 1 && std::abs(ground.front() - expected_ground) < 1e-10,
            "P-grid ground capacitance mismatched: actual=" + std::to_string(ground.empty() ? -1.0 : ground.front())
                + " expected=" + std::to_string(expected_ground));
  }
  const auto& coupling = rc.get_merged_coupling_capacitance_map();
  const double expected_coupling = capacitive_etch ? 4.8 : 3.6;
  require(coupling.size() == 1 && std::abs(coupling.begin()->second.at(0) - expected_coupling) < 1e-10,
          "P-grid coupling mismatched: actual=" + std::to_string(coupling.empty() ? -1.0 : coupling.begin()->second.at(0))
              + " expected=" + std::to_string(expected_coupling));
  RCXI.destroyRCX();
  spef::SpefReader reader;
  require(reader.read(path.string()) && reader.getSpefFile()->nets.size() == 2,
          "P-grid extraction did not publish a readable two-net SPEF");
}

void checkPartitionedCapacitance()
{
  InterfaceFixture fixture;
  fixture.prepare();
  fixture.addNet("n1", 1400, 1000, 1400);
  fixture.addNet("n2", 1600, 1600, 2000);
  std::ofstream(fixture.directory() / "typical.itf") << R"(CONDUCTOR metal1 {THICKNESS=.1 RPSQ=.12
    ETCH_VS_WIDTH_AND_SPACING CAPACITIVE_ONLY {SPACINGS {.2 .4} VALUES {.01 .03}}})";
  {
    std::ofstream table(fixture.directory() / "typical.captab");
    for (double width : {.14, .16}) {
      table << "P M1 SUBSTRATE - " << width << '\n';
      for (double lower : {-1., .22, .46}) for (double upper : {-1., .22, .46}) {
        const auto coupling = [](double gap) { return gap < 0 ? 0 : gap == .22 ? 2 : 4; };
        table << lower << ' ' << upper << ' ' << (width == .14 ? 10 : 20)
              << ' ' << coupling(lower) << ' ' << coupling(upper) << '\n';
      }
    }
  }
  fixture.init();
  ircx::TopoBuilder::initInst();
  RCXTB.build();
  ircx::TopoBuilder::destroyInst();
  ircx::EnvBuilder::initInst();
  RCXEB.build();
  ircx::EnvBuilder::destroyInst();

  auto& database = RCXDM.getDatabase();
  // A broad resistance interval can contain finer capacitance neighbor pieces.
  ircx::EdgeEnvInterval interval;
  interval.set_start_coord(900);
  interval.set_end_coord(2100);
  ircx::NetEnv broad;
  broad.append_edge_interval_list({interval});
  database.get_net_env_list()[0] = std::move(broad);
  ircx::VarProcessor::initInst();
  RCXVP.process();
  ircx::VarProcessor::destroyInst();
  const auto profile = database.get_corner_net_etch_profile_pool().get_item({0, 0}).get_edge_interval_list(0);
  require(profile.size() == 1 && std::abs(profile[0].get_resistance_geometry().width - .2) < 1e-10,
          "resistance interval unexpectedly consumed capacitance geometry");
  ircx::ResExtractor::initInst();
  RCXRE.extract();
  ircx::ResExtractor::destroyInst();
  ircx::CapExtractor::initInst();
  RCXCE.extract();
  ircx::CapExtractor::destroyInst();

  // Two .6 um pieces query (.16,.22) and (.14,.46), including the end extensions.
  auto& rc = database.get_rc_data();
  require(std::abs(rc.get_corner_net_resistance_list({0, 0}).at(0) - .6) < 1e-10,
          "capacitance-only table changed resistance");
  for (const auto& [net, expected] : {std::pair{0,18.}, std::pair{1,12.}, std::pair{2,6.}})
    require(std::abs(rc.get_corner_net_ground_capacitance_list({0, net}).at(0) - expected) < 1e-10,
            "capacitance piece reused its enclosing interval geometry");
  std::multiset<double> coupling;
  for (const auto& [key, values] : rc.get_merged_coupling_capacitance_map()) coupling.insert(values.at(0));
  require(coupling.size() == 2 && std::abs(*coupling.begin() - 1.2) < 1e-10 && std::abs(*coupling.rbegin() - 2.4) < 1e-10,
          "piece coupling did not follow the changing neighbor gap");
}

}  // namespace ircx::test
