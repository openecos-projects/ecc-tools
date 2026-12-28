#include "GeometrySnapshotWriter.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <future>
#include <map>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unordered_map>
#include <vector>

#include "ClockTreeSchema.h"
#include "GeometryDeflater.h"
#include "GeometryDisplayWriter.h"
#include "GeometrySnapshotSchema.h"
#include "json.hpp"

namespace ecc::geometry {

static_assert(sizeof(GeometrySidMapRecord) == 48);

namespace {

bool isGeometryTextShadowEnabled()
{
  const char* value = std::getenv("ECC_GEOMETRY_EXPORT_TEXT");
  return value != nullptr && (std::strcmp(value, "1") == 0 || std::strcmp(value, "true") == 0 || std::strcmp(value, "TRUE") == 0);
}

struct SnapshotManifestPaths
{
  std::string drc;
  std::string meta;
  std::string shapes;
  std::string owners;
  std::string payload;
  std::string names;
  std::string name_index;
  std::string sidmap;
  std::string delta;
  std::string view;
  std::string masters_geom;
  std::string masters_rects;
  std::string vias_geom;
  std::string vias_rects;
  std::string instances;
  std::string wires;
  std::string via_instances;
  std::string layers;
  std::string sites;
  std::string masters;
  std::string vias;
  std::string grids;
  std::string connectivity;
  std::string nets;
  std::string buses;
  std::string groups;
  std::string clock_tree_meta;
  std::string clock_tree_nodes;
  std::string clock_tree_edges;
  std::string clock_tree_timing;
  std::string clock_tree_strings;
};

// The same payload producer can be replayed after a reuse miss. Contiguous files
// pass their original buffer once; composite files provide a bounded series of chunks.
template <class Payload>
bool write_geometry_file_direct(const std::filesystem::path& path, const GeometryFileHeader& header, const Payload& payload)
{
  std::ofstream file(path, std::ios::binary);
  const auto write = [&](const void* data, size_t size) {
    if (size != 0) {
      file.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    }
    return static_cast<bool>(file);
  };
  if (!write(&header, sizeof(header)) || !payload(write)) {
    return false;
  }
  file.close();
  return static_cast<bool>(file);
}

bool write_legacy_drc_file(const std::filesystem::path& path, const GeometryDrcDistribution& distribution)
{
  nlohmann::json drc;
  drc["number"] = 0;
  drc["distribution"] = nlohmann::json::object();
  for (const auto& [type, layers] : distribution) {
    nlohmann::json rule;
    rule["number"] = 0;
    rule["layers"] = nlohmann::json::object();
    for (const auto& [layer_name, violations] : layers) {
      nlohmann::json layer;
      layer["number"] = violations.size();
      layer["list"] = nlohmann::json::array();
      for (const GeometryDrcViolation& violation : violations) {
        nlohmann::json entry = {
            {"llx", violation.bbox.lx}, {"lly", violation.bbox.ly}, {"urx", violation.bbox.hx},
            {"ury", violation.bbox.hy}, {"net", violation.nets},    {"inst", violation.instances},
        };
        if (violation.required_size) {
          entry["required_size"] = *violation.required_size;
        }
        layer["list"].push_back(std::move(entry));
      }
      rule["number"] = rule["number"].get<size_t>() + violations.size();
      rule["layers"][layer_name] = std::move(layer);
    }
    drc["number"] = drc["number"].get<size_t>() + rule["number"].get<size_t>();
    drc["distribution"][type] = std::move(rule);
  }
  std::ofstream file(path);
  if (!file) {
    return false;
  }
  file << nlohmann::json{{"drc", std::move(drc)}}.dump() << '\n';
  return static_cast<bool>(file);
}

using Encoding = GeometryDisplayWriter::Encoding;

bool write_drc_file(const std::filesystem::path& path, const GeometryDrcDistribution& distribution, Encoding encoding)
try {
  if (isGeometryTextShadowEnabled()) {
    auto text_path = path;
    text_path.replace_extension(".json");
    if (!write_legacy_drc_file(text_path, distribution))
      return false;
  }
  GeometryDisplayWriter writer(path, {{"kind", "drc"}, {"key", "drc"}, {"label", "DRC violations"}}, encoding);
  for (const auto& [type, layers] : distribution) {
    for (const auto& [layer, violations] : layers) {
      for (const auto& violation : violations) {
        nlohmann::json entry = {{"type", type},
                                {"layer", layer},
                                {"llx", violation.bbox.lx},
                                {"lly", violation.bbox.ly},
                                {"urx", violation.bbox.hx},
                                {"ury", violation.bbox.hy},
                                {"net", violation.nets},
                                {"inst", violation.instances}};
        if (violation.required_size)
          entry["required_size"] = *violation.required_size;
        writer.record(entry);
      }
    }
  }
  writer.finish();
  return true;
} catch (...) {
  return false;
}

template <class Payload>
bool geometry_file_equal(const std::filesystem::path& path, const GeometryFileHeader& header, const Payload& payload)
{
  std::ifstream file(path, std::ios::binary);
  std::array<char, 64 * 1024> buffer;
  const auto equal = [&](const void* data, size_t size) {
    auto* expected = static_cast<const char*>(data);
    while (size != 0) {
      const size_t chunk = std::min(size, buffer.size());
      if (!file.read(buffer.data(), static_cast<std::streamsize>(chunk)) || std::memcmp(buffer.data(), expected, chunk) != 0) {
        return false;
      }
      expected += chunk;
      size -= chunk;
    }
    return true;
  };
  return equal(&header, sizeof(header)) && payload(equal) && file.peek() == std::char_traits<char>::eof() && !file.bad();
}

std::unordered_map<std::string, std::string> read_manifest_values(const std::filesystem::path& path)
{
  std::unordered_map<std::string, std::string> values;
  std::ifstream file(path);
  if (!file) {
    return values;
  }

  std::string line;
  while (std::getline(file, line)) {
    const size_t equals = line.find('=');
    if (equals == std::string::npos) {
      continue;
    }
    values.emplace(line.substr(0, equals), line.substr(equals + 1));
  }
  return values;
}

std::filesystem::path resolve_manifest_path(const std::filesystem::path& output_dir, const std::string& value)
{
  const std::filesystem::path path(value);
  return path.is_absolute() ? path : output_dir / path;
}

template <class Payload>
std::vector<Bytef> compress_payload(const Payload& payload)
{
  std::vector<Bytef> bytes;
  GeometryDeflater compressor([&](const Bytef* data, size_t size) { bytes.insert(bytes.end(), data, data + size); });
  if (!payload([&](const void* data, size_t size) {
        compressor.append(data, size);
        return true;
      }))
    throw std::runtime_error("Invalid geometry table");
  compressor.finish();
  return bytes;
}

struct BinarySideFiles
{
  const std::filesystem::path& output_dir;
  const std::filesystem::path& epoch_dir;
  const std::string& file_prefix;
  const std::unordered_map<std::string, std::string>& previous_manifest;
  SnapshotWriteResult& result;
  uint32_t schema_version;

  struct Pending
  {
    std::string key;
    const char* filename;
    std::string& manifest_value;
    GeometryFileHeader header;
    std::future<std::vector<Bytef>> bytes;
  };
  std::deque<Pending> pending{};

  // Only the calling thread touches the filesystem, manifest paths and counters.
  template <class Payload>
  bool commit(const std::string& key, const char* filename, std::string& manifest_value, const GeometryFileHeader& header,
              const Payload& payload) const
  {
    // Clock-tree files always publish as one set in the new epoch.
    const auto previous = key.starts_with("clock_tree_") ? previous_manifest.end() : previous_manifest.find(key);
    if (previous != previous_manifest.end() && !previous->second.empty()
        && geometry_file_equal(resolve_manifest_path(output_dir, previous->second), header, payload)) {
      manifest_value = previous->second;
      ++result.reused_side_file_count;
      return true;
    }
    if (!write_geometry_file_direct(epoch_dir / filename, header, payload)) {
      return false;
    }
    manifest_value = (std::filesystem::path(file_prefix) / filename).generic_string();
    ++result.written_side_file_count;
    return true;
  }

  bool commit_next()
  {
    auto& job = pending.front();
    const auto bytes = job.bytes.get();
    const bool ok
        = commit(job.key, job.filename, job.manifest_value, job.header, [&](auto sink) { return sink(bytes.data(), bytes.size()); });
    pending.pop_front();
    return ok;
  }

  bool finish()
  {
    while (!pending.empty()) {
      if (!commit_next())
        return false;
    }
    return true;
  }

  // Producers capture spans by value. Their backing stores outlive this bounded queue,
  // including on early return (async futures join on destruction).
  template <class Payload>
  bool write(const std::string& key, const char* filename, std::string& manifest_value, GeometryFileHeader header, Payload payload)
  {
    header.schema_version = schema_version;
    if (schema_version != kGeometrySchemaVersionV2 || header.payload_size < 4096)
      return commit(key, filename, manifest_value, header, payload);

    constexpr size_t kMaxPending = 4;
    if (pending.size() == kMaxPending && !commit_next())
      return false;
    header.flags |= kGeometryFileFlagZlib;
    pending.push_back({key, filename, manifest_value, header, std::async(std::launch::async, compress_payload<Payload>, payload)});
    return true;
  }

  template <class T>
  bool records(const std::string& key, const char* filename, std::string& manifest_value, GeometryFileKind kind, std::span<const T> data,
               ShapeId base = 0)
  {
    const GeometryFileHeader header{
        .file_kind = kind, .record_size = sizeof(T), .record_count = data.size(), .payload_size = data.size_bytes(), .reserved0 = base};
    return write(key, filename, manifest_value, header, [data](auto sink) { return sink(data.data(), data.size_bytes()); });
  }
};

std::string sanitize_manifest_value(std::string value)
{
  for (char& ch : value) {
    if (ch == '\r' || ch == '\n' || ch == '\t') {
      ch = ' ';
    }
  }
  return value;
}

bool write_manifest(const std::filesystem::path& path, const SnapshotWriteResult& result, const SnapshotManifestPaths& paths,
                    const SnapshotWriteOptions& options)
{
  std::ofstream file(path);
  if (!file) {
    return false;
  }

  file << "schema_version=" << options.schema_version() << '\n';
  file << "active_epoch=" << result.epoch << '\n';
  if (!options.design_name.empty()) {
    file << "design_name=" << sanitize_manifest_value(options.design_name) << '\n';
  }
  if (!options.design_version.empty()) {
    file << "design_version=" << sanitize_manifest_value(options.design_version) << '\n';
  }
  if (options.dbu_per_micron > 0) {
    file << "dbu_per_micron=" << options.dbu_per_micron << '\n';
  }
  if (options.manufacture_grid >= 0) {
    file << "manufacture_grid=" << options.manufacture_grid << '\n';
  }
  file << "shape_count=" << result.shape_count << '\n';
  file << "owner_count=" << result.owner_count << '\n';
  file << "payload_size=" << result.payload_size << '\n';
  if (options.instanced) {
    file << "wire_count=" << result.wire_count << '\n';
    file << "instance_count=" << result.instance_count << '\n';
    file << "via_instance_count=" << result.via_instance_count << '\n';
    file << "master_geom_count=" << result.master_geom_count << '\n';
    file << "via_geom_count=" << result.via_geom_count << '\n';
  }
  file << "dirty_lod_tile_count=" << result.dirty_lod_tile_count << '\n';
  file << "dirty_lod_rebuild_candidate_count=" << result.dirty_lod_rebuild_candidate_count << '\n';
  file << "written_side_file_count=" << result.written_side_file_count << '\n';
  file << "reused_side_file_count=" << result.reused_side_file_count << '\n';
  file << "meta=" << paths.meta << '\n';
  file << "shapes=" << paths.shapes << '\n';
  file << "owners=" << paths.owners << '\n';
  file << "payload=" << paths.payload << '\n';
  file << "names=" << paths.names << '\n';
  file << "name_index=" << paths.name_index << '\n';
  file << "sidmap=" << paths.sidmap << '\n';
  file << "delta=" << paths.delta << '\n';
  if (options.instanced) {
    file << "wires=" << paths.wires << '\n';
    file << "masters_geom=" << paths.masters_geom << '\n';
    file << "masters_rects=" << paths.masters_rects << '\n';
    file << "vias_geom=" << paths.vias_geom << '\n';
    file << "vias_rects=" << paths.vias_rects << '\n';
    file << "instances=" << paths.instances << '\n';
    file << "via_instances=" << paths.via_instances << '\n';
  } else {
    file << "view=" << paths.view << '\n';
  }
  file << "layers=" << paths.layers << '\n';
  file << "sites=" << paths.sites << '\n';
  file << "masters=" << paths.masters << '\n';
  file << "vias=" << paths.vias << '\n';
  file << "grids=" << paths.grids << '\n';
  file << "connectivity=" << paths.connectivity << '\n';
  file << "nets=" << paths.nets << '\n';
  file << "buses=" << paths.buses << '\n';
  file << "groups=" << paths.groups << '\n';
  if (options.drc) {
    file << "drc=" << paths.drc << '\n';
  }
  if (options.clock_tree) {
    file << "clock_tree_schema_version=" << kClockTreeSchemaVersion << '\n';
    file << "clock_tree_meta=" << paths.clock_tree_meta << '\n';
    file << "clock_tree_nodes=" << paths.clock_tree_nodes << '\n';
    file << "clock_tree_edges=" << paths.clock_tree_edges << '\n';
    file << "clock_tree_timing=" << paths.clock_tree_timing << '\n';
    file << "clock_tree_strings=" << paths.clock_tree_strings << '\n';
  }
  return static_cast<bool>(file);
}

bool string_reference_valid(const ClockTreeSnapshot& snapshot, uint32_t offset, uint32_t size)
{
  if (size == 0) {
    return offset == 0;
  }
  return static_cast<uint64_t>(offset) + size <= snapshot.strings.size();
}

bool validate_clock_tree(const ClockTreeSnapshot& snapshot)
{
  const ClockTreeMetaRecord& meta = snapshot.meta;
  if (meta.schema_version != kClockTreeSchemaVersion || meta.clock_count != snapshot.clocks.size()
      || meta.node_count != snapshot.nodes.size() || meta.edge_count != snapshot.edges.size() || meta.timing_count != snapshot.timing.size()
      || meta.string_size != snapshot.strings.size() || meta.root_count != snapshot.roots.size()) {
    return false;
  }
  if (!string_reference_valid(snapshot, meta.rc_corner_offset, meta.rc_corner_size)
      || !string_reference_valid(snapshot, meta.liberty_corner_offset, meta.liberty_corner_size)
      || !string_reference_valid(snapshot, meta.diagnostics_offset, meta.diagnostics_size)) {
    return false;
  }
  for (uint32_t root : snapshot.roots) {
    if (root >= snapshot.nodes.size()) {
      return false;
    }
  }
  for (const ClockRecord& clock : snapshot.clocks) {
    if (clock.clock_id >= snapshot.clocks.size() || (clock.master_clock_id != UINT32_MAX && clock.master_clock_id >= snapshot.clocks.size())
        || static_cast<uint64_t>(clock.root_node_first) + clock.root_node_count > snapshot.roots.size()
        || static_cast<uint64_t>(clock.node_first) + clock.node_count > snapshot.nodes.size()
        || static_cast<uint64_t>(clock.edge_first) + clock.edge_count > snapshot.edges.size()
        || !string_reference_valid(snapshot, clock.name_offset, clock.name_size)
        || !string_reference_valid(snapshot, clock.diagnostics_offset, clock.diagnostics_size)) {
      return false;
    }
  }
  for (const ClockNodeRecord& node : snapshot.nodes) {
    if (node.node_id >= snapshot.nodes.size() || node.clock_id >= snapshot.clocks.size()
        || !string_reference_valid(snapshot, node.instance_offset, node.instance_size)
        || !string_reference_valid(snapshot, node.pin_offset, node.pin_size)
        || !string_reference_valid(snapshot, node.master_offset, node.master_size)) {
      return false;
    }
  }
  for (const ClockEdgeRecord& edge : snapshot.edges) {
    if (edge.edge_id >= snapshot.edges.size() || edge.from_node >= snapshot.nodes.size() || edge.to_node >= snapshot.nodes.size()
        || edge.from_node == edge.to_node || !string_reference_valid(snapshot, edge.net_offset, edge.net_size)
        || !string_reference_valid(snapshot, edge.cell_offset, edge.cell_size)) {
      return false;
    }
  }
  for (const ClockTimingRecord& timing : snapshot.timing) {
    if (timing.node_id >= snapshot.nodes.size()
        || (timing.predecessor_node != UINT32_MAX && timing.predecessor_node >= snapshot.nodes.size())
        || !string_reference_valid(snapshot, timing.scenario_offset, timing.scenario_size)) {
      return false;
    }
  }
  return true;
}

uint64_t create_epoch_directory(const std::filesystem::path& output_dir, std::filesystem::path& epoch_dir)
{
  const std::filesystem::path epochs_dir = output_dir / "epochs";
  std::error_code error;
  std::filesystem::create_directories(epochs_dir, error);
  if (error) {
    return 0;
  }

  uint64_t epoch = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
  while (epoch != 0) {
    epoch_dir = epochs_dir / std::to_string(epoch);
    error.clear();
    if (std::filesystem::create_directory(epoch_dir, error)) {
      return epoch;
    }
    if (error) {
      return 0;
    }
    ++epoch;
  }
  return 0;
}

bool publish_manifest(const std::filesystem::path& output_dir, const SnapshotWriteResult& result, const SnapshotManifestPaths& paths,
                      const SnapshotWriteOptions& options)
{
  const std::filesystem::path manifest_path = output_dir / "geometry.manifest";
  const std::filesystem::path temporary_path = output_dir / "geometry.manifest.tmp";
  std::error_code error;
  std::filesystem::remove(temporary_path, error);
  if (!write_manifest(temporary_path, result, paths, options)) {
    return false;
  }

  error.clear();
  std::filesystem::rename(temporary_path, manifest_path, error);
  return !error;
}

bool write_sidmap(BinarySideFiles& files, std::string& manifest_value, std::span<const ShapeRecord> records,
                  std::span<const OwnerRef> owners, uint64_t count)
{
  const GeometryFileHeader header{.file_kind = GeometryFileKind::kSidMap,
                                  .record_size = sizeof(GeometrySidMapRecord),
                                  .record_count = count,
                                  .payload_size = count * sizeof(GeometrySidMapRecord)};
  return files.write("sidmap", "geometry.sidmap.bin", manifest_value, header, [records, owners](auto sink) {
    constexpr size_t kChunkRecords = 4096;
    std::vector<GeometrySidMapRecord> chunk;
    chunk.reserve(std::min(kChunkRecords, records.size()));
    for (const auto& record : records) {
      if (record.owner_index >= owners.size()) {
        continue;
      }
      chunk.push_back({record.id, owners[record.owner_index]});
      if (chunk.size() == kChunkRecords) {
        if (!sink(chunk.data(), chunk.size() * sizeof(GeometrySidMapRecord))) {
          return false;
        }
        chunk.clear();
      }
    }
    return sink(chunk.data(), chunk.size() * sizeof(GeometrySidMapRecord));
  });
}

std::vector<GeometryViewTileRecord> make_view_tile_records(std::span<const GeometryTileSummary> summaries)
{
  std::vector<GeometryViewTileRecord> view_records;
  view_records.reserve(summaries.size());
  for (const GeometryTileSummary& summary : summaries) {
    GeometryViewTileRecord record;
    record.lod_level = summary.lod_level;
    record.layer_id = summary.layer_id;
    record.tile_x = summary.tile_x;
    record.tile_y = summary.tile_y;
    record.shape_count = summary.shape_count;
    record.bbox = normalize(summary.bbox);
    view_records.push_back(record);
  }

  return view_records;
}

std::string sanitize_layer_text(const std::string& value, const std::string& fallback)
{
  std::string sanitized = value.empty() ? fallback : value;
  for (char& ch : sanitized) {
    if (ch == '\t' || ch == '\r' || ch == '\n') {
      ch = ' ';
    }
  }
  return sanitized;
}

std::string join_metadata_names(const std::vector<std::string>& names)
{
  std::string joined;
  for (const std::string& name : names) {
    const std::string sanitized = sanitize_layer_text(name, "");
    if (sanitized.empty()) {
      continue;
    }
    if (!joined.empty()) {
      joined += ",";
    }
    joined += sanitized;
  }
  return joined;
}

std::vector<GeometryLayerMetadata> make_layer_metadata(std::span<const GeometryLayerMetadata> configured_layers)
{
  std::map<LayerId, GeometryLayerMetadata> by_layer;
  for (const GeometryLayerMetadata& metadata : configured_layers) {
    GeometryLayerMetadata normalized = metadata;
    normalized.name = sanitize_layer_text(normalized.name, "L" + std::to_string(normalized.layer_id));
    normalized.type = sanitize_layer_text(normalized.type, "unknown");
    normalized.direction = sanitize_layer_text(normalized.direction, "unknown");
    normalized.enclosure_below = sanitize_layer_text(normalized.enclosure_below, "");
    normalized.enclosure_above = sanitize_layer_text(normalized.enclosure_above, "");
    by_layer[metadata.layer_id] = normalized;
  }

  std::vector<GeometryLayerMetadata> layers;
  layers.reserve(by_layer.size());
  for (const auto& [layer_id, metadata] : by_layer) {
    layers.push_back(metadata);
  }
  std::sort(layers.begin(), layers.end(), [](const GeometryLayerMetadata& lhs, const GeometryLayerMetadata& rhs) {
    if (lhs.order != rhs.order) {
      return lhs.order < rhs.order;
    }
    return lhs.layer_id < rhs.layer_id;
  });
  return layers;
}

bool write_layer_metadata_file(const std::filesystem::path& path, std::span<const GeometryLayerMetadata> layers)
{
  std::ofstream file(path);
  if (!file) {
    return false;
  }

  file << "layer_id\torder\ttype\tdirection\twidth\tpitch_x\tpitch_y\tname\tmin_spacing\tmin_area\tmin_step\tcut_spacing\t"
          "enclosure_below\tenclosure_above\tlef58_rule_count\n";
  for (const GeometryLayerMetadata& layer : layers) {
    file << layer.layer_id << '\t' << layer.order << '\t' << sanitize_layer_text(layer.type, "unknown") << '\t'
         << sanitize_layer_text(layer.direction, "unknown") << '\t' << layer.width << '\t' << layer.pitch_x << '\t' << layer.pitch_y << '\t'
         << sanitize_layer_text(layer.name, "L" + std::to_string(layer.layer_id)) << '\t' << layer.min_spacing << '\t' << layer.min_area
         << '\t' << layer.min_step << '\t' << layer.cut_spacing << '\t' << sanitize_layer_text(layer.enclosure_below, "") << '\t'
         << sanitize_layer_text(layer.enclosure_above, "") << '\t' << layer.lef58_rule_count << '\n';
  }

  return static_cast<bool>(file);
}

bool write_site_metadata_file(const std::filesystem::path& path, std::span<const GeometrySiteMetadata> sites)
{
  std::ofstream file(path);
  if (!file) {
    return false;
  }

  file << "name\tclass\tsymmetry\torient\twidth\theight\tis_overlap\n";
  for (const GeometrySiteMetadata& site : sites) {
    file << sanitize_layer_text(site.name, "") << '\t' << sanitize_layer_text(site.site_class, "unknown") << '\t'
         << sanitize_layer_text(site.symmetry, "") << '\t' << sanitize_layer_text(site.orient, "") << '\t' << site.width << '\t'
         << site.height << '\t' << (site.is_overlap ? 1 : 0) << '\n';
  }

  return static_cast<bool>(file);
}

bool write_master_metadata_file(const std::filesystem::path& path, std::span<const GeometryMasterMetadata> masters)
{
  std::ofstream file(path);
  if (!file) {
    return false;
  }

  file << "name\ttype\tsite\tsymmetry\torigin_x\torigin_y\twidth\theight\tterm_count\tobs_count\n";
  for (const GeometryMasterMetadata& master : masters) {
    file << sanitize_layer_text(master.name, "") << '\t' << sanitize_layer_text(master.master_type, "unknown") << '\t'
         << sanitize_layer_text(master.site, "") << '\t' << sanitize_layer_text(master.symmetry, "") << '\t' << master.origin_x << '\t'
         << master.origin_y << '\t' << master.width << '\t' << master.height << '\t' << master.term_count << '\t' << master.obs_count
         << '\n';
  }

  return static_cast<bool>(file);
}

bool write_via_metadata_file(const std::filesystem::path& path, std::span<const GeometryViaMetadata> vias)
{
  std::ofstream file(path);
  if (!file) {
    return false;
  }

  file << "name\tmaster\ttype\trule\tbottom\tcut\ttop\tcut_width\tcut_height\tcut_spacing_x\tcut_spacing_y"
          "\tenclosure_bottom_x\tenclosure_bottom_y\tenclosure_top_x\tenclosure_top_y\trows\tcols\tdefault\n";
  for (const GeometryViaMetadata& via : vias) {
    file << sanitize_layer_text(via.name, "") << '\t' << sanitize_layer_text(via.master_name, "") << '\t'
         << sanitize_layer_text(via.via_type, "unknown") << '\t' << sanitize_layer_text(via.rule_name, "") << '\t'
         << sanitize_layer_text(via.bottom_layer, "") << '\t' << sanitize_layer_text(via.cut_layer, "") << '\t'
         << sanitize_layer_text(via.top_layer, "") << '\t' << via.cut_width << '\t' << via.cut_height << '\t' << via.cut_spacing_x << '\t'
         << via.cut_spacing_y << '\t' << via.enclosure_bottom_x << '\t' << via.enclosure_bottom_y << '\t' << via.enclosure_top_x << '\t'
         << via.enclosure_top_y << '\t' << via.rows << '\t' << via.cols << '\t' << (via.is_default ? 1 : 0) << '\n';
  }

  return static_cast<bool>(file);
}

bool write_grid_metadata_file(const std::filesystem::path& path, std::span<const GeometryGridMetadata> grids)
{
  std::ofstream file(path);
  if (!file) {
    return false;
  }

  file << "type\tindex\tdirection\tstart\tstep\tcount\twidth\tlayers\n";
  for (const GeometryGridMetadata& grid : grids) {
    file << sanitize_layer_text(grid.grid_type, "unknown") << '\t' << grid.index << '\t' << sanitize_layer_text(grid.direction, "unknown")
         << '\t' << grid.start << '\t' << grid.step << '\t' << grid.count << '\t' << grid.width << '\t'
         << join_metadata_names(grid.layer_names) << '\n';
  }

  return static_cast<bool>(file);
}

bool write_connectivity_metadata_file(const std::filesystem::path& path, std::span<const GeometryConnectivityMetadata> connectivity,
                                      Encoding encoding)
try {
  const bool emit_text = isGeometryTextShadowEnabled();
  std::ofstream file;
  if (emit_text) {
    auto text_path = path;
    text_path.replace_extension(".txt");
    file.open(text_path);
    if (!file) {
      return false;
    }
    file << "net\tkind\tendpoint_type\tinstance\tpin\tmaster\n";
  }

  GeometryDisplayWriter binary(path, {{"kind", "connectivity"}, {"key", "connectivity"}, {"label", "connectivity"}}, encoding);
  for (const GeometryConnectivityMetadata& endpoint : connectivity) {
    binary.record({{"net_name", endpoint.net_name},
                   {"net_kind", endpoint.net_kind},
                   {"endpoint_type", endpoint.endpoint_type},
                   {"instance_name", endpoint.instance_name},
                   {"pin_name", endpoint.pin_name},
                   {"master_name", endpoint.master_name}});
    if (emit_text) {
      file << sanitize_layer_text(endpoint.net_name, "") << '\t' << sanitize_layer_text(endpoint.net_kind, "other") << '\t'
           << sanitize_layer_text(endpoint.endpoint_type, "unknown") << '\t' << sanitize_layer_text(endpoint.instance_name, "") << '\t'
           << sanitize_layer_text(endpoint.pin_name, "") << '\t' << sanitize_layer_text(endpoint.master_name, "") << '\n';
    }
  }

  if (emit_text) {
    file.close();
    if (!file)
      return false;
  }
  binary.finish();
  return true;
} catch (...) {
  return false;
}

bool write_net_metadata_file(const std::filesystem::path& path, std::span<const GeometryNetMetadata> nets, Encoding encoding)
try {
  const bool emit_text = isGeometryTextShadowEnabled();
  std::ofstream file;
  if (emit_text) {
    auto text_path = path;
    text_path.replace_extension(".txt");
    file.open(text_path);
    if (!file) {
      return false;
    }
    file << "name\tkind\n";
  }

  GeometryDisplayWriter binary(path, {{"kind", "net"}, {"key", "net"}, {"label", "net"}}, encoding);
  for (const GeometryNetMetadata& net : nets) {
    binary.record({{"name", net.name}, {"kind", net.kind}});
    if (emit_text) {
      file << sanitize_layer_text(net.name, "") << '\t' << sanitize_layer_text(net.kind, "other") << '\n';
    }
  }

  if (emit_text) {
    file.close();
    if (!file)
      return false;
  }
  binary.finish();
  return true;
} catch (...) {
  return false;
}

bool write_bus_metadata_file(const std::filesystem::path& path, std::span<const GeometryBusMetadata> buses, Encoding encoding)
try {
  const bool emit_text = isGeometryTextShadowEnabled();
  std::ofstream file;
  if (emit_text) {
    auto text_path = path;
    text_path.replace_extension(".txt");
    file.open(text_path);
    if (!file) {
      return false;
    }
    file << "name\ttype\tleft\tright\tnet_count\tpin_count\tnets\tpins\n";
  }

  GeometryDisplayWriter binary(path, {{"kind", "bus"}, {"key", "bus"}, {"label", "bus"}}, encoding);
  for (const GeometryBusMetadata& bus : buses) {
    binary.record({{"name", bus.name},
                   {"bus_type", bus.bus_type},
                   {"left", bus.left},
                   {"right", bus.right},
                   {"net_count", bus.net_count},
                   {"pin_count", bus.pin_count},
                   {"net_names", bus.net_names},
                   {"pin_names", bus.pin_names}});
    if (emit_text) {
      file << sanitize_layer_text(bus.name, "") << '\t' << sanitize_layer_text(bus.bus_type, "unknown") << '\t' << bus.left << '\t'
           << bus.right << '\t' << bus.net_count << '\t' << bus.pin_count << '\t' << join_metadata_names(bus.net_names) << '\t'
           << join_metadata_names(bus.pin_names) << '\n';
    }
  }

  if (emit_text) {
    file.close();
    if (!file)
      return false;
  }
  binary.finish();
  return true;
} catch (...) {
  return false;
}

bool write_group_metadata_file(const std::filesystem::path& path, std::span<const GeometryGroupMetadata> groups, Encoding encoding)
try {
  const bool emit_text = isGeometryTextShadowEnabled();
  std::ofstream file;
  if (emit_text) {
    auto text_path = path;
    text_path.replace_extension(".txt");
    file.open(text_path);
    if (!file) {
      return false;
    }
    file << "name\tregion\tinstance_count\tinstances\n";
  }

  GeometryDisplayWriter binary(path, {{"kind", "group"}, {"key", "group"}, {"label", "group"}}, encoding);
  for (const GeometryGroupMetadata& group : groups) {
    binary.record({{"name", group.name},
                   {"region_name", group.region_name},
                   {"instance_count", group.instance_count},
                   {"instance_names", group.instance_names}});
    if (emit_text) {
      file << sanitize_layer_text(group.name, "") << '\t' << sanitize_layer_text(group.region_name, "") << '\t' << group.instance_count
           << '\t' << join_metadata_names(group.instance_names) << '\n';
    }
  }

  if (emit_text) {
    file.close();
    if (!file)
      return false;
  }
  binary.finish();
  return true;
} catch (...) {
  return false;
}

bool write_instanced_geometry(BinarySideFiles& files, SnapshotManifestPaths& paths, const InstancedSnapshotData& data)
{
  return files.records("masters_geom", "geometry.masters_geom.bin", paths.masters_geom, GeometryFileKind::kMasterGeomTable,
                       std::span{data.master_geometries})
         && files.records("masters_rects", "geometry.masters_rects.bin", paths.masters_rects, GeometryFileKind::kMasterGeomRects,
                          std::span{data.master_rects})
         && files.records("vias_geom", "geometry.vias_geom.bin", paths.vias_geom, GeometryFileKind::kViaGeomTable,
                          std::span{data.via_geometries})
         && files.records("vias_rects", "geometry.vias_rects.bin", paths.vias_rects, GeometryFileKind::kViaGeomRects,
                          std::span{data.via_rects})
         && files.records("instances", "geometry.instances.bin", paths.instances, GeometryFileKind::kInstances, std::span{data.instances})
         && files.records("wires", "geometry.wires.bin", paths.wires, GeometryFileKind::kWires, std::span{data.wires},
                          data.wire_base_shape_id)
         && files.records("via_instances", "geometry.vias.bin", paths.via_instances, GeometryFileKind::kViaInstances,
                          std::span{data.via_instances}, data.via_base_shape_id);
}

bool write_clock_tree(BinarySideFiles& files, SnapshotManifestPaths& paths, const ClockTreeSnapshot& tree)
{
  const std::span clocks{tree.clocks};
  const std::span roots{tree.roots};
  const GeometryFileHeader header{.file_kind = GeometryFileKind::kClockTreeMeta,
                                  .record_size = sizeof(ClockTreeMetaRecord),
                                  .record_count = 1,
                                  .payload_size = sizeof(tree.meta) + clocks.size_bytes() + roots.size_bytes()};
  const auto meta_payload = [&tree, clocks, roots](auto sink) {
    return sink(&tree.meta, sizeof(tree.meta)) && sink(clocks.data(), clocks.size_bytes()) && sink(roots.data(), roots.size_bytes());
  };
  return files.write("clock_tree_meta", "geometry.clock_tree.meta.bin", paths.clock_tree_meta, header, meta_payload)
         && files.records("clock_tree_nodes", "geometry.clock_tree.nodes.bin", paths.clock_tree_nodes, GeometryFileKind::kClockTreeNodes,
                          std::span{tree.nodes})
         && files.records("clock_tree_edges", "geometry.clock_tree.edges.bin", paths.clock_tree_edges, GeometryFileKind::kClockTreeEdges,
                          std::span{tree.edges})
         && files.records("clock_tree_timing", "geometry.clock_tree.timing.bin", paths.clock_tree_timing,
                          GeometryFileKind::kClockTreeTiming, std::span{tree.timing})
         && files.records("clock_tree_strings", "geometry.clock_tree.strings.bin", paths.clock_tree_strings,
                          GeometryFileKind::kClockTreeStrings, std::span{tree.strings});
}

}  // namespace

bool export_geometry_drc_display(const std::filesystem::path& output_path, const GeometryDrcDistribution& distribution)
{
  // GeometryDisplayWriter::finish atomically publishes the completed sibling file.
  return write_drc_file(output_path, distribution, Encoding::kRecordsZlib);
}

SnapshotWriteResult GeometrySnapshotWriter::write(GeometryStore& store, const SnapshotWriteOptions& options) const
try {
  SnapshotWriteResult result;
  result.shape_count = static_cast<uint64_t>(store.records().size());
  result.owner_count = static_cast<uint64_t>(store.owners().size());
  result.payload_size = static_cast<uint64_t>(store.payloads().size());
  result.delta_count = static_cast<uint64_t>(store.delta_events().size());
  result.manifest_path = options.output_dir / "geometry.manifest";
  const std::filesystem::path& output_dir = options.output_dir;

  std::error_code error;
  std::filesystem::create_directories(options.output_dir, error);
  if (error) {
    return result;
  }

  std::filesystem::path epoch_dir;
  result.epoch = create_epoch_directory(options.output_dir, epoch_dir);
  if (result.epoch == 0) {
    return result;
  }

  // Only a published manifest can reference this newly allocated epoch.
  struct UnpublishedEpoch
  {
    const std::filesystem::path& path;
    bool published = false;
    ~UnpublishedEpoch()
    {
      if (!published) {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
      }
    }
  } epoch{epoch_dir};

  const std::span<const ShapeRecord> records = store.records();
  std::vector<GeometryTileSummary> lod_summaries;
  if (options.instanced) {
    const auto& data = *options.instanced;
    result.instance_count = data.instances.size();
    result.wire_count = data.wires.size();
    result.via_instance_count = data.via_instances.size();
    result.master_geom_count = data.master_geometries.size();
    result.via_geom_count = data.via_geometries.size();
  } else if (store.is_bulk_export()) {
    result.dirty_lod_tile_count = 0;
    result.dirty_lod_rebuild_candidate_count = 0;
    lod_summaries = GeometryTilePyramid::build_summaries_only(records, store.lod_options());
  } else {
    result.dirty_lod_tile_count = static_cast<uint64_t>(store.dirty_lod_tile_count());
    store.rebuild_dirty_lod_tiles();
    result.dirty_lod_rebuild_candidate_count = static_cast<uint64_t>(store.last_dirty_lod_rebuild_candidate_count());
    lod_summaries = store.lod_summaries();
  }
  const std::span<const OwnerRef> owners = store.owners();
  const std::span<const std::byte> payloads = store.payloads();
  const std::span<const GeometryNameRecord> name_records = store.name_records();
  const std::span<const std::byte> name_payloads = store.name_payloads();
  const std::span<const GeometryDeltaEvent> delta_events = store.delta_events();
  // The physical-layer catalog is defined exclusively by IDB-derived options.layers.
  // Geometry records may use the internal layout layer or legacy unknown layers,
  // but must not manufacture technology entries for the viewer controls.
  const std::vector<GeometryLayerMetadata> layers = make_layer_metadata(options.layers);
  result.layer_count = static_cast<uint64_t>(layers.size());
  result.site_count = static_cast<uint64_t>(options.sites.size());
  result.master_count = static_cast<uint64_t>(options.masters.size());
  result.via_count = static_cast<uint64_t>(options.vias.size());
  result.grid_count = static_cast<uint64_t>(options.grids.size());
  result.connectivity_count = static_cast<uint64_t>(options.connectivity.size());
  result.net_count = static_cast<uint64_t>(options.nets.size());
  result.bus_count = static_cast<uint64_t>(options.buses.size());
  result.group_count = static_cast<uint64_t>(options.groups.size());
  if (options.clock_tree) {
    if (!validate_clock_tree(*options.clock_tree)) {
      return result;
    }
    result.clock_tree_clock_count = static_cast<uint64_t>(options.clock_tree->clocks.size());
    result.clock_tree_node_count = static_cast<uint64_t>(options.clock_tree->nodes.size());
    result.clock_tree_edge_count = static_cast<uint64_t>(options.clock_tree->edges.size());
    result.clock_tree_timing_count = static_cast<uint64_t>(options.clock_tree->timing.size());
  }

  GeometryMetaRecord meta;
  meta.shape_count = result.shape_count;
  meta.owner_count = result.owner_count;
  meta.payload_size = result.payload_size;
  meta.name_record_count = static_cast<uint64_t>(name_records.size());
  meta.name_payload_size = static_cast<uint64_t>(name_payloads.size());
  uint64_t sidmap_count = 0;
  for (const auto& record : records) {
    if (record.id >= meta.next_shape_id) {
      meta.next_shape_id = record.id + 1;
    }
    sidmap_count += record.owner_index < owners.size();
  }

  const std::string file_prefix = (std::filesystem::path("epochs") / std::to_string(result.epoch)).generic_string();
  const std::unordered_map<std::string, std::string> previous_manifest = read_manifest_values(options.output_dir / "geometry.manifest");
  SnapshotManifestPaths paths;

  if (options.instanced) {
    if (sidmap_count != result.shape_count)
      return result;
    meta.next_shape_id = store.next_shape_id();
  }

  BinarySideFiles files{output_dir, epoch_dir, file_prefix, previous_manifest, result, options.schema_version()};
  if (!files.records("meta", "geometry.meta.bin", paths.meta, GeometryFileKind::kMeta, std::span<const GeometryMetaRecord>(&meta, 1))
      || !files.records("shapes", "geometry.shapes.bin", paths.shapes, GeometryFileKind::kShapes, records)
      || !files.records("owners", "geometry.owners.bin", paths.owners, GeometryFileKind::kOwners, owners)
      || !files.records("payload", "geometry.payload.bin", paths.payload, GeometryFileKind::kPayload, payloads)
      || !files.records("names", "geometry.names.bin", paths.names, GeometryFileKind::kNames, name_payloads)
      || !files.records("name_index", "geometry.name_index.bin", paths.name_index, GeometryFileKind::kNameIndex, name_records)
      || !write_sidmap(files, paths.sidmap, records, owners, sidmap_count)
      || !files.records("delta", "geometry.delta.bin", paths.delta, GeometryFileKind::kDelta, delta_events)) {
    return result;
  }
  if (options.instanced) {
    if (!write_instanced_geometry(files, paths, *options.instanced))
      return result;
  } else {
    const auto view_records = make_view_tile_records(lod_summaries);
    if (!files.records("view", "geometry.view.bin", paths.view, GeometryFileKind::kView, std::span{view_records}))
      return result;
  }
  if ((options.clock_tree && !write_clock_tree(files, paths, *options.clock_tree)) || !files.finish())
    return result;

  paths.layers = (std::filesystem::path(file_prefix) / "geometry.layers.txt").generic_string();
  paths.sites = (std::filesystem::path(file_prefix) / "geometry.sites.txt").generic_string();
  paths.masters = (std::filesystem::path(file_prefix) / "geometry.masters.txt").generic_string();
  paths.vias = (std::filesystem::path(file_prefix) / "geometry.vias.txt").generic_string();
  paths.grids = (std::filesystem::path(file_prefix) / "geometry.grids.txt").generic_string();
  paths.connectivity = (std::filesystem::path(file_prefix) / "geometry.connectivity.gdisplay").generic_string();
  paths.nets = (std::filesystem::path(file_prefix) / "geometry.nets.gdisplay").generic_string();
  paths.buses = (std::filesystem::path(file_prefix) / "geometry.buses.gdisplay").generic_string();
  paths.groups = (std::filesystem::path(file_prefix) / "geometry.groups.gdisplay").generic_string();
  if (options.drc) {
    paths.drc = (std::filesystem::path(file_prefix) / "geometry.drc.gdisplay").generic_string();
  }

  const bool wrote_layers = write_layer_metadata_file(output_dir / paths.layers, layers);
  const bool wrote_sites = write_site_metadata_file(output_dir / paths.sites, options.sites);
  const bool wrote_masters = write_master_metadata_file(output_dir / paths.masters, options.masters);
  const bool wrote_vias = write_via_metadata_file(output_dir / paths.vias, options.vias);
  const bool wrote_grids = write_grid_metadata_file(output_dir / paths.grids, options.grids);
  const auto encoding = options.instanced ? Encoding::kRecordsZlib : Encoding::kRecords;
  const bool wrote_connectivity = write_connectivity_metadata_file(output_dir / paths.connectivity, options.connectivity, encoding);
  const bool wrote_nets = write_net_metadata_file(output_dir / paths.nets, options.nets, encoding);
  const bool wrote_buses = write_bus_metadata_file(output_dir / paths.buses, options.buses, encoding);
  const bool wrote_groups = write_group_metadata_file(output_dir / paths.groups, options.groups, encoding);
  const bool wrote_drc = !options.drc || write_drc_file(output_dir / paths.drc, *options.drc, encoding);
  result.written_side_file_count
      += static_cast<uint64_t>(wrote_layers) + static_cast<uint64_t>(wrote_sites) + static_cast<uint64_t>(wrote_masters)
         + static_cast<uint64_t>(wrote_vias) + static_cast<uint64_t>(wrote_grids) + static_cast<uint64_t>(wrote_connectivity)
         + static_cast<uint64_t>(wrote_nets) + static_cast<uint64_t>(wrote_buses) + static_cast<uint64_t>(wrote_groups);
  if (options.drc && wrote_drc) {
    ++result.written_side_file_count;
  }
  const bool wrote_files = wrote_layers && wrote_sites && wrote_masters && wrote_vias && wrote_grids && wrote_connectivity && wrote_nets
                           && wrote_buses && wrote_groups && wrote_drc;
  const bool wrote_manifest = wrote_files && publish_manifest(options.output_dir, result, paths, options);

  epoch.published = wrote_manifest;
  result.ok = wrote_manifest;
  return result;
} catch (...) {
  return {};
}

}  // namespace ecc::geometry
