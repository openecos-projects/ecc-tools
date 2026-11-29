// SPDX-License-Identifier: MulanPSL-2.0

#include "c_batches.h"

using namespace eccdb::c_api;

namespace {

template <class Abi>
struct Children
{
  std::vector<Abi> records;
  std::vector<Abi*> pointers;

  explicit Children(std::size_t count) : records(count)
  {
    pointers.reserve(count);
    for (auto& record : records)
      pointers.push_back(&record);
  }

  ~Children()
  {
    for (auto& record : records) {
      if (record.release)
        record.release(&record);
    }
  }
};

struct ArrayStorage : Children<ArrowArray>
{
  using Children::Children;
  std::shared_ptr<const void> owner;
  std::array<const void*, 3> buffers{};
};

struct SchemaStorage : Children<ArrowSchema>
{
  using Children::Children;
  std::string format;
};

struct Column
{
  const char* name;
  std::string format;
  const void* values;
  const void* offsets = nullptr;
};

void releaseArray(ArrowArray* array)
{
  delete static_cast<ArrayStorage*>(array->private_data);
  array->private_data = nullptr;
  array->release = nullptr;
}

void releaseSchema(ArrowSchema* schema)
{
  delete static_cast<SchemaStorage*>(schema->private_data);
  schema->private_data = nullptr;
  schema->release = nullptr;
}

void publishArrow(ArrowArray& array, ArrowSchema& schema, int64_t count, const char* name, int64_t buffers,
                  std::unique_ptr<ArrayStorage> data, std::unique_ptr<SchemaStorage> type)
{
  const auto n = static_cast<int64_t>(data->records.size());
  array = {count, 0, 0, buffers, n, data->buffers.data(), data->pointers.data(), nullptr, releaseArray, data.get()};
  schema = {type->format.c_str(), name, nullptr, 0, n, type->pointers.data(), nullptr, releaseSchema, type.get()};
  data.release();
  type.release();
}

void makeArrow(ArrowArray* array, ArrowSchema* schema, std::shared_ptr<const void> owner, uint32_t count, std::span<const Column> columns,
               bool record_batch)
{
  output(array);
  output(schema);
  require(!array->release && !schema->release, "Arrow output already owns data");
  const auto makeColumn = [&](ArrowArray& target, ArrowSchema& target_schema, const Column& column) {
    auto data = std::make_unique<ArrayStorage>(0);
    auto type = std::make_unique<SchemaStorage>(0);
    data->owner = owner;
    data->buffers[1] = column.offsets ? column.offsets : column.values;
    data->buffers[2] = column.offsets ? column.values : nullptr;
    type->format = column.format;
    publishArrow(target, target_schema, count, column.name, column.offsets ? 3 : 2, std::move(data), std::move(type));
  };
  if (!record_batch) {
    makeColumn(*array, *schema, columns.front());
    return;
  }
  auto data = std::make_unique<ArrayStorage>(columns.size());
  auto type = std::make_unique<SchemaStorage>(columns.size());
  type->format = "+s";
  for (std::size_t i = 0; i < columns.size(); ++i) {
    makeColumn(data->records[i], type->records[i], columns[i]);
  }
  publishArrow(*array, *schema, count, nullptr, 1, std::move(data), std::move(type));
}

std::array<Column, 7> placementColumns(const Placement& data)
{
  return {{{"instance_id", "L", data.ids.data()},
           {"x", "i", data.x.data()},
           {"y", "i", data.y.data()},
           {"width", "i", data.width.data()},
           {"height", "i", data.height.data()},
           {"orient", "C", data.orient.data()},
           {"status", "C", data.status.data()}}};
}

template <class Record>
void binaryArrow(ArrowArray* array, ArrowSchema* schema, std::shared_ptr<const void> owner, const std::vector<Record>& rows,
                 const char* label)
{
  const Column column{label, "w:" + std::to_string(sizeof(Record)), rows.data()};
  makeArrow(array, schema, std::move(owner), count32(rows.size()), std::span{&column, 1}, false);
}

}  // namespace

eccdb_status_t eccdb_placement_batch_arrow(const eccdb_placement_batch_t* batch, ArrowArray* array, ArrowSchema* schema)
{
  return guarded([&] {
    require(batch, "batch is null");
    const auto& data = *batch->data;
    const auto columns = placementColumns(data);
    makeArrow(array, schema, batch->data, count32(data.ids.size()), columns, true);
  });
}

eccdb_status_t eccdb_instance_view_batch_arrow(const eccdb_instance_view_batch_t* batch, ArrowArray* array, ArrowSchema* schema)
{
  return guarded([&] {
    require(batch, "batch is null");
    const auto& data = *batch->data;
    const auto placement = placementColumns(data.placement);
    std::vector<Column> columns(placement.begin(), placement.end());
    columns.push_back({"master_id", "L", data.master.data()});
    columns.push_back({"name", "z", data.names.data(), data.offsets.data()});
    makeArrow(array, schema, batch->data, count32(data.placement.ids.size()), columns, true);
  });
}

eccdb_status_t eccdb_geom_payload_batch_arrow(const eccdb_geom_payload_batch_t* batch, uint8_t plane, ArrowArray* array,
                                              ArrowSchema* schema)
{
  return guarded([&] {
    require(batch, "batch is null");
    const auto& data = *batch->data;
    const auto exportRows = [&](const auto& rows, const char* label) { binaryArrow(array, schema, batch->data, rows, label); };
    switch (plane) {
      case ECCDB_GEOM_HEADERS:
        exportRows(data.headers, "headers");
        break;
      case ECCDB_GEOM_SEGMENTS:
        exportRows(data.segments, "segments");
        break;
      case ECCDB_GEOM_RECTANGLES:
        exportRows(data.rectangles, "rectangles");
        break;
      case ECCDB_GEOM_POLYGONS:
        exportRows(data.polygons, "polygons");
        break;
      case ECCDB_GEOM_POLYGON_POINTS:
        exportRows(data.polygon_points, "polygon_points");
        break;
      case ECCDB_GEOM_POINTS:
        exportRows(data.points, "points");
        break;
      case ECCDB_GEOM_VIAS:
        exportRows(data.vias, "vias");
        break;
      default:
        throw Error{ECCDB_ERR_INVALID_ARGUMENT, "unknown geometry plane"};
    }
  });
}

eccdb_status_t eccdb_overview_batch_arrow(const eccdb_overview_batch_t* batch, ArrowArray* array, ArrowSchema* schema)
{
  return guarded([&] {
    require(batch, "batch is null");
    binaryArrow(array, schema, batch->data, *batch->data, "tiles");
  });
}
