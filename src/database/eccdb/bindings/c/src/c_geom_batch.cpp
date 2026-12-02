// SPDX-License-Identifier: MulanPSL-2.0

#include "c_batches.h"
#include "geometry/GeometryPayloadService.h"

using namespace eccdb;
using namespace eccdb::c_api;

namespace {

template <class Out, class In, class Convert>
void project(std::vector<Out>& out, const std::vector<In>& from, Convert convert)
{
  out.reserve(from.size());
  for (const auto& row : from)
    out.push_back(convert(row));
}

Rect nativeRect(binary_v3::RectPod r)
{
  return {r.xl, r.yl, r.xh, r.yh};
}

bool readFirstFrame(const Db& db, uint8_t lod, uint64_t layer, Rect box, std::vector<eccdb_overview_tile_t>& out)
{
  const auto* frame = db.firstFrame();
  if (!frame || frame->tiles.empty() || frame->base_tile_size <= 0)
    return false;
  const auto die = nativeRect(db.partial->global.die_bbox);
  if (!die.contains(box))
    return false;

  bool has_level = false;
  for (const auto& tile : frame->tiles) {
    if (tile.lod != lod)
      continue;
    has_level = true;
    const auto bounds = nativeRect(tile.bounds);
    if (tile.kind != 1 || tile.layer != layer || !bounds.intersects(box, false))
      continue;
    auto& row
        = out.emplace_back(eccdb_overview_tile_t{tile.x, tile.y, rect(bounds), rect(nativeRect(tile.occupied)), {}, tile.shape_count});
    std::copy(std::begin(tile.occupancy), std::end(tile.occupancy), row.occupancy);
  }
  return has_level;
}

}  // namespace

eccdb_status_t eccdb_export_geom_payload_batch(const eccdb_db_t* key, eccdb_layer_id_t layer, eccdb_rect_t box,
                                               eccdb_geom_payload_batch_t** out, eccdb_geom_payload_view_t* view)
{
  if (out)
    *out = nullptr;
  return withDb(key, [&](Db& db) {
    output(out);
    output(view) = {};
    validateLayer(db, layer);
    GeometryQueryFilter filter;
    filter.layer = layer.raw;
    const auto native = GeometryPayloadService(db.chip().context()).queryGeometry(rect(box), filter);
    auto batch = std::make_unique<eccdb_geom_payload_batch>();
    batch->data = std::make_shared<Payload>();
    auto& data = *batch->data;
    const auto layerId = [&](uint64_t raw) { return eccdb_layer_id_t{raw, raw == UINT64_MAX ? 0 : db.cookie}; };
    project(data.headers, native.headers, [&](const auto& v) {
      return eccdb_geom_header_t{{v.id, db.cookie}, layerId(v.layer), rect(v.bounds), v.owner,       v.net, v.wire,
                                 v.flags,           v.source_path,    v.kind,         v.owner_domain};
    });
    project(data.segments, native.segments, [](const auto& v) {
      return eccdb_geom_segment_t{v.header_index, point(v.p0), point(v.p1),       v.width,         v.begin_cap, v.end_cap,
                                  v.begin_flags,  v.end_flags, v.begin_extension, v.end_extension, v.mask,      v.style};
    });
    project(data.rectangles, native.rectangles, [&](const auto& v) {
      return eccdb_geom_rectangle_t{v.header_index, layerId(v.layer), rect(v.rectangle), v.via_layer,
                                    v.flags,        v.mask,           v.spacing,         v.design_rule_width};
    });
    project(data.polygons, native.polygons, [&](const auto& v) {
      return eccdb_geom_polygon_t{v.header_index, v.point_offset, v.point_count, layerId(v.layer),
                                  v.flags,        v.mask,         v.spacing,     v.design_rule_width};
    });
    project(data.polygon_points, native.polygon_points, [](Point p) { return point(p); });
    project(data.points, native.points, [&](const auto& v) {
      return eccdb_geom_point_t{v.header_index, layerId(v.layer), point(v.point), v.flags, v.extension, v.mask, v.style};
    });
    project(data.vias, native.vias, [](const auto& v) {
      return eccdb_geom_via_t{v.header_index, point(v.origin), v.tech_via, v.design_via, v.exit_layer, v.flags,  v.top_mask,
                              v.cut_mask,     v.bottom_mask,   v.rows,     v.columns,    v.step_x,     v.step_y, v.orientation};
    });
    *view = {data.headers.data(),
             data.segments.data(),
             data.rectangles.data(),
             data.polygons.data(),
             data.polygon_points.data(),
             data.points.data(),
             data.vias.data(),
             count32(data.headers.size()),
             count32(data.segments.size()),
             count32(data.rectangles.size()),
             count32(data.polygons.size()),
             count32(data.polygon_points.size()),
             count32(data.points.size()),
             count32(data.vias.size()),
             db.revision};
    *out = batch.release();
  });
}

void eccdb_geom_payload_batch_release(eccdb_geom_payload_batch_t* batch)
{
  delete batch;
}

eccdb_status_t eccdb_export_overview_batch(const eccdb_db_t* key, uint8_t lod, eccdb_layer_id_t layer, eccdb_rect_t box,
                                           eccdb_overview_batch_t** out, eccdb_overview_view_t* view)
{
  if (out)
    *out = nullptr;
  return withDb(key, [&](Db& db) {
    output(out);
    output(view) = {};
    validateLayer(db, layer);
    const auto query_box = rect(box);
    auto batch = std::make_unique<eccdb_overview_batch>();
    batch->data = std::make_shared<std::vector<eccdb_overview_tile_t>>();
    int64_t base_tile_size;
    if (readFirstFrame(db, lod, layer.raw, query_box, *batch->data)) {
      base_tile_size = db.firstFrame()->base_tile_size;
    } else {
      const auto result = GeometryQueryService(db.chip().context()).queryOverview(query_box, lod);
      base_tile_size = result.base_tile_size;
      for (const auto& tile : result.tiles) {
        const auto found = std::ranges::find(tile.layers, layer.raw, &GeometryOverviewLayerRecord::layer);
        if (found == tile.layers.end())
          continue;
        auto& row = batch->data->emplace_back(
            eccdb_overview_tile_t{tile.tile_x, tile.tile_y, rect(tile.bounds), rect(found->bounds), {}, found->shape_count});
        std::copy(found->occupancy.begin(), found->occupancy.end(), row.occupancy);
      }
    }
    *view = {batch->data->data(), count32(batch->data->size()), lod, base_tile_size, db.revision};
    *out = batch.release();
  });
}

void eccdb_overview_batch_release(eccdb_overview_batch_t* batch)
{
  delete batch;
}
