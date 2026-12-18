// SPDX-License-Identifier: MulanPSL-2.0
#include "Reports.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>

namespace iemir {
namespace {

constexpr std::size_t kIrTopNodesPerNet = 1000;
constexpr std::size_t kEmTopEdges = 1000;

struct TempFileGuard
{
  std::filesystem::path path;
  ~TempFileGuard()
  {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
};

std::string formatFixed(double value, int precision)
{
  if (std::abs(value) < 0.5 * std::pow(10.0, -precision)) {
    value = 0.0;
  }
  std::ostringstream oss;
  oss << std::fixed << std::setprecision(precision) << value;
  return oss.str();
}

std::string formatCompactFixed(double value, int precision)
{
  std::string text = formatFixed(value, precision);
  if (text.find('.') == std::string::npos) {
    return text;
  }
  while (!text.empty() && text.back() == '0') {
    text.pop_back();
  }
  if (!text.empty() && text.back() == '.') {
    text.pop_back();
  }
  if (text == "-0") {
    text = "0";
  }
  return text;
}

std::string formatScientific(double value, int precision)
{
  if (!std::isfinite(value)) {
    return "N/A";
  }
  std::ostringstream oss;
  oss << std::scientific << std::setprecision(precision) << std::abs(value);
  return oss.str();
}

std::string formatPercent(double value)
{
  if (std::abs(value) <= 1e-12) {
    return "0%";
  }
  return formatCompactFixed(value, 6) + "%";
}

void writeWindowHeaderIfWindowed(std::ostream& output, const InstancePowerWindow& window)
{
  if (window.mode == ecc::PowerMode::kWindowed) {
    output << "# Worst resistive IR window " << window.index << " [" << std::setprecision(17) << window.begin_ns << ", "
           << window.end_ns << ") ns. Currents are averages over this window.\n";
  }
}

std::string viaDirection(const NetGrid& net_grid, const NetIRSolution& ir_sol, const GridEdge& edge)
{
  if (edge.first_node >= net_grid.nodes.size() || edge.second_node >= net_grid.nodes.size()) {
    return "NA";
  }
  const bool from_first = ir_sol.node_voltages_v[edge.first_node] >= ir_sol.node_voltages_v[edge.second_node];
  const int32_t from_layer = from_first ? net_grid.nodes[edge.first_node].layer_id : net_grid.nodes[edge.second_node].layer_id;
  const int32_t to_layer = from_first ? net_grid.nodes[edge.second_node].layer_id : net_grid.nodes[edge.first_node].layer_id;
  if (to_layer > from_layer) {
    return "UP";
  }
  if (to_layer < from_layer) {
    return "DN";
  }
  return "NA";
}

std::string formatViaCutBox(const Design& design, const Rect& box)
{
  return formatFixed(design.dbuToMicron(box.low_x), 3) + " " + formatFixed(design.dbuToMicron(box.low_y), 3) + " "
         + formatFixed(design.dbuToMicron(box.high_x), 3) + " " + formatFixed(design.dbuToMicron(box.high_y), 3);
}

std::string resolvedViaName(const Design& design, const NetGrid& net_grid, const GridEdge& edge)
{
  if (!edge.via.via_name.empty()) {
    return edge.via.via_name;
  }
  if (edge.first_node >= net_grid.nodes.size() || edge.second_node >= net_grid.nodes.size()) {
    return "VIA_UNKNOWN";
  }
  const int32_t l0 = net_grid.nodes[edge.first_node].layer_id;
  const int32_t l1 = net_grid.nodes[edge.second_node].layer_id;
  return "VIA_" + design.layerName(std::min(l0, l1)) + "_" + design.layerName(std::max(l0, l1));
}

template <typename WriterFn>
void writeAtomicFile(const std::filesystem::path& path, WriterFn&& writer_fn)
{
  const std::filesystem::path tmp = path.string() + ".tmp";
  TempFileGuard guard{tmp};
  std::ofstream stream(tmp);
  if (!stream) {
    throw std::runtime_error("Cannot open output file: " + path.string());
  }
  stream.exceptions(std::ios::failbit | std::ios::badbit);
  writer_fn(stream);
  stream.close();
  std::filesystem::rename(tmp, path);
}

}  // namespace

void writeIRReport(const std::filesystem::path& path, const Design& design, const PowerGrid& grid, const Snapshot& snapshot)
{
  struct IRRow
  {
    double severity = 0.0;
    double voltage = 0.0;
    double ideal_voltage = 0.0;
    std::string net_name;
    int32_t x_dbu = 0;
    int32_t y_dbu = 0;
    std::string layer_name;
    std::size_t node_id = 0;
  };

  std::vector<IRRow> rows;
  std::size_t total_nodes = 0;
  for (const auto& net : grid.nets) {
    total_nodes += net.nodes.size();
  }
  rows.reserve(total_nodes);

  for (std::size_t net_idx = 0; net_idx < grid.nets.size(); ++net_idx) {
    const auto& net_grid = grid.nets[net_idx];
    const auto& ir_sol = snapshot.nets[net_idx];
    const double ideal = ir_sol.source_voltage_v;
    for (std::size_t node_id = 0; node_id < net_grid.nodes.size(); ++node_id) {
      const auto& node = net_grid.nodes[node_id];
      const double v = ir_sol.node_voltages_v[node_id];
      const double severity = std::abs(v - ideal);
      rows.push_back(IRRow{
          severity,
          v,
          ideal,
          net_grid.net_name,
          node.location.x,
          node.location.y,
          design.layerName(node.layer_id),
          node_id,
      });
    }
  }

  std::sort(rows.begin(), rows.end(), [](const IRRow& lhs, const IRRow& rhs) {
    const bool lhs_fin = std::isfinite(lhs.severity);
    const bool rhs_fin = std::isfinite(rhs.severity);
    if (lhs_fin != rhs_fin) {
      return lhs_fin;
    }
    if (lhs_fin && lhs.severity != rhs.severity) {
      return lhs.severity > rhs.severity;
    }
    if (lhs.net_name != rhs.net_name) {
      return lhs.net_name < rhs.net_name;
    }
    if (lhs.layer_name != rhs.layer_name) {
      return lhs.layer_name < rhs.layer_name;
    }
    if (lhs.x_dbu != rhs.x_dbu) {
      return lhs.x_dbu < rhs.x_dbu;
    }
    if (lhs.y_dbu != rhs.y_dbu) {
      return lhs.y_dbu < rhs.y_dbu;
    }
    return lhs.node_id < rhs.node_id;
  });

  writeAtomicFile(path, [&](std::ofstream& out) {
    out << "# iEMIR static IR report\n";
    writeWindowHeaderIfWindowed(out, snapshot.window);
    if (snapshot.coverage.allow_unmapped_pg_pins) {
      out << "# EXPLORATORY: unmapped PG pins allowed; see supply_coverage.rpt. Not full-chip signoff.\n";
    }
    out << "Design : " << design.name << "\n\n";
    out << "#Report locations (x, y) with worst voltage_drops/ground_bounces\n";
    out << "#voltage #ideal_volt   #net      #x_y_location     #layer_name\n";

    std::unordered_map<std::string, std::size_t> written_per_net;
    std::size_t omitted = 0;
    for (const auto& row : rows) {
      auto& count = written_per_net[row.net_name];
      if (count >= kIrTopNodesPerNet) {
        ++omitted;
        continue;
      }
      ++count;
      out << std::setw(13) << formatFixed(row.voltage, 9) << " " << std::setw(13) << formatFixed(row.ideal_voltage, 9) << " "
          << std::setw(8) << row.net_name << " (" << std::setw(10) << formatFixed(design.dbuToMicron(row.x_dbu), 3) << ","
          << std::setw(10) << formatFixed(design.dbuToMicron(row.y_dbu), 3) << ")  " << row.layer_name << "\n";
    }
    if (omitted > 0) {
      out << "# Truncated: omitted " << omitted << " lower-severity nodes (top " << kIrTopNodesPerNet
          << " worst nodes per net kept)\n";
    }
  });
}

void writeEMReport(const std::filesystem::path& path, const Design& design, const PowerGrid& grid, const Snapshot& snapshot,
                   const EMResult& em_result)
{
  struct EMRow
  {
    std::size_t order = 0;
    bool is_via = false;
    bool has_em_limit = false;
    double em_ratio_percent = 0.0;
    double current_a = 0.0;
    std::string object_name;
    std::string net_name;
    double first_x = 0.0;
    double first_y = 0.0;
    double second_x = 0.0;
    double second_y = 0.0;
    double width_um = 0.0;
    std::string cut_box;
    std::string direction;
  };

  std::vector<EMRow> rows;
  std::size_t total_edges = 0;
  for (const auto& net : grid.nets) {
    total_edges += net.edges.size();
  }
  rows.reserve(total_edges);

  std::size_t order = 0;
  for (std::size_t net_idx = 0; net_idx < grid.nets.size(); ++net_idx) {
    const auto& net_grid = grid.nets[net_idx];
    const auto& ir_sol = snapshot.nets[net_idx];
    const auto& net_em = em_result.nets[net_idx];
    for (std::size_t edge_idx = 0; edge_idx < net_grid.edges.size(); ++edge_idx) {
      const auto& edge = net_grid.edges[edge_idx];
      if (!edge.em_checkable) {
        continue;
      }
      if (edge.first_node >= net_grid.nodes.size() || edge.second_node >= net_grid.nodes.size()) {
        continue;
      }
      const auto& eval = net_em.edges[edge_idx];
      const auto& n0 = net_grid.nodes[edge.first_node];
      const auto& n1 = net_grid.nodes[edge.second_node];

      EMRow row;
      row.order = order++;
      row.is_via = edge.kind == EdgeKind::kVia;
      row.has_em_limit = eval.isEvaluated();
      row.em_ratio_percent = (row.has_em_limit && eval.em_ratio_percent > 0.0) ? eval.em_ratio_percent : 0.0;
      row.current_a = std::abs(eval.current_a);
      row.net_name = net_grid.net_name;

      if (row.is_via) {
        row.object_name = resolvedViaName(design, net_grid, edge);
        row.first_x = row.second_x = design.dbuToMicron(edge.via.physical_location.x);
        row.first_y = row.second_y = design.dbuToMicron(edge.via.physical_location.y);
        row.cut_box = formatViaCutBox(design, edge.via.cut_box);
        row.direction = viaDirection(net_grid, ir_sol, edge);
      } else {
        row.object_name = edge.wire.layer_name.empty() ? design.layerName(edge.wire.layer_id) : edge.wire.layer_name;
        row.first_x = design.dbuToMicron(n0.location.x);
        row.first_y = design.dbuToMicron(n0.location.y);
        row.second_x = design.dbuToMicron(n1.location.x);
        row.second_y = design.dbuToMicron(n1.location.y);
        row.width_um = design.dbuToMicron(edge.wire.width);
      }
      rows.push_back(std::move(row));
    }
  }

  std::sort(rows.begin(), rows.end(), [](const EMRow& lhs, const EMRow& rhs) {
    if (lhs.has_em_limit != rhs.has_em_limit) {
      return lhs.has_em_limit;
    }
    if (lhs.has_em_limit && lhs.em_ratio_percent != rhs.em_ratio_percent) {
      return lhs.em_ratio_percent > rhs.em_ratio_percent;
    }
    const bool lhs_fin = std::isfinite(lhs.current_a);
    const bool rhs_fin = std::isfinite(rhs.current_a);
    if (lhs_fin != rhs_fin) {
      return lhs_fin;
    }
    if (lhs_fin && lhs.current_a != rhs.current_a) {
      return lhs.current_a > rhs.current_a;
    }
    return lhs.order < rhs.order;
  });

  writeAtomicFile(path, [&](std::ofstream& out) {
    out << "# iEMIR static EM/current report\n";
    writeWindowHeaderIfWindowed(out, snapshot.window);
    if (snapshot.coverage.allow_unmapped_pg_pins) {
      out << "# EXPLORATORY: unmapped PG pins allowed; see supply_coverage.rpt. Not full-chip signoff.\n";
    }
    out << "Design : " << design.name << "\n\n";
    out << "# EM MODE is AVG\n";
    out << "# This file reports the EM values and currents. Unit used for coordinates and dimensions is um.\n";
    out << "# EM_Ratio is calculated from solved current and loaded technology EM limits when available.\n\n";
    out << "# For wires: #layer #end-to-end_coordinates #EM_Ratio #Current_value #net #width #blech_length\n";
    out << "# For vias:  #via_name #x-y_coordinates #EM_Ratio #Current_value #net #via_cut_bounding_box #Direction #blech_length\n\n";

    const std::size_t emit_count = std::min(rows.size(), kEmTopEdges);
    for (std::size_t i = 0; i < emit_count; ++i) {
      const auto& row = rows[i];
      std::string prefix = (row.is_via ? "via " : "") + row.object_name + "  (" + formatFixed(row.first_x, 3) + ","
                           + formatFixed(row.first_y, 3);
      if (!row.is_via) {
        prefix += " " + formatFixed(row.second_x, 3) + "," + formatFixed(row.second_y, 3);
      }
      prefix += ")\t" + (row.has_em_limit ? formatPercent(row.em_ratio_percent) : "N/A");
      const std::string current = formatScientific(row.current_a, 6);
      if (row.is_via) {
        out << prefix << " " << current << " " << row.net_name << "  " << row.cut_box << " " << row.direction << "  0.000\n";
      } else {
        out << prefix << "\t" << current << "  " << row.net_name << "  " << formatCompactFixed(row.width_um, 6) << "  0.000\n";
      }
    }
    if (rows.size() > emit_count) {
      out << "# Truncated: omitted " << (rows.size() - emit_count) << " lower-severity edges (top " << kEmTopEdges
          << " worst edges kept)\n";
    }
  });
}

void writeEMSummary(const std::filesystem::path& path, const EMResult& em_result)
{
  const auto& s = em_result.summary;
  writeAtomicFile(path, [&](std::ofstream& out) {
    out << "applicable,evaluated,no_rule,invalid_input,excluded,violations,coverage_percent,threshold_percent\n"
        << s.applicable << ',' << s.evaluated << ',' << s.no_rule << ',' << s.invalid_input << ',' << s.excluded << ','
        << s.violations << ',';
    if (s.applicable > 0) {
      out << std::setprecision(17) << (100.0 * static_cast<double>(s.evaluated) / static_cast<double>(s.applicable));
    } else {
      out << "N/A";
    }
    out << ',' << s.threshold_percent << '\n';
  });
}

void writeSupplyCoverageReport(const std::filesystem::path& path, const SupplyCoverage& coverage)
{
  writeAtomicFile(path, [&](std::ofstream& out) {
    out << "# Explicit per-supply records only; generic single-supply records are excluded.\n"
        << "# Missing-contact currents are omitted on that net, not reassigned.\n"
        << "# These results do not certify full-chip EMIR signoff.\n"
        << std::setprecision(17)
        << "allow_unmapped_pg_pins " << coverage.allow_unmapped_pg_pins << '\n'
        << "total_explicit_supply_power_w " << coverage.total_explicit_supply_power_w << '\n'
        << "power_side_analyzed_w " << coverage.power_side_analyzed_w << '\n'
        << "incomplete_supply_power_w " << coverage.incomplete_supply_power_w << '\n'
        << "unmapped_power_current_a " << coverage.unmapped_power_current_a << '\n'
        << "unmapped_ground_current_a " << coverage.unmapped_ground_current_a << '\n'
        << "supplies_without_both_contacts " << coverage.supplies_without_both_contacts << '\n';
  });
}

void writeWindowHistoryReport(const std::filesystem::path& path, const std::vector<WindowSummaryRow>& history)
{
  if (history.empty()) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
    return;
  }
  writeAtomicFile(path, [&](std::ofstream& out) {
    out << "window_index\tbegin_time_ns\tend_time_ns\tnet\tnet_type\tload_current_a\tsource_voltage_v\tworst_node_id\t"
           "worst_voltage_v\tmax_drop_v\n"
        << std::setprecision(17);
    for (const auto& row : history) {
      out << row.window_index << '\t' << row.begin_time_ns << '\t' << row.end_time_ns << '\t' << row.net_name << '\t'
          << (row.net_type == NetType::kPower ? "POWER" : "GROUND") << '\t' << row.load_current_a << '\t'
          << row.source_voltage_v << '\t' << row.worst_node_id << '\t' << row.worst_voltage_v << '\t' << row.max_drop_v
          << '\n';
    }
  });
}

void publishAllOutputs(const RunOutput& output, const Design& design, const PowerGrid& grid,
                       const WindowAnalysisResult& ir_result, const EMResult& em_result)
{
  const auto rep_dir = output.reporterDir();
  const auto diag_dir = output.diagnosticsDir();

  writeIRReport(rep_dir / "ir.rpt", design, grid, ir_result.selected_snapshot);
  writeEMReport(rep_dir / "em.rpt", design, grid, ir_result.selected_snapshot, em_result);
  writeEMSummary(rep_dir / "em_summary.csv", em_result);
  writeSupplyCoverageReport(rep_dir / "supply_coverage.rpt", ir_result.selected_snapshot.coverage);
  writeWindowHistoryReport(rep_dir / "ir_windows.tsv", ir_result.window_history);

  writeIRDisplays(rep_dir, design, grid, ir_result.selected_snapshot);
  writeEMDisplays(rep_dir, design, grid, em_result);

  writeSourceConnectionsDiagnostic(diag_dir / "source_connections.csv", grid.source_contacts);
  writeSolverDiagnostics(diag_dir / "solver_diagnostics.csv", ir_result.all_diagnostics);
  writeSupplyGapsDiagnostic(diag_dir / "supply_gaps.tsv", ir_result.selected_snapshot.coverage);
}

}  // namespace iemir
