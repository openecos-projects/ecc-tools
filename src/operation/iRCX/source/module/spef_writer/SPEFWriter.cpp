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

  bool active() const { return _display != nullptr; }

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
    const int32_t thread_num = RCXUTIL.getThreadNum(net_num, config.thread_number);
    if (display.active() || thread_num <= 1 || net_num < 1024) {
      for (int32_t net_idx = 0; net_idx < net_num; ++net_idx) {
        writeDNet(stream, display, database, model, name_map, corner_idx, net_idx, config.report_geometry);
      }
    } else {
      constexpr int32_t kChunkNets = 512;
      const int32_t num_chunks = (net_num + kChunkNets - 1) / kChunkNets;
      const int32_t wave_chunks = std::max<int32_t>(thread_num * 4, 64);
      DisplayRecorder dummy_display;
      for (int32_t wave_start = 0; wave_start < num_chunks; wave_start += wave_chunks) {
        const int32_t wave_end = std::min(num_chunks, wave_start + wave_chunks);
        const int32_t count = wave_end - wave_start;
        std::vector<std::string> bufs(static_cast<std::size_t>(count));
#pragma omp parallel for schedule(dynamic) num_threads(thread_num)
        for (int32_t idx = 0; idx < count; ++idx) {
          const int32_t c = wave_start + idx;
          const int32_t n0 = c * kChunkNets;
          const int32_t n1 = std::min(net_num, n0 + kChunkNets);
          std::ostringstream oss;
          for (int32_t net_idx = n0; net_idx < n1; ++net_idx) {
            writeDNet(oss, dummy_display, database, model, name_map, corner_idx, net_idx, config.report_geometry);
          }
          bufs[static_cast<std::size_t>(idx)] = std::move(oss).str();
        }
        for (const auto& s : bufs) {
          if (!s.empty()) {
            stream.write(s.data(), static_cast<std::streamsize>(s.size()));
          }
        }
      }
    }
  };

  bool published = false;
  if (config.compress_spef) {
    ecc::GzipOutputStream stream(spef_file_path);
    write_stream(stream);
    published = stream.finish();
  } else {
    ecc::AtomicOutputPath output(spef_file_path);
    std::vector<char> io_buf(4 * 1024 * 1024);
    std::ofstream stream;
    stream.rdbuf()->pubsetbuf(io_buf.data(), static_cast<std::streamsize>(io_buf.size()));
    stream.open(output.temporary(), std::ios::binary | std::ios::out | std::ios::trunc);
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

}  // namespace ircx
