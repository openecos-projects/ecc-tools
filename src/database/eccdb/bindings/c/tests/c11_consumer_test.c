/* SPDX-License-Identifier: MulanPSL-2.0 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "eccdb_batch.h"
#include "eccdb_db.h"
#include "eccdb_design.h"
#include "eccdb_geometry.h"
#include "eccdb_packs.h"
#include "eccdb_tech_lib.h"

#define CHECK(condition)                                                                               \
  do {                                                                                                 \
    if (!(condition)) {                                                                                \
      fprintf(stderr, "%s:%d: %s (%s)\n", __FILE__, __LINE__, #condition, eccdb_last_error_message()); \
      exit(EXIT_FAILURE);                                                                              \
    }                                                                                                  \
  } while (0)
#define OK(call) CHECK((call) == ECCDB_OK)
#define STR(literal) ((eccdb_str_view_t){literal, sizeof(literal) - 1})

static const char* const lef[] = {"consumer.lef"};
static const char def[] = "consumer.def";
static const char verilog[] = "consumer.v";
static const char bundle[] = "consumer.v3";

static void write_text(const char* path, const char* content)
{
  FILE* file = fopen(path, "w");
  CHECK(file && fputs(content, file) >= 0 && fclose(file) == 0);
}

static void fixture(void)
{
  write_text(lef[0],
             "VERSION 5.8 ;\nBUSBITCHARS \"[]\" ;\nDIVIDERCHAR \"/\" ;\n"
             "UNITS\n DATABASE MICRONS 1000 ;\nEND UNITS\n"
             "LAYER M1\n TYPE ROUTING ;\n DIRECTION HORIZONTAL ;\n PITCH 0.2 ;\n WIDTH 0.1 ;\nEND M1\n"
             "SITE coreSite\n CLASS CORE ;\n SIZE 0.2 BY 0.4 ;\nEND coreSite\n"
             "MACRO INV\n CLASS CORE ;\n ORIGIN 0 0 ;\n SIZE 0.2 BY 0.4 ;\n SITE coreSite ;\n"
             " PIN A\n DIRECTION INPUT ;\n USE SIGNAL ;\n PORT\n LAYER M1 ;\n RECT 0 0 0.05 0.05 ;\n END\n END A\n"
             " PIN Y\n DIRECTION OUTPUT ;\n USE SIGNAL ;\n PORT\n LAYER M1 ;\n RECT 0.1 0 0.15 0.05 ;\n END\n END Y\n"
             "END INV\nEND LIBRARY\n");
  write_text(def,
             "VERSION 5.8 ;\nDIVIDERCHAR \"/\" ;\nBUSBITCHARS \"[]\" ;\n"
             "DESIGN consumer ;\nUNITS DISTANCE MICRONS 1000 ;\nDIEAREA ( 0 0 ) ( 2000 2000 ) ;\n"
             "ROW ROW0 coreSite 0 0 N DO 10 BY 1 STEP 200 0 ;\n"
             "COMPONENTS 1 ;\n- u0 INV + PLACED ( 200 200 ) N ;\nEND COMPONENTS\n"
             "NETS 1 ;\n- n0 ( u0 A ) + ROUTED M1 ( 300 300 ) ( 800 300 ) ;\nEND NETS\nEND DESIGN\n");
  write_text(verilog, "module consumer (input a, output y); INV u0 (.A(a), .Y(y)); endmodule\n");
}

static void geometry(eccdb_db_t* db, eccdb_layer_id_t layer)
{
  eccdb_rect_t box = {0, 0, 2000, 2000};
  eccdb_shape_id_t ids[8], shape;
  eccdb_instance_id_t viewport[4];
  uint32_t count;
  uint8_t truncated;
  eccdb_cancel_flag_t cancel = 0;
  OK(eccdb_query_layer_sample(db, layer, box, 32, 8, ids, &count));
  CHECK(count > 0 && ids[0].db_cookie == layer.db_cookie);
  OK(eccdb_query_layer_prefix(db, layer, box, 4, &cancel, 8, ids, &count, &truncated));
  CHECK(count > 0);
  atomic_store(&cancel, 1);
  CHECK(eccdb_query_layer_prefix(db, layer, box, 4, &cancel, 8, ids, &count, &truncated) == ECCDB_ERR_CANCELLED);
  CHECK(count == 0);
  OK(eccdb_query_layer_shapes(db, layer, box, 8, ids, &count, &truncated));
  CHECK(count > 0);
  OK(eccdb_query_instances_in_rect(db, box, 4, viewport, &count, &truncated));
  CHECK(count == 1 && !truncated);
  OK(eccdb_hit_test_point(db, (eccdb_point_t){450, 300}, 1, &shape));

  eccdb_geom_payload_batch_t* geom;
  eccdb_geom_payload_view_t payload;
  OK(eccdb_export_geom_payload_batch(db, layer, box, &geom, &payload));
  CHECK(payload.header_count > 0 && payload.segment_count > 0);
  struct ArrowArray array = {0};
  struct ArrowSchema schema = {0};
  OK(eccdb_geom_payload_batch_arrow(geom, ECCDB_GEOM_SEGMENTS, &array, &schema));
  CHECK(array.buffers[1] == payload.segments);
  eccdb_geom_payload_batch_release(geom);
  CHECK(array.length > 0);
  schema.release(&schema);
  array.release(&array);

  eccdb_overview_batch_t* overview;
  eccdb_overview_view_t tiles;
  OK(eccdb_export_overview_batch(db, 0, layer, box, &overview, &tiles));
  CHECK(tiles.count > 0);
  eccdb_overview_batch_release(overview);
}

static void edit(eccdb_db_t* db, eccdb_master_id_t master, eccdb_instance_id_t existing)
{
  eccdb_tx_t* tx;
  eccdb_instance_id_t temporary;
  eccdb_instance_info_t instance;
  eccdb_net_id_t net;
  OK(eccdb_tx_begin(db, &tx));
  OK(eccdb_create_instance(db, STR("temporary"), master, &temporary));
  OK(eccdb_destroy_instance(db, existing));
  OK(eccdb_tx_rollback(tx));
  CHECK(eccdb_tx_commit(tx) == ECCDB_ERR_INVALID_DB_HANDLE);
  CHECK(eccdb_get_instance(db, temporary, &instance) == ECCDB_ERR_NOT_FOUND);
  OK(eccdb_get_instance(db, existing, &instance));

  OK(eccdb_tx_begin(db, &tx));
  OK(eccdb_create_instance(db, STR("u1"), master, &temporary));
  OK(eccdb_create_net(db, STR("local"), 0, &net));
  OK(eccdb_find_net(db, STR("local"), &net));
  OK(eccdb_connect_pin(db, temporary, STR("A"), net));
  OK(eccdb_disconnect_pin(db, temporary, STR("A")));
  OK(eccdb_destroy_net(db, net));
  OK(eccdb_place_instance(db, temporary, (eccdb_point_t){600, 700}, ECCDB_ORIENT_E, ECCDB_PLACED));
  OK(eccdb_tx_commit(tx));
  OK(eccdb_get_instance(db, temporary, &instance));

  eccdb_edit_session_t* session;
  const uint64_t revision = eccdb_revision(db);
  CHECK(eccdb_edit_session_begin(db, revision - 1, &session) == ECCDB_ERR_CONFLICT);
  OK(eccdb_edit_session_begin(db, revision, &session));
  OK(eccdb_edit_move_instance(session, temporary, 20, -30));
  uint32_t count;
  const eccdb_delta_event_t* events;
  OK(eccdb_edit_session_commit(session, &count, &events));
  CHECK(count == 1 && events[0].instance.raw == temporary.raw && events[0].before.x == 600 && events[0].after.y == 670);
  eccdb_delta_events_release(events);
  OK(eccdb_edit_session_begin(db, eccdb_revision(db), &session));
  OK(eccdb_place_instance(db, temporary, (eccdb_point_t){700, 800}, ECCDB_ORIENT_N, ECCDB_PLACED));
  CHECK(eccdb_edit_session_commit(session, &count, &events) == ECCDB_ERR_CONFLICT);
  OK(eccdb_edit_session_abort(session));
  OK(eccdb_destroy_instance(db, temporary));
}

static void batches(eccdb_db_t* db, eccdb_db_t* other, eccdb_instance_id_t instance)
{
  eccdb_placement_batch_t* batch;
  eccdb_placement_arrays_view_t data;
  OK(eccdb_export_placement_batch(db, &batch, &data));
  CHECK(data.count == 1 && data.db_cookie == instance.db_cookie && data.instance_ids[0] == instance.raw);
  CHECK(eccdb_apply_placement_batch(other, data.count, data.instance_ids, data.x, data.y, NULL) == ECCDB_ERR_NOT_FOUND);
  const int32_t x[] = {390}, y[] = {500};
  OK(eccdb_apply_placement_batch(db, data.count, data.instance_ids, x, y, NULL));
  eccdb_instance_info_t info;
  OK(eccdb_get_instance(db, instance, &info));
  CHECK(info.origin.x == x[0] && info.origin.y == y[0] && data.x[0] != x[0]);

  struct ArrowArray array = {0};
  struct ArrowSchema schema = {0};
  OK(eccdb_placement_batch_arrow(batch, &array, &schema));
  CHECK(array.n_children == 7 && array.children[1]->buffers[1] == data.x);
  eccdb_placement_batch_release(batch);
  CHECK(((const int32_t*) array.children[1]->buffers[1])[0] == 200);
  array.release(&array);
  schema.release(&schema);

  eccdb_instance_view_batch_t* instances;
  eccdb_instance_view_t view;
  OK(eccdb_export_instance_view_batch(db, &instances, &view));
  CHECK(view.placement.count == 1 && view.name_offsets[1] == 2 && memcmp(view.names, "u0", 2) == 0);
  eccdb_instance_view_batch_release(instances);
}

static void packs(eccdb_db_t* db)
{
  const int32_t nets[] = {-1};
  const eccdb_drc_violation_t violation = {{1, 2, 3, 4}, STR("spacing"), STR("M1"), nets, 1, 42, 1};
  OK(eccdb_drc_pack_add_violation(db, &violation));
  eccdb_drc_violation_t row;
  OK(eccdb_drc_pack_get(db, 0, &row));
  CHECK(row.bounds.ur_y == 4 && row.type.len == 7 && row.net_indices[0] == -1 && row.required_size == 42);
  uint32_t count;
  OK(eccdb_drc_pack_count(db, &count));
  CHECK(count == 1);

  eccdb_clock_tree_summary_t clocks;
  OK(eccdb_clock_tree_pack_summary(db, &clocks));
  CHECK(clocks.clock_count == 0 && clocks.node_count == 0 && clocks.edge_count == 0 && clocks.timing_count == 0);
  OK(eccdb_clock_tree_pack_clocks(db, 0, 0, NULL));
  OK(eccdb_clock_tree_pack_nodes(db, 0, 0, NULL));
  OK(eccdb_clock_tree_pack_edges(db, 0, 0, NULL));
  OK(eccdb_clock_tree_pack_timings(db, 0, 0, NULL));
  OK(eccdb_clock_tree_pack_clear(db));
}

static void binary_round_trip(eccdb_db_t* db)
{
  OK(eccdb_write_binary_v3(db, bundle, ECCDB_DOMAIN_BUNDLE, ECCDB_CODEC_NONE));
  OK(eccdb_write_binary_v3(db, "tech.v3", ECCDB_DOMAIN_TECH, ECCDB_CODEC_ZLIB));
  OK(eccdb_write_binary_v3(db, "lib.v3", ECCDB_DOMAIN_LIBRARY, ECCDB_CODEC_NONE));
  OK(eccdb_write_binary_v3(db, "design.v3", ECCDB_DOMAIN_DESIGN, ECCDB_CODEC_NONE));
  for (eccdb_load_mask_t mask = ECCDB_LOAD_GLOBAL_ONLY; mask <= ECCDB_LOAD_FULL; ++mask) {
    eccdb_db_t* opened;
    eccdb_design_info_t info;
    eccdb_instance_id_t id;
    uint32_t count;
    OK(eccdb_open_binary_v3(bundle, mask, NULL, NULL, &opened));
    OK(eccdb_design_info(opened, &info));
    CHECK(info.dbu_per_micron == 1000 && info.name.len == 8 && memcmp(info.name.data, "consumer", 8) == 0);
    OK(eccdb_instance_count(opened, &count));
    CHECK(count == 1);
    if (mask == ECCDB_LOAD_VIEWER_FIRST_FRAME) {
      eccdb_tech_layer_info_t layer;
      eccdb_overview_batch_t* overview;
      eccdb_overview_view_t tiles;
      OK(eccdb_tech_layer_by_name(opened, STR("M1"), &layer));
      OK(eccdb_export_overview_batch(opened, 0, layer.id, (eccdb_rect_t){0, 0, 2000, 2000}, &overview, &tiles));
      CHECK(tiles.count > 0);
      eccdb_overview_batch_release(overview);
      OK(eccdb_drc_pack_count(opened, &count));
      CHECK(count == 1);
    } else if (mask == ECCDB_LOAD_NETLIST_ONLY) {
      eccdb_net_id_t net;
      OK(eccdb_find_net(opened, STR("n0"), &net));
      OK(eccdb_block_term_count(opened, &count));
      CHECK(count == 0);
    }
    OK(eccdb_find_instance(opened, STR("u0"), &id));
    eccdb_instance_info_t instance;
    OK(eccdb_get_instance(opened, id, &instance));
    CHECK(instance.origin.x == 390);
    OK(eccdb_drc_pack_count(opened, &count));
    CHECK(count == 1);
    OK(eccdb_close(opened));
  }
  eccdb_db_t* design;
  OK(eccdb_open_binary_v3("design.v3", ECCDB_LOAD_FULL, "tech.v3", "lib.v3", &design));
  OK(eccdb_close(design));
}

int main(void)
{
  fixture();
  CHECK(eccdb_abi_version() == ((ECCDB_C_ABI_MAJOR << 16) | ECCDB_C_ABI_MINOR));
  eccdb_db_t *db, *other, *logical;
  OK(eccdb_open_lef_def(1, lef, def, &db));
  OK(eccdb_open_lef_verilog(1, lef, verilog, "consumer", &logical));
  OK(eccdb_close(logical));
  OK(eccdb_create_empty(&other));

  uint32_t count;
  eccdb_tech_layer_info_t layer, first;
  OK(eccdb_tech_layer_count(db, &count));
  CHECK(count == 1);
  OK(eccdb_tech_layer_at(db, 0, &first));
  OK(eccdb_tech_layer_by_name(db, STR("M1"), &layer));
  CHECK(layer.id.raw == first.id.raw && layer.kind == ECCDB_LAYER_ROUTING && layer.width == 100);
  eccdb_cell_master_info_t master;
  OK(eccdb_lib_cell_master_by_name(db, STR("INV"), &master));
  OK(eccdb_lib_master_term_count(db, master.id, &count));
  CHECK(count == 2);
  eccdb_master_term_info_t term;
  OK(eccdb_lib_master_term_at(db, master.id, 0, &term));
  CHECK(term.name.len == 1 && term.port_count == 1);
  eccdb_site_info_t site;
  OK(eccdb_lib_site_at(db, 0, &site));
  CHECK(site.width == 200);
  eccdb_row_info_t row;
  OK(eccdb_row_at(db, 0, &row));
  CHECK(row.bounds.ur_x == 2000);
  uint64_t segments;
  OK(eccdb_compact_segment_count(db, &segments));
  CHECK(segments == 1);

  eccdb_instance_id_t instance;
  eccdb_instance_info_t info;
  OK(eccdb_find_instance(db, STR("u0"), &instance));
  CHECK(eccdb_get_instance(other, instance, &info) == ECCDB_ERR_INVALID_DB_HANDLE);
  geometry(db, layer.id);
  edit(db, master.id, instance);
  batches(db, other, instance);
  OK(eccdb_prepare_read_views(db));
  packs(db);
  binary_round_trip(db);
  OK(eccdb_drc_pack_clear(db));
  OK(eccdb_drc_pack_count(db, &count));
  CHECK(count == 0);
  OK(eccdb_write_def(db, "output.def"));
  OK(eccdb_write_verilog(db, "output.v"));
  OK(eccdb_write_gds(db, "output.gds"));
  OK(eccdb_write_abstract_lef(db, "output.lef"));
  OK(eccdb_write_macro_tcl(db, "output.tcl"));
  OK(eccdb_render_thumbnail_png(db, "output.png", 64, 64));
  OK(eccdb_close(db));
  CHECK(eccdb_instance_count(db, &count) == ECCDB_ERR_INVALID_DB_HANDLE);
  CHECK(eccdb_close(db) == ECCDB_ERR_INVALID_DB_HANDLE);
  OK(eccdb_close(other));
  return EXIT_SUCCESS;
}
