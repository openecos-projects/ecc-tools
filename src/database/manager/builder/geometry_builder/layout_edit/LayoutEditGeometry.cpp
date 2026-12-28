#include "layout_edit/LayoutEditGeometry.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <stdexcept>

#include "GeometrySnapshotV2.h"
#include "GeometryTransform.h"
#include "IdbDesign.h"
#include "IdbLayer.h"
#include "IdbViaMaster.h"
#include "IdbVias.h"
#include "layout_edit/LayoutEditModel.h"

namespace ecc::geometry {
namespace {

int offset(int value, int64_t delta)
{
  const auto result = value + delta;
  if (result < std::numeric_limits<int>::min() || result > std::numeric_limits<int>::max()) {
    throw std::runtime_error("coordinate_overflow");
  }
  return static_cast<int>(result);
}

EditBox wire_box(const EditShape& shape)
{
  if (!shape.dirty && shape.original_bbox) {
    return *shape.original_bbox;
  }
  const int along = shape.a[1] == shape.b[1] ? 0 : 1;
  const int across = 1 - along;
  const bool forward = shape.a[along] <= shape.b[along];
  const int half = shape.width / 2;
  const int default_extension = shape.default_extension();
  const int low_ext = (forward ? shape.ext_a : shape.ext_b).value_or(default_extension);
  const int high_ext = (forward ? shape.ext_b : shape.ext_a).value_or(default_extension);
  EditBox result;
  result[along] = offset(std::min(shape.a[along], shape.b[along]), -int64_t(low_ext));
  result[along + 2] = offset(std::max(shape.a[along], shape.b[along]), high_ext);
  result[across] = offset(shape.a[across], -int64_t(half));
  result[across + 2] = offset(result[across], shape.width);
  return result;
}

// Keep each cut and enclosure rectangle. A bounding envelope would report
// shorts in the empty space between two cuts of an array.
template <typename Visitor>
void visit_rects(const EditShape& shape, Visitor&& visit)
{
  if (!shape.master) {
    if (shape.layer && !shape.is_special_diagonal()) {
      visit(shape.layer, wire_box(shape));
    }
    return;
  }
  auto* via = shape.master->peek_instance();
  if (!via) {
    return;
  }
  const auto orient = v2_orient_from_idb(shape.master->get_orient());
  for (auto* layer_shape : {via->get_bottom_layer_shape(), via->get_cut_layer_shape(), via->get_top_layer_shape()}) {
    if (!layer_shape || !layer_shape->get_layer()) {
      continue;
    }
    for (auto* rect : layer_shape->get_rect_list()) {
      if (rect) {
        const auto local = transform_via_rect({rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y()}, 0, 0, orient);
        visit(layer_shape->get_layer(), EditBox{offset(local.lx, shape.a[0]), offset(local.ly, shape.a[1]),
                                                offset(local.hx, shape.a[0]), offset(local.hy, shape.a[1])});
      }
    }
  }
}

int size_for_rule(int64_t size)
{
  return static_cast<int>(std::clamp<int64_t>(size, 0, std::numeric_limits<int>::max()));
}

int required_spacing(idb::IdbLayer* layer, int width, int parallel_length)
{
  if (auto* routing = dynamic_cast<idb::IdbLayerRouting*>(layer)) {
    if (auto table = routing->get_spacing_table(); table && table->is_parallel()) {
      return table->get_parallel_spacing(width, parallel_length);
    }
    auto* list = routing->get_spacing_list();
    return list ? list->get_spacing(width) : 0;
  }
  if (auto* cut = dynamic_cast<idb::IdbLayerCut*>(layer)) {
    int spacing = 0;
    for (auto* rule : cut->get_spacings()) {
      if (rule && rule->get_spacing() > 0 && (!spacing || rule->get_spacing() < spacing)) {
        spacing = rule->get_spacing();
      }
    }
    return spacing;
  }
  return 0;
}

int rect_width(const EditBox& box)
{
  return size_for_rule(std::min(int64_t(box[2]) - box[0], int64_t(box[3]) - box[1]));
}

}  // namespace

std::vector<std::pair<std::string, EditBox>> shape_boxes(const EditShape& shape)
{
  std::vector<std::pair<std::string, EditBox>> result;
  visit_rects(shape, [&](idb::IdbLayer* layer, EditBox box) { result.emplace_back(layer->get_name(), box); });
  return result;
}

// Use placed pin geometry. The pin's port boxes and via placements are already
// in design coordinates, including orientation and instance displacement.
std::vector<EditShape> edit_pin_metal(idb::IdbDesign& design)
{
  std::vector<EditShape> result;
  auto collect = [&](idb::IdbPins* pins, const std::string& net) {
    if (!pins) {
      return;
    }
    for (auto* pin : pins->get_pin_list()) {
      if (!pin) {
        continue;
      }
      for (auto* port : pin->get_port_box_list()) {
        auto* layer = port ? dynamic_cast<idb::IdbLayerRouting*>(port->get_layer()) : nullptr;
        if (!layer) {
          continue;
        }
        for (auto* rect : port->get_rect_list()) {
          if (rect) {
            auto& shape = result.emplace_back();
            shape.net = net;
            shape.layer = layer;
            shape.original_bbox = EditBox{rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y()};
          }
        }
      }
      for (auto* via : pin->get_via_list()) {
        if (via && via->get_coordinate()) {
          auto& shape = result.emplace_back();
          shape.net = net;
          shape.master = via;
          shape.a = {via->get_coordinate()->get_x(), via->get_coordinate()->get_y()};
        }
      }
    }
  };
  for (auto* net : design.get_net_list()->get_net_list()) {
    if (net) {
      collect(net->get_io_pins(), net->get_net_name());
      collect(net->get_instance_pin_list(), net->get_net_name());
    }
  }
  for (auto* net : design.get_special_net_list()->get_net_list()) {
    if (net) {
      collect(net->get_io_pin_list(), net->get_net_name());
      collect(net->get_instance_pin_list(), net->get_net_name());
    }
  }
  return result;
}

void append_edit_diagnostics(const std::vector<EditShape>& shapes, std::size_t index, nlohmann::json& diagnostics,
                             const std::vector<EditShape>& pin_metal)
{
  const auto& edited = shapes.at(index);
  if (edited.removed) {
    return;
  }
  auto warn = [&](const char* code, const char* message, idb::IdbLayer* layer, const std::string& other, const EditBox& box) {
    diagnostics.push_back({{"severity", "warning"},
                           {"code", code},
                           {"message", message},
                           {"layer", layer->get_name()},
                           {"net", edited.net},
                           {"other_net", other},
                           {"bbox", box}});
  };
  std::map<std::string, bool> contact;
  std::vector<std::pair<idb::IdbLayer*, EditBox>> rects;
  visit_rects(edited, [&](idb::IdbLayer* layer, EditBox box) {
    rects.emplace_back(layer, box);
    if (edited.master && dynamic_cast<idb::IdbLayerRouting*>(layer)) {
      contact.emplace(layer->get_name(), false);
    }
  });
  const auto check_neighbor = [&](const EditShape& other) {
    if (&other == &edited || other.removed || (!edited.master && other.net == edited.net)) {
      return;
    }
    visit_rects(other, [&](idb::IdbLayer* other_layer, EditBox b) {
      for (const auto& [layer, a] : rects) {
        if (layer != other_layer) {
          continue;
        }
        EditBox intersection{std::max(a[0], b[0]), std::max(a[1], b[1]), std::min(a[2], b[2]), std::min(a[3], b[3])};
        const int64_t overlap_x = int64_t(intersection[2]) - intersection[0];
        const int64_t overlap_y = int64_t(intersection[3]) - intersection[1];
        if (other.net == edited.net) {
          if (overlap_x > 0 && overlap_y > 0 && contact.contains(layer->get_name())) {
            contact[layer->get_name()] = true;
          }
        } else if (overlap_x >= 0 && overlap_y >= 0) {
          warn("local_short", "Geometry touches another net on this layer", layer, other.net, intersection);
        } else {
          int width = std::max(rect_width(a), rect_width(b));
          int spacing = required_spacing(layer, width, size_for_rule(std::max(overlap_x, overlap_y)));
          if (std::hypot(std::max<int64_t>(0, -overlap_x), std::max<int64_t>(0, -overlap_y)) < spacing) {
            warn("local_spacing", "Geometry is closer to another net than the layer spacing", layer, other.net, a);
          }
        }
      }
    });
  };
  std::for_each(shapes.begin(), shapes.end(), check_neighbor);
  std::for_each(pin_metal.begin(), pin_metal.end(), check_neighbor);
  for (const auto& [layer, box] : rects) {
    auto entry = contact.find(layer->get_name());
    if (entry != contact.end() && !entry->second) {
      warn("floating_via", "Via enclosure has no overlapping metal from this net on this layer", layer, "", box);
      contact.erase(entry);
    }
  }
}

}  // namespace ecc::geometry
