// SPDX-License-Identifier: MulanPSL-2.0
#include "Reports.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <string>

#include "GeometryDisplayWriter.h"
#include "RunOutput.hpp"

namespace iemir {

void writeIRDisplays(const std::filesystem::path& reporter_dir, const Design& design, const PowerGrid& grid,
                     const Snapshot& snapshot)
{
  using Writer = ecc::geometry::GeometryDisplayWriter;
  using Json = nlohmann::json;

  std::filesystem::create_directories(reporter_dir);
  std::set<std::filesystem::path> published;
  uint32_t network = 0;

  for (std::size_t net_idx = 0; net_idx < grid.nets.size(); ++net_idx) {
    const auto& net_grid = grid.nets[net_idx];
    const auto& ir_sol = snapshot.nets[net_idx];
    if (net_grid.nodes.empty()) {
      continue;
    }

    int64_t lx = std::numeric_limits<int32_t>::max();
    int64_t ly = std::numeric_limits<int32_t>::max();
    int64_t hx = std::numeric_limits<int32_t>::min();
    int64_t hy = std::numeric_limits<int32_t>::min();
    double maximum = 0.0;
    const double ideal = ir_sol.source_voltage_v;

    for (std::size_t node_id = 0; node_id < net_grid.nodes.size(); ++node_id) {
      const auto& node = net_grid.nodes[node_id];
      lx = std::min(lx, static_cast<int64_t>(node.location.x));
      ly = std::min(ly, static_cast<int64_t>(node.location.y));
      hx = std::max(hx, static_cast<int64_t>(node.location.x));
      hy = std::max(hy, static_cast<int64_t>(node.location.y));
      const double severity = std::abs(ir_sol.node_voltages_v[node_id] - ideal);
      if (std::isfinite(severity)) {
        maximum = std::max(maximum, severity);
      }
    }
    if (hx == std::numeric_limits<int32_t>::max() || hy == std::numeric_limits<int32_t>::max()) {
      throw std::runtime_error("IR spatial bounds overflow on net " + net_grid.net_name);
    }
    ++hx;
    ++hy;
    const int64_t width = hx - lx;
    const int64_t height = hy - ly;
    const int64_t pitch = std::max<int64_t>(1, (std::max(width, height) + 127) / 128);
    const uint32_t cols = static_cast<uint32_t>((width + pitch - 1) / pitch);
    const uint32_t rows = static_cast<uint32_t>((height + pitch - 1) / pitch);

    const std::string prefix = "ir-" + std::to_string(network++);
    Json common = {
        {"kind", "ir"},
        {"key", prefix},
        {"label", net_grid.net_name + " · IR drop"},
        {"network", net_grid.net_name},
        {"unit", "V"},
        {"coordinate_unit", "dbu"},
        {"dbu_per_micron", design.micron_dbu},
        {"rows", rows},
        {"columns", cols},
        {"maximum", maximum},
        {"nodes", net_grid.nodes.size()},
    };

    Json raw_meta = common;
    raw_meta["kind"] = "ir_nodes";
    raw_meta["key"] = prefix + ":nodes";
    const std::string raw_filename = prefix + "-nodes.gdisplay";
    Writer raw(reporter_dir / raw_filename, raw_meta, Writer::Encoding::kRecords);

    // Replay requires an all-layer grid even when no sample has a finite severity.
    std::map<std::string, std::map<uint64_t, double>> grids{{"", {}}};
    for (std::size_t node_id = 0; node_id < net_grid.nodes.size(); ++node_id) {
      const auto& node = net_grid.nodes[node_id];
      const double voltage = ir_sol.node_voltages_v[node_id];
      const double value = std::abs(voltage - ideal);
      const std::string layer = design.layerName(node.layer_id);

      raw.record({
          {"x", node.location.x},
          {"y", node.location.y},
          {"layer", layer},
          {"value", Writer::finiteOrNull(value)},
          {"voltage_v", Writer::finiteOrNull(voltage)},
          {"ideal_voltage_v", Writer::finiteOrNull(ideal)},
          {"source", node.is_source},
      });

      if (!std::isfinite(value)) {
        continue;
      }
      const uint32_t col = static_cast<uint32_t>(((static_cast<int64_t>(node.location.x) - lx + 1) * cols - 1) / width);
      const uint32_t row = rows - 1 - static_cast<uint32_t>(((static_cast<int64_t>(node.location.y) - ly + 1) * rows - 1) / height);
      const uint64_t cell = static_cast<uint64_t>(row) * cols + col;
      for (const auto& key : {std::string{}, layer}) {
        auto [it, inserted] = grids[key].emplace(cell, value);
        if (!inserted) {
          it->second = std::max(it->second, value);
        }
      }
    }

    uint32_t layer_id = 0;
    for (const auto& [layer, cells] : grids) {
      Json meta = common;
      meta["layer"] = layer;
      meta["key"] = prefix + ":" + layer;
      const std::string filename = prefix + "-" + std::to_string(layer_id++) + ".gdisplay";
      Writer writer(reporter_dir / filename, meta, Writer::Encoding::kCells);
      for (const auto& [index, value] : cells) {
        const uint32_t row = static_cast<uint32_t>(index / cols);
        const uint32_t col = static_cast<uint32_t>(index % cols);
        writer.cell(row, col,
                    {static_cast<int32_t>(lx + width * col / cols),
                     static_cast<int32_t>(ly + height * (rows - row - 1) / rows),
                     static_cast<int32_t>(lx + width * (col + 1) / cols),
                     static_cast<int32_t>(ly + height * (rows - row) / rows)},
                    value);
      }
      writer.finish();
      published.emplace(filename);
    }
    raw.finish();
    published.emplace(raw_filename);
  }

  RunOutput::removeStaleDisplays(reporter_dir, "ir-", published);
}

void writeEMDisplays(const std::filesystem::path& reporter_dir, const Design& design, const PowerGrid& grid,
                     const EMResult& em_result)
{
  using Writer = ecc::geometry::GeometryDisplayWriter;
  using Json = nlohmann::json;

  std::filesystem::create_directories(reporter_dir);
  std::set<std::filesystem::path> published;
  uint32_t network = 0;

  for (std::size_t net_idx = 0; net_idx < grid.nets.size(); ++net_idx) {
    const auto& net_grid = grid.nets[net_idx];
    const auto& net_em = em_result.nets[net_idx];
    if (net_grid.nodes.empty()) {
      continue;
    }

    const std::string key = "em-" + std::to_string(network++);
    const std::string filename = key + ".gdisplay";
    Writer binary(reporter_dir / filename,
                  {
                      {"kind", "em"},
                      {"key", key},
                      {"label", net_grid.net_name + " · EM evaluation"},
                      {"unit", "%"},
                      {"network", net_grid.net_name},
                      {"coordinate_unit", "dbu"},
                      {"dbu_per_micron", design.micron_dbu},
                  },
                  Writer::Encoding::kRecords);

    for (std::size_t edge_idx = 0; edge_idx < net_grid.edges.size(); ++edge_idx) {
      const auto& edge = net_grid.edges[edge_idx];
      if (!edge.em_checkable) {
        continue;
      }
      if (edge.first_node >= net_grid.nodes.size() || edge.second_node >= net_grid.nodes.size()) {
        continue;
      }
      const auto& eval = net_em.edges[edge_idx];
      const auto& first = net_grid.nodes[edge.first_node];
      const auto& second = net_grid.nodes[edge.second_node];
      const std::string layer = edge.kind == EdgeKind::kVia ? edge.via.bottom_layer_name : edge.wire.layer_name;
      const std::string via_name = edge.kind == EdgeKind::kVia ? edge.via.via_name : std::string{};

      Json item = {
          {"label", net_grid.net_name + ":" + std::to_string(edge.id)},
          {"bboxes",
           {{std::min(first.location.x, second.location.x), std::min(first.location.y, second.location.y),
             std::max(first.location.x, second.location.x), std::max(first.location.y, second.location.y)}}},
          {"details",
           {{"current_a", Writer::finiteOrNull(eval.current_a)},
            {"resistance_ohm", Writer::finiteOrNull(edge.resistance_ohm)},
            {"status", emStatusName(eval.status)},
            {"rule", eval.rule_name},
            {"layer", layer},
            {"via", via_name}}},
      };
      if (eval.isEvaluated()) {
        item["value"] = Writer::finiteOrNull(eval.em_ratio_percent);
        item["details"]["limit_a"] = Writer::finiteOrNull(eval.em_limit_a);
        item["details"]["violation"] = eval.is_violation;
      }
      binary.record(std::move(item));
    }

    binary.finish();
    published.emplace(filename);
  }

  RunOutput::removeStaleDisplays(reporter_dir, "em-", published);
}

}  // namespace iemir
