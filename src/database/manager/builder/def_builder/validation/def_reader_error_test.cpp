// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2. This file is a regression test.
// ***************************************************************************************

#include "def_read.h"
#include "def_write.h"
#include "header.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>
#include <zlib.h>

namespace {

void require(bool condition, const std::string& message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}

const std::string kMissingMasterDef = "VERSION 5.8 ;\n"
                                      "DESIGN def_reader_error_test ;\n"
                                      "UNITS DISTANCE MICRONS 1000 ;\n"
                                      "COMPONENTS 1 ;\n"
                                      "- missing_instance MISSING_MASTER ;\n"
                                      "END COMPONENTS\n"
                                      "END DESIGN\n";

void requireMissingMasterFailure(const std::filesystem::path& def_path)
{
  idb::IdbLayout layout;
  idb::IdbDefService service(&layout);
  idb::DefRead reader(&service);
  const bool parsed = reader.createDb(def_path.c_str());

  require(!parsed, "DEF reader must fail when a component master is missing");
  const auto* error = reader.get_last_error();
  require(error != nullptr, "DEF reader failure must provide structured error data");
  require(error->file_path == def_path.string(), "error report must identify the input file");
  require(error->line_number > 0, "error report must identify the source line");
  require(error->stage == "component", "error report must identify the failing callback");
  require(error->status == kDbFail, "error report must preserve the callback failure status");
  require(!error->message.empty(), "error report must include a failure message");
}

void testComponentFailureIsReported()
{
  const auto def_path = std::filesystem::temp_directory_path() / "def_reader_error_test.def";
  {
    std::ofstream def_file(def_path);
    def_file << kMissingMasterDef;
  }

  requireMissingMasterFailure(def_path);
  std::filesystem::remove(def_path);
}

void writeGzip(const std::filesystem::path& def_path, const std::string& contents)
{
  gzFile def_file = gzopen(def_path.c_str(), "wb");
  require(def_file != nullptr, "failed to create gzip DEF input");
  const int written = gzwrite(def_file, contents.data(), contents.size());
  require(gzclose(def_file) == Z_OK, "failed to close gzip DEF input");
  require(written == static_cast<int>(contents.size()), "failed to write gzip DEF input");
}

void testGzipComponentFailureIsReported()
{
  const auto def_path = std::filesystem::temp_directory_path() / "def_reader_error_test.def.gz";
  writeGzip(def_path, kMissingMasterDef);
  requireMissingMasterFailure(def_path);
  std::filesystem::remove(def_path);
}

void testGroupMembersPopulateExactEscapedAndWildcardInstances()
{
  const auto def_path = std::filesystem::temp_directory_path() / "def_group_members_test.def";
  {
    std::ofstream def_file(def_path);
    def_file << "VERSION 5.8 ;\n"
                "DESIGN def_group_members_test ;\n"
                "UNITS DISTANCE MICRONS 1000 ;\n"
                "DIEAREA ( 0 0 ) ( 2000 2000 ) ;\n"
                "REGIONS 1 ;\n"
                "- R ( 100 100 ) ( 900 900 ) + TYPE FENCE ;\n"
                "END REGIONS\n"
                "COMPONENTS 4 ;\n"
                "- U_MUX BUF + PLACED ( 200 200 ) N ;\n"
                "- blk/u0 BUF + PLACED ( 400 200 ) N ;\n"
                "- blk\\/u\\[1\\] BUF + PLACED ( 600 200 ) N ;\n"
                "- other BUF + PLACED ( 1200 1200 ) N ;\n"
                "END COMPONENTS\n"
                "GROUPS 2 ;\n"
                "- g U_MUX U_MUX blk\\/u\\[1\\] + REGION R ;\n"
                "- g_wild blk/* + REGION R ;\n"
                "END GROUPS\n"
                "END DESIGN\n";
  }

  idb::IdbLayout layout;
  auto* master = layout.get_cell_master_list()->set_cell_master("BUF");
  master->set_type(idb::CellMasterType::kCore);
  master->set_width(100);
  master->set_height(100);
  idb::IdbDefService service(&layout);
  idb::DefRead reader(&service);
  const bool parsed = reader.createFloorplanDb(def_path.c_str());
  std::filesystem::remove(def_path);
  require(parsed, "DEF reader must parse GROUPS members and REGION references");

  auto* design = service.get_design();
  require(design != nullptr && design->get_group_list() != nullptr, "design group list missing");
  const auto& groups = design->get_group_list()->get_group_list();
  require(groups.size() == 2U, "expected two parsed DEF groups");

  auto* u_mux = design->get_instance_list()->find_instance("U_MUX");
  require(u_mux != nullptr && u_mux->get_region() == nullptr, "group membership must not overwrite component region");

  const auto& g_insts = groups[0]->get_instance_list()->get_instance_list();
  require(groups[0]->get_group_name() == "g", "unexpected first group name");
  require(groups[0]->get_region() != nullptr && groups[0]->get_region()->get_name() == "R", "missing group region R");
  require(g_insts.size() == 2U, "expected deduplicated exact and escaped members in group g");
  require(g_insts[0]->get_name() == "U_MUX" && g_insts[1]->get_name() == "blk/u[1]", "unexpected members in group g");

  const auto& wild_insts = groups[1]->get_instance_list()->get_instance_list();
  require(groups[1]->get_group_name() == "g_wild", "unexpected second group name");
  require(wild_insts.size() == 2U, "expected two wildcard-matched members in group g_wild");
  require(wild_insts[0]->get_name() == "blk/u0" && wild_insts[1]->get_name() == "blk/u[1]", "unexpected members in group g_wild");
}

enum class Input
{
  kDef,
  kGzip,
  kFloorplan
};

struct NetFixture
{
  idb::IdbLayout layout;
  idb::IdbDefService service{&layout};
  idb::DefRead reader{&service};
  idb::IdbDesign* design = service.get_design();
  idb::IdbInstance* instance;
  std::filesystem::path path;
  int file_number = 0;

  NetFixture()
  {
    layout.get_units()->set_microns_dbu(1000);
    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer("M1", "ROUTING"));
    require(layer != nullptr, "failed to create M1");
    layer->set_width(4);
    auto* master = layout.get_cell_master_list()->set_cell_master("CELL");
    for (const auto* name : {"A", "B", "C"}) {
      master->add_term(name);
    }
    instance = design->createInstance("U", "CELL");
    require(instance != nullptr, "failed to create U");
  }

  bool read(const std::string& body, Input input = Input::kDef)
  {
    const std::string def = "VERSION 5.8 ;\nDESIGN net_test ;\nUNITS DISTANCE MICRONS 1000 ;\n" + body + "END DESIGN\n";
    const auto filename = "def_reader_nets_" + std::to_string(getpid()) + "_" + std::to_string(++file_number)
                          + (input == Input::kGzip ? ".def.gz" : ".def");
    path = std::filesystem::temp_directory_path() / filename;
    if (input == Input::kGzip) {
      writeGzip(path, def);
    } else {
      std::ofstream file(path);
      file << def;
      require(file.good(), "failed to write DEF input");
    }
    const bool parsed = input == Input::kFloorplan ? reader.createFloorplanDb(path.c_str()) : reader.createDb(path.c_str());
    std::filesystem::remove(path);
    return parsed;
  }

  void requireCounts(size_t regular, size_t special) const
  {
    require(design->get_net_list()->get_num() == regular, "unexpected number of regular nets");
    require(design->get_special_net_list()->get_num() == special, "unexpected number of special nets");
  }

  idb::IdbPin* io(const char* name) const { return design->get_io_pin_list()->find_pin(name); }
  idb::IdbPin* pin(const char* name) const { return instance->get_pin_by_term(name); }
};

struct NetEntry
{
  std::string section;
  std::string name;
  std::string attributes;
};

// Both entries reference IN and U/B. U/A belongs to the first entry, OUT and U/C to the second.
std::string netPair(const NetEntry& first, const NetEntry& second, bool split = false)
{
  const auto route = [](const NetEntry& entry) { return entry.section == "SPECIALNETS" ? " + ROUTED M1 4 " : " + ROUTED M1 "; };
  split = split || first.section != second.section;
  std::string body = "PINS 2 ;\n- IN + NET " + first.name + " + DIRECTION INPUT ;\n- OUT + NET " + second.name
                     + " + DIRECTION OUTPUT ;\nEND PINS\n";
  body += first.section + (split ? " 1 ;\n" : " 2 ;\n");
  body += "- " + first.name + " ( PIN IN ) ( U A ) ( U B ) " + first.attributes + " + SOURCE USER + WEIGHT 3" + route(first)
          + "( 0 10 ) ( 100 10 ) ;\n";
  if (split) {
    body += "END " + first.section + "\n" + second.section + " 1 ;\n";
  }
  body += "- " + second.name + " ( PIN IN ) ( PIN OUT ) ( U B ) ( U C ) " + second.attributes + route(second)
          + "( 0 20 ) ( 100 20 ) ;\nEND " + second.section + "\n";
  return body;
}

using Pins = std::initializer_list<idb::IdbPin*>;
using idb::IdbConnectType;
using idb::IdbInstanceType;

void requirePins(idb::IdbPins* pins, Pins expected)
{
  const auto& actual = pins->get_pin_list();
  require(actual.size() == expected.size(), "missing or duplicate net endpoints");
  for (auto* pin : expected) {
    require(pin && std::count(actual.begin(), actual.end(), pin) == 1, "wrong pin in net endpoint set");
  }
}

void requireLinks(Pins pins, idb::IdbNet* regular, idb::IdbSpecialNet* special = nullptr)
{
  for (auto* pin : pins) {
    require(pin && pin->get_net() == regular && pin->get_special_net() == special, "incorrect net back-pointer");
  }
}

void requireNet(auto* net, IdbConnectType type, Pins io, Pins instances, std::initializer_list<int> wire_ys,
                std::initializer_list<int> special_ys = {})
{
  require(net && net->get_connect_type() == type, "missing net or incorrect USE");
  requirePins(net->get_io_pins(), io);
  requirePins(net->get_instance_pin_list(), instances);
  auto check_wires = [](auto* list, std::initializer_list<int> wire_ys) {
    const auto& wires = list->get_wire_list();
    require(wires.size() == wire_ys.size(), "incorrect wire count");
    size_t index = 0;
    for (int y : wire_ys) {
      const auto& segments = wires.at(index++)->get_segment_list();
      require(segments.size() == 1 && segments.front()->get_point_list().size() == 2 && segments.front()->get_point_start()->get_y() == y,
              "incorrect route or wire append order");
    }
  };
  check_wires(net->get_wire_list(), wire_ys);
  if constexpr (requires { net->get_special_wire_list(); }) {
    check_wires(net->get_special_wire_list(), special_ys);
  }
}

void requireMerged(const std::string& body, const std::string& name, IdbConnectType type, int weight, IdbInstanceType source,
                   std::initializer_list<int> regular, std::initializer_list<int> special)
{
  NetFixture f;
  require(f.read(body), "net definitions with identical spelling must be accepted in\n" + body);
  f.requireCounts(1, 0);
  auto* net = f.design->get_net_list()->find_net(name);
  requireNet(net, type, {f.io("IN"), f.io("OUT")}, {f.pin("A"), f.pin("B"), f.pin("C")}, regular, special);
  requireLinks({f.io("IN"), f.io("OUT"), f.pin("A"), f.pin("B"), f.pin("C")}, net);
  require(net->get_weight() == weight && net->get_source_type() == source, "wrong merged WEIGHT or SOURCE for " + name);
}

void testMixedWireStorage()
{
  // F1--F6. Each connection belongs to one electrical net even when it occurs in both sections.
  const std::string body = R"(DIEAREA ( 0 0 ) ( 10000 10000 ) ;
COMPONENTS 1 ;
- U CELL + PLACED ( 100 100 ) N ;
END COMPONENTS
PINS 6 ;
- IN + NET clk + DIRECTION INPUT + USE CLOCK + LAYER M1 ( -5 -5 ) ( 5 5 ) + FIXED ( 1000 1000 ) N ;
- OUT + NET clk + DIRECTION OUTPUT + USE CLOCK + LAYER M1 ( -5 -5 ) ( 5 5 ) + FIXED ( 3000 1000 ) N ;
- S1 + NET special_only + DIRECTION INPUT + LAYER M1 ( -5 -5 ) ( 5 5 ) + FIXED ( 1000 2000 ) N ;
- S2 + NET special_only + DIRECTION OUTPUT + LAYER M1 ( -5 -5 ) ( 5 5 ) + FIXED ( 2000 2000 ) N ;
- MIX_IN + NET mixed + DIRECTION INPUT + LAYER M2 ( -5 -5 ) ( 5 5 ) + FIXED ( 1000 9000 ) N ;
- MIX_OUT + NET mixed + DIRECTION OUTPUT + LAYER M2 ( -5 -5 ) ( 5 5 ) + FIXED ( 3000 9000 ) N ;
END PINS
SPECIALNETS 13 ;
- clk ( PIN IN ) ( U A ) + USE CLOCK + SOURCE USER + ORIGINAL parent + WEIGHT 3
  + FIXED M1 400 + SHAPE STRIPE + STYLE 2 ( 1000 1000 ) ( 2000 * ) ;
- sig + USE SIGNAL + ROUTED M1 200 ( 1000 3000 25 ) ( 2000 * ) V12
  + RECT M1 ( 2000 2900 ) ( 2100 3100 )
  + VIA V12 W ( 2100 3000 ) ;
- wide ( U C ) + USE CLOCK + FIXED M1 600 ( 2000 4000 ) ( 1000 * 80 ) ( * 5000 ) ;
- ana + USE ANALOG + ROUTED M1 120 ( 1000 6000 ) ( 2000 * ) V12 ( 3000 * ) RECT ( -25 -40 25 40 ) ;
- rst + USE RESET ;
- scan ( * TEST ) + USE SCAN ;
- tie + USE TIEOFF ;
- VPWR + USE POWER + FIXED M1 500 ( 1000 7000 ) ( 3000 * ) ;
- VGND + USE GROUND + FIXED M1 500 ( 1000 8000 ) ( 3000 * ) ;
- special_only ( PIN S1 ) ( PIN S2 ) + FIXED M1 400 ( 1000 2000 ) ( 2000 * ) ;
- mixed ( PIN MIX_IN ) + FIXED M2 400 ( 1000 9000 ) ( 2000 * ) ;
- decoration + FIXED M1 400 ( 500 500 ) ( 1500 * ) + RECT M1 ( 300 400 ) ( 500 600 ) ;
- aux + FIXED M1 400 ( 4000 5000 ) ( 5000 * ) ;
END SPECIALNETS
NETS 6 ;
- clk ( PIN IN ) ( PIN OUT ) ( U A ) ( U B ) + WEIGHT 7 + ROUTED M1 ( 2000 1000 ) ( 3000 * ) ;
- sig + USE SIGNAL + ROUTED M1 ( 2100 3000 ) ( 3000 * ) ;
- VPWR + USE POWER ;
- VGND + USE GROUND ;
- mixed ( PIN MIX_OUT ) + USE SIGNAL + ROUTED M2 ( 2000 9000 ) ( 3000 * ) ;
- aux + USE POWER ;
END NETS
)";
  const auto folder = std::filesystem::temp_directory_path() / ("idb_mixed_" + std::to_string(getpid()));
  std::filesystem::create_directories(folder);
  const auto input = folder / "input.def";
  const auto output = folder / "output.def";
  std::ofstream(input) << "VERSION 5.8 ;\nDESIGN mixed ;\nUNITS DISTANCE MICRONS 1000 ;\n" << body << "END DESIGN\n";

  idb::IdbLayout layout;
  layout.get_units()->set_microns_dbu(1000);
  auto* m1 = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer("M1", "ROUTING"));
  m1->set_width(100);
  layout.get_layers()->set_layer("C1", "CUT");
  auto* m2 = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer("M2", "ROUTING"));
  m2->set_width(50);
  auto* via = layout.get_via_list()->add_via("V12")->get_instance();
  via->set_name("V12");
  via->set_type_fixed();
  for (const char* name : {"M1", "C1", "M2"}) {
    auto* fixed = via->add_fixed(name);
    fixed->set_layer(layout.get_layers()->find_layer(name));
    fixed->add_rect(-25, -10, 25, 10);
  }
  via->set_via_shape();
  auto* cell = layout.get_cell_master_list()->set_cell_master("CELL");
  cell->set_width(100);
  cell->set_height(100);
  cell->set_type(idb::CellMasterType::kCore);
  for (const auto* name : {"A", "B", "C"}) {
    cell->add_term(name);
  }

  auto check = [](idb::IdbDesign* design) {
    auto* nets = design->get_net_list();
    auto* clk = nets->find_net("clk");
    require(clk && clk->is_clock() && clk->get_wire_list()->get_num() == 1, "SPECIALNETS was flattened into regular routing");
    require(clk->get_segment_num() == 2 && clk->wireLength() == 2000 && clk->get_segment_wire_num() == 2, "mixed clock totals");
    auto* inst = design->get_instance_list()->find_instance("U");
    require(inst != nullptr, "missing instance U");
    requirePins(clk->get_io_pins(), {design->get_io_pin_list()->find_pin("IN"), design->get_io_pin_list()->find_pin("OUT")});
    requirePins(clk->get_instance_pin_list(), {inst->get_pin_by_term("A"), inst->get_pin_by_term("B")});
    require(clk->get_source_type() == IdbInstanceType::kUser && clk->get_original_net_name() == "parent" && clk->get_weight() == 7,
            "mixed clock attributes");
    auto* wire = clk->get_special_wire_list()->find_wire(0);
    require(wire && wire->get_wire_state() == idb::IdbWiringStatement::kFixed, "missing FIXED clock");
    auto* seg = wire->get_segment(0);
    require(seg && seg->get_route_width() == 400 && seg->get_shape_type() == idb::IdbWireShapeType::kStripe && seg->get_style() == 2,
            "special clock width, shape or style");
    auto* box = seg->get_bounding_box();
    require(box->get_low_x() == 1000 && box->get_high_x() == 2000 && box->get_low_y() == 800 && box->get_high_y() == 1200,
            "special wire must end flush");
    auto* ordinary = clk->get_wire_list()->get_wire_list().front();
    require(ordinary->get_wire_statement() == idb::IdbWiringStatement::kRouted, "regular route state");
    auto regular_box = ordinary->get_segment_list().at(0)->get_segment_rect();
    require(regular_box.get_low_x() == 1950 && regular_box.get_high_x() == 3050 && regular_box.get_low_y() == 950
                && regular_box.get_high_y() == 1050,
            "regular wire must extend half its width");
    auto* sig = nets->find_net("sig");
    require(sig && sig->is_signal() && sig->get_via_num() == 2 && sig->get_via_number() == 2 && sig->get_patch_num() == 1
                && sig->get_wire_list()->get_num() == 1 && !sig->has_unmodeled_def_routing(),
            "mixed RECT and VIA counts");
    require(sig->get_special_wire_list()->get_num() == 3, "expected path, RECT and standalone VIA");
    auto* standalone = sig->get_special_wire_list()->find_wire(2)->get_segment(0);
    require(standalone && standalone->get_via() && standalone->get_via()->get_orient() == idb::IdbOrient::kW_R90
                && standalone->get_via()->get_coordinate()->get_x() == 2100,
            "standalone VIA lost");
    auto rotated = standalone->get_via()->get_bottom_bounding_box();
    require(rotated.get_low_x() == 2090 && rotated.get_high_x() == 2110 && rotated.get_low_y() == 2975 && rotated.get_high_y() == 3025,
            "standalone VIA orientation not applied to geometry");
    auto* path = sig->get_special_wire_list()->find_wire(0)->get_segment(0);
    require(path->get_via() && path->get_via()->get_name() == "V12" && path->get_via()->get_coordinate()->get_x() == 2000
                && path->get_via()->get_bottom_bounding_box().get_low_x() == 1975 && path->get_point_ext(path->get_point_start()) == 25,
            "path VIA or flush point lost");
    auto* rect = sig->get_special_wire_list()->find_wire(1)->get_segment(0)->get_delta_rect();
    require(rect && rect->get_low_x() == 2000 && rect->get_high_y() == 3100, "absolute RECT lost");
    auto* wide = nets->find_net("wide");
    require(wide && wide->is_clock() && wide->get_wire_list()->get_num() == 0 && wide->has_special_wires()
                && !wide->has_regular_def_section() && wide->has_special_def_section() && wide->wireLength() == 2000
                && wide->get_special_wire_list()->find_wire(0)->get_segment(0)->get_route_width() == 600
                && wide->get_bounding_box()->get_high_y() == 5000,
            "special-only clock or polyline lost");
    requirePins(wide->get_instance_pin_list(), {inst->get_pin_by_term("C")});
    for (const auto& [name, type] : std::vector<std::pair<std::string, IdbConnectType>>{{"ana", IdbConnectType::kAnalog},
                                                                                        {"rst", IdbConnectType::kReset},
                                                                                        {"scan", IdbConnectType::kScan},
                                                                                        {"tie", IdbConnectType::kTieOff}}) {
      auto* net = nets->find_net(name);
      require(net && net->get_connect_type() == type && net->has_special_def_section() && !net->has_regular_def_section(), name);
    }
    auto* ana = nets->find_net("ana")->get_special_wire_list()->find_wire(0);
    require(
        ana && ana->get_num() == 2 && ana->get_segment(0)->get_via() && ana->get_segment(0)->get_via()->get_coordinate()->get_x() == 2000,
        "mid-path VIA moved or lost");
    auto* continuation = ana->get_segment(1);
    require(continuation->get_layer()->get_name() == "M2" && continuation->get_route_width() == 120
                && continuation->get_point_start()->get_x() == 2000 && continuation->get_delta_rect()
                && continuation->get_delta_rect()->get_low_x() == 2975 && continuation->get_delta_rect()->get_high_y() == 6040,
            "path after VIA or relative RECT lost");
    require(nets->find_net("scan")->get_special_pin_patterns() == std::vector<std::string>{"TEST"}, "wildcard connection lost");
    for (const auto* name : {"VPWR", "VGND"}) {
      auto* net = nets->find_net(name);
      auto* pg = design->get_special_net_list()->find_net(name);
      require(net && pg && net->is_pdn() && net->get_connect_type() == pg->get_connect_type() && !net->has_special_wires()
                  && pg->get_wire_list()->get_num() == 1,
              "PG must retain separate physical and logical nets");
    }
    for (const char* name : {"special_only", "mixed", "decoration"}) {
      auto* net = nets->find_net(name);
      require(net && net->is_signal() && net->has_special_def_section() && net->has_special_wires(),
              std::string("missing SIGNAL or special routing on ") + name);
      auto* stripe = net->get_special_wire_list()->find_wire(0)->get_segment(0);
      require(stripe && stripe->get_route_width() == 400, std::string("lost special width on ") + name);
    }
    auto* pins = design->get_io_pin_list();
    auto* pure = nets->find_net("special_only");
    require(pure->get_declared_connect_type() == IdbConnectType::kNone && pure->get_connect_type() == IdbConnectType::kSignal
                && !pure->has_explicit_non_pg_special_use() && sig->has_explicit_non_pg_special_use(),
            "omitted USE and explicit SIGNAL became indistinguishable");
    require(!pure->has_regular_def_section() && pure->get_wire_list()->get_num() == 0, "special-only signal moved into NETS");
    requirePins(pure->get_io_pins(), {pins->find_pin("S1"), pins->find_pin("S2")});
    auto* mixed = nets->find_net("mixed");
    require(mixed->has_explicit_non_pg_special_use(), "lost explicit USE SIGNAL from NETS");
    require(mixed->has_regular_def_section() && mixed->get_wire_list()->get_num() == 1 && mixed->wireLength() == 2000,
            "mixed signal lost its regular route");
    auto narrow = mixed->get_wire_list()->get_wire_list().front()->get_segment_list().at(0)->get_segment_rect();
    require(narrow.get_low_y() == 8975 && narrow.get_high_y() == 9025 && narrow.get_low_x() == 1975 && narrow.get_high_x() == 3025,
            "ordinary segment must retain the 50 DBU layer width and half-width extensions");
    requirePins(mixed->get_io_pins(), {pins->find_pin("MIX_IN"), pins->find_pin("MIX_OUT")});
    auto* decoration = nets->find_net("decoration");
    auto* aux = nets->find_net("aux");
    require(aux && aux->is_power() && aux->has_regular_def_section() && aux->has_special_def_section() && aux->wireLength() == 1000
                && !design->get_special_net_list()->find_net("aux"),
            "NETS USE POWER moved untyped special metal to another object");
    require(!decoration->has_regular_def_section() && decoration->get_pin_number() == 0 && decoration->get_patch_num() == 1
                && decoration->wireLength() == 1000 && design->get_special_net_list()->get_num() == 2,
            "pinless special metal lost or misclassified as PG");
  };

  idb::IdbDefService service(&layout);
  require(idb::DefRead(&service).createDb(input.c_str()), "mixed input failed");
  check(service.get_design());
  // A router may preallocate an empty ordinary wire for a special-only net.
  service.get_design()->get_net_list()->find_net("rst")->get_wire_list()->add_wire();
  require(idb::DefWrite(&service, idb::DefWriteType::kChip).writeDb(output.c_str()), "mixed DEF write failed");
  std::ifstream file(output);
  std::string text((std::istreambuf_iterator<char>(file)), {});
  auto split = text.find("END SPECIALNETS");
  require(text.find("SPECIALNETS 13 ;") != std::string::npos && split != std::string::npos && text.find("\nNETS 6 ;") != std::string::npos,
          "wrong section counts");
  require(text.substr(split).find("- wide ") == std::string::npos && text.substr(0, split).find("( PIN IN )") == std::string::npos,
          "redundant sections or connections");
  const auto pure = text.find("- special_only ");
  require(pure < split && text.find("+ USE", pure) > text.find(';', pure), "DEF write made an omitted USE explicit");
  idb::IdbDefService reread(&layout);
  require(idb::DefRead(&reread).createDb(output.c_str()), "mixed DEF reread failed");
  check(reread.get_design());

  auto* invalid = reread.get_design()->get_net_list()->find_net("clk")->get_special_wire_list()->find_wire(0)->get_segment(0);
  invalid->set_layer(nullptr);
  require(!idb::DefWrite(&reread, idb::DefWriteType::kChip).writeDb((folder / "invalid.def").c_str()),
          "invalid special geometry must not be silently dropped during export");

  require(idb::data_binary::write_design(folder, service.get_design(), false), "binary save failed");
  auto restored = idb::data_binary::read_design(folder, &layout, false);
  require(restored != nullptr, "binary load failed");
  check(restored.get());
  auto* clk = restored->get_net_list()->find_net("clk");
  clk->clear_wire_list();
  require(clk->get_wire_list()->get_num() == 0 && clk->has_special_wires() && clk->wireLength() == 1000,
          "regular clear erased clock trunk");
  require(restored->mergeNetInto("clk", "wide", true) && clk->get_special_wire_list()->get_num() == 2 && clk->wireLength() == 3000,
          "merge lost special routing");
  clk->clear_special_wire_list();
  require(!clk->has_special_wires() && clk->get_segment_num() == 0, "explicit special clear failed");
  std::filesystem::remove_all(folder);
}

void testSpecialSignalPortConnections()
{
  // PINS supplies the I/O side of the connection. SPECIALNETS only
  // lists the instance terminal, and may omit USE.
  for (auto input : {Input::kDef, Input::kGzip}) {
    NetFixture f;
    f.pin("C")->get_term()->set_type(IdbConnectType::kPower);
    require(f.read(R"(PINS 7 ;
- data + NET data + SPECIAL + DIRECTION INOUT + USE SIGNAL ;
- clk + NET ck + SPECIAL + DIRECTION INPUT + USE SIGNAL ;
- ordinary + NET data + DIRECTION INPUT + USE SIGNAL ;
- existing + NET data + SPECIAL + DIRECTION INPUT + USE SIGNAL ;
- unused + NET stripe + SPECIAL + DIRECTION INPUT + USE SIGNAL ;
- supply + NET rail + SPECIAL + DIRECTION INOUT + USE POWER ;
- unrelated + NET rail + SPECIAL + DIRECTION INPUT + USE SIGNAL ;
END PINS
SPECIALNETS 4 ;
- data ( U A ) ;
- ck ( U B ) + USE CLOCK ;
- stripe + FIXED M1 40 ( 0 0 ) ( 100 0 ) ;
- rail ( U C ) ;
END SPECIALNETS
NETS 1 ;
- connected ( PIN existing ) + USE SIGNAL ;
END NETS
)",
                   input),
            "failed to parse special signal ports");
    auto* nets = f.design->get_net_list();
    auto* data = nets->find_net("data");
    auto* clk = nets->find_net("ck");
    require(data && clk && clk->is_clock(), "a port collision renamed the signal net or changed the clock type");
    requireLinks({f.io("data"), f.pin("A")}, data);
    requireLinks({f.io("clk"), f.pin("B")}, clk);
    requirePins(data->get_io_pins(), {f.io("data")});
    requireLinks({f.io("existing")}, nets->find_net("connected"));
    requireLinks({f.io("ordinary"), f.io("unused"), f.io("supply"), f.io("unrelated")}, nullptr);
    require(nets->find_net("stripe")->is_pinless_special_net(), "a pinless stripe acquired a signal port");

    NetFixture shared;
    require(shared.read(R"(PINS 2 ;
- inferred + NET rail + SPECIAL + DIRECTION INPUT + USE SIGNAL ;
- explicit + NET sig + SPECIAL + DIRECTION INPUT + USE SIGNAL ;
END PINS
SPECIALNETS 4 ;
- rail ( U A ) ;
- rail + USE POWER ;
- sig ( U B ) + USE SIGNAL ;
- sig + USE GROUND ;
END SPECIALNETS
)",
                        input),
            "failed to parse same-name supply and signal declarations");
    shared.requireCounts(2, 2);
    requireLinks({shared.io("inferred")}, nullptr);
    requireLinks({shared.io("explicit"), shared.pin("B")}, shared.design->get_net_list()->find_net("sig"));
  }
}

void testSameRawNets()
{
  requireMerged(netPair({"SPECIALNETS", "clk", "+ USE CLOCK"}, {"NETS", "clk", ""}), "clk", IdbConnectType::kClock, 3,
                IdbInstanceType::kUser, {20}, {10});
  const std::string escaped = R"(clk\[0\])";
  requireMerged(netPair({"SPECIALNETS", escaped, "+ USE CLOCK"}, {"NETS", escaped, "+ USE SIGNAL + WEIGHT 7"}), "clk[0]",
                IdbConnectType::kSignal, 7, IdbInstanceType::kUser, {20}, {10});
  requireMerged(netPair({"SPECIALNETS", "sig", "+ USE SIGNAL"}, {"NETS", "sig", "+ SOURCE NETLIST"}), "sig", IdbConnectType::kSignal, 3,
                IdbInstanceType::kNetlist, {20}, {10});
  requireMerged(netPair({"NETS", "rev", "+ USE SIGNAL"}, {"SPECIALNETS", "rev", "+ USE CLOCK + SOURCE TIMING"}), "rev",
                IdbConnectType::kClock, 3, IdbInstanceType::kTiming, {10}, {20});
  requireMerged(netPair({"NETS", "rev", "+ USE CLOCK"}, {"SPECIALNETS", "rev", ""}), "rev", IdbConnectType::kClock, 3,
                IdbInstanceType::kUser, {10}, {20});
  for (bool split : {false, true}) {
    requireMerged(netPair({"NETS", "n", "+ USE SIGNAL"}, {"NETS", "n", "+ USE CLOCK + WEIGHT 9"}, split), "n", IdbConnectType::kClock, 9,
                  IdbInstanceType::kUser, {10, 20}, {});
  }
}

void testSameRawPowerKeepsSeparateNets()
{
  NetFixture f;
  require(f.read(netPair({"SPECIALNETS", "VDD", "+ USE POWER"}, {"NETS", "VDD", "+ USE POWER + WEIGHT 7 + SOURCE NETLIST"})),
          "both sections must accept the same POWER net name");
  f.requireCounts(1, 1);
  auto* special = f.design->get_special_net_list()->find_net("VDD");
  auto* net = f.design->get_net_list()->find_net("VDD");
  requireNet(special, IdbConnectType::kPower, {f.io("IN")}, {f.pin("A"), f.pin("B")}, {10});
  requireNet(net, IdbConnectType::kPower, {f.io("IN"), f.io("OUT")}, {f.pin("B"), f.pin("C")}, {20});
  requireLinks({f.io("IN"), f.pin("B")}, net, special);
  requireLinks({f.pin("A")}, nullptr, special);
  requireLinks({f.io("OUT"), f.pin("C")}, net);
  require(special->get_weight() == 3 && special->get_source_type() == IdbInstanceType::kUser, "special net attributes changed");
  require(net->get_weight() == 7 && net->get_source_type() == IdbInstanceType::kNetlist, "regular net attributes changed");
}

void requireCollision(const NetEntry& first, const NetEntry& second, const std::string& linked, IdbConnectType first_type,
                      bool split = false, Input input = Input::kDef)
{
  NetFixture f;
  const auto body = netPair(first, second, split);
  require(!f.read(body, input), "escaped net collision accepted in\n" + body);
  const auto* error = f.reader.get_last_error();
  const int line = split || first.section != second.section ? 12 : 10;
  require(error && error->stage == "net" && error->status == kDbFail && error->file_path == f.path && error->line_number == line,
          "incorrect collision location or status in\n" + body);
  const auto first_location = "'" + first.name + "' (" + first.section + " line 9)";
  const auto second_location = "'" + second.name + "' (" + second.section + " line " + std::to_string(line) + ")";
  require(error->message.find("linked name '" + linked + "'") != std::string::npos
              && error->message.find(first_location) != std::string::npos && error->message.find(second_location) != std::string::npos,
          "missing linked name or DEF source locations in " + error->message);

  const bool pdn = first.section == "SPECIALNETS" && (first_type == IdbConnectType::kPower || first_type == IdbConnectType::kGround);
  f.requireCounts(pdn ? 0 : 1, pdn ? 1 : 0);
  auto* net = f.design->get_net_list()->find_net(linked);
  auto* special = f.design->get_special_net_list()->find_net(first.name);
  const auto check_first = [&](auto* original) {
    if (!pdn && first.section == "SPECIALNETS") {
      requireNet(original, first_type, {f.io("IN")}, {f.pin("A"), f.pin("B")}, {}, {10});
    } else {
      requireNet(original, first_type, {f.io("IN")}, {f.pin("A"), f.pin("B")}, {10});
    }
    require(original->get_weight() == 3 && original->get_source_type() == IdbInstanceType::kUser, "collision changed first net");
  };
  if (pdn) {
    check_first(special);
  } else {
    check_first(net);
  }
  requireLinks({f.io("IN"), f.pin("A"), f.pin("B")}, net, special);
  requireLinks({f.io("OUT"), f.pin("C")}, nullptr);
}

void testEscapedNetCollisions()
{
  const std::string plain = "data[0]";
  const std::string escaped = R"(data\[0\])";
  for (bool reverse : {false, true}) {
    const auto& a = reverse ? escaped : plain;
    const auto& b = reverse ? plain : escaped;
    const NetEntry first{"NETS", a, "+ USE SIGNAL"};
    const NetEntry second{"NETS", b, "+ USE CLOCK + WEIGHT 7"};
    requireCollision({"SPECIALNETS", a, "+ USE POWER"}, {"SPECIALNETS", b, "+ USE GROUND"}, plain, IdbConnectType::kPower);
    requireCollision({"SPECIALNETS", a, "+ USE GROUND"}, {"SPECIALNETS", b, "+ USE POWER"}, plain, IdbConnectType::kGround);
    requireCollision({"SPECIALNETS", a, "+ USE CLOCK"}, {"SPECIALNETS", b, "+ USE SIGNAL"}, plain, IdbConnectType::kClock);
    requireCollision({"SPECIALNETS", a, "+ USE SIGNAL"}, {"SPECIALNETS", b, "+ USE CLOCK"}, plain, IdbConnectType::kSignal);
    requireCollision({"SPECIALNETS", a, "+ USE POWER"}, {"SPECIALNETS", b, "+ USE POWER"}, plain, IdbConnectType::kPower, true);
    requireCollision(first, second, plain, IdbConnectType::kSignal);
    requireCollision(first, second, plain, IdbConnectType::kSignal, true);
    requireCollision({"NETS", reverse ? R"(U1\/net)" : "U1/net", "+ USE SIGNAL"},
                     {"NETS", reverse ? "U1/net" : R"(U1\/net)", "+ USE CLOCK"}, "U1/net", IdbConnectType::kSignal);
    for (const auto& [use, type] : {std::pair{"+ USE CLOCK", IdbConnectType::kClock}, std::pair{"+ USE SIGNAL", IdbConnectType::kSignal},
                                    std::pair{"+ USE POWER", IdbConnectType::kPower}}) {
      requireCollision({"SPECIALNETS", a, use}, second, plain, type);
      requireCollision(first, {"SPECIALNETS", b, use}, plain, IdbConnectType::kSignal);
    }
  }
  for (auto input : {Input::kGzip, Input::kFloorplan}) {
    requireCollision({"SPECIALNETS", escaped, "+ USE POWER"}, {"NETS", plain, "+ USE SIGNAL"}, plain, IdbConnectType::kPower, true, input);
  }
}

void testCaseSensitiveNetReuse()
{
  NetFixture f;
  auto* existing = f.design->createOrFindNet("clk", IdbConnectType::kClock);
  require(existing != nullptr, "failed to pre-create clk");
  existing->set_weight(11);
  require(f.read("NETS 2 ;\n- clk ( U A ) ;\n- CLK ( U B ) + USE SIGNAL ;\nEND NETS\n"), "failed to reuse existing clk");
  f.requireCounts(2, 0);
  auto* upper = f.design->get_net_list()->find_net("CLK");
  require(f.design->get_net_list()->find_net("clk") == existing && existing != upper && existing->get_weight() == 11,
          "reading clk must reuse the exact pre-existing object");
  requireNet(existing, IdbConnectType::kClock, {}, {f.pin("A")}, {});
  requireNet(upper, IdbConnectType::kSignal, {}, {f.pin("B")}, {});
  requireLinks({f.pin("A")}, existing);
  requireLinks({f.pin("B")}, upper);
}

void testNetNamesAreLocalToOneRead()
{
  NetFixture f;
  require(f.read("NETS 1 ;\n- data[0] ( U A ) + USE CLOCK ;\nEND NETS\n"), "first input failed");
  auto* net = f.design->get_net_list()->find_net("data[0]");
  require(f.read("NETS 1 ;\n- data\\[0\\] ( U B ) ;\nEND NETS\n"), "spelling from a previous file caused a collision");
  requireNet(net, IdbConnectType::kClock, {}, {f.pin("A"), f.pin("B")}, {});
  require(!f.read(R"(SPECIALNETS 1 ;
- data[0] + USE SIGNAL + ORIGINAL orig + FREQUENCY 40 ;
END SPECIALNETS
NETS 2 ;
- data[0] + WEIGHT 5 + FREQUENCY 80 + XTALK 2 ;
- data\[0\] ( U C ) + WEIGHT 9 + ORIGINAL other + XTALK 6 ;
END NETS
)"),
          "expected a collision after two matching definitions");
  const auto* error = f.reader.get_last_error();
  require(error && error->file_path == f.path && error->line_number == 9
              && error->message.find("'data[0]' (SPECIALNETS line 5)") != std::string::npos,
          "repeating a name must preserve the first definition's location");
  require(net->get_weight() == 5 && net->get_original_net_name() == "orig" && net->get_frequency() == 80 && net->get_xtalk() == 2,
          "only explicit attributes from accepted entries may override earlier values");
  requireLinks({f.pin("C")}, nullptr);
  require(f.read("NETS 1 ;\n- data\\[0\\] ( U C ) ;\nEND NETS\n") && !f.reader.get_last_error(), "reader did not recover after collision");
  f.requireCounts(1, 0);
  requireNet(net, IdbConnectType::kSignal, {}, {f.pin("A"), f.pin("B"), f.pin("C")}, {});
  requireLinks({f.pin("A"), f.pin("B"), f.pin("C")}, net);
}

void testMustJoinKeepsUnnamedNetError()
{
  NetFixture f;
  require(!f.read("NETS 1 ;\n- MUSTJOIN ( U A ) ;\nEND NETS\n"), "unnamed MUSTJOIN unexpectedly created a net");
  const auto* error = f.reader.get_last_error();
  require(error && error->stage == "net" && error->status == kDbFail && error->message.find("Cannot create DEF net") != std::string::npos,
          "MUSTJOIN must retain the unnamed net creation error");
  f.requireCounts(0, 0);
  requireLinks({f.pin("A")}, nullptr);
}

void testDuplicateIoPinDefinitionsFail()
{
  for (const std::string second : {"p[0]", R"(p\[0\])"}) {
    NetFixture f;
    require(!f.read("PINS 2 ;\n- p[0] + NET n ;\n- " + second + " + NET m ;\nEND PINS\n"), "accepted duplicate IO pin " + second);
    const auto* error = f.reader.get_last_error();
    require(error && error->stage == "pin" && error->status == kDbFail && error->line_number == 6, "expected PINS failure");
    requirePins(f.design->get_io_pin_list(), {f.io("p[0]")});
    require(f.io("p[0]")->get_net_name() == "n", "duplicate PINS definition changed the first pin");
  }
}

void testSubnetRoutingIsRecordedOnParentNet()
{
  const auto def_path = std::filesystem::temp_directory_path() / "def_subnet_routing_test.def";
  {
    std::ofstream def_file(def_path);
    def_file << "VERSION 5.8 ;\n"
                "DESIGN def_subnet_routing_test ;\n"
                "UNITS DISTANCE MICRONS 1000 ;\n"
                "DIEAREA ( 0 0 ) ( 5000 5000 ) ;\n"
                "NETS 3 ;\n"
                "- unrouted_subnet + SUBNET s0 NONDEFAULTRULE wide ;\n"
                "- routed_subnet + SUBNET s1 ROUTED M1 ( 10 10 ) ( 100 10 ) ;\n"
                "- fixed_subnet + SUBNET s2 FIXED M1 ( 10 20 ) ( 100 20 ) ;\n"
                "END NETS\n"
                "END DESIGN\n";
  }
  idb::IdbLayout layout;
  idb::IdbDefService service(&layout);
  idb::DefRead reader(&service);
  const bool parsed = reader.createDb(def_path.c_str());
  std::filesystem::remove(def_path);
  require(parsed, "DEF reader must parse nets with SUBNET declarations");
  auto* nets = service.get_design()->get_net_list();
  auto* unrouted = nets->find_net("unrouted_subnet");
  require(unrouted != nullptr && !unrouted->has_unmodeled_def_routing(), "unrouted SUBNET metadata must not mark net as routed");
  auto* routed = nets->find_net("routed_subnet");
  require(routed != nullptr && routed->get_wire_list()->get_wire_list().empty() && routed->has_unmodeled_def_routing(),
          "ROUTED SUBNET must mark parent net as having unmodeled routing");
  auto* fixed = nets->find_net("fixed_subnet");
  require(fixed != nullptr && fixed->get_wire_list()->get_wire_list().empty() && fixed->has_unmodeled_def_routing(),
          "FIXED SUBNET must mark parent net as having unmodeled routing");
}

}  // namespace

int main()
{
  try {
    testComponentFailureIsReported();
    testGzipComponentFailureIsReported();
    testGroupMembersPopulateExactEscapedAndWildcardInstances();
    testSubnetRoutingIsRecordedOnParentNet();
    testDuplicateIoPinDefinitionsFail();
    testSameRawPowerKeepsSeparateNets();
    testEscapedNetCollisions();
    testMixedWireStorage();
    testSpecialSignalPortConnections();
    testSameRawNets();
    testCaseSensitiveNetReuse();
    testNetNamesAreLocalToOneRead();
    testMustJoinKeepsUnnamedNetError();
  } catch (const std::exception& error) {
    std::cout << error.what() << '\n';
    return 1;
  }
  return 0;
}
