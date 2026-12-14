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
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "LVSReporter.hpp"

#include <fstream>

#include "GeometryDisplayWriter.h"
#include "LVSHeader.hpp"
#include "Logger.hpp"
#include "Utility.hpp"

namespace ilvs {

namespace {

class AtomicReportFile
{
 public:
  explicit AtomicReportFile(const std::string& path) : _path(path), _temporary(path + ".tmp")
  {
    LVSUTIL.removeOutputFile(_temporary);
    _stream.open(_temporary);
    if (!_stream) {
      removeTemporary();
      throw std::runtime_error(LVSUTIL.getString("Failed to open report '", _temporary, "'"));
    }
  }

  ~AtomicReportFile() { removeTemporary(); }

  std::ofstream& stream() { return _stream; }

  void close()
  {
    _stream.flush();
    const bool flushed = !_stream.fail();
    _stream.close();
    if (!flushed || _stream.fail()) {
      throw std::runtime_error(LVSUTIL.getString("Failed to write report '", _temporary, "'"));
    }
  }

  void publish()
  {
    std::error_code error;
    std::filesystem::rename(_temporary, _path, error);
    if (error) {
      throw std::runtime_error(LVSUTIL.getString("Failed to publish report '", _path, "': ", error.message()));
    }
    _published = true;
  }

 private:
  void removeTemporary()
  {
    if (_stream.is_open()) {
      _stream.close();
    }
    if (!_published) {
      std::error_code error;
      std::filesystem::remove(_temporary, error);
    }
  }

  std::string _path;
  std::string _temporary;
  std::ofstream _stream;
  bool _published = false;
};

}  // namespace

struct LVSReporter::LRModel
{
  std::string rpt_file_path;
  std::string json_file_path;
  std::unordered_map<int32_t, const Violation*> first_power_open_by_component;
  std::unordered_map<const Violation*, std::vector<int32_t>> island_shape_indices;
};

struct LVSReporter::LVSConnectivitySummaryRow
{
  std::string connectivity;
  int64_t open_num = 0;
  int64_t short_num = 0;
  int64_t connected_num = 0;
  int64_t total_num = 0;
};

struct LVSReporter::LVSEntitySummaryRow
{
  std::string entity;
  int64_t netlist_num = 0;
  int64_t def_num = 0;
  int64_t difference_num = 0;
};

// public

void LVSReporter::initInst()
{
  if (_lr_instance == nullptr) {
    _lr_instance = new LVSReporter();
  }
}

LVSReporter& LVSReporter::getInst()
{
  if (_lr_instance == nullptr) {
    LVSLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_lr_instance;
}

void LVSReporter::destroyInst()
{
  if (_lr_instance != nullptr) {
    delete _lr_instance;
    _lr_instance = nullptr;
  }
}

// function

void LVSReporter::report()
{
  Monitor monitor;
  LVSLOG.info(Loc::current(), "Starting...");

  LRModel lr_model = initLRModel();
  std::vector<LVSEntitySummaryRow> entity_summary_row_list = getEntitySummaryRowList();
  std::vector<LVSConnectivitySummaryRow> connectivity_summary_row_list = getConnectivitySummaryRowList();
  std::vector<fort::char_table> summary_table_list = getSummaryTableList(entity_summary_row_list, connectivity_summary_row_list);
  std::vector<Violation> marker_short_violation_list = buildShortMarkerViolations();
  std::vector<const Violation*> violation_list = getViolationList(marker_short_violation_list);
  // With repeated runs, invalidate the previous completion marker before updating its siblings.
  LVSUTIL.removeOutputFile(lr_model.json_file_path);
  try {
    indexPowerOpenIslands(lr_model, violation_list);
    LVSLOG.info(Loc::current(), "Writing RPT...");
    outputRPT(lr_model, summary_table_list, violation_list);
    LVSLOG.info(Loc::current(), "Writing JSON...");
    outputJson(lr_model, violation_list, entity_summary_row_list, connectivity_summary_row_list);
  } catch (const std::exception& error) {
    LVSLOG.error(Loc::current(), "Failed to write LVS reports: ", error.what());
  }
  printSummary(summary_table_list);

  LVSLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

// private

LVSReporter* LVSReporter::_lr_instance = nullptr;

LVSReporter::LRModel LVSReporter::initLRModel()
{
  LRModel lr_model;
  lr_model.rpt_file_path = LVSUTIL.getString(LVSDM.getConfig().lr_temp_directory_path, "ilvs.rpt");
  lr_model.json_file_path = LVSUTIL.getString(LVSDM.getConfig().lr_temp_directory_path, "ilvs.json");
  return lr_model;
}

std::vector<fort::char_table> LVSReporter::getSummaryTableList(const std::vector<LVSEntitySummaryRow>& entity_summary_row_list,
                                                               const std::vector<LVSConnectivitySummaryRow>& connectivity_summary_row_list)
{
  fort::char_table entity_summary_table;
  {
    entity_summary_table.set_cell_text_align(fort::text_align::right);
    entity_summary_table << fort::header << "Entity"
                         << "NETLIST"
                         << "DEF"
                         << "Difference" << fort::endr;
    for (const LVSEntitySummaryRow& row : entity_summary_row_list) {
      entity_summary_table << row.entity << row.netlist_num << row.def_num << row.difference_num << fort::endr;
    }
  }

  fort::char_table connectivity_summary_table;
  {
    connectivity_summary_table.set_cell_text_align(fort::text_align::right);
    connectivity_summary_table << fort::header << "Connectivity"
                               << "Open"
                               << "Short"
                               << "Connected"
                               << "Total" << fort::endr;
    for (const LVSConnectivitySummaryRow& row : connectivity_summary_row_list) {
      connectivity_summary_table << row.connectivity << getCountPercentageText(row.open_num, row.total_num)
                                 << getCountPercentageText(row.short_num, row.total_num) << getCountPercentageText(row.connected_num, row.total_num)
                                 << row.total_num << fort::endr;
    }
  }

  std::vector<fort::char_table> summary_table_list;
  summary_table_list.push_back(std::move(entity_summary_table));
  summary_table_list.push_back(std::move(connectivity_summary_table));
  return summary_table_list;
}

std::vector<LVSReporter::LVSEntitySummaryRow> LVSReporter::getEntitySummaryRowList()
{
  ECSummary& ec_summary = LVSDM.getDatabase().get_summary().ec_summary;
  LVSEntitySummaryRow io_row;
  io_row.entity = "IO(without pg)";
  io_row.netlist_num = ec_summary.netlist_io_num;
  io_row.def_num = ec_summary.def_io_num;
  io_row.difference_num = ec_summary.io_difference_num;
  LVSEntitySummaryRow instance_row;
  instance_row.entity = "Instance";
  instance_row.netlist_num = ec_summary.netlist_instance_num;
  instance_row.def_num = ec_summary.def_instance_num;
  instance_row.difference_num = ec_summary.instance_difference_num;
  LVSEntitySummaryRow net_row;
  net_row.entity = "Net";
  net_row.netlist_num = ec_summary.netlist_net_num;
  net_row.def_num = ec_summary.def_net_num;
  net_row.difference_num = ec_summary.net_difference_num;
  return {std::move(io_row), std::move(instance_row), std::move(net_row)};
}

std::vector<LVSReporter::LVSConnectivitySummaryRow> LVSReporter::getConnectivitySummaryRowList()
{
  const DefData& def_data = LVSDM.getDatabase().get_def_data();
  const auto& def_net_map = def_data.get_net_map();
  const PhysicalGraph& physical_graph = def_data.get_physical_graph();
  const auto& power_net_set = physical_graph.get_power_net_name_set();
  const auto& ground_net_set = physical_graph.get_ground_net_name_set();

  int64_t routing_short_num = 0;
  int64_t power_short_num = 0;
  int64_t ground_short_num = 0;
  for (const ShortMarker& marker : physical_graph.get_short_marker_list()) {
    const std::string& first_net = physical_graph.get_net_name(marker.first_net_id);
    const std::string* second_net = marker.second_net_id >= 0 ? &physical_graph.get_net_name(marker.second_net_id) : nullptr;
    bool touches_power = power_net_set.contains(first_net) || (second_net != nullptr && power_net_set.contains(*second_net));
    bool touches_ground = ground_net_set.contains(first_net) || (second_net != nullptr && ground_net_set.contains(*second_net));
    bool has_signal_net = def_net_map.contains(first_net) || (second_net != nullptr && def_net_map.contains(*second_net));
    if (touches_power) {
      ++power_short_num;
    }
    if (touches_ground) {
      ++ground_short_num;
    }
    if (!touches_power && !touches_ground && has_signal_net) {
      ++routing_short_num;
    }
  }

  std::vector<LVSConnectivitySummaryRow> row_list;
  int64_t routing_total_num = static_cast<int64_t>(def_net_map.size());
  int64_t routing_open_num = static_cast<int64_t>(getRoutingOpenNetNameSet().size());
  addConnectivitySummaryRow(row_list, "Routing", routing_open_num, routing_short_num,
                            std::max<int64_t>(routing_total_num - routing_open_num - routing_short_num, 0), routing_total_num);

  int64_t power_total_num = static_cast<int64_t>(physical_graph.get_power_instance_pin_net_map().size());
  int64_t power_open_num = static_cast<int64_t>(getPowerOpenTerminalNameSet(ConnectType::kPower).size());
  addConnectivitySummaryRow(row_list, "Power VDD", power_open_num, power_short_num, std::max<int64_t>(power_total_num - power_open_num - power_short_num, 0),
                            power_total_num);

  int64_t ground_total_num = static_cast<int64_t>(physical_graph.get_ground_instance_pin_net_map().size());
  int64_t ground_open_num = static_cast<int64_t>(getPowerOpenTerminalNameSet(ConnectType::kGround).size());
  addConnectivitySummaryRow(row_list, "Power VSS", ground_open_num, ground_short_num,
                            std::max<int64_t>(ground_total_num - ground_open_num - ground_short_num, 0), ground_total_num);
  return row_list;
}

void LVSReporter::addConnectivitySummaryRow(std::vector<LVSConnectivitySummaryRow>& row_list, const std::string& connectivity, int64_t open_num,
                                            int64_t short_num, int64_t connected_num, int64_t total_num)
{
  LVSConnectivitySummaryRow row;
  row.connectivity = connectivity;
  row.open_num = open_num;
  row.short_num = short_num;
  row.connected_num = connected_num;
  row.total_num = total_num;
  row_list.push_back(std::move(row));
}

std::string LVSReporter::getCountPercentageText(int64_t count, int64_t total_count)
{
  std::ostringstream stream;
  stream << count << " (" << std::fixed << std::setprecision(2) << getPercentage(count, total_count) << "%)";
  return stream.str();
}

double LVSReporter::getPercentage(int64_t count, int64_t total_count)
{
  if (total_count == 0) {
    return 0.0;
  }
  double percentage = static_cast<double>(count) * 100.0 / static_cast<double>(total_count);
  return std::round(percentage * 100.0) / 100.0;
}

std::set<std::string> LVSReporter::getRoutingOpenNetNameSet()
{
  const auto& def_net_map = LVSDM.getDatabase().get_def_data().get_net_map();
  const RCSummary& rc_summary = LVSDM.getDatabase().get_summary().rc_summary;
  std::set<std::string> open_net_name_set;
  for (const Violation& violation : rc_summary.violation_list) {
    if (violation.get_violation_type() == ViolationType::kRoutingOpen && LVSUTIL.exist(def_net_map, violation.get_net_name())) {
      open_net_name_set.insert(violation.get_net_name());
    }
  }
  return open_net_name_set;
}

std::set<std::string> LVSReporter::getPowerOpenTerminalNameSet(ConnectType connect_type)
{
  Summary& summary = LVSDM.getDatabase().get_summary();
  PhysicalGraph& physical_graph = LVSDM.getDatabase().get_def_data().get_physical_graph();
  std::unordered_map<std::string, std::string>& instance_pin_net_map
      = connect_type == ConnectType::kPower ? physical_graph.get_power_instance_pin_net_map() : physical_graph.get_ground_instance_pin_net_map();
  ViolationType violation_type = connect_type == ConnectType::kPower ? ViolationType::kPowerOpenVDD : ViolationType::kPowerOpenVSS;
  std::set<std::string> terminal_name_set;
  for (Violation& violation : summary.pc_summary.violation_list) {
    if (violation.get_violation_type() != violation_type) {
      continue;
    }
    for (const std::string& terminal_name : violation.get_terminal_name_list()) {
      if (LVSUTIL.exist(instance_pin_net_map, terminal_name)) {
        terminal_name_set.insert(terminal_name);
      }
    }
  }
  return terminal_name_set;
}

std::vector<Violation> LVSReporter::buildShortMarkerViolations()
{
  const PhysicalGraph& physical_graph = LVSDM.getDatabase().get_def_data().get_physical_graph();
  const auto& marker_list = physical_graph.get_short_marker_list();
  std::vector<Violation> violations;
  violations.reserve(marker_list.size());
  for (const ShortMarker& marker : marker_list) {
    const std::string& first_net = physical_graph.get_net_name(marker.first_net_id);
    Violation violation;
    violation.set_violation_type(ViolationType::kRoutingShort);
    if (marker.second_net_id >= 0) {
      std::vector<std::string> related_nets = {first_net, physical_graph.get_net_name(marker.second_net_id)};
      std::sort(related_nets.begin(), related_nets.end());
      violation.set_net_name(related_nets.front());
      violation.set_related_net_name_list(std::move(related_nets));
    } else {
      violation.set_net_name(first_net);
      violation.set_related_net_name_list({first_net});
      if (marker.is_obstacle_short()) {
        violation.set_instance_name(physical_graph.get_obs_instance_name(marker.obs_instance_id));
      }
    }
    violation.set_shape_list({marker.bounds});
    violations.push_back(std::move(violation));
  }
  return violations;
}

void LVSReporter::indexPowerOpenIslands(LRModel& lr_model, const std::vector<const Violation*>& violation_list)
{
  const PhysicalGraph& physical_graph = LVSDM.getDatabase().get_def_data().get_physical_graph();
  const auto& pg_terminals = physical_graph.get_pg_terminal_component_map();
  // The first open shows the entire global component. Later opens show only their own PG island.
  std::unordered_map<int32_t, std::unordered_map<int32_t, const Violation*>> islands_by_net;
  for (const Violation* violation : violation_list) {
    const auto type = violation->get_violation_type();
    if (type != ViolationType::kPowerOpenVDD && type != ViolationType::kPowerOpenVSS) {
      continue;
    }
    bool needs_island = false;
    for (int32_t component_id : violation->get_component_id_list()) {
      if (!lr_model.first_power_open_by_component.emplace(component_id, violation).second) {
        needs_island = true;
      }
    }
    if (!needs_island) {
      continue;
    }
    // PDNChecker groups disconnected terminals by net and PG component.
    int32_t net_id = physical_graph.getNetId(violation->get_net_name());
    auto& islands = islands_by_net[net_id];
    for (const auto& terminal : violation->get_terminal_name_list()) {
      auto iter = pg_terminals.find(terminal);
      if (iter != pg_terminals.end() && iter->second >= 0) {
        islands.emplace(iter->second, violation);
      }
    }
  }

  for (const auto& [net_id, islands] : islands_by_net) {
    const auto* pg_ids = physical_graph.getPGNetRoutingShapeComponentIdList(net_id);
    const auto* routing_graph = physical_graph.getNetRoutingGraph(net_id);
    if (pg_ids == nullptr || routing_graph == nullptr || islands.empty()) {
      continue;
    }
    const size_t count = std::min(pg_ids->size(), routing_graph->get_routing_shape_list().size());
    for (size_t idx = 0; idx < count; ++idx) {
      auto iter = islands.find((*pg_ids)[idx]);
      if (iter != islands.end()) {
        lr_model.island_shape_indices[iter->second].push_back(static_cast<int32_t>(idx));
      }
    }
  }
}

std::vector<Shape> LVSReporter::getViolationComponentShapeList(const LRModel& lr_model, const Violation& violation, int32_t component_id)
{
  const PhysicalGraph& physical_graph = LVSDM.getDatabase().get_def_data().get_physical_graph();
  const auto type = violation.get_violation_type();
  if (type != ViolationType::kPowerOpenVDD && type != ViolationType::kPowerOpenVSS) {
    return physical_graph.get_component_shape_list(component_id);
  }
  auto first_open = lr_model.first_power_open_by_component.find(component_id);
  if (first_open == lr_model.first_power_open_by_component.end() || first_open->second == &violation) {
    return physical_graph.get_component_shape_list(component_id);
  }

  auto island = lr_model.island_shape_indices.find(&violation);
  if (island == lr_model.island_shape_indices.end()) {
    return {};
  }
  int32_t net_id = physical_graph.getNetId(violation.get_net_name());
  const auto& routing_shapes = physical_graph.getNetRoutingGraph(net_id)->get_routing_shape_list();
  const auto* global_ids = physical_graph.getNetRoutingShapeComponentIdList(net_id);
  std::vector<Shape> shapes;
  shapes.reserve(island->second.size());
  for (size_t idx : island->second) {
    if (global_ids == nullptr || idx >= global_ids->size() || (*global_ids)[idx] == component_id) {
      shapes.push_back(routing_shapes[idx].get_shape());
    }
  }
  return shapes;
}

std::vector<const Violation*> LVSReporter::getViolationList(const std::vector<Violation>& marker_short_violation_list)
{
  Summary& summary = LVSDM.getDatabase().get_summary();
  std::vector<const Violation*> violation_list;
  violation_list.reserve(summary.ec_summary.violation_list.size() + summary.rc_summary.violation_list.size() + marker_short_violation_list.size()
                         + summary.pc_summary.violation_list.size());
  for (const Violation& violation : summary.ec_summary.violation_list) {
    violation_list.push_back(&violation);
  }
  for (const Violation& violation : summary.rc_summary.violation_list) {
    if (violation.get_violation_type() != ViolationType::kRoutingShort) {
      violation_list.push_back(&violation);
    }
  }
  for (const Violation& violation : marker_short_violation_list) {
    violation_list.push_back(&violation);
  }
  for (const Violation& violation : summary.pc_summary.violation_list) {
    violation_list.push_back(&violation);
  }
  return violation_list;
}

void LVSReporter::outputRPT(const LRModel& lr_model, const std::vector<fort::char_table>& summary_table_list,
                            const std::vector<const Violation*>& violation_list)
{
  AtomicReportFile report(lr_model.rpt_file_path);
  auto& rpt_file = report.stream();

  rpt_file << "iLVS Report\n\n";
  for (const fort::char_table& summary_table : summary_table_list) {
    rpt_file << summary_table.to_string() << "\n";
  }
  rpt_file << "[Violation Details]\n";
  if (violation_list.empty()) {
    rpt_file << "None\n";
  }
  for (int32_t violation_idx = 0; violation_idx < static_cast<int32_t>(violation_list.size()); violation_idx++) {
    const Violation& violation = *violation_list[violation_idx];
    std::string violation_type_name = GetViolationTypeName()(violation.get_violation_type());
    rpt_file << "\n[" << violation_idx + 1 << "] " << violation_type_name << "\n";
    rpt_file << "Type: " << violation_type_name << "\n";
    rpt_file << "Net: " << (violation.get_net_name().empty() ? "-" : violation.get_net_name()) << "\n";
    if (!violation.get_instance_name().empty()) {
      rpt_file << "Instance: " << violation.get_instance_name() << "\n";
    }
    if (!violation.get_driver_terminal_name().empty()) {
      rpt_file << "Driver: " << violation.get_driver_terminal_name() << "\n";
    }
    if (!violation.get_related_net_name_list().empty()) {
      rpt_file << "Net Count: " << violation.get_related_net_name_list().size() << "\n";
    }
    rpt_file << "Component Count: " << violation.get_component_id_list().size() << "\n";
    rpt_file << "Terminal Count: " << violation.get_terminal_name_list().size() << "\n";
    rpt_file << "Components: " << getJoinedString(violation.get_component_id_list()) << "\n";
    if (!violation.get_related_net_name_list().empty()) {
      rpt_file << "Nets: " << getJoinedString(violation.get_related_net_name_list()) << "\n";
    }
    rpt_file << "Terminals: " << getJoinedString(violation.get_terminal_name_list()) << "\n";
    rpt_file << "Coordinates (DBU)\n";
    rpt_file << "Component Layer LLX LLY URX URY\n";
    bool has_coordinate = false;
    for (const Shape& shape : violation.get_shape_list()) {
      rpt_file << "- " << shape.get_layer_idx() << " " << shape.get_ll_x() << " " << shape.get_ll_y() << " " << shape.get_ur_x() << " " << shape.get_ur_y()
               << "\n";
      has_coordinate = true;
    }
    for (int32_t component_id : violation.get_component_id_list()) {
      for (const Shape& shape : getViolationComponentShapeList(lr_model, violation, component_id)) {
        rpt_file << component_id << " " << shape.get_layer_idx() << " " << shape.get_ll_x() << " " << shape.get_ll_y() << " " << shape.get_ur_x() << " "
                 << shape.get_ur_y() << "\n";
        has_coordinate = true;
      }
    }
    if (!has_coordinate) {
      rpt_file << "None\n";
    }
  }
  report.close();
  report.publish();
}

std::string LVSReporter::getJoinedString(const std::vector<int32_t>& value_list)
{
  if (value_list.empty()) {
    return "-";
  }
  std::ostringstream stream;
  for (int32_t value_idx = 0; value_idx < static_cast<int32_t>(value_list.size()); value_idx++) {
    if (value_idx > 0) {
      stream << " ";
    }
    stream << value_list[value_idx];
  }
  return stream.str();
}

std::string LVSReporter::getJoinedString(const std::vector<std::string>& value_list)
{
  if (value_list.empty()) {
    return "-";
  }
  std::ostringstream stream;
  for (int32_t value_idx = 0; value_idx < static_cast<int32_t>(value_list.size()); value_idx++) {
    if (value_idx > 0) {
      stream << " ";
    }
    stream << value_list[value_idx];
  }
  return stream.str();
}

void LVSReporter::outputJson(const LRModel& lr_model, const std::vector<const Violation*>& violation_list,
                             const std::vector<LVSEntitySummaryRow>& entity_summary_row_list,
                             const std::vector<LVSConnectivitySummaryRow>& connectivity_summary_row_list)
{
  DefData& def_data = LVSDM.getDatabase().get_def_data();
  PhysicalGraph& physical_graph = def_data.get_physical_graph();

  nlohmann::json entity_json = nlohmann::json::array();
  for (const LVSEntitySummaryRow& row : entity_summary_row_list) {
    entity_json.push_back({{"entity", row.entity}, {"netlist", row.netlist_num}, {"def", row.def_num}, {"difference", row.difference_num}});
  }

  nlohmann::json connectivity_json = nlohmann::json::array();
  for (const LVSConnectivitySummaryRow& row : connectivity_summary_row_list) {
    connectivity_json.push_back({{"connectivity", row.connectivity},
                                 {"open", {{"count", row.open_num}, {"percentage", getPercentage(row.open_num, row.total_num)}}},
                                 {"short", {{"count", row.short_num}, {"percentage", getPercentage(row.short_num, row.total_num)}}},
                                 {"connected", {{"count", row.connected_num}, {"percentage", getPercentage(row.connected_num, row.total_num)}}},
                                 {"total", row.total_num}});
  }

  AtomicReportFile report(lr_model.json_file_path);
  auto& json_file = report.stream();
  auto binary_path = std::filesystem::path(lr_model.json_file_path);
  binary_path.replace_extension(".gdisplay");
  ecc::geometry::GeometryDisplayWriter binary(
      binary_path, nlohmann::json{{"kind", "lvs"}, {"key", "lvs"}, {"label", "LVS violations"}, {"entity", entity_json}, {"connectivity", connectivity_json}},
      ecc::geometry::GeometryDisplayWriter::Encoding::kRecords);
  json_file << "{\n";
  json_file << "  \"entity\": " << entity_json.dump(2) << ",\n";
  json_file << "  \"connectivity\": " << connectivity_json.dump(2) << ",\n";
  nlohmann::json non_routing_supply = physical_graph.get_non_routing_supply_pin_net_map();
  json_file << "  \"non_routing_supply_terminals\": " << non_routing_supply.dump(2) << ",\n";
  json_file << "  \"violations\": [";
  for (int32_t violation_idx = 0; violation_idx < static_cast<int32_t>(violation_list.size()); violation_idx++) {
    const Violation& violation = *violation_list[violation_idx];
    nlohmann::json violation_json = {{"type", GetViolationTypeName()(violation.get_violation_type())},
                                     {"net", violation.get_net_name()},
                                     {"terminals", violation.get_terminal_name_list()},
                                     {"components", violation.get_component_id_list()}};
    if (!violation.get_instance_name().empty()) {
      violation_json["instance"] = violation.get_instance_name();
    }
    if (!violation.get_driver_terminal_name().empty()) {
      violation_json["driver"] = violation.get_driver_terminal_name();
    }
    if (!violation.get_related_net_name_list().empty()) {
      violation_json["nets"] = violation.get_related_net_name_list();
    }
    for (const Shape& shape : violation.get_shape_list()) {
      violation_json["shapes"].push_back(
          {{"layer", shape.get_layer_idx()}, {"rect", {shape.get_ll_x(), shape.get_ll_y(), shape.get_ur_x(), shape.get_ur_y()}}});
    }
    for (int32_t component_id : violation.get_component_id_list()) {
      for (const Shape& shape : getViolationComponentShapeList(lr_model, violation, component_id)) {
        violation_json["shapes"].push_back({{"component", component_id},
                                            {"layer", shape.get_layer_idx()},
                                            {"rect", {shape.get_ll_x(), shape.get_ll_y(), shape.get_ur_x(), shape.get_ur_y()}}});
      }
    }
    if (violation_idx > 0) {
      json_file << ",";
    }
    binary.record(violation_json);
    json_file << "\n" << violation_json.dump(2);
  }
  if (!violation_list.empty()) {
    json_file << "\n";
  }
  json_file << "  ]\n";
  json_file << "}\n";
  report.close();
  binary.finish();
  report.publish();
}

void LVSReporter::printSummary(const std::vector<fort::char_table>& summary_table_list)
{
  for (const fort::char_table& summary_table : summary_table_list) {
    LVSUTIL.printTableList({summary_table});
  }
}

}  // namespace ilvs
