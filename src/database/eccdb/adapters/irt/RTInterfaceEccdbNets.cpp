// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <string>

#include "ConnectType.hpp"
#include "DataManager.hpp"
#include "Direction.hpp"
#include "EXTLayerRect.hpp"
#include "Logger.hpp"
#include "Net.hpp"
#include "Pin.hpp"
#include "PlanarRect.hpp"
#include "RTInterface.hpp"
#include "RTInterfaceEccdbReadDetail.h"
#include "Utility.hpp"

namespace irt::eccdb_detail {

namespace {

ConnectType connectTypeFromUse(eccdb::DesignSignalUse use)
{
  return use == eccdb::DesignSignalUse::kClock ? ConnectType::kClock : ConnectType::kSignal;
}

bool isCoreMaster(eccdb::LibraryCellMasterType type)
{
  return type >= eccdb::LibraryCellMasterType::kCore && type <= eccdb::LibraryCellMasterType::kEndcapBottomRight;
}

int32_t irtOrientation(eccdb::DesignOrientation orientation)
{
  switch (orientation) {
    case eccdb::DesignOrientation::kN:
      return 1;
    case eccdb::DesignOrientation::kW:
      return 2;
    case eccdb::DesignOrientation::kS:
      return 3;
    case eccdb::DesignOrientation::kE:
      return 4;
    case eccdb::DesignOrientation::kFN:
      return 5;
    case eccdb::DesignOrientation::kFE:
      return 6;
    case eccdb::DesignOrientation::kFS:
      return 7;
    case eccdb::DesignOrientation::kFW:
      return 8;
  }
  return 0;
}

void appendPinShapes(Pin& pin, const std::vector<LayeredRect>& routing, const std::vector<LayeredRect>& cut, const EccdbLayerTable& layers)
{
  auto& routing_shapes = pin.get_routing_shape_list();
  auto& cut_shapes = pin.get_cut_shape_list();
  for (const auto& shape : routing) {
    const auto* index = shape.index != nullptr ? shape.index : layers.find(shape.layer);
    if (index == nullptr || !index->routing) {
      continue;
    }
    EXTLayerRect rect;
    rect.set_real_ll(shape.rect.ll_x, shape.rect.ll_y);
    rect.set_real_ur(shape.rect.ur_x, shape.rect.ur_y);
    rect.set_layer_idx(index->wrap_idx);
    routing_shapes.push_back(std::move(rect));
  }
  for (const auto& shape : cut) {
    const auto* index = shape.index != nullptr ? shape.index : layers.find(shape.layer);
    if (index == nullptr || !index->cut) {
      continue;
    }
    EXTLayerRect rect;
    rect.set_real_ll(shape.rect.ll_x, shape.rect.ll_y);
    rect.set_real_ur(shape.rect.ur_x, shape.rect.ur_y);
    rect.set_layer_idx(index->wrap_idx);
    cut_shapes.push_back(std::move(rect));
  }
}

void appendViaToPin(Pin& pin, const ViaShapes& shapes, const EccdbLayerTable& layers, std::vector<LayerBox>& boxes)
{
  auto& routing_shapes = pin.get_routing_shape_list();
  auto append_box = [&](const LayeredRect& source) {
    const auto* index = source.index != nullptr ? source.index : layers.find(source.layer);
    if (index == nullptr || !index->routing) {
      return;
    }
    EXTLayerRect target;
    target.set_real_ll(source.rect.ll_x, source.rect.ll_y);
    target.set_real_ur(source.rect.ur_x, source.rect.ur_y);
    target.set_layer_idx(index->wrap_idx);
    routing_shapes.push_back(std::move(target));
  };
  forEachViaRoutingBox(shapes, boxes, append_box);
  appendPinShapes(pin, {}, shapes.cut, layers);
}

void appendOffsetViaToPin(Pin& pin, const ViaShapes& shapes, eccdb::Point offset, const EccdbLayerTable& layers,
                          std::vector<LayerBox>& boxes)
{
  boxes.clear();
  for (const auto& shape : shapes.routing) {
    LayeredRect placed = shape;
    placed.rect = placed.rect.offset(offset.x, offset.y);
    auto it = std::find_if(boxes.begin(), boxes.end(), [&](const auto& entry) { return entry.shape.layer == placed.layer; });
    if (it == boxes.end()) {
      boxes.push_back(LayerBox{placed});
    } else {
      it->shape.rect = it->shape.rect.united(placed.rect);
    }
  }
  for (const auto& box : boxes) {
    const auto* index = box.shape.index != nullptr ? box.shape.index : layers.find(box.shape.layer);
    if (index == nullptr || !index->routing) {
      continue;
    }
    EXTLayerRect target;
    target.set_real_ll(box.shape.rect.ll_x, box.shape.rect.ll_y);
    target.set_real_ur(box.shape.rect.ur_x, box.shape.rect.ur_y);
    target.set_layer_idx(index->wrap_idx);
    pin.get_routing_shape_list().push_back(std::move(target));
  }
  for (const auto& shape : shapes.cut) {
    LayeredRect placed = shape;
    placed.rect = placed.rect.offset(offset.x, offset.y);
    const auto* index = placed.index != nullptr ? placed.index : layers.find(placed.layer);
    if (index == nullptr || !index->cut) {
      continue;
    }
    EXTLayerRect target;
    target.set_real_ll(placed.rect.ll_x, placed.rect.ll_y);
    target.set_real_ur(placed.rect.ur_x, placed.rect.ur_y);
    target.set_layer_idx(index->wrap_idx);
    pin.get_cut_shape_list().push_back(std::move(target));
  }
}

}  // namespace

void wrapNets(Database& database, const eccdb::DesignStore& design, const eccdb::PhysicalDesignService& physical,
              const WrapperEntityTables& entities, const EccdbLayerTable& layers, NetSkipCache& skip_cache,
              const OrientedGeometryCache<CachedMasterGeometry>& term_geometry_cache)
{
  const auto& design_registry = design.designRegistry().registry();
  const auto net_instance_pins_for = [&design_registry](eccdb::DesignNetId net) {
    const auto* pins = design_registry.try_get<const eccdb::DesignNetInstancePins>(net.entity());
    return pins == nullptr ? std::span<const eccdb::DesignInstancePinId>{} : std::span<const eccdb::DesignInstancePinId>{pins->values};
  };
  const auto net_io_pins_for = [&design_registry](eccdb::DesignNetId net) {
    const auto* pins = design_registry.try_get<const eccdb::DesignNetIoPins>(net.entity());
    return pins == nullptr ? std::span<const eccdb::DesignIoPinId>{} : std::span<const eccdb::DesignIoPinId>{pins->values};
  };

  auto& net_list = database.get_net_list();
  std::vector<eccdb::DesignNetId> valid_nets;
  design.netlistStorage().forEachRegularNet([&](const auto net_id, const auto&) {
    if (netIsSkipping(design, entities, net_id, skip_cache, true)) {
      return;
    }
    valid_nets.push_back(net_id);
  });
  // Keep ECCDB adapter output deterministic. The differential fixture
  // applies the same ordering to its iDB source before invoking iRT.
  std::sort(valid_nets.begin(), valid_nets.end(), [&entities](const auto lhs, const auto rhs) {
    const auto& lhs_net = entities.nets.get(lhs.entity());
    const auto& rhs_net = entities.nets.get(rhs.entity());
    if (lhs_net.name != rhs_net.name) {
      return lhs_net.name < rhs_net.name;
    }
    return lhs.packed() < rhs.packed();
  });

  net_list.resize(valid_nets.size());
#pragma omp parallel
  {
    std::vector<LayeredRect> routing_scratch;
    std::vector<LayeredRect> cut_scratch;
    std::vector<LayerBox> via_boxes_scratch;
#pragma omp for schedule(guided, 256)
    for (size_t index = 0; index < valid_nets.size(); ++index) {
      const auto net_id = valid_nets[index];
      const auto& src = entities.nets.get(net_id.entity());
      Net& net = net_list[index];
      net.set_net_name(src.name);
      net.set_connect_type(connectTypeFromUse(src.use));

      auto& pin_list = net.get_pin_list();
      const auto instance_pins = net_instance_pins_for(net_id);
      const auto io_pins = net_io_pins_for(net_id);
      for (const auto pin_id : instance_pins) {
        const auto& instance_pin = entities.instance_pins.get(pin_id);
        const auto& term = entities.master_terms.get(instance_pin.master_term.entity());
        if (term.ports.empty()) {
          continue;
        }
        const auto& instance = entities.instances.get(instance_pin.instance.entity());
        if (instance.placement_status == eccdb::DesignPlacementStatus::kUnplaced)
          continue;
        const auto& master = entities.masters.get(instance.master.entity());
        Pin pin;
        pin.set_pin_name(RTUTIL.getString(instance.name, ":", term.name));
        pin.set_inst_name(instance.name);
        pin.set_cell_master_name(master.name);
        pin.set_orient(irtOrientation(instance.orientation));
        pin.set_inst_origin(PlanarCoord{instance.origin.x, instance.origin.y});
        pin.set_local_pin_name(term.name);
        pin.set_is_core(isCoreMaster(master.type));
        pin.set_is_macro(master.type == eccdb::LibraryCellMasterType::kBlock || master.type == eccdb::LibraryCellMasterType::kBlockBlackbox
                         || master.type == eccdb::LibraryCellMasterType::kBlockSoft);
        pin.set_is_pad(isPadMaster(master.type));
        const auto& term_geometry = term_geometry_cache.at(instance_pin.master_term, instance.orientation);
        routing_scratch.clear();
        cut_scratch.clear();
        routing_scratch.reserve(term_geometry.routing.size());
        cut_scratch.reserve(term_geometry.cut.size());
        for (const auto& shape : term_geometry.routing) {
          LayeredRect placed = shape;
          placed.rect = placed.rect.offset(instance.origin.x, instance.origin.y);
          routing_scratch.push_back(placed);
        }
        for (const auto& shape : term_geometry.cut) {
          LayeredRect placed = shape;
          placed.rect = placed.rect.offset(instance.origin.x, instance.origin.y);
          cut_scratch.push_back(placed);
        }
        appendPinShapes(pin, routing_scratch, cut_scratch, layers);
        for (const auto& via : term_geometry.vias) {
          appendOffsetViaToPin(pin, via, instance.origin, layers, via_boxes_scratch);
        }
        if (pin.get_is_macro() || pin.get_is_pad()) {
          const auto body = placeMasterRect(
              eccdb::Rect{.ll_x = 0, .ll_y = 0, .ur_x = static_cast<int32_t>(master.width), .ur_y = static_cast<int32_t>(master.height)},
              instance.origin, instance.orientation, static_cast<int32_t>(master.width), static_cast<int32_t>(master.height));
          pin.set_inst_bbox(PlanarRect{body.ll_x, body.ll_y, body.ur_x, body.ur_y});
          const auto edge = RTI.getMacroPinEdge(pin);
          pin.set_macro_pin_edge(edge);
          if (edge == MacroPinEdge::kNorth || edge == MacroPinEdge::kSouth) {
            pin.set_preferred_escape_direction(Direction::kVertical);
          } else if (edge == MacroPinEdge::kEast || edge == MacroPinEdge::kWest) {
            pin.set_preferred_escape_direction(Direction::kHorizontal);
          }
          pin.set_preferred_conn_layer_idx(RTI.getPreferredConnLayerIdx(pin));
        }
        pin_list.push_back(std::move(pin));
      }
      for (const auto pin_id : io_pins) {
        const auto& io_pin = entities.io_pins.get(pin_id.entity());
        if (io_pin.pins.empty()) {
          continue;
        }
        Pin pin;
        pin.set_pin_name(io_pin.name);
        pin.set_is_core(false);
        for (const auto block_pin_id : io_pin.pins) {
          const auto& block_pin = entities.block_pins.get(block_pin_id.entity());
          const auto& geometry = design.geometryRegistry();
          if (block_pin.placement_status == eccdb::DesignPlacementStatus::kUnplaced
              && (block_pin.flags & eccdb::DesignIoPinPortFlag::kHasPlacement) == 0) {
            continue;
          }
          routing_scratch.clear();
          cut_scratch.clear();
          for (const auto id : block_pin.rectangles) {
            const auto& rect = geometry.get<eccdb::DesignPinRectangle>(id);
            const auto* index = layers.find(rect.layer);
            LayeredRect placed{.layer = rect.layer,
                               .rect = placeMasterRect(rect.rectangle, block_pin.origin, block_pin.orientation, 0, 0),
                               .index = index};
            if (index != nullptr && index->cut) {
              cut_scratch.push_back(placed);
            } else {
              routing_scratch.push_back(placed);
            }
          }
          for (const auto id : block_pin.polygons) {
            const auto& polygon = geometry.get<eccdb::DesignPinPolygon>(id);
            for (const auto& rect : eccdb::decomposePolygonToRectangles(polygon.points)) {
              const auto* index = layers.find(polygon.layer);
              LayeredRect placed{
                  .layer = polygon.layer, .rect = placeMasterRect(rect, block_pin.origin, block_pin.orientation, 0, 0), .index = index};
              if (index != nullptr && index->cut) {
                cut_scratch.push_back(placed);
              } else {
                routing_scratch.push_back(placed);
              }
            }
          }
          appendPinShapes(pin, routing_scratch, cut_scratch, layers);
          for (const auto id : block_pin.vias) {
            const auto& via = geometry.get<eccdb::DesignPinVia>(id);
            const auto placed = placeMasterPoint(via.origin, block_pin.origin, block_pin.orientation, 0, 0);
            appendViaToPin(
                pin,
                resolveViaShapes(
                    physical,
                    {.tech_via = via.tech_via, .design_via = via.design_via, .origin = placed, .orientation = block_pin.orientation}),
                layers, via_boxes_scratch);
          }
        }
        pin_list.push_back(std::move(pin));
      }

      bool has_shape = false;
      BoundingBox bbox;
      for (auto& pin : pin_list) {
        auto extend = [&](const auto& shape) {
          if (!has_shape) {
            bbox.set_real_rect(shape.get_real_rect());
            has_shape = true;
            return;
          }
          bbox.set_real_ll_x(std::min(bbox.get_real_ll_x(), shape.get_real_ll_x()));
          bbox.set_real_ll_y(std::min(bbox.get_real_ll_y(), shape.get_real_ll_y()));
          bbox.set_real_ur_x(std::max(bbox.get_real_ur_x(), shape.get_real_ur_x()));
          bbox.set_real_ur_y(std::max(bbox.get_real_ur_y(), shape.get_real_ur_y()));
        };
        for (const auto& shape : pin.get_routing_shape_list()) {
          extend(shape);
        }
        for (const auto& shape : pin.get_cut_shape_list()) {
          extend(shape);
        }
      }
      if (has_shape) {
        net.set_bounding_box(bbox);
      }

      std::string driven_name;
      bool found_driven = false;
      for (const auto pin_id : instance_pins) {
        const auto& instance_pin = entities.instance_pins.get(pin_id);
        const auto& term = entities.master_terms.get(instance_pin.master_term.entity());
        if (term.direction == eccdb::LibraryMasterTermDirection::kOutput
            || term.direction == eccdb::LibraryMasterTermDirection::kOutputTriState) {
          driven_name = RTUTIL.getString(entities.instances.get(instance_pin.instance.entity()).name, ":", term.name);
          found_driven = true;
          break;
        }
      }
      if (!found_driven) {
        for (const auto pin_id : io_pins) {
          const auto& io_pin = entities.io_pins.get(pin_id.entity());
          if (io_pin.direction == eccdb::DesignIoPinDirection::kInput) {
            driven_name = io_pin.name;
            found_driven = true;
            break;
          }
        }
      }
      if (!found_driven) {
        for (const auto pin_id : io_pins) {
          const auto& io_pin = entities.io_pins.get(pin_id.entity());
          if (io_pin.direction == eccdb::DesignIoPinDirection::kInOut) {
            driven_name = io_pin.name;
            found_driven = true;
            break;
          }
        }
      }
      if (!found_driven) {
        if (!io_pins.empty()) {
          driven_name = entities.io_pins.get(io_pins.front().entity()).name;
          found_driven = true;
        } else if (!instance_pins.empty()) {
          const auto& instance_pin = entities.instance_pins.get(instance_pins.front());
          driven_name = RTUTIL.getString(entities.instances.get(instance_pin.instance.entity()).name, ":",
                                         entities.master_terms.get(instance_pin.master_term.entity()).name);
          found_driven = true;
        }
      }
      if (found_driven) {
        for (Pin& pin : net.get_pin_list()) {
          if (pin.get_pin_name() == driven_name) {
            pin.set_is_driven(true);
          }
        }
      }
    }
  }
}

}  // namespace irt::eccdb_detail
