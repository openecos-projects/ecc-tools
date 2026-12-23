#include <limits>
#include <type_traits>

#include "DataManager.hpp"
#include "Logger.hpp"
#include "RCXInterface.hpp"
#include "idm.h"

namespace ircx {
void RCXInterface::wrapDensityMetal()
{
  auto* design = dmInst->get_idb_def_service()->get_design();
  auto& database = RCXDM.getDatabase();
  auto& output = database.get_layout_data().get_density_metal_shapes();
  output.clear();

  auto append_bounds = [&](idb::IdbLayer* layer, int64_t xl, int64_t yl, int64_t xh, int64_t yh) {
    if (!layer || !layer->is_routing())
      return;
    for (int64_t coordinate : {xl, yl, xh, yh})
      if (coordinate < std::numeric_limits<int32_t>::min() || coordinate > std::numeric_limits<int32_t>::max())
        RCXLOG.error(Loc::current(), "Metal density geometry exceeds database coordinate range");
    if (xl > xh || yl > yh)
      RCXLOG.error(Loc::current(), "Metal density geometry contains a reversed rectangle on ", layer->get_name());
    if (xl == xh || yl == yh)
      return;
    output.emplace_back(database.get_layer_table().get_design_idx(layer->get_name()),
                        GTLRectInt(static_cast<int32_t>(xl), static_cast<int32_t>(yl), static_cast<int32_t>(xh), static_cast<int32_t>(yh)));
  };
  auto append_rectangle = [&](idb::IdbLayer* layer, const idb::IdbRect* rect, int64_t dx = 0, int64_t dy = 0) {
    if (rect)
      append_bounds(layer, rect->get_low_x() + dx, rect->get_low_y() + dy, rect->get_high_x() + dx, rect->get_high_y() + dy);
  };
  auto append_pin = [&](idb::IdbPin* pin) {
    if (!pin)
      return;
    for (auto* shape : pin->get_port_box_list())
      if (shape)
        for (auto* rect : shape->get_rect_list())
          append_rectangle(shape->get_layer(), rect);
  };
  auto append_via = [&](idb::IdbVia* via, idb::IdbCoordinate<int32_t>* location = nullptr) {
    if (!via || !via->get_coordinate())
      return;
    // Via accessors already translate the master shape to the via coordinate.
    const int64_t dx = location ? int64_t(location->get_x()) - via->get_coordinate()->get_x() : 0;
    const int64_t dy = location ? int64_t(location->get_y()) - via->get_coordinate()->get_y() : 0;
    for (auto shape : {via->get_bottom_layer_shape(), via->get_top_layer_shape()})
      for (auto* rect : shape.get_rect_list())
        append_rectangle(shape.get_layer(), rect, dx, dy);
  };

  if (auto* pins = design->get_io_pin_list())
    for (auto* pin : pins->get_pin_list())
      append_pin(pin);
  if (auto* instances = design->get_instance_list())
    for (auto* instance : instances->get_instance_list())
      if (instance && instance->get_pin_list())
        for (auto* pin : instance->get_pin_list()->get_pin_list())
          append_pin(pin);
  if (auto* nets = design->get_net_list())
    for (auto* net : nets->get_net_list())
      if (net)
        net->for_each_segment([&](auto* segment) {
          if constexpr (std::is_same_v<decltype(segment), idb::IdbSpecialWireSegment*>) {
            // Preserve every landing, including multi-rectangle enclosures. LayoutMetal
            // unions this snapshot with routed edges, patches, pins and fills.
            idb::IdbRoutingGeometry geometry(segment);
            for (const auto& [layer, rect] : geometry.rectangles())
              append_rectangle(layer, &rect);
          } else {
            for (auto* via : segment->get_via_list())
              append_via(via);
          }
        });
  if (auto* nets = design->get_special_net_list())
    for (auto* net : nets->get_net_list())
      if (net && net->get_wire_list())
        for (auto* wire : net->get_wire_list()->get_wire_list())
          if (wire)
            for (auto* segment : wire->segments()) {
              if (!segment)
                continue;
              for (auto* via : segment->get_via_list())
                append_via(via);
              if (segment->is_polygon()) {
                for (const auto& rect : segment->get_metal_rects())
                  append_rectangle(segment->get_layer(), &rect);
              }
              if (segment->is_rect())
                append_rectangle(segment->get_layer(), segment->get_delta_rect());
              auto* layer = dynamic_cast<idb::IdbLayerRouting*>(segment->get_layer());
              const auto& points = segment->get_point_list();
              if (!layer || points.size() < 2)
                continue;
              const int64_t width = segment->get_route_width() > 0 ? segment->get_route_width() : layer->get_width();
              if (width <= 0)
                RCXLOG.error(Loc::current(), "Invalid special route width for metal density");
              for (std::size_t i = 1; i < points.size(); ++i) {
                auto* a = points[i - 1];
                auto* b = points[i];
                if (!a || !b)
                  RCXLOG.error(Loc::current(), "Missing special route point for metal density");
                if (a->get_x() == b->get_x() && a->get_y() == b->get_y())
                  continue;
                if (a->get_x() != b->get_x() && a->get_y() != b->get_y())
                  RCXLOG.error(Loc::current(), "Nonorthogonal special route is unsupported for metal density");
                const bool horizontal = a->get_y() == b->get_y();
                const int64_t first = horizontal ? a->get_x() : a->get_y(), second = horizontal ? b->get_x() : b->get_y();
                const int64_t ext_a = segment->get_point_ext(a).value_or(i == 1 ? 0 : width / 2);
                const int64_t ext_b = segment->get_point_ext(b).value_or(i + 1 == points.size() ? 0 : width / 2);
                if (ext_a < 0 || ext_b < 0)
                  RCXLOG.error(Loc::current(), "Negative special route endpoint extension");
                const int64_t lo = first < second ? first - ext_a : second - ext_b;
                const int64_t hi = first < second ? second + ext_b : first + ext_a;
                const int64_t side = (horizontal ? a->get_y() : a->get_x()) - width / 2;
                if (horizontal)
                  append_bounds(layer, lo, side, hi, side + width);
                else
                  append_bounds(layer, side, lo, side + width, hi);
              }
            }
  if (auto* fills = design->get_fill_list())
    for (auto* fill : fills->get_fill_list()) {
      if (!fill)
        continue;
      if (fill->get_type() == idb::IdbFill::kLayer && fill->get_layer()) {
        auto* layer = fill->get_layer();
        for (auto* rect : layer->get_rect_list())
          append_rectangle(layer->get_layer(), rect);
      } else if (fill->get_type() == idb::IdbFill::kVia && fill->get_via()) {
        auto* fill_via = fill->get_via();
        for (auto* location : fill_via->get_coordinate_list())
          if (location)
            append_via(fill_via->get_via(), location);
      }
    }
}

void RCXInterface::wrapEnvGroundShapes()
{
  auto* design = dmInst->get_idb_def_service()->get_design();
  auto& database = RCXDM.getDatabase();
  auto& output = database.get_layout_data().get_env_ground_shapes();
  output.clear();
  auto& obs_out = database.get_layout_data().get_obs_context_shapes();
  obs_out.clear();
  auto& pg_pin_out = database.get_layout_data().get_grounded_pin_context_shapes();
  pg_pin_out.clear();
  if (!design) {
    return;
  }

  bool collect_pattern_context = false;
  for (const auto& corner : RCXDM.getConfig().corner_list) {
    if (corner.get_pattern_cap_config().enabled()) {
      collect_pattern_context = true;
      break;
    }
  }

  const auto& design_name_to_idx = database.get_layer_table().get_design_name_to_idx_map();

  auto append_bounds = [&](idb::IdbLayer* layer, int64_t xl, int64_t yl, int64_t xh, int64_t yh) {
    if (!layer || (!layer->is_routing() && !layer->is_cut())) {
      return;
    }
    auto it = design_name_to_idx.find(layer->get_name());
    if (it == design_name_to_idx.end() || it->second <= 0) {
      return;
    }
    for (int64_t coordinate : {xl, yl, xh, yh}) {
      if (coordinate < std::numeric_limits<int32_t>::min() || coordinate > std::numeric_limits<int32_t>::max()) {
        return;
      }
    }
    if (xl >= xh || yl >= yh) {
      return;
    }
    output.emplace_back(it->second,
                        GTLRectInt(static_cast<int32_t>(xl),
                                   static_cast<int32_t>(yl),
                                   static_cast<int32_t>(xh),
                                   static_cast<int32_t>(yh)));
  };

  auto append_rectangle = [&](idb::IdbLayer* layer, const idb::IdbRect* rect, int64_t dx = 0, int64_t dy = 0) {
    if (rect) {
      append_bounds(layer,
                    rect->get_low_x() + dx,
                    rect->get_low_y() + dy,
                    rect->get_high_x() + dx,
                    rect->get_high_y() + dy);
    }
  };

  auto append_layer_shape = [&](idb::IdbLayerShape* shape) {
    if (!shape || !shape->get_layer()) {
      return;
    }
    for (auto* rect : shape->get_rect_list()) {
      append_rectangle(shape->get_layer(), rect);
    }
  };

  auto append_pin = [&](idb::IdbPin* pin) {
    if (!pin) {
      return;
    }
    for (auto* shape : pin->get_port_box_list()) {
      append_layer_shape(shape);
    }
  };

  auto append_via_all_layers = [&](idb::IdbVia* via, idb::IdbCoordinate<int32_t>* location = nullptr) {
    if (!via || !via->get_coordinate()) {
      return;
    }
    const int64_t dx = location ? int64_t(location->get_x()) - via->get_coordinate()->get_x() : 0;
    const int64_t dy = location ? int64_t(location->get_y()) - via->get_coordinate()->get_y() : 0;
    for (auto shape : {via->get_bottom_layer_shape(), via->get_cut_layer_shape(), via->get_top_layer_shape()}) {
      for (auto* rect : shape.get_rect_list()) {
        append_rectangle(shape.get_layer(), rect, dx, dy);
      }
    }
  };

  auto is_grounded_or_floating_pin = [](idb::IdbPin* pin) -> bool {
    if (!pin) {
      return false;
    }
    if (pin->is_special_net_pin() || pin->get_net() == nullptr) {
      return true;
    }
    return pin->get_net()->is_pdn();
  };

  // 1. Power/ground or unconnected top-level IO pins
  if (auto* pins = design->get_io_pin_list()) {
    for (auto* pin : pins->get_pin_list()) {
      if (is_grounded_or_floating_pin(pin)) {
        append_pin(pin);
      }
    }
  }

  // 2. Placed instance VDD/VSS pins, unconnected instance pins, and LEF cell OBS metals
  if (auto* instances = design->get_instance_list()) {
    for (auto* instance : instances->get_instance_list()) {
      if (!instance || instance->is_unplaced()) {
        continue;
      }
      if (instance->get_pin_list()) {
        for (auto* pin : instance->get_pin_list()->get_pin_list()) {
          if (is_grounded_or_floating_pin(pin)) {
            append_pin(pin);
            if (collect_pattern_context) {
              for (auto* pshape : pin->get_port_box_list()) {
                if (pshape && pshape->get_layer() && pshape->get_layer()->is_routing()) {
                  if (auto it_l = design_name_to_idx.find(pshape->get_layer()->get_name());
                      it_l != design_name_to_idx.end() && it_l->second > 0) {
                    for (auto* rect : pshape->get_rect_list()) {
                      if (!rect) continue;
                      const int x0 = rect->get_low_x();
                      const int y0 = rect->get_low_y();
                      const int x1 = rect->get_high_x();
                      const int y1 = rect->get_high_y();
                      if (x1 > x0 && y1 > y0) {
                        pg_pin_out.emplace_back(it_l->second, GTLRectInt(x0, y0, x1, y1));
                      }
                    }
                  }
                }
              }
            }
          }
        }
      }
      for (auto* obs_shape : instance->get_obs_box_list()) {
        append_layer_shape(obs_shape);
        if (collect_pattern_context && obs_shape && obs_shape->get_layer() && obs_shape->get_layer()->is_routing()) {
          if (auto it_l = design_name_to_idx.find(obs_shape->get_layer()->get_name());
              it_l != design_name_to_idx.end() && it_l->second > 0) {
            for (auto* rect : obs_shape->get_rect_list()) {
              if (!rect) continue;
              const int x0 = rect->get_low_x();
              const int y0 = rect->get_low_y();
              const int x1 = rect->get_high_x();
              const int y1 = rect->get_high_y();
              if (x1 > x0 && y1 > y0) {
                obs_out.emplace_back(it_l->second, GTLRectInt(x0, y0, x1, y1));
              }
            }
          }
        }
      }
    }
  }

  // 3. SPECIALNETS power/ground wires, patches, and vias (bottom + cut + top)
  if (auto* nets = design->get_special_net_list()) {
    for (auto* net : nets->get_net_list()) {
      if (!net || !net->get_wire_list()) {
        continue;
      }
      for (auto* wire : net->get_wire_list()->get_wire_list()) {
        if (!wire) {
          continue;
        }
        for (auto* segment : wire->get_segment_list()) {
          if (!segment) {
            continue;
          }
          for (auto* via : segment->get_via_list()) {
            append_via_all_layers(via);
          }
          if (segment->is_polygon()) {
            for (const auto& rect : segment->get_metal_rects()) {
              append_rectangle(segment->get_layer(), &rect);
            }
          }
          if (segment->is_rect()) {
            append_rectangle(segment->get_layer(), segment->get_delta_rect());
          }
          auto* layer = dynamic_cast<idb::IdbLayerRouting*>(segment->get_layer());
          const auto& points = segment->get_point_list();
          if (!layer || points.size() < 2) {
            continue;
          }
          const int64_t width = segment->get_route_width() > 0 ? segment->get_route_width() : layer->get_width();
          if (width <= 0) {
            continue;
          }
          for (std::size_t i = 1; i < points.size(); ++i) {
            auto* a = points[i - 1];
            auto* b = points[i];
            if (!a || !b) {
              continue;
            }
            if (a->get_x() == b->get_x() && a->get_y() == b->get_y()) {
              continue;
            }
            if (a->get_x() != b->get_x() && a->get_y() != b->get_y()) {
              continue;
            }
            const bool horizontal = a->get_y() == b->get_y();
            const int64_t first = horizontal ? a->get_x() : a->get_y();
            const int64_t second = horizontal ? b->get_x() : b->get_y();
            const int64_t ext_a = segment->get_point_ext(a).value_or(i == 1 ? 0 : width / 2);
            const int64_t ext_b = segment->get_point_ext(b).value_or(i + 1 == points.size() ? 0 : width / 2);
            if (ext_a < 0 || ext_b < 0) {
              continue;
            }
            const int64_t lo = first < second ? first - ext_a : second - ext_b;
            const int64_t hi = first < second ? second + ext_b : first + ext_a;
            const int64_t side = (horizontal ? a->get_y() : a->get_x()) - width / 2;
            if (horizontal) {
              append_bounds(layer, lo, side, hi, side + width);
            } else {
              append_bounds(layer, side, lo, side + width, hi);
            }
          }
        }
      }
    }
  }

  // 4. DEF metal and via fills
  if (auto* fills = design->get_fill_list()) {
    for (auto* fill : fills->get_fill_list()) {
      if (!fill) {
        continue;
      }
      if (fill->get_type() == idb::IdbFill::kLayer && fill->get_layer()) {
        auto* layer = fill->get_layer();
        for (auto* rect : layer->get_rect_list()) {
          append_rectangle(layer->get_layer(), rect);
        }
      } else if (fill->get_type() == idb::IdbFill::kVia && fill->get_via()) {
        auto* fill_via = fill->get_via();
        for (auto* location : fill_via->get_coordinate_list()) {
          if (location) {
            append_via_all_layers(fill_via->get_via(), location);
          }
        }
      }
    }
  }
}
}  // namespace ircx
