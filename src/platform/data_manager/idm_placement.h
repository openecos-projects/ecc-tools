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
  uint64_t unplaced_std_cells = 0;
  uint64_t unplaced_macros = 0;
  uint64_t placed_macros = 0;
  uint64_t filler_count = 0;
  uint64_t unplaced_io_pins = 0;
  uint64_t macro_overlap_pairs = 0;
  uint64_t macro_halo_conflicts = 0;
  std::optional<double> std_cell_demand_area;
  std::optional<double> row_area;
  std::optional<double> usable_row_area;
  std::optional<double> filler_area;
  std::optional<double> overlap_excess_area;
  std::optional<double> outside_die_area;
  std::optional<double> macro_outside_core_area;
  std::optional<double> std_cell_outside_core_area;
  std::optional<double> std_cell_blocked_area;
  std::optional<double> std_cell_off_row_area;
  std::optional<double> uncovered_row_area;
  std::optional<double> std_cell_utilization;
  std::optional<double> core_physical_occupancy;
  std::optional<double> die_physical_occupancy;
};

uint64_t clippedCoreArea(idb::IdbLayout& layout);
PlacementUsage placementUsage(idb::IdbLayout& layout, idb::IdbDesign& design);

}  // namespace idm
