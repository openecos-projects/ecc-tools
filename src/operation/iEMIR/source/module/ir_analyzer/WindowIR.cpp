// SPDX-License-Identifier: MulanPSL-2.0
#include <cmath>
#include <fstream>
#include <iomanip>
#include <stdexcept>

#include "DataManager.hpp"
#include "IRAnalyzer.hpp"
#include "Logger.hpp"

namespace iemir {
namespace {

double writeWindowResult(std::ostream& output, const InstancePowerWindow& window, PowerGraph& graph)
{
  const double source = graph.get_source_voltage();
  PowerNode* worst = nullptr;
  double max_drop = -1.0;
  double current = 0.0;
  for (auto& node : graph.get_node_list()) {
    current += node.get_current();
    const double drop = std::abs(node.get_voltage() - source);
    if (drop > max_drop) {
      worst = &node;
      max_drop = drop;
    }
  }
  if (!worst)
    throw std::runtime_error("No nodes in IR graph " + graph.get_net_name());
  output << window.index << '\t' << window.begin_ns << '\t' << window.end_ns << '\t' << graph.get_net_name() << '\t'
         << (graph.get_net_type() == PowerNetType::kPower ? "POWER" : "GROUND") << '\t' << std::abs(current) << '\t' << source << '\t' << worst->get_node_id()
         << '\t' << worst->get_voltage() << '\t' << max_drop << '\n';
  return max_drop;
}

}  // namespace

void IRAnalyzer::analyzeWindows(const std::filesystem::path& directory)
{
  namespace fs = std::filesystem;
  auto& graphs = EMIRDM.getDatabase().get_power_graph_map();
  if (graphs.empty())
    throw std::runtime_error("Window analysis requires a selected power or ground graph");
  const auto temporary = directory / "ir_windows.tsv.tmp";
  struct Cleanup
  {
    const fs::path& path;
    ~Cleanup()
    {
      std::error_code ignored;
      fs::remove(path, ignored);
    }
  } cleanup{temporary};
  std::ofstream output(temporary);
  output.exceptions(std::ios::failbit | std::ios::badbit);
  output << "window_index\tbegin_time_ns\tend_time_ns\tnet\tnet_type\tload_current_a\tsource_voltage_v\tworst_node_id\tworst_voltage_v\tmax_drop_v\n"
         << std::setprecision(17);

  // Graphs and contact order are fixed for the whole trace. Save only the
  // winning snapshot, so downstream EM and maps see physically paired nodes.
  std::vector<std::pair<double, double>> saved_nodes;
  double worst_drop = -1.0;
  std::size_t worst_index = 0;
  for (const auto& window : EMIRDM.getPowerWindows()) {
    if (window.index != EMIRDM.getSelectedPowerWindow()->index)
      EMIRDM.loadPowerWindow(window.index);
    const auto path = directory / "windows" / std::to_string(window.index);
    fs::create_directories(path);
    try {
      analyzeSnapshot(path, window.index != 0);
    } catch (const std::exception& error) {
      throw std::runtime_error("IR window " + std::to_string(window.index) + ": " + error.what());
    }
    double max_drop = 0.0;
    for (auto& [name, graph] : graphs)
      max_drop = std::max(max_drop, writeWindowResult(output, window, graph));
    if (max_drop > worst_drop) {
      worst_drop = max_drop;
      worst_index = window.index;
      saved_nodes.clear();
      for (auto& [name, graph] : graphs) {
        for (auto& node : graph.get_node_list())
          saved_nodes.emplace_back(node.get_voltage(), node.get_current());
      }
    }
  }
  output.close();

  if (worst_index != EMIRDM.getSelectedPowerWindow()->index) {
    EMIRDM.loadPowerWindow(worst_index);
    auto saved = saved_nodes.begin();
    for (auto& [name, graph] : graphs) {
      for (auto& node : graph.get_node_list()) {
        node.set_voltage(saved->first);
        node.set_current(saved->second);
        ++saved;
      }
    }
  }
  const auto selected = directory / "windows" / std::to_string(worst_index);
  for (const auto* name : {"solver_diagnostics.csv", "supply_coverage.tsv", "supply_coverage.rpt"}) {
    if (fs::exists(selected / name)) {
      fs::copy_file(selected / name, directory / name, fs::copy_options::overwrite_existing);
    } else {
      fs::remove(directory / name);
    }
  }
  fs::rename(temporary, directory / "ir_windows.tsv");
  EMIRLOG.info(Loc::current(), "Worst resistive IR window ", worst_index, ", maximum voltage deviation ", worst_drop, " V");
}

}  // namespace iemir
