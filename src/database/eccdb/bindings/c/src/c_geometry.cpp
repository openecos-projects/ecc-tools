// SPDX-License-Identifier: MulanPSL-2.0

#include "c_internal.h"
#include "eccdb_geometry.h"
#include "geometry/GeometryQueryService.h"

using namespace eccdb;
using namespace eccdb::c_api;

namespace {

template <class Id>
void checkBuffer(uint32_t capacity, Id* ids, uint32_t* count)
{
  require(ids || capacity == 0, "query ID buffer is null");
  output(count) = 0;
}

template <class Id, class Native, class Encode>
uint32_t copyIds(uint32_t capacity, Id* ids, const std::vector<Native>& source, Encode encode)
{
  const auto count = static_cast<uint32_t>(std::min<std::size_t>(capacity, source.size()));
  for (uint32_t i = 0; i < count; ++i)
    ids[i] = encode(source[i]);
  return count;
}

}  // namespace

eccdb_status_t eccdb_query_layer_shapes(const eccdb_db_t* key, eccdb_layer_id_t layer, eccdb_rect_t box, uint32_t capacity,
                                        eccdb_shape_id_t* ids, uint32_t* count, uint8_t* truncated)
{
  return withDb(key, [&](Db& db) {
    checkBuffer(capacity, ids, count);
    output(truncated) = 0;
    validateLayer(db, layer);
    const GeometryQueryFilter filter{.layer = layer.raw};
    const auto hits = GeometryQueryService(db.chip().context()).queryShapeIds(rect(box), filter);
    *count = copyIds(capacity, ids, hits, [&](uint64_t id) { return eccdb_shape_id_t{id, db.cookie}; });
    *truncated = *count < hits.size();
  });
}

eccdb_status_t eccdb_query_layer_sample(const eccdb_db_t* key, eccdb_layer_id_t layer, eccdb_rect_t box, uint32_t max_candidates,
                                        uint32_t capacity, eccdb_shape_id_t* ids, uint32_t* count)
{
  return withDb(key, [&](Db& db) {
    checkBuffer(capacity, ids, count);
    validateLayer(db, layer);
    const auto hits = GeometryQueryService(db.chip().context()).queryLayerSample(layer.raw, rect(box), max_candidates);
    *count = copyIds(capacity, ids, hits, [&](ShapeHandle id) { return eccdb_shape_id_t{id.raw, db.cookie}; });
  });
}

eccdb_status_t eccdb_query_layer_prefix(const eccdb_db_t* key, eccdb_layer_id_t layer, eccdb_rect_t box, uint32_t budget,
                                        const eccdb_cancel_flag_t* cancel, uint32_t capacity, eccdb_shape_id_t* ids, uint32_t* count,
                                        uint8_t* truncated)
{
  return withDb(key, [&](Db& db) {
    checkBuffer(capacity, ids, count);
    output(truncated) = 0;
    checkedCookie(db, layer);
    const SpatialCancel flag(cancel);
    require(!flag.requested(), "query cancelled", ECCDB_ERR_CANCELLED);
    validateLayer(db, layer);
    const auto hits = GeometryQueryService(db.chip().context()).queryLayerPrefix(layer.raw, rect(box), budget, flag);
    *count = copyIds(capacity, ids, hits.handles, [&](ShapeHandle id) { return eccdb_shape_id_t{id.raw, db.cookie}; });
    *truncated = hits.truncated || *count < hits.handles.size();
    require(!hits.cancelled && !flag.requested(), "query cancelled", ECCDB_ERR_CANCELLED);
  });
}

eccdb_status_t eccdb_query_instances_in_rect(const eccdb_db_t* key, eccdb_rect_t box, uint32_t capacity, eccdb_instance_id_t* ids,
                                             uint32_t* count, uint8_t* truncated)
{
  return withDb(key, [&](Db& db) {
    checkBuffer(capacity, ids, count);
    output(truncated) = 0;
    auto hits = GeometryQueryService(db.chip().context()).queryInstancesPrefix(rect(box), capacity);
    *count = copyIds(capacity, ids, hits.handles, [&](DesignInstanceId id) {
      return eccdb_instance_id_t{db.instances.publish(id.packed()), db.cookie};
    });
    *truncated = hits.truncated;
  });
}

eccdb_status_t eccdb_hit_test_point(const eccdb_db_t* key, eccdb_point_t origin, int32_t radius, eccdb_shape_id_t* out)
{
  return withDb(key, [&](Db& db) {
    require(radius >= 0 && int64_t{origin.x} - radius >= INT32_MIN && int64_t{origin.y} - radius >= INT32_MIN
                && int64_t{origin.x} + radius <= INT32_MAX && int64_t{origin.y} + radius <= INT32_MAX,
            "invalid hit radius");
    const auto hit = GeometryQueryService(db.chip().context()).hitTest(point(origin), radius);
    found(hit.has_value(), "no shape at point");
    output(out) = {*hit, db.cookie};
  });
}
