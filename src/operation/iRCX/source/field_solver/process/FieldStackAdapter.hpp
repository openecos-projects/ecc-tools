#pragma once

#include <string>
#include <unordered_map>

#include "FieldStack.hpp"
#include "LayerTable.hpp"
#include "ProcessTechnology.hpp"

namespace ircx::field_solver {

struct StandaloneLayerMap
{
  std::unordered_map<std::string, std::string> design_to_process;
  std::unordered_map<std::string, std::string> process_to_design;
};

class FieldStackAdapter
{
 public:
  // Parse iRCX layer map file without requiring an initialized LEF database.
  // Supports '*', '#', and '//' comments as well as conducting_layers / via_layers sections.
  static StandaloneLayerMap readLayerMapFile(const std::string& map_file_path);

  // Override routing layer nominal silicon widths from a two-column width map file (<layer> <width_um>).
  static void applyWidthMapFile(const std::string& width_map_path, FieldStack& stack);

  // Build normalized 2D/3D FieldStack from ProcessTechnology and an online LayerTable.
  static FieldStack buildFromLayerTable(const ProcessTechnology& tech, LayerTable& layer_table);

  // Build normalized FieldStack from ProcessTechnology and an optional standalone layer map.
  // When layer_map is empty, design_name defaults to process_name.
  static FieldStack build(const ProcessTechnology& tech, const StandaloneLayerMap* layer_map = nullptr);
};

}  // namespace ircx::field_solver
