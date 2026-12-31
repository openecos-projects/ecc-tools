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

namespace {

void writeLegacyGrid(const std::filesystem::path& path, const std::string& master)
{
  std::ofstream table(path);
  table << "\n  # Layout microns and fF/um\n";
  // Both width and each present gap require interpolation at the drawn .2 um.
  const auto side = [](double gap) { return gap < 0 ? 0.0 : 7.0 - 10.0 * gap; };
  for (double width : {.1, .3}) {
    table << "P\t" << master << " SUBSTRATE - " << width << '\n';
    for (double left : {-1., .1, .3}) {
      for (double right : {-1., .1, .3}) {
        table << left << ' ' << right << ' ' << 20.0 * width << ' ' << side(left) << ' ' << side(right) << '\n';
      }
    }
  }
}

}  // namespace

void checkSignoffInput(const std::string& scenario)
{
  InterfaceFixture fixture;
  fixture.prepare();
  const auto dir = fixture.directory();
  const auto config = dir / "ircx.config";
  auto json = nlohmann::json::parse(std::ifstream(config));
  auto& corners = json["corners"];
  const bool mixed = scenario == "mixed_corners";
  const bool scaled = scenario == "legacy_text_scaled";
  const bool missing_layer = scenario == "legacy_missing_layer";
  const bool legacy = scenario == "legacy_text" || scaled;
  const bool coupled = scenario == "coupling" || scenario == "corners" || legacy || mixed;
  if (coupled) fixture.addNet("n1", 1400);
  if (scenario == "overlap") fixture.addNet("n1", 1050);
  if (missing_layer) {
    fixture.addMultiCutVia();
    writeLegacyGrid(dir / "legacy.captab", "M2");
    corners[0]["captab_file"] = "legacy.captab";
    std::ofstream(config) << json;
    fixture.init();
    std::string caught;
    try {
      RCXI.runRCX();
    } catch (const std::exception& error) {
      caught = error.what();
    }
    RCXI.destroyRCX();
    require(caught.find("invalid signoff wire context") != std::string::npos,
            "partial legacy PatternGrid missing M1 must fail with invalid signoff wire context, got: " + caught);
    return;
  }
  if (legacy || mixed) {
    if (scaled)
      fixture.setProcess("HALF_NODE_SCALE_FACTOR=.9\nCONDUCTOR metal1 { THICKNESS=.1 RPSQ=.12 }");
    writeLegacyGrid(dir / "legacy.captab", scaled ? "M1" : "metal1");
    auto corner = corners[0];
    corner["name"] = "LEGACY";
    corner["captab_file"] = "legacy.captab";
    corner["spef_file"] = nlohmann::json::array({{{"25", "ecc.spef"}}});
    if (mixed)
      corners.push_back(corner);
    else
      corners[0] = corner;
  }
  if (scenario == "corners" || scenario == "wrong_process") {
    corners[0]["temperature"] = {25, 125};
    auto second = corners[0];
    second["name"] = "OTHER";
    second["temperature"] = {50};
    second["captab_file"] = "./typical.captab";
    if (scenario == "wrong_process") {
      // Cache hits must be checked too. Only the capacitive etch differs.
      writeSignoffFixture(dir / "other.itf", dir / "unused.captab",
                          "CONDUCTOR metal1 { THICKNESS=.1 RPSQ=.12 CAPACITIVE_ONLY_ETCH=.001 }");
      second["process_file"] = "other.itf";
    }
    corners.push_back(second);
  }
  std::string diagnostic;
  if (scenario == "wrong_process") diagnostic = "fingerprint mismatch";
  if (scenario == "reject_options" || scenario == "reject_alias") {
    diagnostic = scenario == "reject_options" ? "pattern_cap" : "pattern_table_file";
    corners[0][diagnostic] = scenario == "reject_options" ? nlohmann::json::object() : nlohmann::json("typical.captab");
  }
  if (scenario == "reject_text" || scenario == "reject_empty") {
    std::ofstream(dir / "typical.captab") << (scenario == "reject_text" ? "arbitrary non-captab text\n" : "");
    diagnostic = "magic";
  }
  std::ofstream(config) << json;
  const auto expectRejection = [&](const std::string& expected) {
    try {
      fixture.init();
    } catch (const std::exception& error) {
      require(std::string(error.what()).find(expected) != std::string::npos, error.what());
      return;
    }
    throw std::runtime_error("accepted invalid corner " + scenario);
  };
  if (!diagnostic.empty()) {
    expectRejection(diagnostic);
    if (scenario == "reject_text") {
      std::ofstream(dir / "typical.captab") << "P M1 SUBSTRATE - .2\n-1 -1 0 0 0\n";
      expectRejection("incomplete Cartesian grid");
    }
    return;
  }
  fixture.init();
  auto& db = RCXDM.getDatabase();
  const auto& loaded = db.get_corner_data_list();
  const std::size_t expected_corners = scenario == "corners" ? 3 : corners.size();
  require(loaded.size() == expected_corners, "wrong number of signoff corners");
  for (std::size_t c = 0; c < loaded.size(); ++c) {
    const auto& corner = loaded[c];
    if (legacy || (mixed && c == 1)) {
      require(corner.get_legacy_pattern_grid() && !corner.get_cap_library(), "expected a legacy PatternGrid");
      continue;
    }
    require(corner.get_cap_library() && !corner.get_legacy_pattern_grid(), "expected a binary captab");
    require(corner.get_cap_library() == loaded.front().get_cap_library(), "canonical captab was loaded twice");
    require(corner.get_cap_library()->layerIndex("metal1") == 0, "process name not preserved");
  }
  RCXI.runRCX();
  for (std::size_t c = 0; c < loaded.size(); ++c) {
    // Legacy totals use the full 1.2 layout microns, including at scale .9.
    const bool grid = loaded[c].get_legacy_pattern_grid() != nullptr;
    const double expected_ground = grid ? 4.8 : 1.2 * (coupled ? 2.75 : 3.0);
    for (int net = 0; net < db.get_layout_data().get_regular_net_num(); ++net) {
      const auto& ground = db.get_rc_data().get_corner_net_ground_capacitance_list({static_cast<int>(c), net});
      require(ground.size() == 1, "unexpected edge count");
      requireNear(ground[0], expected_ground);
    }
    const auto& coupling = db.get_rc_data().get_merged_coupling_capacitance_map();
    require(coupling.size() == (coupled ? 1 : 0), "wrong reciprocal pair count");
    if (coupled) requireNear(coupling.begin()->second.at(c), grid ? 6.0 : 3.6);
  }
  RCXI.destroyRCX();
  if (legacy || mixed) {
    const auto checkSpef = [&](const std::string& name) {
      spef::SpefReader reader;
      const auto path = dir / "output/spef_writer" / ("interface_test_" + name + "_25C.spef");
      require(reader.read(path.string()) && reader.getSpefFile()->nets.size() == 2, "missing or unreadable " + path.string());
    };
    checkSpef("LEGACY");
    if (mixed) checkSpef("TYPICAL");
  }
}

void checkSignoffGeometry(const std::string& scenario)
{
  InterfaceFixture fixture;
  fixture.prepare();
  const bool invalid_taper = scenario == "signoff_invalid_taper";
  fixture.addNet("n1", invalid_taper ? 1205 : 1400);
  const bool invalid_resistance = scenario == "signoff_invalid_resistive_etch";
  const bool expanded_resistance = scenario == "signoff_expanding_resistive_etch";
  const bool invalid_capacitance = scenario == "signoff_invalid_capacitive_width";
  const bool closed_gap = scenario == "signoff_closed_capacitive_gap";
  const bool scaled = scenario == "signoff_scaled_geometry";
  const bool capacitive_etch = scenario == "signoff_capacitive_etch" || scaled;
  // Drawn width and gap are .2 um. Each domain changes its own geometry.
  std::ostringstream process;
  process << "HALF_NODE_SCALE_FACTOR=" << (scaled ? ".5" : "1")
          << "\nCONDUCTOR metal1 { THICKNESS=" << (invalid_taper ? ".2 SIDE_TANGENT=.1" : ".1")
          << " RPSQ=0.12 RESISTIVE_ONLY_ETCH="
          << (invalid_taper ? "0 CAPACITIVE_ONLY_ETCH=0"
              : invalid_resistance ? "0.15 CAPACITIVE_ONLY_ETCH=0"
              : expanded_resistance ? "-0.05 CAPACITIVE_ONLY_ETCH=0"
              : invalid_capacitance ? "0.02 CAPACITIVE_ONLY_ETCH=.15"
              : closed_gap ? "0.02 CAPACITIVE_ONLY_ETCH=-.15"
              : "0.02 CAPACITIVE_ONLY_ETCH=.01") << " }\n";
  fixture.setProcess(process.str());
  fixture.init();
  const auto path = fixture.directory() / "output/spef_writer/interface_test_TYPICAL_25C.spef";
  if (invalid_resistance || invalid_taper) {
    bool rejected = false;
    try {
      RCXI.runRCX();
    } catch (const std::runtime_error& error) {
      const std::string message = error.what();
      rejected = invalid_taper ? message.find("sidewalls overlap") != std::string::npos
          : message.find("invalid resistance wire width after ETCH/RESISTIVE_ONLY_ETCH") != std::string::npos;
    }
    require(rejected, "invalid domain geometry was accepted");
    require(!std::filesystem::exists(path), "invalid geometry published a SPEF");
    return;
  }

  RCXI.runRCX();
  auto& rc = RCXDM.getDatabase().get_rc_data();
  for (int net = 0; net < 2; ++net) {
    const auto& resistance = rc.get_corner_net_resistance_list(ircx::CornerNetIdx(0, net));
    // The resistance-only expansion changes R, while the capacitance query uses drawn geometry.
    const double expected_resistance = scaled ? 1.0 : expanded_resistance ? 0.4 : 0.75;
    require(resistance.size() == 1 && std::abs(resistance.front() - expected_resistance) < 1e-10,
            "Signoff resistance mismatched: actual=" + std::to_string(resistance.empty() ? -1.0 : resistance.front())
                + " expected=" + std::to_string(expected_resistance));
    const auto& ground = rc.get_corner_net_ground_capacitance_list(ircx::CornerNetIdx(0, net));
    // Degenerate etched geometry falls back to drawn width and spacing.
    const double width = scaled ? .08 : capacitive_etch ? .18 : .2;
    const double expected_ground = (scaled ? .6 : 1.2) * (1. + 10. * width - .25);
    require(ground.size() == 1 && std::abs(ground.front() - expected_ground) < 1e-10,
            "Signoff ground capacitance mismatched: actual=" + std::to_string(ground.empty() ? -1.0 : ground.front())
                + " expected=" + std::to_string(expected_ground));
  }
  const auto& coupling = rc.get_merged_coupling_capacitance_map();
  const double expected_coupling = scaled ? 1.2 : capacitive_etch ? 4.8 : 3.6;
  require(coupling.size() == 1 && std::abs(coupling.begin()->second.at(0) - expected_coupling) < 1e-10,
          "Signoff coupling mismatched: actual=" + std::to_string(coupling.empty() ? -1.0 : coupling.begin()->second.at(0))
              + " expected=" + std::to_string(expected_coupling));
  RCXI.destroyRCX();
  spef::SpefReader reader;
  require(reader.read(path.string()) && reader.getSpefFile()->nets.size() == 2,
          "Signoff extraction did not publish a readable two-net SPEF");
}

void checkPartitionedCapacitance()
{
  InterfaceFixture fixture;
  fixture.prepare();
  fixture.addNet("n1", 1400, 1000, 1400);
  fixture.addNet("n2", 1600, 1600, 2000);
  fixture.setProcess(R"(CONDUCTOR metal1 {THICKNESS=.1 RPSQ=.12
    ETCH_VS_WIDTH_AND_SPACING CAPACITIVE_ONLY {SPACINGS {.2 .4} VALUES {.01 .03}}})");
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
  for (const auto& [net, expected] : {std::pair{0,2.70}, std::pair{1,1.41}, std::pair{2,1.29}})
    require(std::abs(rc.get_corner_net_ground_capacitance_list({0, net}).at(0) - expected) < 1e-10,
            "capacitance piece reused its enclosing interval geometry");
  std::multiset<double> coupling;
  for (const auto& [key, values] : rc.get_merged_coupling_capacitance_map()) coupling.insert(values.at(0));
  require(coupling.size() == 2 && std::abs(*coupling.begin() - 2.4) < 1e-10 && std::abs(*coupling.rbegin() - 3.) < 1e-10,
          "piece coupling did not follow the changing neighbor gap");
}

}  // namespace ircx::test
