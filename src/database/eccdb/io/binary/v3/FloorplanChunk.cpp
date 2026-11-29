// SPDX-License-Identifier: MulanPSL-2.0

#include "binary/v3/Projection.h"

#include "design/DesignStore.h"

namespace eccdb::binary_v3::detail {
namespace {

struct FloorplanProjection
{
  std::vector<FloorplanObjectPod> rows;
  std::vector<LayerRectPod> rectangles;
  std::vector<LayerPolygonPod> polygons;
  std::vector<PointPod> points;
  std::vector<uint32_t> refs;

  void appendRect(uint32_t layer, Rect value)
  {
    rectangles.push_back({rect(value), layer, 0});
  }

  void appendPolygon(uint32_t layer, std::span<const Point> value)
  {
    polygons.push_back({layer, count32(points.size()), count32(value.size()), 0});
    for (const auto point : value) points.push_back({point.x, point.y});
  }

  FloorplanObjectPod area(const DesignGeometryStorage& storage, uint64_t id, uint16_t kind, uint32_t layer,
                          std::span<const GeometryShapeId> rect_ids, std::span<const GeometryShapeId> poly_ids)
  {
    FloorplanObjectPod row{.id = id, .kind = kind, .first = count32(rectangles.size()), .count = count32(rect_ids.size()),
                           .polygon_first = count32(polygons.size()), .polygon_count = count32(poly_ids.size()), .layer_id = layer};
    std::optional<Rect> bbox;
    const auto recordBounds = [&](GeometryShapeId shape) {
      const auto box = storage.boundsUncached(shape);
      bbox = bbox ? bbox->united(box) : box;
      return box;
    };
    for (const auto shape : rect_ids) appendRect(layer, recordBounds(shape));
    for (const auto shape : poly_ids) {
      const auto view = storage.shape(shape);
      if (const auto* polygon = std::get_if<const GeometryPolygon*>(&view.payload)) appendPolygon(layer, (*polygon)->points);
      static_cast<void>(recordBounds(shape));
    }
    row.bbox = rect(bbox.value_or(Rect{}));
    return row;
  }
};

}  // namespace

BinaryV3Chunk encodeFloorplan(const DesignStore& design, const LibraryIndices& library, DesignIndices& indices,
                              SymbolTable& symbols, std::span<const char> archive)
{
  FloorplanProjection projection;
  const auto& registry = design.designRegistry().registry();
  const auto& geometry = design.geometryStorage();
  for (auto [entity, row] : registry.view<const DesignRow>().each()) {
    const DesignRowId id{entity};
    projection.rows.push_back({.id = id64(id), .name_sym = symbol(symbols, row.name), .kind = 1,
                               .flags = static_cast<uint16_t>(row.flags), .bbox = rect(design.floorplanStorage().rowBounds(id)),
                               .x = row.origin.x, .y = row.origin.y, .count_x = row.repeat_count_x, .count_y = row.repeat_count_y,
                               .step_x = row.step_x, .step_y = row.step_y, .layer_id = indexOf(library.sites, id64(row.site)),
                               .aux = static_cast<uint32_t>(row.orientation)});
  }
  for (auto [entity, grid] : registry.view<const DesignTrackGrid>().each()) {
    projection.rows.push_back({.id = id64(DesignTrackGridId{entity}), .kind = 2, .flags = static_cast<uint16_t>(grid.flags),
                               .x = grid.start, .count_x = grid.track_count, .step_x = grid.step,
                               .first = count32(projection.refs.size()), .count = count32(grid.layers.size()),
                               .layer_id = grid.mask, .aux = static_cast<uint32_t>(grid.axis)});
    for (const auto layer : grid.layers) projection.refs.push_back(id32(layer));
  }
  for (auto [entity, grid] : registry.view<const DesignGCellGrid>().each()) {
    projection.rows.push_back({.id = id64(DesignGCellGridId{entity}), .kind = 3, .x = grid.start,
                               .count_x = grid.line_count, .step_x = grid.step, .aux = static_cast<uint32_t>(grid.axis)});
  }
  for (auto [entity, region] : registry.view<const DesignRegion>().each()) {
    auto row = projection.area(geometry, id64(DesignRegionId{entity}), 4, 0, region.rectangles, {});
    row.name_sym = symbol(symbols, region.name);
    row.aux = static_cast<uint32_t>(region.type);
    projection.rows.push_back(row);
  }
  for (auto [entity, group] : registry.view<const DesignGroup>().each()) {
    projection.rows.push_back({.id = id64(DesignGroupId{entity}), .name_sym = symbol(symbols, group.name), .kind = 5,
                               .flags = static_cast<uint16_t>(group.flags), .first = count32(projection.refs.size()),
                               .count = count32(group.instances.size())});
    for (const auto id : group.instances) projection.refs.push_back(indexOf(indices.instances, id64(id)));
  }
  for (auto [entity, blockage] : registry.view<const DesignBlockage>().each()) {
    auto row = projection.area(geometry, id64(DesignBlockageId{entity}), 6, blockage.layer ? id32(blockage.layer) : 0,
                               blockage.rectangles, blockage.polygons);
    row.flags = static_cast<uint16_t>(blockage.flags);
    row.aux = static_cast<uint32_t>(blockage.kind);
    projection.rows.push_back(row);
  }
  for (auto [entity, fill] : registry.view<const DesignFill>().each()) {
    auto row = projection.area(geometry, id64(DesignFillId{entity}), 7, id32(fill.layer), fill.rectangles, {});
    row.flags = static_cast<uint16_t>(fill.flags);
    row.aux = fill.mask;
    projection.rows.push_back(row);
  }
  for (uint32_t i = 0, size = count32(projection.rows.size()); i < size; ++i) {
    indices.floorplan.emplace(projection.rows[i].id, i);
  }

  if (const auto* ext = design.floorplanStorage().defExtensions()) {
    for (const auto& slot : ext->slots) {
      const auto layer = id32(slot.layer);
      projection.rows.push_back({.id = UINT64_MAX, .kind = 8, .first = count32(projection.rectangles.size()),
                                 .count = count32(slot.rectangles.size()), .polygon_first = count32(projection.polygons.size()),
                                 .polygon_count = count32(slot.polygons.size()), .layer_id = layer});
      for (const auto box : slot.rectangles) projection.appendRect(layer, box);
      for (const auto& polygon : slot.polygons) projection.appendPolygon(layer, polygon);
    }
    for (const auto& fill : ext->polygon_fills) {
      const auto layer = id32(fill.layer);
      projection.rows.push_back({.id = UINT64_MAX, .kind = 9, .flags = static_cast<uint16_t>(fill.opc),
                                 .polygon_first = count32(projection.polygons.size()), .polygon_count = count32(fill.geometry.polygons.size()),
                                 .layer_id = layer, .aux = static_cast<uint32_t>(fill.mask)});
      for (const auto& polygon : fill.geometry.polygons) projection.appendPolygon(layer, polygon);
    }
    for (const auto& fill : ext->via_fills) {
      projection.rows.push_back({.id = fill.tech_via ? id64(fill.tech_via) : id64(fill.design_via), .kind = 10,
                                 .flags = static_cast<uint16_t>(fill.opc | (bool(fill.design_via) << 1)),
                                 .first = count32(projection.points.size()), .count = count32(fill.origins.size()),
                                 .aux = static_cast<uint32_t>(fill.mask)});
      for (const auto p : fill.origins) projection.points.push_back({p.x, p.y});
    }
    for (const auto& property : ext->property_definitions) {
      projection.rows.push_back({.id = UINT64_MAX, .name_sym = symbol(symbols, property.name), .kind = 11,
                                 .layer_id = symbol(symbols, property.object_type), .aux = static_cast<uint32_t>(property.type)});
    }
    for (const auto& pin : ext->pin_properties) {
      projection.rows.push_back({.id = UINT64_MAX, .name_sym = symbol(symbols, pin.pin), .kind = 12,
                                 .layer_id = symbol(symbols, pin.instance)});
    }
  }

  ChunkBuilder builder(sizeof(FloorplanHeader));
  const FloorplanHeader header{builder.table(projection.rows), builder.table(projection.rectangles),
                                builder.table(projection.polygons), builder.table(projection.points),
                                builder.table(projection.refs), builder.append(archive)};
  return builder.finish(BinaryV3ChunkType::kDesignFloorplanPod, sizeof(FloorplanObjectPod), header);
}

}  // namespace eccdb::binary_v3::detail
