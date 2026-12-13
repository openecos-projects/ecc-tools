// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace eccdb::binary_v3 {

// The wire is little-endian. All section offsets are relative to the raw
// chunk start. Absent IDs and absent dense indices use all-one bits unless
// otherwise noted. Symbol 0 is invalid. Reserved fields are written as zero.
// TOC entries are in ascending file-offset order and the TOC ends at EOF.
// Bundle writers populate the 60-byte header prefix CRC for the ECC STA dispatcher.
// Chunk CRCs remain zero. Native readers ignore both fields.
// The legacy self-hash fields are retained for format compatibility.
// Dependency hashes are XXH3-128 low64 of the raw Tech rules chunk and the
// raw Library masters archive range. These are independent of the codec.
// A ByteRange named archive contains private C++ state for lossless restore.
inline constexpr char kMagic[8] = {'E', 'C', 'C', 'D', 'B', 3, 0, 0};
inline constexpr uint16_t kEntity64 = 1;
inline constexpr uint16_t kViewerMmap = 2;
inline constexpr uint16_t kNativeDesignOnly = 4;
inline constexpr uint8_t kOptional = 1;
inline constexpr uint16_t kTechRulesViaValuesMinor = 1;
inline constexpr uint16_t kFloorplanUnifiedFillsMinor = 3;
inline constexpr uint16_t kInstancesOwnerValuesMinor = 1;
inline constexpr uint16_t kNetlistTermFlagsMinor = 2;
inline constexpr uint16_t kGeometryNetValuesMinor = 2;
inline constexpr uint16_t kLibMastersOwnerValuesMinor = 1;
inline constexpr uint32_t kNoIndex = UINT32_MAX;

enum class BinaryDomainKind : uint16_t { kTech = 1, kLib, kDesign, kBundle };
enum class BinaryCodec : uint8_t { kNone = 0, kZstd, kZlib };
enum class RenderDrawingCategory : uint8_t {
  kInstanceMacro, kInstanceStdCell, kInstanceFiller, kHalo, kNetSignal, kNetClock,
  kNetOther, kVias, kIoPins, kPlacement, kTracks, kGCells, kObstructions,
  kBoundaries, kFill, kRegions, kPdnPower, kPdnGround,
};

enum class BinaryV3ChunkType : uint32_t {
  kSymbolTable = 0x0001,
  kTechLayersPod = 0x0002,
  kTechViasPod = 0x0003,
  kLibSitesPod = 0x0004,
  kLibMastersPod = 0x0005,
  kDesignGlobalPod = 0x0006,
  kDesignFloorplanPod = 0x0007,
  kDesignInstancesPod = 0x0008,
  kDesignNetlistCsrPod = 0x0009,
  kDesignCompactRouting = 0x000A,
  kDesignGeometryPod = 0x000B,
  kRenderLayerShapesPod = 0x000C,
  kOverviewTilesPod = 0x000D,
  kPackDrcPod = 0x000E,
  kPackClockTreePod = 0x000F,
  kTechRulesOpaque = 0x1001,
  kDesignPinAccessOpaque = 0x1002,
  kDesignHierOpaque = 0x1003,
  kPackTimingOpaque = 0x1004,
  kPackParasiticOpaque = 0x1005,
  kPackPowerOpaque = 0x1006,
};

// A table's stride can grow in a minor version. Read each known prefix
// using stride, or cast the whole slice when stride equals sizeof(record).
struct alignas(8) BinaryV3FileHeader
{
  char magic[8];
  uint16_t format_major;
  uint16_t format_minor;
  uint16_t domain_kind;
  uint16_t flags;
  uint64_t self_hash_lo;
  uint64_t self_hash_hi;
  uint64_t dep_tech_hash;
  uint64_t dep_lib_hash;
  uint64_t toc_offset;
  uint32_t chunk_count;
  uint32_t header_crc32;
};
struct alignas(8) BinaryV3ChunkEntry
{
  uint32_t chunk_type;
  uint16_t schema_major;
  uint16_t schema_minor;
  uint8_t codec;
  uint8_t flags;
  uint16_t record_stride;
  uint32_t crc32;
  uint64_t file_offset;
  uint64_t stored_bytes;
  uint64_t raw_bytes;
};
struct alignas(4) RectPod
{
  int32_t xl;
  int32_t yl;
  int32_t xh;
  int32_t yh;
};
struct alignas(4) PointPod
{
  int32_t x;
  int32_t y;
};
struct alignas(8) ByteRange
{
  uint64_t offset;
  uint64_t size;
};
struct alignas(8) PodTable
{
  uint64_t offset;
  uint32_t count;
  uint32_t stride;
};

// Symbol range offsets are relative to the string arena.
struct alignas(8) SymbolRange
{
  uint64_t offset;
  uint32_t length;
  uint32_t reserved;
};
struct alignas(8) SymbolTableHeader
{
  PodTable ranges;
  ByteRange arena;
  uint32_t design_symbol_count;
  uint32_t reserved;
};
struct alignas(8) TechLayerPod
{
  uint32_t id;
  uint32_t name_sym;
  uint32_t order;
  uint8_t type;
  uint8_t dir;
  uint16_t flags;
  int32_t width;
  int32_t pitch_x;
  int32_t pitch_y;
  int32_t offset_x;
  int32_t offset_y;
  int32_t min_spacing;
  uint32_t lef58_count;
  uint32_t reserved;
};
struct alignas(8) TechViaPod
{
  uint32_t id;
  uint32_t name_sym;
  uint32_t rect_first;
  uint32_t rect_count;
  uint32_t flags;
  uint32_t reserved;
};
struct alignas(8) LayerRectPod
{
  RectPod bbox;
  uint32_t layer_id;
  uint32_t flags;
};
struct alignas(8) LayerPolygonPod
{
  uint32_t layer_id;
  uint32_t first;
  uint32_t count;
  uint32_t flags;
};
struct alignas(8) TechViasHeader
{
  PodTable vias;
  PodTable rectangles;
};
struct alignas(8) SitePod
{
  uint64_t id;
  uint32_t name_sym;
  int32_t width;
  int32_t height;
  uint8_t site_class;
  uint8_t symmetry;
  uint16_t flags;
};
struct alignas(8) CellMasterPod
{
  uint64_t id;
  uint32_t name_sym;
  uint32_t site_index;
  RectPod bbox;
  uint32_t term_first;
  uint32_t term_count;
  uint32_t obs_first;
  uint32_t obs_count;
  uint32_t flags;
  uint32_t polygon_first;
  uint32_t polygon_count;
  uint32_t reserved;
};
struct alignas(8) MasterTermPod
{
  uint64_t id;
  uint32_t name_sym;
  uint32_t rect_first;
  uint32_t rect_count;
  uint32_t polygon_first;
  uint32_t polygon_count;
  uint8_t direction;
  uint8_t use;
  uint16_t flags;
};
struct alignas(8) LibMastersHeader
{
  PodTable masters;
  PodTable terms;
  PodTable rectangles;
  PodTable polygons;
  PodTable points;
  ByteRange archive;
};

// One record at chunk offset zero. Counts refer to the render projection.
struct alignas(8) DesignGlobalPod
{
  uint32_t design_name_sym;
  uint32_t version_sym;
  int32_t dbu_per_micron;
  int32_t mfg_grid;
  RectPod die_bbox;
  RectPod core_bbox;
  uint32_t category_counts[32];
  uint64_t instance_count;
  uint64_t net_count;
  uint64_t wire_count;
  uint64_t shape_count;
};
struct alignas(8) InstancePod
{
  uint64_t id;
  uint32_t name_sym;
  uint32_t master_idx;
  int32_t x;
  int32_t y;
  RectPod halo;
  uint8_t orient;
  uint8_t status;
  uint16_t flags;
  uint32_t reserved;
};
struct alignas(8) InstanceTableHeader
{
  PodTable records;
  ByteRange archive;
};
struct alignas(8) NetPod
{
  uint64_t id;
  uint32_t name_sym;
  uint16_t flags;
  uint8_t use;
  uint8_t special;
};
struct alignas(8) BlockTermPod
{
  uint64_t id;
  uint32_t name_sym;
  uint32_t net_index;
  uint8_t direction;
  uint8_t use;
  uint16_t flags;
  uint32_t reserved;
};
struct alignas(8) BlockPinPod
{
  uint64_t id;
  uint32_t term_index;
  uint8_t orient;
  uint8_t status;
  uint16_t flags;
  RectPod bbox;
  int32_t x;
  int32_t y;
};

// A missing instance index denotes a block terminal. Terminal index is global.
struct alignas(8) NetPinPod
{
  uint64_t id;
  uint32_t instance_index;
  uint32_t terminal_index;
  uint32_t net_index;
  uint32_t special_net_index;
  uint32_t flags;
  uint32_t reserved;
};
struct alignas(8) BusPod
{
  uint32_t name_sym;
  int32_t left;
  int32_t right;
  uint32_t bit_first;
  uint32_t bit_count;
  uint32_t module_index;
};

// CSR offsets count is nets + 1. Indices address the pins table. Bus bits store module-local net indices.
struct alignas(8) NetlistCsrHeader
{
  PodTable nets;
  PodTable block_terms;
  PodTable block_pins;
  PodTable pins;
  PodTable net_pin_offsets;
  PodTable net_pin_indices;
  PodTable buses;
  PodTable bus_bits;
  ByteRange archive;
};
struct alignas(8) FloorplanObjectPod
{
  uint64_t id;
  uint32_t name_sym;
  uint16_t kind;
  uint16_t flags;
  RectPod bbox;
  int32_t x;
  int32_t y;
  uint32_t count_x;
  uint32_t count_y;
  int32_t step_x;
  int32_t step_y;
  uint32_t first;
  uint32_t count;
  uint32_t polygon_first;
  uint32_t polygon_count;
  uint32_t layer_id;
  uint32_t aux;
};

// Floorplan kinds: 1 row, 2 track, 3 gcell, 4 region, 5 group, 6 blockage, 7 fill, 8 slot, 9 polygon fill, 10 via fill, 11 property definition, 12 pin properties.
struct alignas(8) FloorplanHeader
{
  PodTable objects;
  PodTable rectangles;
  PodTable polygons;
  PodTable points;
  PodTable refs;
  ByteRange archive;
};

// Order entries use top two bits as kind (segment, via, patch, point) and
// a wire-local 30-bit index. The cold range is relative to the archive
// range within CompactRoutingHeader.
struct alignas(8) WirePod
{
  uint64_t id;
  uint32_t net_index;
  uint32_t shield_sym;
  uint32_t status;
  uint32_t order_first;
  uint32_t order_count;
  uint32_t segment_first;
  uint32_t segment_count;
  uint32_t via_first;
  uint32_t via_count;
  uint32_t patch_first;
  uint32_t patch_count;
  uint32_t point_first;
  uint32_t point_count;
  uint32_t next_source_path;
  uint32_t last_source_path;
  uint32_t restore_index;
  ByteRange cold;
};
struct alignas(4) RouteSegmentPod
{
  uint32_t layer;
  int32_t x0;
  int32_t y0;
  int32_t x1;
  int32_t y1;
  uint16_t flags;
  uint16_t cold_index;
};
struct alignas(4) RouteViaPod
{
  uint32_t layer;
  uint32_t exit_layer;
  int32_t x;
  int32_t y;
  uint32_t via_def_packed;
  uint8_t orient;
  uint8_t flags;
  uint16_t cold_index;
};
struct alignas(4) RoutePatchPod
{
  uint32_t layer;
  RectPod bbox;
  uint16_t flags;
  uint16_t cold_index;
};
struct alignas(4) RoutePointPod
{
  int32_t x;
  int32_t y;
  uint32_t flags;
  int32_t extension;
};
struct alignas(8) CompactRoutingHeader
{
  PodTable wires;
  PodTable order;
  PodTable segments;
  PodTable vias;
  PodTable patches;
  PodTable points;
  ByteRange archive;
};
// Geometry points are owner-local for historical block-pin rows and absolute
// otherwise. From minor 2 onward, id is a deterministic export-row identity
// ordered by Net ID and source order. The private archive preserves Net-local
// DesignNetShapeId values and their next_shape_id counter.
struct alignas(8) GeometryPod
{
  uint64_t id;
  uint64_t owner_id;
  RectPod bbox;
  uint32_t layer_id;
  uint32_t flags;
  uint32_t first_point;
  uint32_t point_count;
  uint8_t kind;
  uint8_t owner_type;
  uint16_t reserved;
  uint32_t source_path;
};
struct alignas(8) GeometryHeader
{
  PodTable records;
  PodTable points;
  ByteRange archive;
};

// Directory is sorted by layer ID. record_offset is relative to the shapes table start.
struct alignas(8) RenderLayerHeader
{
  PodTable layers;
  PodTable shapes;
  PodTable points;
  PodTable owners;
};
struct alignas(8) RenderLayerDirectoryEntry
{
  uint32_t layer_id;
  uint32_t shape_count;
  uint64_t record_offset;
  RectPod layer_bbox;
  uint32_t category_counts[32];
};

// object_index addresses the corresponding instance, net, wire, terminal or floorplan table when available.
// Owner type values 0..14 follow GeometryOwnerDomain in EccDB v3.0.
// Type 15 denotes a floorplan row.
struct alignas(8) RenderOwnerPod
{
  uint64_t entity_id;
  uint32_t object_index;
  uint8_t type;
  uint8_t reserved[3];
};

// Meta fields from the least significant bit are kind (3), owner domain (5),
// category (5), context-only (1), then flags (18). Owners index the owners table.
// Layer 0 represents structural shapes. Tag 2 in the high nibble of shape_id
// marks projection-only shapes. Expanded via boxes share the source shape ID.
// Kinds: rectangle 0, line 1, point 2, polygon 3, expanded via box 4. Line and
// polygon aux encodes the first point in the low 32 bits and count in the high 32.
struct alignas(8) RenderShapePod
{
  uint64_t shape_id;
  RectPod bbox;
  uint32_t owner_index;
  uint32_t packed_meta;
  uint64_t payload_or_aux;
};
struct alignas(8) OverviewHeader
{
  PodTable records;
  int64_t base_tile_size;
  uint64_t reserved;
};

// Kinds: tile totals 0, per-layer tile 1, large shape 2. Layer stores the Tech entity value.
struct alignas(8) OverviewTilePod
{
  int64_t x;
  int64_t y;
  uint64_t layer;
  uint64_t shape_id;
  RectPod bounds;
  RectPod occupied;
  uint64_t covered_area;
  uint64_t occupancy[4];
  uint32_t shape_count;
  uint8_t lod;
  uint8_t kind;
  uint8_t shape_kind;
  uint8_t reserved;
};
struct alignas(8) DrcHeader
{
  PodTable violations;
  PodTable net_indices;
};
struct alignas(8) DrcViolationPod
{
  RectPod bbox;
  uint32_t type_sym;
  uint32_t layer_sym;
  uint32_t net_first;
  uint32_t net_count;
  int32_t required_size;
  uint32_t flags;
};

// ClockTree v1 payload order: metadata, clock records, roots (u32), padding
// to 8 bytes, nodes, edges, timing records, then the string arena.
struct alignas(8) ClockTreeMetaRecord
{
  uint32_t schema_version;
  uint16_t stage;
  uint16_t status;
  uint16_t analysis_source;
  uint16_t flags;
  uint32_t dbu_per_micron;
  uint64_t node_count;
  uint64_t edge_count;
  uint64_t timing_count;
  uint64_t string_size;
  double temperature_c;
  uint32_t clock_count;
  uint32_t root_count;
  uint32_t rc_corner_offset;
  uint32_t rc_corner_size;
  uint32_t liberty_corner_offset;
  uint32_t liberty_corner_size;
  uint32_t diagnostics_offset;
  uint32_t diagnostics_size;
  uint64_t producer_fingerprint;
};
struct alignas(8) ClockRecord
{
  uint32_t clock_id;
  uint32_t master_clock_id;
  uint32_t root_node_first;
  uint32_t root_node_count;
  uint32_t node_first;
  uint32_t node_count;
  uint32_t edge_first;
  uint32_t edge_count;
  uint32_t sink_count;
  uint8_t flags;
  uint8_t source_edge;
  uint16_t reserved0;
  uint32_t name_offset;
  uint32_t name_size;
  uint32_t diagnostics_offset;
  uint32_t diagnostics_size;
  uint64_t reserved1;
};
struct alignas(4) ClockNodeRecord
{
  uint32_t node_id;
  uint32_t clock_id;
  uint8_t kind;
  uint8_t flags;
  uint16_t reserved0;
  uint32_t owner_index;
  uint32_t instance_offset;
  uint32_t instance_size;
  uint32_t pin_offset;
  uint32_t pin_size;
  uint32_t master_offset;
  uint32_t master_size;
  int32_t x;
  int32_t y;
  uint32_t reserved1;
  uint32_t reserved2;
};
struct alignas(8) ClockEdgeRecord
{
  uint32_t edge_id;
  uint32_t from_node;
  uint32_t to_node;
  uint8_t kind;
  uint8_t polarity;
  uint16_t flags;
  uint32_t net_offset;
  uint32_t net_size;
  uint32_t cell_offset;
  uint32_t cell_size;
  uint64_t object_ref;
};
struct alignas(8) ClockTimingRecord
{
  uint32_t node_id;
  uint16_t flags;
  uint8_t source_edge;
  uint8_t local_edge;
  uint32_t predecessor_node;
  uint32_t reserved0;
  double arrival_ns;
  double slew_ns;
  uint32_t scenario_offset;
  uint32_t scenario_size;
  uint32_t reserved1;
  uint32_t reserved2;
};

#define ECCDB_V3_POD(Type, Size, Alignment) \
  static_assert(sizeof(Type) == Size && alignof(Type) == Alignment && alignof(Type) <= 8 \
                && std::is_trivially_copyable_v<Type> && std::is_standard_layout_v<Type>)

ECCDB_V3_POD(BinaryV3FileHeader, 64, 8);
static_assert(offsetof(BinaryV3FileHeader, magic) == 0 && offsetof(BinaryV3FileHeader, format_major) == 8);
static_assert(offsetof(BinaryV3FileHeader, format_minor) == 10 && offsetof(BinaryV3FileHeader, domain_kind) == 12);
static_assert(offsetof(BinaryV3FileHeader, flags) == 14 && offsetof(BinaryV3FileHeader, self_hash_lo) == 16);
static_assert(offsetof(BinaryV3FileHeader, self_hash_hi) == 24 && offsetof(BinaryV3FileHeader, dep_tech_hash) == 32);
static_assert(offsetof(BinaryV3FileHeader, dep_lib_hash) == 40 && offsetof(BinaryV3FileHeader, toc_offset) == 48);
static_assert(offsetof(BinaryV3FileHeader, chunk_count) == 56 && offsetof(BinaryV3FileHeader, header_crc32) == 60);

ECCDB_V3_POD(BinaryV3ChunkEntry, 40, 8);
static_assert(offsetof(BinaryV3ChunkEntry, chunk_type) == 0 && offsetof(BinaryV3ChunkEntry, schema_major) == 4);
static_assert(offsetof(BinaryV3ChunkEntry, schema_minor) == 6 && offsetof(BinaryV3ChunkEntry, codec) == 8);
static_assert(offsetof(BinaryV3ChunkEntry, flags) == 9 && offsetof(BinaryV3ChunkEntry, record_stride) == 10);
static_assert(offsetof(BinaryV3ChunkEntry, crc32) == 12 && offsetof(BinaryV3ChunkEntry, file_offset) == 16);
static_assert(offsetof(BinaryV3ChunkEntry, stored_bytes) == 24 && offsetof(BinaryV3ChunkEntry, raw_bytes) == 32);

ECCDB_V3_POD(RectPod, 16, 4);
static_assert(offsetof(RectPod, xl) == 0 && offsetof(RectPod, yl) == 4);
static_assert(offsetof(RectPod, xh) == 8 && offsetof(RectPod, yh) == 12);

ECCDB_V3_POD(PointPod, 8, 4);
static_assert(offsetof(PointPod, x) == 0 && offsetof(PointPod, y) == 4);

ECCDB_V3_POD(ByteRange, 16, 8);
static_assert(offsetof(ByteRange, offset) == 0 && offsetof(ByteRange, size) == 8);

ECCDB_V3_POD(PodTable, 16, 8);
static_assert(offsetof(PodTable, offset) == 0 && offsetof(PodTable, count) == 8);
static_assert(offsetof(PodTable, stride) == 12);

ECCDB_V3_POD(SymbolRange, 16, 8);
static_assert(offsetof(SymbolRange, offset) == 0 && offsetof(SymbolRange, length) == 8);
static_assert(offsetof(SymbolRange, reserved) == 12);

ECCDB_V3_POD(SymbolTableHeader, 40, 8);
static_assert(offsetof(SymbolTableHeader, ranges) == 0 && offsetof(SymbolTableHeader, arena) == 16);
static_assert(offsetof(SymbolTableHeader, design_symbol_count) == 32 && offsetof(SymbolTableHeader, reserved) == 36);

ECCDB_V3_POD(TechLayerPod, 48, 8);
static_assert(offsetof(TechLayerPod, id) == 0 && offsetof(TechLayerPod, name_sym) == 4);
static_assert(offsetof(TechLayerPod, order) == 8 && offsetof(TechLayerPod, type) == 12);
static_assert(offsetof(TechLayerPod, dir) == 13 && offsetof(TechLayerPod, flags) == 14);
static_assert(offsetof(TechLayerPod, width) == 16 && offsetof(TechLayerPod, pitch_x) == 20);
static_assert(offsetof(TechLayerPod, pitch_y) == 24 && offsetof(TechLayerPod, offset_x) == 28);
static_assert(offsetof(TechLayerPod, offset_y) == 32 && offsetof(TechLayerPod, min_spacing) == 36);
static_assert(offsetof(TechLayerPod, lef58_count) == 40 && offsetof(TechLayerPod, reserved) == 44);

ECCDB_V3_POD(TechViaPod, 24, 8);
static_assert(offsetof(TechViaPod, id) == 0 && offsetof(TechViaPod, name_sym) == 4);
static_assert(offsetof(TechViaPod, rect_first) == 8 && offsetof(TechViaPod, rect_count) == 12);
static_assert(offsetof(TechViaPod, flags) == 16 && offsetof(TechViaPod, reserved) == 20);

ECCDB_V3_POD(LayerRectPod, 24, 8);
static_assert(offsetof(LayerRectPod, bbox) == 0 && offsetof(LayerRectPod, layer_id) == 16);
static_assert(offsetof(LayerRectPod, flags) == 20);

ECCDB_V3_POD(LayerPolygonPod, 16, 8);
static_assert(offsetof(LayerPolygonPod, layer_id) == 0 && offsetof(LayerPolygonPod, first) == 4);
static_assert(offsetof(LayerPolygonPod, count) == 8 && offsetof(LayerPolygonPod, flags) == 12);

ECCDB_V3_POD(TechViasHeader, 32, 8);
static_assert(offsetof(TechViasHeader, vias) == 0 && offsetof(TechViasHeader, rectangles) == 16);

ECCDB_V3_POD(SitePod, 24, 8);
static_assert(offsetof(SitePod, id) == 0 && offsetof(SitePod, name_sym) == 8);
static_assert(offsetof(SitePod, width) == 12 && offsetof(SitePod, height) == 16);
static_assert(offsetof(SitePod, site_class) == 20 && offsetof(SitePod, symmetry) == 21);
static_assert(offsetof(SitePod, flags) == 22);

ECCDB_V3_POD(CellMasterPod, 64, 8);
static_assert(offsetof(CellMasterPod, id) == 0 && offsetof(CellMasterPod, name_sym) == 8);
static_assert(offsetof(CellMasterPod, site_index) == 12 && offsetof(CellMasterPod, bbox) == 16);
static_assert(offsetof(CellMasterPod, term_first) == 32 && offsetof(CellMasterPod, term_count) == 36);
static_assert(offsetof(CellMasterPod, obs_first) == 40 && offsetof(CellMasterPod, obs_count) == 44);
static_assert(offsetof(CellMasterPod, flags) == 48 && offsetof(CellMasterPod, polygon_first) == 52);
static_assert(offsetof(CellMasterPod, polygon_count) == 56 && offsetof(CellMasterPod, reserved) == 60);

ECCDB_V3_POD(MasterTermPod, 32, 8);
static_assert(offsetof(MasterTermPod, id) == 0 && offsetof(MasterTermPod, name_sym) == 8);
static_assert(offsetof(MasterTermPod, rect_first) == 12 && offsetof(MasterTermPod, rect_count) == 16);
static_assert(offsetof(MasterTermPod, polygon_first) == 20 && offsetof(MasterTermPod, polygon_count) == 24);
static_assert(offsetof(MasterTermPod, direction) == 28 && offsetof(MasterTermPod, use) == 29);
static_assert(offsetof(MasterTermPod, flags) == 30);

ECCDB_V3_POD(LibMastersHeader, 96, 8);
static_assert(offsetof(LibMastersHeader, masters) == 0 && offsetof(LibMastersHeader, terms) == 16);
static_assert(offsetof(LibMastersHeader, rectangles) == 32 && offsetof(LibMastersHeader, polygons) == 48);
static_assert(offsetof(LibMastersHeader, points) == 64 && offsetof(LibMastersHeader, archive) == 80);

ECCDB_V3_POD(DesignGlobalPod, 208, 8);
static_assert(offsetof(DesignGlobalPod, design_name_sym) == 0 && offsetof(DesignGlobalPod, version_sym) == 4);
static_assert(offsetof(DesignGlobalPod, dbu_per_micron) == 8 && offsetof(DesignGlobalPod, mfg_grid) == 12);
static_assert(offsetof(DesignGlobalPod, die_bbox) == 16 && offsetof(DesignGlobalPod, core_bbox) == 32);
static_assert(offsetof(DesignGlobalPod, category_counts) == 48 && offsetof(DesignGlobalPod, instance_count) == 176);
static_assert(offsetof(DesignGlobalPod, net_count) == 184 && offsetof(DesignGlobalPod, wire_count) == 192);
static_assert(offsetof(DesignGlobalPod, shape_count) == 200);

ECCDB_V3_POD(InstancePod, 48, 8);
static_assert(offsetof(InstancePod, id) == 0 && offsetof(InstancePod, name_sym) == 8);
static_assert(offsetof(InstancePod, master_idx) == 12 && offsetof(InstancePod, x) == 16);
static_assert(offsetof(InstancePod, y) == 20 && offsetof(InstancePod, halo) == 24);
static_assert(offsetof(InstancePod, orient) == 40 && offsetof(InstancePod, status) == 41);
static_assert(offsetof(InstancePod, flags) == 42 && offsetof(InstancePod, reserved) == 44);

ECCDB_V3_POD(InstanceTableHeader, 32, 8);
static_assert(offsetof(InstanceTableHeader, records) == 0 && offsetof(InstanceTableHeader, archive) == 16);

ECCDB_V3_POD(NetPod, 16, 8);
static_assert(offsetof(NetPod, id) == 0 && offsetof(NetPod, name_sym) == 8);
static_assert(offsetof(NetPod, flags) == 12 && offsetof(NetPod, use) == 14);
static_assert(offsetof(NetPod, special) == 15);

ECCDB_V3_POD(BlockTermPod, 24, 8);
static_assert(offsetof(BlockTermPod, id) == 0 && offsetof(BlockTermPod, name_sym) == 8);
static_assert(offsetof(BlockTermPod, net_index) == 12 && offsetof(BlockTermPod, direction) == 16);
static_assert(offsetof(BlockTermPod, use) == 17 && offsetof(BlockTermPod, flags) == 18);
static_assert(offsetof(BlockTermPod, reserved) == 20);

ECCDB_V3_POD(BlockPinPod, 40, 8);
static_assert(offsetof(BlockPinPod, id) == 0 && offsetof(BlockPinPod, term_index) == 8);
static_assert(offsetof(BlockPinPod, orient) == 12 && offsetof(BlockPinPod, status) == 13);
static_assert(offsetof(BlockPinPod, flags) == 14 && offsetof(BlockPinPod, bbox) == 16);
static_assert(offsetof(BlockPinPod, x) == 32 && offsetof(BlockPinPod, y) == 36);

ECCDB_V3_POD(NetPinPod, 32, 8);
static_assert(offsetof(NetPinPod, id) == 0 && offsetof(NetPinPod, instance_index) == 8);
static_assert(offsetof(NetPinPod, terminal_index) == 12 && offsetof(NetPinPod, net_index) == 16);
static_assert(offsetof(NetPinPod, special_net_index) == 20);
static_assert(offsetof(NetPinPod, flags) == 24 && offsetof(NetPinPod, reserved) == 28);

ECCDB_V3_POD(BusPod, 24, 8);
static_assert(offsetof(BusPod, name_sym) == 0 && offsetof(BusPod, left) == 4);
static_assert(offsetof(BusPod, right) == 8 && offsetof(BusPod, bit_first) == 12);
static_assert(offsetof(BusPod, bit_count) == 16 && offsetof(BusPod, module_index) == 20);

ECCDB_V3_POD(NetlistCsrHeader, 144, 8);
static_assert(offsetof(NetlistCsrHeader, nets) == 0 && offsetof(NetlistCsrHeader, block_terms) == 16);
static_assert(offsetof(NetlistCsrHeader, block_pins) == 32 && offsetof(NetlistCsrHeader, pins) == 48);
static_assert(offsetof(NetlistCsrHeader, net_pin_offsets) == 64 && offsetof(NetlistCsrHeader, net_pin_indices) == 80);
static_assert(offsetof(NetlistCsrHeader, buses) == 96 && offsetof(NetlistCsrHeader, bus_bits) == 112);
static_assert(offsetof(NetlistCsrHeader, archive) == 128);

ECCDB_V3_POD(FloorplanObjectPod, 80, 8);
static_assert(offsetof(FloorplanObjectPod, id) == 0 && offsetof(FloorplanObjectPod, name_sym) == 8);
static_assert(offsetof(FloorplanObjectPod, kind) == 12 && offsetof(FloorplanObjectPod, flags) == 14);
static_assert(offsetof(FloorplanObjectPod, bbox) == 16 && offsetof(FloorplanObjectPod, x) == 32);
static_assert(offsetof(FloorplanObjectPod, y) == 36 && offsetof(FloorplanObjectPod, count_x) == 40);
static_assert(offsetof(FloorplanObjectPod, count_y) == 44 && offsetof(FloorplanObjectPod, step_x) == 48);
static_assert(offsetof(FloorplanObjectPod, step_y) == 52 && offsetof(FloorplanObjectPod, first) == 56);
static_assert(offsetof(FloorplanObjectPod, count) == 60 && offsetof(FloorplanObjectPod, polygon_first) == 64);
static_assert(offsetof(FloorplanObjectPod, polygon_count) == 68 && offsetof(FloorplanObjectPod, layer_id) == 72);
static_assert(offsetof(FloorplanObjectPod, aux) == 76);

ECCDB_V3_POD(FloorplanHeader, 96, 8);
static_assert(offsetof(FloorplanHeader, objects) == 0 && offsetof(FloorplanHeader, rectangles) == 16);
static_assert(offsetof(FloorplanHeader, polygons) == 32 && offsetof(FloorplanHeader, points) == 48);
static_assert(offsetof(FloorplanHeader, refs) == 64 && offsetof(FloorplanHeader, archive) == 80);

ECCDB_V3_POD(WirePod, 88, 8);
static_assert(offsetof(WirePod, id) == 0 && offsetof(WirePod, net_index) == 8);
static_assert(offsetof(WirePod, shield_sym) == 12 && offsetof(WirePod, status) == 16);
static_assert(offsetof(WirePod, order_first) == 20 && offsetof(WirePod, order_count) == 24);
static_assert(offsetof(WirePod, segment_first) == 28 && offsetof(WirePod, segment_count) == 32);
static_assert(offsetof(WirePod, via_first) == 36 && offsetof(WirePod, via_count) == 40);
static_assert(offsetof(WirePod, patch_first) == 44 && offsetof(WirePod, patch_count) == 48);
static_assert(offsetof(WirePod, point_first) == 52 && offsetof(WirePod, point_count) == 56);
static_assert(offsetof(WirePod, next_source_path) == 60 && offsetof(WirePod, last_source_path) == 64);
static_assert(offsetof(WirePod, restore_index) == 68 && offsetof(WirePod, cold) == 72);

ECCDB_V3_POD(RouteSegmentPod, 24, 4);
static_assert(offsetof(RouteSegmentPod, layer) == 0 && offsetof(RouteSegmentPod, x0) == 4);
static_assert(offsetof(RouteSegmentPod, y0) == 8 && offsetof(RouteSegmentPod, x1) == 12);
static_assert(offsetof(RouteSegmentPod, y1) == 16 && offsetof(RouteSegmentPod, flags) == 20);
static_assert(offsetof(RouteSegmentPod, cold_index) == 22);

ECCDB_V3_POD(RouteViaPod, 24, 4);
static_assert(offsetof(RouteViaPod, layer) == 0 && offsetof(RouteViaPod, exit_layer) == 4);
static_assert(offsetof(RouteViaPod, x) == 8 && offsetof(RouteViaPod, y) == 12);
static_assert(offsetof(RouteViaPod, via_def_packed) == 16 && offsetof(RouteViaPod, orient) == 20);
static_assert(offsetof(RouteViaPod, flags) == 21 && offsetof(RouteViaPod, cold_index) == 22);

ECCDB_V3_POD(RoutePatchPod, 24, 4);
static_assert(offsetof(RoutePatchPod, layer) == 0 && offsetof(RoutePatchPod, bbox) == 4);
static_assert(offsetof(RoutePatchPod, flags) == 20 && offsetof(RoutePatchPod, cold_index) == 22);

ECCDB_V3_POD(RoutePointPod, 16, 4);
static_assert(offsetof(RoutePointPod, x) == 0 && offsetof(RoutePointPod, y) == 4);
static_assert(offsetof(RoutePointPod, flags) == 8 && offsetof(RoutePointPod, extension) == 12);

ECCDB_V3_POD(CompactRoutingHeader, 112, 8);
static_assert(offsetof(CompactRoutingHeader, wires) == 0 && offsetof(CompactRoutingHeader, order) == 16);
static_assert(offsetof(CompactRoutingHeader, segments) == 32 && offsetof(CompactRoutingHeader, vias) == 48);
static_assert(offsetof(CompactRoutingHeader, patches) == 64 && offsetof(CompactRoutingHeader, points) == 80);
static_assert(offsetof(CompactRoutingHeader, archive) == 96);

ECCDB_V3_POD(GeometryPod, 56, 8);
static_assert(offsetof(GeometryPod, id) == 0 && offsetof(GeometryPod, owner_id) == 8);
static_assert(offsetof(GeometryPod, bbox) == 16 && offsetof(GeometryPod, layer_id) == 32);
static_assert(offsetof(GeometryPod, flags) == 36 && offsetof(GeometryPod, first_point) == 40);
static_assert(offsetof(GeometryPod, point_count) == 44 && offsetof(GeometryPod, kind) == 48);
static_assert(offsetof(GeometryPod, owner_type) == 49 && offsetof(GeometryPod, reserved) == 50);
static_assert(offsetof(GeometryPod, source_path) == 52);

ECCDB_V3_POD(GeometryHeader, 48, 8);
static_assert(offsetof(GeometryHeader, records) == 0 && offsetof(GeometryHeader, points) == 16);
static_assert(offsetof(GeometryHeader, archive) == 32);

ECCDB_V3_POD(RenderLayerHeader, 64, 8);
static_assert(offsetof(RenderLayerHeader, layers) == 0 && offsetof(RenderLayerHeader, shapes) == 16);
static_assert(offsetof(RenderLayerHeader, points) == 32 && offsetof(RenderLayerHeader, owners) == 48);

ECCDB_V3_POD(RenderLayerDirectoryEntry, 160, 8);
static_assert(offsetof(RenderLayerDirectoryEntry, layer_id) == 0 && offsetof(RenderLayerDirectoryEntry, shape_count) == 4);
static_assert(offsetof(RenderLayerDirectoryEntry, record_offset) == 8 && offsetof(RenderLayerDirectoryEntry, layer_bbox) == 16);
static_assert(offsetof(RenderLayerDirectoryEntry, category_counts) == 32);

ECCDB_V3_POD(RenderOwnerPod, 16, 8);
static_assert(offsetof(RenderOwnerPod, entity_id) == 0 && offsetof(RenderOwnerPod, object_index) == 8);
static_assert(offsetof(RenderOwnerPod, type) == 12 && offsetof(RenderOwnerPod, reserved) == 13);

ECCDB_V3_POD(RenderShapePod, 40, 8);
static_assert(offsetof(RenderShapePod, shape_id) == 0 && offsetof(RenderShapePod, bbox) == 8);
static_assert(offsetof(RenderShapePod, owner_index) == 24 && offsetof(RenderShapePod, packed_meta) == 28);
static_assert(offsetof(RenderShapePod, payload_or_aux) == 32);

ECCDB_V3_POD(OverviewHeader, 32, 8);
static_assert(offsetof(OverviewHeader, records) == 0 && offsetof(OverviewHeader, base_tile_size) == 16);
static_assert(offsetof(OverviewHeader, reserved) == 24);

ECCDB_V3_POD(OverviewTilePod, 112, 8);
static_assert(offsetof(OverviewTilePod, x) == 0 && offsetof(OverviewTilePod, y) == 8);
static_assert(offsetof(OverviewTilePod, layer) == 16 && offsetof(OverviewTilePod, shape_id) == 24);
static_assert(offsetof(OverviewTilePod, bounds) == 32 && offsetof(OverviewTilePod, occupied) == 48);
static_assert(offsetof(OverviewTilePod, covered_area) == 64 && offsetof(OverviewTilePod, occupancy) == 72);
static_assert(offsetof(OverviewTilePod, shape_count) == 104 && offsetof(OverviewTilePod, lod) == 108);
static_assert(offsetof(OverviewTilePod, kind) == 109 && offsetof(OverviewTilePod, shape_kind) == 110);
static_assert(offsetof(OverviewTilePod, reserved) == 111);

ECCDB_V3_POD(DrcHeader, 32, 8);
static_assert(offsetof(DrcHeader, violations) == 0 && offsetof(DrcHeader, net_indices) == 16);

ECCDB_V3_POD(DrcViolationPod, 40, 8);
static_assert(offsetof(DrcViolationPod, bbox) == 0 && offsetof(DrcViolationPod, type_sym) == 16);
static_assert(offsetof(DrcViolationPod, layer_sym) == 20 && offsetof(DrcViolationPod, net_first) == 24);
static_assert(offsetof(DrcViolationPod, net_count) == 28 && offsetof(DrcViolationPod, required_size) == 32);
static_assert(offsetof(DrcViolationPod, flags) == 36);

ECCDB_V3_POD(ClockTreeMetaRecord, 96, 8);
static_assert(offsetof(ClockTreeMetaRecord, schema_version) == 0 && offsetof(ClockTreeMetaRecord, stage) == 4);
static_assert(offsetof(ClockTreeMetaRecord, status) == 6 && offsetof(ClockTreeMetaRecord, analysis_source) == 8);
static_assert(offsetof(ClockTreeMetaRecord, flags) == 10 && offsetof(ClockTreeMetaRecord, dbu_per_micron) == 12);
static_assert(offsetof(ClockTreeMetaRecord, node_count) == 16 && offsetof(ClockTreeMetaRecord, edge_count) == 24);
static_assert(offsetof(ClockTreeMetaRecord, timing_count) == 32 && offsetof(ClockTreeMetaRecord, string_size) == 40);
static_assert(offsetof(ClockTreeMetaRecord, temperature_c) == 48 && offsetof(ClockTreeMetaRecord, clock_count) == 56);
static_assert(offsetof(ClockTreeMetaRecord, root_count) == 60 && offsetof(ClockTreeMetaRecord, rc_corner_offset) == 64);
static_assert(offsetof(ClockTreeMetaRecord, rc_corner_size) == 68 && offsetof(ClockTreeMetaRecord, liberty_corner_offset) == 72);
static_assert(offsetof(ClockTreeMetaRecord, liberty_corner_size) == 76 && offsetof(ClockTreeMetaRecord, diagnostics_offset) == 80);
static_assert(offsetof(ClockTreeMetaRecord, diagnostics_size) == 84 && offsetof(ClockTreeMetaRecord, producer_fingerprint) == 88);

ECCDB_V3_POD(ClockRecord, 64, 8);
static_assert(offsetof(ClockRecord, clock_id) == 0 && offsetof(ClockRecord, master_clock_id) == 4);
static_assert(offsetof(ClockRecord, root_node_first) == 8 && offsetof(ClockRecord, root_node_count) == 12);
static_assert(offsetof(ClockRecord, node_first) == 16 && offsetof(ClockRecord, node_count) == 20);
static_assert(offsetof(ClockRecord, edge_first) == 24 && offsetof(ClockRecord, edge_count) == 28);
static_assert(offsetof(ClockRecord, sink_count) == 32 && offsetof(ClockRecord, flags) == 36);
static_assert(offsetof(ClockRecord, source_edge) == 37 && offsetof(ClockRecord, reserved0) == 38);
static_assert(offsetof(ClockRecord, name_offset) == 40 && offsetof(ClockRecord, name_size) == 44);
static_assert(offsetof(ClockRecord, diagnostics_offset) == 48 && offsetof(ClockRecord, diagnostics_size) == 52);
static_assert(offsetof(ClockRecord, reserved1) == 56);

ECCDB_V3_POD(ClockNodeRecord, 56, 4);
static_assert(offsetof(ClockNodeRecord, node_id) == 0 && offsetof(ClockNodeRecord, clock_id) == 4);
static_assert(offsetof(ClockNodeRecord, kind) == 8 && offsetof(ClockNodeRecord, flags) == 9);
static_assert(offsetof(ClockNodeRecord, reserved0) == 10 && offsetof(ClockNodeRecord, owner_index) == 12);
static_assert(offsetof(ClockNodeRecord, instance_offset) == 16 && offsetof(ClockNodeRecord, instance_size) == 20);
static_assert(offsetof(ClockNodeRecord, pin_offset) == 24 && offsetof(ClockNodeRecord, pin_size) == 28);
static_assert(offsetof(ClockNodeRecord, master_offset) == 32 && offsetof(ClockNodeRecord, master_size) == 36);
static_assert(offsetof(ClockNodeRecord, x) == 40 && offsetof(ClockNodeRecord, y) == 44);
static_assert(offsetof(ClockNodeRecord, reserved1) == 48 && offsetof(ClockNodeRecord, reserved2) == 52);

ECCDB_V3_POD(ClockEdgeRecord, 40, 8);
static_assert(offsetof(ClockEdgeRecord, edge_id) == 0 && offsetof(ClockEdgeRecord, from_node) == 4);
static_assert(offsetof(ClockEdgeRecord, to_node) == 8 && offsetof(ClockEdgeRecord, kind) == 12);
static_assert(offsetof(ClockEdgeRecord, polarity) == 13 && offsetof(ClockEdgeRecord, flags) == 14);
static_assert(offsetof(ClockEdgeRecord, net_offset) == 16 && offsetof(ClockEdgeRecord, net_size) == 20);
static_assert(offsetof(ClockEdgeRecord, cell_offset) == 24 && offsetof(ClockEdgeRecord, cell_size) == 28);
static_assert(offsetof(ClockEdgeRecord, object_ref) == 32);

ECCDB_V3_POD(ClockTimingRecord, 48, 8);
static_assert(offsetof(ClockTimingRecord, node_id) == 0 && offsetof(ClockTimingRecord, flags) == 4);
static_assert(offsetof(ClockTimingRecord, source_edge) == 6 && offsetof(ClockTimingRecord, local_edge) == 7);
static_assert(offsetof(ClockTimingRecord, predecessor_node) == 8 && offsetof(ClockTimingRecord, reserved0) == 12);
static_assert(offsetof(ClockTimingRecord, arrival_ns) == 16 && offsetof(ClockTimingRecord, slew_ns) == 24);
static_assert(offsetof(ClockTimingRecord, scenario_offset) == 32 && offsetof(ClockTimingRecord, scenario_size) == 36);
static_assert(offsetof(ClockTimingRecord, reserved1) == 40 && offsetof(ClockTimingRecord, reserved2) == 44);

#undef ECCDB_V3_POD

}  // namespace eccdb::binary_v3
