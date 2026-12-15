#pragma once

#include <cstdint>
#include <optional>

namespace idb {
class IdbLayout;
class IdbDesign;
}  // namespace idb

namespace idm {

struct PlacementUsage
{
  std::optional<double> std_cell_utilization;
  std::optional<double> core_physical_occupancy;
  std::optional<double> die_physical_occupancy;
};

uint64_t clippedCoreArea(idb::IdbLayout& layout);
PlacementUsage placementUsage(idb::IdbLayout& layout, idb::IdbDesign& design);

}  // namespace idm
