#include <zlib.h>

#include "GeometryDelta.h"
#include "GeometryDisplayWriter.h"
#include "GeometryEdit.h"
#include "GeometryLayerMetadata.h"
#include "GeometrySnapshotSchema.h"
#include "GeometrySpatialIndex.h"
#include "GeometryStore.h"
#include "GeometryThumbnail.h"
#include "GeometryTilePyramid.h"
#include "GeometryTransform.h"
#include "GeometryTypes.h"
#include "ShapeId.h"
#include "ShapeTable.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <algorithm>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <string>
#include <vector>

namespace {

using namespace ecc::geometry;

void test_v2_layout_abi_and_orient_transforms()
{
  static_assert(sizeof(MasterGeomRecord) == 56);
  static_assert(sizeof(MasterLocalRectRecord) == 32 && offsetof(MasterLocalRectRecord, path1) == 24);
  static_assert(sizeof(ViaMasterGeomRecord) == 48);
  static_assert(sizeof(ViaLocalRectRecord) == 20);
  static_assert(sizeof(InstanceRecord) == 80 && offsetof(InstanceRecord, halo_shape_id_off) == 44);
  static_assert(sizeof(WireSegmentRecord) == 40 && offsetof(WireSegmentRecord, rect) == 24);
  static_assert(sizeof(ViaInstanceRecord) == 48 && offsetof(ViaInstanceRecord, reserved1) == 44);
  static_assert(supported_geometry_schema(1) && supported_geometry_schema(2));
  static_assert(!supported_geometry_schema(0) && !supported_geometry_schema(3));
  const Rect32 local{2, 3, 5, 7};
  const Rect32 expected[] = {{102, 203, 105, 207}, {101, 202, 105, 205}, {105, 201, 108, 205}, {103, 205, 107, 208},
                             {102, 201, 105, 205}, {105, 203, 108, 207}, {103, 202, 107, 205}, {101, 205, 105, 208}};
  for (uint8_t orient = 0; orient < 8; ++orient) {
    const Rect32 actual = transform_instance_rect(local, 100, 200, 10, 8, orient);
    assert(actual.lx == expected[orient].lx && actual.ly == expected[orient].ly);
    assert(actual.hx == expected[orient].hx && actual.hy == expected[orient].hy);
    const Rect32 via = transform_via_rect(local, 100, 200, orient);
    assert(via.lx <= via.hx && via.ly <= via.hy);
  }
}

void test_rect_normalization_and_intersection()
{
  const Rect32 raw{10, 20, -5, 7};
  const Rect32 normalized = normalize(raw);

  assert(normalized.lx == -5);
  assert(normalized.ly == 7);
  assert(normalized.hx == 10);
  assert(normalized.hy == 20);
  assert(intersects(normalized, Rect32{0, 0, 20, 10}));
  assert(!intersects(normalized, Rect32{11, 0, 20, 10}));
}

void test_shape_id_allocator_is_monotonic()
{
  ShapeIdAllocator allocator;

  assert(allocator.allocate() == 1);
  assert(allocator.allocate() == 2);

  allocator.reserve_seen_id(50);

  assert(allocator.allocate() == 51);
  assert(allocator.next_id() == 52);

  allocator.reset();

  assert(allocator.allocate() == 1);
}

void test_shape_table_insert_update_and_delete()
{
  ShapeTable table;

  ShapeRecord record;
  record.id = 7;
  record.version = 1;
  record.layer_id = 3;
  record.kind = ShapeKind::kRect;
  record.state = ShapeState::kAlive;
  record.bbox = Rect32{0, 0, 100, 200};

  const RectPayload payload{record.bbox};
  const RecordIndex index = table.insert(record, payload);

  assert(index == 0);
  assert(table.size() == 1);
  assert(table.find(7) != nullptr);
  assert(table.find(7)->bbox.hx == 100);

  record.version = 2;
  record.bbox = Rect32{10, 20, 110, 220};
  const RectPayload updated_payload{record.bbox};

  assert(table.update(7, record, updated_payload));
  assert(table.find(7)->version == 2);
  assert(table.find(7)->bbox.lx == 10);

  assert(table.mark_deleted(7));
  assert(table.find(7)->state == ShapeState::kDeleted);

  table.clear();

  assert(table.size() == 0);
  assert(table.find(7) == nullptr);
  assert(table.records().empty());
  assert(table.payloads().empty());
}

void test_geometry_store_queries_by_shape_and_layer()
{
  GeometryStore store;

  const ShapeId first = store.add_rect(2, Rect32{0, 0, 100, 100}, OwnerRef{OwnerType::kDie});
  const ShapeId second = store.add_rect(2, Rect32{200, 200, 300, 300}, OwnerRef{OwnerType::kCore});
  const ShapeId third = store.add_rect(3, Rect32{0, 0, 50, 50}, OwnerRef{OwnerType::kRow});

  assert(first == 1);
  assert(second == 2);
  assert(third == 3);
  assert(store.find_shape(second) != nullptr);
  assert(store.owner_of(first).type == OwnerType::kDie);

  const std::vector<ShapeId> layer_hits = store.query_intersect(2, Rect32{50, 50, 250, 250});

  assert(layer_hits.size() == 2);
  assert(layer_hits[0] == first);
  assert(layer_hits[1] == second);

  assert(store.delete_shape(first));
  assert(store.find_shape(first)->state == ShapeState::kDeleted);

  const std::vector<ShapeId> after_delete = store.query_intersect(2, Rect32{0, 0, 100, 100});

  assert(after_delete.empty());
}

void test_geometry_store_supports_point_and_line_shapes()
{
  GeometryStore store;

  PointPayload point;
  point.point = Point32{9, 11};
  const ShapeId point_id = store.add_point(5, point, OwnerRef{OwnerType::kPinPortShape});

  LinePayload line;
  line.begin = Point32{0, 0};
  line.end = Point32{10, 0};
  line.width = 4;
  const ShapeId line_id = store.add_line(6, line, OwnerRef{OwnerType::kNetWireSegment});

  const ShapeRecord* point_record = store.find_shape(point_id);
  const ShapeRecord* line_record = store.find_shape(line_id);

  assert(point_record != nullptr);
  assert(point_record->kind == ShapeKind::kPoint);
  assert(point_record->bbox.lx == 9);
  assert(point_record->bbox.hy == 11);
  assert(store.owner_of(point_id).type == OwnerType::kPinPortShape);

  assert(line_record != nullptr);
  assert(line_record->kind == ShapeKind::kLine);
  assert(line_record->bbox.lx == -2);
  assert(line_record->bbox.ly == -2);
  assert(line_record->bbox.hx == 12);
  assert(line_record->bbox.hy == 2);
  assert(store.owner_of(line_id).type == OwnerType::kNetWireSegment);

  const std::vector<ShapeId> line_hits = store.query_intersect(6, Rect32{11, -1, 11, 1});

  assert(line_hits.size() == 1);
  assert(line_hits[0] == line_id);
}

void test_geometry_store_queries_alive_shapes_by_owner()
{
  GeometryStore store;

  OwnerRef net_owner;
  net_owner.type = OwnerType::kNetWireSegment;
  net_owner.owner_id = 42;
  net_owner.path0 = 1;

  OwnerRef same_net_owner = net_owner;
  same_net_owner.path0 = 2;

  OwnerRef other_net_owner = net_owner;
  other_net_owner.owner_id = 43;

  const ShapeId first = store.add_rect(1, Rect32{0, 0, 10, 10}, net_owner);
  const ShapeId second = store.add_rect(2, Rect32{20, 20, 30, 30}, same_net_owner);
  const ShapeId other = store.add_rect(1, Rect32{40, 40, 50, 50}, other_net_owner);

  std::vector<ShapeId> hits = store.query_owner(OwnerType::kNetWireSegment, 42);

  assert(hits.size() == 2);
  assert(hits[0] == first);
  assert(hits[1] == second);

  assert(store.delete_shape(first));

  hits = store.query_owner(OwnerType::kNetWireSegment, 42);

  assert(hits.size() == 1);
  assert(hits[0] == second);

  const std::vector<ShapeId> other_hits = store.query_owner(OwnerType::kNetWireSegment, 43);

  assert(other_hits.size() == 1);
  assert(other_hits[0] == other);
}

void test_geometry_store_queries_alive_shapes_by_owner_name()
{
  GeometryStore store;

  OwnerRef net_owner;
  net_owner.type = OwnerType::kNetWireSegment;
  net_owner.owner_id = 42;

  const ShapeId first = store.add_rect(1, Rect32{0, 0, 10, 10}, net_owner);
  const ShapeId second = store.add_rect(2, Rect32{20, 20, 30, 30}, net_owner);

  OwnerRef other_owner;
  other_owner.type = OwnerType::kInstanceBBox;
  other_owner.owner_id = 88;
  const ShapeId other = store.add_rect(1, Rect32{40, 40, 50, 50}, other_owner);

  store.add_owner_name(OwnerType::kNetWireSegment, 42, "clk");
  store.add_owner_name(OwnerType::kInstanceBBox, 88, "u0");

  std::vector<ShapeId> net_hits = store.query_owner_name("clk");

  assert(net_hits.size() == 2);
  assert(net_hits[0] == first);
  assert(net_hits[1] == second);

  assert(store.name_records().size() == 2);
  assert(store.name_payloads().size() == 5);

  assert(store.delete_shape(first));

  net_hits = store.query_owner_name("clk");

  assert(net_hits.size() == 1);
  assert(net_hits[0] == second);

  const std::vector<ShapeId> inst_hits = store.query_owner_name("u0");

  assert(inst_hits.size() == 1);
  assert(inst_hits[0] == other);
  assert(store.query_owner_name("missing").empty());
}

void test_geometry_store_local_names_do_not_pollute_owner_name_queries()
{
  GeometryStore store;

  const NameId local_name_id = store.add_local_name("via:VIA12");

  OwnerRef via_owner;
  via_owner.type = OwnerType::kVia;
  via_owner.owner_id = 77;
  via_owner.name_id = local_name_id;
  const ShapeId via_shape = store.add_rect(12, Rect32{0, 0, 4, 4}, via_owner);

  assert(local_name_id == 1);
  assert(store.add_local_name("") == 0);
  assert(store.add_local_name("via:VIA12") == local_name_id);
  assert(store.name_records().size() == 1);
  assert(store.name_payloads().size() == 9);
  assert(store.owner_of(via_shape).name_id == local_name_id);
  assert(store.query_owner_name("via:VIA12").empty());
}

void test_geometry_name_interning_and_legacy_ids()
{
  GeometryStore store;
  store.add_owner_name(OwnerType::kVia, 99, "shared");
  store.add_owner_name(OwnerType::kVia, 99, "shared");
  assert(store.add_local_name("shared") == 2);
  store.add_owner_name(OwnerType::kVia, 7, "shared");
  assert(store.name_records().size() == 3);
  assert(store.name_records()[0].owner_id == 99 && store.name_records()[2].owner_id == 7);
  assert(store.name_payloads().size() == 6);
  for (const auto& record : store.name_records()) {
    assert(record.name_offset == 0 && record.name_size == 6);
  }
  for (int i = 0; i < 2000; ++i)
    store.add_local_name("long local name " + std::to_string(i));
  assert(store.add_local_name("shared") == 2);

  store.clear();
  assert(store.add_local_name("shared") == 1 && store.name_payloads().size() == 6);
  store.add_owner_name(OwnerType::kVia, 99, "shared");
  assert(store.name_payloads().size() == 6);
  assert(store.add_local_name("only") == 3);

  // A legacy duplicate can still be referenced by its original one-based ID.
  std::vector<GeometryNameRecord> names(store.name_records().begin(), store.name_records().end());
  names.push_back(names.front());
  names.back().name_offset = 10;
  names.back().reserved_padding0 = 0xffffffff;
  std::vector<std::byte> bytes(store.name_payloads().begin(), store.name_payloads().end());
  bytes.insert(bytes.end(), store.name_payloads().begin(), store.name_payloads().begin() + 6);
  OwnerRef via{OwnerType::kVia};
  via.owner_id = 99;
  via.name_id = 4;
  const auto id = store.add_rect(1, {0, 0, 1, 1}, via);
  store.add_rect(1, {0, 0, 1, 1}, OwnerRef{});
  GeometryStore loaded;
  assert(loaded.replace_snapshot({store.records().begin(), store.records().end()}, {store.owners().begin(), store.owners().end()},
                                 {store.payloads().begin(), store.payloads().end()}, names, bytes));
  assert(loaded.owner_of(id).name_id == 4);
  assert(loaded.name_records()[3].name_offset == 10 && loaded.name_records()[3].reserved_padding0 == 0);
  assert(loaded.add_local_name("shared") == 1 && loaded.add_local_name("only") == 3);
  assert(loaded.name_records().size() == 4);
  assert(loaded.query_owner_name("only").empty());
  assert(loaded.query_owner_name("shared") == std::vector<ShapeId>{id});
  loaded.add_owner_name(OwnerType::kVia, 7, "shared");
  assert(loaded.name_records().back().name_offset == 0);
  assert(loaded.name_payloads().size() == bytes.size());

  // The owner references a second copy, but new names use the first interned offset.
  names[1].name_offset = names.back().name_offset;
  GeometryStoreOptions options;
  options.bulk_export = true;
  GeometryStore bulk(options);
  assert(bulk.replace_snapshot({}, {}, {}, names, bytes));
  bulk.add_owner_name(OwnerType::kVia, 99, "shared");
  assert(bulk.name_records().size() == names.size());
  bulk.add_owner_name(OwnerType::kVia, 7, "shared");
  assert(bulk.name_records().size() == names.size() + 1);
  assert(bulk.name_records().back().name_offset == 0 && bulk.name_payloads().size() == bytes.size());
}

void test_geometry_store_counts_alive_shapes_by_owner_type_and_layer()
{
  GeometryStore store;

  const ShapeId die = store.add_rect(0, Rect32{0, 0, 100, 100}, OwnerRef{OwnerType::kDie});
  store.add_rect(1, Rect32{10, 10, 20, 20}, OwnerRef{OwnerType::kInstanceBBox});
  store.add_rect(1, Rect32{20, 20, 30, 30}, OwnerRef{OwnerType::kInstanceBBox});
  store.add_rect(2, Rect32{30, 30, 40, 40}, OwnerRef{OwnerType::kNetWireSegment});

  assert(store.delete_shape(die));

  const std::map<OwnerType, uint64_t> owner_counts = store.count_alive_shapes_by_owner_type();
  const std::map<LayerId, uint64_t> layer_counts = store.count_alive_shapes_by_layer();

  assert(!owner_counts.contains(OwnerType::kDie));
  assert(owner_counts.at(OwnerType::kInstanceBBox) == 2);
  assert(owner_counts.at(OwnerType::kNetWireSegment) == 1);
  assert(!layer_counts.contains(0));
  assert(layer_counts.at(1) == 2);
  assert(layer_counts.at(2) == 1);
}

void test_owner_type_label_includes_instance_halo()
{
  assert(owner_type_label(OwnerType::kInstanceHalo) == "instance_halo");
  assert(owner_type_label(OwnerType::kInstancePinPortShape) == "instance_pin_port_shape");
  assert(owner_type_label(OwnerType::kIoPinPortShape) == "io_pin_port_shape");
}

void test_geometry_spatial_index_returns_unique_layer_candidates()
{
  GeometrySpatialIndex index;

  ShapeRecord first;
  first.id = 10;
  first.layer_id = 2;
  first.kind = ShapeKind::kRect;
  first.state = ShapeState::kAlive;
  first.bbox = Rect32{0, 0, 10, 10};

  ShapeRecord spanning = first;
  spanning.id = 11;
  spanning.bbox = Rect32{4090, 0, 4105, 10};

  ShapeRecord other_layer = first;
  other_layer.id = 12;
  other_layer.layer_id = 3;
  other_layer.bbox = Rect32{0, 0, 10, 10};

  index.insert(first);
  index.insert(spanning);
  index.insert(other_layer);

  const std::vector<ShapeId> hits = index.query(2, Rect32{4096, 1, 4100, 2});

  assert(hits.size() == 1);
  assert(hits[0] == 11);
}

void test_geometry_spatial_index_updates_and_removes_shapes()
{
  GeometrySpatialIndex index;

  ShapeRecord record;
  record.id = 20;
  record.layer_id = 4;
  record.kind = ShapeKind::kRect;
  record.state = ShapeState::kAlive;
  record.bbox = Rect32{0, 0, 10, 10};

  index.insert(record);
  assert(index.query(4, Rect32{1, 1, 2, 2}).size() == 1);

  ShapeRecord updated = record;
  updated.version = 2;
  updated.bbox = Rect32{9000, 9000, 9010, 9010};
  index.update(record, updated);

  assert(index.query(4, Rect32{1, 1, 2, 2}).empty());

  const std::vector<ShapeId> updated_hits = index.query(4, Rect32{9001, 9001, 9002, 9002});
  assert(updated_hits.size() == 1);
  assert(updated_hits[0] == 20);

  index.remove(updated);
  assert(index.query(4, Rect32{9001, 9001, 9002, 9002}).empty());
}

void test_geometry_tile_pyramid_builds_layer_lod_summaries()
{
  std::vector<ShapeRecord> records;

  ShapeRecord first;
  first.id = 101;
  first.layer_id = 2;
  first.kind = ShapeKind::kRect;
  first.state = ShapeState::kAlive;
  first.bbox = Rect32{0, 0, 10, 10};
  records.push_back(first);

  ShapeRecord second = first;
  second.id = 102;
  second.bbox = Rect32{20, 20, 30, 30};
  records.push_back(second);

  ShapeRecord other_layer = first;
  other_layer.id = 103;
  other_layer.layer_id = 3;
  other_layer.bbox = Rect32{0, 0, 10, 10};
  records.push_back(other_layer);

  ShapeRecord deleted = first;
  deleted.id = 104;
  deleted.state = ShapeState::kDeleted;
  records.push_back(deleted);

  GeometryTilePyramid pyramid(GeometryTilePyramidOptions{4096, 3});
  pyramid.rebuild(records);

  const std::vector<GeometryTileSummary> layer2_tiles = pyramid.query(0, 2, Rect32{0, 0, 100, 100});

  assert(layer2_tiles.size() == 1);
  assert(layer2_tiles[0].lod_level == 0);
  assert(layer2_tiles[0].layer_id == 2);
  assert(layer2_tiles[0].tile_x == 0);
  assert(layer2_tiles[0].tile_y == 0);
  assert(layer2_tiles[0].shape_count == 2);
  assert(layer2_tiles[0].bbox.lx == 0);
  assert(layer2_tiles[0].bbox.hy == 30);

  const std::vector<GeometryTileSummary> layer3_tiles = pyramid.query(0, 3, Rect32{0, 0, 100, 100});

  assert(layer3_tiles.size() == 1);
  assert(layer3_tiles[0].shape_count == 1);
}

void test_geometry_tile_pyramid_coarsens_parent_lod_tiles()
{
  std::vector<ShapeRecord> records;

  ShapeRecord left;
  left.id = 201;
  left.layer_id = 5;
  left.kind = ShapeKind::kRect;
  left.state = ShapeState::kAlive;
  left.bbox = Rect32{0, 0, 10, 10};
  records.push_back(left);

  ShapeRecord right = left;
  right.id = 202;
  right.bbox = Rect32{4096, 0, 4106, 10};
  records.push_back(right);

  GeometryTilePyramid pyramid(GeometryTilePyramidOptions{4096, 3});
  pyramid.rebuild(records);

  const std::vector<GeometryTileSummary> lod0_tiles = pyramid.query(0, 5, Rect32{0, 0, 5000, 100});
  const std::vector<GeometryTileSummary> lod1_tiles = pyramid.query(1, 5, Rect32{0, 0, 5000, 100});

  assert(lod0_tiles.size() == 2);
  assert(lod0_tiles[0].shape_count == 1);
  assert(lod0_tiles[1].shape_count == 1);

  assert(lod1_tiles.size() == 1);
  assert(lod1_tiles[0].lod_level == 1);
  assert(lod1_tiles[0].tile_x == 0);
  assert(lod1_tiles[0].tile_y == 0);
  assert(lod1_tiles[0].shape_count == 2);
  assert(lod1_tiles[0].bbox.lx == 0);
  assert(lod1_tiles[0].bbox.hx == 4106);

  pyramid.clear();
  assert(pyramid.query(0, 5, Rect32{0, 0, 5000, 100}).empty());
}

void test_geometry_tile_pyramid_rebuilds_dirty_tiles_only()
{
  std::vector<ShapeRecord> records;

  ShapeRecord moving;
  moving.id = 301;
  moving.layer_id = 6;
  moving.kind = ShapeKind::kRect;
  moving.state = ShapeState::kAlive;
  moving.bbox = Rect32{0, 0, 10, 10};
  records.push_back(moving);

  ShapeRecord stable = moving;
  stable.id = 302;
  stable.bbox = Rect32{8192, 0, 8202, 10};
  records.push_back(stable);

  GeometryTilePyramid pyramid(GeometryTilePyramidOptions{4096, 3});
  pyramid.rebuild(records);

  const Rect32 old_bbox = records[0].bbox;
  records[0].bbox = Rect32{4096, 0, 4106, 10};
  pyramid.mark_dirty_tiles(6, old_bbox, records[0].bbox);

  assert(pyramid.dirty_tile_count() == 4);

  pyramid.rebuild_dirty_tiles(records);

  assert(pyramid.dirty_tile_count() == 0);

  const std::vector<GeometryTileSummary> old_lod0 = pyramid.query(0, 6, Rect32{0, 0, 100, 100});
  const std::vector<GeometryTileSummary> new_lod0 = pyramid.query(0, 6, Rect32{4096, 0, 4200, 100});
  const std::vector<GeometryTileSummary> stable_lod0 = pyramid.query(0, 6, Rect32{8192, 0, 8300, 100});
  const std::vector<GeometryTileSummary> parent_lod1 = pyramid.query(1, 6, Rect32{0, 0, 8200, 100});

  assert(old_lod0.empty());
  assert(new_lod0.size() == 1);
  assert(new_lod0[0].shape_count == 1);
  assert(new_lod0[0].bbox.lx == 4096);
  assert(stable_lod0.size() == 1);
  assert(stable_lod0[0].shape_count == 1);
  assert(parent_lod1.size() == 2);
  assert(parent_lod1[0].shape_count == 1);
  assert(parent_lod1[1].shape_count == 1);
}

void test_geometry_tile_pyramid_rebuilds_dirty_tiles_from_indexed_candidates()
{
  std::vector<ShapeRecord> records;

  ShapeRecord moving;
  moving.id = 350;
  moving.layer_id = 6;
  moving.kind = ShapeKind::kRect;
  moving.state = ShapeState::kAlive;
  moving.bbox = Rect32{0, 0, 10, 10};
  records.push_back(moving);

  for (int32_t i = 0; i < 128; ++i) {
    ShapeRecord stable = moving;
    stable.id = static_cast<ShapeId>(351 + i);
    stable.bbox = Rect32{100000 + i * 100, 100000, 100010 + i * 100, 100010};
    records.push_back(stable);
  }

  GeometryTilePyramid pyramid(GeometryTilePyramidOptions{4096, 3});
  pyramid.rebuild(records);

  ShapeRecord updated = moving;
  updated.bbox = Rect32{4096, 0, 4106, 10};
  pyramid.mark_dirty_record_update(moving, updated);
  pyramid.rebuild_dirty_tiles();

  assert(pyramid.last_dirty_rebuild_candidate_count() < records.size());
  assert(pyramid.query(0, 6, Rect32{0, 0, 100, 100}).empty());
  assert(pyramid.query(0, 6, Rect32{4096, 0, 4200, 100}).size() == 1);
}

void test_geometry_tile_pyramid_handles_large_shapes_without_tile_explosion()
{
  ShapeRecord large;
  large.id = 401;
  large.layer_id = 7;
  large.kind = ShapeKind::kRect;
  large.state = ShapeState::kAlive;
  large.bbox = Rect32{0, 0, 1'000'000, 1'000'000};

  GeometryTilePyramid pyramid(GeometryTilePyramidOptions{4096, 3});
  pyramid.rebuild(std::span<const ShapeRecord>{&large, 1});

  const std::vector<GeometryTileSummary> far_tiles = pyramid.query(0, 7, Rect32{900'000, 900'000, 901'000, 901'000});
  const std::vector<GeometryTileSummary> near_tiles = pyramid.query(0, 7, Rect32{0, 0, 100, 100});

  assert(far_tiles.size() == 1);
  assert(near_tiles.size() == 1);
  assert(far_tiles[0].shape_count == 1);
  assert(far_tiles[0].bbox.hx == 1'000'000);
}

void test_geometry_store_accepts_spatial_and_lod_options()
{
  GeometryStoreOptions options;
  options.spatial_index.tile_size = 128;
  options.spatial_index.max_tiles_per_shape = 4;
  options.lod_pyramid.base_tile_size = 128;
  options.lod_pyramid.lod_level_count = 1;
  options.lod_pyramid.max_tile_refs_per_shape = 4;
  GeometryStore store(options);

  store.add_rect(5, Rect32{0, 0, 10, 10}, OwnerRef{OwnerType::kDie});
  store.rebuild_lod_tiles();

  const std::vector<ShapeId> spatial_hits = store.query_intersect(5, Rect32{0, 0, 20, 20});
  const std::vector<GeometryTileSummary> lod0_tiles = store.query_lod_tiles(0, 5, Rect32{0, 0, 20, 20});
  const std::vector<GeometryTileSummary> lod1_tiles = store.query_lod_tiles(1, 5, Rect32{0, 0, 20, 20});

  assert(spatial_hits.size() == 1);
  assert(lod0_tiles.size() == 1);
  assert(lod1_tiles.empty());
}

void test_geometry_store_clear_resets_records_owners_payloads_and_shape_ids()
{
  GeometryStore store;

  const ShapeId first = store.add_rect(1, Rect32{0, 0, 10, 10}, OwnerRef{OwnerType::kDie});
  store.add_owner_name(OwnerType::kDie, 0, "die");
  assert(first == 1);
  assert(store.records().size() == 1);
  assert(store.owners().size() == 1);
  assert(!store.payloads().empty());
  assert(!store.name_records().empty());
  assert(!store.name_payloads().empty());

  store.clear();

  assert(store.records().empty());
  assert(store.owners().empty());
  assert(store.payloads().empty());
  assert(store.name_records().empty());
  assert(store.name_payloads().empty());
  assert(store.find_shape(first) == nullptr);

  const ShapeId after_clear = store.add_rect(1, Rect32{20, 20, 30, 30}, OwnerRef{OwnerType::kCore});
  assert(after_clear == 1);
}

void test_geometry_store_preserves_shape_ids_by_owner_path_across_rebuild()
{
  GeometryStore store;

  OwnerRef first_owner;
  first_owner.type = OwnerType::kInstanceBBox;
  first_owner.owner_id = 10;
  first_owner.path0 = 7;

  OwnerRef second_owner;
  second_owner.type = OwnerType::kBlockage;
  second_owner.owner_id = 2;
  second_owner.path0 = 1;

  const ShapeId first_id = store.add_rect(1, Rect32{0, 0, 10, 10}, first_owner);
  const ShapeId second_id = store.add_rect(1, Rect32{20, 20, 30, 30}, second_owner);

  store.clear_preserving_shape_ids();

  OwnerRef new_owner;
  new_owner.type = OwnerType::kRow;
  new_owner.owner_id = 99;
  const ShapeId new_id = store.add_rect(1, Rect32{40, 40, 50, 50}, new_owner);
  const ShapeId restored_second_id = store.add_rect(1, Rect32{22, 22, 32, 32}, second_owner);
  const ShapeId restored_first_id = store.add_rect(1, Rect32{2, 2, 12, 12}, first_owner);

  assert(first_id == 1);
  assert(second_id == 2);
  assert(new_id == 3);
  assert(restored_second_id == second_id);
  assert(restored_first_id == first_id);
}

void test_geometry_store_preserves_versions_for_unchanged_rebuilt_shapes()
{
  GeometryStore store;
  OwnerRef owner;
  owner.type = OwnerType::kInstanceBBox;
  owner.owner_id = 41;
  owner.path0 = 3;

  const ShapeId original_id = store.add_rect(2, Rect32{0, 0, 10, 10}, owner);
  assert(store.update_rect(original_id, Rect32{20, 20, 30, 30}, 901));
  assert(store.find_shape(original_id)->version == 2);

  store.clear_preserving_shape_ids();
  const ShapeId unchanged_id = store.add_rect(2, Rect32{20, 20, 30, 30}, owner);

  assert(unchanged_id == original_id);
  assert(store.find_shape(unchanged_id)->version == 2);
  assert(store.delta_events().empty());

  store.clear_preserving_shape_ids();
  const ShapeId changed_id = store.add_rect(2, Rect32{40, 40, 50, 50}, owner);

  assert(changed_id == original_id);
  assert(store.find_shape(changed_id)->version == 3);
  assert(store.delta_events().size() == 1);
  assert(store.delta_events()[0].op == GeometryDeltaOp::kUpdate);
  assert(store.delta_events()[0].old_version == 2);
  assert(store.delta_events()[0].new_version == 3);
}

void test_geometry_store_marks_and_rebuilds_dirty_lod_tiles()
{
  GeometryStore store;
  const ShapeId shape_id = store.add_rect(5, Rect32{0, 0, 100, 100}, OwnerRef{OwnerType::kNetWireSegment});

  assert(store.dirty_lod_tile_count() > 0);
  store.rebuild_dirty_lod_tiles();
  assert(store.dirty_lod_tile_count() == 0);
  assert(store.query_lod_tiles(0, 5, Rect32{0, 0, 100, 100}).size() == 1);

  assert(store.update_rect(shape_id, Rect32{9000, 9000, 9100, 9100}));
  assert(store.dirty_lod_tile_count() > 0);
  store.rebuild_dirty_lod_tiles();
  assert(store.last_dirty_lod_rebuild_candidate_count() > 0);

  assert(store.query_lod_tiles(0, 5, Rect32{0, 0, 100, 100}).empty());
  assert(store.query_lod_tiles(0, 5, Rect32{9000, 9000, 9100, 9100}).size() == 1);
}

void test_geometry_store_reports_indexed_dirty_lod_rebuild_candidate_count()
{
  GeometryStoreOptions options;
  options.lod_pyramid = GeometryTilePyramidOptions{4096, 3};
  GeometryStore store(options);

  const ShapeId moving_shape = store.add_rect(6, Rect32{0, 0, 10, 10}, OwnerRef{OwnerType::kNetWireSegment});
  for (int32_t i = 0; i < 128; ++i) {
    store.add_rect(6, Rect32{100000 + i * 100, 100000, 100010 + i * 100, 100010}, OwnerRef{OwnerType::kNetWireSegment});
  }
  store.rebuild_lod_tiles();

  assert(store.update_rect(moving_shape, Rect32{4096, 0, 4106, 10}));
  store.rebuild_dirty_lod_tiles();

  assert(store.last_dirty_lod_rebuild_candidate_count() > 0);
  assert(store.last_dirty_lod_rebuild_candidate_count() < store.records().size());
  assert(store.query_lod_tiles(0, 6, Rect32{0, 0, 100, 100}).empty());
  assert(store.query_lod_tiles(0, 6, Rect32{4096, 0, 4200, 100}).size() == 1);
}

void test_geometry_store_records_delta_events_for_insert_update_and_delete()
{
  GeometryStore store;

  const ShapeId id = store.add_rect(1, Rect32{0, 0, 10, 10}, OwnerRef{OwnerType::kDie});
  assert(store.delta_events().size() == 1);
  assert(store.delta_events()[0].op == GeometryDeltaOp::kInsert);
  assert(store.delta_events()[0].shape_id == id);
  assert(store.delta_events()[0].old_version == 0);
  assert(store.delta_events()[0].new_version == 1);
  assert(store.delta_events()[0].new_bbox.hx == 10);

  assert(store.update_rect(id, Rect32{20, 30, 40, 50}, 1234));

  assert(store.delta_events().size() == 2);
  assert(store.delta_events()[1].op == GeometryDeltaOp::kUpdate);
  assert(store.delta_events()[1].command_id == 1234);
  assert(store.delta_events()[1].shape_id == id);
  assert(store.delta_events()[1].old_version == 1);
  assert(store.delta_events()[1].new_version == 2);
  assert(store.delta_events()[1].old_bbox.lx == 0);
  assert(store.delta_events()[1].new_bbox.lx == 20);

  assert(store.delete_shape(id));

  assert(store.delta_events().size() == 3);
  assert(store.delta_events()[2].op == GeometryDeltaOp::kDelete);
  assert(store.delta_events()[2].shape_id == id);
  assert(store.delta_events()[2].old_version == 2);
  assert(store.delta_events()[2].new_version == 3);
  assert(store.delta_events()[2].old_bbox.hx == 40);
  assert(store.delta_events()[2].new_bbox.hx == 40);

  store.clear_delta_events();
  assert(store.delta_events().empty());
}

void test_geometry_edit_command_carries_expected_version()
{
  GeometryEditCommand command;
  command.command_id = 99;
  command.shape_id = 7;
  command.expected_version = 3;
  command.op = GeometryEditOp::kResizeRect;
  command.requested_bbox = Rect32{0, 0, 10, 20};

  GeometryEditResult result;
  result.command_id = command.command_id;
  result.shape_id = command.shape_id;
  result.new_version = command.expected_version + 1;
  result.status = GeometryEditStatus::kAdjustedAccepted;
  result.committed_bbox = Rect32{0, 0, 12, 20};

  assert(result.command_id == 99);
  assert(result.shape_id == 7);
  assert(result.new_version == 4);
  assert(result.status == GeometryEditStatus::kAdjustedAccepted);
  assert(result.committed_bbox.hx == 12);
}

void test_geometry_edit_diagnostic_flags_round_trip()
{
  GeometryEditResult result;
  result.flags = set_geometry_edit_diagnostic(result.flags, GeometryEditDiagnostic::kUnsupportedOwner);

  assert(geometry_edit_diagnostic(result) == GeometryEditDiagnostic::kUnsupportedOwner);
  assert(geometry_edit_diagnostic_message(geometry_edit_diagnostic(result)) == std::string("owner type is read-only for this edit path"));

  result.flags = set_geometry_edit_diagnostic(result.flags, GeometryEditDiagnostic::kUnsupportedTransform);

  assert(geometry_edit_diagnostic(result) == GeometryEditDiagnostic::kUnsupportedTransform);
  assert(geometry_edit_diagnostic_message(geometry_edit_diagnostic(result))
         == std::string("shape uses an orientation or transform unsupported by this edit path"));

  result.flags = set_geometry_edit_diagnostic(result.flags, GeometryEditDiagnostic::kNone);

  assert(geometry_edit_diagnostic(result) == GeometryEditDiagnostic::kNone);
  assert(geometry_edit_diagnostic_message(geometry_edit_diagnostic(result))[0] == '\0');
}

void test_snapshot_header_has_stable_schema_identity()
{
  GeometryFileHeader header;
  header.magic = kGeometryFileMagic;
  header.schema_version = kGeometrySchemaVersion;
  header.header_size = sizeof(GeometryFileHeader);
  header.record_size = sizeof(ShapeRecord);
  header.record_count = 123;

  assert(header.magic == kGeometryFileMagic);
  assert(header.schema_version == 1);
  assert(header.header_size == sizeof(GeometryFileHeader));
  assert(header.record_size == sizeof(ShapeRecord));
  assert(header.record_count == 123);
}

void test_snapshot_rejects_wrapped_payload_range()
{
  ShapeTable table;
  ShapeRecord original;
  original.id = 7;
  original.bbox = Rect32{1, 2, 3, 4};
  table.insert(original, RectPayload{original.bbox});

  ShapeRecord invalid;
  invalid.id = 1;
  invalid.payload_offset = std::numeric_limits<uint64_t>::max();
  invalid.payload_size = 1;
  assert(!table.replace_snapshot({invalid}, {}));
  assert(table.size() == 1 && table.find(7) != nullptr);
  assert(table.find(7)->bbox.lx == 1);
}

void test_geometry_indices_handle_extreme_tile_coordinates()
{
  GeometryStoreOptions options;
  options.spatial_index.tile_size = 1;
  options.lod_pyramid.base_tile_size = 1;
  options.lod_pyramid.lod_level_count = 1;
  GeometryStore store(options);
  const int32_t min = std::numeric_limits<int32_t>::min();
  const int32_t max = std::numeric_limits<int32_t>::max();
  const Rect32 point{max, max, max, max};
  const ShapeId large = store.add_rect(1, Rect32{min, min, max, max}, OwnerRef{OwnerType::kDie});
  const ShapeId high = store.add_rect(1, point, OwnerRef{OwnerType::kCore});
  store.rebuild_lod_tiles();

  assert((store.query_intersect(1, point) == std::vector<ShapeId>{large, high}));
  assert(store.query_lod_tiles(0, 1, point).size() == 2);
  assert(store.delete_shape(high));
  store.rebuild_dirty_lod_tiles();
  assert((store.query_intersect(1, point) == std::vector<ShapeId>{large}));
  assert(store.query_lod_tiles(0, 1, point).size() == 1);
  assert(store.delete_shape(large));
  assert(store.query_intersect(1, point).empty());

  // Exercise multiple loop iterations before the maximum coordinate is reached.
  const Rect32 high_area{max - 1, max - 1, max, max};
  const ShapeId area = store.add_rect(1, high_area, OwnerRef{OwnerType::kCore});
  store.rebuild_lod_tiles();
  assert((store.query_intersect(1, high_area) == std::vector<ShapeId>{area}));
  assert(store.query_lod_tiles(0, 1, high_area).size() == 4);

  const Rect32 low_area{min, min, min + 1, min + 1};
  assert(store.update_rect(area, low_area));
  store.rebuild_dirty_lod_tiles();
  assert(store.query_intersect(1, high_area).empty());
  assert(store.query_lod_tiles(0, 1, high_area).empty());
  assert((store.query_intersect(1, low_area) == std::vector<ShapeId>{area}));
  assert(store.query_lod_tiles(0, 1, low_area).size() == 4);
  assert(store.delete_shape(area));
}

uint32_t read_be32(const std::vector<uint8_t>& bytes, size_t offset)
{
  return (static_cast<uint32_t>(bytes[offset]) << 24) | (static_cast<uint32_t>(bytes[offset + 1]) << 16)
         | (static_cast<uint32_t>(bytes[offset + 2]) << 8) | static_cast<uint32_t>(bytes[offset + 3]);
}

void test_render_thumbnail_png_writes_valid_png()
{
  GeometryStore store;
  store.add_rect(1, Rect32{0, 0, 800, 400}, OwnerRef{OwnerType::kDie});
  store.add_rect(2, Rect32{100, 100, 300, 200}, OwnerRef{OwnerType::kCore});
  store.add_rect(2, Rect32{400, 50, 700, 350}, OwnerRef{OwnerType::kCore});

  LinePayload horizontal;
  horizontal.begin = Point32{0, 390};
  horizontal.end = Point32{800, 390};
  horizontal.width = 10;
  store.add_line(3, horizontal, OwnerRef{OwnerType::kNetWireSegment});

  LinePayload vertical;
  vertical.begin = Point32{390, 0};
  vertical.end = Point32{390, 400};
  vertical.width = 10;
  store.add_line(3, vertical, OwnerRef{OwnerType::kNetWireSegment});

  PointPayload point;
  point.point = Point32{200, 300};
  store.add_point(4, point, OwnerRef{OwnerType::kPinPortShape});

  // Layer without metadata (structural background, drawn underneath).
  store.add_rect(9, Rect32{0, 0, 800, 400}, OwnerRef{OwnerType::kDie});

  std::vector<GeometryLayerMetadata> layers(3);
  layers[0].layer_id = 1;
  layers[0].name = "METAL1";
  layers[1].layer_id = 2;
  layers[1].name = "M2";
  layers[2].layer_id = 3;
  layers[2].name = "VIA1";
  layers[2].type = "via";

  const std::filesystem::path png_path = std::filesystem::temp_directory_path() / "geometry_thumbnail_test.png";
  assert(render_thumbnail_png(store, layers, png_path, 256, 128));

  std::ifstream in(png_path, std::ios::binary);
  const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  in.close();
  assert(bytes.size() > 8 + 12 + 13);

  static constexpr uint8_t kSignature[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
  for (size_t i = 0; i < 8; ++i) {
    assert(bytes[i] == kSignature[i]);
  }

  assert(read_be32(bytes, 8) == 13);
  assert(bytes[12] == 'I' && bytes[13] == 'H' && bytes[14] == 'D' && bytes[15] == 'R');
  assert(read_be32(bytes, 16) == 256);
  assert(read_be32(bytes, 20) == 128);
  assert(bytes[24] == 8);
  assert(bytes[25] == 2);

  std::vector<uint8_t> compressed;
  size_t offset = 8;
  while (offset + 12 <= bytes.size()) {
    const uint32_t length = read_be32(bytes, offset);
    const bool is_idat = bytes[offset + 4] == 'I' && bytes[offset + 5] == 'D' && bytes[offset + 6] == 'A' && bytes[offset + 7] == 'T';
    if (is_idat) {
      compressed.insert(compressed.end(), bytes.begin() + offset + 8, bytes.begin() + offset + 8 + length);
    }
    offset += 12 + length;
  }
  assert(!compressed.empty());

  std::vector<uint8_t> raw(128 * (1 + 256 * 3));
  uLongf raw_size = raw.size();
  assert(uncompress(raw.data(), &raw_size, compressed.data(), compressed.size()) == Z_OK);
  assert(raw_size == raw.size());

  bool has_non_white_pixel = false;
  for (size_t row = 0; row < 128 && !has_non_white_pixel; ++row) {
    const size_t row_begin = row * (1 + 256 * 3);
    for (size_t i = 1; i < 1 + 256 * 3; ++i) {
      if (raw[row_begin + i] != 255) {
        has_non_white_pixel = true;
        break;
      }
    }
  }
  assert(has_non_white_pixel);

  std::filesystem::remove(png_path);

  GeometryStore empty_store;
  assert(!render_thumbnail_png(empty_store, {}, png_path, 64, 64));
}

void test_bulk_export_matches_default_record_payload_and_names()
{
  GeometryStore normal;
  GeometryStoreOptions options;
  options.bulk_export = true;
  GeometryStore bulk(options);
  bulk.reserve_for_bulk(16);
  for (OwnerId i = 0; i < 8; ++i) {
    OwnerRef owner{OwnerType::kNetWireSegment};
    owner.owner_id = i;
    normal.add_rect(static_cast<LayerId>(i % 2), {static_cast<int32_t>(i * 100), 0, static_cast<int32_t>(i * 100 + 5), 5}, owner);
    bulk.add_rect(static_cast<LayerId>(i % 2), {static_cast<int32_t>(i * 100), 0, static_cast<int32_t>(i * 100 + 5), 5}, owner);
    normal.add_owner_name(OwnerType::kNetWireSegment, i, "VDD");
    bulk.add_owner_name(OwnerType::kNetWireSegment, i, "VDD");
  }
  assert(normal.records().size() == bulk.records().size());
  assert(std::equal(normal.records().begin(), normal.records().end(), bulk.records().begin(), [](const auto& a, const auto& b) {
    return a.id == b.id && a.bbox.lx == b.bbox.lx && a.payload_offset == b.payload_offset;
  }));
  assert(std::equal(normal.payloads().begin(), normal.payloads().end(), bulk.payloads().begin()));
  assert(normal.name_records().size() == bulk.name_records().size());
  assert(bulk.delta_events().empty() && bulk.dirty_lod_tile_count() == 0);
  assert(bulk.is_bulk_export());
  assert(bulk.query_owner_name("VDD").empty());

  GeometryStore indexed;
  indexed.add_rect(1, {0, 0, 1, 1}, OwnerRef{OwnerType::kDie});
  for (OwnerId i = 0; i < 10000; ++i)
    indexed.add_owner_name(OwnerType::kDie, i, "VSS");
  assert(indexed.name_records().size() == 10000);
  assert(indexed.name_payloads().size() == 3);
}

void test_tile_pyramid_large_shapes_keep_each_lod_and_clean_up()
{
  GeometryTilePyramidOptions options{64, 4, 1};
  ShapeRecord large;
  large.id = 900;
  large.layer_id = 4;
  large.state = ShapeState::kAlive;
  large.bbox = {0, 0, 10000, 10000};
  ShapeRecord ordinary = large;
  ordinary.id = 901;
  ordinary.bbox = {1, 1, 2, 2};
  GeometryTilePyramid pyramid(options);
  std::vector<ShapeRecord> records{large, ordinary};
  pyramid.rebuild(records);
  const auto incremental = pyramid.summaries();
  const auto streamed = GeometryTilePyramid::build_summaries_only(records, options);
  assert(incremental.size() == streamed.size());
  for (size_t i = 0; i < incremental.size(); ++i) {
    assert(incremental[i].lod_level == streamed[i].lod_level);
    assert(incremental[i].tile_x == streamed[i].tile_x && incremental[i].tile_y == streamed[i].tile_y);
    assert(incremental[i].shape_count == streamed[i].shape_count);
    assert(incremental[i].bbox.lx == streamed[i].bbox.lx && incremental[i].bbox.hx == streamed[i].bbox.hx);
  }
  assert(std::count_if(incremental.begin(), incremental.end(), [](const auto& s) { return s.shape_count == 1 && s.bbox.hx == 10000; })
         == 4);
  ShapeRecord moved = large;
  moved.version = 2;
  moved.bbox = {20000, 20000, 20001, 20001};
  pyramid.mark_dirty_record_update(large, moved);
  pyramid.rebuild_dirty_tiles();
  const auto old_far = pyramid.query(0, 4, {9000, 9000, 9100, 9100});
  assert(std::none_of(old_far.begin(), old_far.end(), [](const auto& s) { return s.bbox.hx == 10000; }));
  assert(pyramid.query(0, 4, moved.bbox).size() == 1);
  pyramid.mark_dirty_record_delete(moved);
  pyramid.rebuild_dirty_tiles();
  assert(pyramid.query(0, 4, moved.bbox).empty());
}

void test_thumbnail_preserves_layer_order_independent_of_record_order()
{
  GeometryStore first;
  GeometryStore second;
  const Rect32 overlap{0, 0, 100, 100};
  first.add_rect(1, overlap, OwnerRef{OwnerType::kDie});
  first.add_rect(2, overlap, OwnerRef{OwnerType::kCore});
  second.add_rect(2, overlap, OwnerRef{OwnerType::kCore});
  second.add_rect(1, overlap, OwnerRef{OwnerType::kDie});
  std::vector<GeometryLayerMetadata> layers(2);
  layers[0].layer_id = 2;
  layers[0].name = "METAL2";
  layers[1].layer_id = 1;
  layers[1].name = "METAL1";
  const auto first_path = std::filesystem::temp_directory_path() / "geometry_thumbnail_layer_order_a.png";
  const auto second_path = std::filesystem::temp_directory_path() / "geometry_thumbnail_layer_order_b.png";
  assert(render_thumbnail_png(first, layers, first_path, 32, 32));
  assert(render_thumbnail_png(second, layers, second_path, 32, 32));
  std::ifstream a(first_path, std::ios::binary), b(second_path, std::ios::binary);
  const std::vector<uint8_t> bytes_a((std::istreambuf_iterator<char>(a)), {});
  const std::vector<uint8_t> bytes_b((std::istreambuf_iterator<char>(b)), {});
  assert(bytes_a == bytes_b);
  std::filesystem::remove(first_path);
  std::filesystem::remove(second_path);
}

void test_geometry_display_writer_offsets_match_data_positions()
{
  const auto path = std::filesystem::temp_directory_path() / "geometry_display_offsets_test.bin";
  nlohmann::json metadata = {{"kind", "test"}, {"key", "offsets"}, {"label", "Offsets"}};
  {
    GeometryDisplayWriter writer(path, metadata, GeometryDisplayWriter::Encoding::kRecords);
    writer.record(nlohmann::json{{"a", 1}});
    writer.record(nlohmann::json{{"b", "value"}});
    writer.finish();
  }
  auto read_bytes = [&path]() {
    std::ifstream input(path, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(input), {});
  };
  auto bytes = read_bytes();
  auto u64 = [&bytes](size_t off) {
    assert(off <= bytes.size() && bytes.size() - off >= 8);
    uint64_t value = 0;
    for (int i = 0; i < 8; ++i)
      value |= uint64_t(bytes[off + i]) << (8 * i);
    return value;
  };
  const size_t data = 40 + metadata.dump().size();
  assert(u64(16) == data - 40 && u64(24) == 2);
  const uint64_t index = u64(32);
  assert(index > data && index + 24 == bytes.size());
  assert(u64(index) == 0);
  assert(u64(index + 8) > 0 && u64(index + 8) < index - data);
  assert(u64(index + 16) == index - data);

  {
    GeometryDisplayWriter writer(path, metadata, GeometryDisplayWriter::Encoding::kCells);
    writer.cell(1, 2, {0, 0, 4, 5}, 1.5);
    writer.cell(3, 4, {4, 5, 8, 10}, -2.0);
    writer.finish();
  }
  bytes = read_bytes();
  assert(bytes.size() == data + 2 * 32);
  assert((u64(16) >> 32) == 32 && u64(24) == 2 && u64(32) == 0);
  assert(std::bit_cast<double>(u64(data + 24)) == 1.5);
  assert(u64(data + 32) == (3ULL | (4ULL << 32)));
  assert(std::bit_cast<double>(u64(data + 32 + 24)) == -2.0);
  std::filesystem::remove(path);
}

void test_render_thumbnail_png_excludes_power_shapes()
{
  GeometryStore store;
  store.add_rect(0, Rect32{0, 0, 1000, 1000}, OwnerRef{OwnerType::kDie});
  // Signal wire only in the left half [100..300] x [100..900] on METAL1 (blue).
  store.add_rect(1, Rect32{100, 100, 300, 900}, OwnerRef{OwnerType::kNetWireSegment, 0, 0, 0, 10});
  store.add_owner_name(OwnerType::kNetWireSegment, 10, "sig_a");

  // Full-die top-metal PDN special net stripe on METAL7 (must be excluded).
  store.add_rect(7, Rect32{0, 0, 1000, 1000}, OwnerRef{OwnerType::kSpecialWireSegment, 0, 0, 0, 1});
  // Derived PDN via on METAL7 in the right half (must be excluded).
  const OwnerId special_via_owner = (static_cast<OwnerId>(static_cast<uint8_t>(OwnerType::kSpecialWireSegment)) << 56U) | 1ULL;
  store.add_rect(7, Rect32{600, 200, 900, 800}, OwnerRef{OwnerType::kVia, 0, 0, 0, special_via_owner});
  // Regular net marked as power (named VDD) in the right half (must be excluded via excluded_power_nets).
  store.add_rect(7, Rect32{600, 200, 900, 800}, OwnerRef{OwnerType::kNetWireSegment, 0, 0, 0, 20});
  store.add_owner_name(OwnerType::kNetWireSegment, 20, "VDD");
  // Special-flagged stripe on METAL7 in the right half (must be excluded via flags).
  store.add_rect(7, Rect32{600, 200, 900, 800}, OwnerRef{OwnerType::kNetWireSegment, 0, 0, 0, 30},
                 route_shape_flags(RouteStatus::kRouted, SpecialShapeKind::kStripe, false));

  std::vector<GeometryLayerMetadata> layers(2);
  layers[0].layer_id = 1;
  layers[0].name = "METAL1";
  layers[0].type = "routing";
  layers[1].layer_id = 7;
  layers[1].name = "METAL7";
  layers[1].type = "routing";

  const std::filesystem::path png_path = std::filesystem::temp_directory_path() / "geometry_thumbnail_no_power_test.png";
  const std::vector<std::string> excluded_power = {"VDD"};
  assert(render_thumbnail_png(store, layers, png_path, 128, 128, excluded_power));

  std::ifstream in(png_path, std::ios::binary);
  const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  in.close();
  std::filesystem::remove(png_path);

  std::vector<uint8_t> compressed;
  size_t offset = 8;
  while (offset + 12 <= bytes.size()) {
    const uint32_t length = read_be32(bytes, offset);
    const bool is_idat = bytes[offset + 4] == 'I' && bytes[offset + 5] == 'D' && bytes[offset + 6] == 'A'
                         && bytes[offset + 7] == 'T';
    if (is_idat) {
      compressed.insert(compressed.end(), bytes.begin() + offset + 8, bytes.begin() + offset + 8 + length);
    }
    offset += 12 + length;
  }
  std::vector<uint8_t> raw(128 * (1 + 128 * 3));
  uLongf raw_size = raw.size();
  assert(uncompress(raw.data(), &raw_size, compressed.data(), compressed.size()) == Z_OK);

  auto rgb_at = [&](size_t x, size_t y) {
    const size_t pos = y * (1 + 128 * 3) + 1 + x * 3;
    return std::array<uint8_t, 3>{raw[pos], raw[pos + 1], raw[pos + 2]};
  };
  // Right half (x=96, y=64): only Die background (neutral grey R==G==B), NO METAL7 reddish power stripe!
  const auto right_px = rgb_at(96, 64);
  assert(right_px[0] == right_px[1] && right_px[1] == right_px[2]);
  // Left half (x=28, y=64): METAL1 blue signal wire MUST be present (B > R).
  const auto left_px = rgb_at(28, 64);
  assert(left_px[2] > left_px[0]);
}

}  // namespace

int main()
{
  test_v2_layout_abi_and_orient_transforms();
  test_rect_normalization_and_intersection();
  test_shape_id_allocator_is_monotonic();
  test_shape_table_insert_update_and_delete();
  test_geometry_store_queries_by_shape_and_layer();
  test_geometry_store_supports_point_and_line_shapes();
  test_geometry_store_queries_alive_shapes_by_owner();
  test_geometry_store_queries_alive_shapes_by_owner_name();
  test_geometry_store_local_names_do_not_pollute_owner_name_queries();
  test_geometry_name_interning_and_legacy_ids();
  test_geometry_store_counts_alive_shapes_by_owner_type_and_layer();
  test_owner_type_label_includes_instance_halo();
  test_geometry_spatial_index_returns_unique_layer_candidates();
  test_geometry_spatial_index_updates_and_removes_shapes();
  test_geometry_tile_pyramid_builds_layer_lod_summaries();
  test_geometry_tile_pyramid_coarsens_parent_lod_tiles();
  test_geometry_tile_pyramid_rebuilds_dirty_tiles_only();
  test_geometry_tile_pyramid_rebuilds_dirty_tiles_from_indexed_candidates();
  test_geometry_tile_pyramid_handles_large_shapes_without_tile_explosion();
  test_geometry_store_accepts_spatial_and_lod_options();
  test_geometry_store_clear_resets_records_owners_payloads_and_shape_ids();
  test_geometry_store_preserves_shape_ids_by_owner_path_across_rebuild();
  test_geometry_store_preserves_versions_for_unchanged_rebuilt_shapes();
  test_geometry_store_marks_and_rebuilds_dirty_lod_tiles();
  test_geometry_store_reports_indexed_dirty_lod_rebuild_candidate_count();
  test_geometry_store_records_delta_events_for_insert_update_and_delete();
  test_geometry_edit_command_carries_expected_version();
  test_geometry_edit_diagnostic_flags_round_trip();
  test_snapshot_header_has_stable_schema_identity();
  test_snapshot_rejects_wrapped_payload_range();
  test_geometry_indices_handle_extreme_tile_coordinates();
  test_render_thumbnail_png_writes_valid_png();
  test_bulk_export_matches_default_record_payload_and_names();
  test_tile_pyramid_large_shapes_keep_each_lod_and_clean_up();
  test_geometry_display_writer_offsets_match_data_positions();
  test_thumbnail_preserves_layer_order_independent_of_record_order();
  test_render_thumbnail_png_excludes_power_shapes();
  return 0;
}
