// iEDA is licensed under Mulan PSL v2. See LICENSE for details.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "IdbObs.h"
#include "def_read.h"
#include "def_write.h"
#include "design_read.h"
#include "design_write.h"
#include "verilog_write.h"
#include "zlib.h"

namespace {

using namespace idb;
namespace fs = std::filesystem;

void require(bool condition, const char* message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}

struct TempDirectory
{
  fs::path path;

  TempDirectory()
  {
    auto pattern = (fs::temp_directory_path() / "idb-overhaul-test-XXXXXX").string();
    const auto* result = mkdtemp(pattern.data());
    require(result != nullptr, "could not create test directory");
    path = result;
  }

  ~TempDirectory() { fs::remove_all(path); }
};

std::string readFile(const fs::path& path)
{
  std::ifstream file(path, std::ios::binary);
  require(file.is_open(), "could not open saved output");
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

std::string readGzip(const fs::path& path)
{
  auto file = gzopen(path.c_str(), "rb");
  require(file != nullptr, "could not open gzip output");
  std::string result;
  std::array<char, 4096> buffer;
  int bytes = 0;
  while ((bytes = gzread(file, buffer.data(), buffer.size())) > 0) {
    result.append(buffer.data(), bytes);
  }
  const auto status = gzclose(file);
  require(bytes == 0 && status == Z_OK, "gzip output failed to decompress");
  return result;
}

void testHighFanout()
{
  constexpr size_t fanout = 100000;
  std::vector<IdbPin> pins(fanout);
  IdbPins refs;
  refs.init(fanout);
  for (auto& pin : pins) {
    pin.set_pin_name("A");
    require(refs.add_pin_ref_unique(&pin) == &pin, "could not add high-fanout pin");
  }
  for (auto& pin : pins) {
    require(refs.find_pin(&pin) == &pin, "indexed lookup lost pin identity");
    refs.add_pin_ref_unique(&pin);
  }
  require(refs.get_pin_num() == fanout, "reconnecting pins duplicated references");
  auto* removed = &pins[fanout / 2];
  refs.remove_pin(removed);
  require(refs.find_pin(removed) == nullptr, "removed pin remained indexed");
  refs.add_pin_ref_unique(removed);
  require(refs.find_pin(removed) == removed, "reinserted pin missing from index");
  refs.clear_pin_refs();
  require(refs.find_pin(removed) == nullptr && refs.get_pin_num() == 0, "cleared pin list retained references");
}

using Bounds = std::array<int32_t, 4>;

Bounds bounds(IdbRect* rect)
{
  return {rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y()};
}

void testLazyGeometryAndPg()
{
  IdbLayerRouting layer;
  IdbLayerMasterslice implant;
  IdbCellMaster master;
  master.set_width(40);
  master.set_height(20);
  auto* vdd = master.add_term("VDD");
  vdd->set_type(IdbConnectType::kPower);
  auto* signal = master.add_term("A");
  auto* vss = master.add_term("VSS");
  vss->set_type(IdbConnectType::kGround);
  auto* well = master.add_term("WELL");
  well->set_type(IdbConnectType::kGround);
  for (auto* term : {vdd, signal, vss}) {
    auto* shape = term->add_port()->add_layer_shape();
    shape->set_layer(&layer);
    shape->add_rect(1, 2, 9, 12);
  }
  auto* well_shape = well->add_port()->add_layer_shape();
  well_shape->set_layer(&implant);
  well_shape->add_rect(1, 2, 9, 12);
  auto* obs = master.add_obs()->add_obs_layer()->get_shape();
  obs->set_layer(&layer);
  obs->add_rect(10, 4, 20, 8);

  IdbInstance instance;
  instance.set_cell_master(&master);
  instance.set_orient(IdbOrient::kN_R0, false);
  instance.set_coodinate(100, 200);
  auto* pin = instance.get_pin("A");
  require(instance.get_existing_pin_list()->get_pin_num() == 1 && instance.get_logic_pin_num() == 1, "placement materialized PG pins");
  require(pin->cached_port_boxes().empty() && instance.cached_obs_boxes().empty(), "placement cached port or OBS geometry");
  require(bounds(pin->get_port_box_list().at(0)->get_rect(0)) == Bounds{101, 202, 109, 212}, "initial port bounds differ");
  require(bounds(instance.get_obs_box_list().at(0)->get_rect(0)) == Bounds{110, 204, 120, 208}, "initial OBS bounds differ");

  instance.set_coodinate(300, 400);
  require(pin->cached_port_boxes().empty() && instance.cached_obs_boxes().empty(), "moving instance retained stale geometry");
  require(bounds(pin->get_port_box_list().at(0)->get_rect(0)) == Bounds{301, 402, 309, 412}, "moved port bounds differ");
  require(bounds(instance.get_obs_box_list().at(0)->get_rect(0)) == Bounds{310, 404, 320, 408}, "moved OBS bounds differ");

  instance.set_orient(IdbOrient::kS_R180);
  require(pin->cached_port_boxes().empty() && instance.cached_obs_boxes().empty(), "reorienting instance retained stale geometry");
  require(bounds(pin->get_port_box_list().at(0)->get_rect(0)) == Bounds{331, 408, 339, 418}, "rotated port bounds differ");
  require(bounds(instance.get_obs_box_list().at(0)->get_rect(0)) == Bounds{320, 412, 330, 416}, "rotated OBS bounds differ");

  auto* ground = instance.get_pin_by_term("VSS");
  require(ground != nullptr && ground->get_term() == vss && instance.get_pin("VSS") == ground, "PG lookup changed pin identity");
  require(instance.get_existing_pin_list()->get_pin_num() == 2, "looking up VSS materialized VDD");
  require(bounds(ground->get_port_box_list().at(0)->get_rect(0)) == Bounds{331, 408, 339, 418}, "late PG pin has stale geometry");
  const auto& all_pins = instance.get_pin_list()->get_pin_list();
  auto* well_pin = instance.get_pin("WELL");
  require(well_pin != nullptr && bounds(well_pin->get_port_box_list().at(0)->get_rect(0)) == Bounds{331, 408, 339, 418},
          "PG term with a nonstandard name lost its geometry");
  require(all_pins == std::vector<IdbPin*>{instance.get_pin("VDD"), pin, ground, well_pin},
          "PG enumeration changed master order or pin identity");
  require(instance.get_logic_pin_num() == 1, "materialized PG pins changed the logic-pin count");
}

void testNetInstances()
{
  IdbLayout layout;
  IdbDesign design(&layout);
  auto* master = layout.get_cell_master_list()->set_cell_master("BUF");
  master->add_term("A");
  master->add_term("Y");
  auto* first = design.createInstance("first", master);
  auto* second = design.createInstance("second", master);
  auto* net = design.createOrFindNet("fanin");
  auto* alternate = design.createOrFindNet("alternate");
  require(net->io_pins().empty() && net->wires().empty(), "empty net returned spurious IO pins or wires");
  auto* input = first->get_pin("A");
  auto* output = first->get_pin("Y");
  require(design.connectPinToNet(input, net) && design.connectPinToNet(input, net) && design.connectPinToNet(output, net)
              && design.connectPinToNet(second->get_pin("A"), net),
          "could not connect instance pins");
  auto* instances = net->get_instance_list();
  require(instances->get_instance_list() == std::vector<IdbInstance*>{first, second}, "net instance references duplicated or reordered");
  first->set_name("a_long_renamed_instance");
  require(instances->find_instance("a_long_renamed_instance") == first && instances->find_instance("first") == nullptr
              && design.get_instance_list()->find_instance("a_long_renamed_instance") == first,
          "instance rename left a stale lookup");
  require(design.connectPinToNet(input, alternate) && net->has_instance(first), "moving one pin removed an instance still on the net");
  require(design.disconnectPinFromNet(output) && !net->has_instance(first) && net->has_instance(second),
          "disconnecting the last pin left a stale instance reference");
  require(design.renameNet(alternate, "a_long_renamed_net") && input->get_net_name() == "a_long_renamed_net"
              && design.get_net_list()->find_net("alternate") == nullptr
              && design.get_net_list()->find_net("a_long_renamed_net") == alternate,
          "net rename left stale lookup or pin name");
}

constexpr int via_count = 2200;

void checkSpecialNet(IdbDesign& design, int style)
{
  auto* power = design.get_special_net_list()->find_net("VDD");
  require(power != nullptr && power->get_connect_type() == IdbConnectType::kPower, "missing streamed power net");
  const auto& wires = power->get_wire_list()->get_wire_list();
  require(wires.size() == 2 && wires[0]->get_num() == via_count + 1 && wires[1]->get_num() == 1,
          "partial callbacks changed wire boundaries or segment count");

  int position = 0;
  for (auto* segment : wires[0]->segments()) {
    if (position == via_count) {
      require(!segment->is_via() && segment->get_point_num() == 2 && segment->get_route_width() == 40,
              "expanded path after streamed vias was lost");
      break;
    }
    auto* via = segment->get_via();
    require(segment->is_via() && via != nullptr && via->get_name() == "VIA12", "streamed via master changed");
    require(segment->get_layer()->get_name() == "M1" && segment->get_route_width() == 0
                && segment->get_shape_type() == IdbWireShapeType::kStripe && segment->get_style() == style,
            "streamed via attributes changed");
    require(via->get_coordinate()->get_x() == position && via->get_coordinate()->get_y() == 30,
            "partial callbacks reordered or changed via coordinates");
    require(bounds(segment->get_bounding_box()) == Bounds{position - 2, 27, position + 2, 33}, "compact via bounds differ");
    ++position;
  }
  require(position == via_count, "streamed wire yielded wrong via count");
}

void testStreamingArchiveAndExport()
{
  TempDirectory temporary;
  IdbLayout layout;
  layout.get_units()->set_microns_dbu(1000);
  auto* layer = layout.get_layers()->set_layer("M1", "ROUTING");
  auto* cut = layout.get_layers()->set_layer("V1", "CUT");
  auto* top = layout.get_layers()->set_layer("M2", "ROUTING");
  auto* via_master = new IdbViaMaster();
  via_master->set_name("VIA12");
  via_master->set_type_fixed();
  via_master->get_bottom_layer_shape()->set_layer(layer);
  via_master->get_cut_layer_shape()->set_layer(cut);
  via_master->get_cut_layer_shape()->add_rect(-2, -3, 2, 3);
  via_master->get_top_layer_shape()->set_layer(top);
  via_master->set_cut_rect(-2, -3, 2, 3);
  layout.get_via_list()->add_via("VIA12")->set_instance(via_master);
  auto* master = layout.get_cell_master_list()->set_cell_master("BUF");
  master->set_width(40);
  master->set_height(20);
  master->add_term("A")->set_direction(IdbConnectDirection::kInput);
  master->add_term("Y")->set_direction(IdbConnectDirection::kOutput);
  master->add_term("VDD")->set_type(IdbConnectType::kPower);

  const auto input = temporary.path / "input.def";
  {
    std::ofstream file(input);
    file << "VERSION 5.8 ;\nDIVIDERCHAR \"/\" ;\nBUSBITCHARS \"[]\" ;\nDESIGN top ;\n"
            "UNITS DISTANCE MICRONS 1000 ;\nDIEAREA ( 0 0 ) ( 4000 4000 ) ;\n"
            "COMPONENTS 1 ;\n- u0 BUF + PLACED ( 10 10 ) N ;\nEND COMPONENTS\n"
            "PINS 1 ;\n- in + NET in + DIRECTION INPUT + USE SIGNAL ;\nEND PINS\n"
            "SPECIALNETS 1 ;\n- VDD ( u0 VDD )\n";
    for (int i = 0; i < via_count; ++i) {
      file << (i == 0 ? "  + ROUTED" : "    NEW") << " M1 0 + SHAPE STRIPE + STYLE 3 ( " << i << " 30 ) VIA12\n";
    }
    file << "    NEW M1 40 ( 0 10 ) ( 50 10 )\n"
            "  + FIXED M2 60 ( 100 20 ) ( 200 20 )\n"
            "  + USE POWER ;\nEND SPECIALNETS\n"
            "NETS 2 ;\n- in ( PIN in ) ( u0 A ) ;\n- out ( u0 Y ) ;\nEND NETS\nEND DESIGN\n";
    require(file.good(), "could not write DEF fixture");
  }

  IdbDefService source(&layout);
  require(DefRead(&source).createDb(input.c_str()), "could not read DEF fixture");
  checkSpecialNet(*source.get_design(), 3);

  const auto plain = temporary.path / "saved.def";
  const auto compressed = temporary.path / "saved.def.gz";
  require(DefWrite(&source).writeDb(plain.c_str()) && DefWrite(&source).writeDb(compressed.c_str()), "DEF export failed");
  require(readFile(plain) == readGzip(compressed), "plain and gzip DEF exports differ");

  layout.get_die()->reset();
  IdbDefService reloaded(&layout);
  require(DefRead(&reloaded).createDbGzip(compressed.c_str()), "gzip DEF reload failed");
  checkSpecialNet(*reloaded.get_design(), 3);
  const auto roundtrip = temporary.path / "reloaded.def";
  require(DefWrite(&reloaded).writeDb(roundtrip.c_str()), "round-trip DEF export failed");
  const auto original_text = readFile(plain);
  const auto reloaded_text = readFile(roundtrip);
  const auto [first, changed] = std::mismatch(original_text.begin(), original_text.end(), reloaded_text.begin(), reloaded_text.end());
  if (first != original_text.end() || changed != reloaded_text.end()) {
    throw std::runtime_error("streamed DEF round trip diverged at byte " + std::to_string(first - original_text.begin())
                             + "\noriginal: " + std::string(first, original_text.end()).substr(0, 120)
                             + "\nreloaded: " + std::string(changed, reloaded_text.end()).substr(0, 120));
  }

  const auto archive = temporary.path / "archive";
  const auto second_archive = temporary.path / "second_archive";
  require(DesignWrite(source.get_design()).writeDesign(archive.string(), false), "could not save binary design");
  IdbDefService restored(&layout);
  require(DesignRead(&layout).readDesign(restored.get_design(), archive.string(), false), "could not load binary design");
  checkSpecialNet(*restored.get_design(), 3);
  auto* wire = restored.get_design()->get_special_net_list()->find_net("VDD")->get_wire_list()->get_wire_list().at(0);
  auto& expanded = wire->get_segment_list();
  require(expanded.at(0) != expanded.at(1) && expanded.at(0)->get_via() != expanded.at(1)->get_via(),
          "legacy expansion did not provide stable, independent via segments");
  checkSpecialNet(*restored.get_design(), 3);
  require(DesignWrite(restored.get_design()).writeDesign(second_archive.string(), false), "could not resave binary design");
  for (const auto* name : {"instances.idb", "io_pins.idb", "nets.idb", "special_nets.idb"}) {
    require(readFile(archive / "design" / name) == readFile(second_archive / "design" / name), "binary round trip changed archive bytes");
  }

  const auto source_v = temporary.path / "source.v";
  const auto restored_v = temporary.path / "restored.v";
  const std::set<std::string> excluded;
  VerilogWriter(source_v.c_str(), excluded, *source.get_design(), false).writeModule();
  VerilogWriter(restored_v.c_str(), excluded, *restored.get_design(), false).writeModule();
  const auto verilog = readFile(source_v);
  require(verilog.find("module top") != std::string::npos && verilog.find("BUF") != std::string::npos,
          "Verilog export omitted module or instance");
  require(verilog == readFile(restored_v), "binary round trip changed Verilog output");
}

void testReplaceInstanceMasterScale()
{
  constexpr size_t kNumInstances = 100000;
  constexpr size_t kNumResizes = 50000;

  IdbLayout layout;
  IdbDesign design(&layout);

  auto makeMaster = [&](const std::string& name, int32_t width) {
    auto* m = layout.get_cell_master_list()->set_cell_master(name);
    m->set_width(width);
    m->set_height(20);
    m->add_term("A");
    m->add_term("Y");
    auto* vdd = m->add_term("VDD");
    vdd->set_type(IdbConnectType::kPower);
    auto* vss = m->add_term("VSS");
    vss->set_type(IdbConnectType::kGround);
    return m;
  };

  auto* buf1 = makeMaster("BUF_X1", 40);
  auto* buf2 = makeMaster("BUF_X2", 80);

  auto* vdd_net = design.createOrFindSpecialNet("VDD", IdbConnectType::kPower);
  auto* vss_net = design.createOrFindSpecialNet("VSS", IdbConnectType::kGround);
  vdd_net->add_pin_string("VDD");
  vss_net->add_pin_string("VSS");
  auto* clk_net = design.createOrFindNet("clk", IdbConnectType::kClock);

  design.get_instance_list()->init(static_cast<int32_t>(kNumInstances));
  std::vector<IdbInstance*> instances;
  instances.reserve(kNumInstances);
  std::vector<std::string> names;
  names.reserve(kNumInstances);
  std::vector<IdbPin*> vdd_pins;
  std::vector<IdbPin*> vss_pins;
  vdd_pins.reserve(kNumInstances);
  vss_pins.reserve(kNumInstances);

  for (size_t i = 0; i < kNumInstances; ++i) {
    names.push_back("u_" + std::to_string(i));
    auto* inst = design.createInstance(names.back(), buf1);
    inst->set_orient(IdbOrient::kN_R0, false);
    inst->set_coodinate(static_cast<int32_t>(i * 40), 0);
    instances.push_back(inst);
    design.connectPinToNet(inst->get_pin("A"), clk_net);
    vdd_pins.push_back(inst->get_pin_by_term("VDD"));
    vss_pins.push_back(inst->get_pin_by_term("VSS"));
  }
  require(design.connectPinsToSpecialNet(vdd_pins, vdd_net), "bulk VDD connect failed");
  require(design.connectPinsToSpecialNet(vss_pins, vss_net), "bulk VSS connect failed");
  require(vdd_net->get_instance_list()->get_num() == static_cast<int32_t>(kNumInstances),
          "VDD instance count mismatch before resizes");
  require(vdd_net->get_instance_pin_list()->get_pin_num() == kNumInstances,
          "VDD pin count mismatch before resizes");

  const auto t0 = std::chrono::steady_clock::now();
  // Half with preserve_connection=true (in-place master swap preserving all net/special-net links),
  // half with preserve_connection=false followed by wildcard PG re-materialization (iECO flush path).
  constexpr size_t kHalf = kNumResizes / 2;
  for (size_t i = 0; i < kHalf; ++i) {
    const size_t idx = i * 2;
    require(design.replaceInstanceMaster(names[idx], "BUF_X2", /*preserve_connection=*/true),
            "preserve_connection=true replaceInstanceMaster failed");
  }
  std::vector<IdbInstance*> remat_targets;
  remat_targets.reserve(kHalf);
  for (size_t i = 0; i < kHalf; ++i) {
    const size_t idx = i * 2 + 1;
    require(design.replaceInstanceMaster(names[idx], "BUF_X2", /*preserve_connection=*/false),
            "preserve_connection=false replaceInstanceMaster failed");
    design.connectPinToNet(instances[idx]->get_pin("A"), clk_net);
    remat_targets.push_back(instances[idx]);
  }
  design.materializeSpecialNetWildcardPinsForInstances(remat_targets);
  const auto t1 = std::chrono::steady_clock::now();
  const double elapsed_s = std::chrono::duration<double>(t1 - t0).count();

  require(vdd_net->get_instance_list()->get_num() == static_cast<int32_t>(kNumInstances),
          "VDD instance count mismatch after 50k resizes");
  require(vdd_net->get_instance_pin_list()->get_pin_num() == kNumInstances,
          "VDD pin count mismatch after 50k resizes");
  require(vss_net->get_instance_list()->get_num() == static_cast<int32_t>(kNumInstances),
          "VSS instance count mismatch after 50k resizes");
  require(vss_net->get_instance_pin_list()->get_pin_num() == kNumInstances,
          "VSS pin count mismatch after 50k resizes");
  require(clk_net->get_instance_list()->get_num() == static_cast<int32_t>(kNumInstances),
          "clk instance count mismatch after 50k resizes");
  require(clk_net->get_instance_pin_list()->get_pin_num() == kNumInstances,
          "clk pin count mismatch after 50k resizes");
  for (size_t i = 0; i < kNumResizes; ++i) {
    require(instances[i]->get_cell_master() == buf2, "resized instance master did not update");
    require(instances[i]->get_pin_by_term("VDD")->get_special_net() == vdd_net, "resized VDD link lost");
    require(instances[i]->get_pin_by_term("VSS")->get_special_net() == vss_net, "resized VSS link lost");
    require(instances[i]->get_pin("A")->get_net() == clk_net, "resized signal net link lost");
  }
  const std::string budget_msg =
      "50k replaceInstanceMaster on 100k instances exceeded O(1) budget: " + std::to_string(elapsed_s) + "s";
  require(elapsed_s < 5.0, budget_msg.c_str());
  std::cout << "replace_master_scale: 50k resizes on 100k instances completed in " << elapsed_s << "s\n";
}

}  // namespace

int main(int argc, char** argv)
{
  try {
    setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);
    require(argc == 2, "expected a test case name");
    const std::string_view test = argv[1];
    if (test == "fanout") {
      testHighFanout();
    } else if (test == "geometry_pg") {
      testLazyGeometryAndPg();
    } else if (test == "net_instances") {
      testNetInstances();
    } else if (test == "stream_archive_export") {
      testStreamingArchiveAndExport();
    } else if (test == "replace_master_scale") {
      testReplaceInstanceMasterScale();
    } else {
      throw std::runtime_error("unknown iDB overhaul test");
    }
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
