#include "GeometryTilePyramid.h"

#include <algorithm>
#include <limits>
#include <tuple>
#include <unordered_map>

namespace ecc::geometry {
namespace {

int32_t floor_div(int32_t value, int32_t divisor)
{
  int32_t quotient = value / divisor;
  const int32_t remainder = value % divisor;
  if (remainder != 0 && ((remainder < 0) != (divisor < 0))) {
    --quotient;
  }
  return quotient;
}

Rect32 union_rect(Rect32 lhs, Rect32 rhs)
{
  lhs = normalize(lhs);
  rhs = normalize(rhs);
  return Rect32{std::min(lhs.lx, rhs.lx), std::min(lhs.ly, rhs.ly), std::max(lhs.hx, rhs.hx), std::max(lhs.hy, rhs.hy)};
}

bool tile_summary_less(const GeometryTileSummary& a, const GeometryTileSummary& b)
{
  return std::tie(a.lod_level, a.layer_id, a.tile_x, a.tile_y, a.bbox.lx, a.bbox.ly, a.bbox.hx, a.bbox.hy, a.shape_count)
         < std::tie(b.lod_level, b.layer_id, b.tile_x, b.tile_y, b.bbox.lx, b.bbox.ly, b.bbox.hx, b.bbox.hy, b.shape_count);
}

int32_t tile_size_for(const GeometryTilePyramidOptions& options, uint8_t lod_level)
{
  return options.base_tile_size << lod_level;
}

uint64_t tile_span_count_for(const GeometryTilePyramidOptions& options, uint8_t lod_level, Rect32 bbox)
{
  bbox = normalize(bbox);
  const int32_t size = tile_size_for(options, lod_level);
  const int32_t min_x = floor_div(bbox.lx, size);
  const int32_t min_y = floor_div(bbox.ly, size);
  const int32_t max_x = floor_div(bbox.hx, size);
  const int32_t max_y = floor_div(bbox.hy, size);
  const uint64_t x_count = static_cast<uint64_t>(max_x) - static_cast<uint64_t>(min_x) + 1;
  const uint64_t y_count = static_cast<uint64_t>(max_y) - static_cast<uint64_t>(min_y) + 1;
  if (x_count > std::numeric_limits<uint64_t>::max() / y_count) return std::numeric_limits<uint64_t>::max();
  return x_count * y_count;
}

}  // namespace

size_t GeometryTileKeyHash::operator()(const GeometryTileKey& key) const
{
  size_t seed = std::hash<uint8_t>{}(key.lod_level);
  seed ^= std::hash<LayerId>{}(key.layer_id) + 0x9e3779b97f4a7c15ULL + (seed << 6U) + (seed >> 2U);
  seed ^= std::hash<int32_t>{}(key.tile_x) + 0x9e3779b97f4a7c15ULL + (seed << 6U) + (seed >> 2U);
  seed ^= std::hash<int32_t>{}(key.tile_y) + 0x9e3779b97f4a7c15ULL + (seed << 6U) + (seed >> 2U);
  return seed;
}

GeometryTilePyramid::GeometryTilePyramid(GeometryTilePyramidOptions options) : _options(options)
{
  if (_options.base_tile_size <= 0) {
    _options.base_tile_size = 4096;
  }
  if (_options.lod_level_count == 0) {
    _options.lod_level_count = 1;
  }
  if (_options.max_tile_refs_per_shape == 0) {
    _options.max_tile_refs_per_shape = 1;
  }
}

void GeometryTilePyramid::clear()
{
  _summaries.clear();
  _large_shape_summaries.clear();
  _tile_shape_ids.clear();
  _shape_tile_keys.clear();
  _records_by_id.clear();
  _dirty_tiles.clear();
  _dirty_shape_ids.clear();
  _last_dirty_rebuild_candidate_count = 0;
}

void GeometryTilePyramid::rebuild(std::span<const ShapeRecord> records)
{
  clear();

  for (const ShapeRecord& record : records) {
    if (record.id == 0 || record.state != ShapeState::kAlive) {
      continue;
    }

    _records_by_id[record.id] = record;
    for (uint8_t lod = 0; lod < _options.lod_level_count; ++lod) {
      add_record(lod, record);
    }
  }
}

void GeometryTilePyramid::mark_dirty_tiles(LayerId layer_id, Rect32 old_bbox, Rect32 new_bbox)
{
  const bool same_bbox = normalize(old_bbox).lx == normalize(new_bbox).lx && normalize(old_bbox).ly == normalize(new_bbox).ly
                         && normalize(old_bbox).hx == normalize(new_bbox).hx && normalize(old_bbox).hy == normalize(new_bbox).hy;
  for (uint8_t lod = 0; lod < _options.lod_level_count; ++lod) {
    add_dirty_keys(lod, layer_id, old_bbox);
    if (!same_bbox) add_dirty_keys(lod, layer_id, new_bbox);
  }
}

void GeometryTilePyramid::mark_dirty_record_insert(const ShapeRecord& record)
{
  if (record.id == 0 || record.state != ShapeState::kAlive) {
    return;
  }

  _records_by_id[record.id] = record;
  _dirty_shape_ids.insert(record.id);
  mark_dirty_tiles(record.layer_id, record.bbox, record.bbox);
}

void GeometryTilePyramid::mark_dirty_record_update(const ShapeRecord& old_record, const ShapeRecord& new_record)
{
  if (old_record.id == 0) {
    return;
  }

  remove_record_membership(old_record.id);
  if (new_record.state == ShapeState::kAlive) {
    _records_by_id[new_record.id] = new_record;
  } else {
    _records_by_id.erase(old_record.id);
  }
  _dirty_shape_ids.insert(old_record.id);
  mark_dirty_tiles(old_record.layer_id, old_record.bbox, old_record.bbox);
  if (new_record.state == ShapeState::kAlive) {
    mark_dirty_tiles(new_record.layer_id, new_record.bbox, new_record.bbox);
  }
}

void GeometryTilePyramid::mark_dirty_record_delete(const ShapeRecord& old_record)
{
  if (old_record.id == 0) {
    return;
  }

  remove_record_membership(old_record.id);
  _records_by_id.erase(old_record.id);
  _dirty_shape_ids.insert(old_record.id);
  mark_dirty_tiles(old_record.layer_id, old_record.bbox, old_record.bbox);
}

void GeometryTilePyramid::rebuild_dirty_tiles()
{
  if (_dirty_tiles.empty()) {
    _last_dirty_rebuild_candidate_count = 0;
    return;
  }

  const std::unordered_set<GeometryTileKey, GeometryTileKeyHash> dirty_tiles = _dirty_tiles;
  std::unordered_set<ShapeId> candidate_ids = _dirty_shape_ids;
  for (const GeometryTileKey& key : dirty_tiles) {
    const auto iter = _tile_shape_ids.find(key);
    if (iter != _tile_shape_ids.end()) {
      candidate_ids.insert(iter->second.begin(), iter->second.end());
    }
  }
  _last_dirty_rebuild_candidate_count = candidate_ids.size();

  for (const GeometryTileKey& key : dirty_tiles) {
    _summaries.erase(key);
    _tile_shape_ids.erase(key);
  }

  for (ShapeId shape_id : candidate_ids) {
    const auto iter = _records_by_id.find(shape_id);
    if (iter == _records_by_id.end() || iter->second.state != ShapeState::kAlive) {
      continue;
    }
    add_record_for_dirty_tiles(iter->second, dirty_tiles, _dirty_shape_ids.contains(shape_id));
  }

  _dirty_tiles.clear();
  _dirty_shape_ids.clear();
}

void GeometryTilePyramid::rebuild_dirty_tiles(std::span<const ShapeRecord> records)
{
  if (_dirty_tiles.empty()) {
    _last_dirty_rebuild_candidate_count = 0;
    return;
  }

  const std::unordered_set<GeometryTileKey, GeometryTileKeyHash> dirty_tiles = _dirty_tiles;
  for (const GeometryTileKey& key : dirty_tiles) {
    _summaries.erase(key);
    _tile_shape_ids.erase(key);
  }
  _large_shape_summaries.clear();
  _shape_tile_keys.clear();
  _records_by_id.clear();
  _last_dirty_rebuild_candidate_count = records.size();

  for (const ShapeRecord& record : records) {
    if (record.id == 0 || record.state != ShapeState::kAlive) {
      continue;
    }

    _records_by_id[record.id] = record;
    for (uint8_t lod = 0; lod < _options.lod_level_count; ++lod) {
      if (tile_span_count(lod, record.bbox) > _options.max_tile_refs_per_shape) {
        add_large_record_summary(lod, record);
        continue;
      }
      for_each_key(lod, record.layer_id, record.bbox, [&](GeometryTileKey key) {
        if (dirty_tiles.contains(key)) add_record_to_key(key, record);
      });
    }
  }

  _dirty_tiles.clear();
  _dirty_shape_ids.clear();
}

size_t GeometryTilePyramid::dirty_tile_count() const
{
  return _dirty_tiles.size();
}

size_t GeometryTilePyramid::last_dirty_rebuild_candidate_count() const
{
  return _last_dirty_rebuild_candidate_count;
}

std::vector<GeometryTileSummary> GeometryTilePyramid::summaries() const
{
  std::vector<GeometryTileSummary> result;
  result.reserve(_summaries.size() + _large_shape_summaries.size());
  for (const auto& [key, summary] : _summaries) {
    result.push_back(summary);
  }
  for (const auto& [shape_id, summaries] : _large_shape_summaries) {
    (void) shape_id;
    result.insert(result.end(), summaries.begin(), summaries.end());
  }
  std::sort(result.begin(), result.end(), tile_summary_less);
  return result;
}

std::vector<GeometryTileSummary> GeometryTilePyramid::build_summaries_only(std::span<const ShapeRecord> records,
                                                                                   const GeometryTilePyramidOptions& input_options)
{
  GeometryTilePyramidOptions options = input_options;
  if (options.base_tile_size <= 0) options.base_tile_size = 4096;
  if (options.lod_level_count == 0) options.lod_level_count = 1;
  if (options.max_tile_refs_per_shape == 0) options.max_tile_refs_per_shape = 1;
  std::unordered_map<GeometryTileKey, GeometryTileSummary, GeometryTileKeyHash> tiles;
  tiles.reserve(std::min<size_t>(records.size() / 4 + 64, 512 * 1024));
  std::vector<GeometryTileSummary> large;
  for (const ShapeRecord& record : records) {
    if (record.id == 0 || record.state != ShapeState::kAlive) continue;
    const Rect32 bbox = normalize(record.bbox);
    for (uint8_t lod = 0; lod < options.lod_level_count; ++lod) {
      const int32_t size = tile_size_for(options, lod);
      const int32_t min_x = floor_div(bbox.lx, size), max_x = floor_div(bbox.hx, size);
      const int32_t min_y = floor_div(bbox.ly, size), max_y = floor_div(bbox.hy, size);
      if (tile_span_count_for(options, lod, bbox) > options.max_tile_refs_per_shape) {
        large.push_back(GeometryTileSummary{lod, record.layer_id, min_x, min_y, 1, bbox});
        continue;
      }
      for (int32_t x = min_x;; ++x) {
        for (int32_t y = min_y;; ++y) {
          const GeometryTileKey key{lod, record.layer_id, x, y};
          auto [it, inserted] = tiles.try_emplace(key, GeometryTileSummary{lod, record.layer_id, x, y, 0, bbox});
          if (!inserted) it->second.bbox = union_rect(it->second.bbox, bbox);
          ++it->second.shape_count;
          if (y == max_y) break;
        }
        if (x == max_x) break;
      }
    }
  }
  std::vector<GeometryTileSummary> result;
  result.reserve(tiles.size() + large.size());
  for (const auto& [key, summary] : tiles) { (void) key; result.push_back(summary); }
  result.insert(result.end(), large.begin(), large.end());
  std::sort(result.begin(), result.end(), tile_summary_less);
  return result;
}

std::vector<GeometryTileSummary> GeometryTilePyramid::query(uint8_t lod_level, LayerId layer_id, Rect32 viewport) const
{
  std::vector<GeometryTileSummary> result;
  if (lod_level >= _options.lod_level_count) {
    return result;
  }

  viewport = normalize(viewport);
  const int32_t size = tile_size(lod_level);
  const int32_t min_x = floor_div(viewport.lx, size);
  const int32_t min_y = floor_div(viewport.ly, size);
  const int32_t max_x = floor_div(viewport.hx, size);
  const int32_t max_y = floor_div(viewport.hy, size);

  for (int32_t x = min_x; x <= max_x; ++x) {
    for (int32_t y = min_y; y <= max_y; ++y) {
      const auto iter = _summaries.find(GeometryTileKey{lod_level, layer_id, x, y});
      if (iter != _summaries.end()) {
        result.push_back(iter->second);
      }
      if (y == max_y) {
        break;
      }
    }
    if (x == max_x) {
      break;
    }
  }
  for (const auto& [shape_id, summaries] : _large_shape_summaries) {
    (void) shape_id;
    for (const GeometryTileSummary& summary : summaries) {
      if (summary.lod_level == lod_level && summary.layer_id == layer_id && intersects(summary.bbox, viewport)) result.push_back(summary);
    }
  }

  std::sort(result.begin(), result.end(), [](const GeometryTileSummary& lhs, const GeometryTileSummary& rhs) {
    if (lhs.tile_x != rhs.tile_x) {
      return lhs.tile_x < rhs.tile_x;
    }
    return lhs.tile_y < rhs.tile_y;
  });
  return result;
}

GeometryTileKey GeometryTilePyramid::key_for(uint8_t lod_level, LayerId layer_id, Rect32 bbox) const
{
  bbox = normalize(bbox);
  const int32_t size = tile_size(lod_level);
  return GeometryTileKey{lod_level, layer_id, floor_div(bbox.lx, size), floor_div(bbox.ly, size)};
}

void GeometryTilePyramid::for_each_key(uint8_t lod_level, LayerId layer_id, Rect32 bbox,
                                        const std::function<void(GeometryTileKey)>& callback) const
{
  bbox = normalize(bbox);
  const int32_t size = tile_size(lod_level);
  const int32_t min_x = floor_div(bbox.lx, size);
  const int32_t min_y = floor_div(bbox.ly, size);
  const int32_t max_x = floor_div(bbox.hx, size);
  const int32_t max_y = floor_div(bbox.hy, size);
  for (int32_t x = min_x;; ++x) {
    for (int32_t y = min_y;; ++y) {
      callback(GeometryTileKey{lod_level, layer_id, x, y});
      if (y == max_y) break;
    }
    if (x == max_x) break;
  }
}

int32_t GeometryTilePyramid::tile_size(uint8_t lod_level) const
{
  return tile_size_for(_options, lod_level);
}

uint64_t GeometryTilePyramid::tile_span_count(uint8_t lod_level, Rect32 bbox) const
{
  return tile_span_count_for(_options, lod_level, bbox);
}

void GeometryTilePyramid::add_dirty_keys(uint8_t lod_level, LayerId layer_id, Rect32 bbox)
{
  if (tile_span_count(lod_level, bbox) > _options.max_tile_refs_per_shape) {
    _dirty_tiles.insert(key_for(lod_level, layer_id, bbox));
    return;
  }

  for_each_key(lod_level, layer_id, bbox, [&](GeometryTileKey key) { _dirty_tiles.insert(key); });
}

void GeometryTilePyramid::add_record(uint8_t lod_level, const ShapeRecord& record)
{
  if (tile_span_count(lod_level, record.bbox) > _options.max_tile_refs_per_shape) {
    add_large_record_summary(lod_level, record);
    return;
  }

  for_each_key(lod_level, record.layer_id, record.bbox, [&](GeometryTileKey key) { add_record_to_key(key, record); });
}

void GeometryTilePyramid::add_record_for_dirty_tiles(const ShapeRecord& record,
                                                     const std::unordered_set<GeometryTileKey, GeometryTileKeyHash>& dirty_tiles,
                                                     bool rebuild_large_summary)
{
  if (rebuild_large_summary) remove_large_record_summary(record.id);
  for (uint8_t lod = 0; lod < _options.lod_level_count; ++lod) {
    if (tile_span_count(lod, record.bbox) > _options.max_tile_refs_per_shape) {
      if (rebuild_large_summary) add_large_record_summary(lod, record);
      continue;
    }
    for_each_key(lod, record.layer_id, record.bbox, [&](GeometryTileKey key) {
      if (dirty_tiles.contains(key)) add_record_to_key(key, record);
    });
  }
}

void GeometryTilePyramid::add_record_to_key(GeometryTileKey key, const ShapeRecord& record)
{
  auto [iter, inserted] =
      _summaries.emplace(key, GeometryTileSummary{key.lod_level, key.layer_id, key.tile_x, key.tile_y, 0, record.bbox});
  GeometryTileSummary& summary = iter->second;
  if (!inserted) {
    summary.bbox = union_rect(summary.bbox, record.bbox);
  }
  ++summary.shape_count;
  _tile_shape_ids[key].insert(record.id);
  _shape_tile_keys[record.id].push_back(key);
}

void GeometryTilePyramid::add_large_record_summary(uint8_t lod_level, const ShapeRecord& record)
{
  const GeometryTileKey key = key_for(lod_level, record.layer_id, record.bbox);
  _large_shape_summaries[record.id].push_back(
      GeometryTileSummary{key.lod_level, key.layer_id, key.tile_x, key.tile_y, 1, normalize(record.bbox)});
  _tile_shape_ids[key].insert(record.id);
  _shape_tile_keys[record.id].push_back(key);
}

void GeometryTilePyramid::remove_record_membership(ShapeId shape_id)
{
  const auto key_iter = _shape_tile_keys.find(shape_id);
  if (key_iter != _shape_tile_keys.end()) {
    for (const GeometryTileKey& key : key_iter->second) {
      auto tile_iter = _tile_shape_ids.find(key);
      if (tile_iter != _tile_shape_ids.end()) {
        tile_iter->second.erase(shape_id);
        if (tile_iter->second.empty()) {
          _tile_shape_ids.erase(tile_iter);
        }
      }
    }
    _shape_tile_keys.erase(key_iter);
  }
  remove_large_record_summary(shape_id);
}

void GeometryTilePyramid::remove_large_record_summary(ShapeId shape_id)
{
  _large_shape_summaries.erase(shape_id);
}

}  // namespace ecc::geometry
