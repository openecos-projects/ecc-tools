#include <unistd.h>

#include <algorithm>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>

#include "IdbDesign.h"
#include "IdbViaMaster.h"
#include "layout_edit/LayoutEditVias.h"
#include "layout_edit/LayoutWireEditEngine.h"
#include "def_read.h"
#include "def_write.h"
#include "json.hpp"

namespace {
using namespace idb;
using ecc::geometry::resolve_edit_vias;
using Json = nlohmann::json;

void create_layers_and_rules(IdbLayout& layout)
{
  auto* layers = layout.get_layers();
  auto* bottom = dynamic_cast<IdbLayerRouting*>(layers->set_layer("M1", "ROUTING"));
  bottom->set_width(8);
  for (int i = 1; i < 5; ++i) {
    const auto index = std::to_string(i);
    auto* cut = dynamic_cast<IdbLayerCut*>(layers->set_layer("V" + index, "CUT"));
    auto* top = dynamic_cast<IdbLayerRouting*>(layers->set_layer("M" + std::to_string(i + 1), "ROUTING"));
    top->set_width(8);
    auto* rule = layout.get_via_rule_list()->add_via_rule_generate("RULE" + index);
    rule->set_layer_bottom(bottom);
    rule->set_layer_cut(cut);
    rule->set_layer_top(top);
    rule->set_cut_rect(-2, -1, 2, 1);
    rule->set_spacing(6, 8);
    for (auto* enclosure : {rule->get_enclosure_bottom(), rule->get_enclosure_top()}) {
      enclosure->set_overhang_1(2);
      enclosure->set_overhang_2(2);
    }
    bottom = top;
  }
}

void test_resolution()
{
  IdbLayout layout;
  create_layers_and_rules(layout);
  IdbDesign design(&layout);
  IdbVias staged;
  auto result = resolve_edit_vias(design, staged, "", "M1", "M5", 2, 3);
  assert(result.size() == 4);
  assert(design.get_via_list()->get_num_via() == 0);
  assert(staged.get_num_via() == 4);
  for (int i = 0; i < 4; ++i) {
    auto* via = result.at(i);
    assert(via->get_name() == "RULE" + std::to_string(i + 1) + "_2x3");
    auto* master = via->get_instance();
    auto* gen = master->get_master_generate();
    assert(gen->get_layer_bottom()->get_name() == "M" + std::to_string(i + 1));
    assert(gen->get_layer_top()->get_name() == "M" + std::to_string(i + 2));
    assert(gen->get_cut_rows() == 2 && gen->get_cut_cols() == 3);
    auto& cuts = master->get_cut_layer_shape()->get_rect_list();
    assert(cuts.size() == 6);
    assert(cuts[0]->get_width() == 4 && cuts[0]->get_height() == 2);
    assert(cuts[1]->get_low_x() - cuts[0]->get_low_x() == 6);
    assert(cuts[3]->get_low_y() - cuts[0]->get_low_y() == 8);
  }

  const auto reversed = resolve_edit_vias(design, staged, "", "M5", "M1", 2, 3);
  assert(std::equal(result.begin(), result.end(), reversed.rbegin()));
  assert(staged.get_num_via() == 4);

  for (auto* via : staged.get_via_list()) {
    design.get_via_list()->add_via(via);
  }
  staged.get_via_list().clear();
  staged.set_num_via(0);
  assert(resolve_edit_vias(design, staged, "", "M1", "M5", 2, 3) == result);
  assert(staged.get_num_via() == 0);
  assert(resolve_edit_vias(design, staged, result[1]->get_name(), "", "", 1, 1).at(0) == result[1]);

  auto single = resolve_edit_vias(design, staged, "", "M2", "M3", 1, 1);
  assert(single.size() == 1 && single[0]->get_name() == "RULE2_1x1");
  assert(resolve_edit_vias(design, staged, "", "M2", "M3", 1, 1) == single);
  assert(resolve_edit_vias(design, staged, single[0]->get_name(), "", "", 2, 3).at(0) == result[1]);
  assert(staged.get_num_via() == 1);
  for (auto invalid : {"M2", "V2", "MISSING"}) {
    try {
      resolve_edit_vias(design, staged, "", "M2", invalid, 1, 1);
      assert(false);
    } catch (const std::runtime_error& err) {
      assert(std::string(err.what()) == "invalid_via_layers");
    }
  }
}

void test_stack_patch()
{
  IdbLayout layout;
  create_layers_and_rules(layout);
  layout.set_manufacture_grid(1);
  IdbDefService service(&layout);
  auto* design = service.get_design();
  auto path = std::filesystem::temp_directory_path() / ("layout_edit_stack_" + std::to_string(getpid()) + ".def");
  std::ofstream(path) << "VERSION 5.8 ;\nDESIGN stack_test ;\nUNITS DISTANCE MICRONS 1000 ;\n"
                         "DIEAREA ( 0 0 ) ( 5000 5000 ) ;\nEND DESIGN\n";
  assert(DefRead(&service).createDb(path.c_str()));

  Json signal = {{"op", "add_via"},  {"domain", "net"},  {"net", "n"}, {"from_layer", "M1"},
                 {"to_layer", "M5"}, {"at", {800, 900}}, {"rows", 2},  {"cols", 3}};
  auto pdn = signal;
  pdn["domain"] = "pdn";
  pdn["net"] = "VSS";
  pdn["at"] = {1200, 1300};
  pdn["from_layer"] = "M5";
  pdn["to_layer"] = "M1";
  Json patch = {{"schema_version", 1}, {"units", "dbu"}, {"ops", {signal, pdn}}};
  auto apply = [&](bool dry) { return Json::parse(ecc::geometry::layout_edit_apply(*design, patch.dump(), dry, true)); };
  auto check_untouched = [&] {
    assert(design->get_via_list()->get_via_list().empty() && design->get_via_list()->get_num_via() == 0);
    assert(!design->get_net_list()->find_net("n"));
    assert(!design->get_special_net_list()->find_net("VSS"));
  };
  assert(apply(true).at("ok") == true);
  check_untouched();
  auto bad = signal;
  bad["to_layer"] = "missing";
  patch["ops"].push_back(bad);
  assert(apply(false).at("ok") == false);
  check_untouched();
  patch["ops"].erase(2);
  auto result = apply(false);
  assert(result.at("ok") == true && result.at("summary").at("vias_added") == 8);
  assert(design->get_via_list()->get_num_via() == 4);
  assert(DefWrite(&service, DefWriteType::kChip).writeDb(path.c_str()));
  IdbDefService restored(&layout);
  assert(DefRead(&restored).createDb(path.c_str()));
  std::filesystem::remove(path);
  auto* loaded = restored.get_design();
  auto* net = loaded->get_net_list()->find_net("n");
  auto* ground = loaded->get_special_net_list()->find_net("VSS");
  assert(net && net->get_via_num() == 4);
  assert(ground && ground->get_via_num() == 4 && ground->get_connect_type() == IdbConnectType::kGround);
  assert(loaded->get_via_list()->get_num_via() == 4);

  std::set<std::string> expected, signal_masters, pdn_masters;
  auto check_via = [&](IdbVia& via, int x, int y) {
    auto* registered = loaded->get_via_list()->find_via(via.get_name());
    assert(registered && via.get_instance() == registered->get_instance());
    assert(via.get_coordinate()->get_x() == x && via.get_coordinate()->get_y() == y);
  };
  for (int i = 1; i < 5; ++i) {
    auto name = "RULE" + std::to_string(i) + "_2x3";
    auto* registered = loaded->get_via_list()->find_via(name);
    assert(registered);
    auto* master = registered->get_instance();
    assert(master->get_cut_rows() == 2 && master->get_cut_cols() == 3);
    assert(master->get_cut_layer_shape()->get_rect_list().size() == 6);
    assert(master->get_bottom_layer_shape()->get_layer()->get_name() == "M" + std::to_string(i));
    assert(master->get_top_layer_shape()->get_layer()->get_name() == "M" + std::to_string(i + 1));
    expected.insert(name);
  }
  for (auto* wire : net->get_wire_list()->get_wire_list()) {
    assert(wire->get_wire_statement() == IdbWiringStatement::kFixed);
    for (auto* seg : wire->get_segment_list()) {
      for (auto* via : seg->get_via_list()) {
        check_via(*via, 800, 900);
        signal_masters.insert(via->get_name());
      }
    }
  }
  for (auto* wire : ground->get_wire_list()->get_wire_list()) {
    assert(wire->get_wire_state() == IdbWiringStatement::kFixed);
    for (auto* seg : wire->get_segment_list()) {
      auto* via = seg->get_via();
      assert(via);
      check_via(*via, 1200, 1300);
      pdn_masters.insert(via->get_name());
    }
  }
  assert(expected == signal_masters && expected == pdn_masters);
}
}  // namespace

int main()
{
  test_resolution();
  test_stack_patch();
}
