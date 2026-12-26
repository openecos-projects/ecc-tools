#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>

#include "GeometryBuilder.h"
#include "GeometrySnapshotExporter.h"
#include "GeometrySnapshotReader.h"
#include "GeometrySnapshotV2.h"
#include "GeometryTransform.h"
#include "IdbCellMaster.h"
#include "IdbInstance.h"
#include "IdbViaMaster.h"
#include "NetWireEditAdapter.h"
#include "def_read.h"
#include "def_write.h"
#include "json.hpp"
#include "layout_edit/LayoutWireEditEngine.h"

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

  explicit LayoutFixture(const std::string& def_sections = {}, bool asymmetric_via = false)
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
      const int half = name == "V1" ? 20 : 40;
      const int dx = asymmetric_via && name == "M1" ? 100 : half;
      const int dy = asymmetric_via && name == "M2" ? 80 : half;
      fixed->add_rect(-dx, -dy, dx, dy);
    }
    master->set_cut_rect(-20, -20, 20, 20);
    master->set_cut_row_col(1, 1);
    master->set_via_shape();
    std::ofstream(path) << "VERSION 5.8 ;\nDESIGN edit_test ;\nUNITS DISTANCE MICRONS 1000 ;\n"
                           "DIEAREA ( 0 0 ) ( 20000 20000 ) ;\n"
                        << def_sections << "END DESIGN\n";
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
  auto trial = [&]() { return Json::parse(ecc::geometry::layout_edit_apply(f.design, patch.dump(), true, true, &store, 1)); };
  require(trial().at("ok").get<bool>(), "live shape id resolved");
  auto* segment = net->get_wire_list()->find_wire(0)->get_segment_list().at(0);
  segment->get_point_second()->set_xy(3000, 1000);
  diagnostic(trial(), "target_not_found");
  require(builder.sync_net(f.design, *net, store).ok, "updated session geometry");
  require(trial().at("ok").get<bool>(), "live shape id survived sync");
  require(store.delete_shape(id), "delete test shape from live session");
  diagnostic(trial(), "target_not_found");
}

ecc::geometry::SnapshotReadResult snapshot(LayoutFixture& f, int version, ecc::geometry::GeometryStore& store)
{
  using namespace ecc::geometry;
  const auto dir = f.path.string() + ".snapshot";
  std::filesystem::remove_all(dir);
  const auto written
      = version == 2 ? export_geometry_snapshot_v2(f.design, f.layout, dir) : export_geometry_snapshot(f.design, f.layout, dir);
  require(written.ok, "geometry export failed");
  auto loaded = GeometrySnapshotReader{}.read({written.manifest_path}, store);
  std::filesystem::remove_all(dir);
  require(loaded.ok && loaded.schema_version == static_cast<uint32_t>(version), "geometry read failed");
  return loaded;
}

void testVersionedShapeIdentity(int version)
{
  using namespace ecc::geometry;
  IdbCellMaster cell;
  cell.set_name("unit");
  cell.set_width(100);
  cell.set_height(200);
  LayoutFixture f;
  auto* instance = f.design.get_instance_list()->add_instance("u0");
  instance->set_cell_master(&cell);
  instance->set_status_placed();
  instance->set_coodinate(7000, 8000);
  Json via = {{"op", "add_via"}, {"domain", "net"}, {"net", "sig"}, {"at", {3000, 4000}}, {"via_master", "VIA12"}};
  auto second = via;
  second["at"] = {5000, 4000};
  apply(f.design, {wire("net", "sig", 1000), wire("net", "sig", 2000), via, second});

  // Both IDs exist in BOTH snapshots on the SAME net, but refer to different physical objects.
  GeometryStore v1, v2;
  snapshot(f, 1, v1);
  const auto data = snapshot(f, 2, v2);
  require(data.instances.size() == 1 && data.via_instances.size() == 2, "v2 instance/via tables");
  require(data.wires.size() == 2, "v2 compact wires");
  const auto wire_id = data.wire_base_shape_id + 1;
  const auto via_id = data.via_base_shape_id + 1;
  require(data.wires.at(1).path0 == 1 && v1.owner_of(wire_id).type == OwnerType::kNetWireSegment && v1.owner_of(wire_id).path0 == 0,
          "wire ID collision fixture");
  require(data.via_instances.at(1).path0 == 3 && v1.owner_of(via_id).type == OwnerType::kVia && v1.owner_of(via_id).path0 == 2,
          "via ID collision fixture");
  Json move_wire = {{"op", "move_wire"}, {"domain", "net"}, {"target", {{"net", "sig"}, {"shape_id", wire_id}}}, {"dx", 0}, {"dy", 300}};
  Json move_via = {{"op", "move_via"}, {"domain", "net"}, {"target", {{"net", "sig"}, {"shape_id", via_id}}}, {"dx", 500}, {"dy", 0}};
  Json patch = {{"schema_version", 1}, {"ops", {move_wire, move_via}}};
  const auto input = patch.dump();
  diagnostic(Json::parse(layout_edit_apply(f.design, input, true, true, 3)), "invalid_geometry_schema_version");
  diagnostic(Json::parse(layout_edit_apply(f.design, input, true, true, &v1, 2)), "live_store_requires_geometry_v1");
  patch["ops"][0]["target"]["shape_id"] = data.instances.front().shape_id;
  diagnostic(Json::parse(layout_edit_apply(f.design, patch.dump(), true, true, 2)), "target_not_found");
  const auto result = Json::parse(version == 2 ? layout_edit_apply(f.design, input) : layout_edit_apply(f.design, input, false, true, 1));
  require(result.at("ok") == true && result.at("summary").at("wires_moved") == 1 && result.at("summary").at("vias_moved") == 1,
          result.dump());
  std::multiset<int> ys, xs;
  for (auto* wire : f.design.get_net_list()->find_net("sig")->get_wire_list()->get_wire_list()) {
    for (auto* seg : wire->get_segment_list()) {
      if (seg->is_wire())
        ys.insert(seg->get_point_start()->get_y());
      for (auto* placement : seg->get_via_list())
        xs.insert(placement->get_coordinate()->get_x());
    }
  }
  require(ys == (version == 1 ? std::multiset<int>{1300, 2000} : std::multiset<int>{1000, 2300}), "moved wrong wire on sig");
  require(xs == (version == 1 ? std::multiset<int>{3500, 5000} : std::multiset<int>{3000, 5500}), "moved wrong via on sig");
}

void testV2RoutingIdentity()
{
  using namespace ecc::geometry;
  IdbCellMaster cell;
  cell.set_name("unit");
  cell.set_width(100);
  cell.set_height(200);
  cell.add_term("P")->set_direction(IdbConnectDirection::kInput);
  LayoutFixture f;
  auto* instance = f.design.get_instance_list()->add_instance("u0");
  instance->set_cell_master(&cell);
  instance->set_status_placed();
  instance->set_coodinate(7000, 8000);
  instance->set_halo();
  Json via = {{"op", "add_via"}, {"domain", "net"}, {"net", "sig"}, {"at", {3000, 4000}}, {"via_master", "VIA12"}};
  apply(f.design, {wire("net", "sig", 1000), wire("net", "sig", 2000), via});
  auto* net = f.design.get_net_list()->find_net("sig");
  auto* first = net->get_wire_list()->find_wire(0)->get_segment_list().at(0);
  first->set_mask(256);  // A flat exception must remain selectable alongside compact metal.
  for (auto* pin : {f.design.createOrFindIoPin("io"), instance->get_pin("P")}) {
    auto* pin_via = f.layout.get_via_list()->find_via("VIA12")->clone();
    pin_via->set_coordinate(9000, 9000);
    pin->get_via_list().push_back(pin_via);
  }

  GeometryStore store;
  const auto data = snapshot(f, 2, store);
  const auto flat = store.query_owner_name("sig");
  require(flat.size() == 1 && store.owner_of(flat.front()).mask == 256, "flat fallback lost mask");
  require(data.wires.size() == 1 && data.wires.front().path0 == 1 && data.wire_base_shape_id == data.shape_count + 1, "compact wire ID");
  require(data.via_instances.size() == 3 && data.via_base_shape_id == data.wire_base_shape_id + 1, "compact via IDs");
  const auto& placed = data.instances.at(0);
  require(placed.has_halo && placed.shape_id == data.via_base_shape_id + 3 && store.next_shape_id() == placed.shape_id + 2, "halo IDs");
  Json metal = {
      {"op", "move_wire"}, {"domain", "net"}, {"target", {{"net", "sig"}, {"shape_id", data.wire_base_shape_id}}}, {"dx", 0}, {"dy", 300}};
  Json cut
      = {{"op", "move_via"}, {"domain", "net"}, {"target", {{"net", "sig"}, {"shape_id", data.via_base_shape_id}}}, {"dx", 500}, {"dy", 0}};
  const auto run = [&](Json op, const GeometryStore* live = nullptr) {
    const Json patch = {{"schema_version", 1}, {"ops", {op}}};
    return Json::parse(layout_edit_apply(f.design, patch.dump(), true, true, live));
  };
  require(run(metal).at("ok") && run(cut).at("ok"), "v2 routing IDs rejected");
  diagnostic(run(metal, &store), "live_store_requires_geometry_v1");
  metal["target"]["shape_id"] = flat.front();
  require(run(metal).at("ok"), "flat exception ID rejected");
  // A unique matching via on the same net must not be used as a fallback for any other ID.
  for (ShapeId id : {ShapeId{0}, ShapeId{UINT64_MAX}, placed.shape_id, placed.shape_id + placed.halo_shape_id_off,
                     data.via_base_shape_id + 1, data.via_base_shape_id + 2}) {
    cut["target"]["shape_id"] = id;
    diagnostic(run(cut), "target_not_found");
  }
}

void testAsymmetricViaWorldBBox()
{
  using namespace ecc::geometry;
  LayoutFixture f("SPECIALNETS 1 ;\n- VDD + USE POWER + ROUTED M1 100 ( 1000 1000 ) VIA12 W DO 2 BY 1 STEP 1000 0 ;\nEND SPECIALNETS\n",
                  true);
  GeometryStore store;
  auto run = [&](Json op) {
    const Json patch = {{"schema_version", 1}, {"ops", {op}}};
    return Json::parse(layout_edit_apply(f.design, patch.dump()));
  };
  auto bbox = [](const SnapshotReadResult& data, size_t index) {
    const auto& via = data.via_instances.at(index);
    const auto b = transform_via_rect(data.via_geometries.at(via.via_master_id).local_bbox, via.x, via.y, via.orient);
    return Json{b.lx, b.ly, b.hx, b.hy};
  };
  const auto before = snapshot(f, 2, store);
  require(before.via_instances.size() == 2 && bbox(before, 0) == Json{920, 900, 1080, 1100}, "rotated M1/M2 union bbox");
  auto move = target("move_via", "pdn", "VDD", "V1", bbox(before, 1));
  move["target"]["shape_id"] = before.via_base_shape_id;
  move["at"] = {3000, 1000};
  // The other placement's bbox must not override an ID hit on the same net.
  diagnostic(run(move), "target_not_found");
  move["target"]["bbox"] = bbox(before, 0);
  const auto moved = run(move);
  require(moved.at("ok") == true && moved.at("summary").at("vias_moved") == 1, moved.dump());

  const auto after = snapshot(f, 2, store);
  require(after.via_instances.size() == 2, "move lost a via");
  const size_t index = after.via_instances.front().x == 3000 ? 0 : 1;
  require(bbox(after, index) == Json{2920, 900, 3080, 1100}, "moved via world bbox");
  auto remove = target("remove_via", "pdn", "VDD", "M1", bbox(after, index));
  remove["target"]["shape_id"] = after.via_base_shape_id + index;
  const auto removed = run(remove);
  require(removed.at("ok") == true && removed.at("summary").at("vias_removed") == 1, removed.dump());
  const auto remaining = snapshot(f, 2, store);
  require(remaining.via_instances.size() == 1 && bbox(remaining, 0) == bbox(before, 1), "edited the wrong via");
}

void testSpecialViaArray(int version, unsigned index, bool remove, bool mixed = false)
{
  using namespace ecc::geometry;
  const std::string name = mixed ? "clk" : "VDD";
  LayoutFixture f("SPECIALNETS 1 ;\n- " + name + (mixed ? " + USE CLOCK" : " + USE POWER")
                  + "\n  + ROUTED M1 100 ( 500 1000 ) MASK 2 ( 1000 1000 ) MASK 321 VIA12 W DO 3 BY 2 STEP 200 300 ;\nEND SPECIALNETS\n");
  auto wires = [&](IdbDesign& design) {
    if (mixed) {
      auto* net = design.get_net_list()->find_net(name);
      require(net && net->get_wire_list()->get_wire_list().empty(), "special path must stay on signal net");
      return net->get_special_wire_list();
    }
    auto* supply = design.get_special_net_list()->find_net(name);
    require(supply && supply->get_connect_type() == IdbConnectType::kPower, "missing VDD");
    return supply->get_wire_list();
  };
  auto* source = wires(f.design)->find_wire(0)->get_segment(0);
  require(source->get_via_list().size() == 6, "DEF array did not expand to six placements");
  if (index == 0) {
    // A locally constructed anchor may own the only copy of the master.
    auto* anchor = source->get_via();
    auto* master = anchor->peek_instance()->clone();
    master->set_via_shape();
    anchor->set_instance(master);
    require(source->set_via_array({3, 2, 200, 300}), "private master array");
  }
  GeometryStore store;
  const auto data = snapshot(f, version, store);
  ShapeId id = 0;
  if (version == 2) {
    const auto& metal = data.wires.at(0);
    require(metal.is_special == !mixed && metal.path0 == (mixed ? kSpecialWirePathBit : 0) && metal.mask == 2, "wire domain or mask");
    require(data.via_instances.size() == 6, "must allocate one ID per placement");
    const auto& placement = data.via_instances.at(index);
    require(placement.path0 == (mixed ? kSpecialWirePathBit : 0) && placement.path1 == 0 && placement.path2 == index, "array path");
    id = data.via_base_shape_id + index;
  } else {
    for (const auto& r : store.records()) {
      const auto& o = store.owners()[r.owner_index];
      if (o.type == OwnerType::kVia && o.path2 == index && (o.path3 >> 30U) == 1)
        id = r.id;  // v1: select the cut instead of the bottom enclosure.
    }
  }
  require(id != 0, "missing array shape ID");
  Json op = {{"op", remove ? "remove_via" : "move_via"}, {"domain", mixed ? "net" : "pdn"}, {"target", {{"shape_id", id}}}};
  if (!remove)
    op["at"] = {2400, 2700};
  const Json patch = {{"schema_version", 1}, {"ops", {op}}};
  auto run = [&](bool dry) { return Json::parse(layout_edit_apply(f.design, patch.dump(), dry, true, nullptr, version)); };
  const auto dry = run(true);
  require(dry.at("ok") == true && source->get_via_array() == IdbViaArray{3, 2, 200, 300}, "dry run changed array: " + dry.dump());
  const auto result = run(false);
  require(result.at("ok") == true && result.at("summary").at(remove ? "vias_removed" : "vias_moved") == 1, result.dump());

  using Point = std::pair<int, int>;
  const Point moved{2400, 2700};
  std::multiset<Point> expected;
  for (unsigned i = 0; i < 6; ++i) {
    if (i != index)
      expected.emplace(1000 + 200 * (i % 3), 1000 + 300 * (i / 3));
  }
  if (!remove)
    expected.insert(moved);
  auto verify = [&](IdbDesign& design) {
    std::multiset<Point> actual;
    int legs = 0;
    for (auto* wire : wires(design)->get_wire_list()) {
      for (auto* seg : wire->get_segment_list()) {
        if (seg->is_wire()) {
          ++legs;
          require(seg->get_mask() == 2 && seg->get_point_start()->get_x() == 500 && seg->get_point_second()->get_x() == 1000,
                  "array edit changed compound metal");
        }
        for (auto* via : seg->get_via_list()) {
          const Point p{via->get_coordinate()->get_x(), via->get_coordinate()->get_y()};
          actual.insert(p);
          require(via->peek_instance() && via->peek_instance()->get_cut_layer_shape()->get_rect_list().size() == 1, "via master lost");
          require(via->get_name() == "VIA12" && via->get_orient() == IdbOrient::kW_R90 && via->get_mask() == IdbViaMask{3, 2, 1},
                  "via attributes lost");
          require(wire->get_wire_state() == (p == moved ? IdbWiringStatement::kFixed : IdbWiringStatement::kRouted), "via status lost");
        }
      }
    }
    require(legs == 1 && actual == expected, "array edit lost, duplicated or moved a sibling");
  };
  verify(f.design);
  require(DefWrite(&f.service, DefWriteType::kChip).writeDb(f.path.c_str()), "array DEF write failed");
  IdbDefService restored(&f.layout);
  require(DefRead(&restored).createDb(f.path.c_str()), "array DEF read failed");
  verify(*restored.get_design());
}

void testViaArrayReload()
{
  using namespace ecc::geometry;
  LayoutFixture f(
      "SPECIALNETS 1 ;\n- VDD + USE POWER + ROUTED M1 100 ( 1000 1000 ) VIA12 DO 3 BY 2 STEP 200 300\n"
      "  + VIA VIA12 N ( 4000 5000 ) ;\nEND SPECIALNETS\n");
  apply(f.design, {target("remove_via", "pdn", "VDD", "V1", {1180, 980, 1220, 1020})});
  GeometryStore store;
  const auto data = snapshot(f, 2, store);
  ShapeId id = 0;
  for (size_t i = 0; i < data.via_instances.size(); ++i) {
    const auto& via = data.via_instances[i];
    if (via.x == 4000 && via.y == 5000)
      id = data.via_base_shape_id + i;
  }
  require(id && data.via_instances.size() == 6, "missing standalone via after array split");
  require(DefWrite(&f.service, DefWriteType::kChip).writeDb(f.path.c_str()), "split DEF write failed");
  IdbDefService restored(&f.layout);
  require(DefRead(&restored).createDb(f.path.c_str()), "split DEF read failed");
  auto& design = *restored.get_design();
  Json op = {{"op", "remove_via"}, {"domain", "pdn"}, {"target", {{"net", "VDD"}, {"shape_id", id}}}};
  Json patch = {{"schema_version", 1}, {"ops", {op}}};
  const auto result = Json::parse(layout_edit_apply(design, patch.dump(), false, true, 2));
  require(result.at("ok") == true && result.at("summary").at("vias_removed") == 1, result.dump());
  std::multiset<std::pair<int, int>> remaining;
  for (auto* wire : design.get_special_net_list()->find_net("VDD")->get_wire_list()->get_wire_list())
    for (auto* seg : wire->get_segment_list())
      for (auto* via : seg->get_via_list())
        remaining.emplace(via->get_coordinate()->get_x(), via->get_coordinate()->get_y());
  require(remaining == decltype(remaining){{1000, 1000}, {1400, 1000}, {1000, 1300}, {1200, 1300}, {1400, 1300}},
          "snapshot ID removed an array sibling instead of standalone VIA");
}

void testMixedSpecialEdges()
{
  using namespace ecc::geometry;
  LayoutFixture f(
      "SPECIALNETS 1 ;\n- VDD + USE POWER + ROUTED M1 100 ( 500 500 ) ( 1000 1000 ) ( 2000 * ) ( * 3000 ) ;\n"
      "END SPECIALNETS\n");
  GeometryStore store;
  const auto data = snapshot(f, 2, store);
  require(data.wires.size() == 2 && data.wires[1].path2 == 1 && data.wires[1].rect.hy == 3000, "vertical edge ID");
  auto op = target("remove_wire", "pdn", "VDD", "M1", {1000, 950, 2000, 1050});
  op["target"]["shape_id"] = data.wire_base_shape_id + 1;
  diagnostic(apply(f.design, {op}, true, "dbu", false), "target_not_found");
  op["target"].erase("bbox");
  apply(f.design, {op});
  const auto after = snapshot(f, 2, store);
  require(after.wires.size() == 1, "expected one orthogonal edge");
  const auto& b = after.wires.front().rect;
  require(b.lx == 1000 && b.ly == 950 && b.hx == 2000 && b.hy == 1050, "horizontal edge changed");
}

void testCompoundTaperRule()
{
  LayoutFixture f(
      "NONDEFAULTRULES 2 ;\n- WIDE + LAYER M1 WIDTH 300 WIREEXT 200 ;\n"
      "- BRANCH + LAYER M1 WIDTH 180 WIREEXT 130 ;\nEND NONDEFAULTRULES\n"
      "NETS 1 ;\n- sig + NONDEFAULTRULE WIDE + ROUTED M1 TAPERRULE BRANCH ( 1000 1000 ) ( 2000 * ) VIA12 ;\nEND NETS\n");
  auto verify = [](IdbDesign& design, unsigned vias) {
    auto* net = design.get_net_list()->find_net("sig");
    require(net && net->get_via_num() == vias && net->get_segment_wire_num() == 1, "compound path counts");
    auto* metal = net->get_wire_list()->find_wire(0)->get_segment_list().at(0);
    const auto r = metal->get_wire_rect();
    require(metal->get_taper_rule_name() == "BRANCH" && r.get_low_x() == 870 && r.get_high_x() == 2130 && r.get_low_y() == 910
                && r.get_high_y() == 1090,
            "TAPERRULE width or WIREEXT changed");
  };
  verify(f.design, 1);
  apply(f.design, {target("remove_via", "net", "sig", "V1", {1980, 980, 2020, 1020})});
  verify(f.design, 0);
  require(DefWrite(&f.service, DefWriteType::kChip).writeDb(f.path.c_str()), "TAPERRULE DEF write failed");
  IdbDefService restored(&f.layout);
  require(DefRead(&restored).createDb(f.path.c_str()), "TAPERRULE DEF read failed");
  verify(*restored.get_design(), 0);
}

void testCompoundPath()
{
  LayoutFixture f;
  auto* net = f.design.createOrFindNet("compound", IdbConnectType::kSignal);
  auto* original = net->get_wire_list()->add_wire();
  original->set_wire_state(IdbWiringStatement::kCover);
  auto* path = original->add_segment();
  path->set_layer(f.layout.get_layers()->find_layer("M1"));
  path->set_taper();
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
  require(metal->is_taper() && metal->get_wire_rect().get_low_x() == 1000 && metal->get_wire_rect().get_high_x() == 2050,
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
  const auto data = snapshot(f, 2, store);
  require(data.wires.size() == 2, "snapshot has both polyline segments");
  Json remove = {{"op", "remove_wire"}, {"domain", "net"}, {"target", {{"shape_id", data.wire_base_shape_id}}}};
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
    testViaArrayReload();
    testMixedSpecialEdges();
    testCompoundTaperRule();
    testCompoundPath();
    testLiveShapeIdentity();
    testVersionedShapeIdentity(1);
    testVersionedShapeIdentity(2);
    testV2RoutingIdentity();
    testAsymmetricViaWorldBBox();
    testSpecialViaArray(2, 4, false);
    testSpecialViaArray(2, 2, true);
    testSpecialViaArray(2, 5, false, true);
    testSpecialViaArray(1, 0, true);
    generatedViaRoundTrip();
    testPinViaContact();
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
  return 0;
}
