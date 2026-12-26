#pragma once

#include <vector>

#include "GeometrySnapshotSchema.h"

namespace ecc::geometry {

struct InstancedSnapshotData
{
  std::vector<MasterGeomRecord> master_geometries;
  std::vector<MasterLocalRectRecord> master_rects;
  std::vector<ViaMasterGeomRecord> via_geometries;
  std::vector<ViaLocalRectRecord> via_rects;
  std::vector<InstanceRecord> instances;
  std::vector<ViaInstanceRecord> via_instances;
  std::vector<WireSegmentRecord> wires;
  ShapeId wire_base_shape_id = 0;
  ShapeId via_base_shape_id = 0;
};

}  // namespace ecc::geometry
