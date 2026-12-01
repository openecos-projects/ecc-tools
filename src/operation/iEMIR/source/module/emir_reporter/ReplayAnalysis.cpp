// Final solved EM data in native DBU for geometry and Replay.
#include <filesystem>

#include "DataManager.hpp"
#include "DisplayPublication.hpp"
#include "EMIRReporter.hpp"
#include "GeometryDisplayWriter.h"

namespace iemir {
void EMIRReporter::outputReplayAnalysis()
{
  using Json = nlohmann::json;
  const auto directory = std::filesystem::path(EMIRDM.getConfig().er_temp_directory_path);
  std::filesystem::create_directories(directory);
  std::set<std::filesystem::path> published;
  uint32_t network = 0;
  for (auto& [net, graph] : EMIRDM.getDatabase().get_power_graph_map()) {
    if (graph.get_node_list().empty())
      continue;
    using Writer = ecc::geometry::GeometryDisplayWriter;
    const auto key = "em-" + std::to_string(network++);
    const auto filename = key + ".gdisplay";
    Writer binary(directory / filename,
                  {{"kind", "em"},
                   {"key", key},
                   {"label", net + " · EM evaluation"},
                   {"unit", "%"},
                   {"network", net},
                   {"coordinate_unit", "dbu"},
                   {"dbu_per_micron", EMIRDM.getDatabase().get_micron_dbu()}},
                  Writer::Encoding::kRecords);
    for (auto& edge : graph.get_edge_list()) {
      if (!edge.get_is_em_checkable())
        continue;
      const auto& evaluation = edge.get_em_evaluation();
      const bool checked = evaluation.status == EMEvalStatus::kEvaluated;
      if (static_cast<size_t>(edge.get_first_node_id()) >= graph.get_node_list().size()
          || static_cast<size_t>(edge.get_second_node_id()) >= graph.get_node_list().size())
        continue;
      auto& first = graph.get_node_list().at(edge.get_first_node_id());
      auto& second = graph.get_node_list().at(edge.get_second_node_id());
      Json item = {{"label", net + ":" + std::to_string(edge.get_edge_id())},
                   {"bboxes",
                    {{std::min(first.get_x(), second.get_x()), std::min(first.get_y(), second.get_y()), std::max(first.get_x(), second.get_x()),
                      std::max(first.get_y(), second.get_y())}}},
                   {"details",
                    {{"current_a", Writer::finiteOrNull(edge.get_current())},
                     {"resistance_ohm", Writer::finiteOrNull(edge.get_resistance())},
                     {"status", emStatusName(evaluation.status)},
                     {"rule", edge.get_em_rule_name()},
                     {"layer", edge.get_layer_name()},
                     {"via", edge.get_via_name()}}}};
      if (checked) {
        item["value"] = Writer::finiteOrNull(edge.get_em_ratio_percent());
        item["details"]["limit_a"] = Writer::finiteOrNull(edge.get_em_limit());
        item["details"]["violation"] = edge.get_is_violation();
      }
      binary.record(std::move(item));
    }
    binary.finish();
    published.emplace(filename);
  }
  removeStaleDisplays(directory, "em-", published);
}
}  // namespace iemir
