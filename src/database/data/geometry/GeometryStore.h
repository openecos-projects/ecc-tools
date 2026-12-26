#pragma once

#include <cstddef>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "GeometryDelta.h"
#include "GeometryName.h"
#include "GeometrySpatialIndex.h"
#include "GeometryTilePyramid.h"
#include "OwnerRef.h"
#include "ShapeId.h"
#include "ShapeTable.h"

namespace ecc::geometry {

struct OwnerIndexKey
{
  OwnerType type = OwnerType::kNone;
  OwnerId owner_id = 0;

  bool operator==(const OwnerIndexKey& other) const { return type == other.type && owner_id == other.owner_id; }
};

struct OwnerIndexKeyHash
{
  size_t operator()(const OwnerIndexKey& key) const
  {
    const size_t type_hash = std::hash<uint8_t>{}(static_cast<uint8_t>(key.type));
    const size_t id_hash = std::hash<OwnerId>{}(key.owner_id);
    return type_hash ^ (id_hash + 0x9e3779b97f4a7c15ULL + (type_hash << 6U) + (type_hash >> 2U));
  }
};

struct OwnerShapeKey
{
  OwnerType type = OwnerType::kNone;
  OwnerId owner_id = 0;
  uint32_t path0 = 0;
  uint32_t path1 = 0;
  uint32_t path2 = 0;
  uint32_t path3 = 0;

  bool operator==(const OwnerShapeKey& other) const
  {
    return type == other.type && owner_id == other.owner_id && path0 == other.path0 && path1 == other.path1 && path2 == other.path2
           && path3 == other.path3;
  }
};

struct OwnerShapeKeyHash
{
  size_t operator()(const OwnerShapeKey& key) const;
};

struct GeometryStoreOptions
{
  GeometrySpatialIndexOptions spatial_index;
  GeometryTilePyramidOptions lod_pyramid;
  bool bulk_export = false;
};

class GeometryStore
{
 public:
  explicit GeometryStore(GeometryStoreOptions options = {});

  void clear();
  bool is_bulk_export() const { return _bulk_export; }
  const GeometryTilePyramidOptions& lod_options() const { return _lod_pyramid.options(); }
  void reserve_for_bulk(size_t approx_shapes);
  // Instanced side tables share the flat store's ID sequence, but have no ShapeTable entry.
  ShapeId allocate_instanced_shape_id() { return _shape_ids.allocate(); }
  void reserve_instanced_shape_ids(ShapeId last) { _shape_ids.reserve_seen_id(last); }
  ShapeId next_shape_id() const { return _shape_ids.next_id(); }
  void clear_preserving_shape_ids();
  bool replace_snapshot(std::vector<ShapeRecord> records, std::vector<OwnerRef> owners, std::vector<std::byte> payloads);
  bool replace_snapshot(std::vector<ShapeRecord> records, std::vector<OwnerRef> owners, std::vector<std::byte> payloads,
                        std::vector<GeometryNameRecord> name_records, std::vector<std::byte> name_payloads);

  ShapeId add_rect(LayerId layer_id, Rect32 rect, OwnerRef owner, uint32_t flags = 0);
  ShapeId add_point(LayerId layer_id, PointPayload point, OwnerRef owner, uint32_t flags = 0);
  ShapeId add_line(LayerId layer_id, LinePayload line, OwnerRef owner, uint32_t flags = 0);
  void add_owner_name(OwnerType type, OwnerId owner_id, std::string_view name);
  NameId add_local_name(std::string_view name);
  bool update_rect(ShapeId id, Rect32 rect, uint64_t command_id = 0);
  bool update_rect(ShapeId id, Rect32 rect, uint64_t command_id, std::optional<uint16_t> flags);
  bool delete_shape(ShapeId id);

  const ShapeRecord* find_shape(ShapeId id) const;
  OwnerRef owner_of(ShapeId id) const;

  std::span<const ShapeRecord> records() const;
  std::span<const OwnerRef> owners() const;
  std::span<const std::byte> payloads() const;
  std::span<const GeometryNameRecord> name_records() const;
  std::span<const std::byte> name_payloads() const;
  std::span<const GeometryDeltaEvent> delta_events() const;
  void clear_delta_events();
  void rebuild_lod_tiles();
  void rebuild_dirty_lod_tiles();
  size_t dirty_lod_tile_count() const;
  size_t last_dirty_lod_rebuild_candidate_count() const;
  std::vector<GeometryTileSummary> lod_summaries() const;
  std::vector<GeometryTileSummary> query_lod_tiles(uint8_t lod_level, LayerId layer_id, Rect32 viewport) const;
  std::map<OwnerType, uint64_t> count_alive_shapes_by_owner_type() const;
  std::map<LayerId, uint64_t> count_alive_shapes_by_layer() const;

  std::vector<ShapeId> query_intersect(LayerId layer_id, Rect32 bbox) const;
  std::vector<ShapeId> query_owner(OwnerType type, OwnerId owner_id) const;
  std::vector<ShapeId> query_owner_name(std::string_view name) const;

 private:
  struct PreservedShapeState
  {
    ShapeId id = 0;
    ShapeVersion version = 0;
    LayerId layer_id = 0;
    ShapeKind kind = ShapeKind::kRect;
    ShapeState state = ShapeState::kAlive;
    uint16_t flags = 0;
    Rect32 bbox;
  };

  struct AllocatedShapeIdentity
  {
    ShapeId id = 0;
    ShapeVersion version = 1;
    bool restored = false;
    ShapeVersion old_version = 0;
    Rect32 old_bbox;
  };

  AllocatedShapeIdentity allocate_shape_identity(OwnerRef owner, LayerId layer_id, ShapeKind kind, uint16_t flags, Rect32 bbox);
  void append_rebuild_delta(const AllocatedShapeIdentity& identity, const ShapeRecord& record);
  void index_shape(const ShapeRecord& record, OwnerRef owner);
  void append_delta(GeometryDeltaOp op, ShapeId shape_id, ShapeVersion old_version, ShapeVersion new_version, Rect32 old_bbox,
                    Rect32 new_bbox, uint64_t command_id = 0);
  bool replace_names(std::vector<GeometryNameRecord> name_records, std::vector<std::byte> name_payloads);
  NameId append_name(OwnerType type, OwnerId owner_id, const std::string& name);
  void rebuild_name_index();

  ShapeIdAllocator _shape_ids;
  ShapeTable _shapes;
  std::vector<OwnerRef> _owners;
  std::vector<GeometryNameRecord> _name_records;
  std::vector<std::byte> _name_payloads;
  std::unordered_map<std::string, NameId> _local_name_ids;
  std::unordered_map<std::string, std::pair<uint64_t, uint32_t>> _interned_name_payloads;
  std::vector<GeometryDeltaEvent> _delta_events;
  uint64_t _next_delta_sequence = 1;
  GeometrySpatialIndex _spatial_index;
  GeometryTilePyramid _lod_pyramid;
  std::unordered_map<OwnerIndexKey, std::vector<ShapeId>, OwnerIndexKeyHash> _owner_index;
  std::unordered_map<OwnerShapeKey, PreservedShapeState, OwnerShapeKeyHash> _preserved_shapes_by_owner_path;
  std::unordered_map<std::string, std::unordered_set<OwnerIndexKey, OwnerIndexKeyHash>> _name_index;
  struct BulkNameKey
  {
    OwnerType type;
    OwnerId owner_id;
    uint64_t name_offset;
    bool operator==(const BulkNameKey&) const = default;
  };
  struct BulkNameKeyHash
  {
    size_t operator()(const BulkNameKey& key) const
    {
      size_t seed = OwnerIndexKeyHash{}(OwnerIndexKey{key.type, key.owner_id});
      return seed ^ (std::hash<uint64_t>{}(key.name_offset) + 0x9e3779b97f4a7c15ULL + (seed << 6U) + (seed >> 2U));
    }
  };
  std::unordered_set<BulkNameKey, BulkNameKeyHash> _bulk_name_keys;
  bool _bulk_export = false;
};

}  // namespace ecc::geometry
