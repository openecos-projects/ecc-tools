#include "idm_placement.h"

#include <algorithm>
#include <boost/polygon/polygon.hpp>

#include "IdbArea.h"
#include "IdbBlockages.h"
#include "IdbDesign.h"
#include "IdbLayout.h"
#include "IdbPins.h"
#include "IdbRowGeometry.h"

namespace idm {
namespace {
namespace bp = boost::polygon;
using namespace boost::polygon::operators;
using Region = bp::polygon_90_set_data<int64_t>;
using Rect = bp::rectangle_data<int64_t>;

bool validBox(const idb::IdbRect* box)
{
  return box && box->get_low_x() < box->get_high_x() && box->get_low_y() < box->get_high_y();
}

Rect bounds(const idb::IdbRect& box)
{
  return {box.get_low_x(), box.get_low_y(), box.get_high_x(), box.get_high_y()};
}

bool dieRegion(idb::IdbDie& die, Region& region)
{
  if (!validBox(die.get_bounding_box())) {
    return false;
  }
  if (!die.is_polygon()) {
    region.insert(bounds(*die.get_bounding_box()));
    return true;
  }
  const auto& points = die.get_points();
  std::vector<bp::point_data<int64_t>> ring;
  auto* previous = points.back();
  for (auto* point : points) {
    if (point->get_x() != previous->get_x() && point->get_y() != previous->get_y()) {
      return false;
    }
    ring.emplace_back(point->get_x(), point->get_y());
    previous = point;
  }
  bp::polygon_90_data<int64_t> polygon;
  bp::set_points(polygon, ring.begin(), ring.end());
  region.insert(polygon);
  return true;
}

// A row with gaps is a set of sites. Collapse contiguous sites into one span.
void addRow(Region& rows, idb::IdbRow& row)
{
  auto* site = row.get_site();
  if (!site || !site->is_core_site() || site->get_width() <= 0 || site->get_height() <= 0) {
    return;
  }
  auto* origin = row.get_original_coordinate();
  auto [width, height, nx, ny, dx, dy] = idb::rowGeometry(row);
  if (dx <= width) {
    width += (nx - 1) * dx;
    nx = 1;
  }
  if (dy <= height) {
    height += (ny - 1) * dy;
    ny = 1;
  }
  for (int i = 0; i < nx; ++i) {
    for (int j = 0; j < ny; ++j) {
      const auto x = origin->get_x() + i * dx;
      const auto y = origin->get_y() + j * dy;
      rows.insert(Rect(x, y, x + width, y + height));
    }
  }
}

void addHardBlockages(Region& blocked, idb::IdbBlockageList& blockages)
{
  for (auto* blockage : blockages.get_blockage_list()) {
    auto* placement = dynamic_cast<idb::IdbPlacementBlockage*>(blockage);
    if (placement && !placement->is_soft() && !placement->is_partial()) {
      for (auto* box : placement->get_rect_list()) {
        if (validBox(box)) {
          blocked.insert(bounds(*box));
        }
      }
    }
  }
}

}  // namespace

uint64_t clippedCoreArea(idb::IdbLayout& layout)
{
  auto* box = layout.get_core()->get_bounding_box();
  Region die;
  if (!validBox(box)) {
    return 0;
  }
  if (!dieRegion(*layout.get_die(), die)) {
    return box->get_area();
  }
  die &= bounds(*box);
  return bp::area(die);
}

PlacementUsage placementUsage(idb::IdbLayout& layout, idb::IdbDesign& design)
{
  PlacementUsage usage;
  Region die;
  if (!dieRegion(*layout.get_die(), die)) {
    return usage;
  }
  const double die_area = bp::area(die);
  if (die_area <= 0) {
    return usage;
  }
  Region core;
  auto* core_box = layout.get_core()->get_bounding_box();
  if (validBox(core_box)) {
    core = die;
    core &= bounds(*core_box);
  }
  Region available;
  for (auto* row : layout.get_rows()->get_row_list()) {
    addRow(available, *row);
  }
  available &= core;
  const double row_area = bp::area(available);
  PlacementUsage measured;
  for (auto* pin : design.get_io_pin_list()->get_pin_list()) {
    if (!pin->get_term() || !pin->get_term()->is_placed()) {
      ++measured.unplaced_io_pins;
    }
  }
  Region blocked;
  addHardBlockages(blocked, *design.get_blockage_list());
  Region occupied;
  Region macro_region;
  Region cells;
  std::vector<std::pair<Rect, Rect>> macros;
  double placed_area = 0;
  Region fillers;
  uint64_t demand = 0;
  bool macros_located = true;
  for (auto* inst : design.get_instance_list()->get_instance_list()) {
    auto* master = inst->get_cell_master();
    const auto area = idb::masterArea(master);
    if (!area) {
      // An unknown footprint makes both demand and occupied area unreliable.
      return usage;
    }
    const bool logical = idb::isUtilizationInstance(*inst);
    if (logical && !master->is_block()) {
      demand += area;
    }
    const bool fixed = inst->is_fixed() || inst->is_cover();
    if (!fixed && !inst->is_placed()) {
      if (master->is_block()) {
        macros_located = false;
        ++measured.unplaced_macros;
      } else if (logical) {
        ++measured.unplaced_std_cells;
      }
      continue;
    }
    if (!validBox(inst->get_bounding_box())) {
      return usage;
    }
    const auto box = bounds(*inst->get_bounding_box());
    occupied.insert(box);
    if (logical && !master->is_block()) {
      cells.insert(box);
    }
    placed_area += bp::area(box);
    if (master->is_core_filler()) {
      ++measured.filler_count;
      fillers.insert(box);
    }
    if (master->is_block()) {
      auto* halo = inst->get_halo();
      blocked.insert(box);
      auto keepout = box;
      if (halo && !halo->is_soft() && validBox(halo->get_bounding_box())) {
        keepout = bounds(*halo->get_bounding_box());
        blocked.insert(keepout);
        bp::encompass(keepout, box);
      }
      macro_region.insert(box);
      macros.emplace_back(box, keepout);
    } else if (fixed && !logical && !master->is_core_filler()) {
      // Removable core spacers occupy sites but do not reduce cell capacity.
      blocked.insert(box);
    }
  }
  // Sweep on the hard keepout, ignoring touching edges. A body overlap
  // is reported separately from a conflict with another macro's halo.
  measured.placed_macros = macros.size();
  std::sort(macros.begin(), macros.end(), [](const auto& a, const auto& b) { return bp::xl(a.second) < bp::xl(b.second); });
  for (size_t i = 0; i < macros.size(); ++i) {
    const auto& [body, halo] = macros[i];
    for (size_t j = i + 1; j < macros.size() && bp::xl(macros[j].second) < bp::xh(halo); ++j) {
      const auto& [other, other_halo] = macros[j];
      if (bp::intersects(body, other, false)) {
        ++measured.macro_overlap_pairs;
      } else if (bp::intersects(halo, other, false) || bp::intersects(body, other_halo, false)) {
        ++measured.macro_halo_conflicts;
      }
    }
  }
  if (bp::area(core) > 0) {
    Region outside = cells;
    outside -= core;
    measured.std_cell_outside_core_area = bp::area(outside);
    cells &= core;
    if (row_area > 0) {
      Region off_row = cells;
      off_row -= available;
      measured.std_cell_off_row_area = bp::area(off_row);
    }
    cells &= blocked;
    measured.std_cell_blocked_area = bp::area(cells);
    macro_region -= core;
    measured.macro_outside_core_area = bp::area(macro_region);
  }
  measured.std_cell_demand_area = demand;
  fillers &= core;
  measured.filler_area = bp::area(fillers);
  available -= blocked;
  const double capacity = bp::area(available);
  if (macros_located && capacity > 0) {
    measured.std_cell_utilization = demand / capacity;
  }
  if (row_area > 0) {
    measured.row_area = row_area;
    if (macros_located) {
      measured.usable_row_area = capacity;
      available -= occupied;
      measured.uncovered_row_area = bp::area(available);
    }
  }
  const double union_area = bp::area(occupied);
  measured.overlap_excess_area = std::max(0.0, placed_area - union_area);
  occupied &= die;
  const double inside_die = bp::area(occupied);
  measured.outside_die_area = union_area - inside_die;
  measured.die_physical_occupancy = inside_die / die_area;
  const double core_area = bp::area(core);
  if (core_area > 0) {
    occupied &= core;
    measured.core_physical_occupancy = bp::area(occupied) / core_area;
  }
  return measured;
}

}  // namespace idm
