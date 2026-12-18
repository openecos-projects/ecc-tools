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

template <typename T, typename Compare>
void pushBoundedTopK(std::vector<T>& heap, std::size_t limit, T&& item, const Compare& before)
{
  if (limit == 0) {
    return;
  }
  if (heap.size() < limit) {
    heap.push_back(std::move(item));
    std::push_heap(heap.begin(), heap.end(), before);
  } else if (before(item, heap.front())) {
    std::pop_heap(heap.begin(), heap.end(), before);
    heap.back() = std::move(item);
    std::push_heap(heap.begin(), heap.end(), before);
  }
}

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
  struct IRCandidate
  {
    double severity = 0.0;
    double voltage = 0.0;
    double ideal_voltage = 0.0;
    std::size_t net_idx = 0;
    int32_t x_dbu = 0;
    int32_t y_dbu = 0;
    const std::string* layer_name = nullptr;
    std::size_t node_id = 0;
  };

  // Cache resolved layer names once so heap comparisons do zero allocations.
  std::unordered_map<int32_t, std::string> layer_cache;
  auto cachedLayerName = [&](int32_t layer_id) -> const std::string* {
    auto [it, inserted] = layer_cache.try_emplace(layer_id);
    if (inserted) {
      it->second = design.layerName(layer_id);
    }
    return &it->second;
  };

  auto irBefore = [&](const IRCandidate& lhs, const IRCandidate& rhs) {
    const bool lhs_fin = std::isfinite(lhs.severity);
    const bool rhs_fin = std::isfinite(rhs.severity);
    if (lhs_fin != rhs_fin) {
      return lhs_fin;
    }
    if (lhs_fin && lhs.severity != rhs.severity) {
      return lhs.severity > rhs.severity;
    }
    if (lhs.net_idx != rhs.net_idx) {
      const auto& ln = grid.nets[lhs.net_idx].net_name;
      const auto& rn = grid.nets[rhs.net_idx].net_name;
      if (ln != rn) {
        return ln < rn;
      }
    }
    if (*lhs.layer_name != *rhs.layer_name) {
      return *lhs.layer_name < *rhs.layer_name;
    }
    if (lhs.x_dbu != rhs.x_dbu) {
      return lhs.x_dbu < rhs.x_dbu;
    }
    if (lhs.y_dbu != rhs.y_dbu) {
      return lhs.y_dbu < rhs.y_dbu;
    }
    return lhs.node_id < rhs.node_id;
  };

  std::vector<IRCandidate> selected;
  std::size_t omitted = 0;

  for (std::size_t net_idx = 0; net_idx < grid.nets.size(); ++net_idx) {
    const auto& net_grid = grid.nets[net_idx];
    const auto& ir_sol = snapshot.nets[net_idx];
    const double ideal = ir_sol.source_voltage_v;

    std::vector<IRCandidate> net_heap;
    net_heap.reserve(std::min(net_grid.nodes.size(), kIrTopNodesPerNet));
    for (std::size_t node_id = 0; node_id < net_grid.nodes.size(); ++node_id) {
      const auto& node = net_grid.nodes[node_id];
      const double v = ir_sol.node_voltages_v[node_id];
      IRCandidate cand{
          std::abs(v - ideal),
          v,
          ideal,
          net_idx,
          node.location.x,
          node.location.y,
          cachedLayerName(node.layer_id),
          node_id,
      };
      pushBoundedTopK(net_heap, kIrTopNodesPerNet, std::move(cand), irBefore);
    }
    if (net_grid.nodes.size() > net_heap.size()) {
      omitted += net_grid.nodes.size() - net_heap.size();
    }
    selected.insert(selected.end(), net_heap.begin(), net_heap.end());
  }

  std::sort(selected.begin(), selected.end(), irBefore);

  writeAtomicFile(path, [&](std::ofstream& out) {
    out << "# iEMIR static IR report\n";
    writeWindowHeaderIfWindowed(out, snapshot.window);
    if (snapshot.coverage.allow_unmapped_pg_pins) {
      out << "# EXPLORATORY: unmapped PG pins allowed; see supply_coverage.rpt. Not full-chip signoff.\n";
    }
    out << "Design : " << design.name << "\n\n";
    out << "#Report locations (x, y) with worst voltage_drops/ground_bounces\n";
    out << "#voltage #ideal_volt   #net      #x_y_location     #layer_name\n";

    for (const auto& row : selected) {
      out << std::setw(13) << formatFixed(row.voltage, 9) << " " << std::setw(13) << formatFixed(row.ideal_voltage, 9) << " "
          << std::setw(8) << grid.nets[row.net_idx].net_name << " (" << std::setw(10)
          << formatFixed(design.dbuToMicron(row.x_dbu), 3) << "," << std::setw(10)
          << formatFixed(design.dbuToMicron(row.y_dbu), 3) << ")  " << *row.layer_name << "\n";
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
  struct EMCandidate
  {
    std::size_t net_idx = 0;
    std::size_t edge_idx = 0;
    std::size_t order = 0;
    bool has_em_limit = false;
    double em_ratio_percent = 0.0;
    double current_a = 0.0;
  };

  auto emBefore = [](const EMCandidate& lhs, const EMCandidate& rhs) {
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
  };

  std::vector<EMCandidate> top_heap;
  top_heap.reserve(kEmTopEdges);
  std::size_t total_checkable = 0;

  for (std::size_t net_idx = 0; net_idx < grid.nets.size(); ++net_idx) {
    const auto& net_grid = grid.nets[net_idx];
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
      const bool has_limit = eval.isEvaluated();
      EMCandidate cand{
          net_idx,
          edge_idx,
          total_checkable++,
          has_limit,
          (has_limit && eval.em_ratio_percent > 0.0) ? eval.em_ratio_percent : 0.0,
          std::abs(eval.current_a),
      };
      pushBoundedTopK(top_heap, kEmTopEdges, std::move(cand), emBefore);
    }
  }

  std::sort_heap(top_heap.begin(), top_heap.end(), emBefore);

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

    for (const auto& cand : top_heap) {
      const auto& net_grid = grid.nets[cand.net_idx];
      const auto& ir_sol = snapshot.nets[cand.net_idx];
      const auto& edge = net_grid.edges[cand.edge_idx];
      const bool is_via = edge.kind == EdgeKind::kVia;
      const auto& n0 = net_grid.nodes[edge.first_node];
      const auto& n1 = net_grid.nodes[edge.second_node];

      const std::string object_name = is_via
                                          ? resolvedViaName(design, net_grid, edge)
                                          : (edge.wire.layer_name.empty() ? design.layerName(edge.wire.layer_id)
                                                                          : edge.wire.layer_name);
      const double first_x = design.dbuToMicron(is_via ? edge.via.physical_location.x : n0.location.x);
      const double first_y = design.dbuToMicron(is_via ? edge.via.physical_location.y : n0.location.y);

      std::string prefix = (is_via ? "via " : "") + object_name + "  (" + formatFixed(first_x, 3) + ","
                           + formatFixed(first_y, 3);
      if (!is_via) {
        prefix += " " + formatFixed(design.dbuToMicron(n1.location.x), 3) + ","
                  + formatFixed(design.dbuToMicron(n1.location.y), 3);
      }
      prefix += ")\t" + (cand.has_em_limit ? formatPercent(cand.em_ratio_percent) : "N/A");
      const std::string current = formatScientific(cand.current_a, 6);
      if (is_via) {
        out << prefix << " " << current << " " << net_grid.net_name << "  "
            << formatViaCutBox(design, edge.via.cut_box) << " " << viaDirection(net_grid, ir_sol, edge) << "  0.000\n";
      } else {
        out << prefix << "\t" << current << "  " << net_grid.net_name << "  "
            << formatCompactFixed(design.dbuToMicron(edge.wire.width), 6) << "  0.000\n";
      }
    }
    if (total_checkable > top_heap.size()) {
      out << "# Truncated: omitted " << (total_checkable - top_heap.size()) << " lower-severity edges (top " << kEmTopEdges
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
