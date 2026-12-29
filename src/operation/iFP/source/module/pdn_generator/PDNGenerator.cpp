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
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "PDNGenerator.hpp"

#include <fnmatch.h>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "ReplayCapture.hpp"
#include "Utility.hpp"

namespace ifp {

void PDNGenerator::initInst()
{
  if (_pg_instance == nullptr) {
    _pg_instance = new PDNGenerator();
  }
}

PDNGenerator& PDNGenerator::getInst()
{
  if (_pg_instance == nullptr) {
    FPLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_pg_instance;
}

void PDNGenerator::destroyInst()
{
  if (_pg_instance != nullptr) {
    delete _pg_instance;
    _pg_instance = nullptr;
  }
}

// function

void PDNGenerator::generate()
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  _placed_macro_list.clear();
  _macro_top_layer_order.clear();
  _rejected_via_count = 0;
  _grown_via_counts.clear();
  for (Instance& instance : FPDM.getDatabase().get_instance_list()) {
    if (instance.get_macro() && instance.get_placed() && !instance.is_delete_instance()) {
      _placed_macro_list.push_back(&instance);
    }
  }

  PGModel pg_model;
  generatePDN(pg_model);
  if (_rejected_via_count != 0) {
    FPLOG.warn(Loc::current(), "Rejected ", _rejected_via_count, " PG via candidates without a complete legal stack.");
  }
  for (const auto& [layers, count] : _grown_via_counts) {
    FPLOG.warn(Loc::current(), "Enlarged ", count, " PG via(s) between ", layers.first, " and ", layers.second,
               " beyond the stripe overlap; check the stripe width against the via rule.");
  }
  outputPowerLocation(pg_model);

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void PDNGenerator::generatePDN(PGModel& pg_model)
{
  buildPGNet(pg_model);
  classifyDedicatedPGNets(pg_model);
  resolveAndValidateRingPlans(pg_model);
  buildRail(pg_model);
  captureReplay("rails", "PDN");
  buildStripe(pg_model);
  addUncoveredEdgeStripes(pg_model);
  alignStripeSegmentList();
  captureReplay("stripes", "PDN");
  materializeRingBars(pg_model);
  extendMeshToRings(pg_model);
  buildMandatoryRingConnections(pg_model);
  initPowerLayerPair(pg_model);
  buildLayerConnect(pg_model);
  buildMacroConnect(pg_model);
  // Repair needs the full mesh span; IO routing needs the trimmed endpoints.
  repairPGConnectivity(pg_model);
  trimStripeEnds();
  buildIOCoreConnect(pg_model);
  mergeIoWireSegmentList();
  // The first pass keeps core-boundary ends for possible IO connections.
  // Now that the IO wires exist, trim every unused stripe tail in one final
  // pass; real contacts (including IO wires and vias) are preserved.
  trimStripeEnds(false, "stripe_trim_after_io.rpt");
  mergeOverlappingViaStacks();
  trimDanglingFollowPins();
  FPI.resetPGViaAdjustment();
  FPI.adjustPGLineSegmentListByViaEnclosure();
  pruneRedundantStripes(pg_model);
  if (!pg_model.get_dedicated_pg_connections().empty()) {
    // Stabilize base PDN geometry before dedicated routing measures free space.
    FPI.adjustPGLineSegmentListByViaEnclosure();
    buildDedicatedPGConnect(pg_model);
  }
  // Validate the same wire endpoints that the DEF exporter will use.
  FPI.adjustPGLineSegmentListByViaEnclosure();
  validateRingGeometryAndClosure(pg_model);
  validatePGConnectivity(pg_model);
}

void PDNGenerator::buildPGNet(PGModel& pg_model)
{
  Monitor monitor;
  FPLOG.info(Loc::current(), "Starting...");

  Database& database = FPDM.getDatabase();
  Config& config = FPDM.getConfig();
  database.get_pg_net_list().clear();
  database.get_pg_net_name_to_idx_map().clear();
  for (PGGlobalConnect& pg_connect : FPDM.getConfig().pg_connect_list) {
    if (pg_connect.get_net_name().empty() || pg_connect.get_pin_name().empty() || pg_connect.get_net_type() == PGNetType::kNone) {
      FPLOG.error(Loc::current(), "PG connection requires a net, terminal and POWER/GROUND type.");
    }
    std::map<std::string, int32_t>::iterator pg_net_iter = database.get_pg_net_name_to_idx_map().find(pg_connect.get_net_name());
    if (pg_net_iter == database.get_pg_net_name_to_idx_map().end()) {
      PGNet pg_net;
      pg_net.set_generated(true);
      pg_net.set_name(pg_connect.get_net_name());
      pg_net.set_type(pg_connect.get_net_type());
      int32_t pg_net_idx = static_cast<int32_t>(database.get_pg_net_list().size());
      database.get_pg_net_list().push_back(pg_net);
      database.get_pg_net_name_to_idx_map()[pg_connect.get_net_name()] = pg_net_idx;
    }
    PGNet& pg_net = getPGNet(pg_connect.get_net_name());
    if (pg_net.get_type() != pg_connect.get_net_type()) {
      FPLOG.error(Loc::current(), "Conflicting POWER/GROUND types for '", pg_net.get_name(), "'.");
    }
  }

  using Terminal = std::pair<std::string, std::string>;
  std::map<Terminal, std::string> bindings;
  auto bind = [&](const Instance& instance, const std::string& pin_name, const std::string& net_name) {
    if (instance.is_delete_instance()) {
      return;
    }
    auto master = database.get_cell_master_map().find(instance.get_master_name());
    if (master != database.get_cell_master_map().end()) {
      auto pin_type = master->second.get_pg_pin_types().find(pin_name);
      if (pin_type == master->second.get_pg_pin_types().end() || pin_type->second != getPGNet(net_name).get_type()) {
        FPLOG.error(Loc::current(), "PG type mismatch or missing terminal '", instance.get_name(), "/", pin_name, "' on '", net_name, "'.");
      }
    }
    auto [iter, inserted] = bindings.emplace(Terminal{instance.get_name(), pin_name}, net_name);
    if (!inserted && iter->second != net_name) {
      FPLOG.error(Loc::current(), "Conflicting PG nets '", iter->second, "' and '", net_name, "' for '", instance.get_name(), "/", pin_name, "'.");
    }
  };

  // Import explicit netlist connections before applying global rules.
  for (Net& net : database.get_net_list()) {
    if (!database.get_pg_net_name_to_idx_map().contains(net.get_name())) {
      continue;
    }
    PGNet& pg_net = getPGNet(net.get_name());
    net.set_pdn(true);
    net.set_power(pg_net.get_type() == PGNetType::kPower);
    net.set_ground(pg_net.get_type() == PGNetType::kGround);
    for (const NetPin& pin : net.get_net_pin_list()) {
      if (pin.get_io()) {
        pg_net.add_io_pin(pin.get_pin_name(), IOPinDirection::kInOut);
      } else {
        auto instance = database.get_instance_name_to_idx_map().find(pin.get_instance_name());
        if (instance == database.get_instance_name_to_idx_map().end()) {
          FPLOG.error(Loc::current(), "Unknown instance '", pin.get_instance_name(), "' on PG net '", net.get_name(), "'.");
        }
        bind(database.get_instance_list()[instance->second], pin.get_pin_name(), net.get_name());
      }
    }
  }
  std::map<std::string, std::vector<const PGGlobalConnect*>> rules_by_pin;
  for (const PGGlobalConnect& rule : config.pg_connect_list) {
    rules_by_pin[rule.get_pin_name()].push_back(&rule);
  }
  auto matches = [](const std::string& pattern, const std::string& value) { return pattern == "*" || fnmatch(pattern.c_str(), value.c_str(), 0) == 0; };
  for (const Instance& instance : database.get_instance_list()) {
    if (instance.is_delete_instance()) {
      continue;
    }
    if (!instance.get_io_cell_net_name().empty()) {
      if (!database.get_pg_net_name_to_idx_map().contains(instance.get_io_cell_net_name())) {
        FPLOG.error(Loc::current(), "Generated supply cell '", instance.get_name(), "' uses undeclared PG net '", instance.get_io_cell_net_name(), "'.");
      }
      bind(instance, instance.get_io_cell_pin_name(), instance.get_io_cell_net_name());
    }
    auto master_iter = database.get_cell_master_map().find(instance.get_master_name());
    if (master_iter == database.get_cell_master_map().end()) {
      for (const auto& pin_shape : instance.get_pin_shape_list()) {
        auto rule_iter = rules_by_pin.find(pin_shape.get_pin_name());
        if (rule_iter == rules_by_pin.end()) {
          continue;
        }
        for (const PGGlobalConnect* rule : rule_iter->second) {
          if (matches(rule->get_instance_pattern(), instance.get_name()) && matches(rule->get_master_pattern(), instance.get_master_name())) {
            bind(instance, pin_shape.get_pin_name(), rule->get_net_name());
          }
        }
      }
      continue;
    }
    const auto& pin_types = master_iter->second.get_pg_pin_types();
    for (const auto& pin_entry : pin_types) {
      const std::string& pin_name = pin_entry.first;
      auto rule_iter = rules_by_pin.find(pin_name);
      if (rule_iter == rules_by_pin.end()) {
        continue;
      }
      for (const PGGlobalConnect* rule : rule_iter->second) {
        if (matches(rule->get_instance_pattern(), instance.get_name()) && matches(rule->get_master_pattern(), instance.get_master_name())) {
          bind(instance, pin_name, rule->get_net_name());
        }
      }
    }
  }
  for (const auto& [terminal, net_name] : bindings) {
    getPGNet(net_name).add_instance_pin(terminal.first, terminal.second);
  }
  for (const PGGlobalConnect& rule : config.pg_connect_list) {
    // Scoped rules stay explicit, so DEF reimport cannot widen their domain.
    if (rule.get_instance_pattern() == "*" && rule.get_master_pattern() == "*") {
      auto& names = getPGNet(rule.get_net_name()).get_instance_pin_name_list();
      if (std::find(names.begin(), names.end(), rule.get_pin_name()) == names.end()) {
        names.push_back(rule.get_pin_name());
      }
    }
  }
  const bool ring_needs_default_core = std::any_of(config.pg_ring_list.begin(), config.pg_ring_list.end(),
                                                   [](const PGRing& ring) { return ring.get_nets().empty(); });
  const bool needs_core_nets = !config.pg_rail_list.empty() || !config.pg_stripe_list.empty() || !config.pg_ring_list.empty();
  auto core_net = [&](const std::string& requested, PGNetType type) {
    if (!requested.empty()) {
      if (!database.get_pg_net_name_to_idx_map().contains(requested) || getPGNet(requested).get_type() != type) {
        FPLOG.error(Loc::current(), "Invalid core PG net '", requested, "'.");
      }
      return requested;
    }
    std::string result;
    for (const PGNet& net : database.get_pg_net_list()) {
      if (net.get_type() == type) {
        if (!result.empty() && needs_core_nets) {
          FPLOG.error(Loc::current(), "Multiple PG domains require explicit core_power_net and core_ground_net.");
        }
        result = net.get_name();
      }
    }
    return result;
  };
  pg_model.set_default_power_net_name(core_net(config.core_power_net, PGNetType::kPower));
  pg_model.set_default_ground_net_name(core_net(config.core_ground_net, PGNetType::kGround));
  if ((!config.pg_rail_list.empty() || !config.pg_stripe_list.empty() || ring_needs_default_core)
      && (pg_model.get_default_power_net_name().empty() || pg_model.get_default_ground_net_name().empty())) {
    FPLOG.error(Loc::current(), "Rails, stripes, and default rings require both core POWER and GROUND nets.");
  }
  resolveIOCoreConnectDefaults(pg_model);
  if (config.pg_io_core_connect.enabled) {
    for (const auto& net_name : config.pg_io_core_connect.nets) {
      auto net_it = database.get_pg_net_name_to_idx_map().find(net_name);
      if (net_it == database.get_pg_net_name_to_idx_map().end()) {
        FPLOG.error(Loc::current(), "io_core_connect refers to undeclared PG net '", net_name, "'.");
      }
      if (net_name != pg_model.get_default_power_net_name() && net_name != pg_model.get_default_ground_net_name()) {
        FPLOG.error(Loc::current(), "io_core_connect net '", net_name, "' is not the resolved core POWER/GROUND net.");
      }
    }
    for (const auto& layer_name : config.pg_io_core_connect.pin_layers) {
      if (findRoutingLayer(layer_name) == nullptr) {
        FPLOG.error(Loc::current(), "io_core_connect refers to unknown pin layer '", layer_name, "'.");
      }
    }
  }
  for (const auto& net_name : config.pg_required_net_list) {
    if (!database.get_pg_net_name_to_idx_map().contains(net_name)) {
      FPLOG.error(Loc::current(), "required_nets refers to undeclared PG net '", net_name, "'.");
    }
  }

  // Drop unmatched scoped-only PG nets so shared configs do not emit empty ghost SPECIALNETS.
  std::set<std::string> keep_nets;
  if (!pg_model.get_default_power_net_name().empty()) {
    keep_nets.insert(pg_model.get_default_power_net_name());
  }
  if (!pg_model.get_default_ground_net_name().empty()) {
    keep_nets.insert(pg_model.get_default_ground_net_name());
  }
  keep_nets.insert(config.pg_required_net_list.begin(), config.pg_required_net_list.end());
  for (const PGRing& ring : config.pg_ring_list) {
    keep_nets.insert(ring.get_nets().begin(), ring.get_nets().end());
  }
  if (config.pg_io_core_connect.enabled) {
    keep_nets.insert(config.pg_io_core_connect.nets.begin(), config.pg_io_core_connect.nets.end());
  }
  for (const Net& net : database.get_net_list()) {
    keep_nets.insert(net.get_name());
  }
  auto& pg_net_list = database.get_pg_net_list();
  const size_t before_count = pg_net_list.size();
  std::erase_if(pg_net_list, [&](const PGNet& pg_net) {
    return !keep_nets.contains(pg_net.get_name()) && pg_net.get_instance_pins().empty() && pg_net.get_io_pin_name_to_direction_map().empty()
           && pg_net.get_instance_pin_name_list().empty() && !FPI.hasExistingPGRouting(pg_net.get_name());
  });
  if (pg_net_list.size() != before_count) {
    database.get_pg_net_name_to_idx_map().clear();
    for (size_t idx = 0; idx < pg_net_list.size(); ++idx) {
      database.get_pg_net_name_to_idx_map()[pg_net_list[idx].get_name()] = static_cast<int32_t>(idx);
    }
  }
  FPLOG.info(Loc::current(), "Resolved ", bindings.size(), " instance PG terminals on ", database.get_pg_net_list().size(), " nets.");

  FPLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void PDNGenerator::classifyDedicatedPGNets(PGModel& pg_model)
{
  pg_model.clearDedicatedPGConnections();
  const Database& database = FPDM.getDatabase();
  const std::string& core_power = pg_model.get_default_power_net_name();
  const std::string& core_ground = pg_model.get_default_ground_net_name();
  const auto& instance_idx_map = database.get_instance_name_to_idx_map();
  const auto& instances = database.get_instance_list();
  const auto& masters = database.get_cell_master_map();
  const auto& routing_layers = database.get_routing_layer_name_to_idx_map();

  for (size_t net_idx = 0; net_idx < database.get_pg_net_list().size(); ++net_idx) {
    const PGNet& net = database.get_pg_net_list()[net_idx];
    const std::string& net_name = net.get_name();
    if (net.get_type() == PGNetType::kNone || net_name == core_power || net_name == core_ground) {
      continue;
    }

    // Count all logical terminals before filtering unplaced instances so a
    // 3-terminal net with one unplaced instance never looks point-to-point.
    const auto& terminals = net.get_instance_pins();
    if (terminals.empty()) {
      continue;
    }
    int32_t pad_count = 0;
    int32_t macro_count = 0;
    int32_t other_count = 0;
    std::pair<std::string, std::string> pad_terminal;
    std::pair<std::string, std::string> macro_terminal;
    for (const auto& [instance_name, pin_name] : terminals) {
      const auto inst_it = instance_idx_map.find(instance_name);
      if (inst_it == instance_idx_map.end()) {
        ++other_count;
        continue;
      }
      const Instance& instance = instances[inst_it->second];
      const auto master_it = masters.find(instance.get_master_name());
      const CellMaster* master = master_it == masters.end() ? nullptr : &master_it->second;
      const bool is_macro = instance.get_macro() || (master != nullptr && master->get_block());
      const bool is_ordinary_pad
          = !is_macro && master != nullptr && master->get_pad() && !master->get_pad_filler() && !master->get_spacer() && !master->get_corner();
      if (is_ordinary_pad) {
        if (pad_count++ == 0) {
          pad_terminal = {instance_name, pin_name};
        }
      } else if (is_macro) {
        if (macro_count++ == 0) {
          macro_terminal = {instance_name, pin_name};
        }
      } else {
        ++other_count;
      }
    }

    if (pad_count == 0 || macro_count == 0) {
      continue;
    }
    if (FPI.hasExistingPGRouting(net_name)) {
      FPLOG.info(Loc::current(), "Preserving existing routing on dedicated PG net '", net_name, "'.");
      continue;
    }
    if (terminals.size() != 2 || pad_count != 1 || macro_count != 1 || other_count != 0) {
      FPLOG.warn(Loc::current(), "Skipping automatic dedicated routing for PG net '", net_name, "' with unsupported mixed PAD/macro topology (",
                 terminals.size(), " terminals: ", pad_count, " PAD, ", macro_count, " macro, ", other_count, " other).");
      continue;
    }

    // Reject multi-PORT macros where LEF weakly-connected PORTs require
    // independent physical accesses rather than one point-to-point connection.
    const Instance& macro_inst = instances[instance_idx_map.at(macro_terminal.first)];
    const auto macro_master_it = masters.find(macro_inst.get_master_name());
    if (macro_master_it != masters.end()) {
      std::set<int32_t> macro_ports;
      for (const auto& shape : macro_master_it->second.get_pg_pin_shapes()) {
        if (shape.get_pin_name() == macro_terminal.second && routing_layers.contains(shape.get_layer_name())) {
          macro_ports.insert(shape.get_port_idx());
        }
      }
      if (macro_ports.size() > 1) {
        FPLOG.warn(Loc::current(), "Skipping automatic dedicated routing for PG net '", net_name, "': macro terminal '", macro_terminal.first, "/",
                   macro_terminal.second, "' has ", macro_ports.size(), " distinct LEF PORTs.");
        continue;
      }
    }

    pg_model.addDedicatedPGConnection(
        {static_cast<int32_t>(net_idx), net_name, pad_terminal.first, pad_terminal.second, macro_terminal.first, macro_terminal.second});
  }

  if (!pg_model.get_dedicated_pg_connections().empty()) {
    FPLOG.info(Loc::current(), "Classified ", pg_model.get_dedicated_pg_connections().size(), " dedicated PAD-to-macro PG net(s).");
  }
}

void PDNGenerator::resolveIOCoreConnectDefaults(PGModel& pg_model)
{
  auto& config = FPDM.getConfig();
  if (!config.pg_io_core_connect.enabled) {
    return;
  }

  auto& options = config.pg_io_core_connect;
  if (options.nets.empty()) {
    const auto& power_net = pg_model.get_default_power_net_name();
    const auto& ground_net = pg_model.get_default_ground_net_name();
    if (power_net.empty() || ground_net.empty()) {
      FPLOG.error(Loc::current(), "io_core_connect requires resolvable core POWER and GROUND nets when 'nets' is omitted.");
    }
    options.nets.push_back(power_net);
    if (ground_net != power_net) {
      options.nets.push_back(ground_net);
    }
  }

  if (config.pg_required_net_list.empty()) {
    config.pg_required_net_list = options.nets;
  }
}

PGNet& PDNGenerator::getPGNet(std::string net_name)
{
  Database& database = FPDM.getDatabase();
  return database.get_pg_net_list()[database.get_pg_net_name_to_idx_map()[net_name]];
}

RoutingLayer* PDNGenerator::findRoutingLayer(std::string layer_name)
{
  Database& database = FPDM.getDatabase();
  std::map<std::string, int32_t>::iterator routing_layer_iter = database.get_routing_layer_name_to_idx_map().find(layer_name);
  if (routing_layer_iter == database.get_routing_layer_name_to_idx_map().end()) {
    return nullptr;
  }
  return &database.get_routing_layer_list()[routing_layer_iter->second];
}

PlanarRect PDNGenerator::getOverlapRect(PlanarRect first_rect, PlanarRect second_rect)
{
  PlanarRect overlap_rect;
  overlap_rect.set_rect(std::max(first_rect.get_ll_x(), second_rect.get_ll_x()), std::max(first_rect.get_ll_y(), second_rect.get_ll_y()),
                        std::min(first_rect.get_ur_x(), second_rect.get_ur_x()), std::min(first_rect.get_ur_y(), second_rect.get_ur_y()));
  return overlap_rect;
}

PDNGenerator* PDNGenerator::_pg_instance = nullptr;

}  // namespace ifp
