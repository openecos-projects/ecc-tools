// SPDX-License-Identifier: MulanPSL-2.0
#include "IdbAdapter.hpp"

#include <limits>
#include <stdexcept>
#include <unordered_set>

#include "idm.h"

namespace iemir {
namespace {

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

void rememberLayer(Design& design, int32_t id, const std::string& name)
{
  if (!name.empty()) {
    design.layer_names.try_emplace(id, name);
  }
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
    wire.width = segment->get_route_width();
    wire.em_checkable = true;
    net.wires.push_back(std::move(wire));
  }
}

void wrapVia(Design& design, PhysicalNet& net, idb::IdbVia* idb_via)
{
  auto bottom_shape = idb_via->get_bottom_layer_shape();
  auto top_shape = idb_via->get_top_layer_shape();
  auto cut_shape = idb_via->get_cut_layer_shape();
  auto* coordinate = idb_via->get_coordinate();
  auto* via_master = idb_via->get_instance();
  if (coordinate == nullptr || bottom_shape.get_layer() == nullptr || top_shape.get_layer() == nullptr || cut_shape.get_layer() == nullptr) {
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

  idb::IdbRect cut_bbox = idb_via->get_cut_bounding_box();
  via.cut_box = {
      safeRelativeOffset(cut_bbox.get_low_x(), coordinate->get_x()),
      safeRelativeOffset(cut_bbox.get_low_y(), coordinate->get_y()),
      safeRelativeOffset(cut_bbox.get_high_x(), coordinate->get_x()),
      safeRelativeOffset(cut_bbox.get_high_y(), coordinate->get_y()),
  };
  via.has_explicit_landing_geometry = true;
  for (idb::IdbRect* rect : bottom_shape.get_rect_list()) {
    if (rect == nullptr) {
      continue;
    }
    via.bottom_boxes.push_back({
        safeRelativeOffset(rect->get_low_x(), coordinate->get_x()),
        safeRelativeOffset(rect->get_low_y(), coordinate->get_y()),
        safeRelativeOffset(rect->get_high_x(), coordinate->get_x()),
        safeRelativeOffset(rect->get_high_y(), coordinate->get_y()),
    });
  }
  for (idb::IdbRect* rect : top_shape.get_rect_list()) {
    if (rect == nullptr) {
      continue;
    }
    via.top_boxes.push_back({
        safeRelativeOffset(rect->get_low_x(), coordinate->get_x()),
        safeRelativeOffset(rect->get_low_y(), coordinate->get_y()),
        safeRelativeOffset(rect->get_high_x(), coordinate->get_x()),
        safeRelativeOffset(rect->get_high_y(), coordinate->get_y()),
    });
  }

  rememberLayer(design, via.bottom_layer_id, via.bottom_layer_name);
  rememberLayer(design, via.top_layer_id, via.top_layer_name);
  net.vias.push_back(std::move(via));
}

void wrapPin(Design& design, PhysicalNet& net, idb::IdbPin* idb_pin, bool is_source)
{
  const bool is_io = idb_pin->is_io_pin();
  // Only genuinely device-layer / geometry-free pins may inherit another same-net
  // pin's contacts via connectDeviceLayerPins(). Any routing, cut, pin-via, or
  // unresolved physical geometry sets has_non_device_geometry = true so strict
  // supply validation cannot be bypassed.
  bool has_non_device_geometry = !idb_pin->get_via_list().empty();
  for (idb::IdbLayerShape* shape : idb_pin->get_port_box_list()) {
    if (shape == nullptr) {
      has_non_device_geometry = true;
      continue;
    }
    idb::IdbLayer* layer = shape->get_layer();
    if (layer == nullptr) {
      has_non_device_geometry = true;
      continue;
    }
    if (isDeviceLayer(layer)) {
      continue;
    }
    has_non_device_geometry = true;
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
      PinShape pin;
      if (!is_io) {
        pin.instance_id = idb_pin->get_instance()->get_id();
      }
      pin.pin_name = idb_pin->get_pin_name();
      pin.layer_id = layer_id;
      pin.center = {safeMidpoint(rect->get_low_x(), rect->get_high_x()), safeMidpoint(rect->get_low_y(), rect->get_high_y())};
      pin.box = {rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y()};
      pin.is_source = is_source;
      net.pin_shapes.push_back(std::move(pin));
    }
  }
  if (!is_io) {
    net.pin_has_geometry[{idb_pin->get_instance()->get_id(), idb_pin->get_pin_name()}] = has_non_device_geometry;
  }
}

}  // namespace

Design extractDesignFromIdb(bool include_top_def_sources)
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

  for (idb::IdbInstance* instance : idb_design->get_instance_list()->get_instance_list()) {
    if (instance == nullptr) {
      continue;
    }
    design.instance_name_to_id[instance->get_name()] = instance->get_id();
    design.instance_id_to_name[instance->get_id()] = instance->get_name();
  }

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
      for (idb::IdbSpecialWireSegment* segment : wire->get_segment_list()) {
        if (segment->get_point_num() >= 2) {
          wrapWireSegment(design, net, segment);
        }
        const auto vias = segment->get_via_list();
        if (!vias.empty()) {
          for (idb::IdbVia* via : vias) {
            if (via != nullptr) {
              wrapVia(design, net, via);
            }
          }
        } else if (segment->is_via() && segment->get_via() != nullptr) {
          wrapVia(design, net, segment->get_via());
        }
      }
    }

    std::unordered_set<idb::IdbPin*> wrapped_pins;
    for (idb::IdbPin* pin : special_net->get_instance_pin_list()->get_pin_list()) {
      if (pin != nullptr && wrapped_pins.insert(pin).second) {
        wrapPin(design, net, pin, false);
      }
    }
    if (special_net->has_wildcard_instance_pins()) {
      for (idb::IdbInstance* instance : idb_design->get_instance_list()->get_instance_list()) {
        if (instance == nullptr || instance->get_pin_list() == nullptr) {
          continue;
        }
        for (idb::IdbPin* pin : instance->get_pin_list()->get_pin_list()) {
          if (pin != nullptr && idb_design->findSpecialNetForInstancePin(pin) == special_net && wrapped_pins.insert(pin).second) {
            wrapPin(design, net, pin, false);
          }
        }
      }
    }
    if (include_top_def_sources) {
      for (idb::IdbPin* pin : special_net->get_io_pin_list()->get_pin_list()) {
        if (pin != nullptr && wrapped_pins.insert(pin).second) {
          wrapPin(design, net, pin, true);
        }
      }
    }

    if (net.wires.empty() && net.vias.empty() && net.pin_shapes.empty() && net.pin_has_geometry.empty()) {
      continue;
    }
    design.nets.push_back(std::move(net));
  }

  return design;
}

}  // namespace iemir
