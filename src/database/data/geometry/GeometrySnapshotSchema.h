#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "ClockTreeSchema.h"
#include "GeometryTypes.h"
#include "OwnerRef.h"
#include "ShapeRecord.h"

namespace ecc::geometry {

constexpr uint32_t kGeometrySchemaVersion = 1;
constexpr uint32_t kGeometrySchemaVersionV2 = 2;
constexpr uint64_t kGeometryFileMagic = 0x454347454f4d3031ULL;  // ECGEOM01

enum class GeometryFileKind : uint16_t
{
  kUnknown = 0,
  kMeta = 1,
  kShapes = 2,
  kPayload = 3,
  kOwners = 4,
  kNames = 5,
  kNameIndex = 6,
  kOwnerIndex = 7,
  kTiles = 8,
  kView = 9,
  kSidMap = 10,
  kDelta = 11,
  kClockTreeMeta = 12,
  kClockTreeNodes = 13,
  kClockTreeEdges = 14,
  kClockTreeTiming = 15,
  kClockTreeStrings = 16,
  kMasterGeomTable = 17,
  kMasterGeomRects = 18,
  kViaGeomTable = 19,
  kViaGeomRects = 20,
  kInstances = 21,
  kViaInstances = 22,
};

struct MasterGeomRecord
{
  uint32_t master_id;
  NameId name_id;
  int32_t origin_x;
  int32_t origin_y;
  int32_t width;
  int32_t height;
  uint32_t rect_first;
  uint32_t rect_count;
  uint32_t pin_rect_count;
  uint8_t master_kind;
  uint8_t has_high_layers;
  uint16_t reserved0;
  uint64_t layer_mask_low;
  uint64_t layer_mask_high;
};

struct MasterLocalRectRecord
{
  LayerId layer_id;
  uint8_t kind;
  uint8_t reserved0;
  NameId pin_name_id;
  Rect32 local_rect;
  uint16_t path1;
  uint16_t path2;
  uint16_t path3;
  uint16_t reserved1;
};

struct ViaMasterGeomRecord
{
  uint32_t via_master_id;
  NameId local_name_id;
  uint32_t rect_first;
  uint32_t rect_count;
  Rect32 local_bbox;
  uint64_t layer_mask_low;
  uint64_t layer_mask_high;
};

struct ViaLocalRectRecord
{
  LayerId layer_id;
  uint8_t part;
  uint8_t reserved0;
  Rect32 local_rect;
};

struct InstanceRecord
{
  ShapeId shape_id;
  OwnerId owner_id;
  uint32_t path0;
  uint32_t master_id;
  NameId name_id;
  NameId local_name_id;
  int32_t x;
  int32_t y;
  uint8_t orient;
  uint8_t has_halo;
  uint16_t flags;
  uint32_t halo_shape_id_off;
  Rect32 bbox;
  Rect32 halo_bbox;
};

struct ViaInstanceRecord
{
  ShapeId shape_id;
  OwnerId owner_id;
  uint32_t path0;
  uint32_t path1;
  uint32_t path2;
  uint32_t via_master_id;
  NameId local_name_id;
  int32_t x;
  int32_t y;
  uint8_t orient;
  uint8_t mask_bottom;
  uint8_t mask_cut;
  uint8_t mask_top;
  uint16_t flags;
  uint16_t reserved0;
  Rect32 world_bbox;
  uint32_t reserved1;
};

static_assert(std::is_trivially_copyable_v<MasterGeomRecord> && sizeof(MasterGeomRecord) == 56);
static_assert(offsetof(MasterGeomRecord, master_id) == 0 && offsetof(MasterGeomRecord, name_id) == 4);
static_assert(offsetof(MasterGeomRecord, origin_x) == 8 && offsetof(MasterGeomRecord, origin_y) == 12);
static_assert(offsetof(MasterGeomRecord, width) == 16 && offsetof(MasterGeomRecord, height) == 20);
static_assert(offsetof(MasterGeomRecord, rect_first) == 24 && offsetof(MasterGeomRecord, rect_count) == 28);
static_assert(offsetof(MasterGeomRecord, pin_rect_count) == 32 && offsetof(MasterGeomRecord, master_kind) == 36);
static_assert(offsetof(MasterGeomRecord, has_high_layers) == 37 && offsetof(MasterGeomRecord, reserved0) == 38);
static_assert(offsetof(MasterGeomRecord, layer_mask_low) == 40 && offsetof(MasterGeomRecord, layer_mask_high) == 48);
static_assert(std::is_trivially_copyable_v<MasterLocalRectRecord> && sizeof(MasterLocalRectRecord) == 32);
static_assert(offsetof(MasterLocalRectRecord, layer_id) == 0 && offsetof(MasterLocalRectRecord, kind) == 2);
static_assert(offsetof(MasterLocalRectRecord, reserved0) == 3 && offsetof(MasterLocalRectRecord, pin_name_id) == 4);
static_assert(offsetof(MasterLocalRectRecord, local_rect) == 8);
static_assert(offsetof(MasterLocalRectRecord, path1) == 24 && offsetof(MasterLocalRectRecord, path2) == 26);
static_assert(offsetof(MasterLocalRectRecord, path3) == 28 && offsetof(MasterLocalRectRecord, reserved1) == 30);
static_assert(std::is_trivially_copyable_v<ViaMasterGeomRecord> && sizeof(ViaMasterGeomRecord) == 48);
static_assert(offsetof(ViaMasterGeomRecord, via_master_id) == 0 && offsetof(ViaMasterGeomRecord, local_name_id) == 4);
static_assert(offsetof(ViaMasterGeomRecord, rect_first) == 8 && offsetof(ViaMasterGeomRecord, rect_count) == 12);
static_assert(offsetof(ViaMasterGeomRecord, local_bbox) == 16 && offsetof(ViaMasterGeomRecord, layer_mask_low) == 32);
static_assert(offsetof(ViaMasterGeomRecord, layer_mask_high) == 40);
static_assert(std::is_trivially_copyable_v<ViaLocalRectRecord> && sizeof(ViaLocalRectRecord) == 20);
static_assert(offsetof(ViaLocalRectRecord, layer_id) == 0 && offsetof(ViaLocalRectRecord, part) == 2);
static_assert(offsetof(ViaLocalRectRecord, reserved0) == 3 && offsetof(ViaLocalRectRecord, local_rect) == 4);
static_assert(std::is_trivially_copyable_v<InstanceRecord> && sizeof(InstanceRecord) == 80);
static_assert(offsetof(InstanceRecord, shape_id) == 0 && offsetof(InstanceRecord, owner_id) == 8);
static_assert(offsetof(InstanceRecord, path0) == 16 && offsetof(InstanceRecord, master_id) == 20);
static_assert(offsetof(InstanceRecord, name_id) == 24 && offsetof(InstanceRecord, local_name_id) == 28);
static_assert(offsetof(InstanceRecord, x) == 32 && offsetof(InstanceRecord, y) == 36);
static_assert(offsetof(InstanceRecord, orient) == 40 && offsetof(InstanceRecord, has_halo) == 41);
static_assert(offsetof(InstanceRecord, flags) == 42 && offsetof(InstanceRecord, halo_shape_id_off) == 44);
static_assert(offsetof(InstanceRecord, bbox) == 48 && offsetof(InstanceRecord, halo_bbox) == 64);
static_assert(std::is_trivially_copyable_v<ViaInstanceRecord> && sizeof(ViaInstanceRecord) == 72);
static_assert(offsetof(ViaInstanceRecord, shape_id) == 0 && offsetof(ViaInstanceRecord, owner_id) == 8);
static_assert(offsetof(ViaInstanceRecord, path0) == 16 && offsetof(ViaInstanceRecord, path1) == 20);
static_assert(offsetof(ViaInstanceRecord, path2) == 24 && offsetof(ViaInstanceRecord, via_master_id) == 28);
static_assert(offsetof(ViaInstanceRecord, local_name_id) == 32 && offsetof(ViaInstanceRecord, x) == 36);
static_assert(offsetof(ViaInstanceRecord, y) == 40 && offsetof(ViaInstanceRecord, orient) == 44);
static_assert(offsetof(ViaInstanceRecord, mask_bottom) == 45 && offsetof(ViaInstanceRecord, mask_cut) == 46);
static_assert(offsetof(ViaInstanceRecord, mask_top) == 47 && offsetof(ViaInstanceRecord, flags) == 48);
static_assert(offsetof(ViaInstanceRecord, reserved0) == 50 && offsetof(ViaInstanceRecord, world_bbox) == 52);
static_assert(offsetof(ViaInstanceRecord, reserved1) == 68);

struct GeometryFileHeader
{
  uint64_t magic = kGeometryFileMagic;
  uint32_t schema_version = kGeometrySchemaVersion;
  uint32_t header_size = sizeof(GeometryFileHeader);
  GeometryFileKind file_kind = GeometryFileKind::kUnknown;
  uint16_t flags = 0;
  uint32_t record_size = 0;
  uint64_t record_count = 0;
  uint64_t payload_size = 0;
  uint64_t reserved0 = 0;
  uint64_t reserved1 = 0;
};

struct GeometryMetaRecord
{
  uint64_t shape_count = 0;
  uint64_t owner_count = 0;
  uint64_t payload_size = 0;
  uint64_t name_record_count = 0;
  uint64_t name_payload_size = 0;
  ShapeId next_shape_id = 1;
  uint64_t reserved0 = 0;
  uint64_t reserved1 = 0;
};

struct GeometrySidMapRecord
{
  ShapeId shape_id = 0;
  OwnerRef owner;
};

struct GeometryViewTileRecord
{
  uint8_t lod_level = 0;
  uint8_t reserved0 = 0;
  LayerId layer_id = 0;
  int32_t tile_x = 0;
  int32_t tile_y = 0;
  uint32_t shape_count = 0;
  uint32_t reserved1 = 0;
  Rect32 bbox;
};

}  // namespace ecc::geometry
