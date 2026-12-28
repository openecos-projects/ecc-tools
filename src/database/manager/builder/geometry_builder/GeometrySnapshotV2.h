#pragma once

#include <cstdint>

#include "ClockTreeCollector.h"
#include "GeometrySnapshotWriter.h"
#include "IdbEnum.h"

namespace ecc::geometry {

inline uint8_t v2_orient_from_idb(idb::IdbOrient orient)
{
  switch (orient) {
    case idb::IdbOrient::kNone:
    case idb::IdbOrient::kN_R0:
      return 0;
    case idb::IdbOrient::kW_R90:
      return 1;
    case idb::IdbOrient::kS_R180:
      return 2;
    case idb::IdbOrient::kE_R270:
      return 3;
    case idb::IdbOrient::kFS_MX:
      return 4;
    case idb::IdbOrient::kFN_MY:
      return 5;
    case idb::IdbOrient::kFW_MX90:
      return 6;
    case idb::IdbOrient::kFE_MY90:
      return 7;
    case idb::IdbOrient::kMax:
      return 0;
  }
  return 0;
}

// Build the flat and instanced tables together, using the same ShapeId allocator for export and static layout edits.
InstancedSnapshotData build_geometry_snapshot_v2(idb::IdbDesign& design, idb::IdbLayout& layout, GeometryStore& store);

SnapshotWriteResult export_geometry_snapshot_v2(idb::IdbDesign& design, idb::IdbLayout& layout, const std::filesystem::path& output_dir,
                                                std::optional<GeometryDrcDistribution> drc = std::nullopt,
                                                const std::filesystem::path& thumbnail_path = {},
                                                std::optional<ClockTreeCollectOptions> clock_tree_options = std::nullopt,
                                                std::optional<ClockTreeSnapshot> clock_tree_snapshot = std::nullopt);

}  // namespace ecc::geometry
