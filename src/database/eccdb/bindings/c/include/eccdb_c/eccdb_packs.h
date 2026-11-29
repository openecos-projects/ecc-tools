/* SPDX-License-Identifier: MulanPSL-2.0 */
#ifndef ECCDB_C_PACKS_H
#define ECCDB_C_PACKS_H
#include "eccdb_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct
{
  eccdb_rect_t bounds;
  eccdb_str_view_t type, layer;
  const int32_t* net_indices;
  uint32_t net_count;
  int32_t required_size;
  uint8_t is_routing;
} eccdb_drc_violation_t;

typedef struct
{
  uint32_t schema_version, dbu_per_micron;
  uint16_t stage, status, analysis_source, flags;
  uint64_t clock_count, root_count, node_count, edge_count, timing_count;
  double temperature_c;
} eccdb_clock_tree_summary_t;

typedef struct
{
  uint32_t clock_id, master_clock_id, root_first, root_count, node_first, node_count, edge_first, edge_count, sink_count;
  uint8_t flags, source_edge;
  eccdb_str_view_t name, diagnostics;
} eccdb_clock_t;

typedef struct
{
  uint32_t node_id, clock_id, owner_index;
  uint8_t kind, flags;
  eccdb_point_t position;
  eccdb_str_view_t instance, pin, master;
} eccdb_clock_node_t;

typedef struct
{
  uint32_t edge_id, from_node, to_node;
  uint8_t kind, polarity;
  uint16_t flags;
  uint64_t object_ref;
  eccdb_str_view_t net, cell;
} eccdb_clock_edge_t;

typedef struct
{
  uint32_t node_id, predecessor_node;
  uint16_t flags;
  uint8_t source_edge, local_edge;
  double arrival_ns, slew_ns;
  eccdb_str_view_t scenario;
} eccdb_clock_timing_t;

ECCDB_C_API eccdb_status_t eccdb_drc_pack_count(const eccdb_db_t* db, uint32_t* out);
ECCDB_C_API eccdb_status_t eccdb_drc_pack_get(const eccdb_db_t* db, uint32_t index, eccdb_drc_violation_t* out);
ECCDB_C_API eccdb_status_t eccdb_drc_pack_add_violation(eccdb_db_t* db, const eccdb_drc_violation_t* violation);
ECCDB_C_API eccdb_status_t eccdb_drc_pack_clear(eccdb_db_t* db);
ECCDB_C_API eccdb_status_t eccdb_clock_tree_pack_summary(const eccdb_db_t* db, eccdb_clock_tree_summary_t* out);
ECCDB_C_API eccdb_status_t eccdb_clock_tree_pack_clear(eccdb_db_t* db);

/* The summary provides slice bounds. Copy exactly count records starting at
 * first into caller storage. String fields continue to borrow the database. */
ECCDB_C_API eccdb_status_t eccdb_clock_tree_pack_clocks(const eccdb_db_t* db, uint64_t first, uint32_t count, eccdb_clock_t* out);
ECCDB_C_API eccdb_status_t eccdb_clock_tree_pack_roots(const eccdb_db_t* db, uint64_t first, uint32_t count, uint32_t* out);
ECCDB_C_API eccdb_status_t eccdb_clock_tree_pack_nodes(const eccdb_db_t* db, uint64_t first, uint32_t count, eccdb_clock_node_t* out);
ECCDB_C_API eccdb_status_t eccdb_clock_tree_pack_edges(const eccdb_db_t* db, uint64_t first, uint32_t count, eccdb_clock_edge_t* out);
ECCDB_C_API eccdb_status_t eccdb_clock_tree_pack_timings(const eccdb_db_t* db, uint64_t first, uint32_t count, eccdb_clock_timing_t* out);

#ifdef __cplusplus
}
#endif
#endif
