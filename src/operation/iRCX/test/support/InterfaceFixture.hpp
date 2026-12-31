// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include "TestSupport.hpp"

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <stdexcept>

#include "DataManager.hpp"
#include "CapExtractor.hpp"
#include "EnvBuilder.hpp"
#include "RCXInterface.hpp"
#include "ResExtractor.hpp"
#include "SPEFSanitizer.hpp"
#include "SPEFWriter.hpp"
#include "SpefParser.hh"
#include "Utility.hpp"
#include "TopoBuilder.hpp"
#include "VarProcessor.hpp"
#include "SignoffFixture.hpp"
#include "idm.h"
#include "reader/SpefReader.hh"

namespace ircx::test {

class InterfaceFixture
{
 public:
  InterfaceFixture() = default;

  ~InterfaceFixture()
  {
    ircx::DataManager::destroyInst();
    ircx::RCXInterface::destroyInst();
    ircx::Utility::destroyInst();
    ircx::Logger::destroyInst();
    dmInst->set_idb_def_service(nullptr);
    dmInst->set_idb_lef_service(nullptr);
  }

  void prepare(bool has_lef = true, bool has_def = true)
  {
    write("mapping.map", "conducting_layers\nM1 metal1\nvia_layers\nmarker_layers\nremove_layers\nPO\nCT\n");
    setProcess("CONDUCTOR metal1 { THICKNESS=0.1 RPSQ=0.12 }");
    write("ircx.config", R"({
      "thread_num": 1,
      "output": "output",
      "mapping_file": "mapping.map",
      "corners": [{"name":"TYPICAL", "process_file":"typical.itf", "captab_file":"typical.captab"}]
    })");

    connectDatabase(has_lef, has_def);
    auto* layout = _lef_service.get_layout();
    layout->get_die()->add_point(0, 0);
    layout->get_die()->add_point(4000, 4000);
    layout->get_die()->set_bounding_box();
    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(layout->get_layers()->set_layer("M1", "ROUTING"));
    require(layer != nullptr, "cannot create routing layer");
    layer->set_type(idb::IdbLayerType::kLayerRouting);
    layer->set_width(200);
    layer->set_direction("HORIZONTAL");
    layout->get_layers()->add_routing_layer(layer);
    for (auto direction : {idb::IdbTrackDirection::kDirectionX, idb::IdbTrackDirection::kDirectionY}) {
      auto* grid = layout->get_track_grid_list()->add_track_grid();
      grid->set_track_number(21);
      grid->get_track()->set_direction(direction);
      grid->get_track()->set_start(0);
      grid->get_track()->set_pitch(200);
      grid->add_layer_list(layer);
      layer->add_track_grid(grid);
    }

    auto* design = _def_service.get_design();
    design->set_design_name("interface_test");
    design->get_units()->set_microns_dbu(1000);
    _layer = layer;
    addNet("n0", 1000);
  }

  void addNet(const std::string& net_name, int32_t y, int32_t start = 1000, int32_t end = 2000)
  {
    auto* net = _def_service.get_design()->get_net_list()->add_net(net_name);
    auto* segment = net->get_wire_list()->add_wire()->add_segment();
    segment->set_layer(_layer);
    segment->add_point(start, y);
    segment->add_point(end, y);
  }

  void connectDatabase(bool has_lef = true, bool has_def = true)
  {
    dmInst->set_idb_lef_service(has_lef ? &_lef_service : nullptr);
    dmInst->set_idb_def_service(has_def ? &_def_service : nullptr);
  }

  void addMultiCutVia()
  {
    auto* layers = _lef_service.get_layout()->get_layers();
    auto* cut = layers->set_layer("V1", "CUT");
    auto* top = dynamic_cast<idb::IdbLayerRouting*>(layers->set_layer("M2", "ROUTING"));
    layers->add_cut_layer(cut);
    layers->add_routing_layer(top);
    top->set_direction("VERTICAL");
    top->set_width(200);
    for (auto* track : _layer->get_track_grid_list())
      top->add_track_grid(track);

    auto* master = new idb::IdbViaMaster;
    master->get_bottom_layer_shape()->set_layer(_layer);
    master->get_top_layer_shape()->set_layer(top);
    master->get_cut_layer_shape()->set_layer(cut);
    for (auto* metal : {master->get_bottom_layer_shape(), master->get_top_layer_shape()})
      metal->add_rect(-160, -60, 160, 60);
    master->get_cut_layer_shape()->add_rect(-150, -50, -50, 50);
    master->get_cut_layer_shape()->add_rect(50, -50, 150, 50);
    auto* via = new idb::IdbVia;
    via->set_name("V12_TWO_CUT");
    via->set_instance(master);
    via->set_coordinate(2000, 1000);
    auto* wire = _def_service.get_design()->get_net_list()->get_net_list().front()->get_wire_list()->add_wire()->add_segment();
    wire->set_via(via);
    wire->set_is_via(true);
    write("mapping.map", "conducting_layers\nM1 metal1\nM2 metal2\nvia_layers\nV1 via1\nmarker_layers\nremove_layers\nPO\nCT\n");
    setProcess("CONDUCTOR metal1 { THICKNESS=.1 RPSQ=.12 }\nCONDUCTOR metal2 { THICKNESS=.1 RPSQ=.12 }\n"
          "VIA via1 { FROM=metal1 TO=metal2 AREA=.01 RPV=4 }\n");
  }

  void addDensityMetal()
  {
    auto* design = _def_service.get_design();
    auto* pin = design->get_io_pin_list()->add_pin_list("floating");
    auto* shape = new idb::IdbLayerShape();
    shape->set_layer(_layer);
    shape->add_rect(0, 0, 100, 100);
    shape->add_rect(200, 0, 300, 100);
    pin->get_port_box_list().push_back(shape);
    design->get_fill_list()->add_fill_layer(_layer)->add_rect(400, 0, 500, 100);
    auto make_via = [&](int32_t x) {
      auto* master = new idb::IdbViaMaster();
      master->get_bottom_layer_shape()->set_layer(_layer);
      master->get_bottom_layer_shape()->add_rect(0, 0, 100, 100);
      master->get_bottom_layer_shape()->add_rect(200, 0, 300, 100);
      master->get_top_layer_shape()->set_layer(_layer);
      master->get_top_layer_shape()->add_rect(400, 0, 500, 100);
      auto* via = new idb::IdbVia();
      via->set_instance(master);
      via->set_coordinate(x, 0);
      return via;
    };
    auto* wire = design->get_net_list()->get_net_list().front()->get_wire_list()->add_wire()->add_segment();
    wire->set_is_via(true);
    wire->set_via(make_via(600));
    auto* special = design->get_special_net_list()->add_net("power")->get_wire_list()->add_wire()->add_segment();
    special->set_is_via(true);
    special->set_via(make_via(1200));
    special->set_layer(_layer);
    special->set_route_width(100);
    special->add_flush_point(3000,1000,0);
    special->add_point(4000,1000);
    special->add_flush_point(4000,2000,25);
    auto* patched = design->get_special_net_list()->get_net_list().front()->get_wire_list()->add_wire()->add_segment();
    patched->set_layer(_layer);
    patched->set_route_width(100);
    patched->add_point(3000,3000);
    patched->add_point(4000,3000);
    patched->set_is_rect(true);
    patched->set_delta_rect(5000,3000,5100,3100);
    patched->set_bounding_box();
    auto* fill = design->get_fill_list()->add_fill_via(make_via(50));
    fill->add_coordinate(1800, 0);
    fill->add_coordinate(2400, 0);
  }

  void setProcess(const std::string& text)
  {
    writeSignoffFixture(directory() / "typical.itf", directory() / "typical.captab", text);
  }

  void init()
  {
    RCXI.initRCX({{"-config", (_temporary.path() / "ircx.config").string()}});
  }

  const std::filesystem::path& directory() const { return _temporary.path(); }

 private:
  void write(const std::string& name, const std::string& content)
  {
    std::ofstream file(_temporary.path() / name);
    file.exceptions(std::ios::badbit | std::ios::failbit);
    file << content;
  }

  TemporaryDirectory _temporary{"ircx-interface"};
  idb::IdbLayerRouting* _layer = nullptr;
  idb::IdbLefService _lef_service;
  idb::IdbDefService _def_service{_lef_service.get_layout()};
};

void checkSignoffInput(const std::string& scenario);
void checkSignoffGeometry(const std::string& scenario);
void checkPartitionedCapacitance();
void checkSpefEscaping();
void checkGzipSpef();
void checkSpefWriter(bool check_names);
void checkSpefOpenAndPinOnlyNets();

}  // namespace ircx::test
