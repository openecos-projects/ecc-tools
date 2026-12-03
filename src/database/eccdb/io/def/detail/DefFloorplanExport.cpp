// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <cstdint>
#include <string>
#include <vector>

#include "def/detail/DefExportWriter.h"
#include "design/constraint/model/ConstraintComponents.h"
#include "design/floorplan/model/FloorplanComponents.h"
#include "design/netlist/model/NetlistComponents.h"
#include "geometry/GeometryRegistry.h"

namespace eccdb::def_detail {

namespace {

void writeFloorplanRect(DefTextOutput& output, Rect rectangle)
{
  output << "\n  RECT ( " << rectangle.ll_x << ' ' << rectangle.ll_y << " ) ( " << rectangle.ur_x << ' ' << rectangle.ur_y << " )";
}

void writeFloorplanPolygons(DefTextOutput& output, const std::vector<std::vector<Point>>& polygons)
{
  for (const auto& polygon : polygons) {
    output << "\n  POLYGON";
    writePolygon(output, polygon);
  }
}

void writeFillOptions(DefTextOutput& output, uint32_t mask, bool has_mask, bool opc)
{
  if (has_mask)
    output << " + MASK " << mask;
  if (opc)
    output << " + OPC";
}

void writeSlotsAndFills(DefTextOutput& output, const DefNameCache& names, const DesignStore& design,
                        const DefFloorplanExtensions& extensions)
{
  if (!extensions.slots.empty()) {
    output << "SLOTS " << extensions.slots.size() << " ;\n";
    for (const auto& slot : extensions.slots) {
      output << "- LAYER " << names.layerInfo(slot.layer).name;
      for (const auto rect : slot.rectangles)
        writeFloorplanRect(output, rect);
      writeFloorplanPolygons(output, slot.polygons);
      output << " ;\n";
    }
    output << "END SLOTS\n\n";
  }

  const auto& storage = design.fillStorage();
  const auto fills = storage.fills();
  const auto count = fills.size() + extensions.polygon_fills.size() + extensions.via_fills.size();
  if (count == 0)
    return;
  output << "FILLS " << count << " ;\n";
  for (const auto id : fills) {
    const auto& fill = storage.fill(id);
    output << "- LAYER " << names.layerInfo(fill.layer).name;
    writeFillOptions(output, fill.mask, (fill.flags & DesignFillFlag::kHasMask) != 0u, (fill.flags & DesignFillFlag::kOpc) != 0u);
    for (const auto shape : fill.rectangles) {
      writeFloorplanRect(output, design.geometryRegistry().get<GeometryRectangle>(shape).rectangle);
    }
    if (const auto* polygons = design.designRegistry().registry().try_get<DesignLayerFillPolygons>(id.entity())) {
      writeFloorplanPolygons(output, polygons->polygons);
    }
    output << " ;\n";
  }
  for (const auto& fill : extensions.polygon_fills) {
    output << "- LAYER " << names.layerInfo(fill.layer).name;
    writeFillOptions(output, fill.mask, fill.mask != 0, fill.opc);
    writeFloorplanPolygons(output, fill.geometry.polygons);
    output << " ;\n";
  }
  for (const auto& fill : extensions.via_fills) {
    output << "- VIA " << (fill.tech_via ? names.viaName(fill.tech_via) : names.viaName(fill.design_via));
    if (fill.mask != 0) {
      output << " + MASK " << (fill.mask / 100) << ((fill.mask / 10) % 10) << (fill.mask % 10);
    }
    if (fill.opc)
      output << " + OPC";
    writePolygon(output, fill.origins);
    output << " ;\n";
  }
  output << "END FILLS\n\n";
}

}  // namespace

void writeFloorplanSections(DefTextOutput& output, const DesignStore& design, const DefNameCache& names,
                            const DefFloorplanExtensions& extensions, const std::vector<DesignInstanceId>& instances,
                            const std::vector<DesignRegionId>& regions, const entt::dense_map<uint64_t, std::string>& inline_region_names)
{
  const auto& constraints = design.constraintStorage();
  const auto& netlist = design.netlistStorage();
  const auto& geometry = design.geometryRegistry();
  const auto blockages = constraints.blockages();
  if (!blockages.empty()) {
    output << "BLOCKAGES " << blockages.size() << " ;\n";
    for (const auto id : blockages) {
      const auto& blockage = constraints.blockage(id);
      output << "- ";
      if (blockage.kind == DesignBlockageKind::kRouting) {
        output << "LAYER " << names.layerName(blockage.layer);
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
      for (const auto shape : blockage.rectangles) {
        const auto& rectangle = geometry.get<GeometryRectangle>(shape).rectangle;
        output << " RECT ( " << rectangle.ll_x << ' ' << rectangle.ll_y << " ) ( " << rectangle.ur_x << ' ' << rectangle.ur_y << " )";
      }
      for (const auto shape : blockage.polygons) {
        const auto& polygon = geometry.get<GeometryPolygon>(shape).points;
        output << " POLYGON";
        writePolygon(output, polygon);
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
      for (const auto shape : region.rectangles) {
        const auto& rectangle = geometry.get<GeometryRectangle>(shape).rectangle;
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
      for (const auto shape : netlist.instance(id).region_bounds) {
        const auto& rectangle = geometry.get<GeometryRectangle>(shape).rectangle;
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
