/* SPDX-License-Identifier: MulanPSL-2.0 */
#ifndef ECCDB_C_DESIGN_H
#define ECCDB_C_DESIGN_H
#include "eccdb_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct
{
  eccdb_str_view_t name, site_name;
  eccdb_point_t origin;
  eccdb_rect_t bounds;
  eccdb_orient_t orient;
} eccdb_row_info_t;

typedef struct
{
  eccdb_instance_id_t id;
  eccdb_master_id_t master;
  eccdb_str_view_t name;
  eccdb_point_t origin;
  eccdb_orient_t orient;
  eccdb_placement_status_t status;
} eccdb_instance_info_t;

ECCDB_C_API eccdb_status_t eccdb_die_bounds(const eccdb_db_t* db, eccdb_rect_t* out);
ECCDB_C_API eccdb_status_t eccdb_core_bounds(const eccdb_db_t* db, eccdb_rect_t* out);
ECCDB_C_API eccdb_status_t eccdb_row_count(const eccdb_db_t* db, uint32_t* out);
ECCDB_C_API eccdb_status_t eccdb_row_at(const eccdb_db_t* db, uint32_t index, eccdb_row_info_t* out);

ECCDB_C_API eccdb_status_t eccdb_instance_count(const eccdb_db_t* db, uint32_t* out);
ECCDB_C_API eccdb_status_t eccdb_find_instance(const eccdb_db_t* db, eccdb_str_view_t name, eccdb_instance_id_t* out);
ECCDB_C_API eccdb_status_t eccdb_get_instance(const eccdb_db_t* db, eccdb_instance_id_t id, eccdb_instance_info_t* out);
ECCDB_C_API eccdb_status_t eccdb_create_instance(eccdb_db_t* db, eccdb_str_view_t name, eccdb_master_id_t master, eccdb_instance_id_t* out);
ECCDB_C_API eccdb_status_t eccdb_place_instance(eccdb_db_t* db, eccdb_instance_id_t id, eccdb_point_t origin, eccdb_orient_t orient,
                                                eccdb_placement_status_t status);
ECCDB_C_API eccdb_status_t eccdb_destroy_instance(eccdb_db_t* db, eccdb_instance_id_t id);

ECCDB_C_API eccdb_status_t eccdb_net_count(const eccdb_db_t* db, uint32_t* out);
ECCDB_C_API eccdb_status_t eccdb_find_net(const eccdb_db_t* db, eccdb_str_view_t name, eccdb_net_id_t* out);
ECCDB_C_API eccdb_status_t eccdb_create_net(eccdb_db_t* db, eccdb_str_view_t name, uint8_t special, eccdb_net_id_t* out);
ECCDB_C_API eccdb_status_t eccdb_destroy_net(eccdb_db_t* db, eccdb_net_id_t id);
ECCDB_C_API eccdb_status_t eccdb_connect_pin(eccdb_db_t* db, eccdb_instance_id_t instance, eccdb_str_view_t pin, eccdb_net_id_t net);
ECCDB_C_API eccdb_status_t eccdb_disconnect_pin(eccdb_db_t* db, eccdb_instance_id_t instance, eccdb_str_view_t pin);
ECCDB_C_API eccdb_status_t eccdb_block_term_count(const eccdb_db_t* db, uint32_t* out);

ECCDB_C_API eccdb_status_t eccdb_wire_count(const eccdb_db_t* db, uint64_t* out);
ECCDB_C_API eccdb_status_t eccdb_compact_segment_count(const eccdb_db_t* db, uint64_t* out);
ECCDB_C_API eccdb_status_t eccdb_compact_via_count(const eccdb_db_t* db, uint64_t* out);
ECCDB_C_API eccdb_status_t eccdb_compact_patch_count(const eccdb_db_t* db, uint64_t* out);

#ifdef __cplusplus
}
#endif
#endif
