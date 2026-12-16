// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>

#include "DataManager.hpp"
#include "EMAnalyzer.hpp"
#include "EMIRReporter.hpp"
#include "GeometryDisplayWriter.h"
#include "GraphBuilder.hpp"
#include "IRAnalyzer.hpp"
#include "InstancePower.hpp"
#include "InstancePowerReader.hpp"
#include "Logger.hpp"
#include "PowerEdge.hpp"
#include "PowerEdgeType.hpp"
#include "PowerGraph.hpp"
#include "PowerNet.hpp"
#include "PowerNetType.hpp"
#include "PowerNode.hpp"
#include "PowerNodeType.hpp"
#include "PowerPin.hpp"
#include "PowerSource.hpp"
#include "PowerVia.hpp"
#include "PowerWireSegment.hpp"
#include "ResistanceNetworkReader.hpp"

namespace {

iemir::PowerGraph buildPowerGraph(const std::string& net_name, iemir::PowerNetType power_net_type)
{
  iemir::PowerGraph power_graph;
  power_graph.set_net_name(net_name);
  power_graph.set_net_type(power_net_type);

  iemir::PowerNode source_node;
  source_node.set_node_id(0);
  source_node.set_type(iemir::PowerNodeType::kSource);
  source_node.set_is_source(true);
  power_graph.get_node_list().push_back(source_node);
  power_graph.get_source_node_id_list().push_back(source_node.get_node_id());

  iemir::PowerNode instance_node;
  instance_node.set_node_id(1);
  instance_node.set_type(iemir::PowerNodeType::kInstancePin);
  instance_node.get_instance_id_set().insert(1);
  power_graph.get_node_list().push_back(instance_node);
  power_graph.get_instance_node_id_list_map()[1].push_back(instance_node.get_node_id());
  if (power_net_type == iemir::PowerNetType::kPower) {
    power_graph.get_instance_pin_node_id_list_map()[std::make_pair(1, "VDD")].push_back(instance_node.get_node_id());
  }

  iemir::PowerEdge power_edge;
  power_edge.set_edge_id(0);
  power_edge.set_type(iemir::PowerEdgeType::kWire);
  power_edge.set_first_node_id(source_node.get_node_id());
  power_edge.set_second_node_id(instance_node.get_node_id());
  power_edge.set_layer_idx(1);
  power_edge.set_layer_name("MET1");
  power_edge.set_width(1000);
  power_edge.set_resistance(1.0);
  power_graph.get_edge_list().push_back(power_edge);
  return power_graph;
}

bool checkPowerGraph(iemir::PowerGraph& power_graph, double expected_voltage)
{
  double voltage = power_graph.get_node_list()[1].get_voltage();
  double current = power_graph.get_edge_list()[0].get_current();
  return std::abs(voltage - expected_voltage) <= EMIR_ERROR && std::abs(current - 1.0) <= EMIR_ERROR;
}

bool checkSubMicroampLoad()
{
  constexpr double kLoadCurrent = 5.0e-7;
  iemir::InstancePower instance_power;
  instance_power.set_instance_id(1);
  instance_power.set_voltage(1.0);
  instance_power.set_average_current(kLoadCurrent);

  EMIRDM.getDatabase().get_instance_power_map().clear();
  EMIRDM.getDatabase().get_power_graph_map().clear();
  EMIRDM.getDatabase().get_instance_power_map()[1] = instance_power;
  EMIRDM.getDatabase().get_power_graph_map()["VDD"] = buildPowerGraph("VDD", iemir::PowerNetType::kPower);

  iemir::IRAnalyzer::initInst();
  EMIRIA.analyze();
  iemir::IRAnalyzer::destroyInst();

  iemir::PowerGraph& power_graph = EMIRDM.getDatabase().get_power_graph_map().at("VDD");
  const double voltage = power_graph.get_node_list()[1].get_voltage();
  const double current = power_graph.get_node_list()[1].get_current();
  const bool is_pass = std::abs(voltage - (1.0 - kLoadCurrent)) <= 1.0e-12 && std::abs(current + kLoadCurrent) <= 1.0e-12;
  EMIRDM.getDatabase().get_instance_power_map().clear();
  EMIRDM.getDatabase().get_power_graph_map().clear();
  return is_pass;
}

bool checkReport(const std::string& report_file_path, const std::string& content)
{
  std::ifstream report_file(report_file_path);
  std::string report_content((std::istreambuf_iterator<char>(report_file)), std::istreambuf_iterator<char>());
  return report_content.find(content) != std::string::npos;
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
    for (unsigned i = 0; i < size; ++i)
      value |= uint64_t(uint8_t(stream.get())) << (8 * i);
    return value;
  };
  char magic[8];
  stream.read(magic, 8);
  if (std::string(magic, 8) != "ECOSDSP1" || integer(4) != 1 || integer(4) != 2)
    throw std::runtime_error("Invalid display records: " + path.string());
  const auto size = integer(4);
  if (integer(4) != 0)
    throw std::runtime_error("Invalid display record size: " + path.string());
  const auto count = integer(8), index = integer(8);
  std::string text(size, '\0');
  stream.read(text.data(), size);
  DisplayRecords records{nlohmann::json::parse(text), {}};
  for (std::size_t i = 0; i < count; ++i) {
    stream.seekg(index + i * 8);
    const auto begin = integer(8), end = integer(8);
    std::vector<uint8_t> bytes(end - begin);
    stream.seekg(40 + size + begin);
    stream.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
    records.items.push_back(nlohmann::json::from_msgpack(bytes));
  }
  return records;
}

bool hasFiniteNumbers(const nlohmann::json& value)
{
  if (value.is_number_float())
    return std::isfinite(value.get<double>());
  return !value.is_structured() || std::all_of(value.begin(), value.end(), hasFiniteNumbers);
}

bool checkIRSpatial(const std::filesystem::path& directory)
{
  auto& graphs = EMIRDM.getDatabase().get_power_graph_map();
  std::size_t checked = 0;
  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    if (!entry.path().filename().string().ends_with("-nodes.gdisplay"))
      continue;
    const auto [meta, items] = readDisplayRecords(entry.path());
    if (meta.at("coordinate_unit") != "dbu" || meta.at("dbu_per_micron") != EMIRDM.getDatabase().get_micron_dbu())
      return false;
    auto& graph = graphs.at(meta.at("network").get<std::string>());
    if (items.size() != graph.get_node_list().size())
      return false;
    for (std::size_t i = 0; i < items.size(); ++i) {
      const auto& item = items[i];
      auto& node = graph.get_node_list()[i];
      if (item.at("x") != node.get_x() || item.at("y") != node.get_y() || item.at("voltage_v") != node.get_voltage())
        return false;
      const double drop = std::abs(node.get_voltage() - item.at("ideal_voltage_v").get<double>());
      if (std::abs(item.at("value").get<double>() - drop) > 1e-12)
        return false;
    }
    ++checked;
  }
  return checked == graphs.size();
}

bool checkRepeatedIRLoads(const std::filesystem::path& directory)
{
  auto field = [&](const std::string& name) {
    std::ifstream file(directory / "solver_diagnostics.csv");
    std::string header, row, key, value;
    std::getline(file, header);
    std::getline(file, row);
    std::istringstream keys(header), values(row);
    while (std::getline(keys, key, ',') && std::getline(values, value, ',')) {
      if (key == name)
        return value;
    }
    return std::string();
  };
  bool passed = true;
  for (const std::string method : {"auto", "hierarchical", "iccg", "sparse_lu"}) {
    EMIRDM.getConfig().ir_solver = method;
    EMIRDM.getDatabase().get_instance_power_map().clear();
    EMIRDM.getDatabase().get_power_graph_map().clear();
    iemir::InstancePower power;
    power.set_instance_id(1);
    power.set_voltage(1.0);
    power.set_average_current(5.e-7);
    EMIRDM.getDatabase().get_instance_power_map()[1] = power;
    EMIRDM.getDatabase().get_power_graph_map()["VDD"] = buildPowerGraph("VDD", iemir::PowerNetType::kPower);
    auto& graph = EMIRDM.getDatabase().get_power_graph_map()["VDD"];
    iemir::IRAnalyzer::initInst();
    EMIRIA.analyze();
    passed = passed && std::abs(graph.get_node_list()[1].get_voltage() - (1 - 5.e-7)) < 1.e-12;
    EMIRDM.getDatabase().get_instance_power_map()[1].set_average_current(2.e-6);
    EMIRIA.analyze();
    passed = passed && std::abs(graph.get_node_list()[1].get_voltage() - (1 - 2.e-6)) < 1.e-12 && field("matrix_reused") == "1";
    graph.get_edge_list()[0].set_resistance(3.0);
    EMIRIA.analyze();
    passed
        = passed && std::abs(graph.get_node_list()[1].get_voltage() - (1 - 6.e-6)) < 1.e-12 && field("matrix_reused") == "0" && field("symbolic_reused") == "1";
    EMIRDM.getDatabase().get_instance_power_map()[1].set_average_current(0.0);
    EMIRIA.analyze();
    passed = passed && graph.get_node_list()[1].get_voltage() == 1.0;
    iemir::IRAnalyzer::destroyInst();
  }
  EMIRDM.getConfig().ir_solver = "auto";
  EMIRDM.getDatabase().get_instance_power_map().clear();
  EMIRDM.getDatabase().get_power_graph_map().clear();
  return passed;
}

bool checkViaElectricalAndEMRules()
{
  auto& db = EMIRDM.getDatabase();
  db.set_micron_dbu(1000);
  db.get_power_net_map().clear();
  db.get_power_graph_map().clear();
  db.get_em_tech().clear();
  iemir::EMViaRule rule;
  rule.set_name("VIA2");
  rule.set_resistance_per_cut(12.0);
  rule.set_em_limit_ma(1.0);
  db.get_em_tech().get_via_rule_map()["VIA2"] = rule;
  // A misleading master name must not override its actual cut layer.
  rule.set_name("VIA1");
  rule.set_em_limit_ma(10.0);
  db.get_em_tech().get_via_rule_map()["VIA1"] = rule;
  iemir::EMMetalRule metal;
  metal.set_name("MET1");
  metal.set_resistance_per_square(1.0);
  metal.set_em_limit_ma_per_um(1.0);
  db.get_em_tech().get_metal_rule_map()["MET1"] = metal;
  bool ok = true;
  for (bool explicit_parasitics : {true, false}) {
    iemir::PowerNet net;
    net.set_net_name("VDD");
    net.set_type(iemir::PowerNetType::kPower);
    net.set_has_explicit_parasitics(explicit_parasitics);
    iemir::PowerWireSegment wire;
    wire.set_layer_idx(1);
    wire.set_layer_name("MET1");
    wire.set_second_x(1000);
    wire.set_width(1000);
    if (explicit_parasitics) wire.set_resistance(1.0);
    net.get_wire_segment_list().push_back(wire);
    iemir::PowerVia via;
    via.set_via_name("VIA1_CUSTOM");
    via.set_cut_layer_name("VIA2");
    via.set_bottom_layer_idx(1);
    via.set_top_layer_idx(2);
    via.set_cut_num(2);
    via.set_resistance(8.0);
    net.get_via_list().push_back(via);
    iemir::PowerPin pin;
    pin.set_layer_idx(1);
    pin.set_is_source(true);
    net.get_pin_list().push_back(pin);
    db.get_power_net_map()["VDD"] = net;
    iemir::GraphBuilder::initInst();
    EMIRGB.build();
    iemir::GraphBuilder::destroyInst();
    auto& graph = db.get_power_graph_map().at("VDD");
    graph.get_edge_list().reserve(graph.get_edge_list().size() + 1);
    auto edge_it = std::find_if(graph.get_edge_list().begin(), graph.get_edge_list().end(),
        [](auto& edge) { return edge.get_type() == iemir::PowerEdgeType::kVia; });
    if (edge_it == graph.get_edge_list().end()) { ok = false; continue; }
    auto& edge = *edge_it;
    graph.get_node_list()[edge.get_first_node_id()].set_voltage(1.0);
    graph.get_node_list()[edge.get_second_node_id()].set_voltage(0.996);
    auto legacy = edge;
    legacy.set_edge_id(graph.get_edge_list().size());
    legacy.set_cut_layer_name("");
    graph.get_edge_list().push_back(legacy);
    iemir::EMAnalyzer::initInst();
    EMIREA.analyze();
    iemir::EMAnalyzer::destroyInst();
    const double expected_r = explicit_parasitics ? 8.0 : 6.0;
    const double expected_current = 0.004 / expected_r;
    const bool passed = edge.get_resistance() == expected_r && edge.get_em_rule_name() == "VIA2"
        && std::abs(edge.get_current() - expected_current) < 1.e-12
        && std::abs(edge.get_em_limit() - 0.002) < 1.e-12
        && std::abs(edge.get_em_ratio_percent() - 100.0 * expected_current / 0.002) < 1.e-9;
    if (!passed) std::cerr << "Via physical-rule mismatch: explicit=" << explicit_parasitics
        << " R=" << edge.get_resistance() << " rule=" << edge.get_em_rule_name()
        << " current=" << edge.get_current() << " limit=" << edge.get_em_limit() << "\n";
    const auto& legacy_result = graph.get_edge_list().back().get_em_evaluation();
    ok = passed && legacy_result.status == iemir::EMEvalStatus::kEvaluated
        && std::abs(graph.get_edge_list().back().get_em_limit() - 0.020) < 1.e-12 && ok;
    // Known cut-layer identity is authoritative even if a master-name fallback exists.
    edge.set_cut_layer_name("VIA1_CUSTOM");
    iemir::EMAnalyzer::initInst();
    EMIREA.analyze();
    iemir::EMAnalyzer::destroyInst();
    ok = edge.get_em_evaluation().status == iemir::EMEvalStatus::kNoRule && !edge.get_has_em_limit()
        && graph.get_edge_list().back().get_em_evaluation().status == iemir::EMEvalStatus::kEvaluated && ok;
  }
  db.get_power_net_map().clear();
  db.get_power_graph_map().clear();
  db.get_em_tech().clear();
  return ok;
}

bool checkShiftedViaGraph(const std::filesystem::path& directory)
{
  iemir::PowerNet power_net;
  power_net.set_net_name("SHIFTED_VIA");
  power_net.set_type(iemir::PowerNetType::kPower);
  power_net.set_has_explicit_parasitics(true);

  iemir::PowerWireSegment bottom_wire;
  bottom_wire.set_layer_idx(1);
  bottom_wire.set_layer_name("MET1");
  bottom_wire.set_first_x(0);
  bottom_wire.set_first_y(0);
  bottom_wire.set_second_x(10);
  bottom_wire.set_second_y(0);
  bottom_wire.set_width(2);
  bottom_wire.set_resistance(1.0);
  power_net.get_wire_segment_list().push_back(bottom_wire);

  iemir::PowerWireSegment top_wire;
  top_wire.set_layer_idx(2);
  top_wire.set_layer_name("MET2");
  top_wire.set_first_x(20);
  top_wire.set_first_y(0);
  top_wire.set_second_x(30);
  top_wire.set_second_y(0);
  top_wire.set_width(2);
  top_wire.set_resistance(1.0);
  power_net.get_wire_segment_list().push_back(top_wire);

  iemir::PowerVia power_via;
  power_via.set_bottom_layer_idx(1);
  power_via.set_top_layer_idx(2);
  power_via.set_via_name("VIA_SHIFTED");
  power_via.set_x(12);
  power_via.set_y(0);
  power_via.set_bottom_x(10);
  power_via.set_bottom_y(0);
  power_via.set_top_x(20);
  power_via.set_top_y(0);
  power_via.set_cut_layer_name("VIA_EXPLICIT");
  power_via.set_cut_num(2);
  power_via.set_resistance(0.5);
  power_net.get_via_list().push_back(power_via);

  iemir::EMViaRule via_rule;
  via_rule.set_resistance_per_cut(4.0);
  EMIRDM.getDatabase().get_em_tech().get_via_rule_map()["VIA_EXPLICIT"] = via_rule;

  iemir::PowerPin source_pin;
  source_pin.set_layer_idx(1);
  source_pin.set_x(0);
  source_pin.set_y(0);
  source_pin.set_is_source(true);
  power_net.get_pin_list().push_back(source_pin);

  EMIRDM.getDatabase().get_power_net_map().clear();
  EMIRDM.getDatabase().get_power_net_map()[power_net.get_net_name()] = power_net;
  iemir::GraphBuilder::initInst();
  EMIRGB.build();
  iemir::GraphBuilder::destroyInst();

  iemir::PowerGraph& power_graph = EMIRDM.getDatabase().get_power_graph_map().at(power_net.get_net_name());
  auto& coordinate_node_map = power_graph.get_coordinate_node_id_map();
  bool is_pass = power_graph.get_is_connected() && power_graph.get_node_list().size() == 4 && power_graph.get_edge_list().size() == 3
                 && coordinate_node_map.count(std::make_tuple(1, 10, 0)) == 1 && coordinate_node_map.count(std::make_tuple(2, 20, 0)) == 1
                 && coordinate_node_map.count(std::make_tuple(1, 15, 0)) == 0 && coordinate_node_map.count(std::make_tuple(2, 15, 0)) == 0;
  for (auto& edge : power_graph.get_edge_list()) {
    if (edge.get_type() == iemir::PowerEdgeType::kVia) {
      is_pass = is_pass && edge.get_resistance() == 0.5;
    }
  }
  EMIRDM.getDatabase().set_design_name("shifted_via");
  EMIRDM.getDatabase().set_micron_dbu(1000);
  EMIRDM.getConfig().er_temp_directory_path = directory.string() + "/";
  for (auto& edge : power_graph.get_edge_list()) {
    if (edge.get_type() == iemir::PowerEdgeType::kVia) {
      edge.set_current(1.0e-6);
    }
  }
  // Duplicate landing geometry retains the first physical via's location.
  auto duplicate = power_via;
  duplicate.set_x(99);
  duplicate.set_bottom_x(10);
  duplicate.set_top_x(20);
  auto& physical_vias = EMIRDM.getDatabase().get_power_net_map().at(power_net.get_net_name()).get_via_list();
  physical_vias.push_back(duplicate);
  iemir::EMIRReporter::initInst();
  EMIRER.report();
  is_pass = is_pass && checkReport((directory / "shifted_via.em.worst").string(), "via VIA_SHIFTED  (0.012,0.000)")
            && checkReport((directory / "em.rpt").string(), "via VIA_SHIFTED  (0.012,0.000)")
            && checkReport((directory / "shifted_via.res_network").string(), "VIA_SHIFTED SHIFTED_VIA (0.012 0.000)")
            && checkReport((directory / "shifted_via.em.worst").string(), "1.000000e-06") && coordinate_node_map.count(std::make_tuple(1, 12, 0)) == 0
            && coordinate_node_map.count(std::make_tuple(2, 12, 0)) == 0;
  // Reusing the reporter after replacing physical data must rebuild its lookup.
  physical_vias.erase(physical_vias.begin());
  for (auto& edge : power_graph.get_edge_list()) {
    if (edge.get_type() == iemir::PowerEdgeType::kVia) {
      const auto first = edge.get_first_node_id();
      edge.set_first_node_id(edge.get_second_node_id());
      edge.set_second_node_id(first);
    }
  }
  EMIRER.report();
  is_pass = is_pass && checkReport((directory / "em.rpt").string(), "via VIA_SHIFTED  (0.099,0.000)")
            && checkReport((directory / "shifted_via.res_network").string(), "VIA_SHIFTED SHIFTED_VIA (0.099 0.000)");
  iemir::EMIRReporter::destroyInst();
  EMIRDM.getDatabase().get_power_net_map().clear();
  EMIRDM.getDatabase().get_power_graph_map().clear();
  EMIRDM.getDatabase().get_em_tech().get_via_rule_map().erase("VIA_EXPLICIT");
  return is_pass;
}

bool checkParallelViaPreservation()
{
  auto& database = EMIRDM.getDatabase();
  database.get_power_net_map().clear();
  database.get_power_graph_map().clear();
  database.get_em_tech().clear();

  iemir::EMViaRule rule;
  rule.set_resistance_per_cut(3.0);
  database.get_em_tech().get_via_rule_map()["CUT_PARALLEL"] = rule;
  iemir::EMMetalRule metal_rule;
  metal_rule.set_resistance_per_square(1.0);
  database.get_em_tech().get_metal_rule_map()["MET1"] = metal_rule;

  iemir::PowerNet power_net;
  power_net.set_net_name("PARALLEL_VIAS");
  power_net.set_type(iemir::PowerNetType::kPower);

  iemir::PowerWireSegment wire;
  wire.set_layer_idx(1);
  wire.set_layer_name("MET1");
  wire.set_first_x(0);
  wire.set_first_y(20);
  wire.set_second_x(10);
  wire.set_second_y(20);
  wire.set_width(10);
  power_net.get_wire_segment_list().push_back(wire);

  auto add_via = [&](const std::string& name, int cut_count) {
    iemir::PowerVia via;
    via.set_via_name(name);
    via.set_cut_layer_name("CUT_PARALLEL");
    via.set_bottom_layer_idx(1);
    via.set_top_layer_idx(2);
    via.set_x(10);
    via.set_y(20);
    via.set_cut_num(cut_count);
    power_net.get_via_list().push_back(via);
  };
  add_via("VIA_ONE_CUT", 1);
  add_via("VIA_TWO_CUT", 2);

  iemir::PowerPin source_pin;
  source_pin.set_layer_idx(1);
  source_pin.set_x(0);
  source_pin.set_y(20);
  source_pin.set_low_x(-1);
  source_pin.set_low_y(19);
  source_pin.set_high_x(1);
  source_pin.set_high_y(21);
  source_pin.set_is_source(true);
  power_net.get_pin_list().push_back(source_pin);
  database.get_power_net_map()[power_net.get_net_name()] = power_net;

  iemir::GraphBuilder::initInst();
  EMIRGB.build();
  iemir::GraphBuilder::destroyInst();

  auto& graph = database.get_power_graph_map().at(power_net.get_net_name());
  double conductance = 0.0;
  std::map<std::string, std::pair<int32_t, double>> via_data;
  for (auto& edge : graph.get_edge_list()) {
    if (edge.get_type() != iemir::PowerEdgeType::kVia) continue;
    conductance += 1.0 / edge.get_resistance();
    via_data[edge.get_via_name()] = {edge.get_cut_num(), edge.get_resistance()};
  }
  bool passed = graph.get_is_connected() && graph.get_node_list().size() == 3 && graph.get_edge_list().size() == 3
                && via_data.size() == 2 && via_data["VIA_ONE_CUT"] == std::make_pair(1, 3.0)
                && via_data["VIA_TWO_CUT"] == std::make_pair(2, 1.5) && std::abs(conductance - 1.0) < 1e-12;
  database.get_power_net_map().clear();
  database.get_power_graph_map().clear();
  database.get_em_tech().clear();
  return passed;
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

bool checkTechnologyResistanceFormula()
{
  iemir::EMMetalRule metal;
  metal.set_resistance_per_square(0.1122);
  metal.set_tnom_c(25.0);
  metal.set_coeff_rt1(3.242e-3);
  metal.set_coeff_rt2(6.79e-6);
  double wire_resistance_25c = metal.resistancePerSquareAt(25.0) * 1.0 / 0.16;
  double expected_100c = 0.1122 * (1.0 + 3.242e-3 * 75.0 + 6.79e-6 * 75.0 * 75.0);
  double via_resistance = 2.0 / 5.0;
  return std::abs(wire_resistance_25c - 0.70125) < 1e-12 && std::abs(metal.resistancePerSquareAt(100.0) - expected_100c) < 1e-12
         && std::abs(via_resistance - 0.4) < 1e-12;
}

bool checkPointSourceDoesNotShortNearbySegment()
{
  bool is_pass = true;
  // Exercise an interior contact, a shared endpoint, and an off-grid PLOC
  // just outside the wire end. Segment order must not affect the contact.
  for (bool reverse_order : {false, true}) {
    for (int32_t source_x : {12, 10, -1}) {
      iemir::PowerNet net;
      net.set_net_name("POINT_SOURCE");
      net.set_type(iemir::PowerNetType::kPower);
      net.set_has_explicit_parasitics(true);
      for (int32_t index : {0, 1}) {
        int32_t start = 10 * (reverse_order ? 1 - index : index);
        iemir::PowerWireSegment wire;
        wire.set_layer_idx(1);
        wire.set_layer_name("MET1");
        wire.set_first_x(start);
        wire.set_first_y(0);
        wire.set_second_x(start + 10);
        wire.set_second_y(0);
        wire.set_width(6);
        wire.set_resistance(1.0);
        net.get_wire_segment_list().push_back(wire);
      }
      iemir::PowerSource source;
      source.set_name("PLOC");
      source.set_net_name(net.get_net_name());
      source.set_net_type(net.get_type());
      source.set_layer_name("MET1");
      source.set_x(source_x);
      source.set_y(0);
      EMIRDM.getDatabase().get_power_net_map()[net.get_net_name()] = net;
      EMIRDM.getDatabase().get_power_source_list().push_back(source);
      iemir::GraphBuilder::initInst();
      EMIRGB.build();
      iemir::GraphBuilder::destroyInst();
      auto& graph = EMIRDM.getDatabase().get_power_graph_map().at(net.get_net_name());
      auto contact = graph.get_coordinate_node_id_map().at(std::make_tuple(1, std::max(source_x, 0), 0));
      is_pass = is_pass && graph.get_is_connected() && graph.get_source_node_id_list() == std::vector<std::size_t>{contact};
      double total_resistance = 0.0;
      for (auto& edge : graph.get_edge_list()) {
        total_resistance += edge.get_resistance();
      }
      is_pass = is_pass && std::abs(total_resistance - 2.0) < 1e-12;
      EMIRDM.getDatabase().get_power_source_list().clear();
      EMIRDM.getDatabase().get_power_net_map().clear();
      EMIRDM.getDatabase().get_power_graph_map().clear();
    }
  }
  return is_pass;
}

bool checkResistanceNetworkReader(const std::filesystem::path& directory)
{
  std::filesystem::path file_path = directory / "reference.res_network";
  std::ofstream output(file_path);
  output << "W 10 MET1 VDD 0 0 10 0 10 2 0 2 2 1 h\n";
  output << "WS 10_1 0 1 10 1 0 0 0 r 0.25 1\n";
  output << "W 11 MET2 VSS 20 0 22 0 22 8 20 8 2 0.75 v\n";
  output << "V 7 VIA1 VIA1_TEST VDD 1 2 2 0.1 0.2 0.5 7 0 0 0 r RULE LANDING 10_1\n";
  output.close();

  iemir::ResistanceNetwork network = iemir::ResistanceNetworkReader::read(file_path.string());
  const iemir::ResistanceWireSegmentRecord& explicit_segment = network.wire_segments.at(0);
  const iemir::ResistanceViaRecord& via = network.vias.at(0);
  return network.wire_segments.size() == 1 && network.vias.size() == 1 && explicit_segment.id == "10_1" && explicit_segment.layer_name == "MET1"
         && explicit_segment.net_name == "VDD" && std::abs(explicit_segment.resistance_ohm - 0.25) <= 1.0e-18 && via.id == "7" && via.layer_name == "VIA1"
         && via.net_name == "VDD" && via.cut_num == 2 && via.connected_wire_segment_ids == std::vector<std::string>{"10_1"}
         && std::abs(via.resistance_ohm - 0.5) <= 1.0e-18;
}

bool checkImportedPinAreaInjection()
{
  bool is_pass = true;
  // Nonuniform extraction intervals must yield 1:4:3 load weights at 10, 11,
  // and 14. A second pin introduces a subdivision at 12; its insertion order
  // must not alter the first pin's physical load distribution.
  for (bool filler_first : {false, true}) {
    for (bool pin_specific : {false, true}) {
      for (int32_t source_x : {0, 10}) {
        iemir::PowerNet net;
        net.set_net_name("VDD");
        net.set_type(iemir::PowerNetType::kPower);
        net.set_has_explicit_parasitics(true);
        std::vector<int32_t> coordinates{0, 10, 11, 14, 20};
        for (std::size_t i = 1; i < coordinates.size(); ++i) {
          iemir::PowerWireSegment wire;
          wire.set_layer_idx(1);
          wire.set_layer_name("MET1");
          wire.set_first_x(coordinates[i - 1]);
          wire.set_first_y(0);
          wire.set_second_x(coordinates[i]);
          wire.set_second_y(0);
          wire.set_width(2);
          wire.set_resistance(coordinates[i] - coordinates[i - 1]);
          net.get_wire_segment_list().push_back(wire);
        }
        iemir::PowerPin load;
        load.set_layer_idx(1);
        load.set_instance_id(1);
        load.set_pin_name("U1:VDD");
        load.set_x(12);
        load.set_y(0);
        load.set_low_x(9);
        load.set_high_x(15);
        load.set_low_y(-1);
        load.set_high_y(1);
        iemir::PowerPin filler = load;
        filler.set_instance_id(2);
        filler.set_pin_name("U2:VDD");
        filler.set_low_x(12);
        filler.set_high_x(12);
        net.get_pin_list() = filler_first ? std::vector<iemir::PowerPin>{filler, load} : std::vector<iemir::PowerPin>{load, filler};
        iemir::PowerSource source;
        source.set_name("PLOC");
        source.set_net_name("VDD");
        source.set_net_type(iemir::PowerNetType::kPower);
        source.set_layer_name("MET1");
        source.set_x(source_x);
        source.set_y(0);
        EMIRDM.getDatabase().get_power_net_map()["VDD"] = net;
        EMIRDM.getDatabase().get_power_source_list().push_back(source);
        iemir::InstancePower power;
        power.set_instance_id(1);
        power.set_voltage(1.0);
        power.set_average_current(8e-6);
        if (pin_specific) {
          power.get_average_current_by_pin_name_map()["VDD"] = 8e-6;
        }
        EMIRDM.getDatabase().get_instance_power_map()[1] = power;
        iemir::GraphBuilder::initInst();
        EMIRGB.build();
        iemir::GraphBuilder::destroyInst();
        iemir::IRAnalyzer::initInst();
        EMIRIA.analyze();
        iemir::IRAnalyzer::destroyInst();
        auto& graph = EMIRDM.getDatabase().get_power_graph_map().at("VDD");
        for (auto [x, expected_current] : std::map<int32_t, double>{{10, -1e-6}, {11, -4e-6}, {14, -3e-6}, {12, 0.0}}) {
          auto id = graph.get_coordinate_node_id_map().at(std::make_tuple(1, x, 0));
          is_pass = is_pass && std::abs(graph.get_node_list()[id].get_current() - expected_current) < 1e-15;
        }
        auto endpoint = graph.get_coordinate_node_id_map().at(std::make_tuple(1, 14, 0));
        double expected_drop = source_x == 0 ? 96e-6 : 16e-6;
        is_pass = is_pass && std::abs(graph.get_node_list()[endpoint].get_voltage() - (1.0 - expected_drop)) < 1e-12;
        EMIRDM.getDatabase().get_instance_power_map().clear();
        EMIRDM.getDatabase().get_power_source_list().clear();
        EMIRDM.getDatabase().get_power_net_map().clear();
        EMIRDM.getDatabase().get_power_graph_map().clear();
      }
    }
  }
  return is_pass;
}

bool checkViaUsesConnectedResistorJunction()
{
  iemir::ResistanceWireSegmentRecord rail;
  rail.id = "rail";
  rail.layer_name = "MET4";
  rail.net_name = "VDD";
  rail.first_x_um = rail.second_x_um = 235.0;
  rail.first_y_um = 231.0;
  rail.second_y_um = 233.8;
  iemir::ResistanceWireSegmentRecord pad = rail;
  pad.id = "pad";
  pad.first_y_um = 233.8;
  pad.second_y_um = 233.84;
  std::unordered_map<std::string, const iemir::ResistanceWireSegmentRecord*> segments{{"rail", &rail}, {"pad", &pad}};
  iemir::ResistanceViaRecord via;
  via.net_name = "VDD";
  via.x_um = 234.75;
  via.y_um = 233.84;
  for (const auto& ids : {std::vector<std::string>{"rail", "pad"}, std::vector<std::string>{"pad", "rail"}}) {
    via.connected_wire_segment_ids = ids;
    auto coordinate = iemir::ResistanceNetworkReader::connectionCoordinate(via, segments, "MET4");
    if (!coordinate || coordinate->first != 235.0 || coordinate->second != 233.8) {
      return false;
    }
  }
  // A single connected segment still uses projection; an unrelated layer
  // must not acquire a fabricated connection.
  via.connected_wire_segment_ids = {"pad"};
  auto coordinate = iemir::ResistanceNetworkReader::connectionCoordinate(via, segments, "MET4");
  return coordinate && coordinate->first == 235.0 && coordinate->second == 233.84
         && !iemir::ResistanceNetworkReader::connectionCoordinate(via, segments, "MET2");
}

}  // namespace

bool checkTinyEMValues()
{
  auto& database = EMIRDM.getDatabase();
  database.set_micron_dbu(1000);
  database.get_em_tech().clear();
  database.get_power_graph_map().clear();
  auto graph = buildPowerGraph("VDD", iemir::PowerNetType::kPower);
  graph.get_node_list()[0].set_voltage(std::ldexp(1.0, -60));
  graph.get_node_list()[1].set_voltage(0.0);
  graph.get_edge_list()[0].set_resistance(std::ldexp(1.0, -30));
  iemir::EMMetalRule rule;
  rule.set_name("MET1");
  rule.set_em_limit_ma_per_um(1000.0 * std::ldexp(1.0, -30));
  database.get_em_tech().get_metal_rule_map()["MET1"] = rule;
  database.get_power_graph_map()["VDD"] = graph;
  iemir::EMAnalyzer::initInst();
  EMIREA.analyze();
  auto& edge = database.get_power_graph_map()["VDD"].get_edge_list()[0];
  bool ok = edge.get_has_em_limit() && std::abs(edge.get_em_ratio_percent() - 100.0) < 1e-10
            && !edge.get_is_violation();
  iemir::EMAnalyzer::destroyInst();
  database.get_power_graph_map().clear();
  database.get_em_tech().clear();
  return ok;
}

bool checkEMStatesAndReports(const std::filesystem::path& directory)
{
  using Status = iemir::EMEvalStatus;
  auto& db = EMIRDM.getDatabase();
  db.get_power_graph_map().clear();
  db.get_em_tech().clear();
  db.set_micron_dbu(1000);
  db.set_design_name("em_states");
  auto graph = buildPowerGraph("VSS", iemir::PowerNetType::kGround);
  graph.get_node_list()[0].set_voltage(0.001);
  graph.get_node_list()[1].set_voltage(0.0);
  auto base = graph.get_edge_list()[0];
  auto add = [&](const std::string& name, double resistance, int width) {
    auto edge = base;
    edge.set_edge_id(graph.get_edge_list().size());
    edge.set_layer_name(name);
    edge.set_resistance(resistance);
    edge.set_width(width);
    graph.get_edge_list().push_back(edge);
  };
  add("UNKNOWN", 1.0, 1000);
  add("MET1", 0.0, 1000);
  add("MET1", -1.0, 1000);
  add("MET1", std::numeric_limits<double>::quiet_NaN(), 1000);
  add("MET1", std::numeric_limits<double>::infinity(), 1000);
  add("MET1", 1.0, 0);
  add("ZERO", 1.0, 1000);
  add("NAN", 1.0, 1000);
  add("INF", 1.0, 1000);
  add("NEG", 1.0, 1000);
  add("m-e-t1", 1.0, 1000);
  add("M1", 1.0, 1000);
  add("MET1", 2.0, 1000);
  add("MET1", 0.5, 1000);
  for (auto [name, limit] : std::vector<std::pair<std::string, double>>{
      {"MET1",1.0}, {"ZERO",0.0}, {"NAN",std::numeric_limits<double>::quiet_NaN()},
      {"INF",std::numeric_limits<double>::infinity()}, {"NEG",-1.0}}) {
    iemir::EMMetalRule rule;
    rule.set_name(name);
    rule.set_em_limit_ma_per_um(limit);
    db.get_em_tech().get_metal_rule_map()[name] = rule;
  }
  auto via = base;
  via.set_type(iemir::PowerEdgeType::kVia);
  via.set_via_name("VIA1_ARRAY");
  via.set_cut_num(2);
  graph.get_edge_list().push_back(via);
  via.set_cut_num(0);
  graph.get_edge_list().push_back(via);
  iemir::EMViaRule via_rule;
  via_rule.set_name("VIA1");
  via_rule.set_em_limit_ma(1.0);
  db.get_em_tech().get_via_rule_map()["VIA1"] = via_rule;
  auto excluded = base;
  excluded.set_is_em_checkable(false);
  excluded.set_resistance(0.0);
  graph.get_edge_list().push_back(excluded);
  auto invalid_node = base;
  invalid_node.set_second_node_id(999);
  graph.get_edge_list().push_back(invalid_node);
  db.get_power_graph_map()["VSS"] = graph;
  iemir::EMAnalyzer::initInst();
  EMIREA.analyze();
  auto& edges = db.get_power_graph_map()["VSS"].get_edge_list();
  const std::vector<Status> expected = {Status::kEvaluated, Status::kNoRule,
    Status::kInvalidResistance, Status::kInvalidResistance, Status::kInvalidResistance, Status::kInvalidResistance,
    Status::kInvalidGeometry, Status::kInvalidLimit, Status::kInvalidLimit, Status::kInvalidLimit, Status::kInvalidLimit,
    Status::kEvaluated, Status::kEvaluated, Status::kEvaluated, Status::kEvaluated, Status::kEvaluated,
    Status::kInvalidGeometry, Status::kExcluded, Status::kInvalidNode};
  bool ok = true;
  for (std::size_t i = 0; i < expected.size(); ++i) {
    if (edges[i].get_em_evaluation().status != expected[i]) {
      std::cerr << "EM status mismatch at " << i << "\n"; ok = false;
    }
  }
  ok = ok && !edges[0].get_is_violation() && edges[13].get_em_ratio_percent() == 50.0
       && edges[14].get_is_violation() && edges[15].get_em_ratio_percent() == 50.0
       && edges[11].get_em_evaluation().match == iemir::EMRuleMatch::kNormalized
       && edges[12].get_em_evaluation().match == iemir::EMRuleMatch::kAlias
       && edges[15].get_em_evaluation().match == iemir::EMRuleMatch::kFallback;
  EMIRDM.getConfig().er_temp_directory_path = directory.string() + "/";
  iemir::EMIRReporter::initInst();
  EMIRER.report();
  iemir::EMIRReporter::destroyInst();
  ok = ok && checkReport((directory / "em.rpt").string(), "N/A")
       && checkReport((directory / "em_evaluation.csv").string(), "NO_RULE,NOT_EVALUATED")
       && checkReport((directory / "em_summary.csv").string(), "18,6,1,11,1,1,33.333")
       && checkReport((directory / "em_states.res_network").string(), "N/A");
  // The duplicate normal reports must stay byte-identical, including N/A rows.
  auto read_text = [&](const std::string& filename) {
    std::ifstream file(directory / filename);
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
  };
  const auto normal_report = read_text("em.rpt");
  const auto worst_report = read_text("em_states.em.worst");
  ok = ok && !normal_report.empty() && normal_report == read_text("em_states.em");
  const std::string expected_first_row = "MET1  (0.000,0.000 0.000,0.000)\t200%  VSS  1  0.000  2.000000e-03\n";
  std::istringstream worst_lines(worst_report);
  std::string line;
  while (std::getline(worst_lines, line)) {
    if (!line.empty() && line.front() != '#' && line.rfind("Design : ", 0) != 0) break;
  }
  ok = ok && line + "\n" == expected_first_row;
  // Via columns have the same order in both formats.
  std::istringstream normal_lines(normal_report);
  while (std::getline(normal_lines, line)) {
    if (line.rfind("via ", 0) == 0) ok = ok && worst_report.find(line + "\n") != std::string::npos;
  }
  // Publish a second solved network, then remove it and republish.
  auto smaller_graph = buildPowerGraph("VDD", iemir::PowerNetType::kPower);
  db.get_power_graph_map()["VDD"] = std::move(smaller_graph);
  iemir::EMIRReporter::initInst();
  EMIRER.report();
  iemir::EMIRReporter::destroyInst();
  ok = ok && std::filesystem::exists(directory / "em-1.gdisplay") && std::filesystem::exists(directory / "ir-1-0.gdisplay")
       && std::filesystem::exists(directory / "ir-1-nodes.gdisplay");
  db.get_power_graph_map().erase("VDD");

  // Rule replacement must be reflected even when the analyzer singleton is reused.
  db.get_em_tech().get_metal_rule_map()["MET1"].set_em_limit_ma_per_um(2.0);
  EMIREA.analyze();
  ok = ok && edges[0].get_em_ratio_percent() == 50.0;
  db.get_power_graph_map()["VSS"].get_node_list()[0].set_voltage(std::numeric_limits<double>::infinity());
  EMIREA.analyze();
  ok = ok && edges[0].get_em_evaluation().status == Status::kNonFiniteInput;
  auto& diverged = db.get_power_graph_map().at("VSS");
  diverged.set_source_voltage(std::numeric_limits<double>::infinity());
  diverged.get_node_list()[1].set_voltage(std::numeric_limits<double>::quiet_NaN());
  db.get_power_graph_map().try_emplace("EMPTY");
  iemir::EMIRReporter::initInst();
  EMIRER.report();
  iemir::EMIRReporter::destroyInst();

  const auto [em_meta, em_items] = readDisplayRecords(directory / "em-0.gdisplay");
  const auto [ir_meta, ir_items] = readDisplayRecords(directory / "ir-0-nodes.gdisplay");
  const auto all_layer = directory / "ir-0-0.gdisplay";
  ok = ok && em_meta.at("network") == "VSS" && !em_items.empty() && std::ranges::all_of(em_items, hasFiniteNumbers) && ir_meta.at("network") == "VSS"
       && ir_items.size() == 2 && std::ranges::all_of(ir_items, hasFiniteNumbers)
       && std::ranges::all_of(
           ir_items, [](const auto& item) { return item.at("value").is_null() && item.at("voltage_v").is_null() && item.at("ideal_voltage_v").is_null(); })
       && checkReport(all_layer.string(), "\"layer\":\"\"") && !std::filesystem::exists(directory / "em-1.gdisplay")
       && checkReport((directory / "ir_drop.json").string(), "\"value\":null") && !std::filesystem::exists(directory / "ir-0-1.gdisplay")
       && !std::filesystem::exists(directory / "ir-1-0.gdisplay") && !std::filesystem::exists(directory / "ir-1-nodes.gdisplay");

  using Writer = ecc::geometry::GeometryDisplayWriter;
  const auto nested_path = directory / "nested.gdisplay";
  Writer nested(nested_path, {{"kind", "test"}, {"key", "nested"}, {"label", "Nested values"}}, Writer::Encoding::kRecords);
  nested.record({{"nested", {1, 1.5, std::numeric_limits<double>::quiet_NaN(), {{"infinity", -std::numeric_limits<double>::infinity()}}}}});
  nested.finish();
  ok = ok && readDisplayRecords(nested_path).items == std::vector<nlohmann::json>{{{"nested", {1, 1.5, nullptr, {{"infinity", nullptr}}}}}};
  iemir::EMAnalyzer::destroyInst();
  db.get_power_graph_map().clear();
  db.get_em_tech().clear();
  return ok;
}

int main(int argc, char* argv[])
{
  if (argc > 1) {
    try {
      for (int argument_index = 1; argument_index < argc; argument_index++) {
        iemir::ResistanceNetworkReader::read(argv[argument_index]);
      }
    } catch (const std::exception& error) {
      std::cerr << error.what() << "\n";
      return 1;
    }
    return 0;
  }

  iemir::Logger::initInst();
  iemir::DataManager::initInst();

  std::filesystem::path report_directory_path = std::filesystem::temp_directory_path() / "iemir_ir_em_test";
  std::filesystem::remove_all(report_directory_path);
  std::filesystem::create_directories(report_directory_path);
  EMIRDM.getConfig().ia_temp_directory_path = report_directory_path.string() + "/";
  EMIRDM.getConfig().gb_temp_directory_path = report_directory_path.string() + "/";

  setenv("ECC_EMIR_FULL_REPORTS", "1", 1);
  bool is_pass = checkViaElectricalAndEMRules() && checkTinyEMValues() && checkEMStatesAndReports(report_directory_path) && checkInstancePowerReader(report_directory_path)
                 && checkTechnologyResistanceFormula()
                 && checkResistanceNetworkReader(report_directory_path)
                 && checkShiftedViaGraph(report_directory_path) && checkParallelViaPreservation()
                 && checkPointSourceDoesNotShortNearbySegment() && checkImportedPinAreaInjection()
                 && checkViaUsesConnectedResistorJunction() && checkSubMicroampLoad() && checkRepeatedIRLoads(report_directory_path);
  EMIRDM.getDatabase().set_design_name("test_design");
  EMIRDM.getDatabase().set_micron_dbu(1000);
  iemir::EMMetalRule metal_rule;
  metal_rule.set_name("MET1");
  metal_rule.set_em_limit_ma_per_um(1.0);
  EMIRDM.getDatabase().get_em_tech().get_metal_rule_map()["MET1"] = metal_rule;
  iemir::InstancePower instance_power;
  instance_power.set_instance_id(1);
  instance_power.set_voltage(1.0);
  instance_power.set_internal_power(1.0);
  instance_power.set_average_current(1.0);
  instance_power.get_average_current_by_pin_name_map()["VDD"] = 1.0;
  EMIRDM.getDatabase().get_instance_power_map()[instance_power.get_instance_id()] = instance_power;
  EMIRDM.getDatabase().get_power_graph_map()["VDD"] = buildPowerGraph("VDD", iemir::PowerNetType::kPower);
  EMIRDM.getDatabase().get_power_graph_map()["VSS"] = buildPowerGraph("VSS", iemir::PowerNetType::kGround);

  iemir::IRAnalyzer::initInst();
  EMIRIA.analyze();
  iemir::IRAnalyzer::destroyInst();

  iemir::EMAnalyzer::initInst();
  EMIREA.analyze();
  iemir::EMAnalyzer::destroyInst();

  is_pass = is_pass && checkPowerGraph(EMIRDM.getDatabase().get_power_graph_map()["VDD"], 0.0)
            && checkPowerGraph(EMIRDM.getDatabase().get_power_graph_map()["VSS"], 1.0);
  is_pass = is_pass && checkReport((report_directory_path / "solver_diagnostics.csv").string(), "relative_l2_residual");
  EMIRDM.getConfig().er_temp_directory_path = report_directory_path.string() + "/";
  iemir::EMIRReporter::initInst();
  EMIRER.report();
  iemir::EMIRReporter::destroyInst();
  is_pass = is_pass && checkIRSpatial(report_directory_path) && checkReport((report_directory_path / "ir.rpt").string(), "#voltage #ideal_volt")
            && checkReport((report_directory_path / "em.rpt").string(), "# For wires: #layer #end-to-end_coordinates #EM_Ratio #Current_value")
            && checkReport((report_directory_path / "test_design.ir.worst").string(), "#x_y_location")
            && checkReport((report_directory_path / "test_design.em.worst").string(), "#current")
            && checkReport((report_directory_path / "test_design.res_network").string(), "em_limit(A)")
            && checkReport((report_directory_path / "test_design.res_network").string(), "100000");

  // Also verify default compact mode omits legacy full dumps while preserving core reports and .gdisplay assets.
  unsetenv("ECC_EMIR_FULL_REPORTS");
  std::filesystem::path compact_dir = std::filesystem::temp_directory_path() / "iemir_ir_em_compact_test";
  std::filesystem::remove_all(compact_dir);
  std::filesystem::create_directories(compact_dir);
  EMIRDM.getConfig().er_temp_directory_path = compact_dir.string() + "/";
  iemir::EMIRReporter::initInst();
  EMIRER.report();
  iemir::EMIRReporter::destroyInst();
  is_pass = is_pass && std::filesystem::exists(compact_dir / "ir.rpt") && std::filesystem::exists(compact_dir / "em.rpt")
            && std::filesystem::exists(compact_dir / "em_summary.csv") && std::filesystem::exists(compact_dir / "ir-0-nodes.gdisplay")
            && !std::filesystem::exists(compact_dir / "ir_drop.json") && !std::filesystem::exists(compact_dir / "test_design.ir.worst")
            && !std::filesystem::exists(compact_dir / "test_design.em.worst") && !std::filesystem::exists(compact_dir / "em_evaluation.csv")
            && !std::filesystem::exists(compact_dir / "test_design.res_network");
  std::filesystem::remove_all(compact_dir);
  std::filesystem::remove_all(report_directory_path);

  iemir::DataManager::destroyInst();
  iemir::Logger::destroyInst();
  return is_pass ? 0 : 1;
}
