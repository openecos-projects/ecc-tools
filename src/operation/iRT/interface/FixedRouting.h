#pragma once

#include <algorithm>
#include <numeric>
#include <type_traits>
#include <vector>

#include "IdbLayer.h"
#include "IdbNet.h"

namespace irt {

// Use the same physical metal for pin connectivity and the obstacle index.
// Each placement in a DEF array has its own pair of landings.
template <class Wire, class MetalVisitor, class ViaVisitor>
void visitWireShapes(Wire& wire, MetalVisitor metal, ViaVisitor via)
{
  for (auto* segment : wire.get_segment_list()) {
    if (!segment)
      continue;
    auto* layer = dynamic_cast<idb::IdbLayerRouting*>(segment->get_layer());
    if (layer) {
      if constexpr (std::is_same_v<Wire, idb::IdbSpecialWire>) {
        for (const auto& rect : segment->get_metal_rects())
          metal(layer, rect);
      } else {
        if (segment->is_rect() && segment->get_delta_rect())
          metal(layer, segment->get_segment_rect());
        segment->for_each_wire_rect([&](size_t, const idb::IdbRect& rect) { metal(layer, rect); });
      }
    }
    for (auto* placement : segment->get_via_list()) {
      if (placement && placement->peek_instance())
        via(*placement);
    }
  }
}

template <class Visitor>
void visitViaShapes(idb::IdbVia& via, Visitor visit)
{
  auto visit_layer = [&](idb::IdbLayerShape shape) {
    if (auto* layer = shape.get_layer())
      for (auto* rect : shape.get_rect_list())
        if (rect)
          visit(layer, *rect);
  };
  visit_layer(via.get_bottom_layer_shape());
  visit_layer(via.get_cut_layer_shape());
  visit_layer(via.get_top_layer_shape());
}

// The rectangles of one via form a single conductor across layers. Each wire leg
// and patch is separate until its metal actually touches another conductor.
template <typename Visitor>
void visitFixedGeometry(idb::IdbNet& net, Visitor visit)
{
  size_t conductor = 0;
  for (auto* wire : net.get_wire_list()->get_wire_list()) {
    if (!wire || !wire->is_fixed())
      continue;
    visitWireShapes(*wire, [&](auto* layer, const auto& rect) { visit(layer, rect, conductor++); }, [&](idb::IdbVia& via) {
      visitViaShapes(via, [&](auto* layer, const auto& rect) { visit(layer, rect, conductor); });
      ++conductor;
    });
  }
}

inline bool fixedGeometryConnectsPins(idb::IdbNet& net)
{
  const auto pin_count = static_cast<size_t>(net.get_pin_number());
  if (pin_count < 2)
    return false;
  struct Metal
  {
    int layer;
    idb::IdbRect box;
    size_t conductor;
  };
  std::vector<Metal> metal;
  size_t conductor_count = pin_count;
  visitFixedGeometry(net, [&](idb::IdbLayer* layer, const idb::IdbRect& rect, size_t index) {
    if (layer->is_routing()) {
      metal.push_back({layer->get_order(), rect, pin_count + index});
      conductor_count = std::max(conductor_count, pin_count + index + 1);
    }
  });
  if (metal.empty())
    return false;
  size_t pin_index = 0;
  for (auto* pins : {net.get_io_pins(), net.get_instance_pin_list()}) {
    for (auto* pin : pins->get_pin_list()) {
      if (pin) {
        for (auto* shape : pin->get_port_box_list()) {
          if (!shape || !shape->get_layer() || !shape->get_layer()->is_routing())
            continue;
          for (auto* rect : shape->get_rect_list())
            if (rect)
              metal.push_back({shape->get_layer()->get_order(), *rect, pin_index});
        }
      }
      ++pin_index;
    }
  }
  std::vector<size_t> parent(conductor_count);
  std::iota(parent.begin(), parent.end(), size_t{0});
  auto root = [&](size_t index) {
    while (index != parent[index])
      index = parent[index] = parent[parent[index]];
    return index;
  };
  std::sort(metal.begin(), metal.end(),
            [](const Metal& a, const Metal& b) { return std::pair(a.layer, a.box.get_low_x()) < std::pair(b.layer, b.box.get_low_x()); });
  for (size_t i = 0; i < metal.size(); ++i) {
    const auto& a = metal[i];
    for (size_t j = i + 1; j < metal.size(); ++j) {
      const auto& b = metal[j];
      if (a.layer != b.layer || a.box.get_high_x() < b.box.get_low_x())
        break;
      if (a.conductor < pin_count && b.conductor < pin_count)
        continue;
      if (a.box.get_high_y() >= b.box.get_low_y() && a.box.get_low_y() <= b.box.get_high_y()) {
        parent[root(b.conductor)] = root(a.conductor);
      }
    }
  }
  for (size_t i = 1; i < pin_count; ++i)
    if (root(i) != root(0))
      return false;
  return true;
}

// Preserve an existing routing solution as a unit when it contains an
// immutable branch. A lone unfinished FIXED/COVER trunk can still be extended.
inline bool preserveFixedRouting(idb::IdbNet& net)
{
  auto* wires = net.get_wire_list();
  if (!wires->has_fixed_wire())
    return false;
  if (net.has_special_wires() || std::ranges::any_of(wires->get_wire_list(), [](auto* wire) {
        return wire && !wire->is_fixed() && wire->get_num() > 0;
      }))
    return true;
  return fixedGeometryConnectsPins(net);
}

inline void clearRoutedWires(idb::IdbRegularWireList& list)
{
  std::erase_if(list.get_wire_list(), [](auto* wire) {
    if (!wire || wire->get_wire_statement() != idb::IdbWiringStatement::kRouted)
      return false;
    delete wire;
    return true;
  });
}

}  // namespace irt
