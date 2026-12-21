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
/**
 * @file Output.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-04-30
 * @brief CTS report entry facade implementation.
 */

#include "output/Output.hh"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <numeric>
#include <vector>

#include "FastSTA.hh"
#include "LogTable.hh"
#include "Logger.hh"
#include "Monitor.hh"
#include "config/Config.hh"
#include "data_manager/DataManager.hh"
#include "design/Clock.hh"
#include "design/Design.hh"
#include "output/export/OutputPathResolver.hh"
#include "output/report/QORReport.hh"
#include "output/visualization/Visualization.hh"
#include "output/visualization/drawing/Drawing.hh"

namespace icts {
namespace {

auto writeSpatialWireFacts(std::ostream& output, const std::string& clock, const FastStaParasiticNetFact& fact, const ClockWireOccupancyMap& occupancy,
                           const ClockWireTechnology& technology) -> void
{
  double length = 0.0;
  double weighted_density = 0.0;
  std::vector<double> layer_lengths(technology.layers.size());
  for (const auto& edge : fact.edges) {
    const auto from = fact.nodes[edge.source_node_index].location;
    const auto to = fact.nodes[edge.target_node_index].location;
    const auto dx = std::abs(static_cast<double>(from.x_dbu) - to.x_dbu);
    const auto dy = std::abs(static_cast<double>(from.y_dbu) - to.y_dbu);
    if (dx + dy > 0.0) {
      const auto rho = occupancy.querySegmentOccupancy(
          {std::min(from.x_dbu, to.x_dbu), std::min(from.y_dbu, to.y_dbu), std::max(from.x_dbu, to.x_dbu), std::max(from.y_dbu, to.y_dbu)});
      weighted_density += dx * rho.horizontal + dy * rho.vertical;
      length += dx + dy;
      const auto from_layer = fact.nodes[edge.source_node_index].routing_layer;
      const auto to_layer = fact.nodes[edge.target_node_index].routing_layer;
      if (from_layer >= 0 && from_layer == to_layer && static_cast<std::size_t>(from_layer) < layer_lengths.size()) {
        layer_lengths[static_cast<std::size_t>(from_layer)] += (dx + dy) / technology.dbu_per_um;
      }
    }
  }
  const auto wire_cap
      = std::accumulate(fact.nodes.begin(), fact.nodes.end(), 0.0, [](double total, const auto& node) -> double { return total + node.wire_capacitance_pf; });
  output << clock << '\t' << fact.net_name << '\t' << wire_cap << '\t';
  if (length > 0.0) {
    output << weighted_density / length;
  }
  output << '\t';
  const char* delimiter = "";
  for (std::size_t layer = 0U; layer < layer_lengths.size(); ++layer) {
    if (layer_lengths[layer] > 0.0) {
      output << delimiter << technology.layers[layer].name << '=' << layer_lengths[layer];
      delimiter = ",";
    }
  }
  output << '\n';
}

auto writeClockTiming(DataManager& manager, const std::filesystem::path& directory) -> bool
{
  std::ofstream timing(directory / "clock_endpoint_timing.tsv");
  std::ofstream electrical(directory / "clock_electrical.tsv");
  if (!timing || !electrical) {
    return false;
  }
  timing << "clock\tpin\tsource_edge\tlocal_edge\tarrival_ns\tslew_ns\n" << std::setprecision(std::numeric_limits<double>::max_digits10);
  electrical << "clock\tkind\tobject\tvalue\tlimit\tviolated\n" << std::setprecision(std::numeric_limits<double>::max_digits10);
  const auto& layers = manager.getConfig().get_routing_layers();
  const auto& wrapper = manager.getWrapper();
  const auto technology = layers.empty() ? std::nullopt : wrapper.queryClockWireTechnology(static_cast<int>(layers.front()), layers);
  const auto occupancy = technology ? wrapper.queryClockWireOccupancy(*technology) : nullptr;
  std::ofstream spatial;
  if (occupancy) {
    spatial.open(directory / "clock_spatial_wire.tsv");
    spatial << "clock\tnet\twire_cap_pf\trudy_avg\tphysical_wire_by_layer_um\n" << std::setprecision(std::numeric_limits<double>::max_digits10);
  }
  const auto& sta = manager.getFastSTA();
  for (const auto* clock : manager.getDesign().get_clocks()) {
    if (clock == nullptr) {
      continue;
    }
    const auto& name = clock->get_clock_name();
    const auto context = manager.getClockTimingContext(name, clock->get_clock_net_name());
    if (!context) {
      return false;
    }
    const auto graph = sta.collectClockGraph(*context);
    const auto scope = sta.queryClockElectricalScope(*context);
    if (!graph || !scope) {
      return false;
    }
    if (occupancy) {
      for (const auto& fact : sta.collectParasiticNetFacts(*context)) {
        writeSpatialWireFacts(spatial, name, fact, *occupancy, *technology);
      }
    }
    for (const auto& node : graph->nodes) {
      if (!node.sink || node.inactive) {
        continue;
      }
      for (const auto& state : node.timing_states) {
        if (state.analysis != FastStaClockGraphAnalysis::kLate || !std::isfinite(state.arrival_ns)) {
          continue;
        }
        const auto edge
            = [](FastStaClockGraphTransition transition) -> const char* { return transition == FastStaClockGraphTransition::kRise ? "rise" : "fall"; };
        timing << name << '\t' << node.name << '\t' << edge(state.source_transition) << '\t' << edge(state.local_transition) << '\t' << state.arrival_ns << '\t'
               << state.slew_ns << '\n';
      }
    }
    for (const auto id : scope->net_ids) {
      if (const auto cap = sta.queryCapStatus(*context, id); cap && cap->constraint_available) {
        electrical << name << "\tcap\t" << cap->net_name << '\t' << cap->load_cap_pf << '\t' << cap->max_cap_pf << '\t' << cap->violated << '\n';
      }
      if (const auto fanout = sta.queryFanoutStatus(*context, id); fanout && fanout->constraint_available) {
        electrical << name << "\tfanout\t" << fanout->net_name << '\t' << fanout->fanout << '\t' << fanout->max_fanout << '\t' << fanout->violated << '\n';
      }
    }
    for (const auto id : scope->node_ids) {
      if (const auto slew = sta.querySlewStatus(*context, id); slew && slew->constraint_available) {
        const bool split_edges = slew->max_slew_by_edge_ns[0] != slew->max_slew_by_edge_ns[1];
        if (split_edges) {
          if (slew->slew_by_edge_ns[0].has_value() && slew->max_slew_by_edge_ns[0] > 0.0) {
            const double val = *slew->slew_by_edge_ns[0];
            const double lim = slew->max_slew_by_edge_ns[0];
            electrical << name << "\tslew_rise\t" << slew->node_name << '\t' << val << '\t' << lim << '\t' << (val > lim) << '\n';
          }
          if (slew->slew_by_edge_ns[1].has_value() && slew->max_slew_by_edge_ns[1] > 0.0) {
            const double val = *slew->slew_by_edge_ns[1];
            const double lim = slew->max_slew_by_edge_ns[1];
            electrical << name << "\tslew_fall\t" << slew->node_name << '\t' << val << '\t' << lim << '\t' << (val > lim) << '\n';
          }
        } else {
          electrical << name << "\tslew\t" << slew->node_name << '\t' << slew->slew_ns << '\t' << slew->max_slew_ns << '\t' << slew->violated << '\n';
        }
      }
    }
  }
  timing.close();
  electrical.close();
  if (occupancy) {
    spatial.close();
  }
  return timing && electrical && (!occupancy || spatial);
}

}  // namespace

auto Output::run(const std::string& save_dir) -> OutputSummary
{
  Monitor monitor;
  CTSLOG.info(Loc::current(), "Starting CTS output...");
  const auto* evaluation_state = CTSDM.getCommittedEvaluationState();
  if (evaluation_state == nullptr) {
    CTSLOG.warn(Loc::current(), "CTS output requires a committed evaluation result.");
    CTSLOG.info(Loc::current(), "Completed CTS output with failure", monitor.getStatsInfo());
    return {};
  }
  const auto& config = CTSDM.getConfig();
  if (config.get_work_dir().empty()) {
    CTSLOG.warn(Loc::current(), "CTS output requires an initialized CTS session.");
    CTSLOG.info(Loc::current(), "Completed CTS output with failure", monitor.getStatsInfo());
    return {};
  }

  const auto paths = OutputPathResolver::resolvePaths(config, save_dir);
  const bool statistics_success = QorReport::write(*evaluation_state, paths.statistics_dir.string()) && writeClockTiming(CTSDM, paths.statistics_dir);
  const char* vis_env = std::getenv("ECC_CTS_EXPORT_VIS");
  const bool emit_vis = vis_env != nullptr && (std::strcmp(vis_env, "1") == 0 || std::strcmp(vis_env, "true") == 0 || std::strcmp(vis_env, "TRUE") == 0);
  VisualizationSummary visualization_summary{
      .svg_success = true,
      .gds_success = true,
      .success = true,
  };
  if (emit_vis) {
    const auto drawing = DrawingBuilder::build(DrawingInput{
        .design = &CTSDM.getDesign(),
        .wrapper = &CTSDM.getWrapper(),
        .clock_layout = &CTSDM.getClockLayout(),
    });
    visualization_summary = Visualization::emit(paths.visualization_dir, config, drawing, VisualizationConfig{.emit_svg = true, .emit_gds = true});
  }
  const bool output_success = statistics_success && visualization_summary.success;

  auto summary = OutputSummary{
      .success = output_success,
      .evaluation_ready = true,
      .statistics_success = statistics_success,
      .svg_success = visualization_summary.svg_success,
      .gds_success = visualization_summary.gds_success,
  };
  EmitLogTable(Loc::current(), "CTS Report Artifacts", {"Artifact", "Path", "Status"},
               {{"Output Root", paths.output_root_dir.string(), summary.success ? "ready" : "incomplete"},
                {"Statistics Directory", paths.statistics_dir.string(), summary.statistics_success ? "ready" : "failed"},
                {"Visualization Directory", paths.visualization_dir.string(),
                 emit_vis ? (visualization_summary.success ? "ready" : "failed") : "skipped (opt-in via ECC_CTS_EXPORT_VIS=1)"},
                {"Wirelength Report", (paths.statistics_dir / "wirelength.rpt").string(), summary.statistics_success ? "written" : "failed"},
                {"Cell Statistics Report", (paths.statistics_dir / "cell_stats.rpt").string(), summary.statistics_success ? "written" : "failed"},
                {"Library Cell Distribution Report", (paths.statistics_dir / "lib_cell_dist.rpt").string(), summary.statistics_success ? "written" : "failed"},
                {"SVG", paths.visualization_dir.string(), emit_vis ? (summary.svg_success ? "written" : "failed") : "skipped"},
                {"GDS", paths.visualization_dir.string(), emit_vis ? (summary.gds_success ? "written" : "failed") : "skipped"}});
  CTSLOG.info(Loc::current(), output_success ? "Completed CTS output" : "Completed CTS output with failure", monitor.getStatsInfo());
  return summary;
}

}  // namespace icts
