#include "GeometrySnapshotExporter.h"

#include "ClockTreeCollector.h"
#include "GeometryBuilder.h"
#include "GeometryStore.h"
#include "GeometryThumbnail.h"
#include "IdbDesign.h"
#include "IdbLayout.h"
#include "IdbUnits.h"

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
    render_thumbnail_png(store, options.layers, thumbnail_path, 1024, 1024);
  }
  return result;
}

}  // namespace ecc::geometry
