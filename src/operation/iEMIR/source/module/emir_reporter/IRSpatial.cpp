// Full precision solved IR samples for both the standalone viewer and Replay.
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <unordered_map>

#include "DataManager.hpp"
#include "DisplayPublication.hpp"
#include "EMIRReporter.hpp"
#include "GeometryDisplayWriter.h"
#include "PowerNetType.hpp"

namespace iemir {
namespace {
bool isFullEmirReportsEnabled()
{
  const char* value = std::getenv("ECC_EMIR_FULL_REPORTS");
  return value != nullptr && (std::strcmp(value, "1") == 0 || std::strcmp(value, "true") == 0 || std::strcmp(value, "TRUE") == 0);
}
}  // namespace

void EMIRReporter::outputIRSpatial()
{
  using Writer = ecc::geometry::GeometryDisplayWriter;
  using Json = nlohmann::json;
  const auto directory = std::filesystem::path(EMIRDM.getConfig().er_temp_directory_path);
  std::filesystem::create_directories(directory);
  std::set<std::filesystem::path> published;
  const bool emit_legacy_json = isFullEmirReportsEnabled();
  // Emit binary .gdisplay unconditionally; only write legacy ir_drop.json when explicitly opted in.
  const auto text_path = directory / "ir_drop.json";
  const std::filesystem::path temporary = text_path.string() + ".tmp";
  struct Cleanup
  {
    const std::filesystem::path& path;
    ~Cleanup()
    {
      std::error_code ec;
      std::filesystem::remove(path, ec);
    }
  } cleanup{temporary};
  std::ofstream text;
  if (emit_legacy_json) {
    text.exceptions(std::ios::failbit | std::ios::badbit);
    text.open(temporary);
    text << "{\"schema\":\"ecos.emir.ir.v1\",\"coordinate_unit\":\"dbu\",\"dbu_per_micron\":" << EMIRDM.getDatabase().get_micron_dbu() << ",\"views\":[";
  } else {
    std::error_code ec;
    std::filesystem::remove(text_path, ec);
  }
  uint32_t network = 0;
  for (auto& [net, graph] : EMIRDM.getDatabase().get_power_graph_map()) {
    if (graph.get_node_list().empty())
      continue;
    int64_t lx = INT32_MAX, ly = INT32_MAX, hx = INT32_MIN, hy = INT32_MIN;
    double maximum = 0;
    for (auto& node : graph.get_node_list()) {
      lx = std::min(lx, int64_t(node.get_x()));
      ly = std::min(ly, int64_t(node.get_y()));
      hx = std::max(hx, int64_t(node.get_x()));
      hy = std::max(hy, int64_t(node.get_y()));
      const double severity = getIRSeverity(graph, node);
      if (std::isfinite(severity))
        maximum = std::max(maximum, severity);
    }
    if (hx == INT32_MAX || hy == INT32_MAX)
      throw std::runtime_error("IR spatial bounds overflow");
    ++hx;
    ++hy;
    const int64_t width = hx - lx, height = hy - ly;
    const int64_t pitch = std::max(int64_t(1), (std::max(width, height) + 127) / 128);
    const uint32_t cols = (width + pitch - 1) / pitch, rows = (height + pitch - 1) / pitch;
    if (emit_legacy_json) {
      if (network)
        text << ',';
      text << "{\"kind\":\"ir\",\"basis\":\"final\",\"unit\":\"V\",\"label\":" << Json(net + " · IR drop").dump() << ",\"summary\":"
           << Json({{"net", net},
                    {"nodes", graph.get_node_list().size()},
                    {"quantity", graph.get_net_type() == PowerNetType::kGround ? "ground_bounce" : "voltage_drop"}})
                  .dump()
           << ",\"items\":[";
    }
    bool first_node = true;
    const auto prefix = "ir-" + std::to_string(network++);
    Json common = {{"kind", "ir"},
                   {"key", prefix},
                   {"label", net + " · IR drop"},
                   {"network", net},
                   {"unit", "V"},
                   {"coordinate_unit", "dbu"},
                   {"dbu_per_micron", EMIRDM.getDatabase().get_micron_dbu()},
                   {"rows", rows},
                   {"columns", cols},
                   {"maximum", maximum},
                   {"nodes", graph.get_node_list().size()}};
    Json raw_meta = common;
    raw_meta["kind"] = "ir_nodes";
    raw_meta["key"] = prefix + ":nodes";
    const auto raw_filename = prefix + "-nodes.gdisplay";
    Writer raw(directory / raw_filename, raw_meta, Writer::Encoding::kRecords);
    // Replay requires an all-layer grid even when no sample has a finite severity.
    std::map<std::string, std::map<uint64_t, double>> grids{{"", {}}};
    std::unordered_map<int, std::string> layer_names;
    auto& nets = EMIRDM.getDatabase().get_power_net_map();
    if (auto it = nets.find(graph.get_net_name()); it != nets.end()) {
      auto remember = [&](int idx, const std::string& name) {
        if (!name.empty())
          layer_names.try_emplace(idx, name);
      };
      for (auto& wire : it->second.get_wire_segment_list())
        remember(wire.get_layer_idx(), wire.get_layer_name());
      for (auto& via : it->second.get_via_list()) {
        remember(via.get_bottom_layer_idx(), via.get_bottom_layer_name());
        remember(via.get_top_layer_idx(), via.get_top_layer_name());
      }
    }
    double ideal = graph.get_source_voltage();
    if (graph.get_net_type() == PowerNetType::kPower && ideal <= EMIR_ERROR)
      ideal = getSupplyVoltage(graph);
    for (auto& node : graph.get_node_list()) {
      const double value = getIRSeverity(graph, node);
      const auto it = layer_names.find(node.get_layer_idx());
      const auto layer = it == layer_names.end() ? "LAYER" + std::to_string(node.get_layer_idx()) : it->second;
      if (emit_legacy_json) {
        if (!first_node)
          text << ',';
        first_node = false;
        text << Json({{"label", net + ":" + std::to_string(node.get_node_id())},
                      {"value", Writer::finiteOrNull(value)},
                      {"bboxes", {{node.get_x(), node.get_y(), node.get_x(), node.get_y()}}},
                      {"details",
                       {{"voltage_v", Writer::finiteOrNull(node.get_voltage())},
                        {"ideal_voltage_v", Writer::finiteOrNull(ideal)},
                        {"source", node.get_is_source()},
                        {"layer", layer}}}})
                    .dump();
      }
      raw.record({{"x", node.get_x()},
                  {"y", node.get_y()},
                  {"layer", layer},
                  {"value", Writer::finiteOrNull(value)},
                  {"voltage_v", Writer::finiteOrNull(node.get_voltage())},
                  {"ideal_voltage_v", Writer::finiteOrNull(ideal)},
                  {"source", node.get_is_source()}});
      if (!std::isfinite(value))
        continue;
      const uint32_t col = ((int64_t(node.get_x()) - lx + 1) * cols - 1) / width;
      const uint32_t row = rows - 1 - ((int64_t(node.get_y()) - ly + 1) * rows - 1) / height;
      const uint64_t cell = uint64_t(row) * cols + col;
      for (const auto& key : {std::string{}, layer}) {
        auto [it, inserted] = grids[key].emplace(cell, value);
        if (!inserted)
          it->second = std::max(it->second, value);
      }
    }
    if (emit_legacy_json) {
      text << "]}";
    }
    uint32_t layer_id = 0;
    for (const auto& [layer, cells] : grids) {
      auto meta = common;
      meta["layer"] = layer;
      meta["key"] = prefix + ":" + layer;
      const auto filename = prefix + "-" + std::to_string(layer_id++) + ".gdisplay";
      Writer writer(directory / filename, meta, Writer::Encoding::kCells);
      for (const auto& [index, value] : cells) {
        const uint32_t row = index / cols, col = index % cols;
        writer.cell(row, col,
                    {int32_t(lx + width * col / cols), int32_t(ly + height * (rows - row - 1) / rows), int32_t(lx + width * (col + 1) / cols),
                     int32_t(ly + height * (rows - row) / rows)},
                    value);
      }
      writer.finish();
      published.emplace(filename);
    }
    raw.finish();
    published.emplace(raw_filename);
  }
  if (emit_legacy_json) {
    text << "]}";
    text.close();
    std::filesystem::rename(temporary, text_path);
  }
  removeStaleDisplays(directory, "ir-", published);
}
}  // namespace iemir
