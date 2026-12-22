// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace iemir {

enum class NetType
{
  kPower,
  kGround,
};

struct Point
{
  int32_t x = 0;
  int32_t y = 0;
  bool operator==(const Point&) const = default;
};

struct Rect
{
  int32_t low_x = 0;
  int32_t low_y = 0;
  int32_t high_x = 0;
  int32_t high_y = 0;
  bool operator==(const Rect&) const = default;
};

struct WireSegment
{
  int32_t layer_id = -1;
  std::string layer_name;
  Point start;
  Point end;
  int32_t width = 0;
  bool em_checkable = true;
};

struct PhysicalVia
{
  std::string name;
  std::string bottom_layer_name;
  std::string top_layer_name;
  std::string cut_layer_name;
  int32_t bottom_layer_id = -1;
  int32_t top_layer_id = -1;
  Point location;
  int32_t cut_count = 0;
  double cut_area_um2 = 0.0;
  Rect cut_box;  // Relative to location in DBU.
  // Relative landing metal rectangles in DBU. When has_explicit_landing_geometry
  // is true, only these rectangles can contact pins (empty means no metal).
  // When false (synthetic vias without landing shapes), the via center is used.
  std::vector<Rect> bottom_boxes;
  std::vector<Rect> top_boxes;
  bool has_explicit_landing_geometry = false;
};

struct PinKey
{
  uint64_t instance_id = 0;
  std::string pin_name;
  auto operator<=>(const PinKey&) const = default;
};

struct PinShape
{
  uint64_t instance_id = 0;
  std::string pin_name;
  int32_t layer_id = -1;
  Point center;
  Rect box;
};

struct PGPinConnection
{
  bool has_non_device_geometry = false;  // Routing, cut, via, or unresolved shapes (blocks well-contact inheritance).
  bool has_routing_metal = false;        // Explicit routing-metal pin rectangles exist in LEF.
  bool is_pg_use = true;                 // LEF pin USE matches POWER/GROUND (false for tied-off SIGNAL pins).
};

struct PhysicalNet
{
  std::string name;
  NetType type = NetType::kPower;
  std::vector<WireSegment> wires;
  std::vector<PhysicalVia> vias;
  std::vector<PinShape> pin_shapes;
  // DEF membership is retained even for LEF device-layer pins without metal.
  std::map<PinKey, PGPinConnection> pin_connections;
};

struct Design
{
  std::string name;
  int32_t micron_dbu = 0;
  std::unordered_map<std::string, uint64_t> instance_name_to_id;
  std::unordered_map<uint64_t, std::string> instance_id_to_name;
  std::unordered_map<uint64_t, std::string> instance_id_to_master;
  std::map<int32_t, std::string> layer_names;
  std::vector<PhysicalNet> nets;

  std::string formatInstance(uint64_t instance_id) const
  {
    const auto name_it = instance_id_to_name.find(instance_id);
    const auto master_it = instance_id_to_master.find(instance_id);
    const bool has_name = name_it != instance_id_to_name.end() && !name_it->second.empty();
    const bool has_master = master_it != instance_id_to_master.end() && !master_it->second.empty();
    if (has_name && has_master) {
      return name_it->second + " (id=" + std::to_string(instance_id) + ", master=" + master_it->second + ")";
    }
    if (has_name) {
      return name_it->second + " (id=" + std::to_string(instance_id) + ")";
    }
    if (has_master) {
      return "instance " + std::to_string(instance_id) + " (master=" + master_it->second + ")";
    }
    return "instance " + std::to_string(instance_id);
  }

  double dbuToMicron(int32_t value) const
  {
    return micron_dbu > 0 ? static_cast<double>(value) / static_cast<double>(micron_dbu) : static_cast<double>(value);
  }

  std::string layerName(int32_t layer_id) const
  {
    if (auto it = layer_names.find(layer_id); it != layer_names.end() && !it->second.empty()) {
      return it->second;
    }
    return "LAYER" + std::to_string(layer_id);
  }

  const PhysicalNet* findNet(const std::string& net_name) const
  {
    for (const auto& net : nets) {
      if (net.name == net_name) {
        return &net;
      }
    }
    return nullptr;
  }
};

}  // namespace iemir
