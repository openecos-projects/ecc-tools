// SPDX-License-Identifier: MulanPSL-2.0
#include "bindings.h"
#include "design/DesignStore.h"
#include "geometry/PhysicalDesignService.h"
#include <boost/polygon/polygon.hpp>

namespace python_interface::sdk {
namespace {
using namespace eccdb;
namespace bp = boost::polygon;
using namespace boost::polygon::operators;
using Region = bp::polygon_90_set_data<int64_t>;
using Box = bp::rectangle_data<int64_t>;

Box box(Rect r) { return {r.ll_x, r.ll_y, r.ur_x, r.ur_y}; }

void addBoundary(Region& region, std::span<const Point> points)
{
  if (points.size() == 2) {
    region.insert(box(pointBounds(points)));
    return;
  }
  std::vector<bp::point_data<int64_t>> ring;
  for (auto p : points) ring.emplace_back(p.x, p.y);
  bp::polygon_90_data<int64_t> polygon;
  bp::set_points(polygon, ring.begin(), ring.end());
  region.insert(polygon);
}

// Count sites, not gaps in the row envelope. Coalesce adjacent/overlapping sites.
void addRow(Region& rows, const DesignRow& row, const LibrarySite& site)
{
  if (site.site_class != LibrarySiteClass::kCore) return;
  int64_t w = site.width, h = site.height;
  if (isQuarterTurnOrientation(row.orientation)) std::swap(w, h);
  auto nx = row.repeat_count_x, ny = row.repeat_count_y;
  const int64_t dx = row.flags & DesignRowFlag::kHasStep ? row.step_x : w;
  const int64_t dy = row.flags & DesignRowFlag::kHasStep ? row.step_y : h;
  if (dx <= w) {
    w += (nx - 1) * dx;
    nx = 1;
  }
  if (dy <= h) {
    h += (ny - 1) * dy;
    ny = 1;
  }
  for (uint32_t i = 0; i < nx; ++i) {
    for (uint32_t j = 0; j < ny; ++j) {
      const auto x = row.origin.x + i * dx, y = row.origin.y + j * dy;
      rows.insert(Box{x, y, x+w, y+h});
    }
  }
}

using Macro = std::pair<Box, Box>;
void conflicts(std::vector<Macro>& macros, py::dict& layout)
{
  size_t overlaps = 0, conflicts = 0;
  std::ranges::sort(macros, {}, [](const Macro& m) { return bp::xl(m.second); });
  for (size_t i = 0; i < macros.size(); ++i) {
    const auto& [body, halo] = macros[i];
    for (size_t j = i+1; j < macros.size() && bp::xl(macros[j].second) < bp::xh(halo); ++j) {
      const auto& [other, keepout] = macros[j];
      if (bp::intersects(body, other, false)) ++overlaps;
      else if (bp::intersects(halo, other, false) || bp::intersects(body, keepout, false)) ++conflicts;
    }
  }
  layout["macro_overlap_pairs"] = overlaps;
  layout["macro_halo_conflicts"] = conflicts;
}
}  // namespace

py::dict placementUsage(Database& database)
{
  const PhysicalDesignService physical(database.context());
  const auto& design = physical.design();
  py::dict layout;
  layout["utilization_schema_version"] = 1;
  for (auto key : {"die_usage", "core_usage", "row_area", "usable_row_area", "uncovered_row_area", "std_cell_utilization",
                   "core_physical_occupancy", "die_physical_occupancy", "std_cell_off_row_area", "std_cell_blocked_area",
                   "std_cell_outside_core_area", "std_cell_demand_area", "macro_outside_core_area", "filler_area",
                   "overlap_excess_area", "outside_die_area"}) layout[key] = py::none();
  Region die, core, rows, blocked, occupied, cells, bodies, fillers;
  if (physical.hasDieArea()) addBoundary(die, physical.dieBoundary());
  physical.forEachRow([&](auto, const auto& row) { addRow(rows, row, physical.site(row.site)); });
  Box extent;
  if (physical.hasCoreArea()) {
    addBoundary(core, design.floorplanStorage().coreBoundary());
    extent = box(physical.coreBounds());
  } else if (bp::extents(extent, rows)) {
    core.insert(extent);
  } else {
    extent = physical.hasDieArea() ? box(physical.dieBounds()) : Box{0,0,0,0};
    core = die;
  }
  if (physical.hasDieArea()) core &= die;
  const double dbu = physical.hasDesignInfo() ? physical.databaseUnitsPerMicron() : 1;
  const auto area = [dbu](const Region& region) { return bp::area(region) / (dbu * dbu); };
  const double da = area(die), ca = area(core);
  layout["die_area"] = da;
  layout["core_area"] = ca;
  layout["core_bounding_width"] = bp::delta(extent, bp::HORIZONTAL) / dbu;
  layout["core_bounding_height"] = bp::delta(extent, bp::VERTICAL) / dbu;
  rows &= core;
  const double row_area = area(rows);
  if (row_area > 0) layout["row_area"] = row_area;
  for (auto id : design.constraintStorage().blockages()) {
    const auto& b = design.constraintStorage().blockage(id);
    if (b.kind != DesignBlockageKind::kPlacement || b.flags & (DesignBlockageFlag::kSoft | DesignBlockageFlag::kHasPartial)) continue;
    for (auto r : b.geometry.rects) blocked.insert(box(r));
    for (const auto& p : b.geometry.polygons) addBoundary(blocked, p.points);
  }
  std::vector<Macro> macros;
  size_t missing_macros = 0, unplaced = 0, filler_count = 0, missing_io = 0;
  double demand = 0, logical = 0, placed = 0;
  bool valid = true;
  physical.forEachBlockTerm([&](auto id, const auto&) {
    bool placed = false;
    physical.forEachBlockPin(id, [&](auto, const auto& pin) { placed |= pin.placement_status != DesignPlacementStatus::kUnplaced; });
    if (!placed) ++missing_io;
  });
  physical.forEachInstance([&](auto, const auto& inst, auto) {
    using Type = LibraryCellMasterType;
    const auto& master = physical.master(inst.master);
    int64_t w = master.width, h = master.height;
    if (w <= 0 || h <= 0) { valid = false; return; }
    const auto type = master.type;
    const bool macro = type >= Type::kBlock && type <= Type::kBlockSoft;
    const bool filler = master.core_filler || type == Type::kCoreSpacer;
    const bool cell = !filler && inst.source != DesignInstanceSource::kDist &&
                      (type == Type::kNone || (type >= Type::kCore && type <= Type::kCoreTieLow));
    const double size = double(w) * h / (dbu * dbu);
    if (cell) demand += size;
    if (cell || macro) logical += size;
    if (inst.placement_status == DesignPlacementStatus::kUnplaced) {
      if (macro) ++missing_macros;
      if (cell) ++unplaced;
      return;
    }
    if (isQuarterTurnOrientation(inst.orientation)) std::swap(w, h);
    const int64_t x = inst.origin.x, y = inst.origin.y;
    Box body{x, y, x+w, y+h};
    occupied.insert(body);
    placed += size;
    if (cell) cells.insert(body);
    if (filler) { ++filler_count; fillers.insert(body); }
    if (macro) {
      auto keepout = body;
      if ((inst.flags & DesignInstanceFlag::kHasHalo) && !(inst.flags & DesignInstanceFlag::kHaloSoft)) {
        const auto& halo = inst.halo;
        bp::encompass(keepout, Box{x-halo.left, y-halo.bottom, x+w+halo.right, y+h+halo.top});
      }
      bodies.insert(body);
      blocked.insert(keepout);
      macros.emplace_back(body, keepout);
    } else if (!cell && !filler && inst.placement_status != DesignPlacementStatus::kPlaced) {
      blocked.insert(body);
    }
  });
  if (!valid) return layout;
  conflicts(macros, layout);
  layout["placed_macros"] = macros.size();
  layout["unplaced_macros"] = missing_macros;
  layout["unplaced_std_cells"] = unplaced;
  layout["unplaced_io_pins"] = missing_io;
  layout["filler_count"] = filler_count;
  layout["std_cell_demand_area"] = demand;
  layout["overlap_excess_area"] = std::max(0., placed - area(occupied));
  if (da > 0) {
    layout["die_usage"] = logical / da;
    layout["die_physical_occupancy"] = area(occupied & die) / da;
    layout["outside_die_area"] = area(occupied - die);
  }
  if (ca > 0) {
    layout["core_usage"] = logical / ca;
    layout["core_physical_occupancy"] = area(occupied & core) / ca;
    layout["std_cell_outside_core_area"] = area(cells - core);
    layout["macro_outside_core_area"] = area(bodies - core);
    layout["filler_area"] = area(fillers & core);
    cells &= core;
    layout["std_cell_blocked_area"] = area(cells & blocked);
    if (row_area > 0) layout["std_cell_off_row_area"] = area(cells - rows);
  }
  if (!missing_macros && row_area > 0) {
    rows -= blocked;
    const auto capacity = area(rows);
    layout["usable_row_area"] = capacity;
    layout["uncovered_row_area"] = area(rows - occupied);
    if (capacity > 0) layout["std_cell_utilization"] = demand / capacity;
  }
  return layout;
}
}  // namespace python_interface::sdk
