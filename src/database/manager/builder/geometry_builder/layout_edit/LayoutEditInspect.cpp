#include <algorithm>
#include <stdexcept>

#include "GeometryBuilder.h"
#include "IdbDesign.h"
#include "json.hpp"
#include "layout_edit/LayoutWireEditEngine.h"

namespace ecc::geometry {
namespace {
using Json = nlohmann::json;

Json bbox(idb::IdbRect* rect)
{
  if (!rect) {
    return {0, 0, 0, 0};
  }
  return {rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y()};
}
}  // namespace

std::string layout_edit_inspect(idb::IdbDesign& design)
{
  auto* layout = design.get_layout();
  if (!layout) {
    throw std::runtime_error("layout_not_loaded");
  }

  GeometryBuilder builder;
  Json result = {{"dbu_per_micron", design.get_units()->get_micron_dbu()},
                 {"manufacture_grid", layout->get_munufacture_grid()},
                 {"die_bbox", bbox(layout->get_die()->get_bounding_box())},
                 {"core_bbox", bbox(layout->get_core()->get_bounding_box())}};
  for (const auto* key : {"layers", "vias", "via_rules", "tracks", "pdn_nets", "signal_nets"}) {
    result[key] = Json::array();
  }

  for (const auto& layer : builder.collect_layer_metadata(*layout)) {
    auto* routing = dynamic_cast<idb::IdbLayerRouting*>(layout->get_layers()->find_layer(layer.name));
    result["layers"].push_back({{"id", layer.layer_id},
                                {"order", layer.order},
                                {"name", layer.name},
                                {"type", layer.type},
                                {"direction", layer.direction},
                                {"width", layer.width},
                                {"min_width", routing ? routing->get_min_width() : 0},
                                {"min_spacing", layer.min_spacing},
                                {"pitch_x", layer.pitch_x},
                                {"pitch_y", layer.pitch_y}});
  }
  for (const auto& via : builder.collect_via_metadata(*layout, design)) {
    result["vias"].push_back({{"name", via.name},
                              {"bottom_layer", via.bottom_layer},
                              {"cut_layer", via.cut_layer},
                              {"top_layer", via.top_layer},
                              {"rows", std::max(via.rows, 1)},
                              {"cols", std::max(via.cols, 1)},
                              {"is_default", via.is_default}});
  }
  for (auto* rule : layout->get_via_rule_list()->get_rule_list()) {
    if (!rule || !rule->get_layer_bottom() || !rule->get_layer_cut() || !rule->get_layer_top() || !rule->get_cut_rect()) {
      continue;
    }
    const auto width = rule->get_cut_rect()->get_width();
    const auto height = rule->get_cut_rect()->get_height();
    // LEF VIARULE SPACING is center-to-center. Expose edge spacing in DBU.
    result["via_rules"].push_back({{"name", rule->get_name()},
                                   {"bottom_layer", rule->get_layer_bottom()->get_name()},
                                   {"cut_layer", rule->get_layer_cut()->get_name()},
                                   {"top_layer", rule->get_layer_top()->get_name()},
                                   {"cut_width", width},
                                   {"cut_height", height},
                                   {"cut_spacing_x", rule->get_spacing_x() - width},
                                   {"cut_spacing_y", rule->get_spacing_y() - height}});
  }
  for (const auto& grid : builder.collect_grid_metadata(*layout)) {
    if (grid.grid_type == "track") {
      for (const auto& layer : grid.layer_names) {
        result["tracks"].push_back(
            {{"layer", layer}, {"direction", grid.direction}, {"start", grid.start}, {"step", grid.step}, {"count", grid.count}});
      }
    }
  }
  for (auto* net : design.get_special_net_list()->get_net_list()) {
    const auto vias = net->get_via_num();
    result["pdn_nets"].push_back({{"name", net->get_net_name()},
                                  {"use", special_net_kind(*net)},
                                  {"wire_count", net->get_segment_num() - vias},
                                  {"via_count", vias}});
  }
  for (auto* net : design.get_net_list()->get_net_list()) {
    const char* use = net->is_clock()                                                             ? "clock"
                      : net->is_signal() || net->get_connect_type() == idb::IdbConnectType::kNone ? "signal"
                                                                                                  : "other";
    result["signal_nets"].push_back(
        {{"name", net->get_net_name()}, {"use", use}, {"wire_count", net->get_segment_wire_num()}, {"via_count", net->get_via_num()}});
  }
  return result.dump();
}
}  // namespace ecc::geometry
