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

typedef struct
{
  eccdb_shape_id_t id;
  eccdb_layer_id_t layer;
  eccdb_rect_t bounds;
  uint64_t owner, net, wire;
  uint32_t flags, source_path;
  uint8_t kind, owner_domain;
} eccdb_geom_header_t;

typedef struct
{
  uint32_t header_index;
  eccdb_point_t p0, p1;
  int32_t width;
  double begin_cap, end_cap;
  uint32_t begin_flags, end_flags;
  int32_t begin_extension, end_extension;
  uint32_t mask;
  int32_t style;
} eccdb_geom_segment_t;

typedef struct
{
  uint32_t header_index;
  eccdb_layer_id_t layer;
  eccdb_rect_t bounds;
  uint64_t via_layer;
  uint32_t flags, mask;
  int32_t spacing, design_rule_width;
} eccdb_geom_rectangle_t;

typedef struct
{
  uint32_t header_index, point_offset, point_count;
  eccdb_layer_id_t layer;
  uint32_t flags, mask;
  int32_t spacing, design_rule_width;
} eccdb_geom_polygon_t;

typedef struct
{
  uint32_t header_index;
  eccdb_layer_id_t layer;
  eccdb_point_t point;
  uint32_t flags;
  int32_t extension;
  uint32_t mask;
  int32_t style;
} eccdb_geom_point_t;

typedef struct
{
  uint32_t header_index;
  eccdb_point_t origin;
  uint64_t tech_via, design_via, exit_layer;
  uint32_t flags, top_mask, cut_mask, bottom_mask, rows, columns;
  int32_t step_x, step_y;
  uint8_t orient;
} eccdb_geom_via_t;

typedef struct
{
  const eccdb_geom_header_t* headers;
  const eccdb_geom_segment_t* segments;
  const eccdb_geom_rectangle_t* rectangles;
  const eccdb_geom_polygon_t* polygons;
  const eccdb_point_t* polygon_points;
  const eccdb_geom_point_t* points;
  const eccdb_geom_via_t* vias;
  uint32_t header_count, segment_count, rectangle_count, polygon_count, polygon_point_count, point_count, via_count;
  uint64_t geometry_epoch;
} eccdb_geom_payload_view_t;

typedef struct
{
  int64_t tile_x, tile_y;
  eccdb_rect_t bounds, occupied;
  uint64_t occupancy[4];
  uint32_t shape_count;
} eccdb_overview_tile_t;

typedef struct
{
  const eccdb_overview_tile_t* tiles;
  uint32_t count;
  uint8_t lod;
  int64_t base_tile_size;
  uint64_t geometry_epoch;
} eccdb_overview_view_t;

ECCDB_C_API eccdb_status_t eccdb_export_placement_batch(const eccdb_db_t* db, eccdb_placement_batch_t** out_batch,
                                                        eccdb_placement_arrays_view_t* out_view);
ECCDB_C_API void eccdb_placement_batch_release(eccdb_placement_batch_t* batch);
ECCDB_C_API eccdb_status_t eccdb_apply_placement_batch(eccdb_db_t* db, uint32_t count, const uint64_t* instance_ids, const int32_t* x,
                                                       const int32_t* y, const uint8_t* orient_or_null);

ECCDB_C_API eccdb_status_t eccdb_export_instance_view_batch(const eccdb_db_t* db, eccdb_instance_view_batch_t** out_batch,
                                                            eccdb_instance_view_t* out_view);
ECCDB_C_API void eccdb_instance_view_batch_release(eccdb_instance_view_batch_t* batch);
ECCDB_C_API eccdb_status_t eccdb_export_geom_payload_batch(const eccdb_db_t* db, eccdb_layer_id_t layer, eccdb_rect_t rect,
                                                           eccdb_geom_payload_batch_t** out_batch, eccdb_geom_payload_view_t* out_view);
ECCDB_C_API void eccdb_geom_payload_batch_release(eccdb_geom_payload_batch_t* batch);
ECCDB_C_API eccdb_status_t eccdb_export_overview_batch(const eccdb_db_t* db, uint8_t lod, eccdb_layer_id_t layer, eccdb_rect_t rect,
                                                       eccdb_overview_batch_t** out_batch, eccdb_overview_view_t* out_view);
ECCDB_C_API void eccdb_overview_batch_release(eccdb_overview_batch_t* batch);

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

enum eccdb_geom_plane_e
{
  ECCDB_GEOM_HEADERS,
  ECCDB_GEOM_SEGMENTS,
  ECCDB_GEOM_RECTANGLES,
  ECCDB_GEOM_POLYGONS,
  ECCDB_GEOM_POLYGON_POINTS,
  ECCDB_GEOM_POINTS,
  ECCDB_GEOM_VIAS
};

/* Provide empty output structs. Release callbacks own their references
 * independently of the original batch. Geometry and overview planes are
 * fixed-size binary records with the corresponding POD layout above. */
ECCDB_C_API eccdb_status_t eccdb_placement_batch_arrow(const eccdb_placement_batch_t* batch, struct ArrowArray* array,
                                                       struct ArrowSchema* schema);
ECCDB_C_API eccdb_status_t eccdb_instance_view_batch_arrow(const eccdb_instance_view_batch_t* batch, struct ArrowArray* array,
                                                           struct ArrowSchema* schema);
ECCDB_C_API eccdb_status_t eccdb_geom_payload_batch_arrow(const eccdb_geom_payload_batch_t* batch, uint8_t plane, struct ArrowArray* array,
                                                          struct ArrowSchema* schema);
ECCDB_C_API eccdb_status_t eccdb_overview_batch_arrow(const eccdb_overview_batch_t* batch, struct ArrowArray* array,
                                                      struct ArrowSchema* schema);

#ifdef __cplusplus
}
#endif
#endif
