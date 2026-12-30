/* SPDX-License-Identifier: MulanPSL-2.0 */
#ifndef ECCDB_C_GEOMETRY_H
#define ECCDB_C_GEOMETRY_H
#include "eccdb_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Reports the number of instances written and whether more matched. */

ECCDB_C_API eccdb_status_t eccdb_query_instances_in_rect(const eccdb_db_t* db, eccdb_rect_t rect, uint32_t capacity,
                                                         eccdb_instance_id_t* ids, uint32_t* out_count, uint8_t* out_truncated);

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
