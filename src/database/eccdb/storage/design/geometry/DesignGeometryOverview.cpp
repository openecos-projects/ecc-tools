// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "design/geometry/DesignGeometryOverview.h"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <tuple>
#include <type_traits>

#include "design/DesignStore.h"

namespace eccdb {

DesignGeometryOverview::DesignGeometryOverview(const DesignStore& design, int64_t base_tile_size) noexcept
    : _design(design), _base_tile_size(base_tile_size > 0 ? base_tile_size : 4096)
{
}

void DesignGeometryOverview::setBaseTileSize(int64_t value)
{
  if (value <= 0) throw std::invalid_argument("geometry overview tile size must be positive");
  std::lock_guard lock(_mutex);
  if (_base_tile_size != value) {
    _base_tile_size = value;
    clearCache();
  }
}

int64_t DesignGeometryOverview::baseTileSize() const noexcept
{
  std::lock_guard lock(_mutex);
  return _base_tile_size;
}

void DesignGeometryOverview::invalidate() noexcept
{
  std::lock_guard lock(_mutex);
  clearCache();
}

void DesignGeometryOverview::clearCache() const noexcept
{
  _tiles.clear();
  _lru.clear();
  _layer_tiles.clear();
  _large_shapes.clear();
  _cached_epoch = 0;
}

std::size_t DesignGeometryOverview::TileKeyHash::operator()(TileKey key) const noexcept
{
  // SplitMix-style mixing keeps adjacent world tiles from clustering in the
  // unordered map while remaining cheap in the renderer's hot path.
  uint64_t value = static_cast<uint64_t>(key.x);
  value ^= static_cast<uint64_t>(key.y) + 0x9e3779b97f4a7c15ULL + (value << 6u) + (value >> 2u);
  value ^= static_cast<uint64_t>(key.level) + 0x517cc1b727220a95ULL + (value << 6u) + (value >> 2u);
  value ^= value >> 30u;
  value *= 0xbf58476d1ce4e5b9ULL;
  value ^= value >> 27u;
  value *= 0x94d049bb133111ebULL;
  value ^= value >> 31u;
  return static_cast<std::size_t>(value);
}

int64_t DesignGeometryOverview::floorDivide(int64_t value, int64_t divisor) noexcept
{
  const auto quotient = value / divisor;
  const auto remainder = value % divisor;
  return remainder < 0 ? quotient - 1 : quotient;
}

int64_t DesignGeometryOverview::tileSize(uint8_t level) const noexcept
{
  std::lock_guard lock(_mutex);
  return tileSizeUnlocked(level);
}

int64_t DesignGeometryOverview::tileSizeUnlocked(uint8_t level) const noexcept
{
  constexpr auto max_value = std::numeric_limits<int64_t>::max();
  auto value = _base_tile_size;
  for (unsigned index = 0; index < level; ++index) {
    if (value > max_value / 2)
      return max_value;
    value *= 2;
  }
  return value;
}

int32_t DesignGeometryOverview::clampCoordinate(int64_t value) noexcept
{
  return static_cast<int32_t>(std::clamp(value, static_cast<int64_t>(std::numeric_limits<int32_t>::min()),
                                         static_cast<int64_t>(std::numeric_limits<int32_t>::max())));
}

Rect DesignGeometryOverview::tileBounds(TileKey key) const noexcept
{
  std::lock_guard lock(_mutex);
  return tileBoundsUnlocked(key);
}

Rect DesignGeometryOverview::tileBoundsUnlocked(TileKey key) const noexcept
{
  const auto size = tileSizeUnlocked(key.level);
  const auto edge = [size](int64_t index) {
    if (index < floorDivide(INT32_MIN, size))
      return INT32_MIN;
    if (index > INT32_MAX / size)
      return INT32_MAX;
    return clampCoordinate(index * size);
  };
  const auto end = [&](int64_t index) { return edge(index == INT64_MAX ? index : index + 1); };
  return {edge(key.x), edge(key.y), end(key.x), end(key.y)};
}

void DesignGeometryOverview::ensureEpoch() const
{
  const auto epoch = _design.geometryStorage().geometryEpoch();
  if (_cached_epoch != epoch) {
    clearCache();
    _cached_epoch = epoch;
  }
}

bool DesignGeometryOverview::isLarge(Rect bounds, uint8_t level) const noexcept
{
  const auto size = tileSizeUnlocked(level);
  // Tile boxes are closed: a shape exactly on an edge can touch both tiles.
  const auto span = [size](int32_t lo, int32_t hi) {
    const auto extra = lo % size == 0 && lo != INT32_MIN;
    return static_cast<uint64_t>(floorDivide(hi, size) - floorDivide(lo, size) + 1 + extra);
  };
  const auto columns = span(bounds.ll_x, bounds.ur_x);
  const auto rows = span(bounds.ll_y, bounds.ur_y);
  return columns > max_tile_refs_per_shape / rows;
}

void DesignGeometryOverview::addLayer(Tile& tile, uint64_t layer, Rect shape_bounds)
{
  for (auto& summary : tile.layers) {
    if (summary.layer == layer) {
      ++summary.shape_count;
      summary.bounds = summary.shape_count == 1 ? shape_bounds : summary.bounds.united(shape_bounds);
      return;
    }
  }
  tile.layers.push_back(LayerSummary{.layer = layer, .shape_count = 1, .bounds = shape_bounds});
}

void DesignGeometryOverview::markOccupancy(std::array<uint64_t, 4>& occupancy, Rect tile_bounds,
                                           Rect shape_bounds, bool thin) noexcept
{
  if (!shape_bounds.isValid() || !tile_bounds.isValid() || !shape_bounds.intersects(tile_bounds)) return;
  const auto clipped = Rect{std::max(shape_bounds.ll_x, tile_bounds.ll_x),
                            std::max(shape_bounds.ll_y, tile_bounds.ll_y),
                            std::min(shape_bounds.ur_x, tile_bounds.ur_x),
                            std::min(shape_bounds.ur_y, tile_bounds.ur_y)};
  const auto width = std::max<int64_t>(1, tile_bounds.width());
  const auto height = std::max<int64_t>(1, tile_bounds.height());
  const auto column = [&](int64_t coordinate) {
    return static_cast<uint32_t>(std::clamp(((coordinate - tile_bounds.ll_x) * 16) / width, int64_t{0}, int64_t{15}));
  };
  const auto row = [&](int64_t coordinate) {
    return static_cast<uint32_t>(std::clamp(((coordinate - tile_bounds.ll_y) * 16) / height, int64_t{0}, int64_t{15}));
  };
  const auto first_column = column(clipped.ll_x);
  const auto last_column = column(clipped.ur_x);
  const auto first_row = row(clipped.ll_y);
  const auto last_row = row(clipped.ur_y);
  // A routed segment is a swept line, not its whole BBox. Keep its overview
  // coverage thin when it spans many cells; otherwise one long wire fills a
  // solid rectangle and quickly destroys the thumbnail's spatial signal.
  if (thin && (last_column - first_column > 2u || last_row - first_row > 2u)) {
    const auto center_column = column((int64_t{clipped.ll_x} + clipped.ur_x) / 2);
    const auto center_row = row((int64_t{clipped.ll_y} + clipped.ur_y) / 2);
    if (last_column - first_column >= last_row - first_row) {
      for (uint32_t x = first_column; x <= last_column; ++x) {
        const auto bit = center_row * 16u + x;
        occupancy[bit / 64u] |= uint64_t{1} << (bit % 64u);
      }
    } else {
      for (uint32_t y = first_row; y <= last_row; ++y) {
        const auto bit = y * 16u + center_column;
        occupancy[bit / 64u] |= uint64_t{1} << (bit % 64u);
      }
    }
    return;
  }
  for (uint32_t y = first_row; y <= last_row; ++y) {
    for (uint32_t x = first_column; x <= last_column; ++x) {
      const auto bit = y * 16u + x;
      occupancy[bit / 64u] |= uint64_t{1} << (bit % 64u);
    }
  }
}

void DesignGeometryOverview::markOccupancy(Tile& tile, Rect shape_bounds, bool thin) noexcept
{
  markOccupancy(tile.occupancy, tile.bounds, shape_bounds, thin);
}

void DesignGeometryOverview::eraseTile(TileKey key) const
{
  const auto entry = _tiles.find(key);
  for (const auto layer : entry->second.layers)
    eraseLayerTile(key, layer);
  _lru.erase(entry->second.lru);
  _tiles.erase(entry);
}

void DesignGeometryOverview::eraseLayerTile(TileKey key, uint64_t layer) const
{
  const auto group = _layer_tiles.find({key.level, layer});
  if (group == _layer_tiles.end())
    return;
  group->second.erase(key);
  if (group->second.empty())
    _layer_tiles.erase(group);
}

void DesignGeometryOverview::cacheTile(Tile tile) const
{
  constexpr std::size_t kTileCapacity = 4096;
  const auto key = tile.key;
  if (_tiles.contains(key))
    eraseTile(key);
  if (_tiles.size() == kTileCapacity)
    eraseTile(_lru.back());
  _lru.push_front(key);
  auto& entry = _tiles[key];
  entry.lru = _lru.begin();
  entry.layers.reserve(tile.layers.size());
  for (const auto& layer : tile.layers) {
    _layer_tiles[{key.level, layer.layer}].emplace(key, layer);
    entry.layers.push_back(layer.layer);
  }
  tile.layers = {};
  entry.tile = std::move(tile);
}

DesignGeometryOverview::Tile DesignGeometryOverview::cachedTile(const CachedTile& entry) const
{
  auto tile = entry.tile;
  tile.layers.reserve(entry.layers.size());
  for (const auto layer : entry.layers)
    tile.layers.push_back(_layer_tiles.at({tile.key.level, layer}).at(tile.key));
  return tile;
}

void DesignGeometryOverview::applyChange(Rect old_bounds, std::optional<Rect> new_bounds, uint64_t previous_epoch,
                                         std::optional<uint64_t> layer) const
{
  std::lock_guard lock(_mutex);
  if (_cached_epoch != previous_epoch) return;
  _cached_epoch = _design.geometryStorage().geometryEpoch();
  for (auto it = _tiles.begin(); it != _tiles.end();) {
    auto& entry = it->second;
    const auto& tile = entry.tile;
    const bool intersects = tile.bounds.intersects(old_bounds) || (new_bounds && tile.bounds.intersects(*new_bounds));
    if (intersects && !layer) {
      eraseTile((it++)->first);
      continue;
    }
    if (intersects) {
      eraseLayerTile(it->first, *layer);
      std::erase(entry.layers, *layer);
      entry.dirty = true;
    }
    entry.tile.geometry_epoch = _cached_epoch;
    ++it;
  }
  std::erase_if(_large_shapes, [&](const auto& group) { return !layer || group.first.second == *layer; });
}

uint64_t DesignGeometryOverview::cachedEpoch() const noexcept
{
  std::lock_guard lock(_mutex);
  return _cached_epoch;
}

std::size_t DesignGeometryOverview::cachedTileCount() const noexcept
{
  std::lock_guard lock(_mutex);
  return std::count_if(_tiles.begin(), _tiles.end(), [](const auto& entry) { return !entry.second.dirty; });
}

bool DesignGeometryOverview::seed(std::span<const Tile> tiles, uint64_t epoch) const
{
  std::lock_guard lock(_mutex);
  return seedTiles(tiles, epoch);
}

bool DesignGeometryOverview::seedTiles(std::span<const Tile> tiles, uint64_t epoch) const
{
  if (epoch == 0 || epoch != _design.geometryStorage().geometryEpoch())
    return false;
  for (const auto& value : tiles) {
    if (value.geometry_epoch != epoch || value.key.level > 63u || value.bounds != tileBoundsUnlocked(value.key)) {
      return false;
    }
  }
  ensureEpoch();
  for (const auto& value : tiles)
    cacheTile(value);
  return true;
}

bool DesignGeometryOverview::seed(std::span<const TilePod> tiles, uint64_t epoch) const
{
  std::vector<Tile> decoded;
  std::unordered_map<TileKey, std::size_t, TileKeyHash> positions;
  std::map<GroupKey, std::vector<LargeShapeSummary>> large;
  for (const auto& row : tiles) {
    if (row.geometry_epoch != epoch || row.key.level > 63u)
      return false;
    if (row.kind == RecordKind::kAggregate) {
      if (!positions.emplace(row.key, decoded.size()).second)
        return false;
      decoded.push_back(Tile{.key = row.key,
                             .bounds = row.bounds,
                             .occupied = row.occupied,
                             .shape_count = row.shape_count,
                             .covered_area = row.covered_area,
                             .occupancy = row.occupancy,
                             .geometry_epoch = row.geometry_epoch});
    }
  }
  for (const auto& row : tiles) {
    if (row.kind == RecordKind::kAggregate)
      continue;
    if (row.kind == RecordKind::kLargeShape) {
      if (!row.shape || !row.occupied.isValid())
        return false;
      large[{row.key.level, row.layer}].push_back({row.shape, row.occupied, row.shape_kind});
      continue;
    }
    if (row.kind != RecordKind::kLayer)
      return false;
    const auto found = positions.find(row.key);
    if (found == positions.end())
      return false;
    auto& tile = decoded[found->second];
    if (tile.bounds != row.bounds || row.shape_count == 0 || !row.occupied.intersects(tile.bounds)
        || std::any_of(tile.layers.begin(), tile.layers.end(), [&](const LayerSummary& summary) { return summary.layer == row.layer; }))
      return false;
    tile.layers.push_back({row.layer, row.shape_count, row.occupied, row.occupancy});
  }
  std::lock_guard lock(_mutex);
  if (!seedTiles(decoded, epoch))
    return false;
  for (auto& [group, values] : large)
    _large_shapes.insert_or_assign(group, std::move(values));
  return true;
}

std::vector<DesignGeometryOverview::TilePod> DesignGeometryOverview::exportTiles() const
{
  static_assert(std::is_trivially_copyable_v<TilePod> && std::is_standard_layout_v<TilePod>);
  std::lock_guard lock(_mutex);
  ensureEpoch();
  std::vector<TilePod> rows;
  rows.reserve(_tiles.size());
  for (const auto& [key, entry] : _tiles) {
    if (entry.dirty)
      continue;
    const auto& tile = entry.tile;
    rows.push_back({.key = key,
                    .bounds = tile.bounds,
                    .occupied = tile.occupied,
                    .covered_area = tile.covered_area,
                    .geometry_epoch = _cached_epoch,
                    .shape_count = tile.shape_count,
                    .occupancy = tile.occupancy});
  }
  for (const auto& [group, tiles] : _layer_tiles) {
    for (const auto& [key, layer] : tiles) {
      const auto& entry = _tiles.at(key);
      if (entry.dirty)
        continue;
      rows.push_back({.key = key,
                      .bounds = entry.tile.bounds,
                      .occupied = layer.bounds,
                      .layer = layer.layer,
                      .geometry_epoch = _cached_epoch,
                      .shape_count = layer.shape_count,
                      .kind = RecordKind::kLayer,
                      .occupancy = layer.occupancy});
    }
  }
  for (const auto& [group, shapes] : _large_shapes) {
    for (const auto& shape : shapes) {
      rows.push_back({.key = {.level = group.first},
                      .occupied = shape.bounds,
                      .layer = group.second,
                      .geometry_epoch = _cached_epoch,
                      .kind = RecordKind::kLargeShape,
                      .shape = shape.id,
                      .shape_kind = shape.kind});
    }
  }
  std::sort(rows.begin(), rows.end(), [](const TilePod& a, const TilePod& b) {
    return std::tuple{a.kind, a.key.level, a.layer, a.key.y, a.key.x, a.shape.packed()}
           < std::tuple{b.kind, b.key.level, b.layer, b.key.y, b.key.x, b.shape.packed()};
  });
  return rows;
}

std::vector<DesignGeometryOverview::LargeShapeSummary> DesignGeometryOverview::largeShapes(uint8_t level, uint64_t layer) const
{
  std::lock_guard lock(_mutex);
  ensureEpoch();
  const auto key = GroupKey{level, layer};
  if (const auto found = _large_shapes.find(key); found != _large_shapes.end())
    return found->second;

  std::vector<LargeShapeSummary> result;
  _design.geometryIndex().forEachLayerRecord(layer, [&](const GeometrySpatialRecord& record) {
    if (record.bounds.isValid() && isLarge(record.bounds, level)) {
      result.push_back({record.id, record.bounds, record.kind});
    }
  });
  std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) { return a.id.packed() < b.id.packed(); });
  return _large_shapes.emplace(key, std::move(result)).first->second;
}

DesignGeometryOverview::Tile DesignGeometryOverview::buildTile(TileKey key) const
{
  Tile result{.key = key, .bounds = tileBoundsUnlocked(key), .geometry_epoch = _cached_epoch};
  // The spatial index already stores the exact BBox used for every entry.
  // Consume those records directly for a summary tile; resolving every typed
  // Shape and recomputing bounds here made a broad zoom rebuild walk hundreds
  // of thousands of EnTT payloads on the GUI's native worker.
  const auto records = _design.geometryIndex().queryRecords(result.bounds);
  const auto& geometry = _design.geometryStorage();
  result.layers.reserve(4);
  bool has_occupied_bounds = false;
  const auto append = [&](uint64_t layer, Rect shape_bounds, bool thin, bool& source_counted) {
    if (!shape_bounds.isValid() || !shape_bounds.intersects(result.bounds) || isLarge(shape_bounds, key.level)) {
      return;
    }
    const auto clipped = Rect{std::max(shape_bounds.ll_x, result.bounds.ll_x),
                              std::max(shape_bounds.ll_y, result.bounds.ll_y),
                              std::min(shape_bounds.ur_x, result.bounds.ur_x),
                              std::min(shape_bounds.ur_y, result.bounds.ur_y)};
    if (!source_counted) {
      ++result.shape_count;
      source_counted = true;
    }
    const auto area = static_cast<uint64_t>(clipped.width()) * static_cast<uint64_t>(clipped.height());
    result.covered_area += std::min(area, UINT64_MAX - result.covered_area);
    result.occupied = has_occupied_bounds ? result.occupied.united(clipped) : clipped;
    has_occupied_bounds = true;
    addLayer(result, layer, clipped);
    markOccupancy(result, clipped, thin);
    // Keep a second, tiny mask per layer. This is still only derived cache
    // metadata, but it prevents a visible layer from inheriting occupancy
    // cells contributed by a different routing layer.
    for (auto& summary : result.layers) {
      if (summary.layer == layer) {
        markOccupancy(summary.occupancy, result.bounds, clipped, thin);
        break;
      }
    }
  };

  for (const auto& record : records) {
    if (!record.bounds.isValid())
      continue;
    const bool via = record.kind == GeometryShapeKind::kVia || record.kind == GeometryShapeKind::kNetVia
                     || record.kind == GeometryShapeKind::kPinVia;
    if (via) {
      const auto envelopes = isLarge(record.bounds, key.level) ? geometry.viaLayerEnvelopes(record.id) : std::map<uint64_t, Rect>{};
      if (!envelopes.empty()
          && std::all_of(envelopes.begin(), envelopes.end(), [&](const auto& layer) { return isLarge(layer.second, key.level); })) {
        continue;
      }
      bool source_counted = false;
      static_cast<void>(geometry.forEachViaLayerBounds(record.id, [&](TechLayerId layer, Rect bounds) {
        const auto envelope = envelopes.find(layer.packed());
        if (envelope != envelopes.end() && isLarge(envelope->second, key.level))
          return;
        append(layer.packed(), bounds, false, source_counted);
      }));
      continue;
    }
    bool source_counted = false;
    const auto thin = record.kind == GeometryShapeKind::kSegment || record.kind == GeometryShapeKind::kPatch;
    append(record.layer, record.bounds, thin, source_counted);
  }
  return result;
}

DesignGeometryOverview::Tile DesignGeometryOverview::tile(TileKey key) const
{
  std::lock_guard lock(_mutex);
  ensureEpoch();
  return getTile(key);
}

DesignGeometryOverview::Tile DesignGeometryOverview::getTile(TileKey key) const
{
  if (const auto found = _tiles.find(key); found != _tiles.end() && !found->second.dirty) {
    _lru.splice(_lru.begin(), _lru, found->second.lru);
    return cachedTile(found->second);
  }
  auto result = buildTile(key);
  cacheTile(result);
  return result;
}

std::optional<DesignGeometryOverview::LayerSummary> DesignGeometryOverview::layerTile(TileKey key, uint64_t layer) const
{
  std::lock_guard lock(_mutex);
  ensureEpoch();
  if (const auto group = _layer_tiles.find({key.level, layer}); group != _layer_tiles.end()) {
    if (const auto found = group->second.find(key); found != group->second.end()) {
      _lru.splice(_lru.begin(), _lru, _tiles.at(key).lru);
      return found->second;
    }
  }
  const auto tile = getTile(key);
  const auto found
      = std::find_if(tile.layers.begin(), tile.layers.end(), [layer](const LayerSummary& summary) { return summary.layer == layer; });
  return found == tile.layers.end() ? std::nullopt : std::optional<LayerSummary>{*found};
}

std::vector<DesignGeometryOverview::Tile> DesignGeometryOverview::tiles(Rect viewport, uint8_t level) const
{
  if (!viewport.isValid()) return {};
  std::lock_guard lock(_mutex);
  ensureEpoch();
  const auto size = tileSizeUnlocked(level);
  const auto first_x = floorDivide(viewport.ll_x, size);
  const auto last_x = floorDivide(viewport.ur_x, size);
  const auto first_y = floorDivide(viewport.ll_y, size);
  const auto last_y = floorDivide(viewport.ur_y, size);
  const auto count_x = static_cast<uint64_t>(last_x - first_x + 1);
  const auto count_y = static_cast<uint64_t>(last_y - first_y + 1);
  if (count_x > 1'000'000ULL / count_y) {
    throw std::invalid_argument("geometry overview viewport contains too many tiles");
  }
  const auto count = count_x * count_y;
  std::vector<Tile> result;
  result.reserve(static_cast<std::size_t>(count));
  for (auto y = first_y; y <= last_y; ++y) {
    for (auto x = first_x; x <= last_x; ++x)
      result.push_back(getTile(TileKey{level, x, y}));
  }
  return result;
}

std::vector<DesignGeometryOverview::ShapeId> DesignGeometryOverview::exactShapes(Rect viewport) const
{
  return _design.geometryIndex().query(viewport);
}

}  // namespace eccdb
