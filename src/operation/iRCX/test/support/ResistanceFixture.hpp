// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND.
// ***************************************************************************************
#pragma once

#include "TestSupport.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <limits>
#include <stdexcept>

#include "DataManager.hpp"
#include "Logger.hpp"
#include "RCXInterface.hpp"
#include "ResExtractor.hpp"
#include "Utility.hpp"
#include "VarProcessor.hpp"
#include "SignoffFixture.hpp"
#include "idm.h"

namespace ircx::test {

inline void expectNear(double actual, double expected)
{
  requireNear(actual, expected, 1e-10 * std::max(1.0, std::abs(expected)));
}

class ResistanceFixture
{
 public:
  ResistanceFixture()
  {
    Logger::initInst();
    Utility::initInst();
    DataManager::initInst();
    VarProcessor::initInst();
    ResExtractor::initInst();
    // DataManager::input imports a real design before loading its ITF corners.
    dmInst->set_idb_lef_service(&_lef_service);
    dmInst->set_idb_def_service(&_def_service);
    auto* design = _def_service.get_design();
    design->get_units()->set_microns_dbu(1000);
    design->get_net_list()->add_net("n0");
    design->get_net_list()->add_net("n1");
  }

  ~ResistanceFixture()
  {
    ResExtractor::destroyInst();
    VarProcessor::destroyInst();
    DataManager::destroyInst();
    RCXInterface::destroyInst();
    Utility::destroyInst();
    Logger::destroyInst();
    dmInst->set_idb_def_service(nullptr);
    dmInst->set_idb_lef_service(nullptr);
  }

  void loadProcess(const std::string& body, double scale = 1.0, double temperature = 25.0)
  {
    loadInput("GLOBAL_TEMPERATURE = 25\nHALF_NODE_SCALE_FACTOR = " + std::to_string(scale) + "\n" + body,
              "process.itf", temperature);
  }

  void loadInput(const std::string& text, const std::string& filename = "process.data", double temperature = 25.0)
  {
    writeProcess(filename, text);
    loadConfiguration(std::string(R"([{"name":"TEST","process_file":")") + filename
                      + R"(","captab_file":"fixture.captab","temperature":[)" + std::to_string(temperature) + "]}]");
    if (RCXDM.getDatabase().get_corner_data_list().size() != 1) {
      throw std::runtime_error("process was not loaded");
    }
  }

  void writeProcess(const std::string& name, const std::string& text, const std::string& captab = "fixture.captab")
  {
    writeSignoffFixture(_temporary.path() / name, _temporary.path() / captab, text);
  }
  void addRoutingLayer(const std::string& name)
  {
    auto* layers = _lef_service.get_layout()->get_layers();
    layers->add_routing_layer(layers->set_layer(name, "ROUTING"));
  }

  void loadConfiguration(const std::string& corners)
  {
    write("mapping.map", mapping_text);
    write("rcx.json", R"({"thread_num":2,"mapping_file":"mapping.map","output":"output","corners":)" + corners + "}");
    std::map<std::string, std::any> config{{"-config", (_temporary.path() / "rcx.json").string()}};
    RCXDM.input(config);
    auto& layers = RCXDM.getDatabase().get_layer_table();
    layers.register_design_layer(0, "M1");
    layers.register_design_layer(1, "V1");
  }

  void addGeometry(bool is_via = false, int32_t cut_x = 100, int32_t cut_y = 200, bool vertical = false, bool reversed = false,
                   bool adjacent = false)
  {
    auto& database = RCXDM.getDatabase();
    database.get_net_env_list().resize(2);
    for (int32_t net_idx = 0; net_idx < 2; ++net_idx) {
      std::vector<TopoNode> nodes{TopoNode(net_idx), TopoNode(net_idx)};
      nodes[0].set_point(GTLPointInt(0, 0));
      nodes[1].set_point(is_via ? GTLPointInt(0, 0) : vertical ? GTLPointInt(0, 1000) : GTLPointInt(1000, 0));
      TopoEdge edge(net_idx);
      edge.set_start_node_idx(reversed ? 1 : 0);
      edge.set_end_node_idx(reversed ? 0 : 1);
      edge.set_layer_idx(is_via ? 1 : 0);
      if (is_via) {
        edge.set_via_name("cut");
        edge.set_shape(GTLRectInt(0, 0, cut_x, cut_y));
      } else {
        const int32_t center = adjacent ? 300 * net_idx : 0;
        edge.set_shape(vertical ? GTLRectInt(-100, 0, 100, 1000) : GTLRectInt(0, center - 100, 1000, center + 100));
      }
      database.get_topo_pool().add_net(std::move(nodes), {edge});
      EdgeEnvInterval interval;
      interval.set_start_coord(0);
      interval.set_end_coord(1000);
      database.get_net_env_list()[net_idx].append_edge_interval_list({interval});
    }
    if (adjacent) {
      auto& lower = database.get_net_env_list()[0].get_edge_interval_list(0)[0];
      auto& upper = database.get_net_env_list()[1].get_edge_interval_list(0)[0];
      lower.set_upper_adjacent_edge(&database.get_topo_pool().get_net_edge_list(1)[0]);
      lower.set_upper_spacing(300);
      upper.set_lower_adjacent_edge(&database.get_topo_pool().get_net_edge_list(0)[0]);
      upper.set_lower_spacing(300);
    }
    if (!defer_geometry) RCXVP.process();
  }

  void extractAndExpect(double expected)
  {
    auto& database = RCXDM.getDatabase();
    auto before = database.get_corner_net_etch_profile_pool();
    RCXRE.extract();
    for (int32_t net_idx = 0; net_idx < 2; ++net_idx) {
      const CornerNetIdx index(0, net_idx);
      expectNear(database.get_rc_data().get_corner_net_resistance_list(index).at(0), expected);
      const auto old_intervals = before.get_item(index).get_edge_interval_list(0);
      const auto new_intervals = database.get_corner_net_etch_profile_pool().get_item(index).get_edge_interval_list(0);
      if (old_intervals.size() != new_intervals.size()) {
        throw std::runtime_error("shared geometry interval count changed");
      }
      for (size_t i = 0; i < old_intervals.size(); ++i) {
        expectNear(new_intervals[i].get_width(), old_intervals[i].get_width());
        expectNear(new_intervals[i].get_center(), old_intervals[i].get_center());
        expectNear(new_intervals[i].get_resistance_geometry().thickness, old_intervals[i].get_resistance_geometry().thickness);
        expectNear(new_intervals[i].get_start_coord(), old_intervals[i].get_start_coord());
        expectNear(new_intervals[i].get_end_coord(), old_intervals[i].get_end_coord());
        expectNear(new_intervals[i].get_lower_spacing(), old_intervals[i].get_lower_spacing());
        expectNear(new_intervals[i].get_upper_spacing(), old_intervals[i].get_upper_spacing());
      }
    }
  }

  // Reads the post-etch area fraction the interval carries after a geometry
  // pass, for the cases that pin how a window density becomes one.
  void expectFabricatedDensity(double expected)
  {
    if (defer_geometry) RCXVP.process();
    const auto& interval = RCXDM.getDatabase().get_corner_net_etch_profile_pool().get_item({0, 0}).get_edge_interval_list(0)[0];
    const auto& fabricated = interval.get_resistance_segment().fabricated_density;
    if (!fabricated) throw std::runtime_error("fabricated density was not recorded");
    expectNear(fabricated->first, expected);
    expectNear(fabricated->second, expected);
  }

  void expectInvalidGeometry()
  {
    try {
      if (defer_geometry) RCXVP.process();
      RCXRE.extract();
    } catch (const std::runtime_error&) {
      return;
    }
    throw std::runtime_error("invalid resistance geometry was accepted");
  }

  std::string mapping_text = "M1 metal1\nM2 metal2\nV1 via1\n";
  bool defer_geometry = false;

 private:
  void write(const std::string& name, const std::string& content)
  {
    std::ofstream file(_temporary.path() / name);
    file.exceptions(std::ios::badbit | std::ios::failbit);
    file << content;
  }

  TemporaryDirectory _temporary{"ircx-resistance"};
  idb::IdbLefService _lef_service;
  idb::IdbDefService _def_service{_lef_service.get_layout()};
};

inline void checkWire(const std::string& properties, double expected, double scale = 1.0, double temperature = 25.0,
               bool vertical = false, bool reversed = false)
{
  ResistanceFixture fixture;
  fixture.loadProcess("CONDUCTOR metal1 { THICKNESS=0.1 " + properties + " }", scale, temperature);
  fixture.addGeometry(false, 100, 200, vertical, reversed);
  fixture.extractAndExpect(expected);
}

inline void checkVia(const std::string& properties, double expected, int32_t cut_x = 100, int32_t cut_y = 200,
              double scale = 1.0, double temperature = 25.0)
{
  ResistanceFixture fixture;
  fixture.loadProcess("CONDUCTOR metal1 { THICKNESS=.1 RPSQ=.12 } CONDUCTOR metal2 { THICKNESS=.1 RPSQ=.12 } "
                      "VIA via1 { FROM=metal1 TO=metal2 " + properties + " }", scale, temperature);
  fixture.addGeometry(true, cut_x, cut_y);
  fixture.extractAndExpect(expected);
}

using Test = TestCase;
std::vector<Test> intervalProcessTests();
std::vector<Test> processInputTests();

}  // namespace ircx::test
