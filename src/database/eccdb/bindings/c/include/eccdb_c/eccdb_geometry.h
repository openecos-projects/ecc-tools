/* SPDX-License-Identifier: MulanPSL-2.0 */
#ifndef ECCDB_C_GEOMETRY_H
#define ECCDB_C_GEOMETRY_H
#include "eccdb_types.h"

#ifndef __cplusplus
#include <stdatomic.h>
typedef _Atomic(int32_t) eccdb_cancel_flag_t;
#else
typedef volatile int32_t eccdb_cancel_flag_t;
extern "C" {
#endif

/* Queries write up to capacity IDs and report the number written. A truncated
 * result has more hits than fit in the buffer. A null buffer requires capacity 0.
 * Sample examines at most max_candidates directory entries without building
 * a spatial tree. Prefix stops after budget hits, or when the flag becomes set. */
ECCDB_C_API eccdb_status_t eccdb_query_layer_shapes(const eccdb_db_t* db, eccdb_layer_id_t layer, eccdb_rect_t rect, uint32_t capacity,
                                                    eccdb_shape_id_t* ids, uint32_t* out_count, uint8_t* out_truncated);
ECCDB_C_API eccdb_status_t eccdb_query_layer_sample(const eccdb_db_t* db, eccdb_layer_id_t layer, eccdb_rect_t rect,
                                                    uint32_t max_candidates, uint32_t capacity, eccdb_shape_id_t* ids, uint32_t* out_count);
ECCDB_C_API eccdb_status_t eccdb_query_layer_prefix(const eccdb_db_t* db, eccdb_layer_id_t layer, eccdb_rect_t rect, uint32_t budget,
                                                    const eccdb_cancel_flag_t* cancel, uint32_t capacity, eccdb_shape_id_t* ids,
                                                    uint32_t* out_count, uint8_t* out_truncated);
ECCDB_C_API eccdb_status_t eccdb_query_instances_in_rect(const eccdb_db_t* db, eccdb_rect_t rect, uint32_t capacity,
                                                         eccdb_instance_id_t* ids, uint32_t* out_count, uint8_t* out_truncated);
ECCDB_C_API eccdb_status_t eccdb_hit_test_point(const eccdb_db_t* db, eccdb_point_t point, int32_t radius, eccdb_shape_id_t* out);

enum eccdb_delta_kind_e
{
  ECCDB_DELTA_INSTANCE_MOVED = 1
};

typedef struct
{
  eccdb_instance_id_t instance;
  eccdb_point_t before, after;
  uint8_t kind;
} eccdb_delta_event_t;

/* Moves accumulate as DBU offsets. Commit applies them atomically and
 * consumes the session on success. On error, abort releases the session.
 * Commit's delta array is caller-owned and may outlive the database. */
ECCDB_C_API eccdb_status_t eccdb_edit_session_begin(eccdb_db_t* db, uint64_t expected_revision, eccdb_edit_session_t** out);
ECCDB_C_API eccdb_status_t eccdb_edit_move_instance(eccdb_edit_session_t* session, eccdb_instance_id_t id, int32_t dx, int32_t dy);
ECCDB_C_API eccdb_status_t eccdb_edit_session_commit(eccdb_edit_session_t* session, uint32_t* out_delta_count,
                                                     const eccdb_delta_event_t** out_deltas);
ECCDB_C_API eccdb_status_t eccdb_edit_session_abort(eccdb_edit_session_t* session);
ECCDB_C_API void eccdb_delta_events_release(const eccdb_delta_event_t* deltas);

#ifdef __cplusplus
}
#endif
#endif
