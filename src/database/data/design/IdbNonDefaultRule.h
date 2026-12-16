// Licensed under Mulan PSL v2.
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace idb {

// All distances are DBU. In particular, a present WIREEXT of zero is a flush end.
struct IdbNonDefaultLayer
{
  std::string layer_name;
  int32_t width = 0;
  std::optional<int32_t> diag_width;
  std::optional<int32_t> spacing;
  std::optional<int32_t> wire_ext;
  bool operator==(const IdbNonDefaultLayer&) const = default;
};

struct IdbNonDefaultRule
{
  std::string name;
  bool hard_spacing = false;
  std::vector<IdbNonDefaultLayer> layers;
  std::vector<std::string> use_vias;
  std::vector<std::string> use_via_rules;
  std::vector<std::pair<std::string, int32_t>> min_cuts;

  const IdbNonDefaultLayer* find_layer(const std::string& name) const
  {
    for (const auto& layer : layers) {
      if (layer.layer_name == name) {
        return &layer;
      }
    }
    return nullptr;
  }

  bool operator==(const IdbNonDefaultRule&) const = default;
};

using IdbNonDefaultRules = std::map<std::string, IdbNonDefaultRule>;

}  // namespace idb
