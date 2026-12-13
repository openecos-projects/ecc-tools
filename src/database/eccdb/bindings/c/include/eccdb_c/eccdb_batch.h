/* SPDX-License-Identifier: MulanPSL-2.0 */
#ifndef ECCDB_C_BATCH_H
#define ECCDB_C_BATCH_H
#include "eccdb_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/* A batch owns its arrays until release, even after database close. Batch IDs
 * in the placement column are tokens specific to the originating database. */
typedef struct
{
  const uint64_t* instance_ids;
  const int32_t *x, *y, *width, *height;
  const uint8_t *orient, *status;
  uint32_t count;
  uint64_t db_cookie, revision;
} eccdb_placement_arrays_view_t;

typedef struct
{
  eccdb_placement_arrays_view_t placement;
  const uint64_t* master_ids;
  /* count+1 offsets delimit names in the contiguous byte arena. */
  const int32_t* name_offsets;
  const char* names;
} eccdb_instance_view_t;

ECCDB_C_API eccdb_status_t eccdb_export_placement_batch(const eccdb_db_t* db, eccdb_placement_batch_t** out_batch,
                                                        eccdb_placement_arrays_view_t* out_view);
ECCDB_C_API void eccdb_placement_batch_release(eccdb_placement_batch_t* batch);
ECCDB_C_API eccdb_status_t eccdb_apply_placement_batch(eccdb_db_t* db, uint32_t count, const uint64_t* instance_ids, const int32_t* x,
                                                       const int32_t* y, const uint8_t* orient_or_null);

ECCDB_C_API eccdb_status_t eccdb_export_instance_view_batch(const eccdb_db_t* db, eccdb_instance_view_batch_t** out_batch,
                                                            eccdb_instance_view_t* out_view);
ECCDB_C_API void eccdb_instance_view_batch_release(eccdb_instance_view_batch_t* batch);
/* Arrow C Data Interface, shared with Arrow's public abi.h guard. */
#ifndef ARROW_C_DATA_INTERFACE
#define ARROW_C_DATA_INTERFACE
#define ARROW_FLAG_DICTIONARY_ORDERED 1
#define ARROW_FLAG_NULLABLE 2
#define ARROW_FLAG_MAP_KEYS_SORTED 4
struct ArrowSchema
{
  const char* format;
  const char* name;
  const char* metadata;
  int64_t flags;
  int64_t n_children;
  struct ArrowSchema** children;
  struct ArrowSchema* dictionary;
  void (*release)(struct ArrowSchema*);
  void* private_data;
};
struct ArrowArray
{
  int64_t length;
  int64_t null_count;
  int64_t offset;
  int64_t n_buffers;
  int64_t n_children;
  const void** buffers;
  struct ArrowArray** children;
  struct ArrowArray* dictionary;
  void (*release)(struct ArrowArray*);
  void* private_data;
};
#endif

/* Provide empty output structs. Release callbacks own their references
 * independently of the original batch. */
ECCDB_C_API eccdb_status_t eccdb_placement_batch_arrow(const eccdb_placement_batch_t* batch, struct ArrowArray* array,
                                                       struct ArrowSchema* schema);
ECCDB_C_API eccdb_status_t eccdb_instance_view_batch_arrow(const eccdb_instance_view_batch_t* batch, struct ArrowArray* array,
                                                           struct ArrowSchema* schema);
#ifdef __cplusplus
}
#endif
#endif
