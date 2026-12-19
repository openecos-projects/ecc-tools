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

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "FastSTATypes.hh"
#include "wire/ClockWireTechnology.hh"

namespace icts {
struct FastStaContext;
struct FastStaNet;
struct FastStaNetParasitic;

class ClockWirePhysicalIndex
{
 public:
  static auto create(const std::vector<ClockWireFixedMetal>& metal) -> std::optional<ClockWirePhysicalIndex>;
  // Query rectangles use doubled DBU, preserving odd wire half-widths.
  auto overlaps(int32_t layer_id, const ClockWireRect& rectangle, const std::string& net_name) const -> bool;
  auto parallelBlockages(int32_t layer_id, bool vertical, int64_t low, int64_t high, const ClockWireRect& enclosure, const std::string& net_name) const
      -> std::vector<std::pair<int64_t, int64_t>>;
  auto parallelBlockages(int32_t layer_id, bool vertical, int64_t low, int64_t high, int64_t longitudinal_margin, int64_t transverse_margin,
                         const std::string& net_name) const -> std::vector<std::pair<int64_t, int64_t>>;

 private:
  struct Data;
  explicit ClockWirePhysicalIndex(std::shared_ptr<const Data> data) : _data(std::move(data)) {}
  std::shared_ptr<const Data> _data;
};

struct ClockWireLeg
{
  std::size_t from;
  std::size_t to;
  std::size_t layer;
  bool fixed_layer = false;
  std::set<std::size_t> blocked_layers;
  std::map<std::size_t, std::vector<FastStaPoint>> layer_paths;
  bool pin_access_escape = false;
};

struct ClockWireTerminal
{
  FastStaNodeId node = kInvalidFastStaNodeId;
  std::size_t layer = 0;
  FastStaPoint access_point;
};

struct ClockWireSite
{
  std::string name;
  FastStaPoint point;
  std::set<std::size_t> layers;
  std::vector<ClockWireTerminal> terminals;
  std::set<std::size_t> blocked_vias;
};

struct ClockWireMetal
{
  std::size_t edge = 0;
  std::size_t layer = 0;
  ClockWireRect rect;  // Doubled DBU, including half-width wire boundaries.
};

class FastStaClockWire
{
 public:
  static auto prepareTechnology(FastStaContext& context) -> std::optional<std::string>;
  static auto reusePhysicalEnvironment(FastStaContext& context, const FastStaContext& previous, const std::unordered_set<std::string>& dirty_nets) -> void;
  static auto preparePhysicalEnvironment(FastStaContext& context, const ClockWireTechnology& technology) -> std::optional<std::string>;
  static auto expand(FastStaContext& context, FastStaNet& net) -> std::optional<std::string>;
  static auto pinMetal(FastStaContext& context, FastStaNodeId id) -> const std::vector<ClockWirePinMetal>*;
  static auto constrainPhysicalMetal(FastStaContext& context, const FastStaNet& net, const ClockWireTechnology& technology, std::vector<ClockWireSite>& sites,
                                     std::vector<ClockWireLeg>& wires) -> std::optional<std::string>;
  static auto constrainPhysicalMetal(const ClockWireTechnology& technology, const ClockWirePhysicalIndex& fixed, const std::string& net_name,
                                     std::vector<ClockWireSite>& sites, std::vector<ClockWireLeg>& wires, std::optional<double> wire_width_um,
                                     const ClockWirePhysicalIndex* active_clock = nullptr) -> std::optional<std::string>;
  static auto assignPhysicalLayers(FastStaContext& context, const FastStaNet& net, const ClockWireTechnology& technology, std::vector<ClockWireSite>& sites,
                                   std::vector<ClockWireLeg>& wires) -> std::optional<std::string>;
  static auto assignPhysicalLayers(const ClockWireTechnology& technology, const ClockWirePhysicalIndex& fixed, const std::string& net_name,
                                   std::vector<ClockWireSite>& sites, std::vector<ClockWireLeg>& wires, std::optional<double> wire_width_um,
                                   const ClockWirePhysicalIndex* active_clock = nullptr) -> std::optional<std::string>;
  static auto realizePhysicalPaths(std::vector<ClockWireSite>& sites, std::vector<ClockWireLeg>& wires) -> std::optional<std::string>;
  // Fresh layered geometry/R only, before assigning metal or terminal C.
  static auto canonicalizeAffineGeometry(FastStaNetParasitic& parasitic) -> bool;
  static auto canonicalizePhysicalTree(FastStaNetParasitic& parasitic) -> bool;
  static auto wireWidthDbu(const ClockWireTechnology& technology, std::size_t layer, std::optional<double> width_um) -> double;
  static auto stackResistance(const ClockWireTechnology& technology, std::size_t low, std::size_t high) -> double;
  static auto nearestTrack(const ClockWireLayer& layer, bool vertical, int64_t coordinate, int64_t low, int64_t high) -> std::optional<int64_t>;
  static auto pinAccess(FastStaContext& context, const ClockWireTechnology& technology, FastStaNodeId id, const std::set<std::size_t>& used_layers)
      -> std::optional<ClockWireTerminal>;
  static auto attachPinAccess(FastStaContext& context, const ClockWireTechnology& technology, std::vector<ClockWireSite>& sites,
                              std::vector<ClockWireLeg>& wires) -> std::optional<std::string>;
  static auto assignLayers(const ClockWireTechnology& technology, std::vector<ClockWireSite>& sites, std::vector<ClockWireLeg>& wires,
                           std::optional<double> wire_width_um) -> std::optional<std::string>;
  static auto assignMetalCapacitance(const ClockWireTechnology& technology, const std::vector<ClockWireMetal>& metal, FastStaNetParasitic& parasitic,
                                     const ClockWireOccupancyMap* occupancy = nullptr) -> bool;
};
}  // namespace icts
