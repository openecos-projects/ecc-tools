// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#include <pybind11/stl.h>

#include <map>

#include "binary/v3/ChunkData.h"
#include "bindings.h"
#include "geometry/GeometryQueryService.h"
#include "numpy_views.h"

namespace python_interface::sdk {
using namespace eccdb;
using Query = ServiceView<GeometryQueryService>;

void bindPayloadAndModel(py::module_& module, DatabaseClass& db);

namespace {

struct CancelFlag
{
  std::atomic<bool> cancelled{false};
};

struct LayerPrefix
{
  std::vector<uint64_t> handles;
  bool truncated;
  bool cancelled;
};

std::vector<uint64_t> shapeIds(const std::vector<ShapeHandle>& shapes)
{
  std::vector<uint64_t> ids;
  ids.reserve(shapes.size());
  for (const auto shape : shapes)
    ids.push_back(shape.raw);
  return ids;
}

std::vector<uint64_t> sample(Database& db, uint64_t layer, Rect rect, std::size_t max_candidates)
{
  return shapeIds(GeometryQueryService(db.context()).queryLayerSample(layer, rect, max_candidates));
}

LayerPrefix prefix(Database& db, uint64_t layer, Rect rect, std::size_t budget, const CancelFlag* cancel)
{
  const auto session = db.sessionHandle();
  const auto freeze = session->context().freezeReads();
  py::gil_scoped_release release;
  const auto result = GeometryQueryService(session->context())
                          .queryLayerPrefix(layer, rect, budget, cancel ? SpatialCancel(&cancel->cancelled) : SpatialCancel{});
  return {shapeIds(result.handles), result.truncated, result.cancelled};
}

std::vector<uint64_t> instances(Database& db, Rect rect)
{
  std::vector<uint64_t> result;
  for (const auto id : GeometryQueryService(db.context()).queryInstances(rect))
    result.push_back(id.packed());
  return result;
}

std::optional<GeometryOverviewBatch> archivedOverview(Database& db, uint8_t lod, std::optional<uint64_t> layer, Rect rect)
{
  db.checkAccess();
  const auto* archived = findChunk(db, v3::BinaryV3ChunkType::kOverviewTilesPod);
  if (!archived)
    return std::nullopt;
  const v3::detail::ChunkView view(archived->bytes);
  const auto header = view.at<v3::OverviewHeader>();
  if (header.base_tile_size <= 0)
    throw std::runtime_error("invalid Binary v3 overview tile size");
  std::map<std::pair<int64_t, int64_t>, GeometryOverviewTileRecord> tiles;
  bool level_available = false;
  for (const auto& row : view.table<v3::OverviewTilePod>(header.records)) {
    using Kind = DesignGeometryOverview::RecordKind;
    const auto kind = static_cast<Kind>(row.kind);
    if (row.lod != lod || kind == Kind::kLargeShape)
      continue;
    level_available = true;
    const auto bounds = v3::detail::rect(row.bounds);
    if (!bounds.intersects(rect) || (layer && (kind != Kind::kLayer || row.layer != *layer)))
      continue;
    auto& tile = tiles[{row.x, row.y}];
    const auto occupied = v3::detail::rect(row.occupied);
    std::array<uint64_t, 4> occupancy;
    std::ranges::copy(row.occupancy, occupancy.begin());
    if (kind == Kind::kLayer)
      tile.layers.push_back({row.layer, row.shape_count, occupied, occupancy});
    if (kind == Kind::kAggregate || layer) {
      tile.level = lod;
      tile.tile_x = row.x;
      tile.tile_y = row.y;
      tile.bounds = bounds;
      tile.occupied = occupied;
      tile.shape_count = row.shape_count;
      tile.covered_area = row.covered_area;
      tile.occupancy = occupancy;
    }
  }
  if (!level_available)
    return std::nullopt;
  GeometryOverviewBatch batch{.level = lod, .base_tile_size = header.base_tile_size};
  batch.tiles.reserve(tiles.size());
  for (auto& [key, tile] : tiles)
    batch.tiles.push_back(std::move(tile));
  return batch;
}

GeometryOverviewBatch overview(Database& db, uint8_t lod, std::optional<uint64_t> layer, Rect rect)
{
  rect = rect.normalized();
  if (auto archived = archivedOverview(db, lod, layer, rect))
    return std::move(*archived);
  auto batch = GeometryQueryService(db.context()).queryOverview(rect, lod);
  if (!layer)
    return batch;
  auto kept = batch.tiles.begin();
  for (auto tile = batch.tiles.begin(); tile != batch.tiles.end(); ++tile) {
    const auto match = std::ranges::find(tile->layers, *layer, &GeometryOverviewLayerRecord::layer);
    if (match == tile->layers.end())
      continue;
    tile->shape_count = match->shape_count;
    tile->occupied = match->bounds;
    tile->occupancy = match->occupancy;
    tile->covered_area = 0;
    tile->layers = {*match};
    if (kept != tile)
      *kept = std::move(*tile);
    ++kept;
  }
  batch.tiles.erase(kept, batch.tiles.end());
  return batch;
}

struct EditView
{
  std::shared_ptr<Database> database;
};

}  // namespace

void bindGeometryView(py::module_& module, DatabaseClass& db)
{
  using namespace py::literals;
  py::class_<eccdb::GeometryShapeRecord>(module, "ShapeRecord")
      .def_readonly("id", &eccdb::GeometryShapeRecord::id)
      .def_readonly("kind", &eccdb::GeometryShapeRecord::kind)
      .def_readonly("owner_domain", &eccdb::GeometryShapeRecord::owner_domain)
      .def_readonly("owner", &eccdb::GeometryShapeRecord::owner)
      .def_readonly("net", &eccdb::GeometryShapeRecord::net)
      .def_readonly("wire", &eccdb::GeometryShapeRecord::wire)
      .def_readonly("layer", &eccdb::GeometryShapeRecord::layer)
      .def_readonly("ll_x", &eccdb::GeometryShapeRecord::ll_x)
      .def_readonly("ll_y", &eccdb::GeometryShapeRecord::ll_y)
      .def_readonly("ur_x", &eccdb::GeometryShapeRecord::ur_x)
      .def_readonly("ur_y", &eccdb::GeometryShapeRecord::ur_y)
      .def_readonly("flags", &eccdb::GeometryShapeRecord::flags)
      .def_readonly("source_path", &eccdb::GeometryShapeRecord::source_path);

  py::class_<eccdb::GeometryShapeBatch>(module, "ShapeBatch")
      .def_readonly("records", &eccdb::GeometryShapeBatch::records)
      .def_readonly("geometry_epoch", &eccdb::GeometryShapeBatch::geometry_epoch)
      // One contiguous numeric view is convenient for a renderer and avoids
      // constructing one Python object per shape.  The array is a snapshot;
      // the EccDB registry remains the source of truth. Columns are
      // id,kind,owner_domain,owner,layer,net,wire,ll_x,ll_y,ur_x,ur_y,flags,source_path.
      .def("as_array", [](const eccdb::GeometryShapeBatch& batch) {
        constexpr py::ssize_t kColumns = 13;
        py::array_t<int64_t> result({static_cast<py::ssize_t>(batch.records.size()), kColumns});
        auto view = result.mutable_unchecked<2>();
        for (py::ssize_t row = 0; row < view.shape(0); ++row) {
          const auto& value = batch.records[static_cast<std::size_t>(row)];
          view(row, 0) = static_cast<int64_t>(value.id);
          view(row, 1) = value.kind;
          view(row, 2) = value.owner_domain;
          view(row, 3) = static_cast<int64_t>(value.owner);
          view(row, 4) = static_cast<int64_t>(value.layer);
          view(row, 5) = static_cast<int64_t>(value.net);
          view(row, 6) = static_cast<int64_t>(value.wire);
          view(row, 7) = value.ll_x;
          view(row, 8) = value.ll_y;
          view(row, 9) = value.ur_x;
          view(row, 10) = value.ur_y;
          view(row, 11) = value.flags;
          view(row, 12) = value.source_path;
        }
        return result;
      });

  py::class_<eccdb::GeometryQueryFilter>(module, "GeometryQueryFilter")
      .def(py::init<>())
      .def_readwrite("layer", &eccdb::GeometryQueryFilter::layer)
      .def_readwrite("layers", &eccdb::GeometryQueryFilter::layers)
      .def_readwrite("kind_owner_masks", &eccdb::GeometryQueryFilter::kind_owner_masks)
      .def_readwrite("kind_mask", &eccdb::GeometryQueryFilter::kind_mask)
      .def_property(
          "owner_domain", [](const eccdb::GeometryQueryFilter& filter) { return static_cast<uint8_t>(filter.owner_domain); },
          [](eccdb::GeometryQueryFilter& filter, uint8_t value) { filter.owner_domain = static_cast<eccdb::GeometryOwnerDomain>(value); })
      .def_readwrite("owner", &eccdb::GeometryQueryFilter::owner)
      .def_readwrite("net", &eccdb::GeometryQueryFilter::net)
      .def_readwrite("wire", &eccdb::GeometryQueryFilter::wire)
      .def_readwrite("include_local_vias", &eccdb::GeometryQueryFilter::include_local_vias);

  py::class_<eccdb::GeometryShapeRef>(module, "ShapeRef")
      .def_readonly("id", &eccdb::GeometryShapeRef::id)
      .def_readonly("kind", &eccdb::GeometryShapeRef::kind)
      .def_readonly("owner_domain", &eccdb::GeometryShapeRef::owner_domain)
      .def_readonly("owner", &eccdb::GeometryShapeRef::owner)
      .def_readonly("net", &eccdb::GeometryShapeRef::net)
      .def_readonly("wire", &eccdb::GeometryShapeRef::wire)
      .def_readonly("layer", &eccdb::GeometryShapeRef::layer)
      .def_readonly("bounds", &eccdb::GeometryShapeRef::bounds)
      .def_readonly("flags", &eccdb::GeometryShapeRef::flags)
      .def_readonly("source_path", &eccdb::GeometryShapeRef::source_path);

  py::class_<eccdb::GeometryShapeRefBatch>(module, "ShapeRefBatch")
      .def_readonly("records", &eccdb::GeometryShapeRefBatch::records)
      .def_readonly("geometry_epoch", &eccdb::GeometryShapeRefBatch::geometry_epoch);

  py::class_<eccdb::GeometryOverviewLayerRecord>(module, "OverviewLayerRecord")
      .def_readonly("layer", &eccdb::GeometryOverviewLayerRecord::layer)
      .def_readonly("shape_count", &eccdb::GeometryOverviewLayerRecord::shape_count)
      .def_readonly("bounds", &eccdb::GeometryOverviewLayerRecord::bounds)
      .def_readonly("occupancy", &eccdb::GeometryOverviewLayerRecord::occupancy)
      .def("occupied_cell", [](const eccdb::GeometryOverviewLayerRecord& summary, uint32_t column, uint32_t row) {
        if (column >= 16u || row >= 16u)
          return false;
        const auto bit = row * 16u + column;
        return (summary.occupancy[bit / 64u] & (uint64_t{1} << (bit % 64u))) != 0;
      });

  py::class_<eccdb::GeometryOverviewTileRecord>(module, "OverviewTileRecord")
      .def_readonly("level", &eccdb::GeometryOverviewTileRecord::level)
      .def_readonly("tile_x", &eccdb::GeometryOverviewTileRecord::tile_x)
      .def_readonly("tile_y", &eccdb::GeometryOverviewTileRecord::tile_y)
      .def_readonly("bounds", &eccdb::GeometryOverviewTileRecord::bounds)
      .def_readonly("occupied", &eccdb::GeometryOverviewTileRecord::occupied)
      .def_readonly("shape_count", &eccdb::GeometryOverviewTileRecord::shape_count)
      .def_readonly("covered_area", &eccdb::GeometryOverviewTileRecord::covered_area)
      .def_readonly("occupancy", &eccdb::GeometryOverviewTileRecord::occupancy)
      .def_readonly("layers", &eccdb::GeometryOverviewTileRecord::layers)
      .def_readonly("geometry_epoch", &eccdb::GeometryOverviewTileRecord::geometry_epoch)
      .def("occupied_cell", [](const eccdb::GeometryOverviewTileRecord& tile, uint32_t column, uint32_t row) {
        if (column >= 16u || row >= 16u)
          return false;
        const auto bit = row * 16u + column;
        return (tile.occupancy[bit / 64u] & (uint64_t{1} << (bit % 64u))) != 0;
      });

  py::class_<eccdb::GeometryOverviewBatch>(module, "OverviewBatch")
      .def_readonly("tiles", &eccdb::GeometryOverviewBatch::tiles)
      .def_readonly("level", &eccdb::GeometryOverviewBatch::level)
      .def_readonly("base_tile_size", &eccdb::GeometryOverviewBatch::base_tile_size)
      .def_readonly("geometry_epoch", &eccdb::GeometryOverviewBatch::geometry_epoch)
      // Columns: level, tile_x, tile_y, tile bounds (4), occupied bounds (4),
      // shape count, covered area, occupancy words (4), tile epoch.
      .def("as_array", [](const eccdb::GeometryOverviewBatch& batch) {
        constexpr py::ssize_t kColumns = 18;
        py::array_t<int64_t> result({static_cast<py::ssize_t>(batch.tiles.size()), kColumns});
        auto view = result.mutable_unchecked<2>();
        for (py::ssize_t row = 0; row < view.shape(0); ++row) {
          const auto& tile = batch.tiles[static_cast<std::size_t>(row)];
          view(row, 0) = tile.level;
          view(row, 1) = tile.tile_x;
          view(row, 2) = tile.tile_y;
          view(row, 3) = tile.bounds.ll_x;
          view(row, 4) = tile.bounds.ll_y;
          view(row, 5) = tile.bounds.ur_x;
          view(row, 6) = tile.bounds.ur_y;
          view(row, 7) = tile.occupied.ll_x;
          view(row, 8) = tile.occupied.ll_y;
          view(row, 9) = tile.occupied.ur_x;
          view(row, 10) = tile.occupied.ur_y;
          view(row, 11) = tile.shape_count;
          view(row, 12) = static_cast<int64_t>(tile.covered_area);
          view(row, 13) = static_cast<int64_t>(tile.occupancy[0]);
          view(row, 14) = static_cast<int64_t>(tile.occupancy[1]);
          view(row, 15) = static_cast<int64_t>(tile.occupancy[2]);
          view(row, 16) = static_cast<int64_t>(tile.occupancy[3]);
          view(row, 17) = static_cast<int64_t>(tile.geometry_epoch);
        }
        return result;
      });

  py::class_<Query>(module, "GeometryQueryService")
      .def(py::init([](std::shared_ptr<Database> database) { return Query{std::move(database)}; }))
      .def("query", serviceMethod(&eccdb::GeometryQueryService::query))
      .def("query_refs", serviceMethod(&eccdb::GeometryQueryService::queryRefs), py::arg("box"),
           py::arg("filter") = eccdb::GeometryQueryFilter{})
      .def("design_bounds", serviceMethod(&eccdb::GeometryQueryService::designBounds))
      .def("warmup_index", serviceMethod(&eccdb::GeometryQueryService::warmupIndex))
      .def_property_readonly("index_ready", serviceMethod(&eccdb::GeometryQueryService::indexReady))
      .def_property_readonly("indexed_shape_count", serviceMethod(&eccdb::GeometryQueryService::indexedShapeCount))
      .def("query_overview", serviceMethod(&eccdb::GeometryQueryService::queryOverview), py::arg("box"), py::arg("level") = 0)
      // Import only detached tile metadata from a GUI sidecar.  The Python
      // adapter passes tuples to keep this boundary independent of Qt types;
      // no canonical Shape payload crosses the binding.
      .def(
          "seed_overview",
          [](const Query& service, uint64_t epoch, uint8_t level, int64_t base_tile_size, const py::sequence& records) {
            auto read_rect = [](py::handle value) {
              const auto rectangle = py::reinterpret_borrow<py::sequence>(value);
              if (py::len(rectangle) < 4)
                throw py::value_error("overview rectangle needs four coordinates");
              const auto coordinate = [&](py::ssize_t index) { return static_cast<int32_t>(py::cast<int64_t>(rectangle[index])); };
              return eccdb::Rect{coordinate(0), coordinate(1), coordinate(2), coordinate(3)};
            };
            auto read_occupancy = [](py::handle value) {
              std::array<uint64_t, 4> occupancy{};
              const auto words = py::reinterpret_borrow<py::sequence>(value);
              const auto count = std::min<py::ssize_t>(4, py::len(words));
              for (py::ssize_t index = 0; index < count; ++index)
                occupancy[static_cast<std::size_t>(index)] = py::cast<uint64_t>(words[index]);
              return occupancy;
            };
            eccdb::GeometryOverviewBatch batch;
            batch.geometry_epoch = epoch;
            batch.level = level;
            batch.base_tile_size = base_tile_size;
            batch.tiles.reserve(static_cast<std::size_t>(py::len(records)));
            for (const auto item : records) {
              const auto record = py::reinterpret_borrow<py::sequence>(item);
              if (py::len(record) < 10)
                throw py::value_error("overview tile record is incomplete");
              eccdb::GeometryOverviewTileRecord tile;
              tile.level = py::cast<uint8_t>(record[0]);
              tile.tile_x = py::cast<int64_t>(record[1]);
              tile.tile_y = py::cast<int64_t>(record[2]);
              tile.bounds = read_rect(record[3]);
              tile.occupied = read_rect(record[4]);
              tile.shape_count = py::cast<uint32_t>(record[5]);
              tile.covered_area = py::cast<uint64_t>(record[6]);
              tile.occupancy = read_occupancy(record[7]);
              tile.geometry_epoch = py::cast<uint64_t>(record[9]);
              const auto layers = py::reinterpret_borrow<py::sequence>(record[8]);
              tile.layers.reserve(static_cast<std::size_t>(py::len(layers)));
              for (const auto layer_item : layers) {
                const auto layer_record = py::reinterpret_borrow<py::sequence>(layer_item);
                if (py::len(layer_record) < 4)
                  throw py::value_error("overview layer record is incomplete");
                tile.layers.push_back(eccdb::GeometryOverviewLayerRecord{
                    .layer = py::cast<uint64_t>(layer_record[0]),
                    .shape_count = py::cast<uint32_t>(layer_record[1]),
                    .bounds = read_rect(layer_record[2]),
                    .occupancy = read_occupancy(layer_record[3]),
                });
              }
              batch.tiles.push_back(std::move(tile));
            }
            return service.native().seedOverview(batch);
          },
          py::arg("epoch"), py::arg("level"), py::arg("base_tile_size"), py::arg("tiles"))
      .def("hit_test", serviceMethod(&eccdb::GeometryQueryService::hitTest), py::arg("point"), py::arg("tolerance") = 0,
           py::arg("filter") = eccdb::GeometryQueryFilter{})
      .def(
          "query_shape_ids_array",
          [](const Query& service, eccdb::Rect box, const eccdb::GeometryQueryFilter& filter) {
            return readonlyArray(service.native().queryShapeIds(box, filter));
          },
          py::arg("box"), py::arg("filter") = eccdb::GeometryQueryFilter{})
      .def("intersect_shapes", serviceMethod(&eccdb::GeometryQueryService::intersectShapes), py::arg("box"),
           py::arg("filter") = eccdb::GeometryQueryFilter{})
      // Marquee selection can return hundreds of thousands of stable IDs.
      // The regular STL binding materializes one Python int per ID before the
      // GUI worker can consume it.  Keep the native query identical, but
      // expose a contiguous uint64 array for the high-volume GUI path.
      .def(
          "intersect_shapes_array",
          [](const Query& service, eccdb::Rect box, const eccdb::GeometryQueryFilter& filter) {
            return readonlyArray(service.native().intersectShapes(box, filter));
          },
          py::arg("box"), py::arg("filter") = eccdb::GeometryQueryFilter{})
      .def("contains", serviceMethod(&eccdb::GeometryQueryService::contains))
      .def_property_readonly("geometry_epoch", serviceMethod(&eccdb::GeometryQueryService::geometryEpoch));

  py::class_<CancelFlag>(module, "CancelFlag")
      .def(py::init<>())
      .def("cancel", [](CancelFlag& flag) { flag.cancelled.store(true); })
      .def_property_readonly("cancelled", [](const CancelFlag& flag) { return flag.cancelled.load(); });
  py::class_<LayerPrefix>(module, "LayerPrefix")
      .def_readonly("handles", &LayerPrefix::handles)
      .def_readonly("truncated", &LayerPrefix::truncated)
      .def_readonly("cancelled", &LayerPrefix::cancelled);
  py::class_<EditView>(module, "GeometryEditService")
      .def(py::init([](std::shared_ptr<Database> database) { return EditView{std::move(database)}; }))
      .def("move_shape", [](EditView& self, uint64_t id, int32_t dx, int32_t dy) { return self.database->editor().moveShape(id, dx, dy); })
      .def("remove_shape", [](EditView& self, uint64_t id) { return self.database->editor().removeShape(id); })
      .def("restore_shape", [](EditView& self, uint64_t id) { return self.database->editor().restoreShape(id); })
      .def("destroy_shape", [](EditView& self, uint64_t id) { return self.database->editor().destroyShape(id); })
      .def("remove_shapes", [](EditView& self, const std::vector<uint64_t>& ids) { return self.database->editor().removeShapes(ids); })
      .def("restore_shapes", [](EditView& self, const std::vector<uint64_t>& ids) { return self.database->editor().restoreShapes(ids); });
  db.def("geometry_query", [](std::shared_ptr<Database> database) { return Query{std::move(database)}; })
      .def("geometry_edit", [](std::shared_ptr<Database> database) { return EditView{std::move(database)}; })
      .def("query_layer_sample", sample, "layer_id"_a, "rect"_a, "max_candidates"_a)
      .def("query_layer_prefix", prefix, "layer_id"_a, "rect"_a, "budget"_a, "cancel"_a = nullptr)
      .def("query_instances_in_rect", instances, "rect"_a)
      .def("overview_tiles", overview, "lod"_a, "layer_id"_a, "rect"_a);
  module.attr("GeometryView") = module.attr("GeometryQueryService");
  bindPayloadAndModel(module, db);
}

}  // namespace python_interface::sdk
