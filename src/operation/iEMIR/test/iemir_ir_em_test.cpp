// SPDX-License-Identifier: MulanPSL-2.0
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "Analysis.hpp"
#include "Design.hpp"
#include "GeometryDisplayWriter.h"
#include "GridBuilder.hpp"
#include "Reports.hpp"
#include "RunOutput.hpp"
#include "Technology.hpp"

namespace {
using namespace iemir;

void require(bool condition, const std::string& message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::string readText(const std::filesystem::path& path)
{
  std::ifstream stream(path);
  require(stream.good(), "Cannot open expected output file: " + path.string());
  return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

struct DisplayRecords
{
  nlohmann::json metadata;
  std::vector<nlohmann::json> items;
};

DisplayRecords readDisplayRecords(const std::filesystem::path& path)
{
  std::ifstream stream(path, std::ios::binary);
  stream.exceptions(std::ios::failbit | std::ios::badbit);
  auto integer = [&](unsigned size) {
    uint64_t value = 0;
    for (unsigned i = 0; i < size; ++i) {
      value |= uint64_t(uint8_t(stream.get())) << (8 * i);
    }
    return value;
  };
  char magic[8];
  stream.read(magic, 8);
  require(std::string(magic, 8) == "ECOSDSP1" && integer(4) == 1 && integer(4) == 2, "Invalid display records: " + path.string());
  const auto size = integer(4);
  require(integer(4) == 0, "Invalid display record size: " + path.string());
  const auto count = integer(8);
  const auto index = integer(8);
  std::string text(size, '\0');
  stream.read(text.data(), static_cast<std::streamsize>(size));
  DisplayRecords records{nlohmann::json::parse(text), {}};
  for (std::size_t i = 0; i < count; ++i) {
    stream.seekg(static_cast<std::streamoff>(index + i * 8));
    const auto begin = integer(8);
    const auto end = integer(8);
    std::vector<uint8_t> bytes(end - begin);
    stream.seekg(static_cast<std::streamoff>(40 + size + begin));
    stream.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    records.items.push_back(nlohmann::json::from_msgpack(bytes));
  }
  return records;
}

bool hasFiniteNumbers(const nlohmann::json& value)
{
  if (value.is_number_float()) {
    return std::isfinite(value.get<double>());
  }
  return !value.is_structured() || std::all_of(value.begin(), value.end(), hasFiniteNumbers);
}

NetGrid makeSimpleNetGrid(const std::string& net_name, NetType type, double resistance_ohm = 1.0)
{
  NetGrid g;
  g.net_name = net_name;
  g.net_type = type;
  g.nodes.push_back(GridNode{0, 1, {0, 0}, true});
  g.nodes.push_back(GridNode{1, 1, {1000, 0}, false});
  g.source_node_ids = {0};
  g.instance_nodes[1] = {1};
  g.instance_pin_nodes[{1, type == NetType::kPower ? "VDD" : "VSS"}] = {1};

  GridEdge e;
  e.id = 0;
  e.kind = EdgeKind::kWire;
  e.first_node = 0;
  e.second_node = 1;
  e.resistance_ohm = resistance_ohm;
  e.em_checkable = true;
  e.wire = WireGeometry{1, "MET1", 1000, 1000};
  g.edges.push_back(std::move(e));
  return g;
}

Design makeSimpleDesign(const std::string& name = "test_design")
{
  Design d;
  d.name = name;
  d.micron_dbu = 1000;
  d.layer_names[1] = "MET1";
  d.layer_names[2] = "MET2";
  d.instance_name_to_id["u0"] = 1;
  d.instance_id_to_name[1] = "u0";
  return d;
}

void checkSubMicroampAndRepeatedLoads()
{
  const auto design = makeSimpleDesign();
  PowerGrid grid;
  grid.nets.push_back(makeSimpleNetGrid("VDD", NetType::kPower, 1.0));

  for (const SolverMethod method : {SolverMethod::kHierarchical, SolverMethod::kIccg}) {
    SolverConfig cfg;
    cfg.method = method;
    auto prepared = prepareIR(grid, cfg);

    FrameLoads l1;
    l1.instances[1] = GenericLoad{1.0, 5.e-7};
    const auto s1 = solveIRSnapshot(design, grid, prepared, l1, false);
    require(std::abs(s1.nets[0].node_voltages_v[1] - (1.0 - 5.e-7)) < 1e-12, "sub-microamp voltage wrong");
    require(std::abs(s1.nets[0].node_currents_a[1] + 5.e-7) < 1e-12, "sub-microamp current wrong");

    FrameLoads l2;
    l2.instances[1] = GenericLoad{1.0, 2.e-6};
    const auto s2 = solveIRSnapshot(design, grid, prepared, l2, false);
    require(std::abs(s2.nets[0].node_voltages_v[1] - (1.0 - 2.e-6)) < 1e-12, "repeated load voltage wrong");
    require(s2.nets[0].diagnostic.solver.reused_matrix, "repeated load did not reuse matrix");
    require(s2.nets[0].diagnostic.solver.numeric_preparations == 1, "repeated load refactorized matrix");

    FrameLoads l0;
    l0.instances[1] = GenericLoad{1.0, 0.0};
    const auto s0 = solveIRSnapshot(design, grid, prepared, l0, false);
    require(s0.nets[0].node_voltages_v[1] == 1.0, "zero load did not yield ideal voltage");
  }
}

void checkAllSourceNetworkDiagnostics()
{
  Design design = makeSimpleDesign("all_source");
  PhysicalNet pnet;
  pnet.name = "VDD";
  pnet.type = NetType::kPower;
  pnet.pin_connections[{1, "VDD"}] = {true, true, true};
  design.nets.push_back(pnet);
  PhysicalNet gnet;
  gnet.name = "VSS";
  gnet.type = NetType::kGround;
  gnet.pin_connections[{1, "VSS"}] = {true, true, true};
  design.nets.push_back(gnet);

  PowerGrid grid;
  NetGrid ng;
  ng.net_name = "VDD";
  ng.net_type = NetType::kPower;
  ng.nodes.push_back(GridNode{0, 1, {0, 0}, true});
  ng.source_node_ids = {0};
  ng.instance_nodes[1] = {0};
  ng.instance_pin_nodes[{1, "VDD"}] = {0};
  grid.nets.push_back(ng);

  FrameLoads loads;
  loads.instances[1] = std::vector<SupplyLoad>{{"VDD", "VSS", 1.0, 0.002}};

  for (const SolverMethod method : {SolverMethod::kHierarchical, SolverMethod::kIccg}) {
    SolverConfig cfg;
    cfg.method = method;
    auto prepared = prepareIR(grid, cfg);
    const auto snap = solveIRSnapshot(design, grid, prepared, loads, true);
    const auto& diag = snap.nets[0].diagnostic;
    require(diag.solver.method == solverMethodName(method), "all-source net reported wrong solver method");
    require(std::abs(diag.pin_current_coverage_pct - 100.0) < 1e-12, "all-source net lost pin_current_coverage_pct");
    require(std::abs(diag.source_node_load_current_a + 0.002) < 1e-12, "all-source net load current wrong");
  }
}

void checkViaCutLayerAndParallelVias()
{
  Design design = makeSimpleDesign("via_rules");
  PhysicalNet net;
  net.name = "VDD";
  net.type = NetType::kPower;
  net.wires.push_back(WireSegment{1, "MET1", {0, 0}, {1000, 0}, 1000, true});
  net.wires.push_back(WireSegment{2, "MET2", {0, 0}, {1000, 0}, 1000, true});
  net.vias.push_back(PhysicalVia{"VIA1_CUSTOM_A", "MET1", "MET2", "VIA2", 1, 2, {500, 0}, 2, 0.02, {-50, -50, 50, 50}});
  net.vias.push_back(PhysicalVia{"VIA1_CUSTOM_B", "MET1", "MET2", "VIA2", 1, 2, {500, 0}, 4, 0.04, {-80, -80, 80, 80}});
  design.nets.push_back(std::move(net));

  Technology tech;
  MetalRule m1{"MET1", 1.0, 25.0, 0.0, 0.0, true, 1.0, 0.0};
  MetalRule m2{"MET2", 1.0, 25.0, 0.0, 0.0, true, 1.0, 0.0};
  ViaRule v1{"VIA1", 1.0, true, 10.0, "MET1", "MET2"};
  ViaRule v2{"VIA2", 12.0, true, 1.0, "MET1", "MET2"};
  tech.addMetalRule(m1);
  tech.addMetalRule(m2);
  tech.addViaRule(v1);
  tech.addViaRule(v2);

  const auto grid = buildPowerGrid(design, tech, {{"S0", {0, 0}, "MET1", "VDD"}}, 25.0);
  require(grid.nets.size() == 1, "expected one net");
  std::vector<const GridEdge*> via_edges;
  for (const auto& edge : grid.nets[0].edges) {
    if (edge.kind == EdgeKind::kVia) {
      via_edges.push_back(&edge);
    }
  }
  require(via_edges.size() == 2, "parallel physical vias were collapsed");
  require(std::abs(via_edges[0]->resistance_ohm - 6.0) < 1e-12, "2-cut via resistance wrong");
  require(std::abs(via_edges[1]->resistance_ohm - 3.0) < 1e-12, "4-cut via resistance wrong");

  Snapshot snap;
  NetIRSolution sol;
  sol.net_name = "VDD";
  sol.source_voltage_v = 1.0;
  sol.node_voltages_v.assign(grid.nets[0].nodes.size(), 1.0);
  sol.node_voltages_v[via_edges[0]->second_node] = 0.988;
  snap.nets.push_back(std::move(sol));

  const auto em = evaluateEM(design, grid, tech, snap, 100.0);
  const auto& e0 = em.nets[0].edges[via_edges[0]->id];
  const auto& e1 = em.nets[0].edges[via_edges[1]->id];
  require(e0.isEvaluated() && e0.rule_name == "VIA2" && std::abs(e0.em_ratio_percent - 100.0) < 1e-9,
          "via EM did not use VIA2 cut layer");
  require(e1.isEvaluated() && e1.rule_name == "VIA2" && std::abs(e1.em_ratio_percent - 100.0) < 1e-9,
          "second parallel via EM wrong");
}

void checkTechnologyTemperatureAndTinyEM()
{
  Technology tech;
  MetalRule m1;
  m1.name = "MET1";
  m1.resistance_per_square = 0.1;
  m1.tnom_c = 25.0;
  m1.coeff_rt1 = 0.004;
  m1.coeff_rt2 = 1e-5;
  m1.has_em_rule = true;
  m1.em_limit_ma_per_um = 1000.0 * std::ldexp(1.0, -30);
  tech.addMetalRule(m1);

  const double r_at_75 = tech.findMetal("MET1")->resistancePerSquareAt(75.0);
  const double expected = 0.1 * (1.0 + 0.004 * 50.0 + 1e-5 * 2500.0);
  require(std::abs(r_at_75 - expected) < 1e-15, "temperature resistance formula wrong");
  require(tech.findMetal("met1") == nullptr, "case-folded met1 must not match MET1");
  require(tech.findMetal("M1") == nullptr, "legacy M1 alias must not exist");
  require(tech.findMetal("T4M2") == nullptr, "legacy T4M2 alias must not exist");

  const auto design = makeSimpleDesign();
  PowerGrid grid;
  grid.nets.push_back(makeSimpleNetGrid("VDD", NetType::kPower, std::ldexp(1.0, -30)));
  Snapshot snap;
  NetIRSolution sol;
  sol.net_name = "VDD";
  sol.source_voltage_v = 0.0;
  sol.node_voltages_v = {std::ldexp(1.0, -60), 0.0};
  snap.nets.push_back(std::move(sol));
  const auto em = evaluateEM(design, grid, tech, snap, 100.0);
  const auto& eval = em.nets[0].edges[0];
  require(eval.isEvaluated() && std::abs(eval.em_ratio_percent - 100.0) < 1e-10 && !eval.is_violation,
          "tiny EM evaluation precision failed");
}

void checkTechnologyFileParsing(const std::filesystem::path& workdir)
{
  std::filesystem::create_directories(workdir);
  const auto tech_path = workdir / "ics55_sample.tech";
  std::ofstream(tech_path) << "# ICsprout55 sample\n"
                              "HALF_NODE_SCALE_FACTOR 0.9\n"
                              "units {\n  resistance 1ohm\n  length 1um\n  current 1ma\n}\n"
                              "metal MET1 {\n  Tnom 25.0\n  Coeff_RT1 3.242E-03\n  Coeff_RT2 6.79E-06\n"
                              "  em 1.5\n  Resistance 0.1417\n}\n"
                              "via VIA1 {\n  em 0.135\n  UpperLayer MET2\n  LowerLayer MET1\n  Resistance 2\n}\n"
                              "dielectric PASS6 {\n  thickness 0.66\n}\n";
  const Technology parsed = Technology::parseFile(tech_path);
  require(std::abs(parsed.halfNodeScaleFactor() - 0.9) < 1e-12, "HALF_NODE_SCALE_FACTOR not parsed");
  require(parsed.metalRuleCount() == 1 && parsed.viaRuleCount() == 1, "metal/via count mismatch after units block");
  const auto* m1 = parsed.findMetal("MET1");
  const auto* v1 = parsed.findVia("VIA1");
  require(m1 != nullptr && std::abs(m1->resistance_per_square - 0.1417) < 1e-12 && m1->has_em_rule && std::abs(m1->em_limit_ma_per_um - 1.5) < 1e-12,
          "MET1 rule mismatch");
  require(v1 != nullptr && std::abs(v1->resistance_per_cut - 2.0) < 1e-12 && v1->has_em_rule && std::abs(v1->em_limit_ma - 0.135) < 1e-12,
          "VIA1 rule mismatch");
  require(parsed.findMetal("met1") == nullptr && parsed.findVia("via1") == nullptr, "exact case matching violated");
}

bool checkInstancePowerReader(const std::filesystem::path& directory)
{
  std::filesystem::path file_path = directory / "instance_power.tsv";
  for (const std::string& comments : {std::string(), std::string("# iEMIR_INSTANCE_POWER_V1\n"),
                                      std::string("# iEMIR_INSTANCE_POWER_V3\n"),
                                      std::string("\n  # instance power exported by another producer\n")}) {
    std::ofstream output(file_path);
    output << comments;
    output << "instance_name\tvoltage_v\tinternal_power_w\tswitching_power_w\tleakage_power_w\ttotal_power_w\taverage_current_a\n";
    output << "  # comment between header and data\n";
    output << "U1\t1.2\t1e-6\t2e-6\t3e-6\t6e-6\t5e-6\n";
    output.close();
    std::vector<iemir::InstancePowerRecord> records = iemir::InstancePowerReader::read(file_path.string());
    if (records.size() != 1 || records.front().instance_name != "U1" || std::abs(records.front().total_power - 6.0e-6) > 1.0e-18
        || std::abs(records.front().average_current - 5.0e-6) > 1.0e-18) {
      return false;
    }
  }
  return true;
}

void checkEMStatesReportsAndDisplays(const std::filesystem::path& workdir)
{
  using Status = EMEvalStatus;
  Design design = makeSimpleDesign("em_states");
  PowerGrid grid;
  auto vss = makeSimpleNetGrid("VSS", NetType::kGround, 1.0);
  auto addWire = [&](const std::string& layer, double r, int32_t w) {
    GridEdge e = vss.edges[0];
    e.id = vss.edges.size();
    e.wire.layer_name = layer;
    e.resistance_ohm = r;
    e.wire.width = w;
    vss.edges.push_back(std::move(e));
  };
  addWire("UNKNOWN", 1.0, 1000);                                    // 1: NO_RULE
  addWire("MET1", 0.0, 1000);                                       // 2: INVALID_RESISTANCE
  addWire("MET1", -1.0, 1000);                                      // 3: INVALID_RESISTANCE
  addWire("MET1", std::numeric_limits<double>::quiet_NaN(), 1000);  // 4: INVALID_RESISTANCE
  addWire("MET1", std::numeric_limits<double>::infinity(), 1000);   // 5: INVALID_RESISTANCE
  addWire("MET1", 1.0, 0);                                          // 6: INVALID_GEOMETRY
  addWire("ZERO", 1.0, 1000);                                       // 7: INVALID_LIMIT
  addWire("NEG", 1.0, 1000);                                        // 8: INVALID_LIMIT
  addWire("met1", 2.0, 1000);                                       // 9: NO_RULE (case-sensitive exact match)
  addWire("M1", 1.0, 1000);                                         // 10: NO_RULE (hardcoded alias deleted)
  addWire("MET1", 0.5, 1000);                                       // 11: EVALUATED (200%, violation)

  GridEdge via_ok;
  via_ok.id = vss.edges.size();
  via_ok.kind = EdgeKind::kVia;
  via_ok.first_node = 0;
  via_ok.second_node = 1;
  via_ok.resistance_ohm = 1.0;
  via_ok.em_checkable = true;
  via_ok.via = ViaGeometry{"VIA1_ARRAY", "MET1", "VIA1", {500, 0}, 2, 0.02, {-10, -10, 10, 10}};
  vss.edges.push_back(via_ok);                                      // 12: EVALUATED (50%)

  GridEdge via_bad = via_ok;
  via_bad.id = vss.edges.size();
  via_bad.via.cut_count = 0;
  vss.edges.push_back(via_bad);                                     // 13: INVALID_GEOMETRY

  GridEdge excluded = vss.edges[0];
  excluded.id = vss.edges.size();
  excluded.em_checkable = false;
  excluded.resistance_ohm = 0.0;
  vss.edges.push_back(excluded);                                    // 14: EXCLUDED

  GridEdge bad_node = vss.edges[0];
  bad_node.id = vss.edges.size();
  bad_node.second_node = 999;
  vss.edges.push_back(bad_node);                                    // 15: INVALID_NODE

  grid.nets.push_back(std::move(vss));

  Technology tech;
  for (auto [name, limit] : std::vector<std::pair<std::string, double>>{{"MET1", 1.0}, {"ZERO", 0.0}, {"NEG", -1.0}}) {
    MetalRule rule;
    rule.name = name;
    rule.has_em_rule = true;
    rule.em_limit_ma_per_um = limit;
    tech.addMetalRule(rule);
  }
  ViaRule vr;
  vr.name = "VIA1";
  vr.has_em_rule = true;
  vr.em_limit_ma = 1.0;
  tech.addViaRule(vr);

  Snapshot snap;
  NetIRSolution sol;
  sol.net_name = "VSS";
  sol.net_type = NetType::kGround;
  sol.source_voltage_v = 0.0;
  sol.node_voltages_v = {0.001, 0.0};
  sol.node_currents_a = {0.0, 0.0};
  snap.nets.push_back(sol);

  const auto em = evaluateEM(design, grid, tech, snap, 100.0);
  const std::vector<Status> expected = {
      Status::kEvaluated,         Status::kNoRule,           Status::kInvalidResistance, Status::kInvalidResistance,
      Status::kInvalidResistance, Status::kInvalidResistance, Status::kInvalidGeometry,  Status::kInvalidLimit,
      Status::kInvalidLimit,      Status::kNoRule,           Status::kNoRule,            Status::kEvaluated,
      Status::kEvaluated,         Status::kInvalidGeometry,  Status::kExcluded,          Status::kInvalidNode,
  };
  require(em.nets[0].edges.size() == expected.size(), "edge count mismatch");
  for (std::size_t i = 0; i < expected.size(); ++i) {
    require(em.nets[0].edges[i].status == expected[i], "EM status mismatch at index " + std::to_string(i));
  }
  require(em.nets[0].edges[11].is_violation && em.nets[0].edges[11].em_ratio_percent == 200.0, "violation detection wrong");
  require(em.nets[0].edges[12].em_ratio_percent == 50.0, "via EM ratio wrong");
  require(em.summary.applicable == 15 && em.summary.evaluated == 3 && em.summary.no_rule == 3
              && em.summary.invalid_input == 9 && em.summary.excluded == 1 && em.summary.violations == 1,
          "EM summary counts wrong");

  // Verify owned cleanup preserves unrelated caller files (including unrelated .tmp files)
  // while removing stale owned .tmp files, and rejects symlinks at owned destinations.
  RunOutput output(workdir);
  output.prepare();
  const auto unrelated = workdir / "user_note.txt";
  const auto unrelated_diag_tmp = output.diagnosticsDir() / "user_notes.tmp";
  const auto owned_diag_tmp = output.diagnosticsDir() / "solver_diagnostics.csv.tmp";
  std::ofstream(unrelated) << "keep me";
  std::ofstream(unrelated_diag_tmp) << "keep tmp";
  std::ofstream(owned_diag_tmp) << "stale owned tmp";
  output.cleanStaleOwnedArtifacts();
  require(std::filesystem::exists(unrelated), "cleanStaleOwnedArtifacts deleted unrelated caller file");
  require(std::filesystem::exists(unrelated_diag_tmp), "cleanStaleOwnedArtifacts deleted unrelated .tmp file");
  require(!std::filesystem::exists(owned_diag_tmp), "cleanStaleOwnedArtifacts missed stale owned .tmp file");

  {
    const auto symlink_dir = workdir / "symlink_guard";
    std::filesystem::create_directories(symlink_dir);
    const auto external_file = workdir / "external_input.txt";
    std::ofstream(external_file) << "do not truncate";
    std::filesystem::create_symlink(external_file, symlink_dir / "emir.log");
    bool rejected = false;
    try {
      RunOutput bad_out(symlink_dir);
      bad_out.prepare();
    } catch (const std::runtime_error&) {
      rejected = true;
    }
    require(rejected, "RunOutput::prepare followed emir.log symlink");
    require(readText(external_file) == "do not truncate", "external file truncated through symlink");
  }

  WindowAnalysisResult ir_res;
  ir_res.selected_snapshot = snap;
  publishAllOutputs(output, design, grid, ir_res, em);

  const auto rep_dir = output.reporterDir();
  require(readText(rep_dir / "em.rpt").find("200%") != std::string::npos, "em.rpt missing worst violation");
  require(readText(rep_dir / "em.rpt").find("N/A") != std::string::npos, "em.rpt missing N/A");
  require(readText(rep_dir / "em_summary.csv").find("15,3,3,9,1,1,") != std::string::npos, "em_summary.csv wrong");
  require(!std::filesystem::exists(rep_dir / "ir_drop.json"), "legacy ir_drop.json should not be emitted");
  require(!std::filesystem::exists(rep_dir / "em_states.ir.worst"), "legacy .ir.worst should not be emitted");
  require(!std::filesystem::exists(rep_dir / "em_states.em.worst"), "legacy .em.worst should not be emitted");
  require(!std::filesystem::exists(rep_dir / "em_states.res_network"), "legacy .res_network should not be emitted");
  require(!std::filesystem::exists(rep_dir / "em_evaluation.csv"), "legacy em_evaluation.csv should not be emitted");
  require(!std::filesystem::exists(rep_dir / "ir_windows.tsv"), "average mode must not emit ir_windows.tsv");

  grid.nets.push_back(makeSimpleNetGrid("VDD", NetType::kPower, 1.0));
  NetIRSolution vdd_sol;
  vdd_sol.net_name = "VDD";
  vdd_sol.source_voltage_v = 1.0;
  vdd_sol.node_voltages_v = {1.0, 0.99};
  vdd_sol.node_currents_a = {0.0, -0.01};
  ir_res.selected_snapshot.nets.push_back(vdd_sol);
  auto em2 = evaluateEM(design, grid, tech, ir_res.selected_snapshot, 100.0);
  publishAllOutputs(output, design, grid, ir_res, em2);
  require(std::filesystem::exists(rep_dir / "em-1.gdisplay") && std::filesystem::exists(rep_dir / "ir-1-nodes.gdisplay"),
          "second net displays not published");

  grid.nets.pop_back();
  ir_res.selected_snapshot.nets.pop_back();
  ir_res.selected_snapshot.nets[0].source_voltage_v = std::numeric_limits<double>::infinity();
  ir_res.selected_snapshot.nets[0].node_voltages_v[0] = std::numeric_limits<double>::infinity();
  ir_res.selected_snapshot.nets[0].node_voltages_v[1] = std::numeric_limits<double>::quiet_NaN();
  auto em_div = evaluateEM(design, grid, tech, ir_res.selected_snapshot, 100.0);
  publishAllOutputs(output, design, grid, ir_res, em_div);

  const auto [em_meta, em_items] = readDisplayRecords(rep_dir / "em-0.gdisplay");
  const auto [ir_meta, ir_items] = readDisplayRecords(rep_dir / "ir-0-nodes.gdisplay");
  require(em_meta.at("network") == "VSS" && !em_items.empty() && std::ranges::all_of(em_items, hasFiniteNumbers),
          "em-0.gdisplay invalid");
  require(ir_meta.at("network") == "VSS" && ir_items.size() == 2 && std::ranges::all_of(ir_items, hasFiniteNumbers),
          "ir-0-nodes.gdisplay invalid");
  require(std::ranges::all_of(ir_items, [](const auto& item) {
    return item.at("value").is_null() && item.at("voltage_v").is_null() && item.at("ideal_voltage_v").is_null();
  }), "non-finite IR nodes not serialized as null");
  require(std::filesystem::exists(rep_dir / "ir-0-0.gdisplay") && !std::filesystem::exists(rep_dir / "ir-0-1.gdisplay"),
          "all-layer IR grid should exist without layer grid when values are non-finite");
  require(!std::filesystem::exists(rep_dir / "em-1.gdisplay") && !std::filesystem::exists(rep_dir / "ir-1-nodes.gdisplay"),
          "stale displays from prior run were not removed");
}

void checkBoundedTopKReports(const std::filesystem::path& workdir)
{
  const auto topk_dir = workdir / "topk";
  std::filesystem::create_directories(topk_dir);
  Design design;
  design.name = "topk_test";
  design.micron_dbu = 1000;
  design.layer_names = {{1, "MET1"}};

  PowerGrid grid;
  Snapshot snap;
  EMResult em;
  em.summary.threshold_percent = 100.0;

  for (int n_idx = 0; n_idx < 2; ++n_idx) {
    const std::string net_name = n_idx == 0 ? "VDD" : "VSS";
    const NetType net_type = n_idx == 0 ? NetType::kPower : NetType::kGround;
    NetGrid ng;
    ng.net_name = net_name;
    ng.net_type = net_type;
    ng.source_node_ids = {0};

    NetIRSolution sol;
    sol.net_name = net_name;
    sol.net_type = net_type;
    sol.source_voltage_v = n_idx == 0 ? 1.0 : 0.0;

    NetEMResult nem;
    nem.net_name = net_name;

    for (std::size_t i = 0; i < 1500; ++i) {
      ng.nodes.push_back(GridNode{i, 1, {static_cast<int32_t>(i * 100), n_idx * 1000}, i == 0});
      const double drop = (n_idx == 0 ? 1e-4 : 1e-5) * static_cast<double>(i);
      sol.node_voltages_v.push_back(n_idx == 0 ? (1.0 - drop) : drop);
      sol.node_currents_a.push_back(0.0);
      if (i > 0) {
        GridEdge edge;
        edge.id = i - 1;
        edge.kind = EdgeKind::kWire;
        edge.first_node = i - 1;
        edge.second_node = i;
        edge.resistance_ohm = 1.0;
        edge.em_checkable = true;
        edge.wire = WireGeometry{1, "MET1", 1000, 100};
        ng.edges.push_back(edge);

        EdgeEMEvaluation ev;
        ev.status = EMEvalStatus::kEvaluated;
        ev.rule_name = "MET1";
        ev.current_a = 1e-4 * static_cast<double>(i);
        ev.em_limit_a = 0.1;
        ev.em_ratio_percent = 100.0 * ev.current_a / ev.em_limit_a + (n_idx == 0 ? 10.0 : 0.0);
        ev.is_violation = ev.em_ratio_percent > 100.0;
        nem.edges.push_back(ev);
        ++em.summary.applicable;
        ++em.summary.evaluated;
        if (ev.is_violation) ++em.summary.violations;
      }
    }
    grid.nets.push_back(std::move(ng));
    snap.nets.push_back(std::move(sol));
    em.nets.push_back(std::move(nem));
  }

  const auto ir_path = topk_dir / "ir.rpt";
  const auto em_path = topk_dir / "em.rpt";
  const auto em_sum = topk_dir / "em_summary.csv";
  writeIRReport(ir_path, design, grid, snap);
  writeEMReport(em_path, design, grid, snap, em);
  writeEMSummary(em_sum, em);

  std::size_t vdd_rows = 0, vss_rows = 0;
  double first_vdd = -1.0, first_vss = -1.0;
  {
    std::ifstream in(ir_path);
    std::string line;
    while (std::getline(in, line)) {
      if (line.empty() || line[0] == '#' || line.starts_with("Design")) continue;
      std::istringstream iss(line);
      double v = 0.0, ideal = 0.0;
      std::string net;
      if (iss >> v >> ideal >> net) {
        if (net == "VDD") {
          if (first_vdd < 0.0) first_vdd = std::abs(ideal - v);
          ++vdd_rows;
        } else if (net == "VSS") {
          if (first_vss < 0.0) first_vss = std::abs(ideal - v);
          ++vss_rows;
        }
      }
    }
  }
  require(vdd_rows == 1000 && vss_rows == 1000, "per-net IR top-1000 truncation failed");
  require(std::abs(first_vdd - 1499e-4) < 1e-8 && std::abs(first_vss - 1499e-5) < 1e-8,
          "worst per-net IR node lost in bounded heap");

  std::size_t em_rows = 0;
  double first_em_ratio = -1.0;
  {
    std::ifstream in(em_path);
    std::string line;
    while (std::getline(in, line)) {
      if (line.empty() || line[0] == '#' || line.starts_with("Design")) continue;
      ++em_rows;
      if (first_em_ratio < 0.0) {
        const auto pct = line.find('%');
        const auto tab = line.find('\t');
        require(pct != std::string::npos && tab != std::string::npos, "malformed EM row");
        first_em_ratio = std::stod(line.substr(tab + 1, pct - tab - 1));
      }
    }
  }
  require(em_rows == 1000, "global EM top-1000 truncation failed");
  require(std::abs(first_em_ratio - 159.9) < 1e-4, "worst global EM edge lost in bounded heap");
  require(readText(em_sum).find("2998,2998,0,0,0,") != std::string::npos,
          "EM summary must count all untruncated edges");
}

}  // namespace

int main()
{
  const auto workdir = std::filesystem::temp_directory_path() / ("iemir_ir_em_test_" + std::to_string(getpid()));
  std::filesystem::remove_all(workdir);
  int status = 0;
  try {
    checkSubMicroampAndRepeatedLoads();
    checkAllSourceNetworkDiagnostics();
    checkViaCutLayerAndParallelVias();
    checkTechnologyTemperatureAndTinyEM();
    checkTechnologyFileParsing(workdir);
    checkInstancePowerReader(workdir);
    checkEMStatesReportsAndDisplays(workdir);
    checkBoundedTopKReports(workdir);
    std::cout << "All iEMIR unit tests passed\n";
  } catch (const std::exception& error) {
    std::cerr << "iemir_ir_em_test failed: " << error.what() << "\n";
    status = 1;
  }
  std::filesystem::remove_all(workdir);
  return status;
}
