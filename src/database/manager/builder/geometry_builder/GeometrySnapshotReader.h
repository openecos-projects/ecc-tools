#pragma once

#include <cstdint>
#include <filesystem>

#include "GeometryStore.h"
#include "InstancedSnapshotData.h"

namespace ecc::geometry {

struct SnapshotReadOptions
{
  std::filesystem::path manifest_path;
};

struct SnapshotReadResult : InstancedSnapshotData
{
  uint32_t schema_version = kGeometrySchemaVersion;
  bool ok = false;
  std::filesystem::path manifest_path;
  uint64_t shape_count = 0;
  uint64_t owner_count = 0;
  uint64_t payload_size = 0;
};

class GeometrySnapshotReader
{
 public:
  SnapshotReadResult read(const SnapshotReadOptions& options, GeometryStore& store) const;
};

}  // namespace ecc::geometry
