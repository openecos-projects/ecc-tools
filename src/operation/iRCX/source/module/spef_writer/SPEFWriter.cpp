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
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "SPEFWriter.hpp"

#include <algorithm>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <ostream>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>

#include "DataManager.hpp"
#include "GeometryDisplayWriter.h"
#include "GzipStream.h"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "ReplayCapture.h"
#include "SPEFModel.hpp"
#include "SPEFModelBuilder.hpp"
#include "SPEFNameMap.hpp"
#include "SPEFSanitizer.hpp"
#include "Utility.hpp"

namespace ircx {
namespace {

class DisplayRecorder
{
 public:
  using Display = ecc::geometry::GeometryDisplayWriter;

  void open(const std::filesystem::path& path, const std::string& stem, const std::string& corner_name)
  {
    ecc::replay::guarded([&] {
      _display = std::make_unique<Display>(path,
                                           nlohmann::json{{"kind", "rcx"},
                                                          {"key", "rcx:" + stem},
                                                          {"label", stem + " · SPEF extraction"},
                                                          {"corner", corner_name},
                                                          {"unit", "fF"}},
                                           Display::Encoding::kRecords);
    });
  }

  void recordNet(const std::string& net_name, double total_cap)
  {
    if (!_display) {
      return;
    }
    try {
      _display->record({{"label", net_name}, {"nets", {net_name}}, {"value", Display::finiteOrNull(total_cap)}});
    } catch (const std::exception& error) {
      ecc::replay::failure(error.what());
      _display.reset();
    } catch (...) {
      ecc::replay::failure("unknown SPEF display failure");
      _display.reset();
    }
  }

  void finish()
  {
    if (_display) {
      ecc::replay::guarded([&] { _display->finish(); });
    }
  }

 private:
  std::unique_ptr<Display> _display;
};

char getSPEFDirection(Direction direction)
{
  switch (direction) {
    case Direction::kNone:
    case Direction::kInOut:
      return 'B';
    case Direction::kInput:
      return 'I';
    case Direction::kOutput:
      return 'O';
    default:
      RCXLOG.error(Loc::current(), "Unrecognized direction!");
      return 'B';
  }
}

void writeHeader(std::ostream& out, Database& database, int32_t corner_idx, bool report_geometry)
{
  CornerData& corner_data = database.get_corner_data_list()[corner_idx];
  const std::time_t current_time = std::time(nullptr);
  std::tm local_time = {};
  std::stringstream date_stream;
  if (::localtime_r(&current_time, &local_time) != nullptr) {
    date_stream << std::put_time(&local_time, "%a %b %d %H:%M:%S %Y");
  }

  out << "*SPEF \"IEEE 1481-1998\"\n";
  out << "*DESIGN \"" << database.get_design_name() << "\"\n";
  out << "*DATE \"" << date_stream.str() << "\"\n";
  out << "*VENDOR \"ECOS\"\n";
  out << "*PROGRAM \"iRCX\"\n";
  out << "*VERSION \"1.0\"\n";
  out << "*DESIGN_FLOW \"PIN_CAP NONE\"\n";
  out << "*DIVIDER /\n";
  out << "*DELIMITER :\n";
  out << "*BUS_DELIMITER []\n";
  out << "*T_UNIT 1.0 NS\n";
  out << "*C_UNIT 1.0 FF\n";
  out << "*R_UNIT 1.0 OHM\n";
  out << "*L_UNIT 1.0 HENRY\n";
  if (report_geometry) {
    out << "\n// COMMENTS\n\n";
    out << "//   HALF_NODE_SCALING_FACTOR " << std::setprecision(6) << corner_data.get_half_node_scale_factor() << "\n";
  }
}

void writeNameMap(std::ostream& out, const SPEFNameMap& name_map)
{
  if (name_map.empty()) {
    return;
  }
  out << "\n*NAME_MAP\n";
  for (const auto& port : name_map.get_ports()) {
    if (port.index.has_value()) {
      out << "*" << *port.index << " " << escapeSPEFName(port.name) << "\n";
    }
  }
  for (const auto& [instance_idx, instance_name] : name_map.get_idx_to_instance_name_map()) {
    out << "*" << instance_idx << " " << escapeSPEFName(instance_name) << "\n";
  }
  for (const auto& [net_idx, net_name] : name_map.get_idx_to_net_name_map()) {
    out << "*" << net_idx << " " << escapeSPEFName(net_name) << "\n";
  }
}

void writePortList(std::ostream& out, const SPEFNameMap& name_map)
{
  if (!name_map.hasPorts()) {
    return;
  }
  out << "\n*PORTS\n\n";
  for (const auto& port : name_map.get_ports()) {
    if (port.index.has_value()) {
      out << "*" << *port.index << " " << getSPEFDirection(port.direction) << "\n";
    } else {
      out << escapeSPEFName(port.name) << " " << getSPEFDirection(port.direction) << "\n";
    }
  }
}

void writeLayerMap(std::ostream& out, const SPEFCornerModel& model, bool report_geometry)
{
  if (!report_geometry) {
    return;
  }
  out << "\n// *LAYER_MAP\n\n";
  for (const SPEFReportLayer& layer : model.report_layers) {
    out << "// *" << layer.report_layer_idx << " " << layer.design_layer_name;
    if (!layer.process_layer_name.empty()) {
      out << "    ITF=" << layer.process_layer_name;
    }
    out << "\n";
  }
}

void writeNodeGeometry(std::ostream& out, const SPEFCornerModel& model, TopoNode& node, double micron_per_dbu,
                       bool report_geometry)
{
  if (!report_geometry) {
    return;
  }
  const GTLRectInt& shape = node.get_shape();
  out << " // $llx=" << std::fixed << std::setprecision(3) << RCXUTIL.minX(shape) * micron_per_dbu
      << " $lly=" << RCXUTIL.minY(shape) * micron_per_dbu << " $urx=" << RCXUTIL.maxX(shape) * micron_per_dbu
      << " $ury=" << RCXUTIL.maxY(shape) * micron_per_dbu << " $lvl=" << model.reportLayerLevel(node.get_layer_idx());
}

void writeResGeometry(std::ostream& out, Database& database, const SPEFCornerModel& model, int32_t corner_idx,
                      TopoEdge& edge, double micron_per_dbu, bool report_geometry)
{
  if (!report_geometry) {
    return;
  }
  if (edge.get_is_contact()) {
    out << " //  $l=0 $w=0 $lvl=" << model.reportLayerLevel(edge.get_layer_idx());
    return;
  }

  const GTLRectInt& shape = edge.get_shape();
  const int32_t delta_x = RCXUTIL.maxX(shape) - RCXUTIL.minX(shape);
  const int32_t delta_y = RCXUTIL.maxY(shape) - RCXUTIL.minY(shape);
  out << " // ";
  if (edge.get_is_via()) {
    const double area = delta_x * delta_y * micron_per_dbu * micron_per_dbu;
    out << " $a=" << std::fixed << std::setprecision(6) << area << " $lvl=" << model.reportLayerLevel(edge.get_layer_idx())
        << " $llx=" << std::setprecision(3) << RCXUTIL.minX(shape) * micron_per_dbu << " $lly=" << RCXUTIL.minY(shape) * micron_per_dbu
        << " $urx=" << RCXUTIL.maxX(shape) * micron_per_dbu << " $ury=" << RCXUTIL.maxY(shape) * micron_per_dbu;
    return;
  }

  TopoPool& topo_pool = database.get_topo_pool();
  TopoNode& start_node = topo_pool.get_node(edge.get_start_node_idx());
  TopoNode& end_node = topo_pool.get_node(edge.get_end_node_idx());
  const int32_t node_delta_x = std::abs(RCXUTIL.x(start_node.get_point()) - RCXUTIL.x(end_node.get_point()));
  const int32_t node_delta_y = std::abs(RCXUTIL.y(start_node.get_point()) - RCXUTIL.y(end_node.get_point()));
  const bool is_horizontal = (node_delta_x == 0 && node_delta_y == 0) ? edge.get_line_segment().get_is_horizontal()
                                                                      : (node_delta_x >= node_delta_y);
  const int32_t axis_distance = is_horizontal ? node_delta_x : node_delta_y;
  const int32_t shape_axis_distance = is_horizontal ? delta_x : delta_y;
  const int32_t shape_width = is_horizontal ? delta_y : delta_x;
  const double scale = database.get_corner_data_list()[corner_idx].get_half_node_scale_factor();
  const double length = (axis_distance > 0 ? axis_distance : shape_axis_distance) * micron_per_dbu * scale;
  const double width = shape_width * micron_per_dbu;
  const bool is_virtual_overlap = (node_delta_x == 0 && node_delta_y == 0) || delta_x == 0 || delta_y == 0;
  out << " $l=" << std::fixed << std::setprecision(3) << length << " $w=" << width
      << " $lvl=" << model.reportLayerLevel(edge.get_layer_idx());
  if (is_virtual_overlap) {
    return;
  }

  out << " $llx=" << RCXUTIL.minX(shape) * micron_per_dbu << " $lly=" << RCXUTIL.minY(shape) * micron_per_dbu
      << " $urx=" << RCXUTIL.maxX(shape) * micron_per_dbu << " $ury=" << RCXUTIL.maxY(shape) * micron_per_dbu
      << " $dir=" << (is_horizontal ? 0 : 1);
}

void writeConnSection(std::ostream& out, Database& database, const SPEFCornerModel& model, const SPEFNameMap& name_map,
                      Net& net, std::span<TopoNode> node_list, double micron_per_dbu, bool report_geometry)
{
  // IEEE 1481-1998 requires *CONN to contain at least one *P or *I connection; omit *CONN on pinless nets.
  if (std::ranges::none_of(node_list, [](const TopoNode& node) { return node.get_is_pin_node(); })) {
    return;
  }

  out << "*CONN\n";
  for (TopoNode& node : node_list) {
    if (!node.get_is_pin_node() || findSPEFPinDelimiter(node.get_pin_name()) != std::string_view::npos) {
      continue;
    }
    const double x = RCXUTIL.x(node.get_point()) * micron_per_dbu;
    const double y = RCXUTIL.y(node.get_point()) * micron_per_dbu;
    const auto port_idx = name_map.findPortIdx(node.get_pin_name());
    const Direction dir = name_map.findPortDirection(node.get_pin_name()).value_or(findNetPinDirection(net, node.get_pin_name()));
    const std::string port_ref = port_idx ? RCXUTIL.getString("*", *port_idx) : escapeSPEFName(node.get_pin_name());
    out << "*P " << port_ref << " " << getSPEFDirection(dir) << " *C " << std::fixed << std::setprecision(3) << x << " " << y;
    writeNodeGeometry(out, model, node, micron_per_dbu, report_geometry);
    out << "\n";
  }

  for (TopoNode& node : node_list) {
    if (!node.get_is_pin_node() || findSPEFPinDelimiter(node.get_pin_name()) == std::string_view::npos) {
      continue;
    }
    const double x = RCXUTIL.x(node.get_point()) * micron_per_dbu;
    const double y = RCXUTIL.y(node.get_point()) * micron_per_dbu;
    out << "*I " << formatNodeSPEFName(database, name_map, node) << " "
        << getSPEFDirection(findNetPinDirection(net, node.get_pin_name())) << " *C " << std::fixed << std::setprecision(3) << x
        << " " << y;
    writeNodeGeometry(out, model, node, micron_per_dbu, report_geometry);
    out << "\n";
  }

  for (TopoNode& node : node_list) {
    if (node.get_is_pin_node()) {
      continue;
    }
    const double x = RCXUTIL.x(node.get_point()) * micron_per_dbu;
    const double y = RCXUTIL.y(node.get_point()) * micron_per_dbu;
    out << "*N " << formatNodeSPEFName(database, name_map, node) << " *C " << std::fixed << std::setprecision(3) << x << " " << y;
    writeNodeGeometry(out, model, node, micron_per_dbu, report_geometry);
    out << "\n";
  }
}

void writeCapSection(std::ostream& out, Database& database, const SPEFNameMap& name_map, std::span<TopoNode> node_list,
                     const NetCapacitanceSummary& capacitances)
{
  int32_t cap_idx = 1;
  for (const auto& [key, coupling_cap] : capacitances.coupling) {
    if (coupling_cap <= 0.0) {
      continue;
    }
    if (cap_idx == 1) {
      out << "\n*CAP\n";
    }
    out << cap_idx++ << " " << formatNodeSPEFName(database, name_map, node_list[key.local_node_idx]) << " "
        << key.peer_node_name << " " << std::setprecision(6) << coupling_cap << "\n";
  }
  for (int32_t node_idx = 0; node_idx < static_cast<int32_t>(node_list.size()); ++node_idx) {
    if (capacitances.ground[node_idx] <= 0.0) {
      continue;
    }
    if (cap_idx == 1) {
      out << "\n*CAP\n";
    }
    out << cap_idx++ << " " << formatNodeSPEFName(database, name_map, node_list[node_idx]) << " " << std::setprecision(6)
        << capacitances.ground[node_idx] << "\n";
  }
}

void writeResSection(std::ostream& out, Database& database, const SPEFCornerModel& model, const SPEFNameMap& name_map,
                     int32_t corner_idx, int32_t net_idx, std::span<TopoEdge> edge_list, double micron_per_dbu,
                     bool report_geometry)
{
  TopoPool& topo_pool = database.get_topo_pool();
  const auto& resistance_list = database.get_rc_data().get_corner_net_resistance_list(CornerNetIdx(corner_idx, net_idx));
  int32_t res_idx = 1;
  for (int32_t edge_idx = 0; edge_idx < static_cast<int32_t>(edge_list.size()); ++edge_idx) {
    TopoEdge& edge = edge_list[edge_idx];
    if (edge.get_start_node_idx() == -1 || edge.get_end_node_idx() == -1) {
      continue;
    }
    if (res_idx == 1) {
      out << "\n*RES\n";
    }
    TopoNode& start_node = topo_pool.get_node(edge.get_start_node_idx());
    TopoNode& end_node = topo_pool.get_node(edge.get_end_node_idx());
    out << res_idx++ << " " << formatNodeSPEFName(database, name_map, start_node) << " "
        << formatNodeSPEFName(database, name_map, end_node) << " " << std::setprecision(6) << resistance_list[edge_idx];
    writeResGeometry(out, database, model, corner_idx, edge, micron_per_dbu, report_geometry);
    out << "\n";
  }
}

void writeDNet(std::ostream& out, DisplayRecorder& display, Database& database, const SPEFCornerModel& model,
               const SPEFNameMap& name_map, int32_t corner_idx, int32_t net_idx, bool report_geometry)
{
  Net& net = database.get_layout_data().get_net_list()[net_idx];
  TopoPool& topo_pool = database.get_topo_pool();
  std::span<TopoNode> node_list = topo_pool.get_net_node_list(net_idx);
  std::span<TopoEdge> edge_list = topo_pool.get_net_edge_list(net_idx);
  if (node_list.empty()) {
    return;
  }

  const NetCapacitanceSummary capacitances
      = collectNetCapacitances(database, model, name_map, corner_idx, net_idx, node_list, edge_list);
  display.recordNet(net.get_net_name(), capacitances.total);

  const auto net_spef_idx = name_map.findNetIdx(net.get_net_name());
  const std::string dnet_name = net_spef_idx ? RCXUTIL.getString("*", *net_spef_idx) : escapeSPEFName(net.get_net_name());
  const double micron_per_dbu = 1.0 / database.get_layout_data().get_dbu_per_micron();

  out << "\n*D_NET " << dnet_name << " " << std::fixed << std::setprecision(6) << capacitances.total << "\n\n";
  writeConnSection(out, database, model, name_map, net, node_list, micron_per_dbu, report_geometry);
  writeCapSection(out, database, name_map, node_list, capacitances);
  writeResSection(out, database, model, name_map, corner_idx, net_idx, edge_list, micron_per_dbu, report_geometry);
  out << "*END\n";
}

void writeCornerSPEF(Database& database, const Config& config, const SPEFNameMap& name_map, int32_t corner_idx)
{
  CornerData& corner_data = database.get_corner_data_list()[corner_idx];
  const std::string stem = RCXUTIL.getString(database.get_design_name(), "_", corner_data.get_corner_name());
  const std::filesystem::path directory(config.sw_temp_directory_path);
  const auto spef_file_path = directory / (stem + (config.compress_spef ? ".spef.gz" : ".spef"));

  const SPEFCornerModel model = buildSPEFCornerModel(database, corner_idx, config.report_geometry);
  DisplayRecorder display;

  auto write_stream = [&](std::ostream& stream) {
    if (!stream) {
      throw std::runtime_error("Cannot open SPEF output: " + spef_file_path.string());
    }
    writeHeader(stream, database, corner_idx, config.report_geometry);
    writeNameMap(stream, name_map);
    writePortList(stream, name_map);
    writeLayerMap(stream, model, config.report_geometry);
    display.open(directory / (stem + ".gdisplay"), stem, corner_data.get_corner_name());
    const int32_t net_num = database.get_layout_data().get_regular_net_num();
    for (int32_t net_idx = 0; net_idx < net_num; ++net_idx) {
      writeDNet(stream, display, database, model, name_map, corner_idx, net_idx, config.report_geometry);
    }
  };

  bool published = false;
  if (config.compress_spef) {
    ecc::GzipOutputStream stream(spef_file_path);
    write_stream(stream);
    published = stream.finish();
  } else {
    ecc::AtomicOutputPath output(spef_file_path);
    std::ofstream stream(output.temporary());
    write_stream(stream);
    stream.close();
    published = stream.good() && output.publish();
  }
  if (!published) {
    throw std::runtime_error("Failed to publish SPEF: " + spef_file_path.string());
  }
  display.finish();
  RCXLOG.info(Loc::current(), "Wrote SPEF: ", spef_file_path.string());
}

}  // namespace

// public

void SPEFWriter::initInst()
{
  if (_sw_instance == nullptr) {
    _sw_instance = new SPEFWriter();
  }
}

SPEFWriter& SPEFWriter::getInst()
{
  if (_sw_instance == nullptr) {
    RCXLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_sw_instance;
}

void SPEFWriter::destroyInst()
{
  if (_sw_instance != nullptr) {
    delete _sw_instance;
    _sw_instance = nullptr;
  }
}

void SPEFWriter::write()
{
  Monitor monitor;
  RCXLOG.info(Loc::current(), "Starting...");

  Database& database = RCXDM.getDatabase();
  const Config& config = RCXDM.getConfig();
  const SPEFNameMap name_map = buildSPEFNameMap(database);
  const int32_t corner_num = static_cast<int32_t>(database.get_corner_data_list().size());
  for (int32_t corner_idx = 0; corner_idx < corner_num; ++corner_idx) {
    writeCornerSPEF(database, config, name_map, corner_idx);
  }

  RCXLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

// private

SPEFWriter* SPEFWriter::_sw_instance = nullptr;

void SPEFWriter::writeSWModel(SWModel& sw_model)
{
  SPEFNameMap spef_name_map;
  buildNameMap(spef_name_map);
  writeSPEFList(sw_model, spef_name_map);
}

void SPEFWriter::buildNameMap(SPEFNameMap& spef_name_map)
{
  auto& database = RCXDM.getDatabase();
  auto& context = database.get_spef_name_data();
  auto& layout = database.get_layout_data();

  for (const auto& name : context.get_net_name_list()) {
    spef_name_map.addNet(name);
  }
  for (int32_t net_idx = 0; net_idx < layout.get_regular_net_num(); ++net_idx) {
    spef_name_map.addNet(layout.get_net_list()[net_idx].get_net_name());
  }

  const auto& port_names = context.get_port_name_list();
  const auto& port_directions = context.get_port_direction_list();
  for (std::size_t index = 0; index < port_names.size(); ++index) {
    const Direction direction = index < port_directions.size() ? port_directions[index] : Direction::kNone;
    spef_name_map.addPort(port_names[index], direction);
  }

  for (const auto& name : context.get_instance_name_list()) {
    spef_name_map.addInstance(name);
  }

  // Backfill any topology-only instances or ports absent from spef_name_data.
  for (int32_t net_idx = 0; net_idx < layout.get_regular_net_num(); ++net_idx) {
    auto& net = layout.get_net_list()[net_idx];
    for (auto& node : database.get_topo_pool().get_net_node_list(net_idx)) {
      if (!node.get_is_pin_node()) {
        continue;
      }
      const auto& pin_name = node.get_pin_name();
      const auto delimiter = findPinDelimiter(pin_name);
      if (delimiter != std::string::npos) {
        spef_name_map.addInstance(pin_name.substr(0, delimiter));
      } else if (!spef_name_map.findPortIdx(pin_name)) {
        spef_name_map.addPort(pin_name, getPinDirection(net, pin_name));
      }
    }
  }
}

void SPEFWriter::writeSPEFList(SWModel& sw_model, SPEFNameMap& spef_name_map)
{
  for (int32_t corner_idx = 0; corner_idx < static_cast<int32_t>(RCXDM.getDatabase().get_corner_data_list().size()); ++corner_idx) {
    writeSPEF(sw_model, spef_name_map, corner_idx);
  }
}

void SPEFWriter::writeSPEF(SWModel& sw_model, SPEFNameMap& spef_name_map, int32_t corner_idx)
{
  Database& database = RCXDM.getDatabase();
  CornerData& corner_data = database.get_corner_data_list()[corner_idx];
  const auto& config = RCXDM.getConfig();
  const std::string stem = RCXUTIL.getString(database.get_design_name(), "_", corner_data.get_corner_name());
  const std::filesystem::path directory(config.sw_temp_directory_path);
  const auto spef_file_path = directory / (stem + (config.compress_spef ? ".spef.gz" : ".spef"));

  buildNetCouplingRefList(sw_model, corner_idx);
  buildReportLayerList(sw_model);
  using Display = ecc::geometry::GeometryDisplayWriter;
  std::unique_ptr<Display> display;
  auto write_stream = [&](std::ostream& stream) {
    if (!stream)
      throw std::runtime_error("Cannot open SPEF output: " + spef_file_path.string());
    writeHeader(stream, corner_idx);
    writeNameMap(stream, spef_name_map);
    writePortList(stream, spef_name_map);
    writeLayerMap(sw_model, stream);
    ecc::replay::guarded([&] {
      display = std::make_unique<Display>(directory / (stem + ".gdisplay"),
                                          nlohmann::json{{"kind", "rcx"},
                                                         {"key", "rcx:" + stem},
                                                         {"label", stem + " · SPEF extraction"},
                                                         {"corner", corner_data.get_corner_name()},
                                                         {"unit", "fF"}},
                                          Display::Encoding::kRecords);
    });
    writeDNetList(display, sw_model, stream, spef_name_map, corner_idx);
  };

  bool published;
  if (config.compress_spef) {
    ecc::GzipOutputStream stream(spef_file_path);
    write_stream(stream);
    published = stream.finish();
  } else {
    ecc::AtomicOutputPath output(spef_file_path);
    std::ofstream stream(output.temporary());
    write_stream(stream);
    stream.close();
    published = stream.good() && output.publish();
  }
  if (!published)
    throw std::runtime_error("Failed to publish SPEF: " + spef_file_path.string());
  if (display)
    ecc::replay::guarded([&] { display->finish(); });
  RCXLOG.info(Loc::current(), "Wrote SPEF: ", spef_file_path.string());
}

void SPEFWriter::buildNetCouplingRefList(SWModel& sw_model, int32_t corner_idx)
{
  Database& database = RCXDM.getDatabase();
  TopoPool& topo_pool = database.get_topo_pool();
  int32_t net_num = database.get_layout_data().get_regular_net_num();
  std::vector<std::vector<SPEFCouplingRef>>& net_coupling_ref_list = sw_model.get_net_coupling_ref_list();
  net_coupling_ref_list.assign(net_num, std::vector<SPEFCouplingRef>());

  for (auto& [coupling_key, coupling_capacitance_list] : database.get_rc_data().get_merged_coupling_capacitance_map()) {
    if (corner_idx >= static_cast<int32_t>(coupling_capacitance_list.size())) {
      continue;
    }
    double coupling_capacitance = coupling_capacitance_list[corner_idx];
    if (coupling_capacitance <= 0.0) {
      continue;
    }

    int32_t first_edge_idx = coupling_key.get_first_edge_idx();
    int32_t second_edge_idx = coupling_key.get_second_edge_idx();
    if (first_edge_idx >= static_cast<int32_t>(topo_pool.get_edge_pool().size()) || second_edge_idx >= static_cast<int32_t>(topo_pool.get_edge_pool().size())) {
      continue;
    }

    TopoEdge& first_edge = topo_pool.get_edge(first_edge_idx);
    TopoEdge& second_edge = topo_pool.get_edge(second_edge_idx);
    if (first_edge.get_net_idx() >= net_num || second_edge.get_net_idx() >= net_num) {
      continue;
    }

    net_coupling_ref_list[first_edge.get_net_idx()].emplace_back(first_edge_idx, second_edge_idx, coupling_capacitance);
    if (first_edge.get_net_idx() != second_edge.get_net_idx()) {
      net_coupling_ref_list[second_edge.get_net_idx()].emplace_back(second_edge_idx, first_edge_idx, coupling_capacitance);
    }
  }
}

void SPEFWriter::buildReportLayerList(SWModel& sw_model)
{
  std::vector<SPEFReportLayer>& report_layer_list = sw_model.get_report_layer_list();
  std::unordered_map<int32_t, int32_t>& design_layer_idx_to_report_layer_idx_map = sw_model.get_design_layer_idx_to_report_layer_idx_map();
  report_layer_list.clear();
  design_layer_idx_to_report_layer_idx_map.clear();
  if (!RCXDM.getConfig().report_geometry) {
    return;
  }

  LayerTable& layer_table = RCXDM.getDatabase().get_layer_table();
  std::map<int32_t, std::string> design_layer_idx_to_name_map;
  for (auto& [design_layer_idx, design_layer_name] : layer_table.get_design_idx_to_name_map()) {
    design_layer_idx_to_name_map[design_layer_idx] = design_layer_name;
  }
  for (auto& [design_layer_idx, design_layer_name] : design_layer_idx_to_name_map) {
    if (design_layer_idx != 0 && layer_table.get_design_name_to_process_name_map().count(design_layer_name) == 0) {
      continue;
    }

    SPEFReportLayer report_layer;
    report_layer.set_report_layer_idx(static_cast<int32_t>(report_layer_list.size()));
    report_layer.set_design_layer_idx(design_layer_idx);
    report_layer.set_design_layer_name(design_layer_name);
    if (design_layer_idx != 0) {
      report_layer.set_process_layer_name(layer_table.get_design_name_to_process_name_map()[design_layer_name]);
    }
    design_layer_idx_to_report_layer_idx_map[design_layer_idx] = report_layer.get_report_layer_idx();
    report_layer_list.push_back(std::move(report_layer));
  }
}

void SPEFWriter::writeHeader(std::ostream& spef_file_stream, int32_t corner_idx)
{
  CornerData& corner_data = RCXDM.getDatabase().get_corner_data_list()[corner_idx];
  std::time_t current_time = std::time(nullptr);
  std::tm local_time = {};
  std::stringstream date_stream;
  if (::localtime_r(&current_time, &local_time) != nullptr) {
    date_stream << std::put_time(&local_time, "%a %b %d %H:%M:%S %Y");
  }

  spef_file_stream << "*SPEF \"IEEE 1481-1998\"\n";
  spef_file_stream << "*DESIGN \"" << RCXDM.getDatabase().get_design_name() << "\"\n";
  spef_file_stream << "*DATE \"" << date_stream.str() << "\"\n";
  spef_file_stream << "*VENDOR \"ECOS\"\n";
  spef_file_stream << "*PROGRAM \"iRCX\"\n";
  spef_file_stream << "*VERSION \"1.0\"\n";
  spef_file_stream << "*DESIGN_FLOW \"PIN_CAP NONE\"\n";
  spef_file_stream << "*DIVIDER /\n";
  spef_file_stream << "*DELIMITER :\n";
  spef_file_stream << "*BUS_DELIMITER []\n";
  spef_file_stream << "*T_UNIT 1.0 NS\n";
  spef_file_stream << "*C_UNIT 1.0 FF\n";
  spef_file_stream << "*R_UNIT 1.0 OHM\n";
  spef_file_stream << "*L_UNIT 1.0 HENRY\n";
  if (RCXDM.getConfig().report_geometry) {
    spef_file_stream << "\n// COMMENTS\n\n";
    spef_file_stream << "//   HALF_NODE_SCALING_FACTOR " << std::setprecision(6) << corner_data.get_half_node_scale_factor() << "\n";
  }
}

void SPEFWriter::writeNameMap(std::ostream& spef_file_stream, SPEFNameMap& spef_name_map)
{
  // IEEE 1481-1998 requires at least one entry in *NAME_MAP; omit when empty.
  if (spef_name_map.empty()) {
    return;
  }
  spef_file_stream << "\n*NAME_MAP\n";
  for (const auto& [port_idx, port] : spef_name_map.get_idx_to_port_map()) {
    spef_file_stream << "*" << port_idx << " " << escapeSPEFName(port.name) << "\n";
  }
  for (const auto& [instance_idx, instance_name] : spef_name_map.get_idx_to_instance_name_map()) {
    spef_file_stream << "*" << instance_idx << " " << escapeSPEFName(instance_name) << "\n";
  }
  for (const auto& [net_idx, net_name] : spef_name_map.get_idx_to_net_name_map()) {
    spef_file_stream << "*" << net_idx << " " << escapeSPEFName(net_name) << "\n";
  }
}

void SPEFWriter::writePortList(std::ostream& spef_file_stream, SPEFNameMap& spef_name_map)
{
  // IEEE 1481-1998 requires *PORTS to contain at least one port entry.
  if (!spef_name_map.hasPorts()) {
    return;
  }
  spef_file_stream << "\n*PORTS\n\n";
  for (const auto& [port_idx, port] : spef_name_map.get_idx_to_port_map()) {
    spef_file_stream << "*" << port_idx << " " << getSPEFDirection(port.direction) << "\n";
  }
}

char SPEFWriter::getSPEFDirection(Direction direction)
{
  switch (direction) {
    case Direction::kNone:
    case Direction::kInOut:
      return 'B';
    case Direction::kInput:
      return 'I';
    case Direction::kOutput:
      return 'O';
    default:
      RCXLOG.error(Loc::current(), "Unrecognized direction!");
      return 'B';
  }
}

void SPEFWriter::writeLayerMap(SWModel& sw_model, std::ostream& spef_file_stream)
{
  if (!RCXDM.getConfig().report_geometry) {
    return;
  }

  spef_file_stream << "\n// *LAYER_MAP\n\n";
  for (SPEFReportLayer& report_layer : sw_model.get_report_layer_list()) {
    spef_file_stream << "// *" << report_layer.get_report_layer_idx() << " " << report_layer.get_design_layer_name();
    if (!report_layer.get_process_layer_name().empty()) {
      spef_file_stream << "    ITF=" << report_layer.get_process_layer_name();
    }
    spef_file_stream << "\n";
  }
}

void SPEFWriter::writeDNetList(std::unique_ptr<ecc::geometry::GeometryDisplayWriter>& display, SWModel& sw_model, std::ostream& spef_file_stream, SPEFNameMap& spef_name_map,
                               int32_t corner_idx)
{
  int32_t net_num = RCXDM.getDatabase().get_layout_data().get_regular_net_num();
  for (int32_t net_idx = 0; net_idx < net_num; ++net_idx) {
    writeDNet(display, sw_model, spef_file_stream, spef_name_map, corner_idx, net_idx);
  }
}

void SPEFWriter::writeDNet(std::unique_ptr<ecc::geometry::GeometryDisplayWriter>& display, SWModel& sw_model, std::ostream& spef_file_stream, SPEFNameMap& spef_name_map,
                           int32_t corner_idx, int32_t net_idx)
{
  Database& database = RCXDM.getDatabase();
  Net& net = database.get_layout_data().get_net_list()[net_idx];
  TopoPool& topo_pool = database.get_topo_pool();
  std::span<TopoNode> node_list = topo_pool.get_net_node_list(net_idx);
  std::span<TopoEdge> edge_list = topo_pool.get_net_edge_list(net_idx);
  if (node_list.empty()) {
    return;
  }

  const NetCapacitanceSummary capacitances = collectNetCapacitances(sw_model, spef_name_map, corner_idx, net_idx, node_list, edge_list);
  if (display) {
    try {
      display->record(
          {{"label", net.get_net_name()}, {"nets", {net.get_net_name()}}, {"value", ecc::geometry::GeometryDisplayWriter::finiteOrNull(capacitances.total)}});
    } catch (const std::exception& error) {
      ecc::replay::failure(error.what());
      display.reset();
    } catch (...) {
      ecc::replay::failure("unknown SPEF display failure");
      display.reset();
    }
  }

  const auto net_spef_idx = spef_name_map.findNetIdx(net.get_net_name());
  const std::string dnet_name = net_spef_idx ? RCXUTIL.getString("*", *net_spef_idx) : escapeSPEFName(net.get_net_name());
  const double micron_per_dbu = 1.0 / database.get_layout_data().get_dbu_per_micron();

  spef_file_stream << "\n*D_NET " << dnet_name << " " << std::fixed << std::setprecision(6) << capacitances.total << "\n\n";
  writeConnSection(sw_model, spef_file_stream, spef_name_map, net, node_list, micron_per_dbu);
  writeCapSection(spef_file_stream, spef_name_map, node_list, capacitances);
  writeResSection(sw_model, spef_file_stream, spef_name_map, corner_idx, net_idx, edge_list, micron_per_dbu);
  spef_file_stream << "*END\n";
}

SPEFWriter::NetCapacitanceSummary SPEFWriter::collectNetCapacitances(SWModel& sw_model, SPEFNameMap& spef_name_map, int32_t corner_idx, int32_t net_idx,
                                                                     std::span<TopoNode> node_list, std::span<TopoEdge> edge_list)
{
  Database& database = RCXDM.getDatabase();
  TopoPool& topo_pool = database.get_topo_pool();
  const int32_t node_offset = topo_pool.get_net_node_range(net_idx).get_offset();

  NetCapacitanceSummary summary;
  summary.ground.assign(node_list.size(), 0.0);
  const auto& ground_capacitance_list = database.get_rc_data().get_corner_net_ground_capacitance_list(CornerNetIdx(corner_idx, net_idx));
  for (int32_t edge_idx = 0; edge_idx < static_cast<int32_t>(edge_list.size()); ++edge_idx) {
    TopoEdge& edge = edge_list[edge_idx];
    if (!edge.get_is_wire() || ground_capacitance_list[edge_idx] <= 0.0) {
      continue;
    }
    const double half_cap = ground_capacitance_list[edge_idx] / 2.0;
    summary.ground[edge.get_start_node_idx() - node_offset] += half_cap;
    summary.ground[edge.get_end_node_idx() - node_offset] += half_cap;
  }

  for (SPEFCouplingRef& coupling_ref : sw_model.get_net_coupling_ref_list()[net_idx]) {
    TopoEdge& self_edge = topo_pool.get_edge(coupling_ref.get_self_edge_idx());
    TopoEdge& other_edge = topo_pool.get_edge(coupling_ref.get_other_edge_idx());
    if (self_edge.get_start_node_idx() == -1 || self_edge.get_end_node_idx() == -1 || other_edge.get_start_node_idx() == -1
        || other_edge.get_end_node_idx() == -1) {
      continue;
    }

    int32_t self_node_idx = -1;
    int32_t other_node_idx = -1;
    getNearestNodePair(self_edge, other_edge, self_node_idx, other_node_idx);
    TopoNode& other_node = topo_pool.get_node(other_node_idx);
    summary.coupling[SWNodeCouplingKey(self_node_idx - node_offset, getNodeSPEFName(spef_name_map, other_node))]
        += coupling_ref.get_coupling_capacitance();
  }

  for (double ground_cap : summary.ground) {
    summary.total += ground_cap;
  }
  for (const auto& [key, coupling_cap] : summary.coupling) {
    summary.total += coupling_cap;
  }
  return summary;
}

void SPEFWriter::writeConnSection(SWModel& sw_model, std::ostream& spef_file_stream, SPEFNameMap& spef_name_map, Net& net, std::span<TopoNode> node_list,
                                  double micron_per_dbu)
{
  // IEEE 1481-1998 requires *CONN to contain at least one *P or *I connection; omit *CONN on pinless nets.
  const bool has_pin_node = std::ranges::any_of(node_list, [](const TopoNode& node) { return node.get_is_pin_node(); });
  if (!has_pin_node) {
    return;
  }

  spef_file_stream << "*CONN\n";
  for (TopoNode& node : node_list) {
    if (!node.get_is_pin_node() || findPinDelimiter(node.get_pin_name()) != std::string::npos) {
      continue;
    }
    const double x = RCXUTIL.x(node.get_point()) * micron_per_dbu;
    const double y = RCXUTIL.y(node.get_point()) * micron_per_dbu;
    const auto port_idx = spef_name_map.findPortIdx(node.get_pin_name());
    const Direction port_direction = port_idx ? spef_name_map.getPortDirection(*port_idx) : getPinDirection(net, node.get_pin_name());
    const std::string port_ref = port_idx ? RCXUTIL.getString("*", *port_idx) : escapeSPEFName(node.get_pin_name());
    spef_file_stream << "*P " << port_ref << " " << getSPEFDirection(port_direction) << " *C " << std::fixed << std::setprecision(3) << x << " " << y;
    writeNodeGeometry(sw_model, spef_file_stream, node, micron_per_dbu);
    spef_file_stream << "\n";
  }

  for (TopoNode& node : node_list) {
    if (!node.get_is_pin_node() || findPinDelimiter(node.get_pin_name()) == std::string::npos) {
      continue;
    }
    const double x = RCXUTIL.x(node.get_point()) * micron_per_dbu;
    const double y = RCXUTIL.y(node.get_point()) * micron_per_dbu;
    spef_file_stream << "*I " << getNodeSPEFName(spef_name_map, node) << " " << getSPEFDirection(getPinDirection(net, node.get_pin_name())) << " *C "
                     << std::fixed << std::setprecision(3) << x << " " << y;
    writeNodeGeometry(sw_model, spef_file_stream, node, micron_per_dbu);
    spef_file_stream << "\n";
  }

  for (TopoNode& node : node_list) {
    if (node.get_is_pin_node()) {
      continue;
    }
    const double x = RCXUTIL.x(node.get_point()) * micron_per_dbu;
    const double y = RCXUTIL.y(node.get_point()) * micron_per_dbu;
    spef_file_stream << "*N " << getNodeSPEFName(spef_name_map, node) << " *C " << std::fixed << std::setprecision(3) << x << " " << y;
    writeNodeGeometry(sw_model, spef_file_stream, node, micron_per_dbu);
    spef_file_stream << "\n";
  }
}

void SPEFWriter::writeCapSection(std::ostream& spef_file_stream, SPEFNameMap& spef_name_map, std::span<TopoNode> node_list,
                                 const NetCapacitanceSummary& capacitances)
{
  int32_t capacitance_idx = 1;
  for (const auto& [node_coupling_key, coupling_capacitance] : capacitances.coupling) {
    if (coupling_capacitance <= 0.0) {
      continue;
    }
    if (capacitance_idx == 1) {
      spef_file_stream << "\n*CAP\n";
    }
    spef_file_stream << capacitance_idx++ << " " << getNodeSPEFName(spef_name_map, node_list[node_coupling_key.get_local_node_idx()]) << " "
                     << node_coupling_key.get_peer_node_name() << " " << std::setprecision(6) << coupling_capacitance << "\n";
  }
  for (int32_t node_idx = 0; node_idx < static_cast<int32_t>(node_list.size()); ++node_idx) {
    if (capacitances.ground[node_idx] <= 0.0) {
      continue;
    }
    if (capacitance_idx == 1) {
      spef_file_stream << "\n*CAP\n";
    }
    spef_file_stream << capacitance_idx++ << " " << getNodeSPEFName(spef_name_map, node_list[node_idx]) << " " << std::setprecision(6)
                     << capacitances.ground[node_idx] << "\n";
  }
}

void SPEFWriter::writeResSection(SWModel& sw_model, std::ostream& spef_file_stream, SPEFNameMap& spef_name_map, int32_t corner_idx, int32_t net_idx,
                                 std::span<TopoEdge> edge_list, double micron_per_dbu)
{
  Database& database = RCXDM.getDatabase();
  TopoPool& topo_pool = database.get_topo_pool();
  const auto& resistance_list = database.get_rc_data().get_corner_net_resistance_list(CornerNetIdx(corner_idx, net_idx));
  int32_t resistance_idx = 1;
  for (int32_t edge_idx = 0; edge_idx < static_cast<int32_t>(edge_list.size()); ++edge_idx) {
    TopoEdge& edge = edge_list[edge_idx];
    if (edge.get_start_node_idx() == -1 || edge.get_end_node_idx() == -1) {
      continue;
    }
    if (resistance_idx == 1) {
      spef_file_stream << "\n*RES\n";
    }
    TopoNode& start_node = topo_pool.get_node(edge.get_start_node_idx());
    TopoNode& end_node = topo_pool.get_node(edge.get_end_node_idx());
    spef_file_stream << resistance_idx++ << " " << getNodeSPEFName(spef_name_map, start_node) << " " << getNodeSPEFName(spef_name_map, end_node) << " "
                     << std::setprecision(6) << resistance_list[edge_idx];
    writeResGeometry(sw_model, spef_file_stream, corner_idx, edge, micron_per_dbu);
    spef_file_stream << "\n";
  }
}

void SPEFWriter::getNearestNodePair(TopoEdge& self_edge, TopoEdge& other_edge, int32_t& self_node_idx, int32_t& other_node_idx)
{
  TopoPool& topo_pool = RCXDM.getDatabase().get_topo_pool();
  int32_t self_node_idx_list[2] = {self_edge.get_start_node_idx(), self_edge.get_end_node_idx()};
  int32_t other_node_idx_list[2] = {other_edge.get_start_node_idx(), other_edge.get_end_node_idx()};
  int32_t min_distance = INT32_MAX;
  for (int32_t self_idx = 0; self_idx < 2; ++self_idx) {
    for (int32_t other_idx = 0; other_idx < 2; ++other_idx) {
      TopoNode& self_node = topo_pool.get_node(self_node_idx_list[self_idx]);
      TopoNode& other_node = topo_pool.get_node(other_node_idx_list[other_idx]);
      int32_t distance = RCXUTIL.manhattanDistance(self_node.get_point(), other_node.get_point());
      if (distance < min_distance) {
        min_distance = distance;
        self_node_idx = self_node_idx_list[self_idx];
        other_node_idx = other_node_idx_list[other_idx];
      }
    }
  }
}

std::string SPEFWriter::getNodeSPEFName(SPEFNameMap& spef_name_map, TopoNode& node)
{
  if (node.get_is_pin_node()) {
    const auto& pin_name = node.get_pin_name();
    const auto delimiter_pos = findPinDelimiter(pin_name);
    if (delimiter_pos == std::string::npos) {
      if (const auto port_idx = spef_name_map.findPortIdx(pin_name)) {
        return RCXUTIL.getString("*", *port_idx);
      }
      return escapeSPEFName(pin_name);
    }

    const std::string instance_name = pin_name.substr(0, delimiter_pos);
    const std::string_view pin_suffix = std::string_view(pin_name).substr(delimiter_pos + 1);
    if (const auto instance_idx = spef_name_map.findInstanceIdx(instance_name)) {
      return RCXUTIL.getString("*", *instance_idx, ":", escapeSPEFName(pin_suffix));
    }
    return RCXUTIL.getString(escapeSPEFName(instance_name), ":", escapeSPEFName(pin_suffix));
  }

  Net& node_net = RCXDM.getDatabase().get_layout_data().get_net_list()[node.get_net_idx()];
  if (const auto net_idx = spef_name_map.findNetIdx(node_net.get_net_name())) {
    return RCXUTIL.getString("*", *net_idx, ":", node.get_node_idx() + 1);
  }
  return RCXUTIL.getString(escapeSPEFName(node_net.get_net_name()), ":", node.get_node_idx() + 1);
}

Direction SPEFWriter::getPinDirection(Net& net, const std::string& pin_name)
{
  for (Pin& pin : net.get_pin_list()) {
    if (pin.get_pin_name() != pin_name) {
      continue;
    }
    return pin.get_direction();
  }
  return Direction::kNone;
}

void SPEFWriter::writeNodeGeometry(SWModel& sw_model, std::ostream& spef_file_stream, TopoNode& node, double micron_per_dbu)
{
  if (!RCXDM.getConfig().report_geometry) {
    return;
  }

  GTLRectInt& shape = node.get_shape();
  spef_file_stream << " // $llx=" << std::fixed << std::setprecision(3) << RCXUTIL.minX(shape) * micron_per_dbu
                   << " $lly=" << RCXUTIL.minY(shape) * micron_per_dbu << " $urx=" << RCXUTIL.maxX(shape) * micron_per_dbu
                   << " $ury=" << RCXUTIL.maxY(shape) * micron_per_dbu << " $lvl=" << getReportLayerLevel(sw_model, node.get_layer_idx());
}

void SPEFWriter::writeResGeometry(SWModel& sw_model, std::ostream& spef_file_stream, int32_t corner_idx, TopoEdge& edge, double micron_per_dbu)
{
  if (!RCXDM.getConfig().report_geometry) {
    return;
  }

  if (edge.get_is_contact()) {
    spef_file_stream << " //  $l=0 $w=0 $lvl=" << getReportLayerLevel(sw_model, edge.get_layer_idx());
    return;
  }
  GTLRectInt& shape = edge.get_shape();
  int32_t delta_x = RCXUTIL.maxX(shape) - RCXUTIL.minX(shape);
  int32_t delta_y = RCXUTIL.maxY(shape) - RCXUTIL.minY(shape);
  spef_file_stream << " // ";
  if (edge.get_is_via()) {
    double area = delta_x * delta_y * micron_per_dbu * micron_per_dbu;
    spef_file_stream << " $a=" << std::fixed << std::setprecision(6) << area << " $lvl=" << getReportLayerLevel(sw_model, edge.get_layer_idx())
                     << " $llx=" << std::setprecision(3) << RCXUTIL.minX(shape) * micron_per_dbu << " $lly=" << RCXUTIL.minY(shape) * micron_per_dbu
                     << " $urx=" << RCXUTIL.maxX(shape) * micron_per_dbu << " $ury=" << RCXUTIL.maxY(shape) * micron_per_dbu;
    return;
  }

  TopoPool& topo_pool = RCXDM.getDatabase().get_topo_pool();
  TopoNode& start_node = topo_pool.get_node(edge.get_start_node_idx());
  TopoNode& end_node = topo_pool.get_node(edge.get_end_node_idx());
  int32_t node_delta_x = std::abs(RCXUTIL.x(start_node.get_point()) - RCXUTIL.x(end_node.get_point()));
  int32_t node_delta_y = std::abs(RCXUTIL.y(start_node.get_point()) - RCXUTIL.y(end_node.get_point()));
  bool is_horizontal = node_delta_x == 0 && node_delta_y == 0 ? edge.get_line_segment().get_is_horizontal() : node_delta_x >= node_delta_y;
  int32_t axis_distance = is_horizontal ? node_delta_x : node_delta_y;
  int32_t shape_axis_distance = is_horizontal ? delta_x : delta_y;
  int32_t shape_width = is_horizontal ? delta_y : delta_x;
  CornerData& corner_data = RCXDM.getDatabase().get_corner_data_list()[corner_idx];
  double length = (axis_distance > 0 ? axis_distance : shape_axis_distance) * micron_per_dbu * corner_data.get_half_node_scale_factor();
  double width = shape_width * micron_per_dbu;
  bool is_virtual_overlap = (node_delta_x == 0 && node_delta_y == 0) || delta_x == 0 || delta_y == 0;
  spef_file_stream << " $l=" << std::fixed << std::setprecision(3) << length << " $w=" << width
                   << " $lvl=" << getReportLayerLevel(sw_model, edge.get_layer_idx());
  if (is_virtual_overlap) {
    return;
  }

  spef_file_stream << " $llx=" << RCXUTIL.minX(shape) * micron_per_dbu << " $lly=" << RCXUTIL.minY(shape) * micron_per_dbu
                   << " $urx=" << RCXUTIL.maxX(shape) * micron_per_dbu << " $ury=" << RCXUTIL.maxY(shape) * micron_per_dbu
                   << " $dir=" << (is_horizontal ? 0 : 1);
}

int32_t SPEFWriter::getReportLayerLevel(SWModel& sw_model, int32_t design_layer_idx)
{
  std::unordered_map<int32_t, int32_t>& design_layer_idx_to_report_layer_idx_map = sw_model.get_design_layer_idx_to_report_layer_idx_map();
  if (design_layer_idx_to_report_layer_idx_map.count(design_layer_idx) != 0) {
    return design_layer_idx_to_report_layer_idx_map[design_layer_idx];
  }
  return design_layer_idx == -1 ? 0 : design_layer_idx;
}

}  // namespace ircx
