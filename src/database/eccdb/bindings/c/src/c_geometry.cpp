// SPDX-License-Identifier: MulanPSL-2.0

#include "c_internal.h"
#include "eccdb_geometry.h"


using namespace eccdb;
using namespace eccdb::c_api;

eccdb_status_t eccdb_query_instances_in_rect(const eccdb_db_t* key, eccdb_rect_t box, uint32_t capacity, eccdb_instance_id_t* ids,
                                             uint32_t* count, uint8_t* truncated)
{
  return withDb(key, [&](Db& db) {
    require(ids || capacity == 0, "query ID buffer is null");
    output(count) = 0;
    output(truncated) = 0;
    auto hits = db.chip().design().instanceIndex().queryInstancesPrefix(rect(box), capacity);
    for (const auto id : hits.handles) {
      ids[*count] = {db.instances.publish(id.packed()), db.cookie};
      ++*count;
    }
    *truncated = hits.truncated;
  });
}
