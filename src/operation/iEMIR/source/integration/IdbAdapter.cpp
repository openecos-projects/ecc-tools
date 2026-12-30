// SPDX-License-Identifier: MulanPSL-2.0
#include "IdbAdapter.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <unordered_set>

#include "idm.h"

namespace iemir {
namespace {

Orient mapOrient(idb::IdbOrient orient)
{
  switch (orient) {
    case idb::IdbOrient::kN_R0:
    case idb::IdbOrient::kNone:
    case idb::IdbOrient::kMax:
      return Orient::kN;
    case idb::IdbOrient::kW_R90:
      return Orient::kW;
    case idb::IdbOrient::kS_R180:
      return Orient::kS;
    case idb::IdbOrient::kE_R270:
      return Orient::kE;
    case idb::IdbOrient::kFN_MY:
      return Orient::kFN;
    case idb::IdbOrient::kFE_MY90:
      return Orient::kFE;
    case idb::IdbOrient::kFS_MX:
      return Orient::kFS;
    case idb::IdbOrient::kFW_MX90:
      return Orient::kFW;
  }
  return Orient::kN;
}

bool isCornerEndcap(idb::CellMasterType type)
{
  return type == idb::CellMasterType::kEndcapTopLeft || type == idb::CellMasterType::kEndcapTopRight
         || type == idb::CellMasterType::kEndcapBottomLeft || type == idb::CellMasterType::kEndcapBottomRight;
}

Rect placedInstanceBBox(const PlacedIOInstance& inst)
{
  return transformLocalRect(Rect{0, 0, inst.master_width, inst.master_height}, inst);
}

bool rectsAbutWithPositiveEdge(const Rect& a, const Rect& b)
{
  const int64_t x_ov = std::min<int64_t>(a.high_x, b.high_x) - std::max<int64_t>(a.low_x, b.low_x);
  const int64_t y_ov = std::min<int64_t>(a.high_y, b.high_y) - std::max<int64_t>(a.low_y, b.low_y);
  const bool x_touch = (a.high_x == b.low_x) || (b.high_x == a.low_x);
  const bool y_touch = (a.high_y == b.low_y) || (b.high_y == a.low_y);
  return (x_touch && y_ov > 0) || (y_touch && x_ov > 0) || (x_ov > 0 && y_ov > 0);
}

void rememberLayer(Design& design, int32_t id, const std::string& name)
{
  if (!name.empty()) {
    design.layer_names.try_emplace(id, name);
  }
}

bool recordMasterLocalPGPins(Design& design, idb::IdbCellMaster* master)
{
  if (master == nullptr || master->get_name().empty()) {
    return false;
  }
  auto [it, inserted] = design.io_master_pins.try_emplace(master->get_name());
  if (!inserted) {
    return !it->second.empty();
  }
  auto& pin_rects = it->second;
  for (idb::IdbTerm* term : master->get_term_list()) {
    if (term == nullptr || (!term->is_power() && !term->is_ground())) {
      continue;
    }
    const NetType pin_type = term->is_power() ? NetType::kPower : NetType::kGround;
    int32_t port_index = 0;
    for (idb::IdbPort* port : term->get_port_list()) {
      if (port == nullptr) {
        ++port_index;
        continue;
      }
      for (idb::IdbLayerShape* shape : port->get_layer_shape()) {
        if (shape == nullptr || shape->get_layer() == nullptr || !shape->get_layer()->is_routing()) {
          continue;
        }
        idb::IdbLayer* layer = shape->get_layer();
        rememberLayer(design, layer->get_id(), layer->get_name());
        for (idb::IdbRect* rect : shape->get_rect_list()) {
          if (rect == nullptr) {
            continue;
          }
          pin_rects.push_back(LocalPinRect{
              term->get_name(),
              layer->get_name(),
              layer->get_id(),
              pin_type,
              port_index,
              Rect{rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y()},
          });
        }
      }
      ++port_index;
    }
  }
  return !pin_rects.empty();
}

bool mapConnectType(idb::IdbConnectType connect_type, NetType& out_type)
{
  if (connect_type == idb::IdbConnectType::kPower) {
    out_type = NetType::kPower;
    return true;
  }
  if (connect_type == idb::IdbConnectType::kGround) {
    out_type = NetType::kGround;
    return true;
  }
  return false;
}

bool isDeviceLayer(const idb::IdbLayer* layer)
{
  if (layer == nullptr) {
    return false;
  }
  const auto type = layer->get_type();
  return type == idb::IdbLayerType::kLayerMasterslice || type == idb::IdbLayerType::kLayerImplant;
}

int32_t safeRelativeOffset(int32_t coord, int32_t origin)
{
  const int64_t diff = static_cast<int64_t>(coord) - static_cast<int64_t>(origin);
  if (diff < std::numeric_limits<int32_t>::min() || diff > std::numeric_limits<int32_t>::max()) {
    throw std::runtime_error("Via relative geometry offset exceeds 32-bit DBU range");
  }
  return static_cast<int32_t>(diff);
}

Rect relativeRect(const idb::IdbRect& rect, Point origin)
{
  return Rect{
      safeRelativeOffset(rect.get_low_x(), origin.x),
      safeRelativeOffset(rect.get_low_y(), origin.y),
      safeRelativeOffset(rect.get_high_x(), origin.x),
      safeRelativeOffset(rect.get_high_y(), origin.y),
  };
}

int32_t safeMidpoint(int32_t lo, int32_t hi)
{
  return static_cast<int32_t>((static_cast<int64_t>(lo) + static_cast<int64_t>(hi)) / 2);
}

void wrapWireSegment(Design& design, PhysicalNet& net, idb::IdbSpecialWireSegment* segment)
{
  auto* layer = dynamic_cast<idb::IdbLayerRouting*>(segment->get_layer());
  if (layer == nullptr) {
    throw std::runtime_error("Power wire segment has an invalid routing layer on net " + net.name);
  }
  const auto& points = segment->get_point_list();
  if (points.size() < 2) {
    throw std::runtime_error("Power wire segment has missing coordinates on net " + net.name);
  }
  rememberLayer(design, layer->get_id(), layer->get_name());
  for (std::size_t i = 1; i < points.size(); ++i) {
    auto* first = points[i - 1];
    auto* second = points[i];
    if (first == nullptr || second == nullptr) {
      throw std::runtime_error("Power wire segment has missing coordinates on net " + net.name);
    }
    WireSegment wire;
    wire.layer_id = layer->get_id();
    wire.layer_name = layer->get_name();
    wire.start = {first->get_x(), first->get_y()};
    wire.end = {second->get_x(), second->get_y()};
    wire.width = segment->get_effective_width();
    wire.em_checkable = true;
    net.wires.push_back(std::move(wire));
  }
}

void wrapMetalRect(Design& design, PhysicalNet& net, idb::IdbLayerRouting* layer, const idb::IdbRect& rect)
{
  const int64_t dx = static_cast<int64_t>(rect.get_high_x()) - static_cast<int64_t>(rect.get_low_x());
  const int64_t dy = static_cast<int64_t>(rect.get_high_y()) - static_cast<int64_t>(rect.get_low_y());
  if (dx <= 0 || dy <= 0) {
    return;
  }
  const int64_t width64 = dx >= dy ? dy : dx;
  if (width64 > std::numeric_limits<int32_t>::max()) {
    throw std::overflow_error("Power rect width exceeds 32-bit DBU range on net " + net.name);
  }
  rememberLayer(design, layer->get_id(), layer->get_name());
  WireSegment wire;
  wire.layer_id = layer->get_id();
  wire.layer_name = layer->get_name();
  if (dx >= dy) {
    const int32_t mid_y = safeMidpoint(rect.get_low_y(), rect.get_high_y());
    wire.start = {rect.get_low_x(), mid_y};
    wire.end = {rect.get_high_x(), mid_y};
  } else {
    const int32_t mid_x = safeMidpoint(rect.get_low_x(), rect.get_high_x());
    wire.start = {mid_x, rect.get_low_y()};
    wire.end = {mid_x, rect.get_high_y()};
  }
  wire.width = static_cast<int32_t>(width64);
  wire.em_checkable = true;
  net.wires.push_back(std::move(wire));
}

void wrapVia(Design& design, PhysicalNet& net, idb::IdbVia* idb_via)
{
  auto bottom_shape = idb_via->get_bottom_layer_shape();
  auto top_shape = idb_via->get_top_layer_shape();
  auto cut_shape = idb_via->get_cut_layer_shape();
  auto* coordinate = idb_via->get_coordinate();
  auto* via_master = idb_via->get_instance();
  if (coordinate == nullptr || bottom_shape.get_layer() == nullptr || top_shape.get_layer() == nullptr
      || cut_shape.get_layer() == nullptr) {
    throw std::runtime_error("Power via has incomplete layer or coordinate data on net " + net.name);
  }

  PhysicalVia via;
  via.name = idb_via->get_name();
  if (via.name.empty() && via_master != nullptr) {
    via.name = via_master->get_name();
  }
  via.bottom_layer_name = bottom_shape.get_layer()->get_name();
  via.top_layer_name = top_shape.get_layer()->get_name();
  via.cut_layer_name = cut_shape.get_layer()->get_name();
  via.bottom_layer_id = bottom_shape.get_layer()->get_id();
  via.top_layer_id = top_shape.get_layer()->get_id();
  via.location = {coordinate->get_x(), coordinate->get_y()};
  via.cut_count = static_cast<int32_t>(cut_shape.get_rect_list().size());

  double cut_area_um2 = 0.0;
  if (design.micron_dbu > 0) {
    const double dbu = static_cast<double>(design.micron_dbu);
    for (idb::IdbRect* rect : cut_shape.get_rect_list()) {
      if (rect == nullptr) {
        continue;
      }
      cut_area_um2 += static_cast<double>(rect->get_width()) * static_cast<double>(rect->get_height()) / (dbu * dbu);
    }
  }
  via.cut_area_um2 = cut_area_um2;

  via.cut_box = relativeRect(idb_via->get_cut_bounding_box(), via.location);
  via.has_explicit_landing_geometry = true;
  for (idb::IdbRect* rect : bottom_shape.get_rect_list()) {
    if (rect != nullptr) {
      via.bottom_boxes.push_back(relativeRect(*rect, via.location));
    }
  }
  for (idb::IdbRect* rect : top_shape.get_rect_list()) {
    if (rect != nullptr) {
      via.top_boxes.push_back(relativeRect(*rect, via.location));
    }
  }

  rememberLayer(design, via.bottom_layer_id, via.bottom_layer_name);
  rememberLayer(design, via.top_layer_id, via.top_layer_name);
  net.vias.push_back(std::move(via));
}

void wrapInstancePin(Design& design, PhysicalNet& net, idb::IdbPin* idb_pin)
{
  if (idb_pin->is_io_pin() || idb_pin->get_instance() == nullptr) {
    return;
  }
  const uint64_t instance_id = idb_pin->get_instance()->get_id();
  // Only genuinely device-layer / geometry-free pins may inherit another same-net
  // pin's contacts via connectDeviceLayerPins(). Any routing, cut, pin-via, or
  // unresolved physical geometry sets has_non_device_geometry = true so strict
  // supply validation cannot be bypassed. has_routing_metal is strictly true only
  // when at least one routing-layer rectangle is extracted.
  PGPinConnection conn;
  conn.has_non_device_geometry = !idb_pin->get_via_list().empty();
  conn.has_routing_metal = false;
  if (idb::IdbTerm* term = idb_pin->get_term(); term != nullptr && term->get_type() != idb::IdbConnectType::kNone) {
    conn.is_pg_use = net.type == NetType::kPower ? term->is_power() : term->is_ground();
  }
  for (idb::IdbLayerShape* shape : idb_pin->get_port_box_list()) {
    if (shape == nullptr) {
      conn.has_non_device_geometry = true;
      continue;
    }
    idb::IdbLayer* layer = shape->get_layer();
    if (layer == nullptr) {
      conn.has_non_device_geometry = true;
      continue;
    }
    if (isDeviceLayer(layer)) {
      continue;
    }
    conn.has_non_device_geometry = true;
    if (!layer->is_routing()) {
      continue;
    }
    const auto& rects = shape->get_rect_list();
    if (rects.empty()) {
      continue;
    }
    const int32_t layer_id = layer->get_id();
    rememberLayer(design, layer_id, layer->get_name());
    for (idb::IdbRect* rect : rects) {
      if (rect == nullptr) {
        continue;
      }
      conn.has_routing_metal = true;
      PinShape pin;
      pin.instance_id = instance_id;
      pin.pin_name = idb_pin->get_pin_name();
      pin.layer_id = layer_id;
      pin.center = {safeMidpoint(rect->get_low_x(), rect->get_high_x()), safeMidpoint(rect->get_low_y(), rect->get_high_y())};
      pin.box = {rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y()};
      net.pin_shapes.push_back(std::move(pin));
    }
  }
  net.pin_connections[{instance_id, idb_pin->get_pin_name()}] = conn;
}

}  // namespace

Design extractDesignFromIdb()
{
  auto* idb_design = dmInst->get_idb_design();
  auto* idb_layout = dmInst->get_idb_layout();
  if (idb_design == nullptr || idb_layout == nullptr) {
    throw std::invalid_argument("load DEF/LEF before initializing EMIR");
  }

  Design design;
  design.name = idb_design->get_design_name();
  design.micron_dbu = idb_design->get_units() != nullptr ? idb_design->get_units()->get_micron_dbu() : 0;
  if (design.micron_dbu <= 0) {
    throw std::runtime_error("Invalid design DBU units");
  }

  if (auto* layers = idb_layout->get_layers()) {
    for (auto* layer : layers->get_layers()) {
      if (layer != nullptr && layer->is_routing()) {
        rememberLayer(design, layer->get_id(), layer->get_name());
      }
    }
  }

  struct CandidateIO
  {
    PlacedIOInstance placed;
    Rect bbox;
    idb::IdbCellMaster* master = nullptr;
  };
  std::vector<CandidateIO> primary_io;
  std::vector<CandidateIO> corner_candidates;

  for (idb::IdbInstance* instance : idb_design->get_instance_list()->get_instance_list()) {
    if (instance == nullptr) {
      continue;
    }
    design.instance_name_to_id[instance->get_name()] = instance->get_id();
    design.instance_id_to_name[instance->get_id()] = instance->get_name();
    auto* master = instance->get_cell_master();
    if (master != nullptr && !master->get_name().empty()) {
      design.instance_id_to_master[instance->get_id()] = master->get_name();
    }
    const bool is_placed_physically = instance->is_fixed() || instance->is_placed() || instance->is_cover();
    if (master == nullptr || !is_placed_physically || instance->get_coordinate() == nullptr || master->get_width() == 0
        || master->get_height() == 0) {
      continue;
    }
    const bool is_spacer = master->is_pad_filler();
    const bool is_pad = !is_spacer && master->is_pad();
    const bool is_corner = !is_spacer && !is_pad && (master->is_ring() || isCornerEndcap(master->get_type()));
    if (!is_spacer && !is_pad && !is_corner) {
      continue;
    }
    PlacedIOInstance placed;
    placed.instance_id = instance->get_id();
    placed.instance_name = instance->get_name();
    placed.master_name = master->get_name();
    placed.role = is_spacer ? IOMasterRole::kSpacer : (is_corner ? IOMasterRole::kCorner : IOMasterRole::kPad);
    placed.origin = {instance->get_coordinate()->get_x(), instance->get_coordinate()->get_y()};
    placed.orient = mapOrient(instance->get_orient());
    if (master->get_width() > static_cast<uint64_t>(std::numeric_limits<int32_t>::max())
        || master->get_height() > static_cast<uint64_t>(std::numeric_limits<int32_t>::max())) {
      throw std::overflow_error("IO master dimensions overflow int32_t DBU range: " + master->get_name());
    }
    placed.master_width = static_cast<int32_t>(master->get_width());
    placed.master_height = static_cast<int32_t>(master->get_height());
    const Rect bbox = placedInstanceBBox(placed);
    CandidateIO cand{std::move(placed), bbox, master};
    if (is_spacer || is_pad) {
      primary_io.push_back(std::move(cand));
    } else {
      corner_candidates.push_back(std::move(cand));
    }
  }

  // Filter out electrically empty pad masters (e.g. bond-pad overlays with PINS=[]).
  std::vector<CandidateIO> active_primary_io;
  for (auto& cand : primary_io) {
    if (recordMasterLocalPGPins(design, cand.master)) {
      active_primary_io.push_back(std::move(cand));
    }
  }
  for (auto& cand : active_primary_io) {
    design.io_instances.push_back(std::move(cand.placed));
  }
  for (auto& corner : corner_candidates) {
    bool abuts_io = false;
    for (const auto& pad : active_primary_io) {
      if (rectsAbutWithPositiveEdge(corner.bbox, pad.bbox)) {
        abuts_io = true;
        break;
      }
    }
    if (abuts_io && recordMasterLocalPGPins(design, corner.master)) {
      design.io_instances.push_back(std::move(corner.placed));
    }
  }
  std::sort(design.io_instances.begin(), design.io_instances.end(),
            [](const PlacedIOInstance& a, const PlacedIOInstance& b) {
              if (a.instance_name != b.instance_name) {
                return a.instance_name < b.instance_name;
              }
              return a.instance_id < b.instance_id;
            });

  for (idb::IdbSpecialNet* special_net : idb_design->get_special_net_list()->get_net_list()) {
    if (special_net == nullptr) {
      continue;
    }
    NetType net_type = NetType::kPower;
    if (!mapConnectType(special_net->get_connect_type(), net_type)) {
      continue;
    }

    PhysicalNet net;
    net.name = special_net->get_net_name();
    net.type = net_type;

    for (idb::IdbSpecialWire* wire : special_net->get_wire_list()->get_wire_list()) {
      for (idb::IdbSpecialWireSegment* segment : wire->segments()) {
        if (segment == nullptr) {
          continue;
        }
        if (segment->is_polygon()) {
          auto* layer = dynamic_cast<idb::IdbLayerRouting*>(segment->get_layer());
          if (layer == nullptr) {
            throw std::runtime_error("Power polygon segment has an invalid routing layer on net " + net.name);
          }
          for (const idb::IdbRect& rect : segment->get_metal_rects()) {
            wrapMetalRect(design, net, layer, rect);
          }
        } else {
          if (segment->get_point_num() >= 2) {
            wrapWireSegment(design, net, segment);
          }
          if (segment->is_rect()) {
            auto* layer = dynamic_cast<idb::IdbLayerRouting*>(segment->get_layer());
            if (layer == nullptr) {
              throw std::runtime_error("Power rect segment has an invalid routing layer on net " + net.name);
            }
            if (const idb::IdbRect* rect = segment->get_delta_rect(); rect != nullptr) {
              wrapMetalRect(design, net, layer, *rect);
            }
          }
        }
        for (idb::IdbVia* via : segment->get_via_list()) {
          if (via != nullptr) {
            wrapVia(design, net, via);
          }
        }
      }
    }

    std::unordered_set<idb::IdbPin*> wrapped_pins;
    for (idb::IdbPin* pin : special_net->get_instance_pin_list()->get_pin_list()) {
      if (pin != nullptr && wrapped_pins.insert(pin).second) {
        wrapInstancePin(design, net, pin);
      }
    }
    if (special_net->has_wildcard_instance_pins()) {
      for (idb::IdbInstance* instance : idb_design->get_instance_list()->get_instance_list()) {
        if (instance == nullptr || instance->get_pin_list() == nullptr) {
          continue;
        }
        for (idb::IdbPin* pin : instance->get_pin_list()->get_pin_list()) {
          if (pin != nullptr && idb_design->findSpecialNetForInstancePin(pin) == special_net && wrapped_pins.insert(pin).second) {
            wrapInstancePin(design, net, pin);
          }
        }
      }
    }

    if (net.wires.empty() && net.vias.empty() && net.pin_shapes.empty() && net.pin_connections.empty()) {
      continue;
    }
    design.nets.push_back(std::move(net));
  }

  return design;
}

}  // namespace iemir
