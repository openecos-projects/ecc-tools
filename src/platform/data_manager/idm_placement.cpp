#include "idm_placement.h"

#include <boost/polygon/polygon.hpp>

#include "IdbArea.h"
#include "IdbBlockages.h"
#include "IdbDesign.h"
#include "IdbLayout.h"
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
  Region blocked;
  addHardBlockages(blocked, *design.get_blockage_list());
  Region occupied;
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
      }
      continue;
    }
    if (!validBox(inst->get_bounding_box())) {
      return usage;
    }
    const auto box = bounds(*inst->get_bounding_box());
    occupied.insert(box);
    if (master->is_block()) {
      auto* halo = inst->get_halo();
      blocked.insert(box);
      if (halo && !halo->is_soft() && validBox(halo->get_bounding_box())) {
        blocked.insert(bounds(*halo->get_bounding_box()));
      }
    } else if (fixed && !logical) {
      blocked.insert(box);
    }
  }
  available -= blocked;
  const double capacity = bp::area(available);
  if (macros_located && capacity > 0) {
    usage.std_cell_utilization = demand / capacity;
  }
  occupied &= die;
  usage.die_physical_occupancy = bp::area(occupied) / die_area;
  const double core_area = bp::area(core);
  if (core_area > 0) {
    occupied &= core;
    usage.core_physical_occupancy = bp::area(occupied) / core_area;
  }
  return usage;
}

}  // namespace idm
