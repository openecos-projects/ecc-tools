// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>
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

enum class Orient : uint8_t
{
  kN = 0,   // R0
  kW,       // R90
  kS,       // R180
  kE,       // R270
  kFN,      // MY
  kFE,      // MY90
  kFS,      // MX
  kFW,      // MX90
};

struct LocalPinRect
{
  std::string pin_name;
  std::string layer_name;
  int32_t layer_id = -1;
  Rect box;
};

struct PlacedIOInstance
{
  uint64_t instance_id = 0;
  std::string instance_name;
  std::string master_name;
  Point origin;
  Orient orient = Orient::kN;
  int32_t master_width = 0;
  int32_t master_height = 0;
  int32_t master_origin_x = 0;
  int32_t master_origin_y = 0;
};

struct CutLayerPair
{
  std::string lower_layer;
  std::string upper_layer;
};

struct PointD
{
  double x = 0.0;
  double y = 0.0;
};

inline PointD transformLocalPointD(PointD local, const PlacedIOInstance& inst)
{
  const double w = static_cast<double>(inst.master_width);
  const double h = static_cast<double>(inst.master_height);
  double tx = local.x;
  double ty = local.y;
  switch (inst.orient) {
    case Orient::kN:
      tx = local.x;
      ty = local.y;
      break;
    case Orient::kW:
      tx = h - local.y;
      ty = local.x;
      break;
    case Orient::kS:
      tx = w - local.x;
      ty = h - local.y;
      break;
    case Orient::kE:
      tx = local.y;
      ty = w - local.x;
      break;
    case Orient::kFN:
      tx = w - local.x;
      ty = local.y;
      break;
    case Orient::kFS:
      tx = local.x;
      ty = h - local.y;
      break;
    case Orient::kFW:
      tx = local.y;
      ty = local.x;
      break;
    case Orient::kFE:
      tx = h - local.y;
      ty = w - local.x;
      break;
  }
  return PointD{static_cast<double>(inst.origin.x) + tx, static_cast<double>(inst.origin.y) + ty};
}

inline PointD inverseTransformPointD(PointD chip, const PlacedIOInstance& inst)
{
  const double dx = chip.x - static_cast<double>(inst.origin.x);
  const double dy = chip.y - static_cast<double>(inst.origin.y);
  const double w = static_cast<double>(inst.master_width);
  const double h = static_cast<double>(inst.master_height);
  switch (inst.orient) {
    case Orient::kN:
      return PointD{dx, dy};
    case Orient::kW:
      return PointD{dy, h - dx};
    case Orient::kS:
      return PointD{w - dx, h - dy};
    case Orient::kE:
      return PointD{w - dy, dx};
    case Orient::kFN:
      return PointD{w - dx, dy};
    case Orient::kFS:
      return PointD{dx, h - dy};
    case Orient::kFW:
      return PointD{dy, dx};
    case Orient::kFE:
      return PointD{w - dy, h - dx};
  }
  return PointD{dx, dy};
}

inline Rect inverseTransformRect(const Rect& chip_rect, const PlacedIOInstance& inst)
{
  const PointD p0 = inverseTransformPointD(PointD{static_cast<double>(chip_rect.low_x),
                                                  static_cast<double>(chip_rect.low_y)},
                                           inst);
  const PointD p1 = inverseTransformPointD(PointD{static_cast<double>(chip_rect.high_x),
                                                  static_cast<double>(chip_rect.high_y)},
                                           inst);
  return Rect{
      static_cast<int32_t>(std::floor(std::min(p0.x, p1.x))),
      static_cast<int32_t>(std::floor(std::min(p0.y, p1.y))),
      static_cast<int32_t>(std::ceil(std::max(p0.x, p1.x))),
      static_cast<int32_t>(std::ceil(std::max(p0.y, p1.y))),
  };
}

inline std::pair<int, int> transformLocalNormal(int nx, int ny, Orient orient)
{
  switch (orient) {
    case Orient::kN:
      return {nx, ny};
    case Orient::kW:
      return {-ny, nx};
    case Orient::kS:
      return {-nx, -ny};
    case Orient::kE:
      return {ny, -nx};
    case Orient::kFN:
      return {-nx, ny};
    case Orient::kFS:
      return {nx, -ny};
    case Orient::kFW:
      return {ny, nx};
    case Orient::kFE:
      return {-ny, -nx};
  }
  return {nx, ny};
}

inline Point transformLocalPoint(Point local, const PlacedIOInstance& inst)
{
  const int64_t x = local.x;
  const int64_t y = local.y;
  const int64_t w = inst.master_width;
  const int64_t h = inst.master_height;
  int64_t tx = x;
  int64_t ty = y;
  switch (inst.orient) {
    case Orient::kN:
      tx = x;
      ty = y;
      break;
    case Orient::kW:
      tx = h - y;
      ty = x;
      break;
    case Orient::kS:
      tx = w - x;
      ty = h - y;
      break;
    case Orient::kE:
      tx = y;
      ty = w - x;
      break;
    case Orient::kFN:
      tx = w - x;
      ty = y;
      break;
    case Orient::kFS:
      tx = x;
      ty = h - y;
      break;
    case Orient::kFW:
      tx = y;
      ty = x;
      break;
    case Orient::kFE:
      tx = h - y;
      ty = w - x;
      break;
  }
  return Point{
      static_cast<int32_t>(static_cast<int64_t>(inst.origin.x) + tx),
      static_cast<int32_t>(static_cast<int64_t>(inst.origin.y) + ty),
  };
}

inline Rect transformLocalRect(const Rect& local, const PlacedIOInstance& inst)
{
  const Point p0 = transformLocalPoint(Point{local.low_x, local.low_y}, inst);
  const Point p1 = transformLocalPoint(Point{local.high_x, local.high_y}, inst);
  return Rect{
      std::min(p0.x, p1.x),
      std::min(p0.y, p1.y),
      std::max(p0.x, p1.x),
      std::max(p0.y, p1.y),
  };
}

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
  std::map<std::string, CutLayerPair> cut_layer_stack;
  std::vector<PlacedIOInstance> io_instances;
  std::map<std::string, std::vector<LocalPinRect>> io_master_pins;
  std::vector<PhysicalNet> nets;

  int32_t findLayerId(const std::string& layer_name) const
  {
    for (const auto& [id, name] : layer_names) {
      if (name == layer_name) {
        return id;
      }
    }
    return -1;
  }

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
