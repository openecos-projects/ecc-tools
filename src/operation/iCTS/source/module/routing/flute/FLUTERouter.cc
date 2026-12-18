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
 * @file FLUTERouter.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-03-15
 * @brief FLUTE router adapter implementation for Steiner tree construction.
 */

#include "FLUTERouter.hh"

#include <cstddef>
#include <string>
#include <vector>

#include "Logger.hh"
#include "Point.hh"
#include "RootedFlute.hh"
#include "geometry/Geometry.hh"

namespace icts {

auto FLUTERouter::buildTree(const ClockTerminal& driver_terminal, const std::vector<ClockTerminal>& load_terminals) -> FLUTERouter::ClockSteinerTreeType
{
  ClockSteinerTreeType clock_tree;
  std::vector<FluteCoordinate> coordinates;
  coordinates.reserve(load_terminals.size() + 1U);
  std::vector<std::size_t> terminal_ids;
  terminal_ids.reserve(load_terminals.size() + 1U);
  const auto add_terminal = [&](const ClockTerminal& terminal) {
    coordinates.emplace_back(terminal.location.get_x(), terminal.location.get_y());
    const auto id = clock_tree.addNode(terminal.name, terminal.location, true, terminal.pin_cap, terminal.insertion_delay);
    if (id == ClockSteinerTreeType::kInvalidId) {
      CTSLOG.error(Loc::current(), "Empty or duplicate FLUTE terminal name: ", terminal.name);
    }
    return id;
  };
  terminal_ids.push_back(add_terminal(driver_terminal));
  clock_tree.setRoot(terminal_ids.front());
  for (const auto& terminal : load_terminals) {
    terminal_ids.push_back(add_terminal(terminal));
  }
  if (load_terminals.empty()) {
    return clock_tree;
  }

  bool valid_edges = true;
  auto next_steiner_id = coordinates.size();
  const auto add_steiner = [&](FluteCoordinate point) {
    std::string name;
    do {
      name = "steiner_" + std::to_string(next_steiner_id++);
    } while (clock_tree.findNode(name) != nullptr);
    return clock_tree.addNode(name, Point<int>(point.first, point.second));
  };
  const bool routed = VisitRootedFluteTree(coordinates, true, [&](FluteCoordinate point, std::size_t terminal, std::size_t parent, FluteCoordinate) {
    const auto id = terminal == kNoFluteNode ? add_steiner(point) : terminal_ids[terminal];
    if (id == ClockSteinerTreeType::kInvalidId) {
      CTSLOG.error(Loc::current(), "Unable to add a FLUTE tree node.");
    }
    if (parent != kNoFluteNode) {
      const auto distance = geometry::Manhattan(clock_tree.get_node(parent)->location, clock_tree.get_node(id)->location);
      valid_edges &= distance >= 0 && clock_tree.addEdge(parent, id, distance, distance) != ClockSteinerTreeType::kInvalidId;
    }
    return id;
  });

  if (!routed || !valid_edges || !clock_tree.validate()) {
    CTSLOG.error(Loc::current(), "Constructed FLUTE ClockSteinerTree is invalid.");
  }
  return clock_tree;
}

}  // namespace icts
