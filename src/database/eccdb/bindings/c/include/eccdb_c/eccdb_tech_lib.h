/* SPDX-License-Identifier: MulanPSL-2.0 */
#ifndef ECCDB_C_TECH_LIB_H
#define ECCDB_C_TECH_LIB_H
#include "eccdb_types.h"

#ifdef __cplusplus
extern "C" {
#endif

enum eccdb_layer_kind_e
{
  ECCDB_LAYER_ROUTING = 1,
  ECCDB_LAYER_CUT,
  ECCDB_LAYER_IMPLANT,
  ECCDB_LAYER_MASTERSLICE,
  ECCDB_LAYER_OVERLAP
};

typedef struct
{
  eccdb_layer_id_t id;
  eccdb_str_view_t name;
  uint32_t order, flags;
  uint8_t kind, direction;
  int32_t width, pitch_x, pitch_y;
} eccdb_tech_layer_info_t;

typedef struct
{
  eccdb_via_id_t id;
  eccdb_str_view_t name;
  eccdb_rect_t bounds;
  double resistance;
  uint32_t flags;
  uint8_t generated;
} eccdb_via_master_info_t;

typedef struct
{
  eccdb_str_view_t name;
  int32_t width, height;
  uint8_t site_class;
} eccdb_site_info_t;

typedef struct
{
  eccdb_master_id_t id;
  eccdb_str_view_t name;
  uint32_t width, height;
  int64_t origin_x, origin_y;
  uint8_t type;
} eccdb_cell_master_info_t;

typedef struct
{
  eccdb_str_view_t name;
  uint32_t port_count;
  uint8_t direction, use, shape;
} eccdb_master_term_info_t;

ECCDB_C_API eccdb_status_t eccdb_tech_layer_count(const eccdb_db_t* db, uint32_t* out);
ECCDB_C_API eccdb_status_t eccdb_tech_layer_at(const eccdb_db_t* db, uint32_t index, eccdb_tech_layer_info_t* out);
ECCDB_C_API eccdb_status_t eccdb_tech_layer_by_name(const eccdb_db_t* db, eccdb_str_view_t name, eccdb_tech_layer_info_t* out);
ECCDB_C_API eccdb_status_t eccdb_tech_via_master_count(const eccdb_db_t* db, uint32_t* out);
ECCDB_C_API eccdb_status_t eccdb_tech_via_master_at(const eccdb_db_t* db, uint32_t index, eccdb_via_master_info_t* out);
ECCDB_C_API eccdb_status_t eccdb_lib_site_count(const eccdb_db_t* db, uint32_t* out);
ECCDB_C_API eccdb_status_t eccdb_lib_site_at(const eccdb_db_t* db, uint32_t index, eccdb_site_info_t* out);
ECCDB_C_API eccdb_status_t eccdb_lib_cell_master_count(const eccdb_db_t* db, uint32_t* out);
ECCDB_C_API eccdb_status_t eccdb_lib_cell_master_at(const eccdb_db_t* db, uint32_t index, eccdb_cell_master_info_t* out);
ECCDB_C_API eccdb_status_t eccdb_lib_cell_master_by_name(const eccdb_db_t* db, eccdb_str_view_t name, eccdb_cell_master_info_t* out);
ECCDB_C_API eccdb_status_t eccdb_lib_master_term_count(const eccdb_db_t* db, eccdb_master_id_t master, uint32_t* out);
ECCDB_C_API eccdb_status_t eccdb_lib_master_term_at(const eccdb_db_t* db, eccdb_master_id_t master, uint32_t index,
                                                    eccdb_master_term_info_t* out);

#ifdef __cplusplus
}
#endif
#endif
