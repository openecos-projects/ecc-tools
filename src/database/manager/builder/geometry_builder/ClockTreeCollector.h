#pragma once

#include <optional>
#include <span>
#include <string>

#include "ClockTreeSnapshot.h"
#include "GeometrySnapshotSchema.h"

namespace idb {
class IdbDesign;
class IdbLayout;
}  // namespace idb

namespace ecc::geometry {

class GeometryStore;

struct ClockTreeCollectOptions
{
  ClockTreeStage stage = ClockTreeStage::kUnknown;
  ClockTreeAnalysisSource analysis_source = ClockTreeAnalysisSource::kNone;
  std::string timing_unavailable_reason = "timing analysis was not requested";
  std::string rc_corner = "";
  std::string liberty_corner = "";
  double temperature_c = 0.0;
};

// An engaged span (even when empty) selects the v2 virtual owner address space.
std::optional<ClockTreeSnapshot> collect_clock_tree_snapshot(idb::IdbDesign& design, idb::IdbLayout& layout, const GeometryStore& store,
                                                             const ClockTreeCollectOptions& options,
                                                             std::optional<std::span<const InstanceRecord>> instances = std::nullopt);

}  // namespace ecc::geometry
