// SPDX-License-Identifier: MulanPSL-2.0

#include "binary/v3/Projection.h"

#include <algorithm>
#include <numeric>
#include <tuple>
#include <unordered_map>
#include <utility>

#include "design/DesignStore.h"
#include "library/cell_master/model/CellMasterComponents.h"
#include "tech/common/TechLayerTypes.h"

namespace eccdb::binary_v3::detail {
namespace {

using enum BinaryV3ChunkType;
using Owner = GeometryOwnerDomain;
using Category = RenderDrawingCategory;

uint32_t renderLayer(TechLayerId layer) { return layer ? id32(layer) : 0; }

std::span<const Point> polygonPoints(const DesignGeometryShapeView& view)
{
  return std::visit([](const auto& value) -> std::span<const Point> {
    if constexpr (requires { std::span<const Point>{value->points}; }) return value->points;
    return {};
  }, view.payload);
}

uint64_t appendPoints(std::vector<PointPod>& target, std::span<const Point> points, const DesignBlockPin* pin = nullptr)
{
  const auto first = count32(target.size());
  for (auto point : points) {
    if (pin) point = DesignGeometryStorage::placeBlockPinPoint(point, *pin);
    target.push_back({point.x, point.y});
  }
  return first | (uint64_t{count32(points.size())} << 32);
}

Category netCategory(const DesignStore& design, DesignNetId id)
{
  const auto& storage = design.netlistStorage();
  if (!id) return Category::kNetOther;
  const auto& net = storage.net(id);
  if (storage.isSpecialNet(id)) {
    return net.use == DesignSignalUse::kGround ? Category::kPdnGround : Category::kPdnPower;
  }
  if (net.use == DesignSignalUse::kClock) return Category::kNetClock;
  if (net.use == DesignSignalUse::kSignal) return Category::kNetSignal;
  return Category::kNetOther;
}

Category category(const DesignStore& design, GeometryOwner owner)
{
  const auto id = static_cast<DesignEntity>(owner.value);
  switch (owner.domain) {
    case Owner::kDesignWire: return netCategory(design, design.routingStorage().wire(DesignWireId{id}).net);
    case Owner::kDesignNet: return netCategory(design, DesignNetId{id});
    case Owner::kDesignBlockPin: return Category::kIoPins;
    case Owner::kDesignBlockage: return Category::kObstructions;
    case Owner::kDesignFill: return Category::kFill;
    case Owner::kDesignInstance:
    case Owner::kDesignRegion: return Category::kRegions;
    case Owner::kDesignDieArea:
    case Owner::kDesignCoreArea: return Category::kBoundaries;
    case Owner::kDesignTrackAssignment: return Category::kTracks;
    default: return Category::kNetOther;
  }
}

struct RenderProjection
{
  struct LayerBucket
  {
    uint32_t id;
    std::vector<RenderShapePod> records;
  };

  explicit RenderProjection(const DesignIndices& indices) : indices(indices) {}
  const DesignIndices& indices;
  std::unordered_map<uint32_t, std::size_t> layer_indices;
  std::vector<LayerBucket> layers;
  std::vector<PointPod> points;
  std::vector<RenderOwnerPod> owners;
  std::array<DenseIndices, 32> owner_indices;

  uint32_t ownerIndex(uint8_t type, uint64_t entity)
  {
    auto& ids = owner_indices.at(type);
    const auto [it, fresh] = ids.try_emplace(entity, count32(owners.size()));
    if (fresh) {
      const DenseIndices* objects = &indices.floorplan;
      switch (static_cast<Owner>(type)) {
        case Owner::kDesignWire: objects = &indices.wires; break;
        case Owner::kDesignNet: objects = &indices.nets; break;
        case Owner::kDesignInstance: objects = &indices.instances; break;
        case Owner::kDesignBlockPin: objects = &indices.block_pins; break;
        default: break;
      }
      owners.push_back({entity, indexOf(*objects, entity), type, {}});
    }
    return it->second;
  }

  void add(uint32_t layer, uint64_t id, Rect box, uint8_t owner_type, uint64_t owner, Category category,
           uint8_t kind = 0, uint64_t aux = 0, bool context = false, uint32_t flags = 0)
  {
    if (!box.isValid()) return;
    const uint32_t packed = kind | (uint32_t{owner_type} << 3) | (uint32_t{static_cast<uint8_t>(category)} << 8)
                           | (uint32_t{context} << 13) | ((flags & 0x3ffff) << 14);
    const auto [bucket, fresh] = layer_indices.try_emplace(layer, layers.size());
    if (fresh) layers.push_back({layer, {}});
    layers[bucket->second].records.push_back({id, rect(box), ownerIndex(owner_type, owner), packed, aux});
  }
};

auto shapeKey(const RenderShapePod& row)
{
  const auto center = rect(row.bbox).center();
  return std::tuple{morton(center.x, center.y), row.shape_id, row.bbox.xl, row.bbox.yl, row.bbox.xh, row.bbox.yh};
}

}  // namespace

BinaryV3Chunk encodeGeometry(const DesignStore& design, std::span<const char> archive)
{
  const auto& storage = design.geometryStorage();
  const auto shapes = design.geometryRegistry().registry().view<const GeometryShape>();
  std::vector<GeometryPod> rows;
  std::vector<PointPod> points;
  rows.reserve(shapes.size());
  for (const auto entity : shapes) {
    const auto id = ShapeHandle{entity};
    const auto view = storage.shape(id);
    const auto polygon = polygonPoints(view);
    const auto first = count32(points.size());
    appendPoints(points, polygon);
    const auto& meta = view.metadata;
    rows.push_back({id.packed(), meta.owner.value, rect(storage.boundsUncached(id)), renderLayer(storage.effectiveLayer(id)),
                    meta.flags, first, count32(polygon.size()), static_cast<uint8_t>(meta.kind),
                    static_cast<uint8_t>(meta.owner.domain), 0, meta.source_path});
  }
  ChunkBuilder builder(sizeof(GeometryHeader));
  const GeometryHeader header{builder.table(rows), builder.table(points), builder.append(archive)};
  return builder.finish(kDesignGeometryPod, sizeof(GeometryPod), header);
}

BinaryV3Chunk encodeRender(const DesignStore& design, const DesignIndices& indices, DesignGlobalPod& global)
{
  const auto& geometry = design.geometryStorage();
  const auto& registry = design.designRegistry().registry();
  RenderProjection projection(indices);
  const auto emitShape = [&](ShapeHandle id) {
    const auto view = geometry.shape(id);
    const auto& meta = view.metadata;
    if (meta.owner.domain == Owner::kDesignVia) return;  // Unplaced via definition.
    const auto type = static_cast<uint8_t>(meta.owner.domain);
    const bool context = meta.kind == GeometryShapeKind::kGuide || meta.kind == GeometryShapeKind::kTrackAssignment;
    if (meta.kind == GeometryShapeKind::kVia || meta.kind == GeometryShapeKind::kNetVia || meta.kind == GeometryShapeKind::kPinVia) {
      if (geometry.forEachViaLayerBounds(id, [&](TechLayerId layer, Rect bounds) {
        projection.add(renderLayer(layer), id.packed(), bounds, type, meta.owner.value, Category::kVias, 4, 0, context, meta.flags);
      })) return;
    }
    uint8_t kind = 0;
    uint64_t aux = 0;
    if (const auto* route = std::get_if<DesignRouteShape>(&view.payload)) {
      if (const auto* segment = std::get_if<DesignRouteSegment>(&route->geometry)) {
        const Point line[]{segment->begin.position, segment->end.position};
        kind = 1;
        aux = appendPoints(projection.points, line);
      } else if (std::holds_alternative<DesignRoutePoint>(route->geometry)) {
        kind = 2;
      }
    } else if (const auto points = polygonPoints(view); points.size() >= 3) {
      kind = 3;
      const auto* pin = meta.owner.domain == Owner::kDesignBlockPin
          ? registry.try_get<const DesignBlockPin>(static_cast<DesignEntity>(meta.owner.value)) : nullptr;
      aux = appendPoints(projection.points, points, pin);
    }
    projection.add(renderLayer(geometry.effectiveLayer(id)), id.packed(), geometry.boundsUncached(id), type, meta.owner.value,
                   category(design, meta.owner), kind, aux, context, meta.flags);
  };
  for (const auto entity : design.geometryRegistry().registry().view<const GeometryShape>()) emitShape(ShapeHandle{entity});
  const auto& routing = design.routingStorage();
  for (const auto wire : routing.wires()) routing.forEachShapeId(wire, emitShape);

  // Projection-only IDs have tag 2. Canonical registry and wire handles
  // use tags 0 and 1 respectively.
  uint64_t projected_id = uint64_t{2} << 60;
  const auto& library = design.libraryRegistry().registry();
  for (auto [entity, instance] : registry.view<const DesignInstance>().each()) {
    const auto box = placedInstanceBounds(design.libraryRegistry(), instance);
    if (!box) continue;
    const auto& master = library.get<const LibraryCellMaster>(instance.master.entity());
    const auto master_class = static_cast<uint8_t>(master.type);
    const auto drawing = master.core_filler || master.pad_filler ? Category::kInstanceFiller :
        master_class >= static_cast<uint8_t>(LibraryCellMasterType::kBlock)
        && master_class <= static_cast<uint8_t>(LibraryCellMasterType::kBlockSoft) ? Category::kInstanceMacro : Category::kInstanceStdCell;
    const auto owner = id64(DesignInstanceId{entity});
    const auto type = static_cast<uint8_t>(Owner::kDesignInstance);
    projection.add(0, projected_id++, *box, type, owner, drawing);
    if (instance.flags & DesignInstanceFlag::kHasHalo) {
      const auto clip = [](int64_t v) { return static_cast<int32_t>(std::clamp(v, int64_t{INT32_MIN}, int64_t{INT32_MAX})); };
      const auto& halo = instance.halo;
      const Rect bounds{clip(int64_t{box->ll_x} - halo.left), clip(int64_t{box->ll_y} - halo.bottom),
                        clip(int64_t{box->ur_x} + halo.right), clip(int64_t{box->ur_y} + halo.top)};
      projection.add(0, projected_id++, bounds, type, owner, Category::kHalo, 0, 0, true);
    }
  }
  for (const auto id : design.floorplanStorage().rows()) {
    projection.add(0, projected_id++, design.floorplanStorage().rowBounds(id), 15, id64(id), Category::kPlacement);
  }

  std::vector<RenderLayerDirectoryEntry> directory;
  directory.reserve(projection.layers.size());
  std::vector<RenderShapePod> shapes;
  shapes.reserve(std::accumulate(projection.layers.begin(), projection.layers.end(), std::size_t{0},
                                 [](std::size_t count, const auto& bucket) { return count + bucket.records.size(); }));
  std::ranges::sort(projection.layers, {}, &RenderProjection::LayerBucket::id);
  for (auto& bucket : projection.layers) {
    auto records = std::move(bucket.records);
    std::sort(records.begin(), records.end(), [](const auto& a, const auto& b) { return shapeKey(a) < shapeKey(b); });
    RenderLayerDirectoryEntry entry{};
    entry.layer_id = bucket.id;
    entry.shape_count = count32(records.size());
    entry.record_offset = shapes.size() * sizeof(RenderShapePod);
    auto bounds = rect(records.front().bbox);
    for (const auto& row : records) {
      const auto index = (row.packed_meta >> 8) & 31;
      ++entry.category_counts[index];
      if (global.category_counts[index] == UINT32_MAX) throw std::length_error("Binary v3 render count exceeds 32 bits");
      ++global.category_counts[index];
      bounds = bounds.united(rect(row.bbox));
    }
    entry.layer_bbox = rect(bounds);
    shapes.insert(shapes.end(), records.begin(), records.end());
    directory.push_back(entry);
  }
  global.shape_count = shapes.size();
  ChunkBuilder builder(sizeof(RenderLayerHeader));
  const RenderLayerHeader header{builder.table(directory), builder.table(shapes), builder.table(projection.points),
                                 builder.table(projection.owners)};
  return builder.finish(kRenderLayerShapesPod, sizeof(RenderShapePod), header);
}

BinaryV3Chunk encodeOverview(const DesignStore& design, Rect coverage)
{
  using Overview = DesignGeometryOverview;
  const auto& source = design.geometryOverview();
  Overview overview(design, source.baseTileSize());
  const auto epoch = design.geometryStorage().geometryEpoch();
  const auto cached = source.exportTiles();
  if (!cached.empty() && !overview.seed(cached, epoch)) throw std::runtime_error("invalid source overview cache");
  // A complete overview starts at the first level whose tile grid fits
  // in the archive budget. Fit finer levels on smaller layouts.
  if (coverage.hasArea()) {
    uint8_t level = 0;
    for (; level < 60; ++level) {
      const auto size = overview.tileSize(level);
      if ((coverage.width() / size + 2) <= 1024 / (coverage.height() / size + 2)) break;
    }
    const auto layers = design.techRegistry().registry().view<const TechLayerInfo>();
    for (uint8_t i = 0; i < 4; ++i) {
      const auto lod = static_cast<uint8_t>(level + i);
      static_cast<void>(overview.tiles(coverage, lod));
      static_cast<void>(overview.largeShapes(lod, TechLayerId{}.packed()));
      for (const auto entity : layers) static_cast<void>(overview.largeShapes(lod, TechLayerId{entity}.packed()));
    }
  }
  std::vector<OverviewTilePod> rows;
  for (const auto& tile : overview.exportTiles()) {
    OverviewTilePod row{tile.key.x, tile.key.y, tile.layer, tile.shape.packed(), rect(tile.bounds), rect(tile.occupied),
                        tile.covered_area, {}, tile.shape_count, tile.key.level, static_cast<uint8_t>(tile.kind),
                        static_cast<uint8_t>(tile.shape_kind), 0};
    std::copy(tile.occupancy.begin(), tile.occupancy.end(), row.occupancy);
    rows.push_back(row);
  }
  ChunkBuilder builder(sizeof(OverviewHeader));
  const OverviewHeader header{builder.table(rows), overview.baseTileSize(), 0};
  return builder.finish(kOverviewTilesPod, sizeof(OverviewTilePod), header);
}

void restoreOverview(const BinaryV3Chunk& chunk, DesignStore& design)
{
  using Overview = DesignGeometryOverview;
  const ChunkView view(chunk.bytes);
  const auto header = view.at<OverviewHeader>();
  auto& overview = design.geometryOverview();
  overview.setBaseTileSize(header.base_tile_size);
  const auto epoch = design.geometryStorage().geometryEpoch();
  std::vector<Overview::TilePod> rows;
  for (const auto& row : view.table<OverviewTilePod>(header.records)) {
    rows.push_back({.key = {row.lod, row.x, row.y}, .bounds = rect(row.bounds), .occupied = rect(row.occupied),
                    .layer = row.layer, .covered_area = row.covered_area, .geometry_epoch = epoch,
                    .shape_count = row.shape_count, .kind = static_cast<Overview::RecordKind>(row.kind),
                    .shape = ShapeHandle{row.shape_id}, .shape_kind = static_cast<GeometryShapeKind>(row.shape_kind),
                    .occupancy = {row.occupancy[0], row.occupancy[1], row.occupancy[2], row.occupancy[3]}});
  }
  if (!rows.empty() && !overview.seed(rows, epoch)) throw std::runtime_error("invalid Binary v3 overview tiles");
}

}  // namespace eccdb::binary_v3::detail
