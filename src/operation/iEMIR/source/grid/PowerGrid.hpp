// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "Design.hpp"

namespace iemir {

enum class EdgeKind
{
  kWire,
  kVia,
  kIOModel,
};

struct GridNode
{
  std::size_t id = 0;
  int32_t layer_id = -1;
  Point location;
  bool is_source = false;
};

struct WireGeometry
{
  int32_t layer_id = -1;
  std::string layer_name;
  int32_t width = 0;
  int32_t length = 0;
};

struct ViaGeometry
{
  std::string via_name;
  std::string bottom_layer_name;
  std::string cut_layer_name;
  Point physical_location;
  int32_t cut_count = 0;
  double cut_area_um2 = 0.0;
  Rect cut_box;
};

struct GridEdge
{
  std::size_t id = 0;
  EdgeKind kind = EdgeKind::kWire;
  std::size_t first_node = 0;
  std::size_t second_node = 0;
  double resistance_ohm = 0.0;
  bool em_checkable = true;
  WireGeometry wire;
  ViaGeometry via;
};

struct SourceContactRecord
{
  std::string source_name;
  std::string net_name;
  std::string layer_name;
  Point requested;
  std::size_t node_id = 0;
  Point snapped;
  double displacement_dbu = 0.0;
  std::string contact_kind;
  std::size_t element_index = 0;
};

struct NetGrid
{
  std::string net_name;
  NetType net_type = NetType::kPower;
  std::vector<GridNode> nodes;
  std::vector<GridEdge> edges;
  std::vector<std::size_t> source_node_ids;
  std::map<uint64_t, std::vector<std::size_t>> instance_nodes;
  std::map<PinKey, std::vector<std::size_t>> instance_pin_nodes;
};

struct PowerGrid
{
  std::vector<NetGrid> nets;
  std::vector<SourceContactRecord> source_contacts;

  const NetGrid* findNet(const std::string& name) const
  {
    for (const auto& net : nets) {
      if (net.net_name == name) {
        return &net;
      }
    }
    return nullptr;
  }

  NetGrid* findNet(const std::string& name)
  {
    for (auto& net : nets) {
      if (net.net_name == name) {
        return &net;
      }
    }
    return nullptr;
  }
};

}  // namespace iemir
