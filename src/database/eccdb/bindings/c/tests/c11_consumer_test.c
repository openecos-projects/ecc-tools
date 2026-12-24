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
             "LAYER V1\n TYPE CUT ;\n SPACING 0.05 ;\nEND V1\n"
             "LAYER M2\n TYPE ROUTING ;\n DIRECTION VERTICAL ;\n PITCH 0.2 ;\n WIDTH 0.12 ;\nEND M2\n"
             "LAYER IMPLANT1 TYPE IMPLANT ; END IMPLANT1\n"
             "LAYER SLICE TYPE MASTERSLICE ; END SLICE\n"
             "VIA V12 DEFAULT\n LAYER M1 ; RECT -0.04 -0.04 0.04 0.04 ;\n"
             " LAYER V1 ; RECT -0.02 -0.02 0.02 0.02 ;\n LAYER M2 ; RECT -0.05 -0.05 0.05 0.05 ;\nEND V12\n"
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
             "NETS 1 ;\n- n0 ( u0 A ) + ROUTED M1 ( 300 300 ) ( 800 300 ) V12\n"
             "  NEW M2 ( 800 300 ) RECT ( -70 -70 80 85 ) ;\nEND NETS\nEND DESIGN\n");
  write_text(verilog, "module consumer (input a, output y); INV u0 (.A(a), .Y(y)); endmodule\n");
}

static void invalid_inputs(eccdb_db_t* db, eccdb_instance_id_t instance, eccdb_master_id_t master)
{
  eccdb_db_t* failed = db;
  CHECK(eccdb_create_empty(NULL) == ECCDB_ERR_INVALID_ARGUMENT);
  CHECK(eccdb_open_lef_def(0, lef, def, &failed) == ECCDB_ERR_INVALID_ARGUMENT && failed == NULL);
  CHECK(eccdb_open_lef_def(1, NULL, def, &failed) == ECCDB_ERR_INVALID_ARGUMENT && failed == NULL);
  CHECK(eccdb_open_lef_def(1, lef, NULL, &failed) == ECCDB_ERR_INVALID_ARGUMENT && failed == NULL);
  CHECK(eccdb_open_lef_def(1, lef, "", &failed) == ECCDB_ERR_INVALID_ARGUMENT && failed == NULL);
  CHECK(eccdb_open_lef_def(1, lef, "consumer.lef/missing", &failed) == ECCDB_ERR_IO_FAILED && failed == NULL);
  CHECK(eccdb_open_binary_v3(def, ECCDB_LOAD_FULL, NULL, NULL, &failed) == ECCDB_ERR_SCHEMA_MISMATCH && failed == NULL);
  CHECK(eccdb_open_binary_v3(def, UINT32_MAX, NULL, NULL, &failed) == ECCDB_ERR_INVALID_ARGUMENT && failed == NULL);
  CHECK(eccdb_write_def(db, NULL) == ECCDB_ERR_INVALID_ARGUMENT);
  CHECK(eccdb_write_def(db, "") == ECCDB_ERR_INVALID_ARGUMENT);
  CHECK(eccdb_write_verilog(db, "consumer.lef/missing") == ECCDB_ERR_IO_FAILED);
  CHECK(eccdb_write_binary_v3(db, "invalid.v3", 0, ECCDB_CODEC_NONE) == ECCDB_ERR_INVALID_ARGUMENT);
  CHECK(eccdb_write_binary_v3(db, "invalid.v3", UINT16_MAX, ECCDB_CODEC_NONE) == ECCDB_ERR_INVALID_ARGUMENT);
  CHECK(eccdb_write_binary_v3(db, "invalid.v3", ECCDB_DOMAIN_BUNDLE, UINT8_MAX) == ECCDB_ERR_INVALID_ARGUMENT);

  const uint64_t revision = eccdb_revision(db);
  eccdb_instance_id_t duplicate;
  eccdb_net_id_t net;
  CHECK(eccdb_create_instance(db, STR("u0"), master, &duplicate) == ECCDB_ERR_CONFLICT);
  CHECK(eccdb_create_net(db, STR("n0"), 0, &net) == ECCDB_ERR_CONFLICT);
  CHECK(eccdb_create_net(db, STR("power"), 2, &net) == ECCDB_ERR_INVALID_ARGUMENT);
  CHECK(eccdb_place_instance(db, instance, (eccdb_point_t){0, 0}, UINT8_MAX, ECCDB_PLACED) == ECCDB_ERR_INVALID_ARGUMENT);
  CHECK(eccdb_place_instance(db, instance, (eccdb_point_t){0, 0}, ECCDB_ORIENT_N, UINT8_MAX) == ECCDB_ERR_INVALID_ARGUMENT);
  CHECK(eccdb_disconnect_pin(db, instance, STR("absent")) == ECCDB_ERR_NOT_FOUND);
  CHECK(eccdb_find_net(db, (eccdb_str_view_t){NULL, 1}, &net) == ECCDB_ERR_INVALID_ARGUMENT);
  CHECK(eccdb_find_net(db, (eccdb_str_view_t){NULL, 0}, &net) == ECCDB_ERR_INVALID_ARGUMENT);
  CHECK(eccdb_find_net(db, STR("n\0x"), &net) == ECCDB_ERR_INVALID_ARGUMENT);
  CHECK(eccdb_find_net(db, STR("absent"), &net) == ECCDB_ERR_NOT_FOUND);
  CHECK(strlen(eccdb_last_error_message()) > 0);
  const char bytes[] = {'n', '0', 'x'};
  OK(eccdb_find_net(db, (eccdb_str_view_t){bytes, 2}, &net));
  CHECK(eccdb_last_error_message()[0] == '\0');
  CHECK(eccdb_revision(db) == revision);
}

static void library_queries(eccdb_db_t* db, eccdb_master_id_t master)
{
  uint32_t count;
  eccdb_tech_layer_info_t layer;
  OK(eccdb_tech_layer_by_name(db, STR("V1"), &layer));
  CHECK(layer.kind == ECCDB_LAYER_CUT);
  OK(eccdb_tech_layer_by_name(db, STR("IMPLANT1"), &layer));
  CHECK(layer.kind == ECCDB_LAYER_IMPLANT);
  OK(eccdb_tech_layer_by_name(db, STR("SLICE"), &layer));
  CHECK(layer.kind == ECCDB_LAYER_MASTERSLICE);
  CHECK(eccdb_tech_layer_at(db, UINT32_MAX, &layer) == ECCDB_ERR_NOT_FOUND);
  CHECK(eccdb_tech_layer_by_name(db, STR("absent"), &layer) == ECCDB_ERR_NOT_FOUND);
  eccdb_via_master_info_t via;
  OK(eccdb_tech_via_master_count(db, &count));
  CHECK(count == 1);
  OK(eccdb_tech_via_master_at(db, 0, &via));
  CHECK(via.name.len == 3 && memcmp(via.name.data, "V12", 3) == 0 && !via.generated);
  CHECK(via.bounds.ll_x == -50 && via.bounds.ur_y == 50);
  CHECK(eccdb_tech_via_master_at(db, count, &via) == ECCDB_ERR_NOT_FOUND);
  OK(eccdb_lib_site_count(db, &count));
  CHECK(count == 1);
  OK(eccdb_lib_cell_master_count(db, &count));
  CHECK(count == 1);
  eccdb_cell_master_info_t cell;
  OK(eccdb_lib_cell_master_at(db, 0, &cell));
  CHECK(cell.id.raw == master.raw && cell.id.db_cookie == master.db_cookie && cell.width == 200 && cell.height == 400);
  CHECK(eccdb_lib_cell_master_at(db, count, &cell) == ECCDB_ERR_NOT_FOUND);
  CHECK(eccdb_lib_cell_master_by_name(db, STR("missing"), &cell) == ECCDB_ERR_NOT_FOUND);
  eccdb_master_term_info_t term;
  CHECK(eccdb_lib_master_term_at(db, master, 2, &term) == ECCDB_ERR_NOT_FOUND);
}

static void geometry(eccdb_db_t* db)
{
  eccdb_rect_t box = {0, 0, 2000, 2000};
  eccdb_instance_id_t viewport[4];
  uint32_t count;
  uint8_t truncated;
  OK(eccdb_query_instances_in_rect(db, box, 4, viewport, &count, &truncated));
  CHECK(count == 1 && !truncated);
  OK(eccdb_query_instances_in_rect(db, box, 0, NULL, &count, &truncated));
  CHECK(count == 0 && truncated);
  CHECK(eccdb_query_instances_in_rect(db, box, 1, NULL, &count, &truncated) == ECCDB_ERR_INVALID_ARGUMENT);
  CHECK(eccdb_query_instances_in_rect(db, box, 1, viewport, NULL, &truncated) == ECCDB_ERR_INVALID_ARGUMENT);
  CHECK(eccdb_query_instances_in_rect(db, box, 1, viewport, &count, NULL) == ECCDB_ERR_INVALID_ARGUMENT);
  CHECK(eccdb_query_instances_in_rect(db, (eccdb_rect_t){9, 0, 0, 3}, 1, viewport, &count, &truncated) == ECCDB_ERR_INVALID_ARGUMENT);
  OK(eccdb_query_instances_in_rect(db, (eccdb_rect_t){900, 900, 950, 950}, 1, viewport, &count, &truncated));
  CHECK(count == 0 && !truncated);
  OK(eccdb_row_count(db, &count));
  CHECK(count == 1);
  OK(eccdb_die_bounds(db, &box));
  CHECK(box.ll_x == 0 && box.ll_y == 0 && box.ur_x == 2000 && box.ur_y == 2000);
}

static void transaction_boundaries(eccdb_db_t* db, eccdb_instance_id_t instance)
{
  eccdb_edit_session_t *edit, *blocked;
  eccdb_tx_t *transaction, *nested;
  const uint64_t revision = eccdb_revision(db);
  OK(eccdb_edit_session_begin(db, revision, &edit));
  OK(eccdb_tx_begin(db, &transaction));
  CHECK(eccdb_tx_begin(db, &nested) == ECCDB_ERR_CONFLICT && nested == NULL);
  CHECK(eccdb_edit_session_begin(db, revision, &blocked) == ECCDB_ERR_CONFLICT && blocked == NULL);
  CHECK(eccdb_edit_move_instance(edit, instance, 1, 1) == ECCDB_ERR_CONFLICT);
  OK(eccdb_tx_commit(transaction));
  CHECK(eccdb_tx_rollback(transaction) == ECCDB_ERR_INVALID_DB_HANDLE);
  uint32_t count;
  const eccdb_delta_event_t* events;
  OK(eccdb_edit_session_commit(edit, &count, &events));
  CHECK(count == 0 && events == NULL && eccdb_revision(db) == revision);
  CHECK(eccdb_edit_session_abort(edit) == ECCDB_ERR_INVALID_DB_HANDLE);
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
  CHECK(eccdb_destroy_net(db, net) == ECCDB_ERR_NOT_FOUND);
  OK(eccdb_place_instance(db, temporary, (eccdb_point_t){600, 700}, ECCDB_ORIENT_E, ECCDB_PLACED));
  OK(eccdb_tx_commit(tx));
  OK(eccdb_get_instance(db, temporary, &instance));

  eccdb_edit_session_t* session;
  const uint64_t revision = eccdb_revision(db);
  CHECK(eccdb_edit_session_begin(db, revision - 1, &session) == ECCDB_ERR_CONFLICT);
  OK(eccdb_edit_session_begin(db, revision, &session));
  CHECK(eccdb_edit_move_instance(session, temporary, INT32_MAX, 0) == ECCDB_ERR_INVALID_ARGUMENT);
  CHECK(eccdb_edit_move_instance(session, temporary, 0, INT32_MAX) == ECCDB_ERR_INVALID_ARGUMENT);
  OK(eccdb_edit_move_instance(session, temporary, 15, -10));
  OK(eccdb_edit_move_instance(session, temporary, 5, -20));
  uint32_t count;
  const eccdb_delta_event_t* events;
  OK(eccdb_edit_session_commit(session, &count, &events));
  CHECK(count == 1 && events[0].instance.raw == temporary.raw && events[0].kind == ECCDB_DELTA_INSTANCE_MOVED);
  CHECK(events[0].before.x == 600 && events[0].before.y == 700 && events[0].after.x == 620 && events[0].after.y == 670);
  eccdb_delta_events_release(events);
  OK(eccdb_edit_session_begin(db, eccdb_revision(db), &session));
  OK(eccdb_place_instance(db, temporary, (eccdb_point_t){700, 800}, ECCDB_ORIENT_N, ECCDB_PLACED));
  CHECK(eccdb_edit_session_commit(session, &count, &events) == ECCDB_ERR_CONFLICT);
  CHECK(count == 0 && events == NULL);
  OK(eccdb_edit_session_abort(session));
  OK(eccdb_destroy_instance(db, temporary));
}

static void batch_validation(eccdb_db_t* db, eccdb_instance_id_t instance, eccdb_master_id_t master)
{
  eccdb_instance_id_t second;
  OK(eccdb_create_instance(db, STR("second"), master, &second));
  const uint64_t revision = eccdb_revision(db);
  const uint64_t ids[] = {instance.raw, second.raw};
  const int32_t horizontal[] = {500, 700}, vertical[] = {600, 800};
  uint8_t orientations[] = {ECCDB_ORIENT_E, UINT8_MAX};
  OK(eccdb_apply_placement_batch(db, 0, NULL, NULL, NULL, NULL));
  CHECK(eccdb_apply_placement_batch(db, 2, NULL, horizontal, vertical, NULL) == ECCDB_ERR_INVALID_ARGUMENT);
  CHECK(eccdb_apply_placement_batch(db, 2, ids, NULL, vertical, NULL) == ECCDB_ERR_INVALID_ARGUMENT);
  CHECK(eccdb_apply_placement_batch(db, 2, ids, horizontal, NULL, NULL) == ECCDB_ERR_INVALID_ARGUMENT);
  CHECK(eccdb_apply_placement_batch(db, 2, ids, horizontal, vertical, orientations) == ECCDB_ERR_INVALID_ARGUMENT);
  CHECK(eccdb_revision(db) == revision);
  eccdb_instance_info_t info;
  OK(eccdb_get_instance(db, instance, &info));
  CHECK(info.origin.x == 200 && info.origin.y == 200 && info.orient == ECCDB_ORIENT_N);
  orientations[1] = ECCDB_ORIENT_FW;
  OK(eccdb_apply_placement_batch(db, 2, ids, horizontal, vertical, orientations));
  CHECK(eccdb_revision(db) == revision + 1);
  OK(eccdb_get_instance(db, second, &info));
  CHECK(info.origin.x == 700 && info.origin.y == 800 && info.orient == ECCDB_ORIENT_FW);
  eccdb_placement_batch_t* batch;
  eccdb_placement_arrays_view_t data;
  OK(eccdb_export_placement_batch(db, &batch, &data));
  CHECK(data.count == 2 && data.width[0] == 400 && data.height[0] == 200 && data.width[1] == 400 && data.height[1] == 200);
  eccdb_placement_batch_release(batch);
  OK(eccdb_place_instance(db, instance, (eccdb_point_t){200, 200}, ECCDB_ORIENT_N, ECCDB_PLACED));
  OK(eccdb_destroy_instance(db, second));
  CHECK(eccdb_apply_placement_batch(db, 2, ids, horizontal, vertical, orientations) == ECCDB_ERR_NOT_FOUND);
  OK(eccdb_get_instance(db, instance, &info));
  CHECK(info.origin.x == 200 && info.origin.y == 200);
}

static void oversized_placement_columns(void)
{
  const char* const libraries[] = {"oversized.lef"};
  write_text(libraries[0], "VERSION 5.8 ;\nUNITS\n DATABASE MICRONS 1000 ;\nEND UNITS\n"
                           "LAYER M1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.2 ; WIDTH 0.1 ; END M1\n"
                           "MACRO WIDE CLASS CORE ; SIZE 2200000 BY 1 ; END WIDE\n"
                           "MACRO TALL CLASS CORE ; SIZE 1 BY 2200000 ; END TALL\nEND LIBRARY\n");
  write_text("oversized.v", "module wide; WIDE cell0(); endmodule\nmodule tall; TALL cell1(); endmodule\n");
  const char* const tops[] = {"wide", "tall"};
  for (size_t index = 0; index < 2; ++index) {
    eccdb_db_t* db;
    OK(eccdb_open_lef_verilog(1, libraries, "oversized.v", tops[index], &db));
    eccdb_placement_batch_t* batch;
    eccdb_placement_arrays_view_t data;
    CHECK(eccdb_export_placement_batch(db, &batch, &data) == ECCDB_ERR_INTERNAL);
    CHECK(batch == NULL && data.count == 0 && data.instance_ids == NULL);
    CHECK(strstr(eccdb_last_error_message(), "master size") != NULL);
    OK(eccdb_close(db));
  }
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
  struct ArrowArray empty_array = {0};
  struct ArrowSchema empty_schema = {0};
  CHECK(eccdb_placement_batch_arrow(NULL, &array, &schema) == ECCDB_ERR_INVALID_ARGUMENT);
  OK(eccdb_placement_batch_arrow(batch, &array, &schema));
  CHECK(eccdb_placement_batch_arrow(batch, &array, &empty_schema) == ECCDB_ERR_INVALID_ARGUMENT);
  CHECK(eccdb_placement_batch_arrow(batch, &empty_array, &schema) == ECCDB_ERR_INVALID_ARGUMENT);
  CHECK(empty_array.release == NULL && empty_schema.release == NULL);
  CHECK(array.n_children == 7 && array.children[1]->buffers[1] == data.x);
  eccdb_placement_batch_release(batch);
  CHECK(((const int32_t*) array.children[1]->buffers[1])[0] == 200);
  array.release(&array);
  schema.release(&schema);

  eccdb_instance_view_batch_t* instances;
  eccdb_instance_view_t view;
  OK(eccdb_export_instance_view_batch(db, &instances, &view));
  CHECK(view.placement.count == 1 && view.name_offsets[1] == 2 && memcmp(view.names, "u0", 2) == 0);
  OK(eccdb_instance_view_batch_arrow(instances, &array, &schema));
  CHECK(array.n_children == 9 && schema.n_children == 9 && array.children[8]->n_buffers == 3);
  CHECK(strcmp(schema.children[8]->name, "name") == 0 && strcmp(schema.children[8]->format, "z") == 0);
  CHECK(array.children[7]->buffers[1] == view.master_ids && array.children[8]->buffers[1] == view.name_offsets);
  CHECK(array.children[8]->buffers[2] == view.names);
  eccdb_instance_view_batch_release(instances);
  schema.release(&schema);
  CHECK(((const int32_t*) array.children[8]->buffers[1])[1] == 2);
  CHECK(memcmp(array.children[8]->buffers[2], "u0", 2) == 0);
  array.release(&array);
  CHECK(array.release == NULL && schema.release == NULL);
}

static void packs(eccdb_db_t* db)
{
  const int32_t nets[] = {-1};
  const eccdb_drc_violation_t violation = {{1, 2, 3, 4}, STR("spacing"), STR("M1"), nets, 1, 42, 1};
  eccdb_drc_violation_t row;
  const uint64_t revision = eccdb_revision(db);
  CHECK(eccdb_drc_pack_get(db, 0, &row) == ECCDB_ERR_NOT_FOUND);
  CHECK(eccdb_drc_pack_add_violation(db, NULL) == ECCDB_ERR_INVALID_ARGUMENT);
  row = violation;
  row.net_indices = NULL;
  CHECK(eccdb_drc_pack_add_violation(db, &row) == ECCDB_ERR_INVALID_ARGUMENT);
  row.net_count = 0;
  row.is_routing = 2;
  CHECK(eccdb_drc_pack_add_violation(db, &row) == ECCDB_ERR_INVALID_ARGUMENT);
  CHECK(eccdb_revision(db) == revision);
  row.is_routing = 0;
  OK(eccdb_drc_pack_add_violation(db, &violation));
  OK(eccdb_drc_pack_add_violation(db, &row));
  OK(eccdb_drc_pack_get(db, 1, &row));
  CHECK(row.net_count == 0 && !row.is_routing && row.required_size == 42);
  OK(eccdb_drc_pack_get(db, 0, &row));
  CHECK(row.bounds.ur_y == 4 && row.type.len == 7 && row.net_indices[0] == -1 && row.required_size == 42);
  uint32_t count;
  OK(eccdb_drc_pack_count(db, &count));
  CHECK(count == 2);

  eccdb_clock_tree_summary_t clocks;
  OK(eccdb_clock_tree_pack_summary(db, &clocks));
  CHECK(clocks.clock_count == 0 && clocks.node_count == 0 && clocks.edge_count == 0 && clocks.timing_count == 0);
  OK(eccdb_clock_tree_pack_clocks(db, 0, 0, NULL));
  OK(eccdb_clock_tree_pack_roots(db, 0, 0, NULL));
  CHECK(eccdb_clock_tree_pack_roots(db, 0, 1, NULL) == ECCDB_ERR_INVALID_ARGUMENT);
  CHECK(eccdb_clock_tree_pack_roots(db, 0, 1, &count) == ECCDB_ERR_NOT_FOUND);
  CHECK(eccdb_clock_tree_pack_roots(db, UINT64_MAX, 0, NULL) == ECCDB_ERR_NOT_FOUND);
  OK(eccdb_clock_tree_pack_nodes(db, 0, 0, NULL));
  OK(eccdb_clock_tree_pack_edges(db, 0, 0, NULL));
  OK(eccdb_clock_tree_pack_timings(db, 0, 0, NULL));
  OK(eccdb_clock_tree_pack_clear(db));
}

static void binary_round_trip(eccdb_db_t* db)
{
  eccdb_net_id_t special;
  OK(eccdb_create_net(db, STR("rail"), 1, &special));
  OK(eccdb_write_binary_v3(db, bundle, ECCDB_DOMAIN_BUNDLE, ECCDB_CODEC_NONE));
  OK(eccdb_write_binary_v3(db, "tech.v3", ECCDB_DOMAIN_TECH, ECCDB_CODEC_ZLIB));
  OK(eccdb_write_binary_v3(db, "lib.v3", ECCDB_DOMAIN_LIBRARY, ECCDB_CODEC_NONE));
  OK(eccdb_write_binary_v3(db, "design.v3", ECCDB_DOMAIN_DESIGN, ECCDB_CODEC_NONE));
  for (eccdb_load_mask_t mask = ECCDB_LOAD_GLOBAL_ONLY; mask <= ECCDB_LOAD_FULL; ++mask) {
    eccdb_db_t* opened;
    eccdb_design_info_t info;
    eccdb_instance_id_t id;
    uint32_t count;
    if (mask == ECCDB_LOAD_VIEWER_FIRST_FRAME) {
      CHECK(eccdb_open_binary_v3(bundle, mask, NULL, NULL, &opened) != ECCDB_OK);
      continue;
    }
    OK(eccdb_open_binary_v3(bundle, mask, NULL, NULL, &opened));
    OK(eccdb_design_info(opened, &info));
    CHECK(info.dbu_per_micron == 1000 && info.name.len == 8 && memcmp(info.name.data, "consumer", 8) == 0);
    eccdb_rect_t bounds;
    OK(eccdb_die_bounds(opened, &bounds));
    CHECK(bounds.ur_x == 2000 && bounds.ur_y == 2000);
    if (mask != ECCDB_LOAD_FULL) {
      OK(eccdb_core_bounds(opened, &bounds));
      CHECK(bounds.ll_x == 0 && bounds.ur_x == 2000 && bounds.ur_y == 400);
    }
    uint64_t wires;
    OK(eccdb_wire_count(opened, &wires));
    CHECK(wires > 0 && wires == info.wire_count);
    OK(eccdb_net_count(opened, &count));
    CHECK(count == 2 && count == info.net_count);
    OK(eccdb_instance_count(opened, &count));
    CHECK(count == 1);
    if (mask == ECCDB_LOAD_NETLIST_ONLY) {
      eccdb_net_id_t net;
      OK(eccdb_find_net(opened, STR("n0"), &net));
      OK(eccdb_find_net(opened, STR("rail"), &net));
      CHECK(eccdb_find_net(opened, STR("missing"), &net) == ECCDB_ERR_NOT_FOUND);
      CHECK(eccdb_find_instance(opened, STR("missing"), &id) == ECCDB_ERR_NOT_FOUND);
      OK(eccdb_block_term_count(opened, &count));
      CHECK(count == 0);
    }
    OK(eccdb_find_instance(opened, STR("u0"), &id));
    eccdb_instance_info_t instance;
    OK(eccdb_get_instance(opened, id, &instance));
    CHECK(instance.origin.x == 390);
    OK(eccdb_drc_pack_count(opened, &count));
    CHECK(count == 2);
    eccdb_drc_violation_t restored;
    OK(eccdb_drc_pack_get(opened, 0, &restored));
    CHECK(restored.net_count == 1 && restored.net_indices[0] == -1 && restored.required_size == 42);
    OK(eccdb_close(opened));
  }
  eccdb_db_t* design;
  CHECK(eccdb_open_binary_v3("lib.v3", ECCDB_LOAD_FULL, NULL, NULL, &design) == ECCDB_ERR_INVALID_ARGUMENT);
  CHECK(eccdb_open_binary_v3("design.v3", ECCDB_LOAD_FULL, "tech.v3", NULL, &design) == ECCDB_ERR_INVALID_ARGUMENT);
  OK(eccdb_open_binary_v3("lib.v3", ECCDB_LOAD_GLOBAL_ONLY, "tech.v3", NULL, &design));
  uint32_t masters;
  OK(eccdb_lib_cell_master_count(design, &masters));
  CHECK(masters == 1);
  OK(eccdb_close(design));
  OK(eccdb_open_binary_v3("design.v3", ECCDB_LOAD_FULL, "tech.v3", "lib.v3", &design));
  OK(eccdb_close(design));
  OK(eccdb_destroy_net(db, special));
}

static void close_with_live_handles(eccdb_db_t* db)
{
  eccdb_instance_id_t instance;
  OK(eccdb_find_instance(db, STR("u0"), &instance));
  eccdb_edit_session_t* session;
  OK(eccdb_edit_session_begin(db, eccdb_revision(db), &session));
  OK(eccdb_edit_move_instance(session, instance, 10, 20));
  uint32_t count;
  const eccdb_delta_event_t* events;
  OK(eccdb_edit_session_commit(session, &count, &events));
  CHECK(count == 1);
  eccdb_instance_view_batch_t* batch;
  eccdb_instance_view_t view;
  OK(eccdb_export_instance_view_batch(db, &batch, &view));
  OK(eccdb_edit_session_begin(db, eccdb_revision(db), &session));
  eccdb_tx_t* transaction;
  OK(eccdb_tx_begin(db, &transaction));
  OK(eccdb_close(db));
  CHECK(eccdb_revision(db) == 0 && eccdb_last_error_message()[0] != '\0');
  CHECK(eccdb_tx_commit(transaction) == ECCDB_ERR_INVALID_DB_HANDLE);
  CHECK(eccdb_edit_session_abort(session) == ECCDB_ERR_INVALID_DB_HANDLE);
  CHECK(events[0].instance.raw == instance.raw && events[0].after.x == events[0].before.x + 10);
  CHECK(view.placement.count == 1 && view.placement.x[0] == events[0].after.x);
  CHECK(view.name_offsets[1] == 2 && memcmp(view.names, "u0", 2) == 0);
  eccdb_delta_events_release(events);
  eccdb_instance_view_batch_release(batch);
}

int main(void)
{
  fixture();
  oversized_placement_columns();
  CHECK(eccdb_abi_version() == ((ECCDB_C_ABI_MAJOR << 16) | ECCDB_C_ABI_MINOR));
  eccdb_db_t *db, *other, *logical;
  OK(eccdb_open_lef_def(1, lef, def, &db));
  OK(eccdb_open_lef_verilog(1, lef, verilog, "consumer", &logical));
  eccdb_rect_t bounds;
  CHECK(eccdb_die_bounds(logical, &bounds) == ECCDB_ERR_NOT_FOUND);
  CHECK(eccdb_core_bounds(logical, &bounds) == ECCDB_ERR_NOT_FOUND);
  OK(eccdb_write_binary_v3(logical, "logical.v3", ECCDB_DOMAIN_BUNDLE, ECCDB_CODEC_NONE));
  close_with_live_handles(logical);
  OK(eccdb_open_binary_v3("logical.v3", ECCDB_LOAD_GLOBAL_ONLY, NULL, NULL, &logical));
  CHECK(eccdb_die_bounds(logical, &bounds) == ECCDB_ERR_NOT_FOUND);
  CHECK(eccdb_core_bounds(logical, &bounds) == ECCDB_ERR_NOT_FOUND);
  OK(eccdb_close(logical));
  OK(eccdb_create_empty(&other));

  uint32_t count;
  eccdb_tech_layer_info_t layer, first;
  OK(eccdb_tech_layer_count(db, &count));
  CHECK(count == 5);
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
  OK(eccdb_compact_via_count(db, &segments));
  CHECK(segments == 1);
  OK(eccdb_compact_patch_count(db, &segments));
  CHECK(segments == 1);

  eccdb_instance_id_t instance;
  eccdb_instance_info_t info;
  OK(eccdb_find_instance(db, STR("u0"), &instance));
  CHECK(eccdb_get_instance(other, instance, &info) == ECCDB_ERR_INVALID_DB_HANDLE);
  invalid_inputs(db, instance, master.id);
  library_queries(db, master.id);
  geometry(db);
  transaction_boundaries(db, instance);
  edit(db, master.id, instance);
  batch_validation(db, instance, master.id);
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
  eccdb_db_t* restored;
  OK(eccdb_open_lef_def(1, lef, "output.def", &restored));
  eccdb_instance_id_t reopened;
  OK(eccdb_find_instance(restored, STR("u0"), &reopened));
  OK(eccdb_get_instance(restored, reopened, &info));
  CHECK(info.origin.x == 390 && info.origin.y == 500 && reopened.db_cookie != instance.db_cookie);
  OK(eccdb_compact_patch_count(restored, &segments));
  CHECK(segments == 1);
  OK(eccdb_close(restored));
  OK(eccdb_open_lef_verilog(1, lef, "output.v", NULL, &restored));
  OK(eccdb_net_count(restored, &count));
  CHECK(count == 1);
  OK(eccdb_find_instance(restored, STR("u0"), &reopened));
  OK(eccdb_close(restored));
  OK(eccdb_close(db));
  CHECK(eccdb_instance_count(db, &count) == ECCDB_ERR_INVALID_DB_HANDLE);
  CHECK(eccdb_close(db) == ECCDB_ERR_INVALID_DB_HANDLE);
  OK(eccdb_close(other));
  return EXIT_SUCCESS;
}
