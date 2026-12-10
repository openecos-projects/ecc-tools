#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

#include "GeometryBuilder.h"
#include "IdbViaMaster.h"
#include "layout_edit/LayoutWireEditEngine.h"
#include "def_read.h"
#include "def_write.h"
#include "json.hpp"

namespace {
using Json = nlohmann::json;
using namespace idb;

void require(bool condition, const std::string& message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}

struct LayoutFixture
{
  std::filesystem::path path = std::filesystem::temp_directory_path() / ("layout_wire_edit_" + std::to_string(getpid()) + ".def");
  IdbLayout layout;
  IdbDefService service{&layout};
  IdbDesign& design = *service.get_design();

  LayoutFixture()
  {
    layout.get_units()->set_microns_dbu(1000);
    layout.set_manufacture_grid(10);
    for (const std::string name : {"M1", "V1", "M2"}) {
      auto* layer = layout.get_layers()->set_layer(name, name == "V1" ? "CUT" : "ROUTING");
      if (auto* routing = dynamic_cast<IdbLayerRouting*>(layer)) {
        routing->set_width(100);
        routing->set_min_width(80);
        auto* spacing = new IdbLayerSpacing();
        spacing->set_spacing_type(IdbLayerSpacingType::kSpacingDefault);
        spacing->set_min_spacing(80);
        routing->get_spacing_list()->add_spacing(spacing);
      }
    }
    auto* via = layout.get_via_list()->add_via("VIA12");
    auto* master = via->get_instance();
    master->set_name("VIA12");
    master->set_type_fixed();
    master->set_default(true);
    for (const std::string name : {"M1", "V1", "M2"}) {
      auto* fixed = master->add_fixed(name);
      fixed->set_layer(layout.get_layers()->find_layer(name));
      int half = name == "V1" ? 20 : 40;
      fixed->add_rect(-half, -half, half, half);
    }
    master->set_cut_rect(-20, -20, 20, 20);
    master->set_cut_row_col(1, 1);
    master->set_via_shape();
    std::ofstream(path) << "VERSION 5.8 ;\nDESIGN edit_test ;\nUNITS DISTANCE MICRONS 1000 ;\n"
                           "DIEAREA ( 0 0 ) ( 20000 20000 ) ;\nEND DESIGN\n";
    require(DefRead(&service).createDb(path.c_str()), "initial DEF read failed");
  }

  ~LayoutFixture() { std::filesystem::remove(path); }
};

Json apply(IdbDesign& design, Json ops, bool dry_run = false, std::string units = "dbu", bool ok = true)
{
  Json patch = {{"schema_version", 1}, {"units", units}, {"ops", ops}};
  auto response = Json::parse(ecc::geometry::layout_edit_apply(design, patch.dump(), dry_run, true));
  require(response.at("ok") == ok && response.at("dry_run") == dry_run, response.dump());
  require(response.at("results").is_array() && response.at("diagnostics").is_array(), response.dump());
  require(response.at("modified_nets").is_array() && response.at("modified_special_nets").is_array(), response.dump());
  return response;
}

Json wire(const std::string& domain, const std::string& net, int y)
{
  return {{"op", "add_wire"}, {"domain", domain}, {"net", net}, {"layer", "M1"}, {"points", {{1000, y}, {2000, y}}}};
}

Json target(const std::string& op, const std::string& domain, const std::string& name, const std::string& layer, Json bbox)
{
  return {{"op", op}, {"domain", domain}, {"target", {{"net", name}, {"layer", layer}, {"bbox", bbox}}}};
}

void diagnostic(const Json& result, const std::string& code, bool warning = false)
{
  for (const auto& diagnostic : result.at("diagnostics")) {
    if (diagnostic.at("code") == code) {
      require(diagnostic.at("severity") == (warning ? "warning" : "error"), diagnostic.dump());
      if (warning) {
        require(diagnostic.contains("layer") && diagnostic.contains("net") && diagnostic.contains("other_net")
                    && diagnostic.at("bbox").size() == 4,
                diagnostic.dump());
      }
      return;
    }
  }
  throw std::runtime_error("Missing " + code + " in " + result.dump());
}

void roundTrip(LayoutFixture& f, const std::string& domain, const std::string& net)
{
  require(DefWrite(&f.service, DefWriteType::kChip).writeDb(f.path.c_str()), "DEF write failed");
  IdbDefService restored(&f.layout);
  require(DefRead(&restored).createDb(f.path.c_str()), "edited DEF read failed");
  if (domain == "pdn") {
    auto* restored_net = restored.get_design()->get_special_net_list()->find_net(net);
    require(restored_net && restored_net->get_connect_type() == IdbConnectType::kGround, "restored + USE GROUND");
    bool found = false;
    for (auto* wire : restored_net->get_wire_list()->get_wire_list()) {
      for (auto* segment : wire->get_segment_list()) {
        if (!segment->is_via()) {
          require(!segment->is_rect() && segment->get_point_list().size() == 2 && segment->get_route_width() == 160
                      && segment->get_shape_type() == IdbWireShapeType::kStripe,
                  "restored PDN centerline");
          require(wire->get_wire_state() == IdbWiringStatement::kCover, "restored PDN status");
          found = true;
        }
      }
    }
    require(found && restored_net->get_via_num() == 1, "restored PDN wire/via count");
  } else {
    auto* restored_net = restored.get_design()->get_net_list()->find_net(net);
    require(restored_net && restored_net->get_via_num() == 1, "restored regular net and via");
    bool found = false;
    for (auto* wire : restored_net->get_wire_list()->get_wire_list()) {
      for (auto* segment : wire->get_segment_list()) {
        if (segment->is_wire()) {
          require(wire->get_wire_statement() == IdbWiringStatement::kCover, "restored regular status");
          require(segment->get_point_end()->get_x() == 2500, "restored regular endpoint");
          found = true;
        }
      }
    }
    require(found, "restored regular wire");
  }
}

void editLifecycle(const std::string& domain)
{
  LayoutFixture f;
  const bool pdn = domain == "pdn";
  const std::string name = pdn ? "vSs_aux" : "clock_a";
  Json initial = wire(domain, name, 1000);
  initial["points"] = {{1.003, 1.001}, {2.004, 1.001}};
  auto dry = apply(f.design, {initial}, true, "um");
  require(!f.design.get_net_list()->find_net(name) && !f.design.get_special_net_list()->find_net(name), dry.dump());
  auto added = apply(f.design, {initial}, false, "um");
  require(added.at("applied_count") == 1 && added.at("summary").at("wires_added") == 1, added.dump());
  Json bbox = added.at("results").at(0).at("created_bboxes").at(0);
  require(bbox == (pdn ? Json{1000, 950, 2000, 1050} : Json{950, 950, 2050, 1050}), added.dump());

  auto move = target("move_wire", domain, name, "M1", bbox);
  move["dx"] = 100;
  move["dy"] = 200;
  auto moved_bbox = pdn ? Json{1100, 1150, 2100, 1250} : Json{1050, 1150, 2150, 1250};
  auto resize = target("resize_wire", domain, name, "M1", moved_bbox);
  resize["new_points"] = {{1100, 1200}, {2500, 1200}};
  if (pdn) {
    resize["new_width"] = 160;
  }
  auto resized_bbox = pdn ? Json{1100, 1120, 2500, 1280} : Json{1050, 1150, 2550, 1250};
  auto status = target("set_status", domain, name, "M1", resized_bbox);
  status["status"] = "cover";
  auto changed = apply(f.design, {move, resize, status});
  require(changed.at("summary").at("wires_moved") == 1 && changed.at("summary").at("wires_resized") == 1
              && changed.at("summary").at("status_changed") == 1,
          changed.dump());

  Json via = {{"op", "add_via"}, {"domain", domain}, {"net", name}, {"at", {4000, 4000}}, {"via_master", "VIA12"}};
  auto added_via = apply(f.design, {via});
  diagnostic(added_via, "floating_via", true);
  auto move_via = target("move_via", domain, name, "V1", {3980, 3980, 4020, 4020});
  move_via["at"] = {4500, 4500};
  auto moved_via = apply(f.design, {move_via});
  require(moved_via.at("summary").at("vias_moved") == 1, moved_via.dump());
  const auto inspection = Json::parse(ecc::geometry::layout_edit_inspect(f.design));
  require(inspection.at("dbu_per_micron") == 1000 && inspection.at("manufacture_grid") == 10 && inspection.at("layers").size() == 3
              && inspection.at("vias").at(0).at("name") == "VIA12",
          inspection.dump());
  const auto& net_info = inspection.at(pdn ? "pdn_nets" : "signal_nets").at(0);
  require(net_info.at("name") == name && net_info.at("wire_count") == 1 && net_info.at("via_count") == 1, inspection.dump());
  roundTrip(f, domain, name);
  auto removed = apply(f.design, {target("remove_wire", domain, name, "M1", resized_bbox),
                                  target("remove_via", domain, name, "V1", {4480, 4480, 4520, 4520})});
  require(removed.at("summary").at("wires_removed") == 1 && removed.at("summary").at("vias_removed") == 1, removed.dump());
  auto missing = apply(f.design, {status}, false, "dbu", false);
  diagnostic(missing, "target_not_found");
}

void testPinViaContact()
{
  LayoutFixture f;
  auto* net = f.design.createOrFindNet("io");
  auto* pin = f.design.createOrFindIoPin("io_port");
  require(f.design.connectPinToNet(pin, net), "connect IO terminal");
  auto* port = new IdbLayerShape();
  port->set_layer(f.layout.get_layers()->find_layer("M1"));
  port->add_rect(900, 900, 1100, 1100);
  pin->get_port_box_list().push_back(port);
  Json via = {{"op", "add_via"}, {"domain", "net"}, {"net", "io"}, {"at", {1000, 1000}}, {"via_master", "VIA12"}};
  const auto result = apply(f.design, {via}, true);
  diagnostic(result, "floating_via", true);
  for (const auto& entry : result.at("diagnostics")) {
    require(entry.at("code") == "floating_via" && entry.at("layer") == "M2", "M1 pin metal contacts via: " + entry.dump());
  }
  via["net"] = "other";
  const auto crossing = apply(f.design, {via}, true);
  diagnostic(crossing, "local_short", true);
  for (const auto& entry : crossing.at("diagnostics")) {
    if (entry.at("code") == "local_short") {
      require(entry.at("layer") == "M1" && entry.at("other_net") == "io", "IO terminal short: " + entry.dump());
    }
  }
}

void generatedViaRoundTrip()
{
  LayoutFixture f;
  auto* layers = f.layout.get_layers();
  auto* rule = f.layout.get_via_rule_list()->add_via_rule_generate("GEN12");
  rule->set_layer_bottom(dynamic_cast<IdbLayerRouting*>(layers->find_layer("M1")));
  rule->set_layer_top(dynamic_cast<IdbLayerRouting*>(layers->find_layer("M2")));
  rule->set_layer_cut(dynamic_cast<IdbLayerCut*>(layers->find_layer("V1")));
  rule->set_cut_rect(-20, -20, 20, 20);
  rule->set_spacing(80, 80);
  for (auto* enc : {rule->get_enclosure_bottom(), rule->get_enclosure_top()}) {
    enc->set_overhang_1(10);
    enc->set_overhang_2(10);
  }
  Json op = {{"op", "add_via"},    {"domain", "net"},  {"net", "a"}, {"at", {1000, 1000}},
             {"from_layer", "M1"}, {"to_layer", "M2"}, {"rows", 2},  {"cols", 3}};
  apply(f.design, {op}, true);
  require(f.design.get_via_list()->get_num_via() == 0, "dry-run registered a master");
  auto bad = wire("net", "bad", 1200);
  bad["width"] = 200;
  apply(f.design, {op, bad}, false, "dbu", false);
  require(f.design.get_via_list()->get_num_via() == 0, "failed patch registered a master");
  apply(f.design, {op});
  op["domain"] = "pdn";
  op["net"] = "VDD";
  op["at"] = {2000, 2000};
  apply(f.design, {op});
  require(f.design.get_via_list()->get_num_via() == 1, "generated masters must be reused");
  require(DefWrite(&f.service, DefWriteType::kChip).writeDb(f.path.c_str()), "generated via DEF write failed");
  IdbDefService restored(&f.layout);
  require(DefRead(&restored).createDb(f.path.c_str()), "generated via DEF read failed");
  auto* master = restored.get_design()->get_via_list()->find_via("GEN12_2x3");
  require(master && master->get_instance()->get_cut_layer_shape()->get_rect_list().size() == 6, "six cuts in restored master");
  auto* net = restored.get_design()->get_net_list()->find_net("a");
  auto* pdn = restored.get_design()->get_special_net_list()->find_net("VDD");
  require(net && net->get_via_num() == 1 && pdn && pdn->get_via_num() == 1, "regular and special generated via instances");
}

void testLiveShapeIdentity()
{
  LayoutFixture f;
  apply(f.design, {wire("net", "sig", 1000)});
  auto* net = f.design.get_net_list()->find_net("sig");
  ecc::geometry::GeometryStore store;
  ecc::geometry::GeometryBuilder builder;
  builder.rebuild_from_design(f.design, f.layout, store);
  auto id = store.query_owner_name("sig").at(0);
  Json patch = {{"schema_version", 1}, {"ops", {{{"op", "remove_wire"}, {"domain", "net"}, {"target", {{"shape_id", id}}}}}}};
  auto trial = [&]() { return Json::parse(ecc::geometry::layout_edit_apply(f.design, patch.dump(), true, true, &store)); };
  require(trial().at("ok").get<bool>(), "live shape id resolved");
  auto* segment = net->get_wire_list()->find_wire(0)->get_segment_list().at(0);
  segment->get_point_second()->set_xy(3000, 1000);
  diagnostic(trial(), "target_not_found");
  require(builder.sync_net(f.design, *net, store).ok, "updated session geometry");
  require(trial().at("ok").get<bool>(), "live shape id survived sync");
  require(store.delete_shape(id), "delete test shape from live session");
  diagnostic(trial(), "target_not_found");
}

void testCompoundPath()
{
  LayoutFixture f;
  auto* net = f.design.createOrFindNet("compound", IdbConnectType::kSignal);
  auto* original = net->get_wire_list()->add_wire();
  original->set_wire_state(IdbWiringStatement::kCover);
  auto* path = original->add_segment();
  path->set_layer(f.layout.get_layers()->find_layer("M1"));
  path->add_flush_point(1000, 1000, 0);
  path->add_point(2000, 1000);
  auto* via = path->copy_via(f.layout.get_via_list()->find_via("VIA12"));
  via->set_coordinate(2000, 1000);
  path->set_is_via(true);

  apply(f.design, {target("remove_via", "net", "compound", "V1", {1980, 980, 2020, 1020})});
  require(net->get_wire_list()->get_num() == 1 && net->get_via_num() == 0, "compound via removal");
  auto* surviving = net->get_wire_list()->find_wire(0);
  auto* metal = surviving->get_segment_list().at(0);
  require(surviving->get_wire_statement() == IdbWiringStatement::kCover && metal->is_wire() && !metal->is_via(),
          "compound metal and cover status survived");
  require(metal->get_wire_rect().get_low_x() == 1000 && metal->get_wire_rect().get_high_x() == 2050,
          "compound segment endpoint extension survived");
}

void testCoordinatesAndSelection()
{
  LayoutFixture f;
  auto first = wire("pdn", "VDD", 1000);
  first["points"] = {{1001, 1003}, {2001, 1003}};
  Json patch = {{"schema_version", 1}, {"dbu_per_micron", 2000}, {"ops", {first}}};
  auto run = [&](bool snap) { return Json::parse(ecc::geometry::layout_edit_apply(f.design, patch.dump(), false, snap)); };
  diagnostic(run(false), "dbu_mismatch");
  require(f.design.get_special_net_list()->find_net("VDD") == nullptr, "DBU mismatch created a net");
  patch["dbu_per_micron"] = 1000;
  auto added = run(false);
  require(added.at("results")[0].at("created_bboxes")[0] == Json{1001, 953, 2001, 1053}, "unsnapped wire");
  auto resize = target("resize_wire", "pdn", "VDD", "M1", {1002, 954, 2002, 1054});
  resize["new_bbox"] = {1010, 900, 2500, 1100};
  auto resized = apply(f.design, {resize});
  require(resized.at("results")[0].at("created_bboxes")[0] == resize.at("new_bbox"), "semantic tolerance and bbox resize");

  first["width"] = 50;
  diagnostic(apply(f.design, {first}, false, "dbu", false), "width_below_minimum");
  first.erase("width");
  apply(f.design, {first});
  Json ambiguous = {{"op", "remove_wire"}, {"domain", "pdn"}, {"target", {{"net", "VDD"}, {"layer", "M1"}}}};
  diagnostic(apply(f.design, {ambiguous}, false, "dbu", false), "target_ambiguous");
  require(f.design.get_special_net_list()->find_net("VDD")->get_segment_num() == 2, "ambiguous selector removed a segment");
}

void testAtomicValidationAndSpacing()
{
  LayoutFixture f;
  auto first = wire("net", "data", 1000);
  auto invalid = wire("net", "invalid", 3000);
  invalid["width"] = 120;
  auto rejected = apply(f.design, {first, invalid}, false, "dbu", false);
  diagnostic(rejected, "regular_wire_custom_width_unsupported");
  require(!f.design.get_net_list()->find_net("data") && !f.design.get_net_list()->find_net("invalid"), "partial patch mutated design");
  first["points"] = {{1000, 1000}, {2000, 1000}, {2000, 2000}};
  apply(f.design, {first});
  auto* signal = f.design.get_net_list()->find_net("data");
  size_t segment_count = 0;
  for (auto* wire : signal->get_wire_list()->get_wire_list()) {
    for (auto* segment : wire->get_segment_list()) {
      require(segment->get_point_list().size() == 2, "polyline split");
      ++segment_count;
    }
  }
  require(segment_count == 2, "polyline segment count");
  ecc::geometry::GeometryStore store;
  ecc::geometry::GeometryBuilder{}.rebuild_from_design(f.design, f.layout, store);
  auto shape_ids = store.query_owner_name("data");
  require(shape_ids.size() == 2, "snapshot has both polyline segments");
  Json remove = {{"op", "remove_wire"}, {"domain", "net"}, {"target", {{"shape_id", shape_ids.at(0)}}}};
  apply(f.design, {remove, invalid}, false, "dbu", false);
  require(signal->get_segment_wire_num() == 2, "rolled-back shape-id deletion");
  apply(f.design, {remove}, true);
  require(signal->get_segment_wire_num() == 2, "dry run deleted a shape");
  diagnostic(apply(f.design, {wire("pdn", "VDD", 1000)}), "local_short", true);
  diagnostic(apply(f.design, {wire("net", "near", 1150)}), "local_spacing", true);
  auto diagonal = wire("pdn", "invalid", 5000);
  diagonal["points"] = {{5000, 5000}, {6000, 6000}};
  apply(f.design, {diagonal}, false, "dbu", false);
  require(!f.design.get_special_net_list()->find_net("invalid"), "rejected diagonal net exists");
}

}  // namespace

int main()
{
  try {
    editLifecycle("pdn");
    editLifecycle("net");
    testCoordinatesAndSelection();
    testAtomicValidationAndSpacing();
    testCompoundPath();
    testLiveShapeIdentity();
    generatedViaRoundTrip();
    testPinViaContact();
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
  return 0;
}
