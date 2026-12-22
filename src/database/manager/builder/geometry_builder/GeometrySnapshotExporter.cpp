#include "GeometrySnapshotExporter.h"

#include "ClockTreeCollector.h"
#include "GeometryBuilder.h"
#include "GeometryStore.h"
#include "GeometryThumbnail.h"
#include "IdbDesign.h"
#include "IdbLayout.h"
#include "IdbNet.h"
#include "IdbSpecialNet.h"
#include "IdbUnits.h"

#include <string>
#include <vector>

namespace ecc::geometry {

SnapshotWriteOptions collect_snapshot_options(idb::IdbDesign& design, idb::IdbLayout& layout, const std::filesystem::path& output_dir)
{
  GeometryBuilder builder;
  SnapshotWriteOptions options{output_dir};
  options.layers = builder.collect_layer_metadata(layout);
  options.sites = builder.collect_site_metadata(layout);
  options.masters = builder.collect_master_metadata(layout);
  options.vias = builder.collect_via_metadata(layout, design);
  options.grids = builder.collect_grid_metadata(layout);
  options.connectivity = builder.collect_connectivity_metadata(design);
  options.nets = builder.collect_net_metadata(design);
  options.buses = builder.collect_bus_metadata(design);
  options.groups = builder.collect_group_metadata(design);
  options.design_name = design.get_design_name();
  options.design_version = design.get_version();
  if (design.get_units() != nullptr) {
    options.dbu_per_micron = design.get_units()->get_micron_dbu();
  } else if (layout.get_units() != nullptr) {
    options.dbu_per_micron = layout.get_units()->get_micron_dbu();
  }
  options.manufacture_grid = layout.get_munufacture_grid();
  return options;
}

namespace {

std::vector<std::string> collect_power_net_names(idb::IdbDesign& design, std::span<const GeometryNetMetadata> nets)
{
  std::vector<std::string> names;
  if (auto* net_list = design.get_net_list(); net_list != nullptr) {
    for (auto* net : net_list->get_net_list()) {
      if (net != nullptr && (net->is_power() || net->is_ground()) && !net->get_net_name().empty()) {
        names.push_back(net->get_net_name());
      }
    }
  }
  if (auto* special_nets = design.get_special_net_list(); special_nets != nullptr) {
    for (auto* net : special_nets->get_net_list()) {
      if (net != nullptr && !net->get_net_name().empty()) {
        names.push_back(net->get_net_name());
      }
    }
  }
  for (const GeometryNetMetadata& net : nets) {
    if ((net.kind == "power" || net.kind == "ground") && !net.name.empty()) {
      names.push_back(net.name);
    }
  }
  return names;
}

}  // namespace
SnapshotWriteResult export_geometry_snapshot(idb::IdbDesign& design, idb::IdbLayout& layout, const std::filesystem::path& output_dir,
                                             std::optional<GeometryDrcDistribution> drc, const std::filesystem::path& thumbnail_path,
                                             std::optional<ClockTreeCollectOptions> clock_tree_options,
                                             std::optional<ClockTreeSnapshot> clock_tree_snapshot)
{
  if (output_dir.empty()) {
    return {};
  }

  GeometryStore store(GeometryStoreOptions{.bulk_export = true});
  GeometryBuilder builder;
  builder.rebuild_from_design(design, layout, store);

  auto options = collect_snapshot_options(design, layout, output_dir);
  options.drc = std::move(drc);
  if (clock_tree_snapshot) {
    options.clock_tree = std::move(clock_tree_snapshot);
  } else if (clock_tree_options) {
    options.clock_tree = collect_clock_tree_snapshot(design, layout, store, *clock_tree_options);
  }

  GeometrySnapshotWriter writer;
  SnapshotWriteResult result = writer.write(store, options);
  if (result.ok && !thumbnail_path.empty()) {
    const std::vector<std::string> excluded_power_nets = collect_power_net_names(design, options.nets);
    render_thumbnail_png(store, options.layers, thumbnail_path, 1024, 1024, excluded_power_nets);
  }
  return result;
}

}  // namespace ecc::geometry
