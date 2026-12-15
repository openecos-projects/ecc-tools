#pragma once

#include <cstdint>
#include <limits>

#include "IdbInstance.h"

namespace idb {

inline uint64_t masterArea(const IdbCellMaster* master)
{
  // Missing LEF dimensions are initialized to -1 in unsigned fields.
  constexpr auto unset = std::numeric_limits<uint32_t>::max();
  if (master == nullptr || master->get_width() == unset || master->get_height() == unset) {
    return 0;
  }
  return static_cast<uint64_t>(master->get_width()) * master->get_height();
}

inline double areaMicrons(uint64_t area, int dbu)
{
  return dbu > 0 ? static_cast<double>(area) / dbu / dbu : 0.0;
}

// Count design demand even before placement. SOURCE describes provenance,
// so only DIST unconditionally identifies a physical-only instance.
inline bool isUtilizationInstance(IdbInstance& inst, const std::string& io_corner = {})
{
  auto* master = inst.get_cell_master();
  if (inst.is_physical() || master == nullptr || master->is_pad() || master->is_cover() || master->is_ring() || master->is_endcap()
      || master->is_core_filler() || master->get_type() == CellMasterType::kCoreAntenaCell
      || master->get_type() == CellMasterType::kCoreWelltap) {
    return false;
  }
  const auto* site = master->get_site();
  if ((site && site->get_site_class() == IdbSiteClass::kCorner) || (!io_corner.empty() && master->get_name() == io_corner)) {
    return false;
  }
  // Some libraries use plain CORE for decaps with only power/ground pins.
  return master->get_type() != CellMasterType::kCore || master->is_logic() || master->get_term_list().empty();
}

inline uint64_t utilizationArea(IdbInstanceList* instances, const std::string& io_corner = {})
{
  uint64_t area = 0;
  if (instances != nullptr) {
    for (auto* inst : instances->get_instance_list()) {
      if (isUtilizationInstance(*inst, io_corner)) {
        area += masterArea(inst->get_cell_master());
      }
    }
  }
  return area;
}

inline double areaRatio(double demand, double capacity)
{
  return capacity > 0 ? demand / capacity : 0.0;
}

}  // namespace idb
