// SPDX-License-Identifier: MulanPSL-2.0

#include <fstream>

#include "LegacyViewWriter.h"

namespace eccdb::legacy_view {
namespace {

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

bool write_connectivity_metadata_file(const std::filesystem::path& path, std::span<const GeometryConnectivityMetadata> connectivity)
{
  std::ofstream file(path);
  if (!file) {
    return false;
  }

  file << "net\tkind\tendpoint_type\tinstance\tpin\tmaster\n";
  for (const GeometryConnectivityMetadata& endpoint : connectivity) {
    file << sanitize_layer_text(endpoint.net_name, "") << '\t' << sanitize_layer_text(endpoint.net_kind, "other") << '\t'
         << sanitize_layer_text(endpoint.endpoint_type, "unknown") << '\t' << sanitize_layer_text(endpoint.instance_name, "") << '\t'
         << sanitize_layer_text(endpoint.pin_name, "") << '\t' << sanitize_layer_text(endpoint.master_name, "") << '\n';
  }

  return static_cast<bool>(file);
}

bool write_net_metadata_file(const std::filesystem::path& path, std::span<const GeometryNetMetadata> nets)
{
  std::ofstream file(path);
  if (!file) {
    return false;
  }

  file << "name\tkind\n";
  for (const GeometryNetMetadata& net : nets) {
    file << sanitize_layer_text(net.name, "") << '\t' << sanitize_layer_text(net.kind, "other") << '\n';
  }

  return static_cast<bool>(file);
}

bool write_bus_metadata_file(const std::filesystem::path& path, std::span<const GeometryBusMetadata> buses)
{
  std::ofstream file(path);
  if (!file) {
    return false;
  }

  file << "name\ttype\tleft\tright\tnet_count\tpin_count\tnets\tpins\n";
  for (const GeometryBusMetadata& bus : buses) {
    file << sanitize_layer_text(bus.name, "") << '\t' << sanitize_layer_text(bus.bus_type, "unknown") << '\t' << bus.left << '\t'
         << bus.right << '\t' << bus.net_count << '\t' << bus.pin_count << '\t' << join_metadata_names(bus.net_names) << '\t'
         << join_metadata_names(bus.pin_names) << '\n';
  }

  return static_cast<bool>(file);
}

bool write_group_metadata_file(const std::filesystem::path& path, std::span<const GeometryGroupMetadata> groups)
{
  std::ofstream file(path);
  if (!file) {
    return false;
  }

  file << "name\tregion\tinstance_count\tinstances\n";
  for (const GeometryGroupMetadata& group : groups) {
    file << sanitize_layer_text(group.name, "") << '\t' << sanitize_layer_text(group.region_name, "") << '\t' << group.instance_count
         << '\t' << join_metadata_names(group.instance_names) << '\n';
  }

  return static_cast<bool>(file);
}

}  // namespace

bool writeMetadata(const std::filesystem::path& directory, const SnapshotWriteOptions& options)
{
  return write_layer_metadata_file(directory / "geometry.layers.txt", options.layers)
         && write_site_metadata_file(directory / "geometry.sites.txt", options.sites)
         && write_master_metadata_file(directory / "geometry.masters.txt", options.masters)
         && write_via_metadata_file(directory / "geometry.vias.txt", options.vias)
         && write_grid_metadata_file(directory / "geometry.grids.txt", options.grids)
         && write_connectivity_metadata_file(directory / "geometry.connectivity.txt", options.connectivity)
         && write_net_metadata_file(directory / "geometry.nets.txt", options.nets)
         && write_bus_metadata_file(directory / "geometry.buses.txt", options.buses)
         && write_group_metadata_file(directory / "geometry.groups.txt", options.groups);
}

}  // namespace eccdb::legacy_view
