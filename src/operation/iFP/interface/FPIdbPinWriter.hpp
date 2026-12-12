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

#include <algorithm>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "Database.hpp"
#include "FPIdbSupply.hpp"
#include "IOCellPlacer.hpp"
#include "IdbDesign.h"
#include "IdbLayout.h"
#include "Logger.hpp"
#include "json.hpp"

namespace ifp::detail {

struct PGIOPinPlan
{
  std::string name;
  PGNetType type;
  std::vector<IOPort> ports;
};

inline std::set<std::string> nonPowerPadMasters(const Config& config)
{
  std::set<std::string> excluded;
  if (config.io_cell_definition_file.empty()) {
    return excluded;
  }
  std::ifstream stream(config.io_cell_definition_file);
  if (!stream) {
    FPLOG.error(Loc::current(), "Cannot read IO cell definition '", config.io_cell_definition_file, "'.");
  }
  nlohmann::json definition;
  stream >> definition;
  for (const auto* key : {"ring_cells", "filler_masters"}) {
    for (const auto& member : definition.value(key, nlohmann::json::array())) {
      excluded.insert(member.at("master").get<std::string>());
    }
  }
  if (definition.contains("corner")) {
    excluded.insert(definition.at("corner").at("master").get<std::string>());
  }
  return excluded;
}

inline std::vector<PGIOPinPlan> planPGIOPins(const Config& config, const Database& database, idb::IdbDesign& design, idb::IdbLayout& layout)
{
  if (config.io_placer_mode != IOPlacerMode::kIOCell || database.get_pg_net_list().empty()) {
    return {};
  }

  const auto excluded_masters = nonPowerPadMasters(config);
  using PadTerminals = std::map<std::pair<std::string, std::string>, const Instance*>;
  std::map<std::string, PadTerminals> pads_by_net;
  auto add_pad = [&](const std::string& net, const Instance& instance, const std::string& pin) {
    const auto master = database.get_cell_master_map().find(instance.get_master_name());
    if (!instance.get_placed() || instance.is_delete_instance() || instance.get_macro() || pin.empty() || instance.get_name().starts_with("IO_RING_")
        || instance.get_name().starts_with("IO_CORNER_") || instance.get_name().starts_with("IO_FILL_") || excluded_masters.contains(instance.get_master_name())
        || master == database.get_cell_master_map().end() || !master->second.get_pad() || master->second.get_pad_filler() || master->second.get_spacer()
        || master->second.get_corner()) {
      return;
    }
    pads_by_net[net].emplace(std::make_pair(instance.get_name(), pin), &instance);
  };

  for (const auto& instance : database.get_instance_list()) {
    if (!instance.get_io_cell_net_name().empty()) {
      add_pad(instance.get_io_cell_net_name(), instance, instance.get_io_cell_pin_name());
    }
  }
  using Terminal = std::pair<std::string, std::string>;
  std::map<std::string, std::set<Terminal>> explicit_pins;
  for (const auto& net : database.get_net_list()) {
    for (const auto& pin : net.get_net_pin_list()) {
      if (!pin.get_io() && net.get_pdn()) {
        explicit_pins[net.get_name()].emplace(pin.get_instance_name(), pin.get_pin_name());
      }
    }
  }

  std::vector<PGIOPinPlan> plans;
  std::set<std::string> names;
  for (const auto& net : database.get_pg_net_list()) {
    const auto& name = net.get_name();
    const auto& wildcards = net.get_instance_pin_name_list();
    for (const auto& [instance_name, pin] : net.get_instance_pins()) {
      const auto idx = database.get_instance_name_to_idx_map().find(instance_name);
      if (idx == database.get_instance_name_to_idx_map().end()) {
        continue;
      }
      const auto& instance = database.get_instance_list().at(idx->second);
      if ((instance.get_io_cell_net_name().empty() || instance.get_io_cell_net_name() == name)
          && (std::find(wildcards.begin(), wildcards.end(), pin) == wildcards.end() || explicit_pins[name].contains({instance_name, pin}))) {
        add_pad(name, instance, pin);
      }
    }
    auto& pads = pads_by_net[name];
    PGIOPinPlan plan{name, net.get_type(), {}};
    for (const auto& [terminal, pad] : pads) {
      const auto& master = database.get_cell_master_map().at(pad->get_master_name());
      auto port = IOCellPlacer::buildEmbeddedPadPort(*pad, master.get_pg_pin_shapes(), terminal.second, /*prefer_non_core_port=*/true);
      if (!port) {
        FPLOG.warn(Loc::current(), "No routing access rectangle for PG pin '", name, "' on PAD '", terminal.first, "/", terminal.second, "'.");
        continue;
      }
      auto* layer = layout.get_layers()->find_layer(port->get_layer_name());
      if (layer == nullptr || !layer->is_routing()) {
        FPLOG.error(Loc::current(), "Unknown routing layer '", port->get_layer_name(), "' for PG pin '", name, "'.");
      }
      plan.ports.push_back(*port);
    }
    if (plan.ports.empty()) {
      continue;
    }
    if (!names.insert(name).second) {
      FPLOG.error(Loc::current(), "Duplicate PG IO pin '", name, "'.");
    }
    if (auto* existing = design.get_io_pin_list()->find_pin(name); existing != nullptr && !isPGIOPin(*existing, config)) {
      FPLOG.error(Loc::current(), "PG IO pin '", name, "' collides with a signal IO pin.");
    }
    plans.push_back(std::move(plan));
  }
  return plans;
}

inline void writePGIOPin(idb::IdbDesign& design, idb::IdbLayout& layout, idb::IdbSpecialNet& net, const PGIOPinPlan& plan)
{
  const auto& name = plan.name;
  if (auto* existing = design.get_io_pin_list()->find_pin(name); existing != nullptr) {
    design.removeIoPinSafe(existing);
  }
  auto* pin = design.createOrFindIoPin(name, idb::IdbCreatePolicy::kErrorIfExists);
  if (pin == nullptr) {
    FPLOG.error(Loc::current(), "Cannot create PG physical IO pin '", name, "'.");
  }
  pin->set_as_io();
  pin->set_net_name(name);
  pin->set_orient(idb::IdbOrient::kN_R0);
  auto* term = pin->get_term();
  if (term == nullptr) {
    term = pin->set_term(nullptr);
  }
  term->set_name(name);
  term->set_direction(idb::IdbConnectDirection::kInOut);
  term->set_type(plan.type == PGNetType::kPower ? idb::IdbConnectType::kPower : idb::IdbConnectType::kGround);
  term->set_special(true);
  term->set_has_port(true);
  term->set_placement_status_fix();

  for (const auto& port : plan.ports) {
    auto* idb_port = term->add_port();
    idb_port->set_orient(idb::IdbOrient::kN_R0);
    idb_port->set_placement_status_fix();
    auto* shape = idb_port->add_layer_shape();
    shape->set_type_rect();
    shape->set_layer(layout.get_layers()->find_layer(port.get_layer_name()));
    shape->add_rect(port.get_ll_x() - port.get_x(), port.get_ll_y() - port.get_y(), port.get_ur_x() - port.get_x(), port.get_ur_y() - port.get_y());
    idb_port->set_coordinate(port.get_x(), port.get_y());
  }
  const auto& anchor = plan.ports.front();
  pin->set_location(anchor.get_x(), anchor.get_y());
  pin->set_average_coordinate(anchor.get_x(), anchor.get_y());
  pin->set_bounding_box();
  if (!design.connectPinToSpecialNet(pin, &net)) {
    FPLOG.error(Loc::current(), "Cannot bind PG physical IO pin '", name, "' to its special net.");
  }
  FPLOG.info(Loc::current(), "Created PG physical IO pin '", name, "' with ", plan.ports.size(), " port(s).");
}

}  // namespace ifp::detail
