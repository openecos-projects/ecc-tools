/* SPDX-License-Identifier: MulanPSL-2.0 */
#ifndef ECCDB_C_DB_H
#define ECCDB_C_DB_H

#include "eccdb_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct
{
  eccdb_str_view_t name;
  int32_t dbu_per_micron;
  uint64_t instance_count, net_count, wire_count;
} eccdb_design_info_t;

ECCDB_C_API eccdb_status_t eccdb_create_empty(eccdb_db_t** out_db);
ECCDB_C_API eccdb_status_t eccdb_open_lef_def(uint32_t lef_count, const char* const* lef_paths, const char* def_path, eccdb_db_t** out_db);
ECCDB_C_API eccdb_status_t eccdb_open_lef_verilog(uint32_t lef_count, const char* const* lef_paths, const char* verilog_path,
                                                  const char* top_or_null, eccdb_db_t** out_db);
/* Partial masks load and validate the selected chunks at open. All provide
 * design metadata. NETLIST_ONLY also provides name lookups, and
 * VIEWER_FIRST_FRAME provides layers, saved overview tiles and viewer packs.
 * Operations requiring native stores materialize them lazily. */
ECCDB_C_API eccdb_status_t eccdb_open_binary_v3(const char* path, eccdb_load_mask_t load_mask, const char* tech_dep_or_null,
                                                const char* lib_dep_or_null, eccdb_db_t** out_db);
ECCDB_C_API eccdb_status_t eccdb_close(eccdb_db_t* db);

ECCDB_C_API eccdb_status_t eccdb_write_def(const eccdb_db_t* db, const char* path);
ECCDB_C_API eccdb_status_t eccdb_write_verilog(const eccdb_db_t* db, const char* path);
ECCDB_C_API eccdb_status_t eccdb_write_gds(const eccdb_db_t* db, const char* path);
ECCDB_C_API eccdb_status_t eccdb_write_abstract_lef(const eccdb_db_t* db, const char* path);
ECCDB_C_API eccdb_status_t eccdb_write_macro_tcl(const eccdb_db_t* db, const char* path);
ECCDB_C_API eccdb_status_t eccdb_write_binary_v3(const eccdb_db_t* db, const char* path, eccdb_binary_domain_t domain_kind,
                                                 eccdb_binary_codec_t codec);
ECCDB_C_API eccdb_status_t eccdb_render_thumbnail_png(const eccdb_db_t* db, const char* path, uint32_t width, uint32_t height);

/* Warms read indexes. Calls on one database are serialized. */
ECCDB_C_API eccdb_status_t eccdb_prepare_read_views(const eccdb_db_t* db);
/* Returns zero and sets the thread-local error for invalid handles. */
ECCDB_C_API uint64_t eccdb_revision(const eccdb_db_t* db);
ECCDB_C_API eccdb_status_t eccdb_design_info(const eccdb_db_t* db, eccdb_design_info_t* out_info);

/* The transaction owner thread may read and write through db until commit or
 * rollback. Other threads get CONFLICT. Completion consumes the handle. */
ECCDB_C_API eccdb_status_t eccdb_tx_begin(eccdb_db_t* db, eccdb_tx_t** out_tx);
ECCDB_C_API eccdb_status_t eccdb_tx_commit(eccdb_tx_t* tx);
ECCDB_C_API eccdb_status_t eccdb_tx_rollback(eccdb_tx_t* tx);

#ifdef __cplusplus
}
#endif
#endif
