#include <stdexcept>

#include "IdbDesign.h"
#include "json.hpp"
#include "layout_edit/LayoutWireEditEngine.h"

namespace {
void expect(bool condition, const char* message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}
}  // namespace

int main()
{
  using namespace idb;
  using Json = nlohmann::json;
  IdbLayout layout;
  IdbDesign design(&layout);
  design.get_units()->set_microns_dbu(2000);
  layout.set_manufacture_grid(10);
  layout.get_die()->add_point(-10, 0);
  layout.get_die()->add_point(5000, 6000);
  layout.get_die()->set_bounding_box();
  auto* m1 = dynamic_cast<IdbLayerRouting*>(layout.get_layers()->set_layer("M1", "ROUTING"));
  auto* cut = dynamic_cast<IdbLayerCut*>(layout.get_layers()->set_layer("V1", "CUT"));
  auto* m2 = dynamic_cast<IdbLayerRouting*>(layout.get_layers()->set_layer("M2", "ROUTING"));
  expect(m1 && cut && m2, "routing fixture");
  m1->set_width(280);
  m1->set_min_width(200);
  auto* rule = layout.get_via_rule_list()->add_via_rule_generate("via_12");
  rule->set_layer_bottom(m1);
  rule->set_layer_cut(cut);
  rule->set_layer_top(m2);
  rule->set_cut_rect(0, 0, 100, 80);
  rule->set_spacing(300, 240);
  auto* grid = layout.get_track_grid_list()->add_track_grid();
  grid->get_track()->set_direction(IdbTrackDirection::kDirectionY);
  grid->get_track()->set_start(120);
  grid->get_track()->set_pitch(480);
  grid->set_track_number(8);
  grid->add_layer_list(m1);
  grid->add_layer_list(m2);

  design.createOrFindNet("clk", IdbConnectType::kClock);
  design.createOrFindSpecialNet("VssCore")->get_wire_list()->add_wire()->add_segment();
  const Json result = Json::parse(ecc::geometry::layout_edit_inspect(design));
  expect(result.size() == 10, "inspect root schema");
  expect(result.at("dbu_per_micron") == 2000 && result.at("manufacture_grid") == 10, "design units and grid");
  expect(result.at("die_bbox") == Json({-10, 0, 5000, 6000}) && result.at("core_bbox") == result.at("die_bbox"), "bounds");
  expect(result.at("layers").size() == 3, "layers");
  for (const auto& layer : result.at("layers")) {
    if (layer.at("name") == "M1") {
      expect(layer.at("width") == 280 && layer.at("min_width") == 200, "routing widths");
    }
  }
  expect(result.at("vias") == Json::array(), "empty via master array");
  expect(result.at("via_rules").at(0)
             == Json({{"name", "via_12"},
                      {"bottom_layer", "M1"},
                      {"cut_layer", "V1"},
                      {"top_layer", "M2"},
                      {"cut_width", 100},
                      {"cut_height", 80},
                      {"cut_spacing_x", 200},
                      {"cut_spacing_y", 160}}),
         "VIARULE");
  expect(result.at("tracks").size() == 2, "multi-layer track grid");
  expect(result.at("tracks").at(0) == Json({{"layer", "M1"}, {"direction", "y"}, {"start", 120}, {"step", 480}, {"count", 8}}), "track");
  expect(result.at("signal_nets").at(0) == Json({{"name", "clk"}, {"use", "clock"}, {"wire_count", 0}, {"via_count", 0}}), "signal net");
  expect(result.at("pdn_nets").at(0) == Json({{"name", "VssCore"}, {"use", "ground"}, {"wire_count", 1}, {"via_count", 0}}), "PDN net");
}
