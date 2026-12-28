#include "GeometrySnapshotReader.h"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <fstream>
#include <limits>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ecc::geometry {
namespace {

using Manifest = std::unordered_map<std::string, std::string>;

Manifest read_manifest_values(const std::filesystem::path& path)
{
  Manifest values;
  std::ifstream file(path);
  std::string line;
  while (std::getline(file, line)) {
    const auto delimiter = line.find('=');
    if (delimiter != std::string::npos)
      values[line.substr(0, delimiter)] = line.substr(delimiter + 1);
  }
  return values;
}

template <class T>
bool number(const Manifest& values, const char* key, T& value)
{
  const auto it = values.find(key);
  if (it == values.end())
    return false;
  const auto& text = it->second;
  const char* end = text.data() + text.size();
  const auto parsed = std::from_chars(text.data(), end, value);
  return parsed.ec == std::errc{} && parsed.ptr == end;
}

// A null destination validates a viewer-only table without retaining its decoded bytes.
bool inflate_exact(std::ifstream& file, Bytef* output, uint64_t remaining)
{
  z_stream stream{};
  if (inflateInit(&stream) != Z_OK)
    return false;
  std::array<Bytef, 64 * 1024> input, scratch;
  int status = Z_OK;
  while (status == Z_OK) {
    if (!stream.avail_in) {
      file.read(reinterpret_cast<char*>(input.data()), input.size());
      stream.next_in = input.data();
      stream.avail_in = static_cast<uInt>(file.gcount());
    }
    // After the last output byte, still allow zlib to consume the checksum, but no more data.
    const bool direct = output && remaining;
    stream.next_out = direct ? output : scratch.data();
    const uInt capacity = direct ? static_cast<uInt>(std::min<uint64_t>(remaining, std::numeric_limits<uInt>::max())) : scratch.size();
    stream.avail_out = capacity;
    status = inflate(&stream, Z_NO_FLUSH);
    const auto produced = capacity - stream.avail_out;
    if (produced > remaining) {
      status = Z_DATA_ERROR;
      break;
    }
    remaining -= produced;
    if (direct)
      output += produced;
  }
  const bool exact
      = status == Z_STREAM_END && !remaining && !stream.avail_in && file.peek() == std::char_traits<char>::eof() && !file.bad();
  inflateEnd(&stream);
  return exact;
}

template <class T>
bool read_table(const std::filesystem::path& path, GeometryFileKind kind, uint32_t version, std::vector<T>* rows, ShapeId* base = nullptr)
{
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  const auto length = file.tellg();
  GeometryFileHeader header;
  if (length < static_cast<std::streamoff>(sizeof(header)) || !file.seekg(0).read(reinterpret_cast<char*>(&header), sizeof(header))
      || header.magic != kGeometryFileMagic || header.schema_version != version || header.header_size != sizeof(header)
      || header.file_kind != kind || (header.flags & ~kGeometryFileFlagZlib) || header.record_size != sizeof(T))
    return false;

  // Clock-tree meta has a single fixed prefix followed by clocks and root indices.
  if (kind == GeometryFileKind::kClockTreeMeta) {
    if (rows || header.record_count != 1 || header.payload_size < sizeof(T))
      return false;
  } else if (header.payload_size % sizeof(T) || header.record_count != header.payload_size / sizeof(T)) {
    return false;
  }
  const auto stored = static_cast<uint64_t>(length) - sizeof(header);
  const bool compressed = header.flags & kGeometryFileFlagZlib;
  // DEFLATE's longest match is 258 bytes for at least two bits. Reject impossible sizes before allocating.
  if (compressed ? (!stored || header.payload_size / 1032 > stored) : stored != header.payload_size)
    return false;
  if (base)
    *base = header.reserved0;
  if (rows) {
    if (header.record_count > rows->max_size())
      return false;
    rows->resize(header.record_count);
  }
  auto* bytes = rows ? reinterpret_cast<Bytef*>(rows->data()) : nullptr;
  if (compressed)
    return inflate_exact(file, bytes, header.payload_size);
  return !bytes || !header.payload_size || file.read(reinterpret_cast<char*>(bytes), header.payload_size);
}

bool valid_instanced_ids(const InstancedSnapshotData& data, ShapeId next, ShapeId end)
{
  if (data.wire_base_shape_id != (data.wires.empty() ? 0 : next))
    return false;
  next += data.wires.size();
  if (data.via_base_shape_id != (data.via_instances.empty() ? 0 : next))
    return false;
  next += data.via_instances.size();
  for (const auto& via : data.via_instances) {
    if (via.via_master_id >= data.via_geometries.size() || via.orient > 7)
      return false;
  }
  for (const auto& instance : data.instances) {
    if (instance.shape_id != next++ || (instance.has_halo && instance.halo_shape_id_off != 1))
      return false;
    if (instance.has_halo)
      ++next;
  }
  return next == end;
}

}  // namespace

SnapshotReadResult GeometrySnapshotReader::read(const SnapshotReadOptions& options, GeometryStore& store) const
{
  SnapshotReadResult result;
  result.manifest_path = options.manifest_path;
  const auto values = read_manifest_values(options.manifest_path);
  uint32_t version = 0;
  if (!number(values, "schema_version", version) || !supported_geometry_schema(version))
    return result;
  result.schema_version = version;
  const bool instanced = version == kGeometrySchemaVersionV2;
  const auto dir = options.manifest_path.parent_path();
  const auto path = [&](const std::string& key) {
    const auto it = values.find(key);
    if (it != values.end())
      return dir / it->second;
    return instanced ? std::filesystem::path{} : dir / ("geometry." + key + ".bin");
  };
  const auto read = [&](const char* key, GeometryFileKind kind, auto& output, ShapeId* base = nullptr) {
    return read_table(path(key), kind, version, &output, base);
  };
  const auto declared = [&](const char* key, uint64_t actual) {
    uint64_t count = 0;
    return number(values, key, count) && count == actual;
  };
  if (instanced) {
    if (values.contains("view"))
      return result;
    for (const char* key : {"layers", "sites", "masters", "vias", "grids", "connectivity", "nets", "buses", "groups"}) {
      std::error_code ec;
      if (!std::filesystem::is_regular_file(path(key), ec))
        return result;
    }
  }

  if ((instanced || values.contains("delta")) && !read_table<GeometryDeltaEvent>(path("delta"), GeometryFileKind::kDelta, version, nullptr))
    return result;
  if (values.contains("view") && !read_table<GeometryViewTileRecord>(path("view"), GeometryFileKind::kView, version, nullptr))
    return result;
  if (values.contains("clock_tree_schema_version")
      && (!declared("clock_tree_schema_version", kClockTreeSchemaVersion)
          || !read_table<ClockTreeMetaRecord>(path("clock_tree_meta"), GeometryFileKind::kClockTreeMeta, version, nullptr)
          || !read_table<ClockNodeRecord>(path("clock_tree_nodes"), GeometryFileKind::kClockTreeNodes, version, nullptr)
          || !read_table<ClockEdgeRecord>(path("clock_tree_edges"), GeometryFileKind::kClockTreeEdges, version, nullptr)
          || !read_table<ClockTimingRecord>(path("clock_tree_timing"), GeometryFileKind::kClockTreeTiming, version, nullptr)
          || !read_table<std::byte>(path("clock_tree_strings"), GeometryFileKind::kClockTreeStrings, version, nullptr)))
    return result;

  std::vector<GeometryMetaRecord> metadata;
  std::vector<ShapeRecord> records;
  std::vector<OwnerRef> owners;
  std::vector<std::byte> payloads, name_payloads;
  std::vector<GeometryNameRecord> name_records;
  std::vector<GeometrySidMapRecord> sidmap;
  if (!read("meta", GeometryFileKind::kMeta, metadata) || metadata.size() != 1 || !read("shapes", GeometryFileKind::kShapes, records)
      || !read("owners", GeometryFileKind::kOwners, owners) || !read("payload", GeometryFileKind::kPayload, payloads)
      || !read("sidmap", GeometryFileKind::kSidMap, sidmap))
    return result;
  if (instanced || values.contains("names") || values.contains("name_index")) {
    if (!read("names", GeometryFileKind::kNames, name_payloads) || !read("name_index", GeometryFileKind::kNameIndex, name_records))
      return result;
  }
  const auto& meta = metadata.front();
  if (meta.shape_count != records.size() || meta.owner_count != owners.size() || meta.payload_size != payloads.size()
      || meta.name_record_count != name_records.size() || meta.name_payload_size != name_payloads.size() || !meta.next_shape_id
      || sidmap.size() != records.size())
    return result;
  for (size_t i = 0; i < records.size(); ++i) {
    if (sidmap[i].shape_id != records[i].id || (instanced && records[i].id != i + 1))
      return result;
  }

  if (instanced) {
    if (!read("masters_geom", GeometryFileKind::kMasterGeomTable, result.master_geometries)
        || !read("masters_rects", GeometryFileKind::kMasterGeomRects, result.master_rects)
        || !read("vias_geom", GeometryFileKind::kViaGeomTable, result.via_geometries)
        || !read("vias_rects", GeometryFileKind::kViaGeomRects, result.via_rects)
        || !read("instances", GeometryFileKind::kInstances, result.instances)
        || !read("wires", GeometryFileKind::kWires, result.wires, &result.wire_base_shape_id)
        || !read("via_instances", GeometryFileKind::kViaInstances, result.via_instances, &result.via_base_shape_id)
        || !valid_instanced_ids(result, records.size() + 1, meta.next_shape_id))
      return result;
    if (!declared("shape_count", records.size()) || !declared("owner_count", owners.size()) || !declared("payload_size", payloads.size())
        || !declared("wire_count", result.wires.size()) || !declared("master_geom_count", result.master_geometries.size())
        || !declared("via_geom_count", result.via_geometries.size()) || !declared("instance_count", result.instances.size())
        || !declared("via_instance_count", result.via_instances.size()))
      return result;
  }
  result.shape_count = records.size();
  result.owner_count = owners.size();
  result.payload_size = payloads.size();
  result.ok = store.replace_snapshot(std::move(records), std::move(owners), std::move(payloads), std::move(name_records),
                                     std::move(name_payloads));
  if (result.ok && instanced)
    store.reserve_instanced_shape_ids(meta.next_shape_id - 1);
  return result;
}

}  // namespace ecc::geometry
