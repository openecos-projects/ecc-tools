// SPDX-License-Identifier: MulanPSL-2.0
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <vector>

#include "IdbCellMaster.h"
#include "IdbDesign.h"
#include "IdbInstance.h"
#include "IdbLayout.h"
#include "IdbNet.h"
#include "IdbPins.h"
#include "IdbTerm.h"
#include "PlaceDBMutation.h"
#include "def_service.h"
#include "dm_config.h"
#include "idm.h"
#include "lef_service.h"

namespace {

using namespace idb;
using namespace python_interface;
namespace fs = std::filesystem;

void require(bool condition, const std::string& message)
{
  if (!condition) {
    throw std::runtime_error("test_placedb_mutation failed: " + message);
  }
}

struct TempLibFile
{
  fs::path dir;
  fs::path lib_path;

  TempLibFile()
  {
    std::string pattern = (fs::temp_directory_path() / "placedb-mut-test-XXXXXX").string();
    const char* created = mkdtemp(pattern.data());
    require(created != nullptr, "could not create temp directory");
    dir = created;
    lib_path = dir / "test_cells.lib";
    std::ofstream out(lib_path);
    require(out.is_open(), "could not write temp Liberty file");
    out << R"(
library(TestMutationCells) {
  delay_model : table_lookup;
  time_unit : "1ns";
  capacitive_load_unit(1, pf);
  voltage_unit : "1V";
  current_unit : "1mA";
  nom_voltage : 1.0;
  nom_temperature : 25.0;
  nom_process : 1.0;
  cell(BUF_X1) {
    area : 2.0;
    pin(A) { direction : input; capacitance : 0.01; }
    pin(Y) { direction : output; function : "A"; }
  }
  cell(INV_X1) {
    area : 1.0;
    pin(A) { direction : input; capacitance : 0.01; }
    pin(Y) { direction : output; function : "!A"; }
  }
  cell(AND2_X1) {
    area : 3.0;
    pin(A) { direction : input; capacitance : 0.01; }
    pin(B) { direction : input; capacitance : 0.01; }
    pin(Y) { direction : output; function : "A & B"; }
  }
}
)";
  }

  ~TempLibFile() { fs::remove_all(dir); }
};

void buildMasters(IdbLayout& layout)
{
  auto* masters = layout.get_cell_master_list();
  auto add_std = [&](const std::string& name, const std::vector<std::pair<std::string, IdbConnectDirection>>& terms) {
    auto* master = masters->set_cell_master(name);
    master->set_width(100);
    master->set_height(100);
    master->set_type(CellMasterType::kCore);
    for (const auto& [term_name, dir] : terms) {
      auto* term = master->add_term(term_name);
      term->set_type(IdbConnectType::kSignal);
      term->set_direction(dir);
    }
    return master;
  };
  add_std("BUF_X1", {{"A", IdbConnectDirection::kInput}, {"Y", IdbConnectDirection::kOutput}});
  add_std("INV_X1", {{"A", IdbConnectDirection::kInput}, {"Y", IdbConnectDirection::kOutput}});
  add_std("AND2_X1", {{"A", IdbConnectDirection::kInput}, {"B", IdbConnectDirection::kInput}, {"Y", IdbConnectDirection::kOutput}});
}

void setupHighFanoutDesign(IdbDesign& design, size_t fanout)
{
  auto* drv = design.createInstance("u_drv", "BUF_X1", IdbInstanceType::kNetlist, IdbPlacementStatus::kPlaced, IdbOrient::kN_R0, 0, 0);
  auto* net = design.createOrFindNet("n_hi", IdbConnectType::kSignal);
  require(drv != nullptr && net != nullptr, "failed to create driver or net");
  design.connectPinToNet(drv->get_pin("Y"), net);
  for (size_t i = 0; i < fanout; ++i) {
    auto* sink = design.createInstance("u_sink_" + std::to_string(i), "BUF_X1", IdbInstanceType::kNetlist,
                                       IdbPlacementStatus::kPlaced, IdbOrient::kN_R0, static_cast<int32_t>((i + 1) * 100), 0);
    require(sink != nullptr, "failed to create sink");
    design.connectPinToNet(sink->get_pin("A"), net);
  }
}

void checkNetIntegrity(IdbNet* net, size_t expected_inst_pins, const std::string& label)
{
  require(net != nullptr, label + ": net is null");
  auto* pin_list = net->get_instance_pin_list();
  require(pin_list != nullptr, label + ": pin list is null");
  const auto& pins = pin_list->get_pin_list();
  require(pins.size() == expected_inst_pins,
          label + ": expected " + std::to_string(expected_inst_pins) + " pins, got " + std::to_string(pins.size()));
  std::unordered_set<IdbPin*> unique_pins;
  for (auto* pin : pins) {
    require(pin != nullptr, label + ": null pin in list");
    require(unique_pins.insert(pin).second, label + ": duplicate pin in net pin list");
    require(pin->get_net() == net, label + ": pin->get_net() disagrees with net");
    require(pin_list->find_pin(pin) == pin, label + ": _pin_ref_index lookup missed live pin");
  }
}

void testRejectNonBufferMasters(idm::DataManager* db)
{
  auto* design = db->get_idb_design();
  auto* net = design->get_net_list()->find_net("n_hi");
  require(net != nullptr, "missing n_hi");

  for (const std::string& bad_master : {std::string("INV_X1"), std::string("AND2_X1")}) {
    BufferAction action;
    action.net_name = "n_hi";
    action.driver_pin_name = "u_drv/Y";
    action.load_pin_names = {"u_sink_0/A", "u_sink_1/A"};
    action.buffer_master_name = bad_master;
    action.x = 50;
    action.y = 0;

    const auto summary = applyBufferActions(db, {action});
    require(!summary.ok, "applyBufferActions must reject non-buffer master " + bad_master);
    require(!summary.rejected_actions.empty(), "expected preflight rejection for " + bad_master);
  }
  checkNetIntegrity(net, 41, "after non-buffer rejections");
}

void testValidBufferAndPostCompactionRollback(idm::DataManager* db)
{
  auto* design = db->get_idb_design();
  auto* net = design->get_net_list()->find_net("n_hi");
  require(net != nullptr, "missing n_hi");
  // Trigger _pin_ref_index creation (> 32 pins) before calling attach_pin_fast.
  auto* probe_pin = design->get_instance_list()->find_instance("u_sink_35")->get_pin("A");
  require(net->get_instance_pin_list()->find_pin(probe_pin) == probe_pin, "probe pin missing before buffer insert");

  // 1) Overlapping pre-compaction rollback must restore all loads cleanly with no stale index or duplicates.
  {
    BufferAction a1;
    a1.net_name = "n_hi";
    a1.driver_pin_name = "u_drv/Y";
    a1.load_pin_names = {"u_sink_0/A", "u_sink_1/A"};
    a1.buffer_master_name = "BUF_X1";
    a1.x = 50;
    a1.y = 0;

    BufferAction a2 = a1;
    a2.load_pin_names = {"u_sink_1/A", "u_sink_2/A"};
    a2.x = 60;

    const auto summary = applyBufferActions(db, {a1, a2});
    require(!summary.ok, "overlapping non-tree buffer actions must roll back");
    checkNetIntegrity(net, 41, "after pre-compaction rollback");
    require(design->get_instance_list()->find_instance("buffer_coord") == nullptr, "leaked buffer instance on pre-compaction rollback");
  }

  // 2) Post-compaction rollback: detach instance pointer on an untouched non-IO pin on n_hi so preflight passes,
  // compact_dirty_nets() strips moved loads from n_hi, then validate_mutated_net(n_hi) fails and triggers rollback().
  {
    auto* poison_inst = design->get_instance_list()->find_instance("u_sink_39");
    auto* poison_pin = poison_inst->get_pin("A");
    poison_pin->set_instance(nullptr);

    BufferAction action;
    action.net_name = "n_hi";
    action.driver_pin_name = "u_drv/Y";
    action.load_pin_names = {"u_sink_0/A", "u_sink_1/A", "u_sink_2/A"};
    action.buffer_master_name = "BUF_X1";
    action.x = 50;
    action.y = 0;

    const auto summary = applyBufferActions(db, {action});
    poison_pin->set_instance(poison_inst);
    require(!summary.ok, "post-compaction validation failure must roll back");
    // Every moved load MUST be restored to n_hi's pin list AND have pin->get_net() == n_hi!
    for (int idx : {0, 1, 2}) {
      auto* load = design->get_instance_list()->find_instance("u_sink_" + std::to_string(idx))->get_pin("A");
      require(load->get_net() == net, "post-compaction rollback cleared load->get_net()");
      require(net->get_instance_pin_list()->find_pin(load) == load,
              "post-compaction rollback failed to re-attach load to source net pin list");
    }
    checkNetIntegrity(net, 41, "after post-compaction rollback");
  }

  // 3) Genuine buffer insertion must succeed and keep _pin_ref_index valid on both source and downstream nets.
  {
    BufferAction action;
    action.net_name = "n_hi";
    action.driver_pin_name = "u_drv/Y";
    action.load_pin_names = {"u_sink_0/A", "u_sink_1/A", "u_sink_2/A"};
    action.buffer_master_name = "BUF_X1";
    action.x = 50;
    action.y = 0;

    const auto summary = applyBufferActions(db, {action});
    require(summary.ok && summary.accepted_count == 1, "genuine BUF_X1 insertion failed: " + summary.message);
    require(summary.committed_buffer_instance_names.size() == 1, "missing committed buffer name");
    require(summary.committed_downstream_net_names.size() == 1, "missing committed downstream net");
    auto* buf = design->get_instance_list()->find_instance(summary.committed_buffer_instance_names.front());
    auto* downstream = design->get_net_list()->find_net(summary.committed_downstream_net_names.front());
    require(buf != nullptr && downstream != nullptr, "committed buffer or downstream net missing");
    // n_hi: 41 - 3 loads + 1 buffer input = 39 pins. downstream: 1 buffer output + 3 loads = 4 pins.
    checkNetIntegrity(net, 39, "source net after valid BUF_X1 insert");
    checkNetIntegrity(downstream, 4, "downstream net after valid BUF_X1 insert");
    require(net->get_instance_pin_list()->find_pin(buf->get_pin("A")) == buf->get_pin("A"),
            "buffer input pin missing from source net _pin_ref_index");
  }
}

void testBufferRemovalPrimaryIoDriverGuard(idm::DataManager* db)
{
  auto* design = db->get_idb_design();
  auto* buf = design->createInstance("u_rm_buf", "BUF_X1", IdbInstanceType::kNetlist, IdbPlacementStatus::kPlaced, IdbOrient::kN_R0, 100, 100);
  auto* load_inst = design->createInstance("u_rm_load", "BUF_X1", IdbInstanceType::kNetlist, IdbPlacementStatus::kPlaced, IdbOrient::kN_R0, 200, 100);
  auto* drv_inst = design->createInstance("u_rm_drv", "BUF_X1", IdbInstanceType::kNetlist, IdbPlacementStatus::kPlaced, IdbOrient::kN_R0, 0, 100);
  auto* in_net = design->createOrFindNet("n_rm_in", IdbConnectType::kSignal);
  auto* out_net = design->createOrFindNet("n_rm_out", IdbConnectType::kSignal);
  auto* io_drv = design->createOrFindIoPin("io_extra_drv");
  require(buf && load_inst && drv_inst && in_net && out_net && io_drv, "failed to create buffer removal fixture");
  if (io_drv->get_term() == nullptr) {
    io_drv->set_term(new IdbTerm());
  }
  io_drv->get_term()->set_name("io_extra_drv");
  io_drv->get_term()->set_direction(IdbConnectDirection::kInput);
  io_drv->get_term()->set_type(IdbConnectType::kSignal);

  design->connectPinToNet(drv_inst->get_pin("Y"), in_net);
  design->connectPinToNet(buf->get_pin("A"), in_net);
  design->connectPinToNet(buf->get_pin("Y"), out_net);
  design->connectPinToNet(load_inst->get_pin("A"), out_net);
  design->connectPinToNet(io_drv, out_net);

  BufferRemovalAction action;
  action.instance_name = "u_rm_buf";
  action.buffer_master_name = "BUF_X1";
  action.net_name = "n_rm_in";
  action.downstream_net_name = "n_rm_out";

  // Primary input IO port on out_net is a second driver: removal must be rejected!
  const auto rejected = applyBufferRemovals(db, {action});
  require(!rejected.ok, "applyBufferRemovals must reject when output net also has a primary input IO driver");
  require(design->get_instance_list()->find_instance("u_rm_buf") != nullptr, "buffer was removed despite IO driver");

  // Replacing primary input IO driver with a primary output IO load should allow safe removal.
  require(design->removeIoPinSafe(io_drv), "removeIoPinSafe failed");
  auto* io_load = design->createOrFindIoPin("io_out_load");
  if (io_load->get_term() == nullptr) {
    io_load->set_term(new IdbTerm());
  }
  io_load->get_term()->set_name("io_out_load");
  io_load->get_term()->set_direction(IdbConnectDirection::kOutput);
  io_load->get_term()->set_type(IdbConnectType::kSignal);
  design->connectPinToNet(io_load, out_net);

  const auto accepted = applyBufferRemovals(db, {action});
  require(accepted.ok && accepted.removed_count == 1,
          "applyBufferRemovals should accept buffer driving a primary output load: " + accepted.message);
  require(design->get_instance_list()->find_instance("u_rm_buf") == nullptr, "buffer was not removed");
}

}  // namespace

int main()
{
  try {
    setenv("ECC_LOGGER_THROW_ON_ERROR", "1", 1);
    TempLibFile lib_file;
    idm::DataManager db;
    db.get_config().set_lib_paths({lib_file.lib_path.string()});
    require(db.readLib({lib_file.lib_path.string()}), "failed to read synthetic Liberty library");
    IdbLefService lef_service;
    IdbDefService def_service(lef_service.get_layout());
    db.set_idb_lef_service(&lef_service);
    db.set_idb_def_service(&def_service);
    auto* design = db.get_idb_design();
    auto* layout = db.get_idb_layout();
    require(design != nullptr && layout != nullptr, "IDB not initialized");
    buildMasters(*layout);
    setupHighFanoutDesign(*design, 40);

    testRejectNonBufferMasters(&db);
    testValidBufferAndPostCompactionRollback(&db);
    testBufferRemovalPrimaryIoDriverGuard(&db);
    std::cout << "test_placedb_mutation: all checks passed\n";
    return 0;
  } catch (const std::exception& err) {
    std::cerr << err.what() << '\n';
    return 1;
  }
}
