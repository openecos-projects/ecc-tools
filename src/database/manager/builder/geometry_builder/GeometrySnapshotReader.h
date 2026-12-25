#pragma once

#include "GeometrySnapshotSchema.h"
#include "GeometryStore.h"

#include <cstdint>
#include <filesystem>

namespace ecc::geometry {

struct SnapshotReadOptions
{
  std::filesystem::path manifest_path;
};

struct SnapshotReadResult
{
  bool ok = false;
  std::filesystem::path manifest_path;
  uint64_t shape_count = 0;
  uint64_t owner_count = 0;
  uint64_t payload_size = 0;
  uint32_t schema_version = kGeometrySchemaVersion;
  std::vector<MasterGeomRecord> master_geometries;
  std::vector<MasterLocalRectRecord> master_rects;
  std::vector<ViaMasterGeomRecord> via_geometries;
  std::vector<ViaLocalRectRecord> via_rects;
  std::vector<InstanceRecord> instances;
  std::vector<ViaInstanceRecord> via_instances;
};

class GeometrySnapshotReader
{
 public:
  SnapshotReadResult read(const SnapshotReadOptions& options, GeometryStore& store) const;
};

}  // namespace ecc::geometry
