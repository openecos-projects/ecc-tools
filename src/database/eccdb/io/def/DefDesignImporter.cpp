// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "def/DefDesignImporter.h"

#include <algorithm>
#include <cstdio>
#include <entt/container/dense_map.hpp>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "def/detail/DefImportContext.h"
#include "def/detail/DefParserMutex.h"
#include "def/detail/GzipDef.h"
#include "defiBlockage.hpp"
#include "defiFill.hpp"
#include "defiGroup.hpp"
#include "defiPinProp.hpp"
#include "defiProp.hpp"
#include "defiRegion.hpp"
#include "defiRowTrack.hpp"
#include "defiSlot.hpp"
#include "defrReader.hpp"
#include "design/constraint/model/ConstraintComponents.h"
#include "design/fill/model/FillComponents.h"
#include "design/floorplan/model/FloorplanComponents.h"
#include "design/global/model/DesignGlobalComponents.h"
#include "design/netlist/model/NetlistComponents.h"
#include "design/non_default_rule/component/NonDefaultRuleComponents.h"
#include "design/routing/component/RoutingComponents.h"
#include "design/via/component/ViaComponents.h"
#include "library/cell_master/model/CellMasterComponents.h"
#include "library/site/model/SiteComponents.h"
#include "tech/common/TechLayerTypes.h"
#include "tech/non_default_rule/model/NonDefaultRuleComponents.h"
#include "tech/via_master/model/ViaMasterComponents.h"
#include "tech/via_rule_generate/model/ViaRuleGenerateComponents.h"

namespace eccdb {

namespace {

using namespace LefDefParser;
using namespace def_detail;

DesignAxis axis(const char* value)
{
  const auto name = upper(requiredText(value, "DEF axis"));
  if (name == "X") {
    return DesignAxis::kX;
  }
  if (name == "Y") {
    return DesignAxis::kY;
  }
  throw std::runtime_error("unsupported DEF axis: " + name);
}

DesignRegionType regionType(const char* value)
{
  const auto name = upper(requiredText(value, "REGION TYPE"));
  if (name == "FENCE") {
    return DesignRegionType::kFence;
  }
  if (name == "GUIDE") {
    return DesignRegionType::kGuide;
  }
  throw std::runtime_error("unsupported REGION TYPE: " + name);
}

template <typename Id, typename Component>
entt::dense_map<std::string, Id> componentNameMap(const auto& registry)
{
  entt::dense_map<std::string, Id> result;
  const auto view = registry.template view<const Component>();
  for (const auto entity : view) {
    result.emplace(view.template get<const Component>(entity).name, Id{entity});
  }
  return result;
}

bool globMatches(std::string_view pattern, std::string_view value)
{
  std::size_t pattern_index = 0;
  std::size_t value_index = 0;
  std::size_t star = std::string_view::npos;
  std::size_t restart = 0;
  while (value_index < value.size()) {
    if (pattern_index < pattern.size() && (pattern[pattern_index] == '?' || pattern[pattern_index] == value[value_index])) {
      ++pattern_index;
      ++value_index;
    } else if (pattern_index < pattern.size() && pattern[pattern_index] == '*') {
      star = pattern_index++;
      restart = value_index;
    } else if (star != std::string_view::npos) {
      pattern_index = star + 1u;
      value_index = ++restart;
    } else {
      return false;
    }
  }
  while (pattern_index < pattern.size() && pattern[pattern_index] == '*') {
    ++pattern_index;
  }
  return pattern_index == pattern.size();
}

void ensureEmptyTarget(const DesignStore& design)
{
  if (design.globalStorage().hasInfo() || design.globalStorage().hasDieArea() || design.floorplanStorage().hasCoreArea()
      || design.floorplanStorage().rowCount() != 0u || design.floorplanStorage().trackGridCount() != 0u
      || design.floorplanStorage().gcellGridCount() != 0u || design.netlistStorage().instanceCount() != 0u
      || design.netlistStorage().ioPinCount() != 0u || design.netlistStorage().netCount() != 0u || design.routingStorage().viaCount() != 0u
      || design.routingStorage().nonDefaultRuleCount() != 0u || design.routingStorage().wireCount() != 0u
      || design.constraintStorage().regionCount() != 0u || design.constraintStorage().groupCount() != 0u
      || design.constraintStorage().blockageCount() != 0u || design.fillStorage().fillCount() != 0u) {
    throw std::logic_error("direct DEF importer requires an empty DesignStore");
  }
}

template <typename Component>
void appendEntities(const DesignRegistry::registry_type& registry, std::vector<DesignEntity>& entities)
{
  const auto view = registry.view<const Component>();
  for (const auto entity : view) {
    entities.push_back(entity);
  }
}

void rollbackImport(DesignStore& design) noexcept
{
  try {
    auto& registry = design.designRegistry().registry();
    std::vector<DesignEntity> entities;
    appendEntities<DesignRow>(registry, entities);
    appendEntities<DesignTrackGrid>(registry, entities);
    appendEntities<DesignGCellGrid>(registry, entities);
    appendEntities<DesignVia>(registry, entities);
    appendEntities<DesignNonDefaultRule>(registry, entities);
    appendEntities<DesignInstance>(registry, entities);
    appendEntities<DesignInstanceTerm>(registry, entities);
    appendEntities<DesignBlockTerm>(registry, entities);
    appendEntities<DesignBlockPin>(registry, entities);
    appendEntities<DesignNet>(registry, entities);
    appendEntities<DesignWire>(registry, entities);
    appendEntities<DesignRegion>(registry, entities);
    appendEntities<DesignGroup>(registry, entities);
    appendEntities<DesignBlockage>(registry, entities);
    appendEntities<DesignFill>(registry, entities);
    std::sort(entities.begin(), entities.end(),
              [](DesignEntity lhs, DesignEntity rhs) { return entt::to_integral(lhs) < entt::to_integral(rhs); });
    entities.erase(std::unique(entities.begin(), entities.end()), entities.end());
    for (const auto entity : entities) {
      if (entity != design.rootId().entity() && registry.valid(entity)) {
        registry.destroy(entity);
      }
    }
    design.geometryRegistry().registry().clear();
    design.designRegistry().markGeometryChanged();
    if (registry.valid(design.rootId().entity())) {
      registry.remove<DefFloorplanExtensions>(design.rootId().entity());
      registry.remove<DesignInfo>(design.rootId().entity());
      registry.remove<DesignDieArea>(design.rootId().entity());
    }
    design.netlistStorage().rebuildNameIndexes();
    design.netlistStorage().rebuildSpecialNetWildcards();
    design.netlistStorage().validateRestoredInstancePins();
    design.routingStorage().rebuildWireIndex();
  } catch (...) {
  }
}

void setDirectInfo(DirectContext& context)
{
  if (!context.design_name.empty() && context.database_units_per_micron > 0) {
    context.design.globalStorage().setInfo(DesignInfo{.name = context.design_name,
                                                      .database_units_per_micron = context.database_units_per_micron,
                                                      .divider_character = context.divider_character,
                                                      .bus_bit_characters = context.bus_bit_characters});
  }
}

int directDesignCallback(defrCallbackType_e type, const char* value, defiUserData user_data) noexcept
{
  return directGuardedCallback(user_data, [&](DirectContext& context) {
    if (type != defrDesignStartCbkType)
      throw std::runtime_error("invalid SI2 DESIGN callback");
    context.design_name = requiredText(value, "DESIGN name");
    setDirectInfo(context);
  });
}

int directDividerCallback(defrCallbackType_e type, const char* value, defiUserData user_data) noexcept
{
  return directGuardedCallback(user_data, [&](DirectContext& context) {
    if (type != defrDividerCbkType)
      throw std::runtime_error("invalid SI2 DIVIDERCHAR callback");
    context.divider_character = requiredText(value, "DIVIDERCHAR");
    setDirectInfo(context);
  });
}

int directBusBitCallback(defrCallbackType_e type, const char* value, defiUserData user_data) noexcept
{
  return directGuardedCallback(user_data, [&](DirectContext& context) {
    if (type != defrBusBitCbkType)
      throw std::runtime_error("invalid SI2 BUSBITCHARS callback");
    context.bus_bit_characters = requiredText(value, "BUSBITCHARS");
    setDirectInfo(context);
  });
}

int directUnitsCallback(defrCallbackType_e type, double value, defiUserData user_data) noexcept
{
  return directGuardedCallback(user_data, [&](DirectContext& context) {
    if (type != defrUnitsCbkType)
      throw std::runtime_error("invalid SI2 UNITS callback");
    context.database_units_per_micron = exactInt32(value, "DEF database units");
    setDirectInfo(context);
  });
}

int directDieAreaCallback(defrCallbackType_e type, defiBox* source, defiUserData user_data) noexcept
{
  return directGuardedCallback(user_data, [&](DirectContext& context) {
    if (type != defrDieAreaCbkType || source == nullptr)
      throw std::runtime_error("invalid SI2 DIEAREA callback");
    const auto raw = source->getPoint();
    if (raw.numPoints < 2 || raw.x == nullptr || raw.y == nullptr)
      throw std::runtime_error("DIEAREA requires at least two points");
    DesignDieAreaInput area;
    area.boundary.reserve(static_cast<std::size_t>(raw.numPoints));
    for (int index = 0; index < raw.numPoints; ++index)
      area.boundary.push_back(Point{raw.x[index], raw.y[index]});
    context.design.globalStorage().setDieArea(std::move(area));
  });
}

int directRowCallback(defrCallbackType_e type, defiRow* source, defiUserData user_data) noexcept
{
  return directGuardedCallback(user_data, [&](DirectContext& context) {
    if (type != defrRowCbkType || source == nullptr)
      throw std::runtime_error("invalid SI2 ROW callback");
    const auto site_name = requiredText(source->macro(), "ROW site");
    const auto site = context.sites.find(site_name);
    if (site == context.sites.end())
      throw std::runtime_error("ROW references an unknown Library SITE: " + site_name);
    DesignRow row{.name = requiredText(source->name(), "ROW name"),
                  .site = site->second,
                  .origin = {exactInt32(source->x(), "ROW x"), exactInt32(source->y(), "ROW y")},
                  .orientation = orientation(source->orientStr())};
    if (source->hasDo()) {
      row.flags |= DesignRowFlag::kHasDo;
      row.repeat_count_x = exactUint32(source->xNum(), "ROW DO count");
      row.repeat_count_y = exactUint32(source->yNum(), "ROW BY count");
      if (source->hasDoStep()) {
        row.flags |= DesignRowFlag::kHasStep;
        row.step_x = exactInt32(source->xStep(), "ROW STEP x");
        row.step_y = exactInt32(source->yStep(), "ROW STEP y");
      }
    }
    row.properties = readProperties(*source);
    static_cast<void>(context.design.floorplanStorage().createRow(std::move(row)));
  });
}

int directTrackCallback(defrCallbackType_e type, defiTrack* source, defiUserData user_data) noexcept
{
  return directGuardedCallback(user_data, [&](DirectContext& context) {
    if (type != defrTrackCbkType || source == nullptr)
      throw std::runtime_error("invalid SI2 TRACKS callback");
    DesignTrackGrid grid{.axis = axis(source->macro()),
                         .start = exactInt32(source->x(), "TRACKS start"),
                         .track_count = exactUint32(source->xNum(), "TRACKS count"),
                         .step = exactInt32(source->xStep(), "TRACKS step")};
    if (source->firstTrackMask() != 0) {
      grid.flags |= DesignTrackGridFlag::kHasMask;
      grid.mask = static_cast<uint32_t>(source->firstTrackMask());
      if (source->sameMask())
        grid.flags |= DesignTrackGridFlag::kSameMask;
    }
    grid.layers.reserve(static_cast<std::size_t>(source->numLayers()));
    for (int index = 0; index < source->numLayers(); ++index) {
      grid.layers.push_back(directRoutingLayer(context, requiredText(source->layer(index), "TRACKS layer"), "TRACKS"));
    }
    static_cast<void>(context.design.floorplanStorage().createTrackGrid(std::move(grid)));
  });
}

int directGcellCallback(defrCallbackType_e type, defiGcellGrid* source, defiUserData user_data) noexcept
{
  return directGuardedCallback(user_data, [&](DirectContext& context) {
    if (type != defrGcellGridCbkType || source == nullptr)
      throw std::runtime_error("invalid SI2 GCELLGRID callback");
    DesignGCellGrid grid{.axis = axis(source->macro()),
                         .start = source->x(),
                         .line_count = exactUint32(source->xNum(), "GCELLGRID count"),
                         .step = exactInt32(source->xStep(), "GCELLGRID step")};
    static_cast<void>(context.design.floorplanStorage().createGCellGrid(std::move(grid)));
  });
}

int directRegionCallback(defrCallbackType_e type, defiRegion* source, defiUserData user_data) noexcept
{
  return directGuardedCallback(user_data, [&](DirectContext& context) {
    if (type != defrRegionCbkType || source == nullptr)
      throw std::runtime_error("invalid SI2 REGION callback");
    DesignRegionInput target{.name = requiredText(source->name(), "REGION name")};
    if (context.design.constraintStorage().findRegion(target.name))
      throw std::runtime_error("duplicate DEF REGION: " + target.name);
    if (source->hasType())
      target.type = regionType(source->type());
    target.rectangles.reserve(static_cast<std::size_t>(source->numRectangles()));
    for (int index = 0; index < source->numRectangles(); ++index)
      target.rectangles.push_back(Rect{source->xl(index), source->yl(index), source->xh(index), source->yh(index)}.normalized());
    const auto id = context.design.constraintStorage().createRegion(std::move(target));
    storeProperties(context, id.entity(), *source);
  });
}

int directGroupNameCallback(defrCallbackType_e type, const char* value, defiUserData user_data) noexcept
{
  return directGuardedCallback(user_data, [&](DirectContext& context) {
    if (type != defrGroupNameCbkType || context.current_group)
      throw std::runtime_error("invalid SI2 GROUP name callback");
    const std::string name = requiredText(value, "GROUP name");
    if (context.design.constraintStorage().findGroup(name))
      throw std::runtime_error("duplicate DEF GROUP: " + name);
    context.current_group = GroupContext{.name = name};
  });
}

int directGroupMemberCallback(defrCallbackType_e type, const char* value, defiUserData user_data) noexcept
{
  return directGuardedCallback(user_data, [&](DirectContext& context) {
    if (type != defrGroupMemberCbkType || !context.current_group)
      throw std::runtime_error("invalid SI2 GROUP member callback");
    context.current_group->member_patterns.push_back(requiredText(value, "GROUP member pattern"));
  });
}

int directGroupCallback(defrCallbackType_e type, defiGroup* source, defiUserData user_data) noexcept
{
  return directGuardedCallback(user_data, [&](DirectContext& context) {
    if (type != defrGroupCbkType || source == nullptr || !context.current_group)
      throw std::runtime_error("invalid SI2 GROUP callback");
    if (source->hasRegionName())
      context.current_group->region = requiredText(source->regionName(), "GROUP REGION");
    directDiagnostic(context, "GROUP obsolete REGION box", static_cast<std::size_t>(source->hasRegionBox()));
    directDiagnostic(context, "GROUP SOFT", static_cast<std::size_t>(source->hasMaxX() + source->hasMaxY() + source->hasPerim()));
    DesignGroup group{.name = context.current_group->name};
    const auto region_name = context.current_group->region;
    if (!region_name.empty()) {
      const auto region = context.design.constraintStorage().findRegion(region_name);
      if (region) {
        group.flags |= DesignGroupFlag::kHasRegion;
        group.region = region;
      }
    }
    entt::dense_set<uint64_t> added;
    for (const auto& pattern : context.current_group->member_patterns) {
      for (const auto id : context.design.netlistStorage().instances()) {
        if (globMatches(pattern, context.design.netlistStorage().instance(id).name) && added.emplace(id.packed()).second)
          group.instances.push_back(id);
      }
    }
    const auto group_id = context.design.constraintStorage().createGroup(std::move(group));
    storeProperties(context, group_id.entity(), *source);
    if (!region_name.empty() && !context.design.constraintStorage().findRegion(region_name)) {
      context.pending_group_regions.push_back({.group = group_id, .name = region_name});
    }
    context.current_group.reset();
  });
}

int directBlockageCallback(defrCallbackType_e type, defiBlockage* source, defiUserData user_data) noexcept
{
  return directGuardedCallback(user_data, [&](DirectContext& context) {
    if (type != defrBlockageCbkType || source == nullptr)
      throw std::runtime_error("invalid SI2 BLOCKAGE callback");
    DesignBlockageInput target;
    std::string layer_name;
    std::string component_name;
    if (source->hasLayer()) {
      target.kind = DesignBlockageKind::kRouting;
      target.flags |= DesignBlockageFlag::kHasLayer;
      layer_name = requiredText(source->layerName(), "routing BLOCKAGE layer");
      target.layer = directRoutingLayer(context, layer_name, "BLOCKAGE");
    } else if (source->hasPlacement()) {
      target.kind = DesignBlockageKind::kPlacement;
    } else
      throw std::runtime_error("BLOCKAGE must be LAYER or PLACEMENT");
    if (source->hasSoft())
      target.flags |= DesignBlockageFlag::kSoft;
    if (source->hasPushdown())
      target.flags |= DesignBlockageFlag::kPushdown;
    if (source->hasPartial()) {
      target.flags |= DesignBlockageFlag::kHasPartial;
      target.partial = source->placementMaxDensity();
    }
    if (source->hasComponent()) {
      target.flags |= DesignBlockageFlag::kHasComponent;
      component_name
          = requiredText(source->hasLayer() ? source->layerComponentName() : source->placementComponentName(), "BLOCKAGE COMPONENT");
      const auto instance = context.design.netlistStorage().findInstance(component_name);
      if (!instance)
        throw std::runtime_error("BLOCKAGE references an unknown COMPONENT: " + component_name);
      target.component = instance;
    }
    if (source->hasSlots())
      target.flags |= DesignBlockageFlag::kSlots;
    if (source->hasFills())
      target.flags |= DesignBlockageFlag::kFills;
    if (source->hasExceptpgnet())
      target.flags |= DesignBlockageFlag::kExceptPgNet;
    if (source->hasSpacing()) {
      target.flags |= DesignBlockageFlag::kHasSpacing;
      target.spacing = source->minSpacing();
    }
    if (source->hasDesignRuleWidth()) {
      target.flags |= DesignBlockageFlag::kHasDesignRuleWidth;
      target.design_rule_width = source->designRuleWidth();
    }
    if (source->hasMask()) {
      target.flags |= DesignBlockageFlag::kHasMask;
      target.mask = static_cast<uint32_t>(source->mask());
    }
    target.rectangles.reserve(static_cast<std::size_t>(source->numRectangles()));
    for (int index = 0; index < source->numRectangles(); ++index)
      target.rectangles.push_back(Rect{source->xl(index), source->yl(index), source->xh(index), source->yh(index)}.normalized());
    target.polygons.reserve(static_cast<std::size_t>(source->numPolygons()));
    for (int index = 0; index < source->numPolygons(); ++index)
      target.polygons.push_back(points(source->getPolygon(index), "BLOCKAGE POLYGON"));
    static_cast<void>(context.design.constraintStorage().createBlockage(std::move(target)));
  });
}

template <typename Source>
std::vector<Rect> floorplanRectangles(const Source& source)
{
  std::vector<Rect> rectangles;
  rectangles.reserve(source.numRectangles());
  for (int i = 0; i < source.numRectangles(); ++i) {
    rectangles.push_back(Rect{source.xl(i), source.yl(i), source.xh(i), source.yh(i)}.normalized());
  }
  return rectangles;
}

template <typename Source>
std::vector<std::vector<Point>> floorplanPolygons(const Source& source, std::string_view section)
{
  std::vector<std::vector<Point>> polygons;
  polygons.reserve(source.numPolygons());
  for (int i = 0; i < source.numPolygons(); ++i) {
    polygons.push_back(points(source.getPolygon(i), section));
  }
  return polygons;
}

int directSlotCallback(defrCallbackType_e, defiSlot* source, defiUserData user_data) noexcept
{
  return directGuardedCallback(user_data, [&](DirectContext& context) {
    const auto layer = requiredMapped(context.layers, requiredText(source->layerName(), "SLOT LAYER"));
    context.design.floorplanStorage().editDefExtensions().slots.push_back(
        {layer, floorplanRectangles(*source), floorplanPolygons(*source, "SLOT POLYGON")});
  });
}

int directFillCallback(defrCallbackType_e, defiFill* source, defiUserData user_data) noexcept
{
  return directGuardedCallback(user_data, [&](DirectContext& context) {
    if (source->hasVia()) {
      const auto name = requiredText(source->viaName(), "FILL VIA");
      const auto tech = context.tech_vias.find(name);
      DesignViaFill fill{.design_via = context.design.routingStorage().findVia(name),
                         .opc = source->hasViaOpc() != 0,
                         .mask = source->viaTopMask() * 100 + source->viaCutMask() * 10 + source->viaBottomMask()};
      if (tech != context.tech_vias.end())
        fill.tech_via = tech->second;
      if (static_cast<bool>(fill.tech_via) == static_cast<bool>(fill.design_via)) {
        throw std::runtime_error("FILL VIA must resolve to exactly one VIA: " + name);
      }
      for (int i = 0; i < source->numViaPts(); ++i) {
        const auto origins = points(source->getViaPts(i), "FILL VIA", 1);
        fill.origins.insert(fill.origins.end(), origins.begin(), origins.end());
      }
      context.design.floorplanStorage().editDefExtensions().via_fills.push_back(std::move(fill));
      directDiagnostic(context, "FILL VIA", 1, /*stored_in_def_extensions=*/true);
      return;
    }

    const auto layer = requiredMapped(context.layers, requiredText(source->layerName(), "FILL LAYER"));
    auto rectangles = floorplanRectangles(*source);
    auto polygons = floorplanPolygons(*source, "FILL POLYGON");
    directDiagnostic(context, "FILL POLYGON", polygons.size(), /*stored_in_def_extensions=*/true);
    const bool opc = source->hasLayerOpc();
    const int mask = source->layerMask();
    if (mask < 0)
      throw std::runtime_error("FILL MASK must be non-negative");
    if (rectangles.empty()) {
      context.design.floorplanStorage().editDefExtensions().polygon_fills.push_back({layer, opc, mask, {std::move(polygons)}});
      return;
    }
    const auto id
        = context.design.fillStorage().createFill({.layer = layer,
                                                   .flags = (opc ? DesignFillFlag::kOpc : 0u) | (mask ? DesignFillFlag::kHasMask : 0u),
                                                   .mask = static_cast<uint32_t>(mask),
                                                   .rectangles = std::move(rectangles)});
    if (!polygons.empty()) {
      context.design.designRegistry().registry().emplace<DesignLayerFillPolygons>(id.entity(), std::move(polygons));
    }
  });
}

int directPropertyDefinitionCallback(defrCallbackType_e, defiProp* source, defiUserData user_data) noexcept
{
  return directGuardedCallback(user_data, [&](DirectContext& context) {
    DesignPropertyDefinition property{.object_type = upper(source->propType()),
                                      .name = source->propName(),
                                      .type = propertyType(source->dataType(), {}),
                                      .name_map_string = source->hasNameMapString() != 0};
    if (source->hasRange())
      property.range.emplace(source->left(), source->right());
    if (source->hasNumber())
      property.number = source->number();
    if (source->dataType() == 'Q' || property.name_map_string)
      property.text = source->string();
    context.design.floorplanStorage().editDefExtensions().property_definitions.push_back(std::move(property));
  });
}

int directPinPropertyCallback(defrCallbackType_e, defiPinProp* source, defiUserData user_data) noexcept
{
  return directGuardedCallback(user_data, [&](DirectContext& context) {
    context.design.floorplanStorage().editDefExtensions().pin_properties.push_back(
        {source->isPin() ? "PIN" : source->instName(), source->pinName(), {readProperties(*source)}});
  });
}

class DirectParserSession
{
 public:
  DirectParserSession()
  {
    if (defrInit() != 0)
      throw std::runtime_error("failed to initialize SI2 DEF parser session");
    defrSetDesignCbk(directDesignCallback);
    defrSetDividerCbk(directDividerCallback);
    defrSetBusBitCbk(directBusBitCallback);
    defrSetUnitsCbk(directUnitsCallback);
    defrSetDieAreaCbk(directDieAreaCallback);
    defrSetRowCbk(directRowCallback);
    defrSetTrackCbk(directTrackCallback);
    defrSetGcellGridCbk(directGcellCallback);
    defrSetViaCbk(directViaCallback);
    defrSetNonDefaultCbk(directNdrCallback);
    defrSetComponentCbk(directComponentCallback);
    defrSetPinCbk(directPinCallback);
    defrSetNetCbk(directNetCallback);
    defrSetSNetCbk(directNetCallback);
    defrSetRegionCbk(directRegionCallback);
    defrSetGroupNameCbk(directGroupNameCallback);
    defrSetGroupMemberCbk(directGroupMemberCallback);
    defrSetGroupCbk(directGroupCallback);
    defrSetBlockageCbk(directBlockageCallback);
    defrSetFillCbk(directFillCallback);
    defrSetSlotCbk(directSlotCallback);
    defrSetPropCbk(directPropertyDefinitionCallback);
    defrSetPinPropCbk(directPinPropertyCallback);
    defrSetAddPathToNet();
  }

  ~DirectParserSession() { static_cast<void>(defrClear()); }
  DirectParserSession(const DirectParserSession&) = delete;
  DirectParserSession& operator=(const DirectParserSession&) = delete;
};

void parseDirectFile(const std::filesystem::path& path, DirectContext& context)
{
  if (path.empty())
    throw std::invalid_argument("DEF path must not be empty");
  const auto& tech = context.design.techRegistry().registry();
  const auto& library = context.design.libraryRegistry().registry();
  context.layers = componentNameMap<TechLayerId, TechLayerInfo>(tech);
  context.tech_vias = componentNameMap<TechViaMasterId, TechViaMaster>(tech);
  context.via_rules = componentNameMap<TechViaRuleGenerateId, TechViaRuleGenerate>(tech);
  context.tech_ndrs = componentNameMap<TechNonDefaultRuleId, TechNonDefaultRule>(tech);
  context.sites = componentNameMap<LibrarySiteId, LibrarySite>(library);
  context.masters = componentNameMap<LibraryCellMasterId, LibraryCellMaster>(library);

  DirectParserSession session;
  context.callback_failure = nullptr;
  const auto result = def_detail::readDefFile(path, &context);
  if (context.callback_failure)
    std::rethrow_exception(context.callback_failure);
  if (result != 0)
    throw std::runtime_error("SI2 failed to parse DEF file: " + path.string());
  if (context.current_group)
    throw std::runtime_error("SI2 completed with an unterminated GROUP");
  if (context.design_name.empty() || context.database_units_per_micron <= 0)
    throw std::runtime_error("DEF requires DESIGN and positive UNITS statements");
  if (!context.design.globalStorage().hasDieArea())
    throw std::runtime_error("DEF requires DIEAREA for Design V1 import");
  directResolvePending(context);
  if (!context.pending_pin_nets.empty() || !context.pending_connections.empty() || !context.pending_regions.empty()
      || !context.pending_group_regions.empty()) {
    throw std::runtime_error("DEF contains unresolved references");
  }
}

std::vector<DefDesignImportDiagnostic> buildDiagnostics(const DirectContext& context)
{
  std::vector<DefDesignImportDiagnostic> result;
  result.reserve(context.diagnostics.size());
  for (const auto& [statement, diagnostic] : context.diagnostics) {
    result.push_back(diagnostic);
    result.back().statement = statement;
  }
  std::sort(result.begin(), result.end(), [](const auto& lhs, const auto& rhs) { return lhs.statement < rhs.statement; });
  return result;
}

}  // namespace

void DefDesignImporter::import(const std::filesystem::path& file)
{
  if (_used) {
    throw std::logic_error("direct DEF importer is one-shot");
  }
  _used = true;
  ensureEmptyTarget(_design);

  DirectContext context(_design);
  {
    const std::scoped_lock lock(def_detail::parserMutex());
    try {
      parseDirectFile(file, context);
      _design.routingStorage().shrinkRoutingToFit();
    } catch (...) {
      try {
        throw;
      } catch (const std::exception& error) {
        std::fprintf(stderr, "[DEF import] failed: %s\n", error.what());
      } catch (...) {
        std::fprintf(stderr, "[DEF import] failed: unknown exception\n");
      }
      rollbackImport(_design);
      throw;
    }
  }
  _diagnostics = buildDiagnostics(context);
}

}  // namespace eccdb
