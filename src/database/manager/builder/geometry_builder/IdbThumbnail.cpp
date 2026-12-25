#include "IdbThumbnail.h"

#include <limits>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "GeometryBuilder.h"
#include "GeometryThumbnail.h"
#include "IdbDesign.h"
#include "IdbInstance.h"
#include "IdbLayout.h"
#include "IdbNet.h"
#include "IdbRegularWire.h"
#include "IdbSpecialNet.h"
#include "IdbSpecialWire.h"
#include "IdbViaMaster.h"
#include "IdbVias.h"

namespace ecc::geometry {
namespace {

using thumbnail::kBackgroundStyle;
using thumbnail::ThumbnailCanvas;

Rect32 rect_from_idb(const idb::IdbRect& rect)
{
  return {rect.get_low_x(), rect.get_low_y(), rect.get_high_x(), rect.get_high_y()};
}

bool has_area(Rect32 rect)
{
  return rect.lx < rect.hx && rect.ly < rect.hy;
}

void draw_instances(ThumbnailCanvas& canvas, idb::IdbInstanceList& instances)
{
  for (auto* instance : instances.get_instance_list()) {
    if (!instance || !(instance->is_fixed() || instance->is_cover() || instance->is_placed())) {
      continue;
    }
    auto bbox = rect_from_idb(*instance->get_bounding_box());
    if (!has_area(bbox)) {
      continue;
    }
    canvas.fill_rect(bbox, kBackgroundStyle);
    auto* halo = instance->get_halo();
    auto* master = instance->get_cell_master();
    if (halo && master && master->is_block()) {
      bbox.lx -= halo->get_extend_lef();
      bbox.ly -= halo->get_extend_bottom();
      bbox.hx += halo->get_extend_right();
      bbox.hy += halo->get_extend_top();
      canvas.fill_rect(bbox, kBackgroundStyle);
    }
  }
}

// Keep only IDB references and via centers, not a copy of every polyline leg or via shape.
struct LayerBucket
{
  std::vector<idb::IdbSpecialWireSegment*> special;
  std::vector<idb::IdbRegularWireSegment*> regular;
  std::vector<Point32> vias;

  void add(idb::IdbSpecialWireSegment* segment) { special.push_back(segment); }
  void add(idb::IdbRegularWireSegment* segment)
  {
    if (segment->is_wire() || segment->is_rect()) {
      regular.push_back(segment);
    }
  }

  void draw(ThumbnailCanvas& canvas, const thumbnail::LayerStyle& style) const
  {
    const auto draw_metal = [&](const idb::IdbRect& rect) {
      const auto box = rect_from_idb(rect);
      if (box.lx != box.hx || box.ly != box.hy) {
        canvas.fill_rect(box, style);
      }
    };
    for (auto* segment : special) {
      for (const auto& rect : segment->get_metal_rects()) {
        draw_metal(rect);
      }
    }
    for (auto* segment : regular) {
      if (segment->is_rect() && segment->get_delta_rect()) {
        draw_metal(segment->get_segment_rect());
      } else {
        segment->for_each_wire_rect([&](size_t, const idb::IdbRect& rect) { draw_metal(rect); });
      }
    }
    for (auto center : vias) {
      canvas.draw_point(PointPayload{center}, style);
    }
  }
};

// Routing and cut layers have separate ID spaces. Their LEF names match the sorted metadata.
using LayerBuckets = std::unordered_map<std::string_view, LayerBucket>;

template <class WireList>
void collect_wires(WireList* wires, LayerBuckets& buckets)
{
  if (!wires) {
    return;
  }
  for (auto* wire : wires->get_wire_list()) {
    if (!wire) {
      continue;
    }
    for (auto* segment : wire->get_segment_list()) {
      if (!segment) {
        continue;
      }
      if (auto* layer = segment->get_layer()) {
        buckets[layer->get_name()].add(segment);
      }
      for (auto* via : segment->get_via_list()) {
        auto* master = via ? via->peek_instance() : nullptr;
        auto* cut = master ? master->get_cut_layer_shape() : nullptr;
        if (cut && cut->get_layer() && via->get_coordinate()) {
          auto* center = via->get_coordinate();
          buckets[cut->get_layer()->get_name()].vias.push_back({center->get_x(), center->get_y()});
        }
      }
    }
  }
}

void draw_routing(ThumbnailCanvas& canvas, idb::IdbDesign& design, idb::IdbLayout& layout)
{
  LayerBuckets buckets;
  if (auto* nets = design.get_special_net_list()) {
    for (auto* net : nets->get_net_list()) {
      if (net) {
        collect_wires(net->get_wire_list(), buckets);
      }
    }
  }
  if (auto* nets = design.get_net_list()) {
    for (auto* net : nets->get_net_list()) {
      if (net) {
        collect_wires(net->get_special_wire_list(), buckets);
        collect_wires(net->get_wire_list(), buckets);
      }
    }
  }
  const auto layers = GeometryBuilder{}.collect_layer_metadata(layout);
  for (size_t i = 0; i < layers.size(); ++i) {
    const auto it = buckets.find(layers[i].name);
    if (it != buckets.end()) {
      it->second.draw(canvas, thumbnail::layer_style(layers[i], i));
    }
  }
}

}  // namespace

bool render_idb_thumbnail_png(idb::IdbDesign& design, idb::IdbLayout& layout, const std::filesystem::path& png_path, uint32_t width,
                              uint32_t height)
{
  if (png_path.empty() || !width || !height || width > std::numeric_limits<int>::max() || height > std::numeric_limits<int>::max()) {
    return false;
  }
  try {
    const auto die = layout.get_die() ? rect_from_idb(*layout.get_die()->get_bounding_box()) : Rect32{};
    Rect32 core{};
    if (layout.get_rows() && layout.get_rows()->get_row_num() > 0) {
      core = rect_from_idb(*layout.get_core()->get_bounding_box());
    }
    const auto bounds = has_area(die) ? die : core;
    if (!has_area(bounds)) {
      return false;
    }
    ThumbnailCanvas canvas(width, height, bounds);
    if (has_area(die)) {
      canvas.fill_rect(die, kBackgroundStyle);
    }
    if (has_area(core)) {
      canvas.fill_rect(core, kBackgroundStyle);
    }
    if (auto* instances = design.get_instance_list()) {
      draw_instances(canvas, *instances);
    }
    draw_routing(canvas, design, layout);
    return thumbnail::write_png(png_path, width, height, canvas.pixels());
  } catch (...) {
    return false;
  }
}

}  // namespace ecc::geometry
