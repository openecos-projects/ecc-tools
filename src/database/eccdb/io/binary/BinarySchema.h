// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <concepts>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <vector>

#include "tech/common/TechLayerAntennaComponents.h"
#include "design/constraint/model/ConstraintComponents.h"
#include "design/fill/model/FillComponents.h"
#include "design/floorplan/model/FloorplanComponents.h"
#include "design/global/model/DesignGlobalComponents.h"
#include "design/guide/model/GuideComponents.h"
#include "design/netlist/model/NetlistComponents.h"
#include "design/pin_access/model/PinAccessComponents.h"
#include "design/non_default_rule/component/NonDefaultRuleComponents.h"
#include "design/routing/component/RoutingComponents.h"
#include "design/via/component/ViaComponents.h"
#include "design/geometry/DesignGeometryComponents.h"
#include "geometry/DomainGeometryComponents.h"
#include "geometry/GeometryEntity.h"
#include "library/cell_master/model/CellMasterComponents.h"
#include "library/cell_master/model/MasterObsComponents.h"
#include "library/master_port/model/MasterPortComponents.h"
#include "library/master_term/model/MasterTermComponents.h"
#include "library/site/model/SiteComponents.h"
#include "tech/common/TechRuleRelations.h"
#include "tech/cut_layer/model/CutLayerComponents.h"
#include "tech/cut_layer/model/CutRuleComponents.h"
#include "tech/cut_layer/model/CutRuleIds.h"
#include "tech/global/model/TechGlobalComponents.h"
#include "tech/implant_layer/model/ImplantLayerComponents.h"
#include "tech/masterslice_layer/model/MastersliceLayerComponents.h"
#include "tech/non_default_rule/model/NonDefaultRuleComponents.h"
#include "tech/overlap_layer/model/OverlapLayerComponents.h"
#include "tech/routing_layer/model/RoutingLayerComponents.h"
#include "tech/routing_layer/model/RoutingRuleComponents.h"
#include "tech/routing_layer/model/RoutingRuleIds.h"
#include "tech/via_master/model/ViaMasterComponents.h"
#include "tech/via_rule/model/ViaRuleComponents.h"
#include "tech/via_rule_generate/model/ViaRuleGenerateComponents.h"

namespace eccdb {

// TechConductorLayerRef has convenience constructors and is not an aggregate.
template <typename Archive>
void binaryArchive(Archive& archive, const TechConductorLayerRef& value)
{
  archive(value.kind, value.entity);
}

template <typename Archive>
void binaryArchive(Archive& archive, TechConductorLayerRef& value)
{
  archive(value.kind, value.entity);
}

// The serialized relationships retain the schema 15 field order. Ordinals
// and reverse list positions are derived from the ordered vectors on load.
template <typename Archive, typename Value>
  requires std::is_same_v<std::remove_cv_t<Value>, DesignNetInstancePins>
           || std::is_same_v<std::remove_cv_t<Value>, DesignNetIoPins>
void binaryArchive(Archive& archive, Value& value)
{
  archive(value.values);
  if constexpr (!std::is_const_v<Value>) {
    value.rebuildPositions();
  }
}

template <typename Archive>
void binaryArchive(Archive& archive, const DesignInstanceTerm& value)
{
  archive(value.instance, value.master_term, value.net, value.special_net);
}

template <typename Archive>
void binaryArchive(Archive& archive, DesignInstanceTerm& value)
{
  archive(value.instance, value.master_term, value.net, value.special_net);
}

template <typename Archive>
void binaryArchive(Archive& archive, const DesignRouteShape& value)
{
  archive(value.wire, value.layer, value.flags, value.source_path);
  const auto kind = static_cast<uint8_t>(value.geometry.index());
  archive(kind);
  std::visit([&](const auto& geometry) { archive(geometry); }, value.geometry);
}

template <typename Archive>
void binaryArchive(Archive& archive, DesignRouteShape& value)
{
  archive(value.wire, value.layer, value.flags, value.source_path);
  uint8_t kind = 0;
  archive(kind);
  switch (kind) {
    case 0: { DesignRouteSegment geometry; archive(geometry); value.geometry = geometry; break; }
    case 1: { DesignRouteVia geometry; archive(geometry); value.geometry = geometry; break; }
    case 2: { DesignRoutePatch geometry; archive(geometry); value.geometry = geometry; break; }
    case 3: { DesignRoutePoint geometry; archive(geometry); value.geometry = geometry; break; }
    default: throw std::runtime_error("binary design has an invalid route Shape kind");
  }
}

template <typename Archive, typename Wire>
  requires std::is_same_v<std::remove_cv_t<Wire>, DesignWire>
void binaryArchive(Archive& archive, Wire& wire)
{
  archive(wire.net, wire.status, wire.shield_net);
  // These buffers have the same field-wise and native little-endian layout.
  // The archive provides the field-wise fallback on big-endian hosts.
  if constexpr (std::is_const_v<Wire>) {
    archive.writeByteCompatibleSequence(std::span<const uint32_t>{wire.order});
    archive.writeByteCompatibleSequence(std::span<const CompactRouteSegment>{wire.segments});
    archive.writeByteCompatibleSequence(std::span<const CompactRouteVia>{wire.vias});
    archive.writeByteCompatibleSequence(std::span<const CompactRoutePatch>{wire.patches});
  } else {
    archive.readByteCompatibleSequence(wire.order);
    archive.readByteCompatibleSequence(wire.segments);
    archive.readByteCompatibleSequence(wire.vias);
    archive.readByteCompatibleSequence(wire.patches);
  }
  archive(wire.lone_points, wire.next_source_path, wire.last_source_path);
  if constexpr (std::is_const_v<Wire>) {
    archive(static_cast<bool>(wire.cold));
    if (wire.cold) archive(*wire.cold);
  } else {
    bool has_cold = false;
    archive(has_cold);
    if (has_cold) {
      wire.cold = std::make_unique<CompactWireColdData>();
      archive(*wire.cold);
    }
  }
}

namespace binary_detail {

// GeometryEntity is a 64-bit EnTT identifier.  Its width is part of each
// geometry registry snapshot, so changing it invalidates all three archive
// payloads even when the domain component lists stay unchanged.
inline constexpr uint32_t kTechSchemaVersion = 12;
inline constexpr uint32_t kLibrarySchemaVersion = 6;
// Version 13 changes instance terms from records embedded in their owner to
// independent DesignRegistry entities. Older payloads have a different
// component layout and are intentionally rejected rather than migrated.
// Version 15 adds optional DesignNetAliases provenance metadata.
inline constexpr uint32_t kDesignSchemaVersionBeforeWildcards = 15;
// Version 16 adds compact DEF special-net wildcard selectors.
inline constexpr uint32_t kDesignSchemaVersionBeforeCompactWires = 16;
inline constexpr uint32_t kDesignSchemaVersion = 17;

struct LegacyDesignWire
{
  DesignNetId net;
  DesignWireStatus status = DesignWireStatus::kRouted;
  std::string shield_net;
  std::vector<GeometryShapeId> shapes;
  uint32_t next_source_path = 0;
};

template <typename... Types>
struct BinaryTypeList
{
};

// This is the complete persisted Tech ECS schema. Adding a component to a
// storage requires adding its payload and any relation component here, then
// incrementing kTechSchemaVersion.
using TechBinaryComponents = BinaryTypeList<
    TechRoot, TechLayerSequence, TechGlobalUnits, TechManufacturingGrid, TechUseMinSpacingObs, TechUseMinSpacingPin, TechMaxViaStack,
    TechLayerInfo, TechLayerProperties, TechLayerAntenna,
    TechRoutingLayer, TechCutLayer, TechImplantLayer, TechImplantSpacingRules, TechMastersliceLayer, TechTrimmedMetalRule, TechOverlapLayer,
    TechRoutingSpacingRule, TechRoutingEndOfLineSpacingRule, TechRoutingMinEncloseAreaRule, TechRoutingMinStepRule,
    TechRoutingMinimumCutRule,
    TechRoutingSpacingNotchLengthRule, TechRoutingPrlSpacingTableRule, TechRoutingInfluenceSpacingTableRule,
    TechRoutingTwoWidthsSpacingTableRule, TechRoutingCurrentDensityRule, TechRoutingLef58AreaRule, TechRoutingLef58CornerFillSpacingRule,
    TechRoutingLef58CornerSpacingRule,
    TechRoutingLef58MinimumCutRule, TechRoutingLef58MinStepRule, TechRoutingLef58WidthTableRule, TechRoutingLef58SpacingEolRule,
    TechRoutingLef58SpacingNotchLengthRule, TechRoutingLef58SpacingTableJogToJogRule, TechRuleRefs<TechRoutingSpacingRuleId>,
    TechRuleRefs<TechRoutingEndOfLineSpacingRuleId>,
    TechRuleRefs<TechRoutingMinEncloseAreaRuleId>, TechRuleRefs<TechRoutingMinStepRuleId>, TechRuleRefs<TechRoutingMinimumCutRuleId>,
    TechRuleRefs<TechRoutingSpacingNotchLengthRuleId>, TechRuleRefs<TechRoutingPrlSpacingTableRuleId>,
    TechRuleRefs<TechRoutingInfluenceSpacingTableRuleId>, TechRuleRefs<TechRoutingTwoWidthsSpacingTableRuleId>,
    TechRuleRefs<TechRoutingCurrentDensityRuleId>, TechRuleRefs<TechRoutingLef58AreaRuleId>,
    TechRuleRefs<TechRoutingLef58CornerFillSpacingRuleId>, TechRuleRefs<TechRoutingLef58CornerSpacingRuleId>,
    TechRuleRefs<TechRoutingLef58MinimumCutRuleId>,
    TechRuleRefs<TechRoutingLef58MinStepRuleId>, TechRuleRefs<TechRoutingLef58WidthTableRuleId>,
    TechRuleRefs<TechRoutingLef58SpacingEolRuleId>, TechRuleRefs<TechRoutingLef58SpacingNotchLengthRuleId>,
    TechRuleRefs<TechRoutingLef58SpacingTableJogToJogRuleId>, TechCutSpacingRule, TechCutEnclosureRule, TechCutArraySpacingRule,
    TechCutOrthogonalSpacingTableRule,
    TechCutLef58CutClassRule, TechCutLef58EnclosureRule, TechCutLef58EnclosureEdgeRule, TechCutLef58EolEnclosureRule,
    TechCutLef58EolSpacingRule, TechCutLef58SpacingTableRule, TechCutCurrentDensityRule, TechRuleRefs<TechCutSpacingRuleId>,
    TechRuleRefs<TechCutEnclosureRuleId>, TechRuleRef<TechCutArraySpacingRuleId>, TechRuleRefs<TechCutOrthogonalSpacingTableRuleId>,
    TechRuleRefs<TechCutLef58CutClassRuleId>,
    TechRuleRefs<TechCutLef58EnclosureRuleId>, TechRuleRefs<TechCutLef58EnclosureEdgeRuleId>, TechRuleRef<TechCutLef58EolEnclosureRuleId>,
    TechRuleRef<TechCutLef58EolSpacingRuleId>, TechRuleRefs<TechCutLef58SpacingTableRuleId>, TechRuleRefs<TechCutCurrentDensityRuleId>,
    TechViaRuleGenerate, TechViaRuleGenerateBottomLayer, TechViaRuleGenerateCutLayer, TechViaRuleGenerateTopLayer, TechViaMaster,
    TechViaGeometry, TechGeneratedViaMaster, TechViaRule, TechViaRuleLowerLayer, TechViaRuleUpperLayer, TechViaRuleCandidates,
    TechViaRuleProperties, TechNonDefaultRule, TechNdrRoutingRules, TechNdrMinCutsRules, TechNdrUseVias, TechNdrUseViaRules,
    TechNdrProperties, TechNdrViaDefinition, TechNdrViaDefinitions, TechNdrSameNetSpacingRules, TechRuleOwner>;

using LibraryBinaryComponents = BinaryTypeList<LibrarySite, LibraryCellMaster, LibraryMasterTerm, LibraryMasterTermAntenna,
                                               LibraryMasterPort, LibraryMasterObs>;

// Geometry has its own EnTT registry.  These lists are deliberately separate
// from the design/tech/library registries: a geometry entity is a first-class
// editable object, and its owner keeps only the relation ID.
using DomainGeometryBinaryComponents = BinaryTypeList<GeometryShape, GeometryRectangle, GeometryPolygon>;
using LibraryGeometryBinaryComponents = BinaryTypeList<GeometryShape, GeometryRectangle, GeometryPolygon, LibraryViaPlacement>;

template <typename... LegacyComponents>
using DesignGeometryBinaryComponentsWith = BinaryTypeList<GeometryShape, LegacyComponents..., DesignGeometryRectangle, DesignGeometryPolygon, DesignGeometryNetVia,
                                                        GeometryRectangle, GeometryPolygon, GeometryBoundary,
                                                        DesignPinRectangle, DesignPinPolygon, DesignPinVia,
                                                        DesignViaRectangle, DesignViaPolygon,
                                                        DesignRouteGuide, DesignTrackAssignmentShape>;

using DesignGeometryBinaryComponents = DesignGeometryBinaryComponentsWith<>;
using LegacyDesignGeometryBinaryComponents = DesignGeometryBinaryComponentsWith<DesignRouteShape, DesignRouteShapeAttributes>;

template <typename Wire, typename... Additional>
using DesignBinaryComponentsWith
    = BinaryTypeList<DesignRoot, DesignInfo, DesignDieArea, DesignCoreArea, DesignRow, DesignTrackGrid, DesignGCellGrid,
                     DesignInstance, DesignInstanceTerms, DesignInstanceTerm, DesignBlockTerm, DesignBlockTermAntenna, DesignBlockPin, DesignNet,
                     DesignNetInstancePins,
                     DesignNetIoPins, DesignSpecialNet, DesignNetOptions, DesignNetAliases, Wire, DesignNetGeometry, DesignVia,
                     DesignNonDefaultRule, DesignRegion, DesignGroup, DesignBlockage, DesignFill, DesignNetRouteGuides,
                     DesignNetTrackAssignments, DesignPinAccessCatalog, DesignInstancePinAccessGroupIndex,
                     DesignInstancePreferredPinAccess, DesignBlockPinAccessGroups, Additional...>;

using DesignBinaryComponents = DesignBinaryComponentsWith<DesignWire, DesignSpecialNetWildcard>;
using DesignBinaryComponentsV16 = DesignBinaryComponentsWith<LegacyDesignWire, DesignSpecialNetWildcard>;
using DesignBinaryComponentsV15 = DesignBinaryComponentsWith<LegacyDesignWire>;

template <typename Entity, bool IncludeEntities = true, typename Registry, typename Archive, typename... Components>
void writeRegistrySnapshot(const Registry& registry, Archive& archive, BinaryTypeList<Components...>)
{
  entt::basic_snapshot snapshot{registry};
  if constexpr (IncludeEntities) snapshot.template get<Entity>(archive);
  const auto write_component = [&]<typename Component>() {
    if constexpr (entt::component_traits<Component, Entity>::in_place_delete) {
      // Stable deletion leaves tombstones in component storage. Persist only
      // live components: entity snapshot state retains generations/free slots,
      // while component tombstone payloads are runtime artifacts.
      const auto* storage = registry.template storage<Component>();
      std::vector<Entity> live;
      if (storage != nullptr) {
        live.reserve(storage->size());
        const typename Registry::common_type& entities = *storage;
        for (auto current = entities.rbegin(); current != entities.rend(); ++current) {
          if (*current != entt::tombstone) {
            live.push_back(*current);
          }
        }
      }
      snapshot.template get<Component>(archive, live.begin(), live.end());
    } else {
      snapshot.template get<Component>(archive);
    }
  };
  (write_component.template operator()<Components>(), ...);
}

template <typename Entity, typename Registry, typename Archive, typename... Components>
void readRegistrySnapshot(Registry& registry, Archive& archive, BinaryTypeList<Components...>)
{
  entt::basic_snapshot_loader loader{registry};
  loader.template get<Entity>(archive);
  (loader.template get<Components>(archive), ...);
}

}  // namespace binary_detail
}  // namespace eccdb
