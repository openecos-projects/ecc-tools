/* SPDX-License-Identifier: MulanPSL-2.0 */
#ifndef ECCDB_C_TYPES_H
#define ECCDB_C_TYPES_H

#include "eccdb_export.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef uint32_t eccdb_status_t;
enum eccdb_status_e
{
  ECCDB_OK = 0,
  ECCDB_ERR_INVALID_ARGUMENT = 1,
  ECCDB_ERR_INVALID_DB_HANDLE = 2,
  ECCDB_ERR_NOT_FOUND = 3,
  ECCDB_ERR_CONFLICT = 4,
  ECCDB_ERR_FROZEN_READ_ONLY = 5,
  ECCDB_ERR_IO_FAILED = 6,
  ECCDB_ERR_SCHEMA_MISMATCH = 7,
  ECCDB_ERR_CANCELLED = 8,
  ECCDB_ERR_INTERNAL = 255
};

/* Valid until the next ABI call on this thread that reports a status. */
ECCDB_C_API const char* eccdb_last_error_message(void);

typedef struct eccdb_db eccdb_db_t;
typedef struct eccdb_tx eccdb_tx_t;
typedef struct eccdb_edit_session eccdb_edit_session_t;
typedef struct eccdb_placement_batch eccdb_placement_batch_t;
typedef struct eccdb_geom_payload_batch eccdb_geom_payload_batch_t;
typedef struct eccdb_overview_batch eccdb_overview_batch_t;
typedef struct eccdb_instance_view_batch eccdb_instance_view_batch_t;

/* IDs are database-local. A zero cookie is invalid. */
typedef struct
{
  uint64_t raw, db_cookie;
} eccdb_instance_id_t;
typedef struct
{
  uint64_t raw, db_cookie;
} eccdb_net_id_t;
typedef struct
{
  uint64_t raw, db_cookie;
} eccdb_shape_id_t;
typedef struct
{
  uint64_t raw, db_cookie;
} eccdb_layer_id_t;
typedef struct
{
  uint64_t raw, db_cookie;
} eccdb_master_id_t;
typedef struct
{
  uint64_t raw, db_cookie;
} eccdb_via_id_t;

/* A borrowed byte range, possibly without a trailing NUL. Unless a batch
 * owns it, the range is valid until the next call on the same database. */
typedef struct
{
  const char* data;
  uint32_t len;
} eccdb_str_view_t;
typedef struct
{
  int32_t x, y;
} eccdb_point_t;
typedef struct
{
  int32_t ll_x, ll_y, ur_x, ur_y;
} eccdb_rect_t;

typedef uint8_t eccdb_orient_t;
enum eccdb_orient_e
{
  ECCDB_ORIENT_N,
  ECCDB_ORIENT_S,
  ECCDB_ORIENT_E,
  ECCDB_ORIENT_W,
  ECCDB_ORIENT_FN,
  ECCDB_ORIENT_FS,
  ECCDB_ORIENT_FE,
  ECCDB_ORIENT_FW
};

typedef uint8_t eccdb_placement_status_t;
enum eccdb_placement_status_e
{
  ECCDB_UNPLACED,
  ECCDB_PLACED,
  ECCDB_FIXED,
  ECCDB_COVER
};

typedef uint32_t eccdb_load_mask_t;
enum eccdb_load_mask_e
{
  ECCDB_LOAD_GLOBAL_ONLY,
  ECCDB_LOAD_NETLIST_ONLY,
  ECCDB_LOAD_VIEWER_FIRST_FRAME,
  ECCDB_LOAD_FULL
};

typedef uint8_t eccdb_binary_codec_t;
enum eccdb_binary_codec_e
{
  ECCDB_CODEC_NONE,
  ECCDB_CODEC_ZSTD,
  ECCDB_CODEC_ZLIB
};

typedef uint16_t eccdb_binary_domain_t;
enum eccdb_binary_domain_e
{
  ECCDB_DOMAIN_TECH = 1,
  ECCDB_DOMAIN_LIBRARY,
  ECCDB_DOMAIN_DESIGN,
  ECCDB_DOMAIN_BUNDLE
};

#ifdef __cplusplus
}
#endif
#endif
