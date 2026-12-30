#include "def/detail/DefExportWriter.h"

#include <algorithm>
#include <tuple>

#include "design/constraint/model/ConstraintComponents.h"
#include "design/fill/model/FillComponents.h"
#include "design/floorplan/model/FloorplanComponents.h"
#include "design/global/model/DesignGlobalComponents.h"
#include "design/netlist/model/NetlistComponents.h"
#include "library/site/model/SiteComponents.h"
#include "tech/layer/TechLayerTypes.h"

namespace eccdb::def_detail {
namespace {
void writeFloorplanRect(DefTextOutput& output, Rect rectangle)
{
  output << "\n  RECT ( " << rectangle.ll_x << ' ' << rectangle.ll_y << " ) ( "
         << rectangle.ur_x << ' ' << rectangle.ur_y << " )";
}

void writeFloorplanGeometry(DefTextOutput& output, const PlanarGeometry& geometry)
{
  for (const auto rect : geometry.rects) writeFloorplanRect(output, rect);
  for (const auto& polygon : geometry.polygons) {
    output << "\n  POLYGON";
    writePolygon(output, polygon.points);
  }
}

void writeFillOptions(DefTextOutput& output, uint32_t mask, bool has_mask, bool opc)
{
  if (has_mask) output << " + MASK " << mask;
  if (opc) output << " + OPC";
}

void writeSlotsAndFills(DefTextOutput& output, const DefNameCache& names, const DesignStore& design,
                        const DefFloorplanExtensions& extensions)
{

  if (!extensions.slots.empty()) {
    output << "SLOTS " << extensions.slots.size() << " ;\n";
    for (const auto& slot : extensions.slots) {
      output << "- LAYER " << names.layerInfo(slot.layer).name;
      writeFloorplanGeometry(output, slot.geometry);
      output << " ;\n";
    }
    output << "END SLOTS\n\n";
  }

  const auto& storage = design.fillStorage();
  const auto fills = storage.fills();
  if (fills.empty()) return;
  output << "FILLS " << fills.size() << " ;\n";
  for (const auto id : fills) {
    const auto& fill = storage.fill(id);
    const bool opc = (fill.flags & DesignFillFlag::kOpc) != 0;
    if (fill.isVia()) {
      output << "- VIA " << (fill.tech_via ? names.viaName(fill.tech_via) : names.viaName(fill.design_via));
      if (fill.mask != 0) {
        output << " + MASK " << (fill.mask / 100) << ((fill.mask / 10) % 10) << (fill.mask % 10);
      }
      if (opc) output << " + OPC";
      writePolygon(output, fill.origins);
    } else {
      output << "- LAYER " << names.layerInfo(fill.layer).name;
      writeFillOptions(output, fill.mask, (fill.flags & DesignFillFlag::kHasMask) != 0u, opc);
      writeFloorplanGeometry(output, fill.geometry);
    }
    output << " ;\n";
  }
  output << "END FILLS\n\n";
}
}  // namespace

void writeFloorplanGrid(DefTextOutput& output, const DesignStore& design, const DefNameCache& names)
{
  const auto& floorplan = design.floorplanStorage();
  const auto& library = design.libraryRegistry().registry();
  for (const auto id : floorplan.rows()) {
    const auto& row = floorplan.row(id);
    const auto& site = library.get<const LibrarySite>(row.site.entity());
    output << "ROW " << row.name << ' ' << site.name << ' ' << row.origin.x << ' ' << row.origin.y << ' '
           << orientationName(row.orientation);
    if ((row.flags & DesignRowFlag::kHasDo) != 0u) {
      output << " DO " << row.repeat_count_x << " BY " << row.repeat_count_y;
      if ((row.flags & DesignRowFlag::kHasStep) != 0u) {
        output << " STEP " << row.step_x << ' ' << row.step_y;
      }
    }
    writeProperties(output, row.properties);
    output << " ;\n";
  }
  auto track_grids = floorplan.trackGrids();
  const auto track_key = [&](DesignTrackGridId id) {
    const auto& grid = floorplan.trackGrid(id);
    std::string layers;
    for (const auto layer : grid.layers) {
      layers.append(names.layerName(layer));
      layers.push_back('\0');
    }
    return std::tuple{std::move(layers), static_cast<uint8_t>(grid.axis), grid.start, grid.track_count, grid.step, grid.flags, grid.mask};
  };
  std::sort(track_grids.begin(), track_grids.end(), [&](DesignTrackGridId lhs, DesignTrackGridId rhs) {
    return track_key(lhs) < track_key(rhs);
  });
  for (const auto id : track_grids) {
    const auto& grid = floorplan.trackGrid(id);
    output << "TRACKS " << axisName(grid.axis) << ' ' << grid.start << " DO " << grid.track_count << " STEP " << grid.step;
    if ((grid.flags & DesignTrackGridFlag::kHasMask) != 0u) {
      output << " MASK " << grid.mask;
      if ((grid.flags & DesignTrackGridFlag::kSameMask) != 0u) {
        output << " SAMEMASK";
      }
    }
    if (!grid.layers.empty()) {
      output << " LAYER";
      for (const auto layer : grid.layers) {
        output << ' ' << names.layerName(layer);
      }
    }
    output << " ;\n";
  }
  auto gcell_grids = floorplan.gcellGrids();
  std::sort(gcell_grids.begin(), gcell_grids.end(), [&](DesignGCellGridId lhs, DesignGCellGridId rhs) {
    const auto& left = floorplan.gcellGrid(lhs);
    const auto& right = floorplan.gcellGrid(rhs);
    return std::tie(left.axis, left.start, left.line_count, left.step) < std::tie(right.axis, right.start, right.line_count, right.step);
  });
  for (const auto id : gcell_grids) {
    const auto& grid = floorplan.gcellGrid(id);
    output << "GCELLGRID " << axisName(grid.axis) << ' ' << grid.start << " DO " << grid.line_count << " STEP " << grid.step << " ;\n";
  }
  output << '\n';

}

void writeFloorplanSections(DefTextOutput& output, const DefNameCache& names, const DesignStore& design,
                            const DefFloorplanExtensions& extensions, const std::vector<DesignInstanceId>& instances,
                            const std::vector<DesignRegionId>& regions,
                            const entt::dense_map<uint64_t, std::string>& inline_region_names)
{
  const auto& constraints = design.constraintStorage();
  const auto& netlist = design.netlistStorage();
  const auto blockages = constraints.blockages();
  if (!blockages.empty()) {
    output << "BLOCKAGES " << blockages.size() << " ;\n";
    for (const auto id : blockages) {
      const auto& blockage = constraints.blockage(id);
      output << "- ";
      if (blockage.kind == DesignBlockageKind::kRouting) {
        output << "LAYER " << names.layerInfo(blockage.layer).name;
      } else {
        output << "PLACEMENT";
      }
      if ((blockage.flags & DesignBlockageFlag::kSoft) != 0u) {
        output << " + SOFT";
      }
      if ((blockage.flags & DesignBlockageFlag::kPushdown) != 0u) {
        output << " + PUSHDOWN";
      }
      if ((blockage.flags & DesignBlockageFlag::kHasPartial) != 0u) {
        output << " + PARTIAL " << blockage.partial;
      }
      if ((blockage.flags & DesignBlockageFlag::kHasComponent) != 0u) {
        output << " + COMPONENT " << netlist.instance(blockage.component).name;
      }
      if ((blockage.flags & DesignBlockageFlag::kSlots) != 0u) {
        output << " + SLOTS";
      }
      if ((blockage.flags & DesignBlockageFlag::kFills) != 0u) {
        output << " + FILLS";
      }
      if ((blockage.flags & DesignBlockageFlag::kExceptPgNet) != 0u) {
        output << " + EXCEPTPGNET";
      }
      if ((blockage.flags & DesignBlockageFlag::kHasSpacing) != 0u) {
        output << " + SPACING " << blockage.spacing;
      }
      if ((blockage.flags & DesignBlockageFlag::kHasDesignRuleWidth) != 0u) {
        output << " + DESIGNRULEWIDTH " << blockage.design_rule_width;
      }
      if ((blockage.flags & DesignBlockageFlag::kHasMask) != 0u) {
        output << " + MASK " << blockage.mask;
      }
      for (const auto rectangle : blockage.geometry.rects) {
        output << " RECT ( " << rectangle.ll_x << ' ' << rectangle.ll_y << " ) ( " << rectangle.ur_x << ' ' << rectangle.ur_y << " )";
      }
      for (const auto& polygon : blockage.geometry.polygons) {
        output << " POLYGON";
        writePolygon(output, polygon.points);
      }
      output << " ;\n";
    }
    output << "END BLOCKAGES\n\n";
  }

  writeSlotsAndFills(output, names, design, extensions);

  if (!regions.empty() || !inline_region_names.empty()) {
    output << "REGIONS " << regions.size() + inline_region_names.size() << " ;\n";
    for (const auto id : regions) {
      const auto& region = constraints.region(id);
      output << "- " << region.name;
      for (const auto rectangle : region.rectangles) {
        output << " ( " << rectangle.ll_x << ' ' << rectangle.ll_y << " ) ( " << rectangle.ur_x << ' ' << rectangle.ur_y << " )";
      }
      output << " + TYPE " << (region.type == DesignRegionType::kFence ? "FENCE" : "GUIDE");
      writeObjectProperties(output, design, id.entity());
      output << " ;\n";
    }
    for (const auto id : instances) {
      const auto found = inline_region_names.find(id.packed());
      if (found == inline_region_names.end()) {
        continue;
      }
      output << "- " << found->second;
      for (const auto rectangle : netlist.instance(id).region_bounds) {
        output << " ( " << rectangle.ll_x << ' ' << rectangle.ll_y << " ) ( " << rectangle.ur_x << ' ' << rectangle.ur_y << " )";
      }
      output << " + TYPE FENCE ;\n";
    }
    output << "END REGIONS\n\n";
  }

  const auto groups = constraints.groups();
  if (!groups.empty()) {
    output << "GROUPS " << groups.size() << " ;\n";
    for (const auto id : groups) {
      const auto& group = constraints.group(id);
      output << "- " << group.name;
      for (const auto instance : group.instances) {
        output << ' ' << netlist.instance(instance).name;
      }
      if ((group.flags & DesignGroupFlag::kHasRegion) != 0u) {
        output << "\n  + REGION " << constraints.region(group.region).name;
      }
      writeObjectProperties(output, design, id.entity());
      output << " ;\n";
    }
    output << "END GROUPS\n\n";
  }

}

}  // namespace eccdb::def_detail
