#include <zlib.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "ClockTreeCollector.h"
#include "GeometryBuilder.h"
#include "GeometryEditApplier.h"
#include "GeometryEditJson.h"
#include "GeometryEditSession.h"
#include "GeometryNameQuery.h"
#include "GeometrySink.h"
#include "GeometrySnapshotExporter.h"
#include "GeometrySnapshotReader.h"
#include "GeometrySnapshotSchema.h"
#include "GeometrySnapshotV2.h"
#include "GeometrySnapshotWorkflow.h"
#include "GeometrySnapshotWriter.h"
#include "GeometryStore.h"
#include "GeometryThumbnail.h"
#include "GeometryTransform.h"
#include "IdbCellMaster.h"
#include "IdbDesign.h"
#include "IdbInstance.h"
#include "IdbLayer.h"
#include "IdbObs.h"
#include "IdbThumbnail.h"
#include "IdbViaMaster.h"
#include "IdbVias.h"
#include "StoreGeometrySink.h"
#include "json.hpp"

namespace {

using namespace ecc::geometry;

GeometryFileHeader read_header(const std::filesystem::path& path)
{
  std::ifstream file(path, std::ios::binary);
  GeometryFileHeader header;
  file.read(reinterpret_cast<char*>(&header), sizeof(header));
  return header;
}

std::string local_name_by_id(const GeometryStore& store, NameId name_id)
{
  if (name_id == 0 || name_id > store.name_records().size()) {
    return {};
  }

  const GeometryNameRecord& record = store.name_records()[name_id - 1];
  const size_t begin = static_cast<size_t>(record.name_offset);
  const size_t end = begin + static_cast<size_t>(record.name_size);
  if (end > store.name_payloads().size()) {
    return {};
  }

  const auto* begin_ptr = reinterpret_cast<const char*>(store.name_payloads().data() + begin);
  return std::string(begin_ptr, record.name_size);
}

std::string read_text_file(const std::filesystem::path& path)
{
  std::ifstream file(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

std::string manifest_value(const std::filesystem::path& path, const std::string& key)
{
  std::ifstream file(path);
  std::string line;
  const std::string prefix = key + "=";
  while (std::getline(file, line)) {
    if (line.rfind(prefix, 0) == 0) {
      return line.substr(prefix.size());
    }
  }
  return {};
}

void test_geometry_edit_json_parses_resize_rect_op()
{
  const GeometryEditCommand command = parse_geometry_edit_command_json(R"json({
    "command_id": 17,
    "shape_id": 42,
    "expected_version": 3,
    "op": "resize_rect",
    "requested_bbox": {
      "lx": 44,
      "ly": 22,
      "hx": 12,
      "hy": 66
    }
  })json");

  assert(command.command_id == 17);
  assert(command.shape_id == 42);
  assert(command.expected_version == 3);
  assert(command.op == GeometryEditOp::kResizeRect);
  assert(command.requested_bbox.lx == 12);
  assert(command.requested_bbox.ly == 22);
  assert(command.requested_bbox.hx == 44);
  assert(command.requested_bbox.hy == 66);
}

void test_geometry_builder_uses_unique_geometry_layer_ids_for_mixed_idb_layers()
{
  idb::IdbLayout layout;
  idb::IdbLayers* layers = layout.get_layers();
  assert(layers != nullptr);

  idb::IdbLayer* m1 = layers->set_layer("M1", "ROUTING");
  idb::IdbLayer* via1 = layers->set_layer("VIA1", "CUT");
  idb::IdbLayer* m2 = layers->set_layer("M2", "ROUTING");
  assert(m1 != nullptr);
  assert(via1 != nullptr);
  assert(m2 != nullptr);

  GeometryBuilder builder;
  const std::vector<GeometryLayerMetadata> metadata = builder.collect_layer_metadata(layout);

  assert(metadata.size() == 3);
  assert(metadata[0].name == "M1");
  assert(metadata[0].layer_id == 1);
  assert(metadata[1].name == "VIA1");
  assert(metadata[1].layer_id == 2);
  assert(metadata[2].name == "M2");
  assert(metadata[2].layer_id == 3);
}

void test_geometry_snapshot_workflow_skips_rebuild_for_restored_apply_edit_snapshot()
{
  const GeometrySnapshotPreparation apply_edit_with_snapshot
      = plan_geometry_snapshot_preparation(GeometrySnapshotRunMode::kApplyEdit, true, true);
  assert(apply_edit_with_snapshot.ok);
  assert(!apply_edit_with_snapshot.rebuild_from_design);

  const GeometrySnapshotPreparation apply_edit_without_snapshot
      = plan_geometry_snapshot_preparation(GeometrySnapshotRunMode::kApplyEdit, false, false);
  assert(!apply_edit_without_snapshot.ok);
  assert(!apply_edit_without_snapshot.rebuild_from_design);

  const GeometrySnapshotPreparation snapshot_with_snapshot
      = plan_geometry_snapshot_preparation(GeometrySnapshotRunMode::kSnapshot, true, true);
  assert(snapshot_with_snapshot.ok);
  assert(snapshot_with_snapshot.rebuild_from_design);
}

ShapeId find_shape_by_owner_path(const GeometryStore& store, OwnerType type, OwnerId owner_id, uint32_t path0, uint32_t path1)
{
  for (const ShapeId shape_id : store.query_owner(type, owner_id)) {
    const OwnerRef owner = store.owner_of(shape_id);
    if (owner.path0 == path0 && owner.path1 == path1) {
      return shape_id;
    }
  }

  return 0;
}

ShapeId find_shape_by_owner_path(const GeometryStore& store, OwnerType type, OwnerId owner_id, uint32_t path0, uint32_t path1,
                                 uint32_t path2, uint32_t path3)
{
  for (const ShapeId shape_id : store.query_owner(type, owner_id)) {
    const OwnerRef owner = store.owner_of(shape_id);
    if (owner.path0 == path0 && owner.path1 == path1 && owner.path2 == path2 && owner.path3 == path3) {
      return shape_id;
    }
  }

  return 0;
}

void test_geometry_edit_applier_moves_instance_bbox_back_to_idb()
{
  idb::IdbCellMaster master;
  master.set_name("unit_master");
  master.set_width(100);
  master.set_height(40);

  idb::IdbInstance instance;
  instance.set_id(42);
  instance.set_name("u0");
  instance.set_cell_master(&master);
  instance.set_coodinate(10, 20);

  GeometryStore store;
  OwnerRef owner;
  owner.type = OwnerType::kInstanceBBox;
  owner.owner_id = instance.get_id();
  const ShapeId shape_id = store.add_rect(0, Rect32{10, 20, 110, 60}, owner);

  GeometryEditCommand command;
  command.command_id = 700;
  command.shape_id = shape_id;
  command.expected_version = 1;
  command.op = GeometryEditOp::kMoveShape;
  command.requested_bbox = Rect32{30, 50, 130, 90};

  GeometryEditApplier applier;
  const GeometryEditResult result = applier.apply_instance_bbox_edit(command, instance, store);

  assert(result.command_id == 700);
  assert(result.shape_id == shape_id);
  assert(result.status == GeometryEditStatus::kAccepted);
  assert(result.new_version == 2);
  assert(result.committed_bbox.lx == 30);
  assert(result.committed_bbox.hy == 90);

  assert(instance.get_coordinate()->get_x() == 30);
  assert(instance.get_coordinate()->get_y() == 50);
  assert(instance.get_bounding_box()->get_low_x() == 30);
  assert(instance.get_bounding_box()->get_high_y() == 90);

  const ShapeRecord* record = store.find_shape(shape_id);
  assert(record != nullptr);
  assert(record->version == 2);
  assert(record->bbox.lx == 30);
  assert(record->bbox.hy == 90);
}

void test_geometry_edit_applier_moves_instance_pin_ports_with_instance_bbox()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M1");
  routing_layer.set_id(11);
  routing_layer.set_order(1);

  idb::IdbCellMaster master;
  master.set_name("pin_edit_master");
  master.set_width(40);
  master.set_height(20);
  idb::IdbTerm* term = master.add_term();
  term->set_name("A");
  idb::IdbPort* port = term->add_port();
  idb::IdbLayerShape* layer_shape = port->add_layer_shape();
  layer_shape->set_layer(&routing_layer);
  layer_shape->add_rect(1, 2, 9, 12);

  idb::IdbInstance* instance = design.get_instance_list()->add_instance("u_edit_pin");
  instance->set_id(95);
  instance->set_cell_master(&master);
  instance->set_coodinate(100, 200);
  instance->set_status_placed();

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const std::vector<ShapeId> inst_shapes = store.query_owner(OwnerType::kInstanceBBox, 95);
  const std::vector<ShapeId> pin_shapes = store.query_owner(OwnerType::kInstancePinPortShape, 0);
  assert(inst_shapes.size() == 1);
  assert(pin_shapes.size() == 1);
  assert(store.find_shape(pin_shapes[0])->bbox.lx == 101);
  assert(store.find_shape(pin_shapes[0])->bbox.hy == 212);

  store.clear_delta_events();

  GeometryEditCommand command;
  command.command_id = 713;
  command.shape_id = inst_shapes[0];
  command.expected_version = 1;
  command.op = GeometryEditOp::kMoveShape;
  command.requested_bbox = Rect32{300, 400, 340, 420};

  GeometryEditApplier applier;
  const GeometryEditResult result = applier.apply_instance_bbox_edit(command, *instance, store);

  assert(result.status == GeometryEditStatus::kAccepted);
  assert(result.new_version == 2);
  assert(store.find_shape(inst_shapes[0])->bbox.lx == 300);
  assert(store.find_shape(inst_shapes[0])->bbox.hy == 420);
  assert(store.find_shape(pin_shapes[0])->version == 2);
  assert(store.find_shape(pin_shapes[0])->bbox.lx == 301);
  assert(store.find_shape(pin_shapes[0])->bbox.ly == 402);
  assert(store.find_shape(pin_shapes[0])->bbox.hx == 309);
  assert(store.find_shape(pin_shapes[0])->bbox.hy == 412);
  assert(store.delta_events().size() == 2);
  assert(store.delta_events()[0].command_id == 713);
  assert(store.delta_events()[1].command_id == 713);
}

void test_geometry_edit_applier_resolves_instance_from_design_owner_id()
{
  idb::IdbCellMaster master;
  master.set_name("unit_master");
  master.set_width(20);
  master.set_height(10);

  idb::IdbDesign design;
  idb::IdbInstance* instance = design.get_instance_list()->add_instance("u_design");
  instance->set_id(77);
  instance->set_cell_master(&master);
  instance->set_coodinate(5, 6);

  GeometryStore store;
  OwnerRef owner;
  owner.type = OwnerType::kInstanceBBox;
  owner.owner_id = 77;
  const ShapeId shape_id = store.add_rect(0, Rect32{5, 6, 25, 16}, owner);

  GeometryEditCommand command;
  command.command_id = 701;
  command.shape_id = shape_id;
  command.expected_version = 1;
  command.op = GeometryEditOp::kMoveShape;
  command.requested_bbox = Rect32{100, 200, 120, 210};

  GeometryEditApplier applier;
  const GeometryEditResult result = applier.apply_instance_bbox_edit(command, design, store);

  assert(result.status == GeometryEditStatus::kAccepted);
  assert(result.new_version == 2);
  assert(instance->get_coordinate()->get_x() == 100);
  assert(instance->get_coordinate()->get_y() == 200);
  assert(instance->get_bounding_box()->get_high_x() == 120);
  assert(instance->get_bounding_box()->get_high_y() == 210);
  assert(store.find_shape(shape_id)->bbox.lx == 100);
}

void test_geometry_edit_applier_reports_adjusted_instance_bbox_when_master_size_is_preserved()
{
  idb::IdbCellMaster master;
  master.set_name("unit_master");
  master.set_width(100);
  master.set_height(40);

  idb::IdbInstance instance;
  instance.set_id(43);
  instance.set_name("u_adjust");
  instance.set_cell_master(&master);
  instance.set_coodinate(10, 20);

  GeometryStore store;
  OwnerRef owner;
  owner.type = OwnerType::kInstanceBBox;
  owner.owner_id = instance.get_id();
  const ShapeId shape_id = store.add_rect(0, Rect32{10, 20, 110, 60}, owner);

  GeometryEditCommand command;
  command.command_id = 702;
  command.shape_id = shape_id;
  command.expected_version = 1;
  command.op = GeometryEditOp::kMoveShape;
  command.requested_bbox = Rect32{30, 50, 999, 999};

  GeometryEditApplier applier;
  const GeometryEditResult result = applier.apply_instance_bbox_edit(command, instance, store);

  assert(result.status == GeometryEditStatus::kAdjustedAccepted);
  assert(result.new_version == 2);
  assert(result.committed_bbox.lx == 30);
  assert(result.committed_bbox.ly == 50);
  assert(result.committed_bbox.hx == 130);
  assert(result.committed_bbox.hy == 90);
  assert(instance.get_bounding_box()->get_high_x() == 130);
  assert(store.find_shape(shape_id)->bbox.hy == 90);
}

void test_geometry_edit_applier_reports_conflict_when_shape_version_changed()
{
  idb::IdbCellMaster master;
  master.set_width(20);
  master.set_height(10);

  idb::IdbInstance instance;
  instance.set_id(44);
  instance.set_cell_master(&master);
  instance.set_coodinate(5, 6);

  GeometryStore store;
  OwnerRef owner;
  owner.type = OwnerType::kInstanceBBox;
  owner.owner_id = 44;
  const ShapeId shape_id = store.add_rect(0, Rect32{5, 6, 25, 16}, owner);
  assert(store.update_rect(shape_id, Rect32{7, 8, 27, 18}));

  GeometryEditCommand command;
  command.command_id = 703;
  command.shape_id = shape_id;
  command.expected_version = 1;
  command.op = GeometryEditOp::kMoveShape;
  command.requested_bbox = Rect32{100, 200, 120, 210};

  GeometryEditApplier applier;
  const GeometryEditResult result = applier.apply_instance_bbox_edit(command, instance, store);

  assert(result.status == GeometryEditStatus::kConflict);
  assert(geometry_edit_diagnostic(result) == GeometryEditDiagnostic::kVersionConflict);
  assert(result.new_version == 2);
  assert(result.committed_bbox.lx == 7);
  assert(result.committed_bbox.hy == 18);
}

void test_geometry_edit_applier_reports_diagnostic_for_missing_shape()
{
  idb::IdbDesign design;
  GeometryStore store;

  GeometryEditCommand command;
  command.command_id = 704;
  command.shape_id = 999;
  command.expected_version = 1;
  command.op = GeometryEditOp::kMoveShape;
  command.requested_bbox = Rect32{1, 2, 3, 4};

  GeometryEditApplier applier;
  const GeometryEditResult result = applier.apply_edit(command, design, store);

  assert(result.status == GeometryEditStatus::kRejected);
  assert(geometry_edit_diagnostic(result) == GeometryEditDiagnostic::kShapeUnavailable);
}

void test_geometry_edit_applier_reports_diagnostic_for_unsupported_instance_resize()
{
  idb::IdbCellMaster master;
  master.set_width(20);
  master.set_height(10);

  idb::IdbInstance instance;
  instance.set_id(45);
  instance.set_cell_master(&master);
  instance.set_coodinate(5, 6);

  GeometryStore store;
  OwnerRef owner;
  owner.type = OwnerType::kInstanceBBox;
  owner.owner_id = 45;
  const ShapeId shape_id = store.add_rect(0, Rect32{5, 6, 25, 16}, owner);

  GeometryEditCommand command;
  command.command_id = 705;
  command.shape_id = shape_id;
  command.expected_version = 1;
  command.op = GeometryEditOp::kResizeRect;
  command.requested_bbox = Rect32{0, 0, 40, 40};

  GeometryEditApplier applier;
  const GeometryEditResult result = applier.apply_instance_bbox_edit(command, instance, store);

  assert(result.status == GeometryEditStatus::kRejected);
  assert(geometry_edit_diagnostic(result) == GeometryEditDiagnostic::kInstanceOwnerMismatch);
  assert(result.new_version == 1);
  assert(result.committed_bbox.lx == 5);
}

void test_geometry_edit_applier_rejects_locked_instance_placement_status()
{
  idb::IdbCellMaster master;
  master.set_width(20);
  master.set_height(10);

  for (const bool cover_status : {false, true}) {
    idb::IdbInstance instance;
    instance.set_id(46 + static_cast<int>(cover_status));
    instance.set_cell_master(&master);
    instance.set_coodinate(5, 6);
    if (cover_status) {
      instance.set_status_coverd();
    } else {
      instance.set_status_fixed();
    }

    GeometryStore store;
    OwnerRef owner;
    owner.type = OwnerType::kInstanceBBox;
    owner.owner_id = instance.get_id();
    const ShapeId shape_id = store.add_rect(0, Rect32{5, 6, 25, 16}, owner);

    GeometryEditCommand command;
    command.command_id = 715 + static_cast<uint64_t>(cover_status);
    command.shape_id = shape_id;
    command.expected_version = 1;
    command.op = GeometryEditOp::kMoveShape;
    command.requested_bbox = Rect32{50, 60, 70, 80};

    GeometryEditApplier applier;
    const GeometryEditResult result = applier.apply_instance_bbox_edit(command, instance, store);

    assert(result.status == GeometryEditStatus::kRejected);
    assert(geometry_edit_diagnostic(result) == GeometryEditDiagnostic::kInstancePlacementLocked);
    assert(result.new_version == 1);
    assert(result.committed_bbox.lx == 5);
    assert(instance.get_coordinate()->get_x() == 5);
    assert(instance.get_coordinate()->get_y() == 6);
    assert(store.find_shape(shape_id)->version == 1);
    assert(store.find_shape(shape_id)->bbox.lx == 5);
  }
}

void test_geometry_edit_applier_validates_instance_move_layout_bounds()
{
  idb::IdbLayout layout;
  layout.initDie(0, 0, 200, 200);
  idb::IdbSite* site = layout.get_sites()->add_site_list("core_site");
  site->set_type_core();
  site->set_width(10);
  site->set_height(20);
  layout.get_sites()->set_core_site(site);
  layout.createRow("row0", "core_site", 10, 20, idb::IdbOrient::kN_R0, 10, 1, 10, 20);

  idb::IdbDesign design(&layout);

  idb::IdbCellMaster core_master;
  core_master.set_type(idb::CellMasterType::kCore);
  core_master.set_width(20);
  core_master.set_height(10);

  idb::IdbInstance* core_instance = design.get_instance_list()->add_instance("u_core_bounds");
  core_instance->set_id(48);
  core_instance->set_cell_master(&core_master);
  core_instance->set_coodinate(20, 25);
  core_instance->set_status_placed();

  GeometryStore store;
  OwnerRef core_owner;
  core_owner.type = OwnerType::kInstanceBBox;
  core_owner.owner_id = core_instance->get_id();
  const ShapeId core_shape_id = store.add_rect(0, Rect32{20, 25, 40, 35}, core_owner);

  GeometryEditCommand reject_command;
  reject_command.command_id = 717;
  reject_command.shape_id = core_shape_id;
  reject_command.expected_version = 1;
  reject_command.op = GeometryEditOp::kMoveShape;
  reject_command.requested_bbox = Rect32{95, 25, 999, 999};

  GeometryEditApplier applier;
  const GeometryEditResult reject_result = applier.apply_instance_bbox_edit(reject_command, design, store);

  assert(reject_result.status == GeometryEditStatus::kRejected);
  assert(geometry_edit_diagnostic(reject_result) == GeometryEditDiagnostic::kInstanceMoveOutsideLayoutBounds);
  assert(reject_result.new_version == 1);
  assert(reject_result.committed_bbox.lx == 20);
  assert(core_instance->get_coordinate()->get_x() == 20);
  assert(core_instance->get_coordinate()->get_y() == 25);
  assert(store.find_shape(core_shape_id)->version == 1);
  assert(store.find_shape(core_shape_id)->bbox.lx == 20);

  idb::IdbCellMaster pad_master;
  pad_master.set_type(idb::CellMasterType::kPad);
  pad_master.set_width(20);
  pad_master.set_height(10);

  idb::IdbInstance* pad_instance = design.get_instance_list()->add_instance("u_pad_bounds");
  pad_instance->set_id(49);
  pad_instance->set_cell_master(&pad_master);
  pad_instance->set_coodinate(20, 25);
  pad_instance->set_status_placed();

  OwnerRef pad_owner;
  pad_owner.type = OwnerType::kInstanceBBox;
  pad_owner.owner_id = pad_instance->get_id();
  const ShapeId pad_shape_id = store.add_rect(0, Rect32{20, 25, 40, 35}, pad_owner);

  GeometryEditCommand accept_command;
  accept_command.command_id = 718;
  accept_command.shape_id = pad_shape_id;
  accept_command.expected_version = 1;
  accept_command.op = GeometryEditOp::kMoveShape;
  accept_command.requested_bbox = Rect32{150, 150, 999, 999};

  const GeometryEditResult accept_result = applier.apply_instance_bbox_edit(accept_command, design, store);

  assert(accept_result.status == GeometryEditStatus::kAdjustedAccepted);
  assert(accept_result.new_version == 2);
  assert(accept_result.committed_bbox.lx == 150);
  assert(accept_result.committed_bbox.hy == 160);
  assert(pad_instance->get_coordinate()->get_x() == 150);
  assert(pad_instance->get_coordinate()->get_y() == 150);
  assert(store.find_shape(pad_shape_id)->version == 2);
  assert(store.find_shape(pad_shape_id)->bbox.lx == 150);
}

void test_geometry_edit_applier_reports_diagnostic_for_missing_design_instance()
{
  idb::IdbDesign design;
  GeometryStore store;
  OwnerRef owner;
  owner.type = OwnerType::kInstanceBBox;
  owner.owner_id = 404;
  const ShapeId shape_id = store.add_rect(0, Rect32{5, 6, 25, 16}, owner);

  GeometryEditCommand command;
  command.command_id = 706;
  command.shape_id = shape_id;
  command.expected_version = 1;
  command.op = GeometryEditOp::kMoveShape;
  command.requested_bbox = Rect32{50, 60, 70, 80};

  GeometryEditApplier applier;
  const GeometryEditResult result = applier.apply_instance_bbox_edit(command, design, store);

  assert(result.status == GeometryEditStatus::kRejected);
  assert(geometry_edit_diagnostic(result) == GeometryEditDiagnostic::kInstanceNotFound);
}

void test_geometry_edit_applier_reports_diagnostic_for_unsupported_operation_and_owner()
{
  idb::IdbDesign design;
  GeometryStore store;

  OwnerRef wire_owner;
  wire_owner.type = OwnerType::kNetWireSegment;
  wire_owner.owner_id = 1;
  const ShapeId wire_shape_id = store.add_rect(1, Rect32{0, 0, 10, 10}, wire_owner);

  GeometryEditCommand replace_command;
  replace_command.command_id = 707;
  replace_command.shape_id = wire_shape_id;
  replace_command.expected_version = 1;
  replace_command.op = GeometryEditOp::kReplaceLine;
  replace_command.requested_bbox = Rect32{0, 0, 20, 20};

  GeometryEditApplier applier;
  const GeometryEditResult unsupported_op = applier.apply_edit(replace_command, design, store);

  assert(unsupported_op.status == GeometryEditStatus::kRejected);
  assert(geometry_edit_diagnostic(unsupported_op) == GeometryEditDiagnostic::kUnsupportedOperation);

  OwnerRef obs_owner;
  obs_owner.type = OwnerType::kObs;
  obs_owner.owner_id = 2;
  const ShapeId obs_shape_id = store.add_rect(1, Rect32{20, 20, 30, 30}, obs_owner);

  GeometryEditCommand move_command;
  move_command.command_id = 708;
  move_command.shape_id = obs_shape_id;
  move_command.expected_version = 1;
  move_command.op = GeometryEditOp::kMoveShape;
  move_command.requested_bbox = Rect32{22, 22, 32, 32};

  const GeometryEditResult unsupported_owner = applier.apply_edit(move_command, design, store);

  assert(unsupported_owner.status == GeometryEditStatus::kRejected);
  assert(geometry_edit_diagnostic(unsupported_owner) == GeometryEditDiagnostic::kUnsupportedOwner);
}

void test_store_geometry_sink_emits_all_shape_kinds()
{
  GeometryStore store;
  StoreGeometrySink sink(store);

  GeometryEmitOptions rect_options;
  rect_options.flags = 7;

  const ShapeId rect_id = sink.emit_rect(4, Rect32{10, 20, 0, 5}, OwnerRef{OwnerType::kInstanceBBox}, rect_options);

  LinePayload line;
  line.begin = Point32{0, 0};
  line.end = Point32{10, 0};
  line.width = 2;
  const ShapeId line_id = sink.emit_line(5, line, OwnerRef{OwnerType::kNetWireSegment}, GeometryEmitOptions{});

  PointPayload point;
  point.point = Point32{3, 9};
  const ShapeId point_id = sink.emit_point(6, point, OwnerRef{OwnerType::kPinPortShape}, GeometryEmitOptions{});

  assert(rect_id == 1);
  assert(line_id == 2);
  assert(point_id == 3);

  const ShapeRecord* rect_record = store.find_shape(rect_id);
  const ShapeRecord* line_record = store.find_shape(line_id);
  const ShapeRecord* point_record = store.find_shape(point_id);

  assert(rect_record != nullptr);
  assert(rect_record->kind == ShapeKind::kRect);
  assert(rect_record->bbox.lx == 0);
  assert(rect_record->bbox.hy == 20);
  assert(rect_record->flags == 7);
  assert(store.owner_of(rect_id).type == OwnerType::kInstanceBBox);

  assert(line_record != nullptr);
  assert(line_record->kind == ShapeKind::kLine);
  assert(store.owner_of(line_id).type == OwnerType::kNetWireSegment);

  assert(point_record != nullptr);
  assert(point_record->kind == ShapeKind::kPoint);
  assert(store.owner_of(point_id).type == OwnerType::kPinPortShape);

  const std::vector<ShapeId> rect_hits = store.query_intersect(4, Rect32{0, 0, 1, 6});

  assert(rect_hits.size() == 1);
  assert(rect_hits[0] == rect_id);
}

void test_geometry_builder_rebuilds_basic_layout_and_instance_shapes()
{
  idb::IdbLayout layout;
  layout.initDie(0, 0, 1000, 800);

  idb::IdbSite* site = layout.get_sites()->add_site_list("core_site");
  site->set_type_core();
  site->set_width(10);
  site->set_height(20);
  layout.get_sites()->set_core_site(site);
  layout.createRow("row0", "core_site", 10, 20, idb::IdbOrient::kN_R0, 5, 1, 10, 20);

  idb::IdbDesign design(&layout);

  idb::IdbCellMaster master;
  master.set_name("unit_master");
  master.set_width(50);
  master.set_height(30);
  master.set_site(site);

  idb::IdbInstance* instance = design.get_instance_list()->add_instance("u_rebuild");
  instance->set_id(88);
  instance->set_cell_master(&master);
  instance->set_coodinate(100, 200);
  instance->set_status_placed();

  GeometryStore store;
  GeometryBuilder builder;
  const GeometryBuildResult result = builder.rebuild_from_design(design, layout, store);

  assert(result.shape_count == 4);
  assert(result.die_shape_count == 1);
  assert(result.core_shape_count == 1);
  assert(result.row_shape_count == 1);
  assert(result.instance_shape_count == 1);
  assert(store.delta_events().empty());

  const std::vector<ShapeId> die_shapes = store.query_owner(OwnerType::kDie, 0);
  const std::vector<ShapeId> core_shapes = store.query_owner(OwnerType::kCore, 0);
  const std::vector<ShapeId> row_shapes = store.query_owner(OwnerType::kRow, 0);
  const std::vector<ShapeId> inst_shapes = store.query_owner(OwnerType::kInstanceBBox, 88);

  assert(die_shapes.size() == 1);
  assert(core_shapes.size() == 1);
  assert(row_shapes.size() == 1);
  assert(inst_shapes.size() == 1);

  assert(store.find_shape(die_shapes[0])->bbox.hx == 1000);
  assert(store.find_shape(core_shapes[0])->bbox.lx == 10);
  assert(store.find_shape(row_shapes[0])->bbox.hy == 40);
  assert(store.find_shape(inst_shapes[0])->bbox.lx == 100);
  assert(store.find_shape(inst_shapes[0])->bbox.hy == 230);
  assert(local_name_by_id(store, store.owner_of(inst_shapes[0]).name_id) == "master:unit_master site:core_site");

  GeometryNameQuery name_query;
  const std::vector<ShapeId> queried_inst_shapes = name_query.query_instance_name(design, store, "u_rebuild");
  assert(queried_inst_shapes.size() == 1);
  assert(queried_inst_shapes[0] == inst_shapes[0]);

  const std::vector<ShapeId> offline_inst_shapes = store.query_owner_name("u_rebuild");
  assert(offline_inst_shapes.size() == 1);
  assert(offline_inst_shapes[0] == inst_shapes[0]);
}

void test_geometry_builder_rebuilds_track_and_gcell_grid_lines()
{
  idb::IdbLayout layout;
  layout.initDie(0, 0, 1000, 800);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M1");
  routing_layer.set_id(11);
  routing_layer.set_order(1);

  idb::IdbTrackGrid* track_grid = layout.get_track_grid_list()->add_track_grid();
  idb::IdbTrack* track = track_grid->get_track();
  track->set_direction(idb::IdbTrackDirection::kDirectionX);
  track->set_start(100);
  track->set_pitch(200);
  track->set_width(2);
  track_grid->set_track_number(3);
  track_grid->add_layer_list(&routing_layer);

  idb::IdbGCellGrid* gcell_grid = layout.get_gcell_grid_list()->add_gcell_grid();
  gcell_grid->set_direction(idb::IdbTrackDirection::kDirectionY);
  gcell_grid->set_start(50);
  gcell_grid->set_space(250);
  gcell_grid->set_num(2);

  idb::IdbDesign design(&layout);
  GeometryStore store;
  GeometryBuilder builder;
  const GeometryBuildResult result = builder.rebuild_from_design(design, layout, store);

  const std::map<OwnerType, uint64_t> owner_counts = store.count_alive_shapes_by_owner_type();
  assert(owner_counts.contains(OwnerType::kTrackGrid));
  assert(owner_counts.at(OwnerType::kTrackGrid) == 3);
  assert(owner_counts.contains(OwnerType::kGCellGrid));
  assert(owner_counts.at(OwnerType::kGCellGrid) == 2);
  assert(result.track_grid_shape_count == 3);
  assert(result.gcell_grid_shape_count == 2);
  assert(result.shape_count == 6);

  const std::vector<ShapeId> track_shapes = store.query_owner(OwnerType::kTrackGrid, 0);
  const std::vector<ShapeId> gcell_shapes = store.query_owner(OwnerType::kGCellGrid, 0);
  assert(track_shapes.size() == 3);
  assert(gcell_shapes.size() == 2);

  const ShapeRecord* first_track = store.find_shape(track_shapes[0]);
  assert(first_track != nullptr);
  assert(first_track->kind == ShapeKind::kLine);
  assert(first_track->layer_id == 11);
  assert(first_track->bbox.lx == 99);
  assert(first_track->bbox.ly == -1);
  assert(first_track->bbox.hx == 101);
  assert(first_track->bbox.hy == 801);

  const OwnerRef first_track_owner = store.owner_of(track_shapes[0]);
  assert(first_track_owner.path0 == 0);
  assert(first_track_owner.path1 == 0);
  assert(first_track_owner.path2 == static_cast<uint32_t>(idb::IdbTrackDirection::kDirectionX));

  const ShapeRecord* first_gcell = store.find_shape(gcell_shapes[0]);
  assert(first_gcell != nullptr);
  assert(first_gcell->kind == ShapeKind::kLine);
  assert(first_gcell->layer_id == 0);
  assert(first_gcell->bbox.lx == -1);
  assert(first_gcell->bbox.ly == 49);
  assert(first_gcell->bbox.hx == 1001);
  assert(first_gcell->bbox.hy == 51);

  const OwnerRef first_gcell_owner = store.owner_of(gcell_shapes[0]);
  assert(first_gcell_owner.path0 == 0);
  assert(first_gcell_owner.path1 == static_cast<uint32_t>(idb::IdbTrackDirection::kDirectionY));
}

void test_geometry_builder_syncs_layout_rows_and_grids_without_full_rebuild()
{
  idb::IdbLayout layout;
  layout.initDie(0, 0, 1000, 800);

  idb::IdbSite* site = layout.get_sites()->add_site_list("core_site");
  site->set_type_core();
  site->set_width(10);
  site->set_height(20);
  layout.get_sites()->set_core_site(site);
  idb::IdbRow* row = layout.createRow("row0", "core_site", 10, 20, idb::IdbOrient::kN_R0, 5, 1, 10, 20);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M1");
  routing_layer.set_id(11);
  routing_layer.set_order(1);

  idb::IdbTrackGrid* track_grid = layout.get_track_grid_list()->add_track_grid();
  idb::IdbTrack* track = track_grid->get_track();
  track->set_direction(idb::IdbTrackDirection::kDirectionX);
  track->set_start(100);
  track->set_pitch(200);
  track->set_width(2);
  track_grid->set_track_number(2);
  track_grid->add_layer_list(&routing_layer);

  idb::IdbGCellGrid* gcell_grid = layout.get_gcell_grid_list()->add_gcell_grid();
  gcell_grid->set_direction(idb::IdbTrackDirection::kDirectionY);
  gcell_grid->set_start(50);
  gcell_grid->set_space(250);
  gcell_grid->set_num(1);

  idb::IdbDesign design(&layout);
  GeometryStore store;
  GeometryBuilder builder;
  const GeometryBuildResult initial = builder.rebuild_from_design(design, layout, store);
  assert(initial.row_shape_count == 1);
  assert(initial.track_grid_shape_count == 2);
  assert(initial.gcell_grid_shape_count == 1);

  const std::vector<ShapeId> initial_row_shapes = store.query_owner(OwnerType::kRow, 0);
  assert(initial_row_shapes.size() == 1);
  const ShapeId row_shape_id = initial_row_shapes[0];

  row->set_original_coordinate(30, 40);
  row->set_bounding_box();
  track_grid->set_track_number(4);
  gcell_grid->set_num(2);

  const GeometrySyncResult sync_result = builder.sync_layout(layout, store);
  assert(sync_result.ok);
  assert(sync_result.updated_shape_count == 2);
  assert(sync_result.deleted_shape_count == 3);
  assert(sync_result.added_shape_count == 6);

  const std::vector<ShapeId> updated_row_shapes = store.query_owner(OwnerType::kRow, 0);
  assert(updated_row_shapes.size() == 1);
  assert(updated_row_shapes[0] == row_shape_id);
  const ShapeRecord* updated_row = store.find_shape(row_shape_id);
  assert(updated_row != nullptr);
  assert(updated_row->version == 2);
  assert(updated_row->bbox.lx == 30);
  assert(updated_row->bbox.ly == 40);
  assert(updated_row->bbox.hy == 60);

  assert(store.query_owner(OwnerType::kTrackGrid, 0).size() == 4);
  assert(store.query_owner(OwnerType::kGCellGrid, 0).size() == 2);

  layout.get_rows()->reset();
  const GeometrySyncResult delete_rows_result = builder.sync_layout(layout, store);
  assert(delete_rows_result.ok);
  assert(store.query_owner(OwnerType::kRow, 0).empty());
  assert(store.query_owner(OwnerType::kCore, 0).empty());
}

void test_geometry_builder_rebuilds_instance_halo_shapes()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbCellMaster master;
  master.set_name("macro_master");
  master.set_width(100);
  master.set_height(40);
  master.set_type(idb::CellMasterType::kBlock);

  idb::IdbInstance* instance = design.get_instance_list()->add_instance("u_macro");
  instance->set_id(188);
  instance->set_cell_master(&master);
  instance->set_coodinate(10, 20);
  instance->set_status_placed();

  idb::IdbHalo* halo = instance->set_halo();
  halo->set_extend_lef(3);
  halo->set_extend_right(7);
  halo->set_extend_bottom(5);
  halo->set_extend_top(11);
  instance->set_halo_coodinate();

  GeometryStore store;
  GeometryBuilder builder;
  const GeometryBuildResult result = builder.rebuild_from_design(design, layout, store);

  const std::vector<ShapeId> halo_shapes = store.query_owner(OwnerType::kInstanceHalo, 188);
  assert(result.instance_shape_count == 1);
  assert(result.instance_halo_shape_count == 1);
  assert(halo_shapes.size() == 1);

  const ShapeRecord* halo_record = store.find_shape(halo_shapes[0]);
  assert(halo_record != nullptr);
  assert(halo_record->bbox.lx == 7);
  assert(halo_record->bbox.ly == 15);
  assert(halo_record->bbox.hx == 117);
  assert(halo_record->bbox.hy == 71);

  GeometryNameQuery name_query;
  const std::vector<ShapeId> queried_inst_shapes = name_query.query_instance_name(design, store, "u_macro");
  const std::vector<ShapeId> offline_inst_shapes = store.query_owner_name("u_macro");

  assert(queried_inst_shapes.size() == 2);
  assert(offline_inst_shapes.size() == 2);
}

void test_geometry_builder_rebuild_replaces_previous_store_contents()
{
  idb::IdbLayout layout;
  layout.initDie(0, 0, 100, 100);
  idb::IdbDesign design(&layout);

  GeometryStore store;
  GeometryBuilder builder;

  const GeometryBuildResult first = builder.rebuild_from_design(design, layout, store);
  const GeometryBuildResult second = builder.rebuild_from_design(design, layout, store);

  assert(first.shape_count == 1);
  assert(second.shape_count == 1);
  assert(store.records().size() == 1);
  assert(store.records()[0].id == 1);
}

void test_geometry_builder_rebuild_preserves_shape_ids_when_new_earlier_shapes_appear()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbCellMaster master;
  master.set_name("unit_master");
  master.set_width(50);
  master.set_height(30);

  idb::IdbInstance* instance = design.get_instance_list()->add_instance("u_stable");
  instance->set_id(89);
  instance->set_cell_master(&master);
  instance->set_coodinate(100, 200);
  instance->set_status_placed();

  GeometryStore store;
  GeometryBuilder builder;
  const GeometryBuildResult first = builder.rebuild_from_design(design, layout, store);

  const std::vector<ShapeId> first_inst_shapes = store.query_owner(OwnerType::kInstanceBBox, 89);
  assert(first.shape_count == 1);
  assert(first_inst_shapes.size() == 1);
  const ShapeId stable_instance_shape = first_inst_shapes[0];

  layout.initDie(0, 0, 1000, 800);
  idb::IdbSite* site = layout.get_sites()->add_site_list("core_site");
  site->set_type_core();
  site->set_width(10);
  site->set_height(20);
  layout.get_sites()->set_core_site(site);
  layout.createRow("row0", "core_site", 10, 20, idb::IdbOrient::kN_R0, 5, 1, 10, 20);

  const GeometryBuildResult second = builder.rebuild_from_design(design, layout, store);

  const std::vector<ShapeId> second_inst_shapes = store.query_owner(OwnerType::kInstanceBBox, 89);
  const std::vector<ShapeId> die_shapes = store.query_owner(OwnerType::kDie, 0);
  assert(second.shape_count == 4);
  assert(second_inst_shapes.size() == 1);
  assert(second_inst_shapes[0] == stable_instance_shape);
  assert(die_shapes.size() == 1);
  assert(die_shapes[0] != stable_instance_shape);
}

void test_geometry_builder_uses_instance_index_owner_when_id_is_missing()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbCellMaster master;
  master.set_name("unit_master");
  master.set_width(10);
  master.set_height(10);

  idb::IdbInstance* first = design.get_instance_list()->add_instance("u_missing_id_0");
  first->set_cell_master(&master);
  first->set_coodinate(0, 0);
  first->set_status_placed();

  idb::IdbInstance* second = design.get_instance_list()->add_instance("u_missing_id_1");
  second->set_cell_master(&master);
  second->set_coodinate(100, 200);
  second->set_status_placed();

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const std::vector<ShapeId> first_name_hits = store.query_owner_name("u_missing_id_0");
  const std::vector<ShapeId> second_name_hits = store.query_owner_name("u_missing_id_1");

  assert(first_name_hits.size() == 1);
  assert(second_name_hits.size() == 1);
  assert(first_name_hits[0] != second_name_hits[0]);
  assert(store.owner_of(first_name_hits[0]).owner_id == 0);
  assert(store.owner_of(second_name_hits[0]).owner_id == 1);
  assert(store.owner_of(second_name_hits[0]).path0 == 1);
}

void test_geometry_builder_skips_unplaced_instance_geometry()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbCellMaster master;
  master.set_name("unit_master");
  master.set_width(10);
  master.set_height(10);

  idb::IdbInstance* instance = design.get_instance_list()->add_instance("u_unplaced");
  instance->set_cell_master(&master);
  instance->set_coodinate(100, 200);
  instance->set_status_unplaced();

  GeometryStore store;
  GeometryBuilder builder;
  const GeometryBuildResult result = builder.rebuild_from_design(design, layout, store);

  assert(result.instance_shape_count == 0);
  assert(store.query_owner_name("u_unplaced").empty());
}

void test_geometry_builder_syncs_moved_instance_without_full_rebuild()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbCellMaster master;
  master.set_name("unit_master");
  master.set_width(50);
  master.set_height(30);

  idb::IdbInstance* instance = design.get_instance_list()->add_instance("u_sync");
  instance->set_id(90);
  instance->set_cell_master(&master);
  instance->set_coodinate(100, 200);
  instance->set_status_placed();

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const std::vector<ShapeId> inst_shapes = store.query_owner(OwnerType::kInstanceBBox, 90);
  assert(inst_shapes.size() == 1);
  const ShapeId shape_id = inst_shapes[0];
  assert(store.find_shape(shape_id)->version == 1);

  store.clear_delta_events();
  instance->set_coodinate(300, 400);

  const GeometrySyncResult sync = builder.sync_instance(*instance, store);

  assert(sync.ok);
  assert(sync.updated_shape_count == 1);
  assert(sync.missing_shape_count == 0);

  const std::vector<ShapeId> updated_inst_shapes = store.query_owner(OwnerType::kInstanceBBox, 90);
  assert(updated_inst_shapes.size() == 1);
  assert(updated_inst_shapes[0] == shape_id);

  const ShapeRecord* updated_record = store.find_shape(shape_id);
  assert(updated_record != nullptr);
  assert(updated_record->version == 2);
  assert(updated_record->bbox.lx == 300);
  assert(updated_record->bbox.ly == 400);
  assert(updated_record->bbox.hx == 350);
  assert(updated_record->bbox.hy == 430);

  assert(store.delta_events().size() == 1);
  assert(store.delta_events()[0].op == GeometryDeltaOp::kUpdate);
  assert(store.delta_events()[0].shape_id == shape_id);
  assert(store.delta_events()[0].old_bbox.lx == 100);
  assert(store.delta_events()[0].new_bbox.lx == 300);
}

void test_geometry_builder_syncs_moved_instance_halo_without_full_rebuild()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbCellMaster master;
  master.set_name("macro_master");
  master.set_width(100);
  master.set_height(40);
  master.set_type(idb::CellMasterType::kBlock);

  idb::IdbInstance* instance = design.get_instance_list()->add_instance("u_sync_halo");
  instance->set_id(92);
  instance->set_cell_master(&master);
  instance->set_coodinate(10, 20);
  instance->set_status_placed();

  idb::IdbHalo* halo = instance->set_halo();
  halo->set_extend_lef(3);
  halo->set_extend_right(7);
  halo->set_extend_bottom(5);
  halo->set_extend_top(11);
  instance->set_halo_coodinate();

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const std::vector<ShapeId> inst_shapes = store.query_owner(OwnerType::kInstanceBBox, 92);
  const std::vector<ShapeId> halo_shapes = store.query_owner(OwnerType::kInstanceHalo, 92);
  assert(inst_shapes.size() == 1);
  assert(halo_shapes.size() == 1);

  const ShapeId inst_shape_id = inst_shapes[0];
  const ShapeId halo_shape_id = halo_shapes[0];

  store.clear_delta_events();
  instance->set_coodinate(30, 50);

  const GeometrySyncResult sync = builder.sync_instance(*instance, store);

  assert(sync.ok);
  assert(sync.updated_shape_count == 2);
  assert(sync.missing_shape_count == 0);
  assert(store.find_shape(inst_shape_id)->bbox.lx == 30);
  assert(store.find_shape(inst_shape_id)->bbox.hy == 90);
  assert(store.find_shape(halo_shape_id)->bbox.lx == 27);
  assert(store.find_shape(halo_shape_id)->bbox.ly == 45);
  assert(store.find_shape(halo_shape_id)->bbox.hx == 137);
  assert(store.find_shape(halo_shape_id)->bbox.hy == 101);
  assert(store.delta_events().size() == 2);
}

void test_geometry_builder_syncs_moved_instance_obs_without_full_rebuild()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M2");
  routing_layer.set_id(13);
  routing_layer.set_order(2);

  idb::IdbCellMaster master;
  master.set_name("obs_sync_master");
  master.set_width(40);
  master.set_height(20);
  idb::IdbObs* obs = master.add_obs();
  idb::IdbObsLayer* obs_layer = obs->add_obs_layer();
  obs_layer->get_shape()->set_layer(&routing_layer);
  obs_layer->get_shape()->add_rect(1, 2, 9, 12);

  idb::IdbInstance* instance = design.get_instance_list()->add_instance("u_sync_obs");
  instance->set_id(93);
  instance->set_cell_master(&master);
  instance->set_coodinate(100, 200);
  instance->set_status_placed();

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const std::vector<ShapeId> inst_shapes = store.query_owner(OwnerType::kInstanceBBox, 93);
  const std::vector<ShapeId> obs_shapes = store.query_owner(OwnerType::kObs, 93);
  assert(inst_shapes.size() == 1);
  assert(obs_shapes.size() == 1);
  assert(local_name_by_id(store, store.owner_of(obs_shapes[0]).name_id) == "master:obs_sync_master");

  const ShapeId inst_shape_id = inst_shapes[0];
  const ShapeId obs_shape_id = obs_shapes[0];

  store.clear_delta_events();
  instance->set_coodinate(300, 400);

  const GeometrySyncResult sync = builder.sync_instance(*instance, store);

  assert(sync.ok);
  assert(sync.updated_shape_count == 2);
  assert(sync.missing_shape_count == 0);
  assert(store.find_shape(inst_shape_id)->bbox.lx == 300);
  assert(store.find_shape(inst_shape_id)->bbox.hy == 420);
  assert(store.find_shape(obs_shape_id)->version == 2);
  assert(store.find_shape(obs_shape_id)->layer_id == 13);
  assert(store.find_shape(obs_shape_id)->bbox.lx == 301);
  assert(store.find_shape(obs_shape_id)->bbox.ly == 402);
  assert(store.find_shape(obs_shape_id)->bbox.hx == 309);
  assert(store.find_shape(obs_shape_id)->bbox.hy == 412);
  assert(store.delta_events().size() == 2);
}

void test_geometry_builder_syncs_moved_instance_pin_ports_without_full_rebuild()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M1");
  routing_layer.set_id(11);
  routing_layer.set_order(1);

  idb::IdbCellMaster master;
  master.set_name("pin_sync_master");
  master.set_width(40);
  master.set_height(20);
  idb::IdbTerm* term = master.add_term();
  term->set_name("A");
  idb::IdbPort* port = term->add_port();
  idb::IdbLayerShape* layer_shape = port->add_layer_shape();
  layer_shape->set_layer(&routing_layer);
  layer_shape->add_rect(1, 2, 9, 12);

  idb::IdbInstance* instance = design.get_instance_list()->add_instance("u_sync_pin");
  instance->set_id(94);
  instance->set_cell_master(&master);
  instance->set_coodinate(100, 200);
  instance->set_status_placed();

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const OwnerId pin_owner_id = static_cast<OwnerId>(0);
  const std::vector<ShapeId> pin_shapes = store.query_owner(OwnerType::kInstancePinPortShape, pin_owner_id);
  assert(pin_shapes.size() == 1);
  const ShapeId pin_shape_id = pin_shapes[0];
  assert(store.find_shape(pin_shape_id)->bbox.lx == 101);
  assert(store.find_shape(pin_shape_id)->bbox.hy == 212);
  assert(local_name_by_id(store, store.owner_of(pin_shape_id).name_id) == "master:pin_sync_master");

  store.clear_delta_events();
  instance->set_coodinate(300, 400);

  const GeometrySyncResult sync = builder.sync_instance(*instance, store);

  assert(sync.ok);
  assert(sync.updated_shape_count == 2);
  assert(sync.missing_shape_count == 0);
  assert(store.find_shape(pin_shape_id)->version == 2);
  assert(store.find_shape(pin_shape_id)->layer_id == 11);
  assert(store.find_shape(pin_shape_id)->bbox.lx == 301);
  assert(store.find_shape(pin_shape_id)->bbox.ly == 402);
  assert(store.find_shape(pin_shape_id)->bbox.hx == 309);
  assert(store.find_shape(pin_shape_id)->bbox.hy == 412);
}

void test_geometry_builder_syncs_io_pin_ports_without_full_rebuild()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M1");
  routing_layer.set_id(11);
  routing_layer.set_order(1);

  idb::IdbPin* pin = design.get_io_pin_list()->add_pin_list("io0");
  pin->set_id(201);
  pin->set_as_io();
  pin->set_location(30, 40);
  idb::IdbTerm* term = pin->set_term();
  term->set_name("io0");
  term->set_placement_status_fix();
  term->set_bounding_box(0, 0, 5, 5);
  idb::IdbPort* port = term->add_port();
  idb::IdbLayerShape* layer_shape = port->add_layer_shape();
  layer_shape->set_layer(&routing_layer);
  layer_shape->add_rect(0, 0, 5, 5);
  pin->set_bounding_box();

  GeometryStore store;
  GeometryBuilder builder;
  const GeometryBuildResult rebuild = builder.rebuild_from_design(design, layout, store);

  const std::vector<ShapeId> pin_shapes = store.query_owner(OwnerType::kIoPinPortShape, 201);
  assert(rebuild.pin_shape_count == 1);
  assert(pin_shapes.size() == 1);
  const ShapeId pin_shape_id = pin_shapes[0];
  assert(store.find_shape(pin_shape_id)->bbox.lx == 30);
  assert(store.find_shape(pin_shape_id)->bbox.hy == 45);

  store.clear_delta_events();
  layer_shape->get_rect_list()[0]->set_rect(10, 20, 30, 40);
  pin->set_bounding_box();

  const GeometrySyncResult sync = builder.sync_io_pin(design, *pin, store);

  assert(sync.ok);
  assert(sync.updated_shape_count == 1);
  assert(sync.missing_shape_count == 0);
  assert(store.find_shape(pin_shape_id)->version == 2);
  assert(store.find_shape(pin_shape_id)->bbox.lx == 40);
  assert(store.find_shape(pin_shape_id)->bbox.ly == 60);
  assert(store.find_shape(pin_shape_id)->bbox.hx == 60);
  assert(store.find_shape(pin_shape_id)->bbox.hy == 80);
  assert(store.delta_events().size() == 1);
}

void test_geometry_builder_sync_instance_reports_missing_owner_shape()
{
  idb::IdbCellMaster master;
  master.set_name("unit_master");
  master.set_width(50);
  master.set_height(30);

  idb::IdbInstance instance;
  instance.set_id(91);
  instance.set_cell_master(&master);
  instance.set_coodinate(100, 200);

  GeometryStore store;
  GeometryBuilder builder;
  const GeometrySyncResult sync = builder.sync_instance(instance, store);

  assert(!sync.ok);
  assert(sync.updated_shape_count == 0);
  assert(sync.missing_shape_count == 1);
  assert(store.delta_events().empty());
}

void test_geometry_edit_session_returns_stable_instance_delta()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbCellMaster master;
  master.set_name("session_master");
  master.set_width(50);
  master.set_height(30);

  idb::IdbInstance* instance = design.get_instance_list()->add_instance("u_session");
  instance->set_id(701);
  instance->set_cell_master(&master);
  instance->set_coodinate(100, 200);
  instance->set_status_placed();

  GeometryEditSession session;
  assert(session.begin(design, layout));
  const std::vector<ShapeId> original_shapes = session.store().query_owner(OwnerType::kInstanceBBox, 701);
  assert(original_shapes.size() == 1);
  const ShapeId original_shape_id = original_shapes[0];

  instance->set_coodinate(300, 400);
  const GeometryInstanceSyncResult sync = session.sync_instance(*instance);

  assert(sync.ok);
  assert(!sync.snapshot_required);
  assert(sync.sync.updated_shape_count == 1);
  assert(sync.events.size() == 1);
  assert(sync.events[0].event.op == GeometryDeltaOp::kUpdate);
  assert(sync.events[0].event.shape_id == original_shape_id);
  assert(sync.events[0].event.old_version == 1);
  assert(sync.events[0].event.new_version == 2);
  assert(sync.events[0].has_shape);
  assert(sync.events[0].shape.id == original_shape_id);
  assert(sync.events[0].shape.version == 2);
  assert(sync.events[0].owner.type == OwnerType::kInstanceBBox);
  assert(sync.events[0].owner.owner_id == 701);
  assert(sync.events[0].shape.bbox.lx == 300);
  assert(sync.events[0].shape.bbox.hy == 430);
}

void test_geometry_edit_session_requires_initial_snapshot()
{
  idb::IdbCellMaster master;
  master.set_name("session_uninitialized_master");
  master.set_width(10);
  master.set_height(10);

  idb::IdbInstance instance;
  instance.set_id(702);
  instance.set_cell_master(&master);
  instance.set_coodinate(10, 20);
  instance.set_status_placed();

  GeometryEditSession session;
  const GeometryInstanceSyncResult sync = session.sync_instance(instance);
  assert(!sync.ok);
  assert(sync.snapshot_required);
  assert(sync.events.empty());
}

void test_geometry_edit_session_writes_incremental_snapshot()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbCellMaster master;
  master.set_name("session_snapshot_master");
  master.set_width(50);
  master.set_height(30);

  idb::IdbInstance* instance = design.get_instance_list()->add_instance("u_session_snapshot");
  instance->set_id(703);
  instance->set_cell_master(&master);
  instance->set_coodinate(100, 200);
  instance->set_status_placed();

  GeometryEditSession session;
  assert(session.begin(design, layout));
  instance->set_coodinate(300, 400);
  const GeometryInstanceSyncResult sync = session.sync_instance(*instance);
  assert(sync.ok);
  assert(sync.events.size() == 1);

  const std::filesystem::path output_dir = std::filesystem::temp_directory_path() / "ecc_geometry_edit_session_snapshot_test";
  std::filesystem::remove_all(output_dir);
  const SnapshotWriteResult write = session.write_snapshot(output_dir);
  assert(write.ok);
  assert(write.delta_count == 1);

  GeometryStore loaded;
  GeometrySnapshotReader reader;
  assert(reader.read(SnapshotReadOptions{write.manifest_path}, loaded).ok);
  const std::vector<ShapeId> shapes = loaded.query_owner(OwnerType::kInstanceBBox, 703);
  assert(shapes.size() == 1);
  assert(loaded.find_shape(shapes[0])->bbox.lx == 300);
  assert(loaded.find_shape(shapes[0])->bbox.hy == 430);

  std::filesystem::remove_all(output_dir);
}

void test_mixed_routing_uses_one_net_owner()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);
  idb::IdbLayerRouting layer;
  layer.set_id(11);
  layer.set_width(100);
  auto* net = design.get_net_list()->add_net("mixed");
  net->set_id(101);
  auto* regular = net->get_wire_list()->add_wire()->add_segment();
  regular->set_layer(&layer);
  regular->add_point(1000, 500);
  regular->add_point(2000, 500);
  auto* special = net->get_special_wire_list()->add_wire()->add_segment();
  special->set_layer(&layer);
  special->set_route_width(400);
  special->add_point(2000, 500);
  special->add_flush_point(3000, 500, 25);
  special->add_point(3000, 1200);
  regular->set_mask(3);
  special->set_mask(1);
  special->set_mask(2, 1);

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);
  const auto ids = store.query_owner(OwnerType::kNetWireSegment, 101);
  assert(ids.size() == 3);
  ShapeId trunk = 0;
  for (auto id : ids) {
    const auto& box = store.find_shape(id)->bbox;
    if (box.lx == 2000 && box.ly == 300 && box.hx == 3025 && box.hy == 700) {
      trunk = id;
      assert(store.owner_of(id).mask == 1);
    } else {
      assert(store.owner_of(id).mask == (box.lx < 2000 ? 3 : 2));
    }
  }
  assert(trunk != 0);
  special->set_mask(3, 1);
  const auto recolor = builder.sync_net(design, *net, store);
  assert(recolor.ok && recolor.deleted_shape_count == 1 && recolor.added_shape_count == 1);
  net->clear_wire_list();
  auto sync = builder.sync_net(design, *net, store);
  assert(sync.ok && sync.deleted_shape_count == 1 && sync.added_shape_count == 0);
  assert(store.query_owner(OwnerType::kNetWireSegment, 101).size() == 2);
  assert(store.find_shape(trunk)->bbox.hx == 3025);
  net->clear_special_wire_list();
  sync = builder.sync_net(design, *net, store);
  assert(sync.ok && sync.deleted_shape_count == 2);

  auto* reversed = net->get_special_wire_list()->add_wire()->add_segment();
  reversed->set_layer(&layer);
  reversed->set_route_width(400);
  reversed->add_flush_point(3000, 500, 25);
  reversed->add_point(2000, 500);
  sync = builder.sync_net(design, *net, store);
  assert(sync.ok && sync.added_shape_count == 1);
  GeometryEditCommand command;
  command.command_id = 910;
  command.shape_id = store.query_owner(OwnerType::kNetWireSegment, 101).at(0);
  command.expected_version = 1;
  command.op = GeometryEditOp::kResizeRect;
  command.requested_bbox = Rect32{1900, 300, 3225, 700};
  const auto edit = GeometryEditApplier{}.apply_edit(command, design, store);
  assert(edit.status == GeometryEditStatus::kAccepted);
  assert(edit.committed_bbox.lx == 1900 && edit.committed_bbox.hx == 3225);
  assert(reversed->get_point_start()->get_x() == 3200 && reversed->get_point_second()->get_x() == 1900);
}

void test_geometry_builder_syncs_regular_net_updates_and_adds_segments()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M1");
  routing_layer.set_id(11);
  routing_layer.set_width(4);
  routing_layer.set_direction(idb::IdbLayerDirection::kHorizontal);

  idb::IdbNet* net = design.get_net_list()->add_net("n_sync");
  net->set_id(102);
  idb::IdbRegularWire* wire = net->get_wire_list()->add_wire();
  idb::IdbRegularWireSegment* segment = wire->add_segment();
  segment->set_layer(&routing_layer);
  segment->set_layer_name("M1");
  segment->add_point(0, 50);
  segment->add_point(20, 50);

  wire->set_wire_state(idb::IdbWiringStatement::kFixed);
  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const ShapeId original_shape = find_shape_by_owner_path(store, OwnerType::kNetWireSegment, 102, 0, 0);
  assert(original_shape != 0);

  assert(store.find_shape(original_shape)->flags == 2);
  segment->set_manual_edit();
  wire->set_wire_state(idb::IdbWiringStatement::kCover);
  store.clear_delta_events();
  segment->get_point_start()->set_xy(10, 70);
  segment->get_point_second()->set_xy(30, 70);

  idb::IdbRegularWireSegment* added_segment = wire->add_segment();
  added_segment->set_layer(&routing_layer);
  added_segment->set_layer_name("M1");
  added_segment->add_point(100, 10);
  added_segment->add_point(100, 40);

  const GeometrySyncResult sync = builder.sync_net(design, *net, store);

  assert(sync.ok);
  assert(sync.updated_shape_count == 1);
  assert(sync.added_shape_count == 1);
  assert(sync.deleted_shape_count == 0);
  assert(sync.missing_shape_count == 0);

  const ShapeRecord* updated_record = store.find_shape(original_shape);
  assert(updated_record != nullptr);
  assert(updated_record->flags == 131);
  assert(updated_record->version == 2);
  assert(updated_record->bbox.lx == 8);
  assert(updated_record->bbox.ly == 68);
  assert(updated_record->bbox.hx == 32);
  assert(updated_record->bbox.hy == 72);

  const ShapeId added_shape = find_shape_by_owner_path(store, OwnerType::kNetWireSegment, 102, 0, 1);
  assert(added_shape != 0);
  assert(added_shape != original_shape);
  assert(store.find_shape(added_shape)->bbox.lx == 98);
  assert(store.find_shape(added_shape)->bbox.hy == 42);

  assert(store.delta_events().size() == 2);
  assert(store.delta_events()[0].op == GeometryDeltaOp::kUpdate);
  assert(store.delta_events()[0].shape_id == original_shape);
  assert(store.delta_events()[1].op == GeometryDeltaOp::kInsert);
  assert(store.delta_events()[1].shape_id == added_shape);

  wire->set_wire_state(idb::IdbWiringStatement::kNoShield);
  const auto status_sync = builder.sync_net(design, *net, store);
  assert(status_sync.ok && status_sync.updated_shape_count == 2);
  assert(store.find_shape(original_shape)->flags == 132);
}

void test_geometry_builder_syncs_regular_net_deletes_removed_segments()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M1");
  routing_layer.set_id(11);
  routing_layer.set_width(4);
  routing_layer.set_direction(idb::IdbLayerDirection::kHorizontal);

  idb::IdbNet* net = design.get_net_list()->add_net("n_delete");
  net->set_id(103);
  idb::IdbRegularWire* wire = net->get_wire_list()->add_wire();
  idb::IdbRegularWireSegment* kept_segment = wire->add_segment();
  kept_segment->set_layer(&routing_layer);
  kept_segment->set_layer_name("M1");
  kept_segment->add_point(0, 50);
  kept_segment->add_point(20, 50);

  idb::IdbRegularWireSegment* removed_segment = wire->add_segment();
  removed_segment->set_layer(&routing_layer);
  removed_segment->set_layer_name("M1");
  removed_segment->add_point(100, 10);
  removed_segment->add_point(100, 40);

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const ShapeId removed_shape = find_shape_by_owner_path(store, OwnerType::kNetWireSegment, 103, 0, 1);
  assert(removed_shape != 0);

  store.clear_delta_events();
  assert(wire->delete_seg(removed_segment));

  const GeometrySyncResult sync = builder.sync_net(design, *net, store);

  assert(sync.ok);
  assert(sync.updated_shape_count == 0);
  assert(sync.added_shape_count == 0);
  assert(sync.deleted_shape_count == 1);
  assert(sync.missing_shape_count == 0);
  assert(store.query_owner(OwnerType::kNetWireSegment, 103).size() == 1);
  assert(store.find_shape(removed_shape)->state == ShapeState::kDeleted);
  assert(store.delta_events().size() == 1);
  assert(store.delta_events()[0].op == GeometryDeltaOp::kDelete);
  assert(store.delta_events()[0].shape_id == removed_shape);
}

void test_geometry_builder_syncs_regular_net_vias_incrementally()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting bottom_layer;
  bottom_layer.set_name("M1");
  bottom_layer.set_id(11);
  bottom_layer.set_order(1);
  bottom_layer.set_width(4);
  bottom_layer.set_direction(idb::IdbLayerDirection::kHorizontal);

  idb::IdbLayerCut cut_layer;
  cut_layer.set_name("VIA12");
  cut_layer.set_id(12);
  cut_layer.set_order(2);

  idb::IdbLayerRouting top_layer;
  top_layer.set_name("M2");
  top_layer.set_id(13);
  top_layer.set_order(3);
  top_layer.set_width(6);
  top_layer.set_direction(idb::IdbLayerDirection::kVertical);

  idb::IdbViaMaster via_master;
  via_master.set_name("VIA12");
  via_master.set_type_fixed();
  idb::IdbViaMasterFixed* bottom_fixed = via_master.add_fixed("M1");
  bottom_fixed->set_layer(&bottom_layer);
  bottom_fixed->add_rect(-5, -5, 5, 5);
  idb::IdbViaMasterFixed* cut_fixed = via_master.add_fixed("VIA12");
  cut_fixed->set_layer(&cut_layer);
  cut_fixed->add_rect(-2, -2, 2, 2);
  idb::IdbViaMasterFixed* top_fixed = via_master.add_fixed("M2");
  top_fixed->set_layer(&top_layer);
  top_fixed->add_rect(-6, -6, 6, 6);
  via_master.set_via_shape();

  idb::IdbNet* net = design.get_net_list()->add_net("n_sync_via");
  net->set_id(104);
  idb::IdbRegularWire* wire = net->get_wire_list()->add_wire();
  idb::IdbRegularWireSegment* moved_segment = wire->add_segment();
  moved_segment->set_layer(&bottom_layer);
  moved_segment->set_layer_name("M1");
  moved_segment->set_is_via(true);
  idb::IdbVia* moved_via = new idb::IdbVia();
  moved_via->set_instance_reference(&via_master);
  moved_via->set_coordinate(100, 200);
  moved_segment->set_via(moved_via);

  wire->set_wire_state(idb::IdbWiringStatement::kRouted);
  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const std::vector<ShapeId> initial_via_shapes = store.query_owner_name("n_sync_via");
  assert(initial_via_shapes.size() == 3);
  for (auto id : initial_via_shapes) {
    assert(store.find_shape(id)->flags == 1);
  }
  moved_segment->set_manual_edit();
  wire->set_wire_state(idb::IdbWiringStatement::kFixed);
  const OwnerRef via_owner = store.owner_of(initial_via_shapes[0]);
  assert(via_owner.type == OwnerType::kVia);

  const ShapeId moved_shape = find_shape_by_owner_path(store, OwnerType::kVia, via_owner.owner_id, 0, 0, 0, 1U << 30U);
  assert(moved_shape != 0);

  store.clear_delta_events();
  moved_via->set_coordinate(120, 240);

  idb::IdbRegularWireSegment* added_segment = wire->add_segment();
  added_segment->set_layer(&bottom_layer);
  added_segment->set_layer_name("M1");
  added_segment->set_is_via(true);
  idb::IdbVia* added_via = new idb::IdbVia();
  added_via->set_instance_reference(&via_master);
  added_via->set_coordinate(500, 600);
  added_segment->set_via(added_via);

  const GeometrySyncResult sync = builder.sync_net(design, *net, store);

  assert(sync.ok);
  assert(sync.updated_shape_count == 3);
  assert(sync.added_shape_count == 3);
  assert(sync.deleted_shape_count == 0);
  assert(sync.missing_shape_count == 0);
  assert(store.query_owner_name("n_sync_via").size() == 6);

  const ShapeRecord* moved_record = store.find_shape(moved_shape);
  assert(moved_record != nullptr);
  for (auto id : initial_via_shapes) {
    assert(store.find_shape(id)->flags == 130);
  }
  assert(moved_record->version == 2);
  assert(moved_record->layer_id == 12);
  assert(moved_record->bbox.lx == 118);
  assert(moved_record->bbox.hy == 242);

  const ShapeId added_shape = find_shape_by_owner_path(store, OwnerType::kVia, via_owner.owner_id, 0, 1, 0, 1U << 30U);
  assert(added_shape != 0);
  assert(added_shape != moved_shape);
  assert(store.find_shape(added_shape)->bbox.lx == 498);
  assert(store.find_shape(added_shape)->bbox.hy == 602);
}

void test_geometry_builder_syncs_special_net_updates_and_adds_segments()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M1");
  routing_layer.set_id(11);
  routing_layer.set_width(4);
  routing_layer.set_direction(idb::IdbLayerDirection::kVertical);

  idb::IdbSpecialNet* special_net = design.get_special_net_list()->add_net("VSS");
  idb::IdbSpecialWire* wire = special_net->get_wire_list()->add_wire();
  idb::IdbSpecialWireSegment* segment = wire->add_segment();
  segment->set_layer(&routing_layer);
  segment->set_route_width(6);
  segment->set_shape_type(idb::IdbWireShapeType::kStripe);
  segment->add_point(100, 10);
  segment->add_point(100, 40);
  segment->set_bounding_box();

  wire->set_wire_state(idb::IdbWiringStatement::kFixed);
  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const ShapeId original_shape = find_shape_by_owner_path(store, OwnerType::kSpecialWireSegment, 0, 0, 0);
  assert(original_shape != 0);

  assert(store.find_shape(original_shape)->flags == 34);
  segment->set_manual_edit();
  wire->set_wire_state(idb::IdbWiringStatement::kCover);
  store.clear_delta_events();
  segment->get_point_start()->set_xy(110, 20);
  segment->get_point_second()->set_xy(110, 50);

  idb::IdbSpecialWireSegment* added_segment = wire->add_segment();
  added_segment->set_layer(&routing_layer);
  added_segment->set_route_width(6);
  added_segment->set_shape_type(idb::IdbWireShapeType::kStripe);
  added_segment->add_point(200, 10);
  added_segment->add_point(200, 30);

  const GeometrySyncResult sync = builder.sync_special_net(design, *special_net, store);

  assert(sync.ok);
  assert(sync.updated_shape_count == 1);
  assert(sync.added_shape_count == 1);
  assert(sync.deleted_shape_count == 0);
  assert(sync.missing_shape_count == 0);

  const ShapeRecord* updated_record = store.find_shape(original_shape);
  assert(updated_record != nullptr);
  assert(updated_record->flags == 163);
  assert(updated_record->version == 2);
  assert(updated_record->bbox.lx == 107);
  assert(updated_record->bbox.ly == 20);
  assert(updated_record->bbox.hx == 113);
  assert(updated_record->bbox.hy == 50);

  const ShapeId added_shape = find_shape_by_owner_path(store, OwnerType::kSpecialWireSegment, 0, 0, 1);
  assert(added_shape != 0);
  assert(store.find_shape(added_shape)->bbox.lx == 197);
  assert(store.find_shape(added_shape)->bbox.hy == 30);

  wire->set_wire_state(idb::IdbWiringStatement::kNoShield);
  const auto status_sync = builder.sync_special_net(design, *special_net, store);
  assert(status_sync.ok && status_sync.updated_shape_count == 2);
  assert(store.find_shape(original_shape)->flags == 164);

  using Kind = idb::IdbWireShapeType;
  const Kind kinds[] = {Kind::kNone,   Kind::kRing,     Kind::kPadRing,   Kind::kBlockRing,    Kind::kStripe,  Kind::kFollowPin,
                        Kind::kIoWire, Kind::kCoreWire, Kind::kBlockWire, Kind::kBlockageWire, Kind::kFillWire};
  segment->set_manual_edit(false);
  wire->set_wire_state(idb::IdbWiringStatement::kNone);
  for (uint16_t i = 0; i < std::size(kinds); ++i) {
    segment->set_shape_type(kinds[i]);
    const auto flags_sync = builder.sync_special_net(design, *special_net, store);
    assert(flags_sync.ok);
    assert(store.find_shape(original_shape)->flags == i << 3);
  }
  segment->set_shape_type(Kind::kDrcFill);
  const auto unknown_sync = builder.sync_special_net(design, *special_net, store);
  assert(unknown_sync.ok);
  assert(store.find_shape(original_shape)->flags == 0);
}

void test_geometry_builder_syncs_special_net_vias_incrementally()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting bottom_layer;
  bottom_layer.set_name("M1");
  bottom_layer.set_id(11);
  bottom_layer.set_order(1);
  bottom_layer.set_width(4);
  bottom_layer.set_direction(idb::IdbLayerDirection::kHorizontal);

  idb::IdbLayerCut cut_layer;
  cut_layer.set_name("VIA12");
  cut_layer.set_id(12);
  cut_layer.set_order(2);

  idb::IdbLayerRouting top_layer;
  top_layer.set_name("M2");
  top_layer.set_id(13);
  top_layer.set_order(3);
  top_layer.set_width(6);
  top_layer.set_direction(idb::IdbLayerDirection::kVertical);

  idb::IdbViaMaster via_master;
  via_master.set_name("VIA12");
  via_master.set_type_fixed();
  idb::IdbViaMasterFixed* bottom_fixed = via_master.add_fixed("M1");
  bottom_fixed->set_layer(&bottom_layer);
  bottom_fixed->add_rect(-5, -5, 5, 5);
  idb::IdbViaMasterFixed* cut_fixed = via_master.add_fixed("VIA12");
  cut_fixed->set_layer(&cut_layer);
  cut_fixed->add_rect(-2, -2, 2, 2);
  idb::IdbViaMasterFixed* top_fixed = via_master.add_fixed("M2");
  top_fixed->set_layer(&top_layer);
  top_fixed->add_rect(-6, -6, 6, 6);
  via_master.set_via_shape();

  idb::IdbSpecialNet* special_net = design.get_special_net_list()->add_net("VSS_SYNC_VIA");
  idb::IdbSpecialWire* wire = special_net->get_wire_list()->add_wire();
  idb::IdbSpecialWireSegment* moved_segment = wire->add_segment();
  moved_segment->set_layer(&bottom_layer);
  moved_segment->set_is_via(true);
  idb::IdbVia* moved_via = new idb::IdbVia();
  moved_via->set_instance_reference(&via_master);
  moved_via->set_coordinate(100, 200);
  moved_segment->set_via(moved_via);
  moved_segment->set_bounding_box();

  moved_segment->set_shape_type(idb::IdbWireShapeType::kFollowPin);
  wire->set_wire_state(idb::IdbWiringStatement::kRouted);
  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const std::vector<ShapeId> initial_via_shapes = store.query_owner_name("VSS_SYNC_VIA");
  assert(initial_via_shapes.size() == 3);
  for (auto id : initial_via_shapes) {
    assert(store.find_shape(id)->flags == 41);
  }
  moved_segment->set_manual_edit();
  wire->set_wire_state(idb::IdbWiringStatement::kFixed);
  const OwnerRef via_owner = store.owner_of(initial_via_shapes[0]);
  assert(via_owner.type == OwnerType::kVia);

  const ShapeId moved_shape = find_shape_by_owner_path(store, OwnerType::kVia, via_owner.owner_id, 0, 0, 0, 1U << 30U);
  assert(moved_shape != 0);

  store.clear_delta_events();
  moved_via->set_coordinate(120, 240);
  moved_segment->set_bounding_box();

  idb::IdbSpecialWireSegment* added_segment = wire->add_segment();
  added_segment->set_layer(&bottom_layer);
  added_segment->set_is_via(true);
  idb::IdbVia* added_via = new idb::IdbVia();
  added_via->set_instance_reference(&via_master);
  added_via->set_coordinate(500, 600);
  added_segment->set_via(added_via);
  added_segment->set_bounding_box();

  const GeometrySyncResult sync = builder.sync_special_net(design, *special_net, store);

  assert(sync.ok);
  assert(sync.updated_shape_count == 3);
  assert(sync.added_shape_count == 3);
  assert(sync.deleted_shape_count == 0);
  assert(sync.missing_shape_count == 0);
  assert(store.query_owner(OwnerType::kSpecialWireSegment, 0).empty());
  assert(store.query_owner_name("VSS_SYNC_VIA").size() == 6);

  const ShapeRecord* moved_record = store.find_shape(moved_shape);
  assert(moved_record != nullptr);
  for (auto id : initial_via_shapes) {
    assert(store.find_shape(id)->flags == 170);
  }
  assert(moved_record->version == 2);
  assert(moved_record->layer_id == 12);
  assert(moved_record->bbox.lx == 118);
  assert(moved_record->bbox.hy == 242);

  const ShapeId added_shape = find_shape_by_owner_path(store, OwnerType::kVia, via_owner.owner_id, 0, 1, 0, 1U << 30U);
  assert(added_shape != 0);
  assert(added_shape != moved_shape);
  assert(store.find_shape(added_shape)->bbox.lx == 498);
  assert(store.find_shape(added_shape)->bbox.hy == 602);
  added_via->set_mask({0, 3, 1});
  assert(added_segment->set_via_array({3, 2, 200, 300}));
  auto* polygon = wire->add_segment();
  polygon->set_layer(&bottom_layer);
  polygon->set_polygon({{0, 0}, {100, 0}, {100, 20}, {20, 20}, {20, 100}, {0, 100}});
  polygon->set_mask(2);
  const auto check_array = [&] {
    assert(store.query_owner_name("VSS_SYNC_VIA").size() == 23);
    auto far = find_shape_by_owner_path(store, OwnerType::kVia, via_owner.owner_id, 0, 1, 5, 1U << 30U);
    assert(far && store.owner_of(far).mask == 3 && store.find_shape(far)->bbox.lx == 898 && store.find_shape(far)->bbox.hy == 902);
    auto bottom = find_shape_by_owner_path(store, OwnerType::kVia, via_owner.owner_id, 0, 1, 0, 0);
    assert(bottom && store.owner_of(bottom).mask == 1);
    for (auto id : store.query_owner(OwnerType::kSpecialWireSegment, 0)) {
      auto box = store.find_shape(id)->bbox;
      assert(store.owner_of(id).mask == 2 && (box.hx <= 20 || box.hy <= 20));
    }
  };
  assert(builder.sync_special_net(design, *special_net, store).ok);
  check_array();
  builder.rebuild_from_design(design, layout, store);
  check_array();
}

void test_geometry_builder_syncs_blockage_rects_incrementally()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M1");
  routing_layer.set_id(11);

  idb::IdbRoutingBlockage* blockage = design.get_blockage_list()->add_blockage_routing("M1");
  blockage->set_layer(&routing_layer);
  blockage->add_rect(10, 20, 30, 40);

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const ShapeId original_shape = find_shape_by_owner_path(store, OwnerType::kBlockage, 0, 0, 0);
  assert(original_shape != 0);

  std::vector<idb::IdbRect*> rects = blockage->get_rect_list();
  assert(rects.size() == 1);

  store.clear_delta_events();
  rects[0]->set_rect(12, 22, 34, 44);
  blockage->add_rect(100, 110, 130, 140);

  const GeometrySyncResult update_sync = builder.sync_blockage(design, *blockage, store);

  assert(update_sync.ok);
  assert(update_sync.updated_shape_count == 1);
  assert(update_sync.added_shape_count == 1);
  assert(update_sync.deleted_shape_count == 0);
  assert(update_sync.missing_shape_count == 0);

  const ShapeRecord* updated_record = store.find_shape(original_shape);
  assert(updated_record != nullptr);
  assert(updated_record->version == 2);
  assert(updated_record->layer_id == 11);
  assert(updated_record->bbox.lx == 12);
  assert(updated_record->bbox.ly == 22);
  assert(updated_record->bbox.hx == 34);
  assert(updated_record->bbox.hy == 44);

  const ShapeId added_shape = find_shape_by_owner_path(store, OwnerType::kBlockage, 0, 1, 0);
  assert(added_shape != 0);
  assert(added_shape != original_shape);
  assert(store.find_shape(added_shape)->bbox.lx == 100);
  assert(store.find_shape(added_shape)->bbox.hy == 140);
  assert(store.delta_events().size() == 2);
  assert(store.delta_events()[0].op == GeometryDeltaOp::kUpdate);
  assert(store.delta_events()[0].shape_id == original_shape);
  assert(store.delta_events()[1].op == GeometryDeltaOp::kInsert);
  assert(store.delta_events()[1].shape_id == added_shape);

  store.clear_delta_events();
  rects = blockage->get_rect_list();
  assert(rects.size() == 2);
  rects.pop_back();
  blockage->set_rect_list(rects);

  const GeometrySyncResult delete_sync = builder.sync_blockage(design, *blockage, store);

  assert(delete_sync.ok);
  assert(delete_sync.updated_shape_count == 0);
  assert(delete_sync.added_shape_count == 0);
  assert(delete_sync.deleted_shape_count == 1);
  assert(delete_sync.missing_shape_count == 0);
  assert(store.find_shape(original_shape)->state == ShapeState::kAlive);
  assert(store.find_shape(added_shape)->state == ShapeState::kDeleted);
  assert(store.delta_events().size() == 1);
  assert(store.delta_events()[0].op == GeometryDeltaOp::kDelete);
  assert(store.delta_events()[0].shape_id == added_shape);
}

void test_geometry_builder_syncs_region_boundary_rects_incrementally()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbRegion* region = design.get_region_list()->add_region("region0");
  region->add_boundary(10, 20, 30, 40);

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const ShapeId original_shape = find_shape_by_owner_path(store, OwnerType::kRegion, 0, 0, 0);
  assert(original_shape != 0);

  store.clear_delta_events();
  region->get_boundary()[0]->set_rect(12, 22, 34, 44);
  region->add_boundary(100, 110, 130, 140);

  const GeometrySyncResult update_sync = builder.sync_region(design, *region, store);

  assert(update_sync.ok);
  assert(update_sync.updated_shape_count == 1);
  assert(update_sync.added_shape_count == 1);
  assert(update_sync.deleted_shape_count == 0);
  assert(update_sync.missing_shape_count == 0);

  const ShapeRecord* updated_record = store.find_shape(original_shape);
  assert(updated_record != nullptr);
  assert(updated_record->version == 2);
  assert(updated_record->layer_id == 0);
  assert(updated_record->bbox.lx == 12);
  assert(updated_record->bbox.ly == 22);
  assert(updated_record->bbox.hx == 34);
  assert(updated_record->bbox.hy == 44);

  const ShapeId added_shape = find_shape_by_owner_path(store, OwnerType::kRegion, 0, 1, 0);
  assert(added_shape != 0);
  assert(added_shape != original_shape);
  assert(store.find_shape(added_shape)->bbox.lx == 100);
  assert(store.find_shape(added_shape)->bbox.hy == 140);
  assert(store.delta_events().size() == 2);
  assert(store.delta_events()[0].op == GeometryDeltaOp::kUpdate);
  assert(store.delta_events()[0].shape_id == original_shape);
  assert(store.delta_events()[1].op == GeometryDeltaOp::kInsert);
  assert(store.delta_events()[1].shape_id == added_shape);

  store.clear_delta_events();
  region->get_boundary().pop_back();

  const GeometrySyncResult delete_sync = builder.sync_region(design, *region, store);

  assert(delete_sync.ok);
  assert(delete_sync.updated_shape_count == 0);
  assert(delete_sync.added_shape_count == 0);
  assert(delete_sync.deleted_shape_count == 1);
  assert(delete_sync.missing_shape_count == 0);
  assert(store.find_shape(original_shape)->state == ShapeState::kAlive);
  assert(store.find_shape(added_shape)->state == ShapeState::kDeleted);
  assert(store.delta_events().size() == 1);
  assert(store.delta_events()[0].op == GeometryDeltaOp::kDelete);
  assert(store.delta_events()[0].shape_id == added_shape);
}

void test_geometry_builder_syncs_slot_rects_incrementally()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M1");
  routing_layer.set_id(11);

  idb::IdbSlot* slot = design.get_slot_list()->add_slot();
  slot->set_layer(&routing_layer);
  slot->add_rect(10, 20, 30, 40);

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const ShapeId original_shape = find_shape_by_owner_path(store, OwnerType::kSlot, 0, 0, 0);
  assert(original_shape != 0);

  store.clear_delta_events();
  slot->get_rect_list()[0]->set_rect(12, 22, 34, 44);
  slot->add_rect(100, 110, 130, 140);

  const GeometrySyncResult update_sync = builder.sync_slot(design, *slot, store);

  assert(update_sync.ok);
  assert(update_sync.updated_shape_count == 1);
  assert(update_sync.added_shape_count == 1);
  assert(update_sync.deleted_shape_count == 0);
  assert(update_sync.missing_shape_count == 0);

  const ShapeRecord* updated_record = store.find_shape(original_shape);
  assert(updated_record != nullptr);
  assert(updated_record->version == 2);
  assert(updated_record->layer_id == 11);
  assert(updated_record->bbox.lx == 12);
  assert(updated_record->bbox.ly == 22);
  assert(updated_record->bbox.hx == 34);
  assert(updated_record->bbox.hy == 44);

  const ShapeId added_shape = find_shape_by_owner_path(store, OwnerType::kSlot, 0, 1, 0);
  assert(added_shape != 0);
  assert(added_shape != original_shape);
  assert(store.find_shape(added_shape)->bbox.lx == 100);
  assert(store.find_shape(added_shape)->bbox.hy == 140);
  assert(store.delta_events().size() == 2);
  assert(store.delta_events()[0].op == GeometryDeltaOp::kUpdate);
  assert(store.delta_events()[0].shape_id == original_shape);
  assert(store.delta_events()[1].op == GeometryDeltaOp::kInsert);
  assert(store.delta_events()[1].shape_id == added_shape);

  store.clear_delta_events();
  slot->get_rect_list().pop_back();

  const GeometrySyncResult delete_sync = builder.sync_slot(design, *slot, store);

  assert(delete_sync.ok);
  assert(delete_sync.updated_shape_count == 0);
  assert(delete_sync.added_shape_count == 0);
  assert(delete_sync.deleted_shape_count == 1);
  assert(delete_sync.missing_shape_count == 0);
  assert(store.find_shape(original_shape)->state == ShapeState::kAlive);
  assert(store.find_shape(added_shape)->state == ShapeState::kDeleted);
  assert(store.delta_events().size() == 1);
  assert(store.delta_events()[0].op == GeometryDeltaOp::kDelete);
  assert(store.delta_events()[0].shape_id == added_shape);
}

void test_geometry_builder_syncs_layer_fill_rects_incrementally()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M1");
  routing_layer.set_id(11);

  idb::IdbFillLayer* fill_layer = design.get_fill_list()->add_fill_layer(&routing_layer);
  fill_layer->add_rect(10, 20, 30, 40);

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const ShapeId original_shape = find_shape_by_owner_path(store, OwnerType::kFill, 0, 0, 0);
  assert(original_shape != 0);

  store.clear_delta_events();
  fill_layer->get_rect_list()[0]->set_rect(12, 22, 34, 44);
  fill_layer->add_rect(100, 110, 130, 140);

  idb::IdbFill* fill = design.get_fill_list()->get_fill_list()[0];
  const GeometrySyncResult update_sync = builder.sync_fill(design, *fill, store);

  assert(update_sync.ok);
  assert(update_sync.updated_shape_count == 1);
  assert(update_sync.added_shape_count == 1);
  assert(update_sync.deleted_shape_count == 0);
  assert(update_sync.missing_shape_count == 0);

  const ShapeRecord* updated_record = store.find_shape(original_shape);
  assert(updated_record != nullptr);
  assert(updated_record->version == 2);
  assert(updated_record->layer_id == 11);
  assert(updated_record->bbox.lx == 12);
  assert(updated_record->bbox.ly == 22);
  assert(updated_record->bbox.hx == 34);
  assert(updated_record->bbox.hy == 44);

  const ShapeId added_shape = find_shape_by_owner_path(store, OwnerType::kFill, 0, 1, 0);
  assert(added_shape != 0);
  assert(added_shape != original_shape);
  assert(store.find_shape(added_shape)->bbox.lx == 100);
  assert(store.find_shape(added_shape)->bbox.hy == 140);
  assert(store.delta_events().size() == 2);
  assert(store.delta_events()[0].op == GeometryDeltaOp::kUpdate);
  assert(store.delta_events()[0].shape_id == original_shape);
  assert(store.delta_events()[1].op == GeometryDeltaOp::kInsert);
  assert(store.delta_events()[1].shape_id == added_shape);

  store.clear_delta_events();
  fill_layer->get_rect_list().pop_back();

  const GeometrySyncResult delete_sync = builder.sync_fill(design, *fill, store);

  assert(delete_sync.ok);
  assert(delete_sync.updated_shape_count == 0);
  assert(delete_sync.added_shape_count == 0);
  assert(delete_sync.deleted_shape_count == 1);
  assert(delete_sync.missing_shape_count == 0);
  assert(store.find_shape(original_shape)->state == ShapeState::kAlive);
  assert(store.find_shape(added_shape)->state == ShapeState::kDeleted);
  assert(store.delta_events().size() == 1);
  assert(store.delta_events()[0].op == GeometryDeltaOp::kDelete);
  assert(store.delta_events()[0].shape_id == added_shape);
}

void test_geometry_builder_rebuilds_def_rect_and_wire_shapes()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M1");
  routing_layer.set_id(11);
  routing_layer.set_width(4);
  routing_layer.set_direction(idb::IdbLayerDirection::kHorizontal);

  idb::IdbNet* net = design.get_net_list()->add_net("n0");
  net->set_id(101);
  idb::IdbRegularWireSegment* regular_segment = net->get_wire_list()->add_wire()->add_segment();
  regular_segment->set_layer(&routing_layer);
  regular_segment->set_layer_name("M1");
  regular_segment->add_point(0, 50);
  regular_segment->add_point(20, 50);

  idb::IdbSpecialNet* special_net = design.get_special_net_list()->add_net("VDD");
  idb::IdbSpecialWireSegment* special_segment = special_net->get_wire_list()->add_wire()->add_segment();
  special_segment->set_layer(&routing_layer);
  special_segment->set_route_width(6);
  special_segment->set_shape_type(idb::IdbWireShapeType::kStripe);
  special_segment->add_point(100, 10);
  special_segment->add_point(100, 40);
  special_segment->set_bounding_box();

  idb::IdbRoutingBlockage* blockage = design.get_blockage_list()->add_blockage_routing("M1");
  blockage->set_layer(&routing_layer);
  blockage->add_rect(1, 2, 3, 4);

  idb::IdbFillLayer* fill_layer = design.get_fill_list()->add_fill_layer(&routing_layer);
  fill_layer->add_rect(5, 6, 7, 8);

  idb::IdbSlot* slot = design.get_slot_list()->add_slot();
  slot->set_layer(&routing_layer);
  slot->add_rect(9, 10, 11, 12);

  idb::IdbRegion* region = design.get_region_list()->add_region("region0");
  region->add_boundary(13, 14, 15, 16);

  idb::IdbPin* pin = design.get_io_pin_list()->add_pin_list("io0");
  pin->set_id(201);
  pin->set_as_io();
  pin->set_location(30, 40);
  idb::IdbTerm* term = pin->set_term();
  term->set_name("io0");
  term->set_placement_status_fix();
  term->set_bounding_box(0, 0, 5, 5);
  idb::IdbPort* port = term->add_port();
  idb::IdbLayerShape* pin_shape = port->add_layer_shape();
  pin_shape->set_layer(&routing_layer);
  pin_shape->add_rect(0, 0, 5, 5);
  pin->set_bounding_box();

  GeometryStore store;
  GeometryBuilder builder;
  const GeometryBuildResult result = builder.rebuild_from_design(design, layout, store);

  assert(result.net_wire_shape_count == 1);
  assert(result.special_net_wire_shape_count == 1);
  assert(result.blockage_shape_count == 1);
  assert(result.fill_shape_count == 1);
  assert(result.slot_shape_count == 1);
  assert(result.region_shape_count == 1);
  assert(result.pin_shape_count == 1);

  const std::vector<ShapeId> net_shapes = store.query_owner(OwnerType::kNetWireSegment, 101);
  const std::vector<ShapeId> special_shapes = store.query_owner(OwnerType::kSpecialWireSegment, 0);
  const std::vector<ShapeId> blockage_shapes = store.query_owner(OwnerType::kBlockage, 0);
  const std::vector<ShapeId> fill_shapes = store.query_owner(OwnerType::kFill, 0);
  const std::vector<ShapeId> slot_shapes = store.query_owner(OwnerType::kSlot, 0);
  const std::vector<ShapeId> region_shapes = store.query_owner(OwnerType::kRegion, 0);
  const std::vector<ShapeId> pin_shapes = store.query_owner(OwnerType::kIoPinPortShape, 201);

  assert(net_shapes.size() == 1);
  assert(special_shapes.size() == 1);
  assert(blockage_shapes.size() == 1);
  assert(fill_shapes.size() == 1);
  assert(slot_shapes.size() == 1);
  assert(region_shapes.size() == 1);
  assert(pin_shapes.size() == 1);

  assert(store.find_shape(net_shapes[0])->layer_id == 11);
  assert(store.find_shape(net_shapes[0])->bbox.lx == -2);
  assert(store.find_shape(net_shapes[0])->bbox.hy == 52);
  assert(store.owner_of(net_shapes[0]).path0 == 0);
  assert(store.owner_of(net_shapes[0]).path1 == 0);

  assert(store.find_shape(special_shapes[0])->layer_id == 11);
  assert(store.find_shape(special_shapes[0])->bbox.lx == 97);
  assert(store.find_shape(special_shapes[0])->bbox.hy == 40);
  assert(store.owner_of(special_shapes[0]).path0 == 0);
  assert(store.owner_of(special_shapes[0]).path1 == 0);

  assert(store.find_shape(blockage_shapes[0])->bbox.ly == 2);
  assert(store.find_shape(fill_shapes[0])->bbox.hx == 7);
  assert(store.find_shape(slot_shapes[0])->bbox.lx == 9);
  assert(store.find_shape(region_shapes[0])->layer_id == 0);
  assert(store.find_shape(pin_shapes[0])->layer_id == 11);
  assert(store.find_shape(pin_shapes[0])->bbox.lx == 30);
  assert(store.find_shape(pin_shapes[0])->bbox.hy == 45);

  GeometryNameQuery name_query;
  const std::vector<ShapeId> queried_net_shapes = name_query.query_net_name(design, store, "n0");
  const std::vector<ShapeId> queried_special_shapes = name_query.query_net_name(design, store, "VDD");
  const std::vector<ShapeId> offline_net_shapes = store.query_owner_name("n0");
  const std::vector<ShapeId> offline_special_shapes = store.query_owner_name("VDD");
  const std::vector<ShapeId> offline_pin_shapes = store.query_owner_name("io0");
  const std::vector<ShapeId> offline_region_shapes = store.query_owner_name("region0");

  assert(queried_net_shapes.size() == 1);
  assert(queried_net_shapes[0] == net_shapes[0]);
  assert(queried_special_shapes.size() == 1);
  assert(queried_special_shapes[0] == special_shapes[0]);
  assert(offline_net_shapes.size() == 1);
  assert(offline_net_shapes[0] == net_shapes[0]);
  assert(offline_special_shapes.size() == 1);
  assert(offline_special_shapes[0] == special_shapes[0]);
  assert(offline_pin_shapes.size() == 1);
  assert(offline_pin_shapes[0] == pin_shapes[0]);
  assert(offline_region_shapes.size() == 1);
  assert(offline_region_shapes[0] == region_shapes[0]);
}

void test_geometry_builder_rebuilds_and_syncs_regular_net_patch_shape_at_route_origin()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M1");
  routing_layer.set_id(11);

  idb::IdbNet* net = design.get_net_list()->add_net("patch_net");
  net->set_id(102);
  idb::IdbRegularWireSegment* patch_segment = net->get_wire_list()->add_wire()->add_segment();
  patch_segment->set_layer(&routing_layer);
  patch_segment->set_layer_name("M1");
  patch_segment->add_point(100, 200);
  patch_segment->set_is_rect(true);
  patch_segment->set_delta_rect(0, 0, 20, 10);

  GeometryStore store;
  GeometryBuilder builder;
  const GeometryBuildResult rebuild_result = builder.rebuild_from_design(design, layout, store);

  assert(rebuild_result.net_wire_shape_count == 1);
  const ShapeId patch_shape = find_shape_by_owner_path(store, OwnerType::kNetWireSegment, 102, 0, 0);
  assert(patch_shape != 0);
  const ShapeRecord* patch_record = store.find_shape(patch_shape);
  assert(patch_record != nullptr);
  assert(patch_record->bbox.lx == 100);
  assert(patch_record->bbox.ly == 200);
  assert(patch_record->bbox.hx == 120);
  assert(patch_record->bbox.hy == 210);

  store.clear_delta_events();
  patch_segment->get_point_start()->set_xy(300, 400);
  const GeometrySyncResult sync_result = builder.sync_net(design, *net, store);

  assert(sync_result.ok);
  assert(sync_result.updated_shape_count == 1);
  assert(sync_result.added_shape_count == 0);
  assert(sync_result.deleted_shape_count == 0);
  const ShapeRecord* updated_patch_record = store.find_shape(patch_shape);
  assert(updated_patch_record != nullptr);
  assert(updated_patch_record->bbox.lx == 300);
  assert(updated_patch_record->bbox.ly == 400);
  assert(updated_patch_record->bbox.hx == 320);
  assert(updated_patch_record->bbox.hy == 410);
}

void test_geometry_builder_rebuilds_wire_vias_and_instance_obs_shapes()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting bottom_layer;
  bottom_layer.set_name("M1");
  bottom_layer.set_id(11);
  bottom_layer.set_order(1);
  bottom_layer.set_width(4);
  bottom_layer.set_direction(idb::IdbLayerDirection::kHorizontal);

  idb::IdbLayerCut cut_layer;
  cut_layer.set_name("VIA12");
  cut_layer.set_id(12);
  cut_layer.set_order(2);

  idb::IdbLayerRouting top_layer;
  top_layer.set_name("M2");
  top_layer.set_id(13);
  top_layer.set_order(3);
  top_layer.set_width(6);
  top_layer.set_direction(idb::IdbLayerDirection::kVertical);

  idb::IdbViaMaster via_master;
  via_master.set_name("VIA12");
  via_master.set_type_fixed();
  idb::IdbViaMasterFixed* bottom_fixed = via_master.add_fixed("M1");
  bottom_fixed->set_layer(&bottom_layer);
  bottom_fixed->add_rect(-5, -5, 5, 5);
  idb::IdbViaMasterFixed* cut_fixed = via_master.add_fixed("VIA12");
  cut_fixed->set_layer(&cut_layer);
  cut_fixed->add_rect(-2, -2, 2, 2);
  idb::IdbViaMasterFixed* top_fixed = via_master.add_fixed("M2");
  top_fixed->set_layer(&top_layer);
  top_fixed->add_rect(-6, -6, 6, 6);
  via_master.set_via_shape();

  idb::IdbNet* net = design.get_net_list()->add_net("n_via");
  net->set_id(301);
  idb::IdbRegularWireSegment* regular_via_segment = net->get_wire_list()->add_wire()->add_segment();
  regular_via_segment->set_layer(&bottom_layer);
  regular_via_segment->set_layer_name("M1");
  regular_via_segment->set_is_via(true);
  idb::IdbVia* regular_via = new idb::IdbVia();
  regular_via->set_instance_reference(&via_master);
  regular_via->set_coordinate(100, 200);
  regular_via_segment->set_via(regular_via);

  idb::IdbSpecialNet* special_net = design.get_special_net_list()->add_net("VSS");
  idb::IdbSpecialWireSegment* special_via_segment = special_net->get_wire_list()->add_wire()->add_segment();
  special_via_segment->set_layer(&bottom_layer);
  special_via_segment->set_is_via(true);
  idb::IdbVia* special_via = new idb::IdbVia();
  special_via->set_instance_reference(&via_master);
  special_via->set_coordinate(300, 400);
  special_via_segment->set_via(special_via);
  special_via_segment->set_bounding_box();

  idb::IdbVia* fill_via_template = new idb::IdbVia();
  fill_via_template->set_instance_reference(&via_master);
  idb::IdbFillVia* fill_via = design.get_fill_list()->add_fill_via(fill_via_template);
  fill_via->add_coordinate(500, 600);

  idb::IdbPin* pin = design.get_io_pin_list()->add_pin_list("io_via");
  pin->set_id(501);
  idb::IdbVia* pin_via = new idb::IdbVia();
  pin_via->set_instance_reference(&via_master);
  pin_via->set_coordinate(700, 800);
  pin->get_via_list().push_back(pin_via);

  idb::IdbCellMaster master;
  master.set_name("obs_master");
  master.set_width(40);
  master.set_height(20);
  idb::IdbObs* obs = master.add_obs();
  idb::IdbObsLayer* obs_layer = obs->add_obs_layer();
  obs_layer->get_shape()->set_layer(&top_layer);
  obs_layer->get_shape()->add_rect(1, 2, 9, 12);

  idb::IdbInstance* instance = design.get_instance_list()->add_instance("u_obs");
  instance->set_id(401);
  instance->set_cell_master(&master);
  instance->set_status_placed();
  instance->set_coodinate(1000, 2000);

  // An export may also be used for a read-only edit preview.
  // Leave the IDB's cached obstruction list deliberately empty.
  for (auto* cached_shape : instance->get_obs_box_list()) {
    delete cached_shape;
  }
  instance->get_obs_box_list().clear();

  GeometryStore store;
  GeometryBuilder builder;
  const GeometryBuildResult result = builder.rebuild_from_design(design, layout, store);

  assert(instance->get_obs_box_list().empty());
  const std::map<OwnerType, uint64_t> owner_counts = store.count_alive_shapes_by_owner_type();
  assert(owner_counts.contains(OwnerType::kVia));
  assert(owner_counts.at(OwnerType::kVia) == 9);
  assert(owner_counts.contains(OwnerType::kObs));
  assert(owner_counts.at(OwnerType::kObs) == 1);
  assert(owner_counts.contains(OwnerType::kFill));
  assert(owner_counts.at(OwnerType::kFill) == 3);
  assert(result.via_shape_count == 9);
  assert(result.fill_shape_count == 3);
  assert(result.shape_count >= 6);

  const std::vector<ShapeId> regular_via_shapes = store.query_owner_name("n_via");
  const std::vector<ShapeId> special_via_shapes = store.query_owner_name("VSS");
  const std::vector<ShapeId> pin_via_shapes = store.query_owner_name("io_via");
  const std::vector<ShapeId> instance_shapes = store.query_owner_name("u_obs");

  assert(regular_via_shapes.size() == 3);
  assert(special_via_shapes.size() == 3);
  assert(pin_via_shapes.size() == 3);
  assert(instance_shapes.size() == 2);

  const OwnerRef regular_via_owner = store.owner_of(regular_via_shapes[0]);
  const OwnerRef special_via_owner = store.owner_of(special_via_shapes[0]);
  const OwnerRef pin_via_owner = store.owner_of(pin_via_shapes[0]);
  const ShapeId regular_via_bottom_shape = find_shape_by_owner_path(store, OwnerType::kVia, regular_via_owner.owner_id, 0, 0, 0, 0);
  const ShapeId regular_via_cut_shape = find_shape_by_owner_path(store, OwnerType::kVia, regular_via_owner.owner_id, 0, 0, 0, 1U << 30U);
  const ShapeId regular_via_top_shape = find_shape_by_owner_path(store, OwnerType::kVia, regular_via_owner.owner_id, 0, 0, 0, 2U << 30U);
  const ShapeId special_via_cut_shape = find_shape_by_owner_path(store, OwnerType::kVia, special_via_owner.owner_id, 0, 0, 0, 1U << 30U);
  const ShapeId pin_via_cut_shape = find_shape_by_owner_path(store, OwnerType::kVia, pin_via_owner.owner_id, 0, 0, 0, 1U << 30U);
  const ShapeRecord* regular_via_bottom_record = store.find_shape(regular_via_bottom_shape);
  const ShapeRecord* regular_via_record = store.find_shape(regular_via_cut_shape);
  const ShapeRecord* regular_via_top_record = store.find_shape(regular_via_top_shape);
  const ShapeRecord* special_via_record = store.find_shape(special_via_cut_shape);
  const ShapeRecord* pin_via_record = store.find_shape(pin_via_cut_shape);
  assert(regular_via_bottom_shape != 0);
  assert(regular_via_cut_shape != 0);
  assert(regular_via_top_shape != 0);
  assert(special_via_cut_shape != 0);
  assert(pin_via_cut_shape != 0);
  assert(regular_via_bottom_record != nullptr);
  assert(regular_via_record != nullptr);
  assert(regular_via_top_record != nullptr);
  assert(special_via_record != nullptr);
  assert(pin_via_record != nullptr);
  assert(regular_via_bottom_record->layer_id == 11);
  assert(regular_via_bottom_record->bbox.lx == 95);
  assert(regular_via_bottom_record->bbox.hy == 205);
  assert(regular_via_record->layer_id == 12);
  assert(regular_via_record->bbox.lx == 98);
  assert(regular_via_record->bbox.hy == 202);
  assert(regular_via_top_record->layer_id == 13);
  assert(regular_via_top_record->bbox.lx == 94);
  assert(regular_via_top_record->bbox.hy == 206);
  assert(regular_via_owner.type == OwnerType::kVia);
  assert(regular_via_owner.name_id != 0);
  assert(local_name_by_id(store, regular_via_owner.name_id) == "via:VIA12 master:VIA12 type:fixed bottom:M1 cut:VIA12 top:M2");
  assert(special_via_record->layer_id == 12);
  assert(special_via_record->bbox.lx == 298);
  assert(special_via_record->bbox.hy == 402);
  assert(special_via_owner.name_id != 0);
  assert(local_name_by_id(store, special_via_owner.name_id) == "via:VIA12 master:VIA12 type:fixed bottom:M1 cut:VIA12 top:M2");
  assert(pin_via_record->layer_id == 12);
  assert(pin_via_record->bbox.lx == 698);
  assert(pin_via_record->bbox.hy == 802);
  assert(pin_via_owner.type == OwnerType::kVia);
  assert(pin_via_owner.name_id != 0);
  assert(local_name_by_id(store, pin_via_owner.name_id) == "via:VIA12 master:VIA12 type:fixed bottom:M1 cut:VIA12 top:M2");

  const std::vector<ShapeId> fill_shapes = store.query_owner(OwnerType::kFill, 0);
  assert(fill_shapes.size() == 3);
  const ShapeId fill_via_bottom_shape = find_shape_by_owner_path(store, OwnerType::kFill, 0, 0, 0, 0, 0);
  const ShapeId fill_via_cut_shape = find_shape_by_owner_path(store, OwnerType::kFill, 0, 0, 0, 0, 1U << 30U);
  const ShapeId fill_via_top_shape = find_shape_by_owner_path(store, OwnerType::kFill, 0, 0, 0, 0, 2U << 30U);
  const ShapeRecord* fill_via_bottom_record = store.find_shape(fill_via_bottom_shape);
  const ShapeRecord* fill_via_record = store.find_shape(fill_via_cut_shape);
  const ShapeRecord* fill_via_top_record = store.find_shape(fill_via_top_shape);
  assert(fill_via_bottom_shape != 0);
  assert(fill_via_cut_shape != 0);
  assert(fill_via_top_shape != 0);
  assert(fill_via_bottom_record != nullptr);
  assert(fill_via_record != nullptr);
  assert(fill_via_top_record != nullptr);
  assert(fill_via_bottom_record->layer_id == 11);
  assert(fill_via_bottom_record->bbox.lx == 495);
  assert(fill_via_bottom_record->bbox.hy == 605);
  assert(fill_via_record->layer_id == 12);
  assert(fill_via_record->bbox.lx == 498);
  assert(fill_via_record->bbox.hy == 602);
  assert(fill_via_top_record->layer_id == 13);
  assert(fill_via_top_record->bbox.lx == 494);
  assert(fill_via_top_record->bbox.hy == 606);
  assert(store.owner_of(fill_via_cut_shape).type == OwnerType::kFill);
  assert(store.owner_of(fill_via_cut_shape).path0 == 0);
  assert(store.owner_of(fill_via_cut_shape).name_id != 0);

  store.clear_delta_events();
  fill_via->get_coordinate_list()[0]->set_xy(520, 620);
  const GeometrySyncResult fill_sync = builder.sync_fill(design, *design.get_fill_list()->get_fill_list()[0], store);
  assert(fill_sync.ok);
  assert(fill_sync.updated_shape_count == 3);
  assert(fill_sync.added_shape_count == 0);
  assert(fill_sync.deleted_shape_count == 0);
  assert(fill_sync.missing_shape_count == 0);
  const ShapeRecord* updated_fill_via_record = store.find_shape(fill_via_cut_shape);
  assert(updated_fill_via_record != nullptr);
  assert(updated_fill_via_record->version == 2);
  assert(updated_fill_via_record->bbox.lx == 518);
  assert(updated_fill_via_record->bbox.hy == 622);

  const std::vector<ShapeId> obs_shapes = store.query_owner(OwnerType::kObs, 401);
  assert(obs_shapes.size() == 1);
  assert(store.find_shape(obs_shapes[0])->layer_id == 13);
  assert(store.find_shape(obs_shapes[0])->bbox.lx == 1001);
  assert(store.find_shape(obs_shapes[0])->bbox.ly == 2002);
  assert(store.find_shape(obs_shapes[0])->bbox.hx == 1009);
  assert(store.find_shape(obs_shapes[0])->bbox.hy == 2012);
}

void test_geometry_edit_applier_moves_regular_net_wire_segment_back_to_idb()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M1");
  routing_layer.set_id(11);
  routing_layer.set_width(4);
  routing_layer.set_direction(idb::IdbLayerDirection::kHorizontal);

  idb::IdbNet* net = design.get_net_list()->add_net("n0");
  net->set_id(101);
  idb::IdbRegularWireSegment* segment = net->get_wire_list()->add_wire()->add_segment();
  segment->set_layer(&routing_layer);
  segment->set_layer_name("M1");
  segment->add_point(0, 50);
  segment->add_point(20, 50);

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const std::vector<ShapeId> net_shapes = store.query_owner(OwnerType::kNetWireSegment, 101);
  assert(net_shapes.size() == 1);

  GeometryEditCommand command;
  command.command_id = 801;
  command.shape_id = net_shapes[0];
  command.expected_version = 1;
  command.op = GeometryEditOp::kMoveShape;
  command.requested_bbox = Rect32{8, 58, 32, 62};

  GeometryEditApplier applier;
  const GeometryEditResult result = applier.apply_edit(command, design, store);

  assert(result.command_id == 801);
  assert(result.shape_id == net_shapes[0]);
  assert(result.status == GeometryEditStatus::kAccepted);
  assert(result.new_version == 2);
  assert(result.committed_bbox.lx == 8);
  assert(result.committed_bbox.ly == 58);
  assert(result.committed_bbox.hx == 32);
  assert(result.committed_bbox.hy == 62);

  assert(segment->get_point_start()->get_x() == 10);
  assert(segment->get_point_start()->get_y() == 60);
  assert(segment->get_point_second()->get_x() == 30);
  assert(segment->get_point_second()->get_y() == 60);

  idb::IdbRect segment_rect = segment->get_segment_rect();
  assert(segment_rect.get_low_x() == 8);
  assert(segment_rect.get_low_y() == 58);
  assert(segment_rect.get_high_x() == 32);
  assert(segment_rect.get_high_y() == 62);
  assert(store.find_shape(net_shapes[0])->bbox.lx == 8);
  assert(store.find_shape(net_shapes[0])->bbox.hy == 62);
  assert(store.delta_events().back().command_id == 801);
}

void test_ndr_edit_preserves_point_order_and_extensions()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);
  idb::IdbLayerRouting layer;
  layer.set_name("M1");
  layer.set_id(11);
  layer.set_width(4);
  auto& rule = design.get_non_default_rules()["wide"];
  rule.name = "wide";
  rule.layers.push_back({"M1", 8, {}, {}, 7});
  auto* net = design.get_net_list()->add_net("n");
  net->set_id(101);
  net->set_non_default_rule_name("wide");
  auto* segment = net->get_wire_list()->add_wire()->add_segment();
  segment->set_layer(&layer);
  segment->add_flush_point(20, 50, 0);
  segment->add_point(10, 50);
  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);
  GeometryEditCommand command;
  command.shape_id = store.query_owner(OwnerType::kNetWireSegment, 101).at(0);
  assert(store.find_shape(command.shape_id)->bbox.lx == 3);
  command.expected_version = 1;
  command.op = GeometryEditOp::kResizeRect;
  command.requested_bbox = Rect32{3, 46, 40, 54};
  GeometryEditApplier applier;
  const auto result = applier.apply_edit(command, design, store);
  assert(result.status == GeometryEditStatus::kAccepted);
  assert(segment->get_point_start()->get_x() == 40 && segment->get_point_second()->get_x() == 10);
  assert(result.committed_bbox.lx == 3 && result.committed_bbox.hx == 40);
  // Direct database clients can also build polylines without going through DEF.
  auto* polyline = net->get_wire_list()->find_wire(0)->add_segment();
  polyline->set_layer(&layer);
  polyline->add_point(40, 20);
  polyline->add_point(80, 20);
  polyline->add_point(80, 40);
  polyline->add_virtual_point(90, 40);
  GeometryStore rebuilt;
  builder.rebuild_from_design(design, layout, rebuilt);
  const auto ids = rebuilt.query_owner(OwnerType::kNetWireSegment, 101);
  assert(ids.size() == 3);
  const auto vertical = find_shape_by_owner_path(rebuilt, OwnerType::kNetWireSegment, 101, 0, 1, 1, 0);
  const auto* shape = rebuilt.find_shape(vertical);
  assert(shape && shape->bbox.lx == 76 && shape->bbox.hx == 84 && shape->bbox.ly == 13 && shape->bbox.hy == 47);
}

void test_geometry_edit_applier_resizes_regular_net_wire_segment_back_to_idb()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M1");
  routing_layer.set_id(11);
  routing_layer.set_width(4);
  routing_layer.set_direction(idb::IdbLayerDirection::kHorizontal);

  idb::IdbNet* net = design.get_net_list()->add_net("n0");
  net->set_id(101);
  idb::IdbRegularWireSegment* segment = net->get_wire_list()->add_wire()->add_segment();
  segment->set_layer(&routing_layer);
  segment->set_layer_name("M1");
  segment->add_point(0, 50);
  segment->add_point(20, 50);

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const std::vector<ShapeId> net_shapes = store.query_owner(OwnerType::kNetWireSegment, 101);
  assert(net_shapes.size() == 1);

  GeometryEditCommand command;
  command.command_id = 804;
  command.shape_id = net_shapes[0];
  command.expected_version = 1;
  command.op = GeometryEditOp::kResizeRect;
  command.requested_bbox = Rect32{-2, 48, 42, 52};

  GeometryEditApplier applier;
  const GeometryEditResult result = applier.apply_edit(command, design, store);

  assert(result.command_id == 804);
  assert(result.shape_id == net_shapes[0]);
  assert(result.status == GeometryEditStatus::kAccepted);
  assert(result.new_version == 2);
  assert(result.committed_bbox.lx == -2);
  assert(result.committed_bbox.ly == 48);
  assert(result.committed_bbox.hx == 42);
  assert(result.committed_bbox.hy == 52);

  assert(segment->get_point_start()->get_x() == 0);
  assert(segment->get_point_start()->get_y() == 50);
  assert(segment->get_point_second()->get_x() == 40);
  assert(segment->get_point_second()->get_y() == 50);

  idb::IdbRect segment_rect = segment->get_segment_rect();
  assert(segment_rect.get_low_x() == -2);
  assert(segment_rect.get_low_y() == 48);
  assert(segment_rect.get_high_x() == 42);
  assert(segment_rect.get_high_y() == 52);
  assert(store.find_shape(net_shapes[0])->bbox.hx == 42);
  assert(store.delta_events().back().command_id == 804);
}

void test_geometry_edit_applier_moves_special_net_wire_segment_back_to_idb()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M1");
  routing_layer.set_id(11);
  routing_layer.set_width(4);
  routing_layer.set_direction(idb::IdbLayerDirection::kVertical);

  idb::IdbSpecialNet* special_net = design.get_special_net_list()->add_net("VDD");
  idb::IdbSpecialWireSegment* segment = special_net->get_wire_list()->add_wire()->add_segment();
  segment->set_layer(&routing_layer);
  segment->set_route_width(6);
  segment->set_shape_type(idb::IdbWireShapeType::kStripe);
  segment->add_point(100, 10);
  segment->add_point(100, 40);
  segment->set_bounding_box();

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const std::vector<ShapeId> net_shapes = store.query_owner(OwnerType::kSpecialWireSegment, 0);
  assert(net_shapes.size() == 1);

  GeometryEditCommand command;
  command.command_id = 802;
  command.shape_id = net_shapes[0];
  command.expected_version = 1;
  command.op = GeometryEditOp::kMoveShape;
  command.requested_bbox = Rect32{107, 25, 113, 55};

  GeometryEditApplier applier;
  const GeometryEditResult result = applier.apply_edit(command, design, store);

  assert(result.command_id == 802);
  assert(result.shape_id == net_shapes[0]);
  assert(result.status == GeometryEditStatus::kAccepted);
  assert(result.new_version == 2);
  assert(result.committed_bbox.lx == 107);
  assert(result.committed_bbox.ly == 25);
  assert(result.committed_bbox.hx == 113);
  assert(result.committed_bbox.hy == 55);

  assert(segment->get_point_start()->get_x() == 110);
  assert(segment->get_point_start()->get_y() == 25);
  assert(segment->get_point_second()->get_x() == 110);
  assert(segment->get_point_second()->get_y() == 55);
  assert(segment->get_bounding_box()->get_low_x() == 107);
  assert(segment->get_bounding_box()->get_high_y() == 55);
  assert(store.find_shape(net_shapes[0])->bbox.lx == 107);
  assert(store.find_shape(net_shapes[0])->bbox.hy == 55);
  assert(store.delta_events().back().command_id == 802);
}

void test_geometry_edit_applier_resizes_special_net_wire_segment_back_to_idb()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M1");
  routing_layer.set_id(11);
  routing_layer.set_width(4);
  routing_layer.set_direction(idb::IdbLayerDirection::kVertical);

  idb::IdbSpecialNet* special_net = design.get_special_net_list()->add_net("VDD");
  idb::IdbSpecialWireSegment* segment = special_net->get_wire_list()->add_wire()->add_segment();
  segment->set_layer(&routing_layer);
  segment->set_route_width(6);
  segment->set_shape_type(idb::IdbWireShapeType::kStripe);
  segment->add_point(100, 10);
  segment->add_point(100, 40);
  segment->set_bounding_box();

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const std::vector<ShapeId> net_shapes = store.query_owner(OwnerType::kSpecialWireSegment, 0);
  assert(net_shapes.size() == 1);

  GeometryEditCommand command;
  command.command_id = 805;
  command.shape_id = net_shapes[0];
  command.expected_version = 1;
  command.op = GeometryEditOp::kResizeRect;
  command.requested_bbox = Rect32{97, 5, 103, 70};

  GeometryEditApplier applier;
  const GeometryEditResult result = applier.apply_edit(command, design, store);

  assert(result.command_id == 805);
  assert(result.shape_id == net_shapes[0]);
  assert(result.status == GeometryEditStatus::kAccepted);
  assert(result.new_version == 2);
  assert(result.committed_bbox.lx == 97);
  assert(result.committed_bbox.ly == 5);
  assert(result.committed_bbox.hx == 103);
  assert(result.committed_bbox.hy == 70);

  assert(segment->get_point_start()->get_x() == 100);
  assert(segment->get_point_start()->get_y() == 5);
  assert(segment->get_point_second()->get_x() == 100);
  assert(segment->get_point_second()->get_y() == 70);
  assert(segment->get_bounding_box()->get_low_y() == 5);
  assert(segment->get_bounding_box()->get_high_y() == 70);
  assert(store.find_shape(net_shapes[0])->bbox.hy == 70);
  assert(store.delta_events().back().command_id == 805);
}

void test_geometry_edit_applier_resizes_short_horizontal_special_wire_by_points()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M1");
  routing_layer.set_id(11);
  routing_layer.set_width(4);
  routing_layer.set_direction(idb::IdbLayerDirection::kHorizontal);

  idb::IdbSpecialNet* special_net = design.get_special_net_list()->add_net("VDD_SHORT");
  idb::IdbSpecialWireSegment* segment = special_net->get_wire_list()->add_wire()->add_segment();
  segment->set_layer(&routing_layer);
  segment->set_route_width(6);
  segment->set_shape_type(idb::IdbWireShapeType::kStripe);
  segment->add_point(100, 50);
  segment->add_point(102, 50);
  segment->set_bounding_box();

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const std::vector<ShapeId> net_shapes = store.query_owner(OwnerType::kSpecialWireSegment, 0);
  assert(net_shapes.size() == 1);
  assert(store.find_shape(net_shapes[0])->bbox.lx == 100);
  assert(store.find_shape(net_shapes[0])->bbox.ly == 47);
  assert(store.find_shape(net_shapes[0])->bbox.hx == 102);
  assert(store.find_shape(net_shapes[0])->bbox.hy == 53);

  GeometryEditCommand command;
  command.command_id = 806;
  command.shape_id = net_shapes[0];
  command.expected_version = 1;
  command.op = GeometryEditOp::kResizeRect;
  command.requested_bbox = Rect32{90, 47, 110, 53};

  GeometryEditApplier applier;
  const GeometryEditResult result = applier.apply_edit(command, design, store);

  assert(result.command_id == 806);
  assert(result.status == GeometryEditStatus::kAccepted);
  assert(result.committed_bbox.lx == 90);
  assert(result.committed_bbox.ly == 47);
  assert(result.committed_bbox.hx == 110);
  assert(result.committed_bbox.hy == 53);

  assert(segment->get_point_start()->get_x() == 90);
  assert(segment->get_point_start()->get_y() == 50);
  assert(segment->get_point_second()->get_x() == 110);
  assert(segment->get_point_second()->get_y() == 50);
  assert(segment->get_bounding_box()->get_low_x() == 90);
  assert(segment->get_bounding_box()->get_high_x() == 110);
  assert(store.find_shape(net_shapes[0])->bbox.hx == 110);
  assert(store.delta_events().back().command_id == 806);
}

void test_geometry_edit_applier_updates_blockage_rect_back_to_idb()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M1");
  routing_layer.set_id(11);

  idb::IdbRoutingBlockage* blockage = design.get_blockage_list()->add_blockage_routing("M1");
  blockage->set_layer(&routing_layer);
  blockage->add_rect(10, 20, 30, 40);

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const std::vector<ShapeId> blockage_shapes = store.query_owner(OwnerType::kBlockage, 0);
  assert(blockage_shapes.size() == 1);

  GeometryEditCommand command;
  command.command_id = 803;
  command.shape_id = blockage_shapes[0];
  command.expected_version = 1;
  command.op = GeometryEditOp::kResizeRect;
  command.requested_bbox = Rect32{12, 22, 44, 66};

  GeometryEditApplier applier;
  const GeometryEditResult result = applier.apply_edit(command, design, store);

  assert(result.command_id == 803);
  assert(result.shape_id == blockage_shapes[0]);
  assert(result.status == GeometryEditStatus::kAccepted);
  assert(result.new_version == 2);
  assert(result.committed_bbox.lx == 12);
  assert(result.committed_bbox.ly == 22);
  assert(result.committed_bbox.hx == 44);
  assert(result.committed_bbox.hy == 66);

  const std::vector<idb::IdbRect*> rects = blockage->get_rect_list();
  assert(rects.size() == 1);
  assert(rects[0]->get_low_x() == 12);
  assert(rects[0]->get_low_y() == 22);
  assert(rects[0]->get_high_x() == 44);
  assert(rects[0]->get_high_y() == 66);
  assert(store.find_shape(blockage_shapes[0])->bbox.lx == 12);
  assert(store.find_shape(blockage_shapes[0])->bbox.hy == 66);
  assert(store.delta_events().back().command_id == 803);
}

void test_geometry_edit_applier_updates_fill_rect_back_to_idb()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M1");
  routing_layer.set_id(11);

  idb::IdbFillLayer* fill_layer = design.get_fill_list()->add_fill_layer(&routing_layer);
  fill_layer->add_rect(10, 20, 30, 40);

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const std::vector<ShapeId> fill_shapes = store.query_owner(OwnerType::kFill, 0);
  assert(fill_shapes.size() == 1);

  GeometryEditCommand command;
  command.command_id = 807;
  command.shape_id = fill_shapes[0];
  command.expected_version = 1;
  command.op = GeometryEditOp::kResizeRect;
  command.requested_bbox = Rect32{12, 22, 44, 66};

  GeometryEditApplier applier;
  const GeometryEditResult result = applier.apply_edit(command, design, store);

  assert(result.command_id == 807);
  assert(result.shape_id == fill_shapes[0]);
  assert(result.status == GeometryEditStatus::kAccepted);
  assert(result.new_version == 2);
  assert(result.committed_bbox.lx == 12);
  assert(result.committed_bbox.ly == 22);
  assert(result.committed_bbox.hx == 44);
  assert(result.committed_bbox.hy == 66);

  const std::vector<idb::IdbRect*> rects = fill_layer->get_rect_list();
  assert(rects.size() == 1);
  assert(rects[0]->get_low_x() == 12);
  assert(rects[0]->get_low_y() == 22);
  assert(rects[0]->get_high_x() == 44);
  assert(rects[0]->get_high_y() == 66);
  assert(store.find_shape(fill_shapes[0])->bbox.lx == 12);
  assert(store.find_shape(fill_shapes[0])->bbox.hy == 66);
  assert(store.delta_events().back().command_id == 807);
}

void test_geometry_edit_applier_updates_region_boundary_rect_back_to_idb()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbRegion* region = design.get_region_list()->add_region("region0");
  region->add_boundary(10, 20, 30, 40);

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const std::vector<ShapeId> region_shapes = store.query_owner(OwnerType::kRegion, 0);
  assert(region_shapes.size() == 1);

  GeometryEditCommand command;
  command.command_id = 808;
  command.shape_id = region_shapes[0];
  command.expected_version = 1;
  command.op = GeometryEditOp::kResizeRect;
  command.requested_bbox = Rect32{12, 22, 44, 66};

  GeometryEditApplier applier;
  const GeometryEditResult result = applier.apply_edit(command, design, store);

  assert(result.command_id == 808);
  assert(result.shape_id == region_shapes[0]);
  assert(result.status == GeometryEditStatus::kAccepted);
  assert(result.new_version == 2);
  assert(result.committed_bbox.lx == 12);
  assert(result.committed_bbox.ly == 22);
  assert(result.committed_bbox.hx == 44);
  assert(result.committed_bbox.hy == 66);

  const std::vector<idb::IdbRect*> boundaries = region->get_boundary();
  assert(boundaries.size() == 1);
  assert(boundaries[0]->get_low_x() == 12);
  assert(boundaries[0]->get_low_y() == 22);
  assert(boundaries[0]->get_high_x() == 44);
  assert(boundaries[0]->get_high_y() == 66);
  assert(store.find_shape(region_shapes[0])->bbox.lx == 12);
  assert(store.find_shape(region_shapes[0])->bbox.hy == 66);
  assert(store.delta_events().back().command_id == 808);
}

void test_geometry_edit_applier_updates_slot_rect_back_to_idb()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M1");
  routing_layer.set_id(11);

  idb::IdbSlot* slot = design.get_slot_list()->add_slot();
  slot->set_layer(&routing_layer);
  slot->add_rect(10, 20, 30, 40);

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const std::vector<ShapeId> slot_shapes = store.query_owner(OwnerType::kSlot, 0);
  assert(slot_shapes.size() == 1);

  GeometryEditCommand command;
  command.command_id = 809;
  command.shape_id = slot_shapes[0];
  command.expected_version = 1;
  command.op = GeometryEditOp::kResizeRect;
  command.requested_bbox = Rect32{12, 22, 44, 66};

  GeometryEditApplier applier;
  const GeometryEditResult result = applier.apply_edit(command, design, store);

  assert(result.command_id == 809);
  assert(result.shape_id == slot_shapes[0]);
  assert(result.status == GeometryEditStatus::kAccepted);
  assert(result.new_version == 2);
  assert(result.committed_bbox.lx == 12);
  assert(result.committed_bbox.ly == 22);
  assert(result.committed_bbox.hx == 44);
  assert(result.committed_bbox.hy == 66);

  const std::vector<idb::IdbRect*> rects = slot->get_rect_list();
  assert(rects.size() == 1);
  assert(rects[0]->get_low_x() == 12);
  assert(rects[0]->get_low_y() == 22);
  assert(rects[0]->get_high_x() == 44);
  assert(rects[0]->get_high_y() == 66);
  assert(store.find_shape(slot_shapes[0])->bbox.lx == 12);
  assert(store.find_shape(slot_shapes[0])->bbox.hy == 66);
  assert(store.delta_events().back().command_id == 809);
}

void test_geometry_edit_applier_updates_io_pin_port_rect_back_to_idb()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M1");
  routing_layer.set_id(11);

  idb::IdbPin* pin = design.get_io_pin_list()->add_pin_list("io0");
  pin->set_id(201);
  pin->set_as_io();
  pin->set_location(30, 40);
  idb::IdbTerm* term = pin->set_term();
  term->set_name("io0");
  term->set_placement_status_fix();
  term->set_bounding_box(0, 0, 5, 5);
  idb::IdbPort* port = term->add_port();
  idb::IdbLayerShape* pin_shape = port->add_layer_shape();
  pin_shape->set_layer(&routing_layer);
  pin_shape->add_rect(0, 0, 5, 5);
  pin->set_bounding_box();

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const std::vector<ShapeId> pin_shapes = store.query_owner(OwnerType::kIoPinPortShape, 201);
  assert(pin_shapes.size() == 1);
  assert(store.find_shape(pin_shapes[0])->bbox.lx == 30);
  assert(store.find_shape(pin_shapes[0])->bbox.ly == 40);
  assert(store.find_shape(pin_shapes[0])->bbox.hx == 35);
  assert(store.find_shape(pin_shapes[0])->bbox.hy == 45);

  GeometryEditCommand command;
  command.command_id = 810;
  command.shape_id = pin_shapes[0];
  command.expected_version = 1;
  command.op = GeometryEditOp::kResizeRect;
  command.requested_bbox = Rect32{40, 60, 70, 90};

  GeometryEditApplier applier;
  const GeometryEditResult result = applier.apply_edit(command, design, store);

  assert(result.command_id == 810);
  assert(result.shape_id == pin_shapes[0]);
  assert(result.status == GeometryEditStatus::kAccepted);
  assert(result.new_version == 2);
  assert(result.committed_bbox.lx == 40);
  assert(result.committed_bbox.ly == 60);
  assert(result.committed_bbox.hx == 70);
  assert(result.committed_bbox.hy == 90);

  std::vector<idb::IdbRect*>& source_rects = pin_shape->get_rect_list();
  assert(source_rects.size() == 1);
  assert(source_rects[0]->get_low_x() == 10);
  assert(source_rects[0]->get_low_y() == 20);
  assert(source_rects[0]->get_high_x() == 40);
  assert(source_rects[0]->get_high_y() == 50);

  std::vector<idb::IdbLayerShape*>& transformed_shapes = pin->get_port_box_list();
  assert(transformed_shapes.size() == 1);
  std::vector<idb::IdbRect*>& transformed_rects = transformed_shapes[0]->get_rect_list();
  assert(transformed_rects.size() == 1);
  assert(transformed_rects[0]->get_low_x() == 40);
  assert(transformed_rects[0]->get_low_y() == 60);
  assert(transformed_rects[0]->get_high_x() == 70);
  assert(transformed_rects[0]->get_high_y() == 90);
  assert(store.find_shape(pin_shapes[0])->bbox.lx == 40);
  assert(store.find_shape(pin_shapes[0])->bbox.hy == 90);
  assert(store.delta_events().back().command_id == 810);
}

void test_geometry_edit_applier_updates_placed_io_port_rect_back_to_idb()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M1");
  routing_layer.set_id(11);

  idb::IdbPin* pin = design.get_io_pin_list()->add_pin_list("io_port");
  pin->set_id(203);
  pin->set_as_io();
  idb::IdbTerm* term = pin->set_term();
  term->set_name("io_port");
  term->set_placement_status_fix();
  term->set_has_port(true);
  term->set_bounding_box(0, 0, 10, 20);
  idb::IdbPort* port = term->add_port();
  port->set_coordinate(100, 200);
  assert(port->get_io_bounding_box()->get_low_x() == 100 && port->get_io_bounding_box()->get_high_y() == 200);
  port->set_placement_status_fix();
  port->set_orient(idb::IdbOrient::kN_R0);
  idb::IdbLayerShape* pin_shape = port->add_layer_shape();
  pin_shape->set_layer(&routing_layer);
  pin_shape->add_rect(0, 0, 10, 20);
  pin->set_bounding_box();

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const std::vector<ShapeId> pin_shapes = store.query_owner(OwnerType::kIoPinPortShape, 203);
  assert(pin_shapes.size() == 1);
  assert(store.find_shape(pin_shapes[0])->bbox.lx == 100);
  assert(store.find_shape(pin_shapes[0])->bbox.ly == 200);
  assert(store.find_shape(pin_shapes[0])->bbox.hx == 110);
  assert(store.find_shape(pin_shapes[0])->bbox.hy == 220);

  GeometryEditCommand command;
  command.command_id = 812;
  command.shape_id = pin_shapes[0];
  command.expected_version = 1;
  command.op = GeometryEditOp::kResizeRect;
  command.requested_bbox = Rect32{120, 230, 150, 260};

  GeometryEditApplier applier;
  const GeometryEditResult result = applier.apply_edit(command, design, store);

  assert(result.command_id == 812);
  assert(result.shape_id == pin_shapes[0]);
  assert(result.status == GeometryEditStatus::kAccepted);
  assert(result.new_version == 2);
  assert(result.committed_bbox.lx == 120);
  assert(result.committed_bbox.ly == 230);
  assert(result.committed_bbox.hx == 150);
  assert(result.committed_bbox.hy == 260);

  assert(pin_shape->get_rect_list()[0]->get_low_x() == 20);
  assert(pin_shape->get_rect_list()[0]->get_low_y() == 30);
  assert(pin_shape->get_rect_list()[0]->get_high_x() == 50);
  assert(pin_shape->get_rect_list()[0]->get_high_y() == 60);
  assert(store.find_shape(pin_shapes[0])->bbox.lx == 120);
  assert(store.find_shape(pin_shapes[0])->bbox.hy == 260);
  assert(store.delta_events().back().command_id == 812);
}

void test_geometry_edit_applier_rejects_rotated_io_pin_port_rect_edit()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbLayerRouting routing_layer;
  routing_layer.set_name("M1");
  routing_layer.set_id(11);

  idb::IdbPin* pin = design.get_io_pin_list()->add_pin_list("io_rot");
  pin->set_id(202);
  pin->set_as_io();
  idb::IdbTerm* term = pin->set_term();
  term->set_name("io_rot");
  term->set_placement_status_fix();
  term->set_has_port(true);
  term->set_bounding_box(0, 0, 10, 20);
  idb::IdbPort* port = term->add_port();
  port->set_coordinate(100, 200);
  port->set_placement_status_fix();
  port->set_orient(idb::IdbOrient::kW_R90);
  idb::IdbLayerShape* pin_shape = port->add_layer_shape();
  pin_shape->set_layer(&routing_layer);
  pin_shape->add_rect(0, 0, 10, 20);
  pin->set_bounding_box();

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  const std::vector<ShapeId> pin_shapes = store.query_owner(OwnerType::kIoPinPortShape, 202);
  assert(pin_shapes.size() == 1);

  GeometryEditCommand command;
  command.command_id = 811;
  command.shape_id = pin_shapes[0];
  command.expected_version = 1;
  command.op = GeometryEditOp::kMoveShape;
  command.requested_bbox = Rect32{120, 220, 130, 240};

  GeometryEditApplier applier;
  const GeometryEditResult result = applier.apply_edit(command, design, store);

  assert(result.command_id == 811);
  assert(result.shape_id == pin_shapes[0]);
  assert(result.status == GeometryEditStatus::kRejected);
  assert(geometry_edit_diagnostic(result) == GeometryEditDiagnostic::kUnsupportedTransform);
  assert(result.new_version == 1);
  assert(store.find_shape(pin_shapes[0])->version == 1);
  assert(pin_shape->get_rect_list()[0]->get_low_x() == 0);
  assert(pin_shape->get_rect_list()[0]->get_high_y() == 20);
}

void test_geometry_snapshot_writer_writes_manifest_and_core_binary_files()
{
  GeometryStore store;
  store.add_rect(1, Rect32{0, 0, 10, 20}, OwnerRef{OwnerType::kDie});

  LinePayload line;
  line.begin = Point32{10, 10};
  line.end = Point32{20, 10};
  line.width = 4;
  store.add_line(2, line, OwnerRef{OwnerType::kNetWireSegment});

  PointPayload point;
  point.point = Point32{7, 9};
  store.add_point(3, point, OwnerRef{OwnerType::kPinPortShape});

  const std::filesystem::path output_dir = std::filesystem::temp_directory_path() / "geometry_writer_test";
  std::filesystem::remove_all(output_dir);

  SnapshotWriteOptions write_options{output_dir};
  write_options.design_name = "unit_design";
  write_options.design_version = "5.8";
  write_options.dbu_per_micron = 2000;
  write_options.manufacture_grid = 5;
  GeometryLayerMetadata layer_metadata;
  layer_metadata.layer_id = 1;
  layer_metadata.order = 7;
  layer_metadata.name = "M1";
  layer_metadata.type = "routing";
  layer_metadata.direction = "horizontal";
  layer_metadata.width = 100;
  layer_metadata.pitch_x = 200;
  layer_metadata.pitch_y = 300;
  layer_metadata.min_spacing = 70;
  layer_metadata.min_area = 400;
  layer_metadata.min_step = 50;
  layer_metadata.cut_spacing = 0;
  layer_metadata.enclosure_below = "1,2";
  layer_metadata.enclosure_above = "3,4";
  layer_metadata.lef58_rule_count = 5;
  write_options.layers.push_back(layer_metadata);
  GeometrySiteMetadata site_metadata;
  site_metadata.name = "core_site";
  site_metadata.site_class = "CORE";
  site_metadata.symmetry = "X";
  site_metadata.orient = "N";
  site_metadata.width = 10;
  site_metadata.height = 20;
  site_metadata.is_overlap = true;
  write_options.sites.push_back(site_metadata);
  GeometryMasterMetadata master_metadata;
  master_metadata.name = "INVX1";
  master_metadata.master_type = "CORE";
  master_metadata.site = "core_site";
  master_metadata.symmetry = "X,Y";
  master_metadata.origin_x = -1;
  master_metadata.origin_y = 2;
  master_metadata.width = 30;
  master_metadata.height = 40;
  master_metadata.term_count = 3;
  master_metadata.obs_count = 2;
  write_options.masters.push_back(master_metadata);
  GeometryViaMetadata via_metadata;
  via_metadata.name = "VIA12";
  via_metadata.master_name = "VIA12_MASTER";
  via_metadata.via_type = "generated";
  via_metadata.rule_name = "VR12";
  via_metadata.bottom_layer = "M1";
  via_metadata.cut_layer = "VIA12";
  via_metadata.top_layer = "M2";
  via_metadata.cut_width = 4;
  via_metadata.cut_height = 5;
  via_metadata.cut_spacing_x = 6;
  via_metadata.cut_spacing_y = 7;
  via_metadata.enclosure_bottom_x = 1;
  via_metadata.enclosure_bottom_y = 2;
  via_metadata.enclosure_top_x = 3;
  via_metadata.enclosure_top_y = 4;
  via_metadata.rows = 2;
  via_metadata.cols = 3;
  via_metadata.is_default = true;
  write_options.vias.push_back(via_metadata);
  GeometryGridMetadata grid_metadata;
  grid_metadata.grid_type = "track";
  grid_metadata.index = 0;
  grid_metadata.direction = "x";
  grid_metadata.start = 100;
  grid_metadata.step = 200;
  grid_metadata.count = 4;
  grid_metadata.width = 2;
  grid_metadata.layer_names = {"M1", "M2"};
  write_options.grids.push_back(grid_metadata);
  GeometryConnectivityMetadata connectivity_metadata;
  connectivity_metadata.net_name = "clk";
  connectivity_metadata.net_kind = "clock";
  connectivity_metadata.endpoint_type = "instance";
  connectivity_metadata.instance_name = "u0";
  connectivity_metadata.pin_name = "A";
  connectivity_metadata.master_name = "INVX1";
  write_options.connectivity.push_back(connectivity_metadata);
  GeometryNetMetadata net_metadata;
  net_metadata.name = "clk";
  net_metadata.kind = "clock";
  write_options.nets.push_back(net_metadata);
  GeometryBusMetadata bus_metadata;
  bus_metadata.name = "data";
  bus_metadata.bus_type = "net";
  bus_metadata.left = 7;
  bus_metadata.right = 0;
  bus_metadata.net_count = 2;
  bus_metadata.pin_count = 1;
  bus_metadata.net_names = {"data[0]", "data[1]"};
  bus_metadata.pin_names = {"DATA_IN"};
  write_options.buses.push_back(bus_metadata);
  GeometryGroupMetadata group_metadata;
  group_metadata.name = "cluster0";
  group_metadata.region_name = "region0";
  group_metadata.instance_count = 2;
  group_metadata.instance_names = {"u0", "u1"};
  write_options.groups.push_back(group_metadata);

  GeometrySnapshotWriter writer;
  const SnapshotWriteResult result = writer.write(store, write_options);

  assert(result.ok);
  assert(result.shape_count == 3);
  assert(result.owner_count == 3);
  assert(result.layer_count == 1);
  assert(result.via_count == 1);
  assert(result.grid_count == 1);
  assert(result.net_count == 1);
  assert(result.payload_size >= sizeof(RectPayload) + sizeof(LinePayload) + sizeof(PointPayload));

  const std::filesystem::path manifest_path = output_dir / "geometry.manifest";
  assert(std::filesystem::exists(manifest_path));
  assert(result.epoch != 0);
  assert(!std::filesystem::exists(output_dir / "geometry.manifest.tmp"));

  const auto snapshot_path = [&](const std::string& key) { return output_dir / manifest_value(manifest_path, key); };
  const std::filesystem::path shapes_path = snapshot_path("shapes");
  const std::filesystem::path owners_path = snapshot_path("owners");
  const std::filesystem::path payload_path = snapshot_path("payload");
  const std::filesystem::path names_path = snapshot_path("names");
  const std::filesystem::path name_index_path = snapshot_path("name_index");
  const std::filesystem::path meta_path = snapshot_path("meta");
  const std::filesystem::path sidmap_path = snapshot_path("sidmap");
  const std::filesystem::path delta_path = snapshot_path("delta");
  const std::filesystem::path view_path = snapshot_path("view");
  const std::filesystem::path layers_path = snapshot_path("layers");
  const std::filesystem::path sites_path = snapshot_path("sites");
  const std::filesystem::path masters_path = snapshot_path("masters");
  const std::filesystem::path vias_path = snapshot_path("vias");
  const std::filesystem::path grids_path = snapshot_path("grids");
  const std::filesystem::path connectivity_path = snapshot_path("connectivity");
  const std::filesystem::path nets_path = snapshot_path("nets");
  const std::filesystem::path buses_path = snapshot_path("buses");
  const std::filesystem::path groups_path = snapshot_path("groups");

  assert(shapes_path.parent_path().parent_path() == output_dir / "epochs");
  assert(std::filesystem::exists(meta_path));
  assert(std::filesystem::exists(shapes_path));
  assert(std::filesystem::exists(owners_path));
  assert(std::filesystem::exists(payload_path));
  assert(std::filesystem::exists(names_path));
  assert(std::filesystem::exists(name_index_path));
  assert(std::filesystem::exists(sidmap_path));
  assert(std::filesystem::exists(delta_path));
  assert(std::filesystem::exists(view_path));
  assert(std::filesystem::exists(layers_path));
  assert(std::filesystem::exists(sites_path));
  assert(std::filesystem::exists(masters_path));
  assert(std::filesystem::exists(vias_path));
  assert(std::filesystem::exists(grids_path));
  assert(std::filesystem::exists(connectivity_path));
  assert(std::filesystem::exists(nets_path));
  assert(std::filesystem::exists(buses_path));
  assert(std::filesystem::exists(groups_path));

  const GeometryFileHeader meta_header = read_header(meta_path);
  assert(meta_header.file_kind == GeometryFileKind::kMeta);
  assert(meta_header.record_size == sizeof(GeometryMetaRecord));
  assert(meta_header.record_count == 1);

  const GeometryFileHeader shapes_header = read_header(shapes_path);
  assert(shapes_header.magic == kGeometryFileMagic);
  assert(shapes_header.schema_version == kGeometrySchemaVersion);
  assert(shapes_header.file_kind == GeometryFileKind::kShapes);
  assert(shapes_header.record_size == sizeof(ShapeRecord));
  assert(shapes_header.record_count == 3);

  const GeometryFileHeader owners_header = read_header(owners_path);
  assert(owners_header.file_kind == GeometryFileKind::kOwners);
  assert(owners_header.record_size == sizeof(OwnerRef));
  assert(owners_header.record_count == 3);

  const GeometryFileHeader payload_header = read_header(payload_path);
  assert(payload_header.file_kind == GeometryFileKind::kPayload);
  assert(payload_header.record_size == 1);
  assert(payload_header.payload_size == result.payload_size);

  const GeometryFileHeader names_header = read_header(names_path);
  assert(names_header.file_kind == GeometryFileKind::kNames);
  assert(names_header.record_size == 1);

  const GeometryFileHeader name_index_header = read_header(name_index_path);
  assert(name_index_header.file_kind == GeometryFileKind::kNameIndex);
  assert(name_index_header.record_count == store.name_records().size());
  assert(name_index_header.payload_size == store.name_records().size_bytes());

  const GeometryFileHeader sidmap_header = read_header(sidmap_path);
  assert(sidmap_header.file_kind == GeometryFileKind::kSidMap);
  assert(sidmap_header.record_size == sizeof(GeometrySidMapRecord));
  assert(sidmap_header.record_count == store.records().size());

  const GeometryFileHeader delta_header = read_header(delta_path);
  assert(delta_header.file_kind == GeometryFileKind::kDelta);
  assert(delta_header.record_size == sizeof(GeometryDeltaEvent));
  assert(delta_header.record_count == store.delta_events().size());
  assert(delta_header.payload_size == store.delta_events().size_bytes());

  const GeometryFileHeader view_header = read_header(view_path);
  assert(view_header.file_kind == GeometryFileKind::kView);
  assert(view_header.record_size == sizeof(GeometryViewTileRecord));
  assert(view_header.record_count > 0);
  assert(view_header.payload_size == view_header.record_count * sizeof(GeometryViewTileRecord));

  const std::string manifest = read_text_file(manifest_path);
  assert(manifest.find("schema_version=1") != std::string::npos);
  assert(manifest.find("active_epoch=") != std::string::npos);
  assert(manifest.find("design_name=unit_design") != std::string::npos);
  assert(manifest.find("design_version=5.8") != std::string::npos);
  assert(manifest.find("dbu_per_micron=2000") != std::string::npos);
  assert(manifest.find("manufacture_grid=5") != std::string::npos);
  assert(manifest.find("dirty_lod_tile_count=" + std::to_string(result.dirty_lod_tile_count)) != std::string::npos);
  assert(manifest.find("dirty_lod_rebuild_candidate_count=" + std::to_string(result.dirty_lod_rebuild_candidate_count))
         != std::string::npos);
  assert(manifest.find("written_side_file_count=" + std::to_string(result.written_side_file_count)) != std::string::npos);
  assert(manifest.find("reused_side_file_count=" + std::to_string(result.reused_side_file_count)) != std::string::npos);
  assert(manifest.find("geometry.meta.bin") != std::string::npos);
  assert(manifest.find("geometry.shapes.bin") != std::string::npos);
  assert(manifest.find("geometry.owners.bin") != std::string::npos);
  assert(manifest.find("geometry.payload.bin") != std::string::npos);
  assert(manifest.find("geometry.names.bin") != std::string::npos);
  assert(manifest.find("geometry.name_index.bin") != std::string::npos);
  assert(manifest.find("geometry.sidmap.bin") != std::string::npos);
  assert(manifest.find("geometry.delta.bin") != std::string::npos);
  assert(manifest.find("geometry.view.bin") != std::string::npos);
  assert(manifest.find("geometry.layers.txt") != std::string::npos);
  assert(manifest.find("geometry.sites.txt") != std::string::npos);
  assert(manifest.find("geometry.masters.txt") != std::string::npos);
  assert(manifest.find("geometry.vias.txt") != std::string::npos);
  assert(manifest.find("geometry.grids.txt") != std::string::npos);
  assert(manifest.find("geometry.connectivity.gdisplay") != std::string::npos);
  assert(manifest.find("geometry.nets.gdisplay") != std::string::npos);
  assert(manifest.find("geometry.buses.gdisplay") != std::string::npos);
  assert(manifest.find("geometry.groups.gdisplay") != std::string::npos);

  const std::string layer_manifest = read_text_file(layers_path);
  assert(layer_manifest.find("layer_id\torder\ttype\tdirection\twidth\tpitch_x\tpitch_y\tname") != std::string::npos);
  assert(layer_manifest.find("1\t7\trouting\thorizontal\t100\t200\t300\tM1") != std::string::npos);
  assert(layer_manifest.find("min_spacing\tmin_area\tmin_step\tcut_spacing\tenclosure_below\tenclosure_above\tlef58_rule_count")
         != std::string::npos);
  assert(layer_manifest.find("1\t7\trouting\thorizontal\t100\t200\t300\tM1\t70\t400\t50\t0\t1,2\t3,4\t5") != std::string::npos);
  assert(layer_manifest.find("L2") == std::string::npos);
  assert(layer_manifest.find("L3") == std::string::npos);

  const std::string site_manifest = read_text_file(sites_path);
  assert(site_manifest.find("name\tclass\tsymmetry\torient\twidth\theight\tis_overlap") != std::string::npos);
  assert(site_manifest.find("core_site\tCORE\tX\tN\t10\t20\t1") != std::string::npos);

  const std::string master_manifest = read_text_file(masters_path);
  assert(master_manifest.find("name\ttype\tsite\tsymmetry\torigin_x\torigin_y\twidth\theight\tterm_count\tobs_count") != std::string::npos);
  assert(master_manifest.find("INVX1\tCORE\tcore_site\tX,Y\t-1\t2\t30\t40\t3\t2") != std::string::npos);

  const std::string via_manifest = read_text_file(vias_path);
  assert(via_manifest.find("name\tmaster\ttype\trule\tbottom\tcut\ttop\tcut_width\tcut_height") != std::string::npos);
  assert(via_manifest.find("VIA12\tVIA12_MASTER\tgenerated\tVR12\tM1\tVIA12\tM2\t4\t5\t6\t7\t1\t2\t3\t4\t2\t3\t1") != std::string::npos);

  const std::string grid_manifest = read_text_file(grids_path);
  assert(grid_manifest.find("type\tindex\tdirection\tstart\tstep\tcount\twidth\tlayers") != std::string::npos);
  assert(grid_manifest.find("track\t0\tx\t100\t200\t4\t2\tM1,M2") != std::string::npos);

  assert(!std::filesystem::exists(std::filesystem::path(connectivity_path).replace_extension(".txt")));
  assert(!std::filesystem::exists(std::filesystem::path(nets_path).replace_extension(".txt")));
  assert(!std::filesystem::exists(std::filesystem::path(buses_path).replace_extension(".txt")));
  assert(!std::filesystem::exists(std::filesystem::path(groups_path).replace_extension(".txt")));

  const std::filesystem::path output_dir_with_text = output_dir / "with_text";
  auto text_write_options = write_options;
  text_write_options.output_dir = output_dir_with_text;
  setenv("ECC_GEOMETRY_EXPORT_TEXT", "1", 1);
  const SnapshotWriteResult text_result = writer.write(store, text_write_options);
  unsetenv("ECC_GEOMETRY_EXPORT_TEXT");
  assert(text_result.ok);
  const std::filesystem::path text_manifest_path = output_dir_with_text / "geometry.manifest";
  const auto text_snapshot_path = [&](const std::string& key) { return output_dir_with_text / manifest_value(text_manifest_path, key); };
  const std::string connectivity_manifest
      = read_text_file(std::filesystem::path(text_snapshot_path("connectivity")).replace_extension(".txt"));
  assert(connectivity_manifest.find("net\tkind\tendpoint_type\tinstance\tpin\tmaster") != std::string::npos);
  assert(connectivity_manifest.find("clk\tclock\tinstance\tu0\tA\tINVX1") != std::string::npos);

  const std::string nets_manifest = read_text_file(std::filesystem::path(text_snapshot_path("nets")).replace_extension(".txt"));
  assert(nets_manifest.find("name\tkind") != std::string::npos);
  assert(nets_manifest.find("clk\tclock") != std::string::npos);

  const std::string bus_manifest = read_text_file(std::filesystem::path(text_snapshot_path("buses")).replace_extension(".txt"));
  assert(bus_manifest.find("name\ttype\tleft\tright\tnet_count\tpin_count\tnets\tpins") != std::string::npos);
  assert(bus_manifest.find("data\tnet\t7\t0\t2\t1\tdata[0],data[1]\tDATA_IN") != std::string::npos);

  const std::string group_manifest = read_text_file(std::filesystem::path(text_snapshot_path("groups")).replace_extension(".txt"));
  assert(group_manifest.find("name\tregion\tinstance_count\tinstances") != std::string::npos);
  assert(group_manifest.find("cluster0\tregion0\t2\tu0,u1") != std::string::npos);

  std::filesystem::remove_all(output_dir);
}

void test_geometry_builder_collects_site_and_master_metadata()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);
  auto* site = layout.get_sites()->add_site_list("core_site");
  site->set_class(idb::IdbSiteClass::kCore);
  site->set_symmetry(idb::IdbSymmetry::kX);
  site->set_orient(idb::IdbOrient::kN_R0);
  site->set_width(10);
  site->set_height(20);
  site->set_occupied(true);

  auto* master = layout.get_cell_master_list()->set_cell_master("INVX1");
  master->set_type(idb::CellMasterType::kCore);
  master->set_site(site);
  master->set_symmetry_x(true);
  master->set_symmetry_y(true);
  master->set_origin_x(-1);
  master->set_origin_y(2);
  master->set_width(30);
  master->set_height(40);
  master->add_term("A");
  master->add_term("Y");
  master->add_obs();

  idb::IdbLayerRouting bottom_layer;
  bottom_layer.set_name("M1");
  bottom_layer.set_order(1);
  idb::IdbLayerCut cut_layer;
  cut_layer.set_name("VIA12");
  cut_layer.set_order(2);
  idb::IdbLayerRouting top_layer;
  top_layer.set_name("M2");
  top_layer.set_order(3);
  idb::IdbTrackGrid* track_grid = layout.get_track_grid_list()->add_track_grid();
  idb::IdbTrack* track = track_grid->get_track();
  track->set_direction(idb::IdbTrackDirection::kDirectionX);
  track->set_start(100);
  track->set_pitch(200);
  track->set_width(2);
  track_grid->set_track_number(4);
  track_grid->add_layer_list(&bottom_layer);
  idb::IdbGCellGrid* gcell_grid = layout.get_gcell_grid_list()->add_gcell_grid();
  gcell_grid->set_direction(idb::IdbTrackDirection::kDirectionY);
  gcell_grid->set_start(50);
  gcell_grid->set_space(250);
  gcell_grid->set_num(3);
  idb::IdbViaMaster via_master;
  via_master.set_name("VIA12_MASTER");
  via_master.set_default(true);
  via_master.set_type_fixed();
  via_master.set_cut_row_col(2, 3);
  idb::IdbViaMasterFixed* bottom_fixed = via_master.add_fixed("M1");
  bottom_fixed->set_layer(&bottom_layer);
  bottom_fixed->add_rect(-6, -6, 6, 6);
  idb::IdbViaMasterFixed* cut_fixed = via_master.add_fixed("VIA12");
  cut_fixed->set_layer(&cut_layer);
  cut_fixed->add_rect(-2, -3, 2, 3);
  idb::IdbViaMasterFixed* top_fixed = via_master.add_fixed("M2");
  top_fixed->set_layer(&top_layer);
  top_fixed->add_rect(-7, -7, 7, 7);
  via_master.set_via_shape();
  idb::IdbVia* layout_via = new idb::IdbVia();
  layout_via->set_name("VIA12");
  layout_via->set_instance_reference(&via_master);
  layout.get_via_list()->add_via(layout_via);

  auto* instance = design.get_instance_list()->add_instance("u0");
  instance->set_id(77);
  instance->set_cell_master(master);
  auto* net = design.get_net_list()->add_net("clk", idb::IdbConnectType::kClock);
  auto* inst_pin = instance->get_pin("A");
  inst_pin->set_net(net);
  inst_pin->set_net_name("clk");
  net->add_instance_pin(inst_pin);
  auto* io_pin = design.get_io_pin_list()->add_pin_list("clk_in");
  io_pin->set_as_io();
  io_pin->set_net(net);
  io_pin->set_net_name("clk");
  net->add_io_pin(io_pin);

  idb::IdbBus bus("data", 7, 0);
  bus.set_type(idb::IdbBus::kBusNet);
  bus.addNet(net, 0);
  bus.addPin(io_pin, 0);
  design.get_bus_list()->addBusObject(std::move(bus));

  auto* region = design.get_region_list()->add_region("region0");
  auto* group = design.get_group_list()->add_group("cluster0");
  group->set_region(region);
  group->add_instance(instance);

  GeometryBuilder builder;
  const std::vector<GeometrySiteMetadata> sites = builder.collect_site_metadata(layout);
  assert(sites.size() == 1);
  assert(sites[0].name == "core_site");
  assert(sites[0].site_class == "CORE");
  assert(sites[0].symmetry == "X");
  assert(sites[0].orient == "N");
  assert(sites[0].width == 10);
  assert(sites[0].height == 20);
  assert(sites[0].is_overlap);

  const std::vector<GeometryMasterMetadata> masters = builder.collect_master_metadata(layout);
  assert(masters.size() == 1);
  assert(masters[0].name == "INVX1");
  assert(masters[0].master_type == "CORE");
  assert(masters[0].site == "core_site");
  assert(masters[0].symmetry == "X,Y");
  assert(masters[0].origin_x == -1);
  assert(masters[0].origin_y == 2);
  assert(masters[0].width == 30);
  assert(masters[0].height == 40);
  assert(masters[0].term_count == 2);
  assert(masters[0].obs_count == 1);

  const std::vector<GeometryViaMetadata> vias = builder.collect_via_metadata(layout, design);
  assert(vias.size() == 1);
  assert(vias[0].name == "VIA12_MASTER");
  assert(vias[0].master_name == "VIA12_MASTER");
  assert(vias[0].via_type == "fixed");
  assert(vias[0].bottom_layer == "M1");
  assert(vias[0].cut_layer == "VIA12");
  assert(vias[0].top_layer == "M2");
  assert(vias[0].cut_width == 4);
  assert(vias[0].cut_height == 6);
  assert(vias[0].rows == 2);
  assert(vias[0].cols == 3);
  assert(vias[0].is_default);

  const std::vector<GeometryGridMetadata> grids = builder.collect_grid_metadata(layout);
  assert(grids.size() == 2);
  assert(grids[0].grid_type == "track");
  assert(grids[0].index == 0);
  assert(grids[0].direction == "x");
  assert(grids[0].start == 100);
  assert(grids[0].step == 200);
  assert(grids[0].count == 4);
  assert(grids[0].width == 2);
  assert(grids[0].layer_names.size() == 1);
  assert(grids[0].layer_names[0] == "M1");
  assert(grids[1].grid_type == "gcell");
  assert(grids[1].index == 0);
  assert(grids[1].direction == "y");
  assert(grids[1].start == 50);
  assert(grids[1].step == 250);
  assert(grids[1].count == 3);
  assert(grids[1].width == 1);

  const std::vector<GeometryConnectivityMetadata> connectivity = builder.collect_connectivity_metadata(design);
  assert(connectivity.size() == 2);
  assert(connectivity[0].net_name == "clk");
  assert(connectivity[0].net_kind == "clock");
  assert(connectivity[0].endpoint_type == "instance");
  assert(connectivity[0].instance_name == "u0");
  assert(connectivity[0].pin_name == "A");
  assert(connectivity[0].master_name == "INVX1");
  assert(connectivity[1].endpoint_type == "io");
  assert(connectivity[1].net_kind == "clock");
  assert(connectivity[1].pin_name == "clk_in");

  design.createOrFindSpecialNet("rail1", idb::IdbConnectType::kGround);
  design.createOrFindSpecialNet("GND_OVERRIDE", idb::IdbConnectType::kPower);
  design.createOrFindSpecialNet("analog_VsS");
  design.createOrFindSpecialNet("rail2");
  const auto nets = builder.collect_net_metadata(design);
  assert(nets.size() == 5);
  assert(nets[0].name == "GND_OVERRIDE" && nets[0].kind == "power");
  assert(nets[1].name == "analog_VsS" && nets[1].kind == "ground");
  assert(nets[2].name == "clk" && nets[2].kind == "clock");
  assert(nets[3].name == "rail1" && nets[3].kind == "ground");
  assert(nets[4].name == "rail2" && nets[4].kind == "power");

  const std::vector<GeometryBusMetadata> buses = builder.collect_bus_metadata(design);
  assert(buses.size() == 1);
  assert(buses[0].name == "data");
  assert(buses[0].bus_type == "net");
  assert(buses[0].left == 7);
  assert(buses[0].right == 0);
  assert(buses[0].net_count == 1);
  assert(buses[0].pin_count == 1);
  assert(buses[0].net_names.size() == 1);
  assert(buses[0].net_names[0] == "clk");
  assert(buses[0].pin_names.size() == 1);
  assert(buses[0].pin_names[0] == "clk_in");

  const std::vector<GeometryGroupMetadata> groups = builder.collect_group_metadata(design);
  assert(groups.size() == 1);
  assert(groups[0].name == "cluster0");
  assert(groups[0].region_name == "region0");
  assert(groups[0].instance_count == 1);
  assert(groups[0].instance_names.size() == 1);
  assert(groups[0].instance_names[0] == "u0");
}

void test_geometry_snapshot_exporter_writes_current_idb_design()
{
  idb::IdbLayout layout;
  layout.initDie(0, 0, 1000, 800);
  idb::IdbDesign design(&layout);
  design.set_design_name("exporter_design");
  design.set_version("5.8");

  const std::filesystem::path output_dir = std::filesystem::temp_directory_path() / "geometry_exporter_test";
  std::filesystem::remove_all(output_dir);

  const SnapshotWriteResult result = export_geometry_snapshot(design, layout, output_dir);

  assert(result.ok);
  assert(result.shape_count == 1);
  assert(result.manifest_path == output_dir / "geometry.manifest");
  assert(manifest_value(result.manifest_path, "design_name") == "exporter_design");

  std::filesystem::remove_all(output_dir);
}

void test_geometry_snapshot_writer_switches_epoch_without_overwriting_previous_files()
{
  GeometryStore store;
  const ShapeId shape_id = store.add_rect(1, Rect32{0, 0, 10, 20}, OwnerRef{OwnerType::kDie});
  const std::filesystem::path output_dir = std::filesystem::temp_directory_path() / "geometry_epoch_switch_test";
  std::filesystem::remove_all(output_dir);

  GeometrySnapshotWriter writer;
  const SnapshotWriteResult first = writer.write(store, SnapshotWriteOptions{output_dir});
  assert(first.ok);
  const std::filesystem::path manifest_path = output_dir / "geometry.manifest";
  const std::filesystem::path first_shapes = output_dir / manifest_value(manifest_path, "shapes");
  assert(std::filesystem::exists(first_shapes));

  assert(store.update_rect(shape_id, Rect32{100, 200, 110, 220}, 77));
  const SnapshotWriteResult second = writer.write(store, SnapshotWriteOptions{output_dir});
  assert(second.ok);
  const std::filesystem::path second_shapes = output_dir / manifest_value(manifest_path, "shapes");

  assert(second.epoch != first.epoch);
  assert(second_shapes != first_shapes);
  assert(std::filesystem::exists(first_shapes));
  assert(std::filesystem::exists(second_shapes));
  assert(!std::filesystem::exists(output_dir / "geometry.manifest.tmp"));

  GeometryStore loaded;
  GeometrySnapshotReader reader;
  const SnapshotReadResult read_result = reader.read(SnapshotReadOptions{manifest_path}, loaded);
  assert(read_result.ok);
  assert(loaded.find_shape(shape_id) != nullptr);
  assert(loaded.find_shape(shape_id)->bbox.lx == 100);
  assert(loaded.find_shape(shape_id)->version == 2);

  std::filesystem::remove_all(output_dir);
}

void check_zlib_display(const std::filesystem::path& raw_path, const std::filesystem::path& compressed_path);

void test_geometry_snapshot_writer_publishes_hierarchical_drc_in_same_epoch()
{
  GeometryStore store;
  const std::filesystem::path output_dir = std::filesystem::temp_directory_path() / "geometry_drc_snapshot_test";
  std::filesystem::remove_all(output_dir);

  SnapshotWriteOptions options{output_dir};
  options.drc.emplace();
  (*options.drc)["MetalShort"]["MET1"].push_back(GeometryDrcViolation{Rect32{10, 20, 30, 40}, {"clk", "vdd"}, {}, 12});
  (*options.drc)["MetalShort"]["MET2"].push_back(GeometryDrcViolation{Rect32{50, 60, 70, 80}, {}, {}, 0});

  GeometrySnapshotWriter writer;
  unsetenv("ECC_GEOMETRY_EXPORT_TEXT");
  const SnapshotWriteResult default_write = writer.write(store, options);
  assert(default_write.ok);
  const std::filesystem::path manifest = output_dir / "geometry.manifest";
  const std::string default_drc_path = manifest_value(manifest, "drc");
  assert(!default_drc_path.empty());
  const auto standalone = output_dir / "standalone.gdisplay";
  assert(export_geometry_drc_display(standalone, *options.drc));
  check_zlib_display(output_dir / default_drc_path, standalone);
  const std::string bytes = read_text_file(output_dir / default_drc_path);
  assert(bytes.starts_with("ECOSDSP1") && bytes.size() > 40);
  auto integer = [&](size_t offset, size_t size) {
    uint64_t value = 0;
    for (size_t i = 0; i < size; ++i)
      value |= uint64_t{static_cast<uint8_t>(bytes.at(offset + i))} << (8 * i);
    return value;
  };
  assert(integer(8, 4) == 1 && integer(12, 4) == 2 && integer(24, 8) == 2);
  const auto metadata_size = integer(16, 4);
  const auto metadata = nlohmann::json::parse(bytes.substr(40, metadata_size));
  assert(metadata.at("kind") == "drc" && metadata.at("key") == "drc");
  const auto index = integer(32, 8);
  assert(index + 24 == bytes.size() && integer(index, 8) == 0);
  const auto first_record = bytes.begin() + 40 + metadata_size;
  const auto entry = nlohmann::json::from_msgpack(first_record, first_record + integer(index + 8, 8));
  assert(entry.at("type") == "MetalShort" && entry.at("layer") == "MET1" && entry.at("required_size") == 12);
  assert(entry.at("llx") == 10 && entry.at("lly") == 20 && entry.at("urx") == 30 && entry.at("ury") == 40);
  assert(entry.at("net") == nlohmann::json::array({"clk", "vdd"}));
  assert(export_geometry_drc_display(standalone, {}));
  assert(read_text_file(standalone)[24] == 0);
  assert(!export_geometry_drc_display(output_dir, *options.drc));
  assert(std::filesystem::is_directory(output_dir));
  assert(std::filesystem::exists(output_dir / default_drc_path));
  assert(!std::filesystem::exists(std::filesystem::path(output_dir / default_drc_path).replace_extension(".json")));

  setenv("ECC_GEOMETRY_EXPORT_TEXT", "1", 1);
  const SnapshotWriteResult first = writer.write(store, options);
  assert(first.ok);
  const std::string drc_path = manifest_value(manifest, "drc");
  assert(!drc_path.empty());
  const std::filesystem::path first_drc = output_dir / drc_path;
  assert(std::filesystem::exists(first_drc));
  const auto json = nlohmann::json::parse(read_text_file(std::filesystem::path(first_drc).replace_extension(".json")));
  assert(json["drc"]["number"] == 2);
  assert(json["drc"]["distribution"]["MetalShort"]["number"] == 2);
  assert(json["drc"]["distribution"]["MetalShort"]["layers"]["MET1"]["number"] == 1);
  assert(json["drc"]["distribution"]["MetalShort"]["layers"]["MET1"]["list"][0]
         == nlohmann::json({{"llx", 10},
                            {"lly", 20},
                            {"urx", 30},
                            {"ury", 40},
                            {"net", {"clk", "vdd"}},
                            {"inst", nlohmann::json::array()},
                            {"required_size", 12}}));
  assert(json["drc"]["distribution"]["MetalShort"]["layers"]["MET2"]["list"][0]["required_size"] == 0);

  const SnapshotWriteResult second = writer.write(store, SnapshotWriteOptions{output_dir});
  assert(second.ok);
  assert(manifest_value(manifest, "drc").empty());
  assert(std::filesystem::exists(first_drc));

  SnapshotWriteOptions empty_options{output_dir};
  empty_options.drc.emplace();
  const SnapshotWriteResult third = writer.write(store, empty_options);
  unsetenv("ECC_GEOMETRY_EXPORT_TEXT");
  assert(third.ok);
  const auto empty_json = nlohmann::json::parse(
      read_text_file(std::filesystem::path(output_dir / manifest_value(manifest, "drc")).replace_extension(".json")));
  assert(empty_json["drc"]["number"] == 0);
  assert(empty_json["drc"]["distribution"] == nlohmann::json::object());

  std::filesystem::remove_all(output_dir);
}

void test_bulk_snapshot_matches_interactive_export()
{
  const auto root = std::filesystem::temp_directory_path() / "geometry_bulk_export_test";
  std::filesystem::remove_all(root);
  idb::IdbLayout layout;
  layout.initDie(0, 0, 3000000, 1000000);
  auto* bottom = layout.get_layers()->set_layer("M1", "ROUTING");
  auto* cut = layout.get_layers()->set_layer("V1", "CUT");
  auto* top = layout.get_layers()->set_layer("M2", "ROUTING");
  auto* grid = layout.get_track_grid_list()->add_track_grid();
  grid->get_track()->set_direction(idb::IdbTrackDirection::kDirectionY);
  grid->get_track()->set_start(100);
  grid->get_track()->set_pitch(200);
  grid->get_track()->set_width(2);
  grid->set_track_number(2);
  grid->add_layer_list(bottom);

  idb::IdbCellMaster cell;
  cell.set_name("DFF");
  cell.set_width(100);
  cell.set_height(200);
  cell.add_term("CK")->set_direction(idb::IdbConnectDirection::kInput);
  idb::IdbViaMaster master;
  master.set_name("V12");
  master.set_type_fixed();
  master.get_bottom_layer_shape()->set_layer(bottom);
  master.get_bottom_layer_shape()->add_rect(-7, -3, 5, 8);
  master.get_cut_layer_shape()->set_layer(cut);
  master.get_cut_layer_shape()->add_rect(-4, -2, -1, 3);
  master.get_cut_layer_shape()->add_rect(1, -2, 4, 3);
  master.get_top_layer_shape()->set_layer(top);
  master.get_top_layer_shape()->add_rect(-8, -6, 9, 4);

  idb::IdbDesign design(&layout);
  auto* clk = design.get_net_list()->add_net("clk");
  clk->set_id(901);
  clk->set_connect_type(idb::IdbConnectType::kClock);
  auto* input = design.get_io_pin_list()->add_pin_list("clk");
  input->set_as_io();
  input->set_location(10, 100);
  input->set_term()->set_direction(idb::IdbConnectDirection::kInput);
  clk->add_io_pin(input);
  for (int i = 0; i < 2; ++i) {
    auto* instance = design.get_instance_list()->add_instance("u" + std::to_string(i));
    instance->set_id(101 + i);
    instance->set_cell_master(&cell);
    instance->set_status_placed();
    instance->set_coodinate(1000 + 500 * i, 2000);
    auto* pin = instance->get_pin("CK");
    pin->set_average_coordinate(1010 + 500 * i, 2020);
    auto* port = new idb::IdbLayerShape();
    port->set_layer(bottom);
    port->add_rect(1005 + 500 * i, 2015, 1015 + 500 * i, 2025);
    pin->get_port_box_list().push_back(port);
    clk->add_instance_pin(pin);
  }

  auto* segment = clk->get_wire_list()->add_wire()->add_segment();
  segment->set_layer(bottom);
  segment->set_is_via(true);
  using Orient = idb::IdbOrient;
  const std::array orientations{Orient::kNone, Orient::kN_R0, Orient::kW_R90, Orient::kFN_MY, Orient::kFE_MY90};
  const std::array names{"", "V12", "alias_A", "alias_B", "alias_A"};
  for (size_t i = 0; i < names.size(); ++i) {
    auto* via = new idb::IdbVia();
    via->set_instance_reference(&master);
    via->set_name(names[i]);
    via->set_coordinate(300 + 100 * i, 200);
    via->set_orient(orientations[i]);
    via->set_mask({3, 2, 1});
    segment->set_via(via);
  }
  auto* fill_template = new idb::IdbVia();
  fill_template->set_instance_reference(&master);
  fill_template->set_orient(Orient::kFW_MX90);
  fill_template->set_coordinate(11, 12);
  design.get_fill_list()->add_fill_via(fill_template)->add_coordinate(700, 800);

  GeometryBuilder builder;
  GeometryStore store;
  const auto built = builder.rebuild_from_design(design, layout, store);
  assert(built.via_shape_count == 4 * names.size() && built.fill_shape_count == 4);
  assert(built.pin_shape_count == 2 && built.instance_shape_count == 2);
  // Compare with IDB itself, not just the two modes which share the fast placement code.
  std::array<NameId, names.size()> via_ids{};
  NameId cell_id = 0;
  for (const auto& shape : store.records()) {
    const auto& owner = store.owners()[shape.owner_index];
    if (owner.type == OwnerType::kInstanceBBox || owner.type == OwnerType::kInstancePinPortShape) {
      assert(local_name_by_id(store, owner.name_id) == "master:DFF");
      assert(cell_id == 0 || owner.name_id == cell_id);
      cell_id = owner.name_id;
    } else if (owner.type == OwnerType::kVia) {
      const size_t i = owner.path2;
      auto* via = segment->get_via_list().at(i);
      const std::string expected = std::string("via:") + (i == 0 ? "V12" : names[i]) + " master:V12 type:fixed bottom:M1 cut:V1 top:M2";
      assert(local_name_by_id(store, owner.name_id) == expected);
      via_ids[i] = owner.name_id;
      const auto part = owner.path3 >> 30U;
      assert(part < 3 && owner.mask == static_cast<int32_t>(part + 1));
      auto layer = part == 0 ? via->get_bottom_layer_shape() : part == 1 ? via->get_cut_layer_shape() : via->get_top_layer_shape();
      const auto* rect = layer.get_rect_list().at(owner.path3 & 0x3fffffffU);
      assert(shape.bbox.lx == rect->get_low_x() && shape.bbox.ly == rect->get_low_y());
      assert(shape.bbox.hx == rect->get_high_x() && shape.bbox.hy == rect->get_high_y());
    }
  }
  assert(via_ids[0] == via_ids[1] && via_ids[0] != via_ids[2] && via_ids[2] != via_ids[3] && via_ids[2] == via_ids[4]);
  const auto fill_id = find_shape_by_owner_path(store, OwnerType::kFill, 0, 0, 0, 0, 0);
  assert(fill_id != 0 && store.owner_of(fill_id).name_id == via_ids[0]);
  idb::IdbVia placed_fill;
  placed_fill.set_instance_reference(&master);
  placed_fill.set_orient(fill_template->get_orient());
  placed_fill.set_coordinate(700, 800);
  const auto expected_fill = placed_fill.get_bottom_bounding_box();
  const auto fill_bbox = store.find_shape(fill_id)->bbox;
  assert(fill_bbox.lx == expected_fill.get_low_x() && fill_bbox.ly == expected_fill.get_low_y());
  assert(fill_bbox.hx == expected_fill.get_high_x() && fill_bbox.hy == expected_fill.get_high_y());

  ClockTreeCollectOptions clock_options;
  clock_options.stage = ClockTreeStage::kPostFloorplan;
  SnapshotWriteOptions options{root / "interactive"};
  options.layers = builder.collect_layer_metadata(layout);
  options.clock_tree = collect_clock_tree_snapshot(design, layout, store, clock_options);
  assert(options.clock_tree && options.clock_tree->nodes.size() == 3);
  size_t mapped = 0;
  for (const auto& node : options.clock_tree->nodes) {
    if (node.flags & kClockNodeOwnerValid) {
      assert(node.owner_index < store.owners().size());
      assert(store.owners()[node.owner_index].type == OwnerType::kInstanceBBox);
      ++mapped;
    }
  }
  assert(mapped == 2);
  const auto interactive = GeometrySnapshotWriter{}.write(store, options);
  assert(interactive.ok && interactive.dirty_lod_tile_count > 0 && interactive.dirty_lod_rebuild_candidate_count > 0);
  const auto png = options.output_dir / "thumbnail.png";
  assert(render_thumbnail_png(store, options.layers, png, 1024, 1024));
  const auto bulk_dir = root / "bulk";
  const auto bulk = export_geometry_snapshot(design, layout, bulk_dir, std::nullopt, bulk_dir / "thumbnail.png", clock_options);
  assert(bulk.ok && bulk.clock_tree_node_count == 3 && bulk.clock_tree_edge_count == 2);
  assert(bulk.dirty_lod_tile_count == 0 && bulk.dirty_lod_rebuild_candidate_count == 0);
  assert(manifest_value(bulk.manifest_path, "dirty_lod_tile_count") == "0");
  assert(manifest_value(bulk.manifest_path, "dirty_lod_rebuild_candidate_count") == "0");
  for (const auto* key : {"meta", "shapes", "owners", "payload", "names", "name_index", "sidmap", "delta", "view", "clock_tree_meta",
                          "clock_tree_nodes", "clock_tree_edges", "clock_tree_timing", "clock_tree_strings"}) {
    const auto expected = read_text_file(options.output_dir / manifest_value(interactive.manifest_path, key));
    assert(expected.size() >= sizeof(GeometryFileHeader));
    assert(read_text_file(bulk_dir / manifest_value(bulk.manifest_path, key)) == expected);
  }
  assert(std::filesystem::file_size(png) > 8 && read_text_file(png) == read_text_file(bulk_dir / "thumbnail.png"));
  const auto view = bulk_dir / manifest_value(bulk.manifest_path, "view");
  const auto view_header = read_header(view);
  assert(view_header.record_count == store.lod_summaries().size() && view_header.record_count > 0);
  std::ifstream tiles(view, std::ios::binary);
  tiles.seekg(sizeof(GeometryFileHeader));
  std::array<int, 4> long_tracks{};
  GeometryViewTileRecord tile;
  while (tiles.read(reinterpret_cast<char*>(&tile), sizeof(tile))) {
    if (tile.layer_id == 1 && tile.bbox.hx >= 3000000) {
      ++long_tracks.at(tile.lod_level);
    }
  }
  tiles.close();
  for (int count : long_tracks) {
    assert(count == 2);
  }
  const auto tree_path = bulk_dir / manifest_value(bulk.manifest_path, "clock_tree_meta");
  const auto tree_header = read_header(tree_path);
  assert(tree_header.record_size == sizeof(ClockTreeMetaRecord) && tree_header.record_count == 1);
  const auto& tree = *options.clock_tree;
  std::string expected_meta(reinterpret_cast<const char*>(&tree.meta), sizeof(tree.meta));
  expected_meta.append(reinterpret_cast<const char*>(tree.clocks.data()), tree.clocks.size() * sizeof(ClockRecord));
  expected_meta.append(reinterpret_cast<const char*>(tree.roots.data()), tree.roots.size() * sizeof(uint32_t));
  assert(tree_header.payload_size == expected_meta.size());
  assert(read_text_file(tree_path).substr(sizeof(GeometryFileHeader)) == expected_meta);

  const auto repeated = export_geometry_snapshot(design, layout, bulk_dir, std::nullopt, {}, clock_options);
  assert(repeated.ok && repeated.reused_side_file_count == 9 && repeated.written_side_file_count == 14);
  assert(bulk_dir / manifest_value(repeated.manifest_path, "view") == view);
  assert(bulk_dir / manifest_value(repeated.manifest_path, "clock_tree_meta") != tree_path);
  std::filesystem::remove_all(root);
}

// Use the on-disk v1 rectangles as the oracle, including duplicate rectangles and line end caps.
using RectKey = std::array<int32_t, 5>;
using RectBag = std::multiset<RectKey>;

RectKey rect_key(LayerId layer, Rect32 r)
{
  return {layer, r.lx, r.ly, r.hx, r.hy};
}

std::filesystem::path side_file(const std::filesystem::path& manifest, const char* key)
{
  const auto value = manifest_value(manifest, key);
  assert(!value.empty());
  return manifest.parent_path() / value;
}

void expand_grid_file(const std::filesystem::path& manifest, Rect32 die, RectBag& rects)
{
  std::map<std::string, LayerId> layers;
  std::ifstream catalog(side_file(manifest, "layers"));
  std::string line;
  std::getline(catalog, line);
  while (std::getline(catalog, line)) {
    std::istringstream row(line);
    std::string field;
    LayerId layer;
    row >> layer;
    for (int i = 0; i < 7; ++i)
      row >> field;
    assert(row);
    layers.emplace(field, layer);
  }
  std::ifstream grids(side_file(manifest, "grids"));
  std::getline(grids, line);
  const auto before = rects.size();
  while (std::getline(grids, line)) {
    std::istringstream row(line);
    std::string kind, axis, names;
    int index, start, step, count, width;
    assert(row >> kind >> index >> axis >> start >> step >> count >> width);
    assert(axis == "x" || axis == "y");
    std::vector<LayerId> ids;
    if (kind == "track") {
      assert(row >> names);
      std::istringstream list(names);
      while (std::getline(list, names, ','))
        ids.push_back(layers.at(names));
    } else {
      assert(kind == "gcell");
      ids.push_back(0);
    }
    const int half = (std::max(1, width) + 1) / 2;
    for (auto layer : ids) {
      for (int i = 0; i < count; ++i) {
        const int p = start + i * step;
        const auto box = axis == "x" ? Rect32{p - half, die.ly - half, p + half, die.hy + half}
                                     : Rect32{die.lx - half, p - half, die.hx + half, p + half};
        rects.insert(rect_key(layer, box));
      }
    }
  }
  assert(rects.size() - before == 3 * 2 + 2);
}

void check_instanced_clock_owners(const SnapshotReadResult& snapshot, const GeometryStore& store)
{
  const auto& manifest = snapshot.manifest_path;
  assert(manifest_value(manifest, "clock_tree_schema_version") == "1");
  const auto path = side_file(manifest, "clock_tree_nodes");
  const auto header = read_header(path);
  assert(header.schema_version == snapshot.schema_version && header.record_size == sizeof(ClockNodeRecord));
  assert(header.record_count == snapshot.instances.size() + 1);
  const auto strings = read_text_file(side_file(manifest, "clock_tree_strings")).substr(sizeof(GeometryFileHeader));
  std::ifstream nodes(path, std::ios::binary);
  nodes.seekg(sizeof(GeometryFileHeader));
  std::set<uint32_t> mapped;
  for (size_t i = 0; i < header.record_count; ++i) {
    ClockNodeRecord node;
    assert(nodes.read(reinterpret_cast<char*>(&node), sizeof(node)));
    if (!node.instance_size) {
      assert(node.owner_index == UINT32_MAX && !(node.flags & kClockNodeOwnerValid));
      continue;
    }
    assert((node.flags & kClockNodeOwnerValid) && node.owner_index >= snapshot.owner_count);
    const auto& instance = snapshot.instances.at(node.owner_index - snapshot.owner_count);
    assert(local_name_by_id(store, instance.name_id) == strings.substr(node.instance_offset, node.instance_size));
    mapped.insert(node.owner_index);
  }
  assert(mapped.size() == snapshot.instances.size());
}

void check_instanced_required_files(const std::filesystem::path& manifest)
{
  const auto text = read_text_file(manifest);
  assert(text.find("\nview=") == std::string::npos);
  const auto altered = manifest.parent_path() / "invalid.manifest";
  GeometryStore store;
  GeometrySnapshotReader reader;
  const auto check_file = [&](const char* key) {
    const auto path = side_file(manifest, key);
    const auto hidden = path.string() + ".hidden";
    std::filesystem::rename(path, hidden);
    assert(!reader.read({manifest}, store).ok);
    std::filesystem::rename(hidden, path);
    const auto entry = std::string(key) + "=" + manifest_value(manifest, key) + "\n";
    auto missing = text;
    missing.erase(missing.find(entry), entry.size());
    std::ofstream(altered) << missing;
    assert(!reader.read({altered}, store).ok);
  };
  for (const char* key : {"meta",   "shapes",       "owners",        "payload",   "names",      "name_index",   "sidmap",        "delta",
                          "layers", "sites",        "masters",       "vias",      "grids",      "connectivity", "nets",          "buses",
                          "groups", "masters_geom", "masters_rects", "vias_geom", "vias_rects", "instances",    "via_instances", "wires"})
    check_file(key);
  auto missing = text;
  missing.erase(missing.find("wire_count="), std::strlen("wire_count="));
  std::ofstream(altered) << missing;
  assert(!reader.read({altered}, store).ok);
  for (const char* key : {"wires", "via_instances"}) {
    const auto path = side_file(manifest, key);
    auto header = read_header(path);
    const auto set_base = [&](ShapeId base) {
      header.reserved0 = base;
      std::fstream(path, std::ios::binary | std::ios::in | std::ios::out).write(reinterpret_cast<const char*>(&header), sizeof(header));
    };
    const auto base = header.reserved0;
    set_base(base + 1);
    assert(!reader.read({manifest}, store).ok);
    set_base(base);
  }
  for (const char* view : {"view=\n", "view=geometry.view.bin\n"}) {
    std::ofstream(altered) << text << view;
    assert(!reader.read({altered}, store).ok);
  }
  assert(reader.read({manifest}, store).ok);
}

void check_idb_thumbnail(idb::IdbDesign& design, idb::IdbLayout& layout, const std::filesystem::path& path)
{
  constexpr uint32_t width = 320, height = 192;
  assert(render_idb_thumbnail_png(design, layout, path, width, height));
  const auto png = read_text_file(path);
  assert(png.starts_with("\x89PNG\r\n\x1a\n"));
  auto be32 = [&](size_t pos) {
    uint32_t value = 0;
    for (int i = 0; i < 4; ++i)
      value = (value << 8) | static_cast<uint8_t>(png.at(pos + i));
    return value;
  };
  std::string compressed;
  size_t pos = 8;
  while (pos < png.size()) {
    const size_t n = be32(pos);
    assert(pos + n + 12 <= png.size());
    const auto type = png.substr(pos + 4, 4);
    assert(crc32(0, reinterpret_cast<const Bytef*>(png.data() + pos + 4), n + 4) == be32(pos + 8 + n));
    if (pos == 8) {
      assert(type == "IHDR" && n == 13 && be32(pos + 8) == width && be32(pos + 12) == height);
      assert(png[pos + 16] == 8 && png[pos + 17] == 2);  // RGB8
    }
    if (type == "IDAT")
      compressed.append(png, pos + 8, n);
    pos += n + 12;
    if (pos == png.size())
      assert(type == "IEND" && n == 0);
  }
  std::vector<Bytef> pixels(height * (1 + 3 * width));
  uLongf size = pixels.size();
  assert(uncompress(pixels.data(), &size, reinterpret_cast<const Bytef*>(compressed.data()), compressed.size()) == Z_OK);
  assert(size == pixels.size());
  for (size_t y = 0; y < height; ++y)
    assert(pixels[y * (1 + 3 * width)] <= 4);
}

void check_zlib_display(const std::filesystem::path& raw_path, const std::filesystem::path& compressed_path)
{
  const auto raw = read_text_file(raw_path);
  const auto compressed = read_text_file(compressed_path);
  const auto le = [](const std::string& bytes, size_t pos, size_t n) {
    uint64_t value = 0;
    for (size_t i = 0; i < n; ++i)
      value |= uint64_t{static_cast<uint8_t>(bytes.at(pos + i))} << (8 * i);
    return value;
  };
  assert(compressed.starts_with("ECOSDSP1") && le(compressed, 8, 4) == 1 && le(compressed, 12, 4) == 3 && le(compressed, 20, 4) == 0);
  const auto start = 40 + le(compressed, 16, 4);
  const auto count = le(compressed, 24, 8);
  const auto index = le(compressed, 32, 8);
  assert(le(raw, 12, 4) == 2 && le(raw, 24, 8) == count && le(raw, 32, 8) == start + index);
  assert(raw.substr(40, start - 40) == compressed.substr(40, start - 40));
  assert(nlohmann::json::parse(compressed.substr(40, start - 40)).contains("kind"));
  std::string decoded(index + (count + 1) * 8, '\0');
  uLongf size = decoded.size();
  uLong source = compressed.size() - start;
  assert(uncompress2(reinterpret_cast<Bytef*>(decoded.data()), &size, reinterpret_cast<const Bytef*>(compressed.data() + start), &source)
         == Z_OK);
  assert(size == decoded.size() && start + source == compressed.size() && decoded == raw.substr(start));
  assert(le(decoded, index, 8) == 0 && le(decoded, index + count * 8, 8) == index);
  for (size_t i = 0; i < count; ++i) {
    const auto first = le(decoded, index + i * 8, 8);
    const auto last = le(decoded, index + (i + 1) * 8, 8);
    assert(first < last && last <= index && nlohmann::json::from_msgpack(decoded.begin() + first, decoded.begin() + last).is_object());
  }
}

void test_instanced_snapshot_round_trip()
{
  const auto root = std::filesystem::temp_directory_path() / "geometry_instanced_round_trip";
  std::filesystem::remove_all(root);
  idb::IdbLayout layout;
  layout.initDie(10, 20, 5100, 3100);
  auto* bottom = layout.get_layers()->set_layer("M1", "ROUTING");
  auto* cut = layout.get_layers()->set_layer("V1", "CUT");
  auto* top = layout.get_layers()->set_layer("M2", "ROUTING");
  auto* track = layout.get_track_grid_list()->add_track_grid();
  track->get_track()->set_direction(idb::IdbTrackDirection::kDirectionX);
  track->get_track()->set_start(103);
  track->get_track()->set_pitch(231);
  track->get_track()->set_width(5);
  track->set_track_number(3);
  track->add_layer_list(bottom);
  track->add_layer_list(top);
  auto* gcell = layout.get_gcell_grid_list()->add_gcell_grid();
  gcell->set_direction(idb::IdbTrackDirection::kDirectionY);
  gcell->set_start(84);
  gcell->set_space(321);
  gcell->set_num(2);

  using O = idb::IdbOrient;
  constexpr std::array orientations{O::kN_R0, O::kW_R90, O::kS_R180, O::kE_R270, O::kFS_MX, O::kFN_MY, O::kFW_MX90, O::kFE_MY90};
  idb::IdbViaMaster via_master;
  via_master.set_name("V12");
  via_master.set_type_fixed();
  via_master.get_bottom_layer_shape()->set_layer(bottom);
  via_master.get_bottom_layer_shape()->add_rect(-12, -4, 9, 7);
  via_master.get_cut_layer_shape()->set_layer(cut);
  via_master.get_cut_layer_shape()->add_rect(-5, -3, -1, 2);
  via_master.get_cut_layer_shape()->add_rect(1, -3, 5, 2);
  via_master.get_top_layer_shape()->set_layer(top);
  via_master.get_top_layer_shape()->add_rect(-8, -6, 11, 5);
  auto via_at = [&](int x, int y, O orient) {
    auto* via = new idb::IdbVia();
    via->set_instance_reference(&via_master);
    via->set_coordinate(x, y);
    via->set_orient(orient);
    via->set_mask({3, 2, 1});
    return via;
  };

  idb::IdbCellMaster cell;
  cell.set_name("DFF");
  cell.set_type(idb::CellMasterType::kBlock);
  cell.set_origin_x(13);
  cell.set_origin_y(17);
  cell.set_width(173);
  cell.set_height(91);
  cell.add_term("CK")->set_direction(idb::IdbConnectDirection::kInput);
  auto* pin = cell.add_term("VDD");
  pin->set_type(idb::IdbConnectType::kPower);
  pin->set_average_position(26, 20);
  pin->set_bounding_box(4, 7, 123, 67);
  auto* first = pin->add_port();
  auto* metal = first->add_layer_shape();
  metal->set_layer(bottom);
  metal->add_rect(4, 7, 37, 24);
  metal->add_rect(45, 12, 57, 21);
  first->add_via(via_at(26, 20, O::kFN_MY));
  auto* second = pin->add_port()->add_layer_shape();
  second->set_layer(bottom);
  second->add_rect(4, 7, 37, 24);  // Deliberate duplicate: two independent PORTs.
  second->add_rect(84, 44, 123, 67);
  auto* obs = cell.add_obs()->add_obs_layer()->get_shape();
  obs->set_layer(top);
  obs->add_rect(60, 30, 81, 39);
  obs->add_rect(90, 47, 106, 56);

  idb::IdbDesign design(&layout);
  auto* clk = design.get_net_list()->add_net("clk");
  clk->set_connect_type(idb::IdbConnectType::kClock);
  auto* input = design.get_io_pin_list()->add_pin_list("clk");
  input->set_as_io();
  input->set_location(100, 200);
  input->set_term()->set_direction(idb::IdbConnectDirection::kInput);
  input->get_via_list().push_back(via_at(100, 200, O::kNone));
  clk->add_io_pin(input);
  auto* route = clk->get_wire_list()->add_wire()->add_segment();
  route->set_layer(bottom);
  route->set_is_via(true);
  // The instance record index must differ from the IDB path for clock owner lookups.
  design.get_instance_list()->add_instance("unplaced")->set_status_unplaced();
  for (int i = 0; i < 8; ++i) {
    auto* instance = design.get_instance_list()->add_instance("u" + std::to_string(i));
    instance->set_id(100 + i);
    instance->set_cell_master(&cell);
    instance->set_status_placed();
    instance->set_orient(orientations[i], false);
    auto* halo = instance->set_halo();
    halo->set_extend_lef(3);
    halo->set_extend_bottom(5);
    halo->set_extend_right(7);
    halo->set_extend_top(11);
    instance->set_coodinate(400 + 500 * i, 1700);
    auto* ck = instance->get_pin("CK");
    ck->set_average_coordinate(420 + 500 * i, 1720);
    clk->add_instance_pin(ck);
    if (i == 0) {
      auto* extra = new idb::IdbLayerShape();
      extra->set_layer(top);
      extra->add_rect(410, 1710, 430, 1721);
      ck->get_port_box_list().push_back(extra);  // Dynamic pin survives as a flat exception.
    }
    auto* via = via_at(300 + 220 * i, 300, orientations[i]);
    if (i == 2)
      via->set_name("custom_V12");
    route->set_via(via);
  }
  auto* pdn = design.createOrFindSpecialNet("VDD", idb::IdbConnectType::kPower)->get_wire_list()->add_wire()->add_segment();
  pdn->set_layer(bottom);
  pdn->set_route_width(40);
  pdn->add_point(600, 800);
  pdn->add_point(1000, 800);
  pdn->set_mask(2);
  pdn->set_is_via(true);
  pdn->set_via(via_at(1000, 800, O::kFE_MY90));
  assert(pdn->set_via_array({3, 2, 200, 300}));
  pdn->set_bounding_box();
  design.get_fill_list()->add_fill_via(via_at(0, 0, O::kFW_MX90))->add_coordinate(2400, 650);

  ClockTreeCollectOptions clock;
  clock.stage = ClockTreeStage::kPostFloorplan;
  GeometryDrcDistribution drc;
  drc["Short"]["M1"].push_back({{10, 20, 30, 40}, {"clk"}, {}, 12});
  const auto flat = export_geometry_snapshot(design, layout, root / "flat", drc);
  const auto packed = export_geometry_snapshot_v2(design, layout, root / "packed", drc, {}, clock);
  assert(flat.ok && packed.ok);
  GeometryStore v1, v2;
  GeometrySnapshotReader reader;
  const auto old = reader.read({flat.manifest_path}, v1);
  const auto data = reader.read({packed.manifest_path}, v2);
  assert(old.ok && old.schema_version == 1 && data.ok && data.schema_version == 2);
  assert(data.master_geometries.size() == 1 && data.instances.size() == 8);
  assert(data.shape_count == 6 && data.owner_count == data.shape_count);
  assert(packed.wire_count == 1 && data.wires.size() == 1 && manifest_value(packed.manifest_path, "wire_count") == "1");
  const auto wires = read_header(side_file(packed.manifest_path, "wires"));
  const auto vias = read_header(side_file(packed.manifest_path, "via_instances"));
  assert(wires.record_size == 40 && wires.reserved0 == data.wire_base_shape_id && !wires.flags);
  assert(vias.record_size == 48 && vias.reserved0 == data.via_base_shape_id && !vias.flags);
  assert(data.via_geometries.size() == 1 && data.via_instances.size() == 8 + 6 + 1 + 8);
  assert(!std::filesystem::exists(side_file(packed.manifest_path, "meta").parent_path() / "geometry.view.bin"));
  const auto& master = data.master_geometries.front();
  assert(master.origin_x == 13 && master.origin_y == 17 && master.pin_rect_count == 4 && master.rect_count == 6);
  for (uint32_t i = 0; i < master.rect_count; ++i) {
    const auto& r = data.master_rects.at(master.rect_first + i);
    if (i < 4) {
      assert(r.kind == 0 && local_name_by_id(v2, r.pin_name_id) == "VDD");
      assert(r.path1 == 1 && r.path2 == i / 2 && r.path3 == i % 2);
      const auto* source = pin->get_port_list().at(r.path2)->get_layer_shape().at(0)->get_rect_list().at(r.path3);
      assert(r.local_rect.lx == source->get_low_x() && r.local_rect.ly == source->get_low_y());
      assert(r.local_rect.hx == source->get_high_x() && r.local_rect.hy == source->get_high_y());
    } else {
      assert(r.kind == 1 && !r.pin_name_id && r.path1 == 0 && r.path2 == i - 4 && r.path3 == 0);
    }
  }

  RectBag expected, expanded;
  for (const auto& r : v1.records())
    expected.insert(rect_key(r.layer_id, r.bbox));
  ShapeId next = 1;
  Rect32 die{};
  const auto counts = v2.count_alive_shapes_by_owner_type();
  assert(counts.at(OwnerType::kFill) == 4 && counts.at(OwnerType::kInstancePinPortShape) == 1);
  assert(counts.size() == 3);
  for (const auto& r : v2.records()) {
    assert(r.id == next);
    ++next;
    const auto& owner = v2.owners()[r.owner_index];
    if (owner.type == OwnerType::kDie)
      die = r.bbox;
    expanded.insert(rect_key(r.layer_id, r.bbox));
  }
  assert(data.wire_base_shape_id == next);
  const auto& wire = data.wires.front();
  assert(wire.is_special == 1 && wire.mask == 2);
  expanded.insert(rect_key(wire.layer_id, wire.rect));
  next += data.wires.size();
  assert(data.via_base_shape_id == next);
  size_t array_count = 0, regular_count = 0, pin_count = 0, io_count = 0;
  for (const auto& via : data.via_instances) {
    ++next;
    const auto& geom = data.via_geometries.at(via.via_master_id);
    assert(geom.rect_count == 4 && via.mask_bottom == 1 && via.mask_cut == 2 && via.mask_top == 3);
    const auto parent = static_cast<OwnerType>(via.owner_id >> 56U);
    if (parent == OwnerType::kSpecialWireSegment) {
      assert(via.path2 == array_count && via.x == 1000 + 200 * int(array_count % 3) && via.y == 800 + 300 * int(array_count / 3));
      assert(via.orient == 7);
      ++array_count;
    } else if (parent == OwnerType::kNetWireSegment) {
      assert(via.path2 == regular_count && via.orient == regular_count);
      const auto name = local_name_by_id(v2, via.local_name_id ? via.local_name_id : geom.local_name_id);
      assert(name.starts_with(regular_count == 2 ? "via:custom_V12 master:V12 " : "via:V12 master:V12 "));
      ++regular_count;
    } else if (parent == OwnerType::kInstancePinPortShape) {
      assert(via.path0 == pin_count + 1 && via.path1 == 1 && via.path2 == 0 && via.orient == 5);
      ++pin_count;
    } else {
      assert(parent == OwnerType::kIoPinPortShape && via.orient == 0);
      ++io_count;
    }
    for (uint32_t i = 0; i < geom.rect_count; ++i) {
      const auto& r = data.via_rects.at(geom.rect_first + i);
      assert(r.part == (i == 0 ? 0 : i == 3 ? 2 : 1));
      expanded.insert(rect_key(r.layer_id, transform_via_rect(r.local_rect, via.x, via.y, via.orient)));
    }
  }
  assert(array_count == 6 && regular_count == 8 && pin_count == 8 && io_count == 1);
  for (size_t i = 0; i < data.instances.size(); ++i) {
    const auto& instance = data.instances[i];
    assert(instance.shape_id == next && instance.path0 == i + 1 && instance.orient == i);
    expanded.insert(rect_key(0, instance.bbox));
    assert(instance.has_halo && instance.halo_shape_id_off == 1);
    next += 2;
    expanded.insert(rect_key(0, instance.halo_bbox));
    const auto& geom = data.master_geometries.at(instance.master_id);
    for (uint32_t j = 0; j < geom.rect_count; ++j) {
      const auto& r = data.master_rects.at(geom.rect_first + j);
      const auto world = transform_instance_rect(r.local_rect, instance.x, instance.y, geom.width, geom.height, instance.orient);
      expanded.insert(rect_key(r.layer_id, world));
    }
  }
  expand_grid_file(packed.manifest_path, die, expanded);
  assert(expanded == expected);
  assert(read_header(side_file(packed.manifest_path, "sidmap")).record_count == data.shape_count);
  std::ifstream meta_file(side_file(packed.manifest_path, "meta"), std::ios::binary);
  meta_file.seekg(sizeof(GeometryFileHeader));
  GeometryMetaRecord meta;
  assert(meta_file.read(reinterpret_cast<char*>(&meta), sizeof(meta)) && meta.next_shape_id == next);
  meta_file.close();
  check_instanced_clock_owners(data, v2);
  check_instanced_required_files(packed.manifest_path);

  assert(v2.next_shape_id() == next);
  for (const char* key : {"connectivity", "nets", "buses", "groups", "drc"})
    check_zlib_display(side_file(flat.manifest_path, key), side_file(packed.manifest_path, key));
  check_idb_thumbnail(design, layout, root / "idb.png");
  std::filesystem::remove_all(root);
}

void test_v2_compression_and_reuse()
{
  const auto dir = std::filesystem::temp_directory_path() / "geometry_v2_compression";
  std::filesystem::remove_all(dir);
  const auto write = [&](size_t flat_count, size_t bytes) {
    GeometryStore store(GeometryStoreOptions{.bulk_export = true});
    store.add_local_name(std::string(bytes, 'n'));
    for (size_t i = 0; i < flat_count; ++i)
      store.add_rect(1, {10, 20, 30, 40}, OwnerRef{.type = OwnerType::kBlockage, .owner_id = i});
    SnapshotWriteOptions options{dir};
    auto& data = options.instanced.emplace();
    data.wire_base_shape_id = store.next_shape_id();
    for (uint32_t i = 0; i < 128; ++i)
      data.wires.push_back({1, i, 0, 0, 2, 0, 0, 1, {10, 20, 30, 40}});
    data.via_geometries.emplace_back().local_bbox = {-1, -2, 3, 4};
    data.via_base_shape_id = data.wire_base_shape_id + data.wires.size();
    for (int i = 0; i < 1100; ++i)
      data.via_instances.emplace_back().x = i;
    store.reserve_instanced_shape_ids(data.via_base_shape_id + data.via_instances.size() - 1);
    auto& tree = options.clock_tree.emplace();
    tree.strings.assign(bytes, 'c');
    tree.meta.string_size = bytes;
    return GeometrySnapshotWriter{}.write(store, options);
  };
  const auto manifest = dir / "geometry.manifest";
  const auto path = [&](const char* key) { return side_file(manifest, key); };
  {
    idb::IdbLayout layout;
    idb::IdbDesign design(&layout);
    GeometryStore empty;
    assert(export_geometry_snapshot_v2(design, layout, dir).ok);
    const auto data = GeometrySnapshotReader{}.read({manifest}, empty);
    assert(data.ok && data.wires.empty() && data.via_instances.empty() && !data.wire_base_shape_id && !data.via_base_shape_id);
    assert(!read_header(path("wires")).reserved0 && !read_header(path("via_instances")).reserved0);
  }
  const auto valid = [&] {
    GeometryStore store;
    return GeometrySnapshotReader{}.read({manifest}, store).ok;
  };
  assert(write(255, 4095).ok && valid());
  for (const char* key : {"names", "clock_tree_strings"}) {
    const auto header = read_header(path(key));
    assert(header.payload_size == 4095 && !header.flags && std::filesystem::file_size(path(key)) == 56 + 4095);
  }
  const auto old_wires = path("wires");
  const auto old_vias = path("via_instances");
  assert(write(256, 4096).ok);
  GeometryStore store;
  const auto data = GeometrySnapshotReader{}.read({manifest}, store);
  assert(data.ok && data.wires.size() == 128 && data.via_instances.size() == 1100 && data.via_instances.back().x == 1099);
  assert(data.wire_base_shape_id == 257 && data.via_base_shape_id == 385 && store.next_shape_id() == 1485);
  for (const char* key : {"names", "clock_tree_strings"}) {
    const auto header = read_header(path(key));
    assert(header.payload_size == 4096 && header.flags == kGeometryFileFlagZlib);
  }
  const auto wires = path("wires");
  const auto vias = path("via_instances");
  for (const auto& [before, after] : {std::pair{old_wires, wires}, std::pair{old_vias, vias}}) {
    assert(before != after && read_header(after).reserved0 == read_header(before).reserved0 + 1);
    assert(read_text_file(before).substr(56) == read_text_file(after).substr(56));
  }
  for (const char* key : {"shapes", "owners", "payload", "sidmap", "wires", "via_instances"})
    assert(read_header(path(key)).flags == kGeometryFileFlagZlib);
  const auto reused = write(256, 4096);
  assert(reused.ok && reused.reused_side_file_count == 15 && path("wires") == wires && path("via_instances") == vias);

  // Strings have no manifest count. A length mismatch must be rejected by the codec itself.
  const auto strings = path("clock_tree_strings");
  auto header = read_header(strings);
  for (uint64_t length : {4095, 4097, 4096}) {
    header.record_count = header.payload_size = length;
    std::fstream(strings, std::ios::binary | std::ios::in | std::ios::out).write(reinterpret_cast<const char*>(&header), sizeof(header));
    assert(valid() == (length == 4096));
  }
  const auto original = read_text_file(wires);
  const auto reject = [&](const std::string& bytes) {
    std::ofstream(wires, std::ios::binary).write(bytes.data(), bytes.size());
    assert(!valid());
  };
  reject(original.substr(0, original.size() - 1));
  reject(original + "x");
  auto unknown = original;
  unknown.at(offsetof(GeometryFileHeader, flags)) |= 2;
  reject(unknown);
  // The last file has the same payload but a different header; it cannot be reused.
  assert(write(256, 4096).ok && path("wires") != wires && valid());
  std::filesystem::remove_all(dir);
}

void test_snapshot_streaming_reuse_checks_all_chunks_and_exact_length()
{
  const auto dir = std::filesystem::temp_directory_path() / "geometry_streaming_reuse_test";
  std::filesystem::remove_all(dir);
  GeometryStore store(GeometryStoreOptions{.lod_pyramid = {.base_tile_size = 128, .lod_level_count = 2}, .bulk_export = true});
  // One full sidmap block plus a partial block. Other buffers cross the comparison boundary too.
  for (int i = 0; i < 4101; ++i) {
    OwnerRef owner{OwnerType::kInstanceBBox};
    owner.owner_id = 10000 + i;
    store.add_rect(1, {i, 0, i + 1, 10}, owner);
  }
  GeometrySnapshotWriter writer;
  SnapshotWriteOptions options{dir};
  const auto first = writer.write(store, options);
  assert(first.ok && first.reused_side_file_count == 0);
  const auto path = [&](const char* key) { return dir / manifest_value(first.manifest_path, key); };
  assert(read_header(path("view")).record_count == 33 + 17);  // Store-specific tile sizes 128 and 256.
  const auto sidmap = path("sidmap");
  const auto header = read_header(sidmap);
  assert(header.record_count == store.records().size() && header.record_size == sizeof(GeometrySidMapRecord));
  assert(header.payload_size == header.record_count * header.record_size);
  std::ifstream file(sidmap, std::ios::binary);
  file.seekg(sizeof(header));
  for (const auto& shape : store.records()) {
    GeometrySidMapRecord entry;
    assert(file.read(reinterpret_cast<char*>(&entry), sizeof(entry)));
    assert(entry.shape_id == shape.id && std::memcmp(&entry.owner, &store.owners()[shape.owner_index], sizeof(OwnerRef)) == 0);
  }
  assert(file.peek() == std::char_traits<char>::eof());
  file.close();

  const auto shapes = path("shapes");
  const auto view = path("view");
  const auto second = writer.write(store, options);
  assert(second.ok && second.reused_side_file_count == 9 && second.written_side_file_count == 9);
  assert(path("shapes") == shapes && path("sidmap") == sidmap);
  const std::array keys{"shapes", "sidmap", "delta", "payload", "owners"};
  std::vector<std::filesystem::path> originals;
  std::vector<std::string> contents;
  for (auto* key : keys) {
    originals.push_back(path(key));
    contents.push_back(read_text_file(path(key)));
  }
  // Same-length differences in the last block, a header-only mismatch, a short read and a trailing byte.
  for (size_t i = 0; i < 3; ++i) {
    std::fstream edit(originals[i], std::ios::in | std::ios::out | std::ios::binary);
    edit.seekp(-1, std::ios::end);
    edit.put(contents[i].back() ^ 1);
    assert(edit);
  }
  std::filesystem::resize_file(path("payload"), std::filesystem::file_size(path("payload")) - 1);
  std::ofstream(path("owners"), std::ios::binary | std::ios::app).put('x');
  const auto third = writer.write(store, options);
  assert(third.ok && third.reused_side_file_count == 4 && third.written_side_file_count == 14);
  assert(path("view") == view);
  for (size_t i = 0; i < keys.size(); ++i) {
    assert(path(keys[i]) != originals[i]);
    assert(read_text_file(path(keys[i])) == contents[i]);
    assert(read_text_file(originals[i]) != contents[i]);
  }
  std::filesystem::remove_all(dir);
}

void test_geometry_snapshot_writer_reuses_unchanged_binary_side_files()
{
  GeometryStore store;
  store.add_rect(1, Rect32{0, 0, 10, 20}, OwnerRef{OwnerType::kDie});
  const std::filesystem::path output_dir = std::filesystem::temp_directory_path() / "geometry_side_file_reuse_test";
  std::filesystem::remove_all(output_dir);

  GeometrySnapshotWriter writer;
  const SnapshotWriteResult first = writer.write(store, SnapshotWriteOptions{output_dir});
  assert(first.ok);
  assert(first.reused_side_file_count == 0);
  const std::filesystem::path manifest_path = output_dir / "geometry.manifest";
  const std::filesystem::path first_shapes = output_dir / manifest_value(manifest_path, "shapes");
  const std::filesystem::path first_owners = output_dir / manifest_value(manifest_path, "owners");
  const std::filesystem::path first_names = output_dir / manifest_value(manifest_path, "names");
  assert(std::filesystem::exists(first_shapes));
  assert(std::filesystem::exists(first_owners));
  assert(std::filesystem::exists(first_names));

  const SnapshotWriteResult second = writer.write(store, SnapshotWriteOptions{output_dir});
  assert(second.ok);
  assert(second.epoch != first.epoch);
  assert(second.reused_side_file_count >= 3);
  assert(second.written_side_file_count >= 9);
  assert(output_dir / manifest_value(manifest_path, "shapes") == first_shapes);
  assert(output_dir / manifest_value(manifest_path, "owners") == first_owners);
  assert(output_dir / manifest_value(manifest_path, "names") == first_names);
  assert(std::filesystem::exists(first_shapes));

  GeometryStore loaded;
  GeometrySnapshotReader reader;
  const SnapshotReadResult read_result = reader.read(SnapshotReadOptions{manifest_path}, loaded);
  assert(read_result.ok);
  assert(loaded.records().size() == 1);

  std::filesystem::remove_all(output_dir);
}

void test_geometry_snapshot_reader_round_trips_core_binary_files()
{
  GeometryStore store;

  OwnerRef rect_owner;
  rect_owner.type = OwnerType::kInstanceBBox;
  rect_owner.owner_id = 1001;
  rect_owner.path0 = 7;
  const ShapeId rect_id = store.add_rect(9, Rect32{10, 20, 30, 40}, rect_owner, 3);

  LinePayload line;
  line.begin = Point32{50, 60};
  line.end = Point32{80, 60};
  line.width = 6;
  OwnerRef line_owner;
  line_owner.type = OwnerType::kNetWireSegment;
  line_owner.owner_id = 2002;
  line_owner.path0 = 1;
  line_owner.path1 = 2;
  line_owner.mask = 0x12345678;
  line_owner.name_id = store.add_local_name("clk");
  assert(store.add_local_name("clk") == line_owner.name_id);
  const ShapeId line_id = store.add_line(11, line, line_owner);
  store.add_owner_name(OwnerType::kInstanceBBox, 1001, "u_round_trip");
  store.add_owner_name(OwnerType::kNetWireSegment, 2002, "clk");

  const std::filesystem::path output_dir = std::filesystem::temp_directory_path() / "geometry_reader_round_trip_test";
  std::filesystem::remove_all(output_dir);

  GeometrySnapshotWriter writer;
  const SnapshotWriteResult write_result = writer.write(store, SnapshotWriteOptions{output_dir});
  assert(write_result.ok);
  for (const auto* key : {"owners", "name_index", "sidmap"}) {
    const auto data = read_text_file(output_dir / manifest_value(write_result.manifest_path, key));
    const auto header = read_header(output_dir / manifest_value(write_result.manifest_path, key));
    for (size_t i = 0; i < header.record_count; ++i) {
      const size_t start
          = sizeof(GeometryFileHeader) + i * header.record_size + (header.file_kind == GeometryFileKind::kSidMap ? sizeof(ShapeId) : 0);
      assert(data.substr(start + 4, 4) == std::string(4, '\0'));
      if (header.file_kind != GeometryFileKind::kNameIndex && i == 1)
        assert(data.substr(start + 36, 4) == std::string(reinterpret_cast<const char*>(&line_owner.mask), 4));
    }
  }

  GeometryStore loaded;
  GeometrySnapshotReader reader;
  const SnapshotReadResult read_result = reader.read(SnapshotReadOptions{output_dir / "geometry.manifest"}, loaded);

  assert(read_result.ok);
  assert(read_result.shape_count == 2);
  assert(read_result.owner_count == 2);
  assert(read_result.payload_size == write_result.payload_size);
  assert(loaded.records().size() == 2);
  assert(loaded.owners().size() == 2);
  assert(loaded.payloads().size() == write_result.payload_size);
  assert(loaded.owner_of(line_id).mask == line_owner.mask);
  assert(loaded.owner_of(line_id).name_id == loaded.add_local_name("clk"));
  assert(loaded.name_records().size() == 3);
  assert(loaded.name_records()[0].name_offset == loaded.name_records()[2].name_offset);
  assert(loaded.name_payloads().size() == 15);

  const ShapeRecord* loaded_rect = loaded.find_shape(rect_id);
  const ShapeRecord* loaded_line = loaded.find_shape(line_id);

  assert(loaded_rect != nullptr);
  assert(loaded_rect->id == rect_id);
  assert(loaded_rect->layer_id == 9);
  assert(loaded_rect->flags == 3);
  assert(loaded_rect->bbox.lx == 10);
  assert(loaded_rect->bbox.hy == 40);
  assert(loaded.owner_of(rect_id).type == OwnerType::kInstanceBBox);
  assert(loaded.owner_of(rect_id).owner_id == 1001);
  assert(loaded.owner_of(rect_id).path0 == 7);

  assert(loaded_line != nullptr);
  assert(loaded_line->id == line_id);
  assert(loaded_line->kind == ShapeKind::kLine);
  assert(loaded_line->bbox.lx == 47);
  assert(loaded.owner_of(line_id).type == OwnerType::kNetWireSegment);
  assert(loaded.owner_of(line_id).path1 == 2);

  const std::vector<ShapeId> rect_hits = loaded.query_intersect(9, Rect32{15, 25, 16, 26});
  assert(rect_hits.size() == 1);
  assert(rect_hits[0] == rect_id);

  const std::vector<ShapeId> net_hits = loaded.query_owner(OwnerType::kNetWireSegment, 2002);
  assert(net_hits.size() == 1);
  assert(net_hits[0] == line_id);

  const std::vector<ShapeId> named_inst_hits = loaded.query_owner_name("u_round_trip");
  const std::vector<ShapeId> named_net_hits = loaded.query_owner_name("clk");
  assert(named_inst_hits.size() == 1);
  assert(named_inst_hits[0] == rect_id);
  assert(named_net_hits.size() == 1);
  assert(named_net_hits[0] == line_id);

  const ShapeId next_id = loaded.add_rect(1, Rect32{0, 0, 1, 1}, OwnerRef{OwnerType::kCore});
  assert(next_id == line_id + 1);

  std::filesystem::remove_all(output_dir);
}

void test_geometry_snapshot_reload_preserves_shape_id_and_version_during_rebuild()
{
  idb::IdbLayout layout;
  layout.initDie(0, 0, 1000, 800);
  idb::IdbDesign design(&layout);

  idb::IdbCellMaster master;
  master.set_name("persistent_master");
  master.set_width(50);
  master.set_height(30);

  idb::IdbInstance* instance = design.get_instance_list()->add_instance("u_persistent");
  instance->set_id(501);
  instance->set_cell_master(&master);
  instance->set_coodinate(100, 200);
  instance->set_status_placed();

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);
  const ShapeId original_id = store.query_owner(OwnerType::kInstanceBBox, 501)[0];

  GeometryEditCommand command;
  command.command_id = 9901;
  command.shape_id = original_id;
  command.expected_version = 1;
  command.op = GeometryEditOp::kMoveShape;
  command.requested_bbox = Rect32{300, 400, 350, 430};
  GeometryEditApplier applier;
  const GeometryEditResult edit_result = applier.apply_edit(command, design, store);
  assert(edit_result.status == GeometryEditStatus::kAccepted);
  assert(edit_result.new_version == 2);

  const std::filesystem::path output_dir = std::filesystem::temp_directory_path() / "geometry_persistent_rebuild_test";
  std::filesystem::remove_all(output_dir);
  GeometrySnapshotWriter writer;
  assert(writer.write(store, SnapshotWriteOptions{output_dir}).ok);

  GeometryStore reloaded;
  GeometrySnapshotReader reader;
  assert(reader.read(SnapshotReadOptions{output_dir / "geometry.manifest"}, reloaded).ok);
  builder.rebuild_from_design(design, layout, reloaded);

  const std::vector<ShapeId> rebuilt_shapes = reloaded.query_owner(OwnerType::kInstanceBBox, 501);
  assert(rebuilt_shapes.size() == 1);
  assert(rebuilt_shapes[0] == original_id);
  assert(reloaded.find_shape(original_id)->version == 2);
  assert(reloaded.find_shape(original_id)->bbox.lx == 300);
  assert(reloaded.delta_events().empty());

  std::filesystem::remove_all(output_dir);
}

void test_geometry_snapshot_apply_edit_on_reloaded_store_is_incremental_without_rebuild()
{
  idb::IdbLayout layout;
  idb::IdbDesign design(&layout);

  idb::IdbCellMaster master;
  master.set_name("incremental_master");
  master.set_width(40);
  master.set_height(20);

  idb::IdbInstance* instance = design.get_instance_list()->add_instance("u_incremental");
  instance->set_id(601);
  instance->set_cell_master(&master);
  instance->set_coodinate(10, 20);
  instance->set_status_placed();

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);
  const std::vector<ShapeId> original_shapes = store.query_owner(OwnerType::kInstanceBBox, 601);
  assert(original_shapes.size() == 1);
  const ShapeId original_id = original_shapes[0];

  const std::filesystem::path output_dir = std::filesystem::temp_directory_path() / "geometry_incremental_apply_edit_test";
  std::filesystem::remove_all(output_dir);
  GeometrySnapshotWriter writer;
  assert(writer.write(store, SnapshotWriteOptions{output_dir}).ok);

  GeometryStore reloaded;
  GeometrySnapshotReader reader;
  assert(reader.read(SnapshotReadOptions{output_dir / "geometry.manifest"}, reloaded).ok);
  assert(reloaded.delta_events().empty());

  GeometryEditCommand command;
  command.command_id = 9902;
  command.shape_id = original_id;
  command.expected_version = 1;
  command.op = GeometryEditOp::kMoveShape;
  command.requested_bbox = Rect32{110, 220, 150, 240};

  GeometryEditApplier applier;
  const GeometryEditResult edit_result = applier.apply_edit(command, design, reloaded);
  assert(edit_result.status == GeometryEditStatus::kAccepted);
  assert(edit_result.new_version == 2);

  const std::vector<ShapeId> edited_shapes = reloaded.query_owner(OwnerType::kInstanceBBox, 601);
  assert(edited_shapes.size() == 1);
  assert(edited_shapes[0] == original_id);
  assert(reloaded.find_shape(original_id)->version == 2);
  assert(reloaded.find_shape(original_id)->bbox.lx == 110);
  assert(reloaded.find_shape(original_id)->bbox.hy == 240);
  assert(reloaded.delta_events().size() == 1);
  assert(reloaded.delta_events()[0].command_id == 9902);
  assert(reloaded.delta_events()[0].op == GeometryDeltaOp::kUpdate);
  assert(reloaded.delta_events()[0].shape_id == original_id);
  assert(reloaded.dirty_lod_tile_count() > 0);

  const size_t dirty_tiles_before_write = reloaded.dirty_lod_tile_count();
  const SnapshotWriteResult write_result = writer.write(reloaded, SnapshotWriteOptions{output_dir});
  assert(write_result.ok);
  assert(write_result.dirty_lod_tile_count == dirty_tiles_before_write);
  assert(write_result.dirty_lod_rebuild_candidate_count > 0);
  const std::filesystem::path delta_path = output_dir / manifest_value(output_dir / "geometry.manifest", "delta");
  const GeometryFileHeader delta_header = read_header(delta_path);
  assert(delta_header.file_kind == GeometryFileKind::kDelta);
  assert(delta_header.record_count == 1);
  assert(reloaded.dirty_lod_tile_count() == 0);

  std::filesystem::remove_all(output_dir);
}

void test_snapshot_display_failure_preserves_manifest()
{
  const auto directory = std::filesystem::temp_directory_path() / "geometry_oversized_net_test";
  std::filesystem::remove_all(directory);
  GeometryStore store;
  GeometrySnapshotWriter writer;
  SnapshotWriteOptions options{directory};
  const auto first = writer.write(store, options);
  assert(first.ok);
  const auto previous_nets = manifest_value(first.manifest_path, "nets");
  options.nets.push_back({std::string(64 * 1024 * 1024, 'n'), "signal"});
  const auto failed = writer.write(store, options);
  assert(!failed.ok);
  assert(manifest_value(first.manifest_path, "nets") == previous_nets);
  const auto display = directory / "epochs" / std::to_string(failed.epoch) / "geometry.nets.gdisplay";
  assert(!std::filesystem::exists(display) && !std::filesystem::exists(display.string() + ".tmp"));
  std::filesystem::remove_all(directory);
}

void test_clock_tree_collector_skips_inout_pad_self_loop_and_orients_primary_input()
{
  idb::IdbLayout layout;
  layout.initDie(0, 0, 1000, 1000);
  idb::IdbDesign design(&layout);

  idb::IdbCellMaster pad_master;
  pad_master.set_name("PDBSDU");
  pad_master.set_width(50);
  pad_master.set_height(100);
  idb::IdbTerm* pad_term = pad_master.add_term("PAD");
  pad_term->set_direction(idb::IdbConnectDirection::kInOut);
  idb::IdbTerm* c_term = pad_master.add_term("C");
  c_term->set_direction(idb::IdbConnectDirection::kOutput);

  idb::IdbInstance* pad_inst = design.get_instance_list()->add_instance("u_clk_pad.u_PDBSDU");
  pad_inst->set_id(801);
  pad_inst->set_cell_master(&pad_master);
  pad_inst->set_coodinate(100, 100);
  pad_inst->set_status_placed();
  idb::IdbPin* pad_pin = pad_inst->get_pin_list()->add_pin_list("PAD");
  pad_pin->set_instance(pad_inst);
  pad_pin->set_term(pad_term);
  pad_pin->set_average_coordinate(120, 150);
  idb::IdbPin* c_pin = pad_inst->get_pin_list()->add_pin_list("C");
  c_pin->set_instance(pad_inst);
  c_pin->set_term(c_term);
  c_pin->set_average_coordinate(130, 150);

  idb::IdbPin* clk_io_pin = design.get_io_pin_list()->add_pin_list("clk");
  clk_io_pin->set_id(802);
  clk_io_pin->set_as_io();
  clk_io_pin->set_location(10, 150);
  idb::IdbTerm* clk_io_term = clk_io_pin->set_term();
  clk_io_term->set_name("clk");
  clk_io_term->set_direction(idb::IdbConnectDirection::kInput);

  idb::IdbNet* clk_net = design.get_net_list()->add_net("clk");
  clk_net->set_id(901);
  clk_net->set_connect_type(idb::IdbConnectType::kClock);
  clk_net->add_io_pin(clk_io_pin);
  clk_net->add_instance_pin(pad_pin);

  GeometryStore store;
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  ClockTreeCollectOptions options;
  options.stage = ClockTreeStage::kPostFloorplan;
  options.timing_unavailable_reason = "post_floorplan topology only";
  const std::optional<ClockTreeSnapshot> post_fp_snapshot = collect_clock_tree_snapshot(design, layout, store, options);
  assert(post_fp_snapshot.has_value());
  assert(post_fp_snapshot->clocks.size() == 1);
  assert(post_fp_snapshot->nodes.size() == 2);
  assert(post_fp_snapshot->edges.size() == 1);
  assert(post_fp_snapshot->edges[0].from_node != post_fp_snapshot->edges[0].to_node);
  assert(post_fp_snapshot->nodes[post_fp_snapshot->edges[0].from_node].kind == static_cast<uint8_t>(ClockNodeKind::kRootPort));

  const std::filesystem::path output_dir = std::filesystem::temp_directory_path() / "geometry_clock_tree_inout_pad_test";
  std::filesystem::remove_all(output_dir);
  const SnapshotWriteResult exported = export_geometry_snapshot(design, layout, output_dir, std::nullopt, {}, options);
  assert(exported.ok);
  assert(exported.clock_tree_clock_count == 1);
  assert(exported.clock_tree_node_count == 2);
  assert(exported.clock_tree_edge_count == 1);

  idb::IdbNet* core_clk_net = design.get_net_list()->add_net("core_clk");
  core_clk_net->set_id(902);
  core_clk_net->set_connect_type(idb::IdbConnectType::kClock);
  core_clk_net->add_instance_pin(c_pin);
  const std::optional<ClockTreeSnapshot> with_c_snapshot = collect_clock_tree_snapshot(design, layout, store, options);
  assert(with_c_snapshot.has_value());
  assert(with_c_snapshot->nodes.size() == 3);
  assert(with_c_snapshot->edges.size() == 2);
  for (const ClockEdgeRecord& edge : with_c_snapshot->edges) {
    assert(edge.from_node != edge.to_node);
  }
  const SnapshotWriteResult exported_with_c = export_geometry_snapshot(design, layout, output_dir, std::nullopt, {}, options);
  assert(exported_with_c.ok);
  std::filesystem::remove_all(output_dir);
}

void test_idb_thumbnail_excludes_power_shapes()
{
  idb::IdbLayout layout;
  layout.initDie(0, 0, 1000, 1000);
  auto* m1 = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer("METAL1", "ROUTING"));
  auto* m7 = dynamic_cast<idb::IdbLayerRouting*>(layout.get_layers()->set_layer("METAL7", "ROUTING"));
  assert(m1 != nullptr && m7 != nullptr);
  m1->set_width(200);
  m7->set_width(300);

  idb::IdbDesign design(&layout);
  auto* sig = design.get_net_list()->add_net("sig_a");
  sig->set_connect_type(idb::IdbConnectType::kSignal);
  auto* sig_seg = sig->get_wire_list()->add_wire()->add_segment();
  sig_seg->set_layer(m1);
  sig_seg->add_point(200, 100);
  sig_seg->add_point(200, 900);

  // Special wire attached to a regular net on the right half (must be excluded).
  auto* sig_special = sig->get_special_wire_list()->add_wire()->add_segment();
  sig_special->set_layer(m7);
  sig_special->set_route_width(300);
  sig_special->add_point(750, 100);
  sig_special->add_point(750, 900);
  sig_special->set_bounding_box();

  // Regular net marked as ground on the right half (must be excluded).
  auto* vss = design.get_net_list()->add_net("VSS");
  vss->set_connect_type(idb::IdbConnectType::kGround);
  auto* vss_seg = vss->get_wire_list()->add_wire()->add_segment();
  vss_seg->set_layer(m7);
  vss_seg->add_point(750, 100);
  vss_seg->add_point(750, 900);

  // Full-die PDN special net stripe on METAL7 (must be excluded).
  auto* pdn = design.createOrFindSpecialNet("VDD", idb::IdbConnectType::kPower)->get_wire_list()->add_wire()->add_segment();
  pdn->set_layer(m7);
  pdn->set_route_width(1000);
  pdn->add_point(500, 0);
  pdn->add_point(500, 1000);
  pdn->set_bounding_box();

  const auto png_path = std::filesystem::temp_directory_path() / "idb_thumbnail_no_power_test.png";
  std::filesystem::remove(png_path);
  constexpr uint32_t width = 128;
  constexpr uint32_t height = 128;
  assert(render_idb_thumbnail_png(design, layout, png_path, width, height));

  const auto png = read_text_file(png_path);
  std::filesystem::remove(png_path);
  assert(png.starts_with("\x89PNG\r\n\x1a\n"));
  auto be32 = [&](size_t pos) {
    uint32_t value = 0;
    for (int i = 0; i < 4; ++i) {
      value = (value << 8) | static_cast<uint8_t>(png.at(pos + i));
    }
    return value;
  };
  std::string compressed;
  size_t pos = 8;
  while (pos + 12 <= png.size()) {
    const size_t n = be32(pos);
    if (png.substr(pos + 4, 4) == "IDAT") {
      compressed.append(png, pos + 8, n);
    }
    pos += n + 12;
  }
  std::vector<Bytef> raw(height * (1 + 3 * width));
  uLongf raw_size = raw.size();
  assert(uncompress(raw.data(), &raw_size, reinterpret_cast<const Bytef*>(compressed.data()), compressed.size()) == Z_OK);
  auto rgb_at = [&](size_t x, size_t y) {
    const size_t off = y * (1 + 3 * width) + 1 + 3 * x;
    return std::array<uint8_t, 3>{raw[off], raw[off + 1], raw[off + 2]};
  };
  // Right half (x=96, y=64): only neutral grey die background (R==G==B), no METAL7 power stripe.
  const auto right_px = rgb_at(96, 64);
  assert(right_px[0] == right_px[1] && right_px[1] == right_px[2]);
  // Left half (x=28, y=64): METAL1 blue signal wire must be rendered (B > R).
  const auto left_px = rgb_at(28, 64);
  assert(left_px[2] > left_px[0]);
}

}  // namespace

int main()
{
  test_snapshot_display_failure_preserves_manifest();
  test_geometry_edit_json_parses_resize_rect_op();
  test_geometry_snapshot_workflow_skips_rebuild_for_restored_apply_edit_snapshot();
  test_geometry_edit_applier_moves_instance_bbox_back_to_idb();
  test_geometry_edit_applier_moves_instance_pin_ports_with_instance_bbox();
  test_geometry_edit_applier_resolves_instance_from_design_owner_id();
  test_geometry_edit_applier_reports_adjusted_instance_bbox_when_master_size_is_preserved();
  test_geometry_edit_applier_reports_conflict_when_shape_version_changed();
  test_geometry_edit_applier_reports_diagnostic_for_missing_shape();
  test_geometry_edit_applier_reports_diagnostic_for_unsupported_instance_resize();
  test_geometry_edit_applier_rejects_locked_instance_placement_status();
  test_geometry_edit_applier_validates_instance_move_layout_bounds();
  test_geometry_edit_applier_reports_diagnostic_for_missing_design_instance();
  test_geometry_edit_applier_reports_diagnostic_for_unsupported_operation_and_owner();
  test_geometry_builder_uses_unique_geometry_layer_ids_for_mixed_idb_layers();
  test_store_geometry_sink_emits_all_shape_kinds();
  test_geometry_builder_rebuilds_basic_layout_and_instance_shapes();
  test_geometry_builder_rebuilds_track_and_gcell_grid_lines();
  test_geometry_builder_syncs_layout_rows_and_grids_without_full_rebuild();
  test_geometry_builder_rebuilds_instance_halo_shapes();
  test_geometry_builder_rebuild_replaces_previous_store_contents();
  test_geometry_builder_rebuild_preserves_shape_ids_when_new_earlier_shapes_appear();
  test_geometry_builder_uses_instance_index_owner_when_id_is_missing();
  test_geometry_builder_skips_unplaced_instance_geometry();
  test_geometry_builder_syncs_moved_instance_without_full_rebuild();
  test_geometry_builder_syncs_moved_instance_halo_without_full_rebuild();
  test_geometry_builder_syncs_moved_instance_obs_without_full_rebuild();
  test_geometry_builder_syncs_moved_instance_pin_ports_without_full_rebuild();
  test_geometry_builder_sync_instance_reports_missing_owner_shape();
  test_geometry_edit_session_returns_stable_instance_delta();
  test_geometry_edit_session_requires_initial_snapshot();
  test_geometry_edit_session_writes_incremental_snapshot();
  test_mixed_routing_uses_one_net_owner();
  test_geometry_builder_syncs_regular_net_updates_and_adds_segments();
  test_geometry_builder_syncs_regular_net_deletes_removed_segments();
  test_geometry_builder_syncs_regular_net_vias_incrementally();
  test_geometry_builder_syncs_special_net_updates_and_adds_segments();
  test_geometry_builder_syncs_special_net_vias_incrementally();
  test_geometry_builder_syncs_blockage_rects_incrementally();
  test_geometry_builder_syncs_region_boundary_rects_incrementally();
  test_geometry_builder_syncs_slot_rects_incrementally();
  test_geometry_builder_syncs_layer_fill_rects_incrementally();
  test_geometry_builder_syncs_io_pin_ports_without_full_rebuild();
  test_geometry_builder_rebuilds_def_rect_and_wire_shapes();
  test_geometry_builder_rebuilds_and_syncs_regular_net_patch_shape_at_route_origin();
  test_geometry_builder_rebuilds_wire_vias_and_instance_obs_shapes();
  test_geometry_edit_applier_moves_regular_net_wire_segment_back_to_idb();
  test_ndr_edit_preserves_point_order_and_extensions();
  test_geometry_edit_applier_resizes_regular_net_wire_segment_back_to_idb();
  test_geometry_edit_applier_moves_special_net_wire_segment_back_to_idb();
  test_geometry_edit_applier_resizes_special_net_wire_segment_back_to_idb();
  test_geometry_edit_applier_resizes_short_horizontal_special_wire_by_points();
  test_geometry_edit_applier_updates_blockage_rect_back_to_idb();
  test_geometry_edit_applier_updates_fill_rect_back_to_idb();
  test_geometry_edit_applier_updates_region_boundary_rect_back_to_idb();
  test_geometry_edit_applier_updates_slot_rect_back_to_idb();
  test_geometry_edit_applier_updates_io_pin_port_rect_back_to_idb();
  test_geometry_edit_applier_updates_placed_io_port_rect_back_to_idb();
  test_geometry_edit_applier_rejects_rotated_io_pin_port_rect_edit();
  test_geometry_snapshot_writer_writes_manifest_and_core_binary_files();
  test_geometry_builder_collects_site_and_master_metadata();
  test_geometry_snapshot_exporter_writes_current_idb_design();
  test_geometry_snapshot_writer_switches_epoch_without_overwriting_previous_files();
  test_geometry_snapshot_writer_publishes_hierarchical_drc_in_same_epoch();
  test_bulk_snapshot_matches_interactive_export();
  test_instanced_snapshot_round_trip();
  test_v2_compression_and_reuse();
  test_snapshot_streaming_reuse_checks_all_chunks_and_exact_length();
  test_geometry_snapshot_writer_reuses_unchanged_binary_side_files();
  test_geometry_snapshot_reader_round_trips_core_binary_files();
  test_geometry_snapshot_reload_preserves_shape_id_and_version_during_rebuild();
  test_geometry_snapshot_apply_edit_on_reloaded_store_is_incremental_without_rebuild();
  test_clock_tree_collector_skips_inout_pad_self_loop_and_orients_primary_input();
  test_idb_thumbnail_excludes_power_shapes();
  return 0;
}
