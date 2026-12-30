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
/**
 * @file Router.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-03-08
 * @brief Unified routing dispatch facade implementation
 */

#include "Router.hh"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Inst.hh"
#include "Logger.hh"
#include "Net.hh"
#include "Pin.hh"
#include "Point.hh"
#include "RoutingTerminal.hh"
#include "SteinerTree.hh"
#include "flute/FLUTERouter.hh"
#include "geometry/Geometry.hh"
#include "routing/legalization/LocalLegalization.hh"
#include "routing/route_geometry/ClockRouteObstacles.hh"
#include "routing/route_geometry/PinLocation.hh"

namespace icts {
namespace {

auto WriteBackPinLocations(const std::vector<Pin*>& pins, const std::vector<Point<int>>& points) -> void
{
  const auto count = std::min(pins.size(), points.size());
  for (std::size_t i = 0; i < count; ++i) {
    auto* pin = pins.at(i);
    if (pin == nullptr) {
      continue;
    }
    pin->set_location(points.at(i));
    auto* inst = pin->get_inst();
    if (inst != nullptr) {
      inst->set_location(points.at(i));
    }
  }
}

auto MakeTerminal(const Pin* pin) -> Router::ClockTerminal
{
  Router::ClockTerminal terminal;
  if (pin == nullptr) {
    return terminal;
  }
  auto* inst = pin->get_inst();
  terminal.name = inst != nullptr ? (inst->get_name() + "/" + pin->get_name()) : pin->get_name();
  terminal.location = pin->get_location();
  terminal.pin_cap = 0.0;
  terminal.insertion_delay = 0.0;
  return terminal;
}

auto HasOverlappingTerminalLocation(const Router::ClockTerminal& driver_terminal, const std::vector<Router::ClockTerminal>& load_terminals) -> bool
{
  std::vector<Point<int>> terminal_locations;
  terminal_locations.reserve(load_terminals.size() + 1U);
  terminal_locations.push_back(driver_terminal.location);
  for (const auto& load_terminal : load_terminals) {
    terminal_locations.push_back(load_terminal.location);
  }

  std::ranges::sort(terminal_locations, [](const Point<int>& lhs, const Point<int>& rhs) -> bool {
    if (lhs.get_x() != rhs.get_x()) {
      return lhs.get_x() < rhs.get_x();
    }
    return lhs.get_y() < rhs.get_y();
  });

  for (std::size_t i = 1U; i < terminal_locations.size(); ++i) {
    if (terminal_locations.at(i - 1U) == terminal_locations.at(i)) {
      return true;
    }
  }
  return false;
}

auto LegalizeFluteLoadTerminals(const Router::ClockTerminal& driver_terminal, const std::vector<Router::ClockTerminal>& load_terminals)
    -> std::vector<Router::ClockTerminal>
{
  const bool driver_overlap = std::ranges::any_of(load_terminals, [&](const auto& terminal) -> auto { return terminal.location == driver_terminal.location; });
  if (!driver_overlap) {
    return load_terminals;
  }

  std::vector<Router::ClockTerminal> legalized_terminals = load_terminals;
  std::vector<Point<int>> movable_points;
  movable_points.reserve(legalized_terminals.size());
  for (const auto& load_terminal : legalized_terminals) {
    movable_points.push_back(load_terminal.location);
  }

  LocalLegalization::Config legalization_config;
  legalization_config.failure_policy = LocalLegalization::FailurePolicy::kKeepOriginal;
  auto result = LocalLegalization::legalize(movable_points, std::vector<Point<int>>{driver_terminal.location}, LocalLegalization::RegionType{},
                                            LocalLegalization::RegionType{}, legalization_config);
  if (result.legalized_points.size() != legalized_terminals.size()) {
    CTSLOG.warn(Loc::current(), "Router: terminal legalization before FLUTE returned an unexpected point count; continuing with original locations.");
    return load_terminals;
  }

  for (std::size_t i = 0; i < legalized_terminals.size(); ++i) {
    legalized_terminals.at(i).location = result.legalized_points.at(i);
  }

  if (!result.success || HasOverlappingTerminalLocation(driver_terminal, legalized_terminals)) {
    CTSLOG.warn(Loc::current(), "Router: terminal legalization before FLUTE did not fully resolve overlaps; continuing with original locations.");
    return load_terminals;
  }

  return legalized_terminals;
}

auto BuildClockStarTree(const Router::ClockTerminal& driver_terminal, const std::vector<Router::ClockTerminal>& load_terminals) -> Router::ClockSteinerTreeType
{
  Router::ClockSteinerTreeType route_tree;
  const auto root_id = route_tree.addNode(driver_terminal.name, driver_terminal.location, true, driver_terminal.pin_cap, driver_terminal.insertion_delay);
  if (root_id == Router::ClockSteinerTreeType::kInvalidId) {
    return {};
  }
  route_tree.setRoot(root_id);

  for (const auto& load_terminal : load_terminals) {
    const auto load_id = route_tree.addNode(load_terminal.name, load_terminal.location, true, load_terminal.pin_cap, load_terminal.insertion_delay);
    if (load_id == Router::ClockSteinerTreeType::kInvalidId) {
      return {};
    }

    const auto distance = geometry::Manhattan(driver_terminal.location, load_terminal.location);
    const auto edge_id = route_tree.addEdge(root_id, load_id, distance, distance);
    if (edge_id == Router::ClockSteinerTreeType::kInvalidId) {
      return {};
    }
  }

  return route_tree.validate() ? route_tree : Router::ClockSteinerTreeType{};
}

}  // namespace

auto Router::buildFluteTree(const ClockTerminal& driver_terminal, const std::vector<ClockTerminal>& load_terminals) -> Router::ClockSteinerTreeType
{
  return FLUTERouter::buildTree(driver_terminal, LegalizeFluteLoadTerminals(driver_terminal, load_terminals));
}

auto Router::installClockRouteObstructions(ClockRouteObstructions obstructions) -> void
{
  if (obstructions.vertical_blocked.empty() && obstructions.horizontal_blocked.empty() && obstructions.via_blocked.empty()) {
    ClockRouteObstacles::install(nullptr);
    return;
  }
  std::shared_ptr<const ClockRouteObstacles> macro_access;
  if (obstructions.has_placement_halo_pinch) {
    macro_access = std::make_shared<const ClockRouteObstacles>(std::move(obstructions.physical_vertical_blocked),
                                                               std::move(obstructions.physical_horizontal_blocked), obstructions.via_blocked);
  }
  auto primary = std::make_shared<const ClockRouteObstacles>(std::move(obstructions.vertical_blocked), std::move(obstructions.horizontal_blocked),
                                                             std::move(obstructions.via_blocked));
  ClockRouteObstacles::install(std::move(primary), std::move(macro_access));
}

auto Router::installClockRouteObstructions(std::vector<ClockWireRect> vertical_blocked, std::vector<ClockWireRect> horizontal_blocked,
                                           std::vector<ClockWireRect> via_blocked) -> void
{
  ClockRouteObstructions obstructions;
  obstructions.vertical_blocked = std::move(vertical_blocked);
  obstructions.horizontal_blocked = std::move(horizontal_blocked);
  obstructions.via_blocked = std::move(via_blocked);
  installClockRouteObstructions(std::move(obstructions));
}

auto Router::clearClockRouteObstructions() -> void
{
  ClockRouteObstacles::install(nullptr);
}

auto Router::buildClockNetTree(const Net& net) -> Router::ClockSteinerTreeType
{
  if (net.get_driver() == nullptr || net.get_loads().empty()) {
    return {};
  }

  std::vector<Router::ClockTerminal> load_terminals;
  load_terminals.reserve(net.get_loads().size());
  for (auto* load : net.get_loads()) {
    if (load == nullptr) {
      continue;
    }
    load_terminals.push_back(MakeTerminal(load));
  }
  if (load_terminals.empty()) {
    return {};
  }

  const auto driver_terminal = MakeTerminal(net.get_driver());
  if (load_terminals.size() == 1U) {
    return BuildClockStarTree(driver_terminal, load_terminals);
  }

  return buildFluteTree(driver_terminal, load_terminals);
}

auto Router::buildRoutedClockNetTree(const Net& net) -> ClockSteinerTreeType
{
  if (net.get_driver() == nullptr) {
    return {};
  }
  const auto driver = MakeTerminal(net.get_driver());
  std::set<std::pair<int, int>> locations{{driver.location.get_x(), driver.location.get_y()}};
  std::vector<ClockTerminal> loads;
  std::unordered_set<std::string> macro_terminal_names;
  std::map<std::pair<int, int>, std::string> terminal_names_by_location;
  loads.reserve(net.get_loads().size());
  for (const auto* load : net.get_loads()) {
    if (load != nullptr && locations.emplace(load->get_location().get_x(), load->get_location().get_y()).second) {
      const auto terminal = MakeTerminal(load);
      terminal_names_by_location.emplace(std::pair{load->get_location().get_x(), load->get_location().get_y()}, terminal.name);
      if (load->get_inst() != nullptr && load->get_inst()->is_macro_block()) {
        macro_terminal_names.insert(terminal.name);
      }
      loads.push_back(terminal);
    } else if (load != nullptr && load->get_inst() != nullptr && load->get_inst()->is_macro_block()) {
      if (const auto found = terminal_names_by_location.find({load->get_location().get_x(), load->get_location().get_y()});
          found != terminal_names_by_location.end()) {
        macro_terminal_names.insert(found->second);
      }
    }
  }
  // FastSTA attaches co-located terminals to the same route vertex. Moving
  // them apart here would create geometry that was never priced by clustering.
  const auto topology = loads.size() < 2U ? BuildClockStarTree(driver, loads) : FLUTERouter::buildTree(driver, loads);
  const bool dedicated_macro_leaf = net.get_loads().size() == 1U && net.get_loads().front() != nullptr && net.get_loads().front()->get_inst() != nullptr
                                    && net.get_loads().front()->get_inst()->is_macro_block();

  const auto routed = RouteClockTree(topology, dedicated_macro_leaf);
  if (routed.node_count() == 0U && topology.node_count() != 0U) {
    CTSLOG.warn(Loc::current(), "Router: clock net is unroutable around the installed obstructions.");
  }
  return routed;
}

auto Router::legalizePins(std::vector<Pin*>& movable_pins, const std::vector<Pin*>& fixed_pins, const LegalizationRegion& feasible_region,
                          const LegalizationRegion& block_region) -> Router::LegalizationOutput
{
  return legalizePins(movable_pins, fixed_pins, feasible_region, block_region, LegalizationConfig{});
}

auto Router::legalizePins(std::vector<Pin*>& movable_pins, const std::vector<Pin*>& fixed_pins, const LegalizationRegion& feasible_region,
                          const LegalizationRegion& block_region, const LegalizationConfig& config) -> Router::LegalizationOutput
{
  auto movable_points = PinLocation::collectPinLocations(movable_pins);
  const auto fixed_points = PinLocation::collectPinLocations(fixed_pins);
  auto result = LocalLegalization::legalize(movable_points, fixed_points, feasible_region, block_region, config);
  if (!result.success) {
    CTSLOG.warn(Loc::current(), "Router::legalizePins did not produce a successful legalization result.");
  }
  if (result.success || config.failure_policy == LocalLegalization::FailurePolicy::kKeepOriginal) {
    WriteBackPinLocations(movable_pins, result.legalized_points);
  }
  return result;
}

}  // namespace icts
