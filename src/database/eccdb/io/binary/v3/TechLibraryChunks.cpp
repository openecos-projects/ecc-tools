// SPDX-License-Identifier: MulanPSL-2.0

#include "binary/v3/Projection.h"

#include <algorithm>

#include "library/LibraryStore.h"
#include "tech/TechStore.h"
#include "tech/common/TechRuleRelations.h"
#include "tech/cut_layer/model/CutRuleComponents.h"
#include "tech/cut_layer/model/CutRuleIds.h"
#include "tech/routing_layer/model/RoutingRuleComponents.h"
#include "tech/routing_layer/model/RoutingRuleIds.h"

namespace eccdb::binary_v3::detail {
namespace {

using enum BinaryV3ChunkType;

template <typename... Rules>
uint32_t countRules(const TechRegistry::registry_type& registry, TechEntity entity)
{
  const auto count = [&]<typename Rule>() -> std::size_t {
    const auto* refs = registry.try_get<TechRuleRefs<Rule>>(entity);
    return refs ? refs->values.size() : registry.all_of<TechRuleRef<Rule>>(entity);
  };
  return count32((count.template operator()<Rules>() + ... + 0));
}

template <typename Id, typename Component>
int32_t minimumSpacing(const TechRegistry::registry_type& reg, TechEntity entity, int32_t Component::* spacing)
{
  const auto* refs = reg.try_get<TechRuleRefs<Id>>(entity);
  if (!refs || refs->values.empty()) return 0;
  int32_t minimum = INT32_MAX;
  for (const auto ref : refs->values) minimum = std::min(minimum, reg.get<Component>(ref.entity()).*spacing);
  return minimum;
}

void appendViaRects(const TechStore& tech, const TechViaGeometry& geometry, Point origin, std::vector<LayerRectPod>& boxes)
{
  const auto append = [&](TechLayerId layer, const auto& ids) {
    for (auto id : ids) {
      const auto b = tech.geometryStorage().bounds(id);
      const auto add = [](int32_t a, int32_t b) {
        return static_cast<int32_t>(std::clamp(int64_t{a} + b, int64_t{INT32_MIN}, int64_t{INT32_MAX}));
      };
      boxes.push_back({{add(b.ll_x, origin.x), add(b.ll_y, origin.y), add(b.ur_x, origin.x), add(b.ur_y, origin.y)},
                       id32(layer), 0});
    }
  };
  append(geometry.bottom_layer.layer(), geometry.bottom_geometry);
  append(TechLayerId{geometry.cut_layer.entity()}, geometry.cut_geometry);
  append(geometry.top_layer.layer(), geometry.top_geometry);
}

uint8_t symmetry(const auto& object)
{
  return object.symmetry_x | (object.symmetry_y << 1) | (object.symmetry_r90 << 2);
}

struct MasterGeometry
{
  std::vector<LayerRectPod> rectangles;
  std::vector<LayerPolygonPod> polygons;
  std::vector<PointPod> points;

  void append(const LibraryStore& library, const TechStore& tech, const auto& clauses, std::span<const GeometryShapeId> vias)
  {
    const auto& storage = library.geometryStorage();
    for (const auto& clause : clauses) {
      for (const auto id : clause.geometry) {
        const auto layer = id32(clause.layer);
        if (const auto* shape = library.geometryRegistry().tryGet<const GeometryPolygon>(id)) {
          polygons.push_back({layer, count32(points.size()), count32(shape->points.size()), 0});
          for (auto point : shape->points) points.push_back({point.x, point.y});
        } else {
          rectangles.push_back({rect(storage.rectangle(id).rectangle), layer, 0});
        }
      }
    }
    for (const auto id : vias) {
      const auto& via = library.geometryRegistry().get<const LibraryViaPlacement>(id);
      const auto& geometry = tech.techRegistry().registry().get<const TechViaGeometry>(via.via.entity());
      appendViaRects(tech, geometry, via.origin, rectangles);
    }
  }
};

}  // namespace

void encodeTech(std::vector<BinaryV3Chunk>& chunks, const TechStore& tech, SymbolTable& symbols)
{
  const auto& registry = tech.techRegistry().registry();
  std::vector<TechLayerPod> layers;
  for (auto [entity, info] : registry.view<const TechLayerInfo>().each()) {
    TechLayerPod row{};
    row.id = id32(TechLayerId{entity});
    row.name_sym = symbol(symbols, info.name);
    row.order = tech.layerPosition(TechLayerId{entity}).value_or(kNoIndex);
    row.flags = static_cast<uint16_t>(info.flags);
    if (const auto* routing = registry.try_get<const TechRoutingLayer>(entity)) {
      row.type = 1;
      row.dir = static_cast<uint8_t>(routing->direction);
      row.width = routing->width;
      row.pitch_x = routing->pitch_x;
      row.pitch_y = routing->pitch_y;
      row.offset_x = routing->offset_x;
      row.offset_y = routing->offset_y;
      row.min_spacing = minimumSpacing<TechRoutingSpacingRuleId>(registry, entity, &TechRoutingSpacingRule::min_spacing);
      row.lef58_count = countRules<TechRoutingLef58AreaRuleId, TechRoutingLef58CornerFillSpacingRuleId,
                                  TechRoutingLef58CornerSpacingRuleId, TechRoutingLef58MinimumCutRuleId,
                                  TechRoutingLef58MinStepRuleId, TechRoutingLef58WidthTableRuleId,
                                  TechRoutingLef58SpacingEolRuleId, TechRoutingLef58SpacingNotchLengthRuleId,
                                  TechRoutingLef58SpacingTableJogToJogRuleId>(registry, entity);
    } else if (registry.all_of<TechCutLayer>(entity)) {
      row.type = 2;
      row.min_spacing = minimumSpacing<TechCutSpacingRuleId>(registry, entity, &TechCutSpacingRule::spacing);
      row.lef58_count = countRules<TechCutLef58CutClassRuleId, TechCutLef58EnclosureRuleId,
                                  TechCutLef58EnclosureEdgeRuleId, TechCutLef58EolEnclosureRuleId,
                                  TechCutLef58EolSpacingRuleId, TechCutLef58SpacingTableRuleId>(registry, entity);
    } else if (registry.all_of<TechImplantLayer>(entity)) {
      row.type = 3;
    } else if (registry.all_of<TechMastersliceLayer>(entity)) {
      row.type = 4;
    } else {
      row.type = 5;
    }
    layers.push_back(row);
  }
  std::sort(layers.begin(), layers.end(), [](const auto& a, const auto& b) {
    return std::pair{a.order, a.id} < std::pair{b.order, b.id};
  });
  ChunkBuilder layer_chunk;
  layer_chunk.table(layers);
  chunks.push_back(layer_chunk.finish(kTechLayersPod, sizeof(TechLayerPod)));

  std::vector<TechViaPod> vias;
  std::vector<LayerRectPod> boxes;
  for (auto [entity, via, geometry] : registry.view<const TechViaMaster, const TechViaGeometry>().each()) {
    const auto first = count32(boxes.size());
    appendViaRects(tech, geometry, {}, boxes);
    vias.push_back({id32(TechViaMasterId{entity}), symbol(symbols, via.name), first, count32(boxes.size() - first), via.flags, 0});
  }
  ChunkBuilder via_chunk(sizeof(TechViasHeader));
  const TechViasHeader header{via_chunk.table(vias), via_chunk.table(boxes)};
  chunks.push_back(via_chunk.finish(kTechViasPod, sizeof(TechViaPod), header));
}

LibraryIndices encodeLibrary(std::vector<BinaryV3Chunk>* chunks, const LibraryStore& library, const TechStore& tech,
                             SymbolTable& symbols, std::span<const char> archive)
{
  LibraryIndices indices;
  const auto& registry = library.libraryRegistry().registry();
  std::vector<SitePod> sites;
  for (auto [entity, site] : registry.view<const LibrarySite>().each()) {
    const auto id = id64(LibrarySiteId{entity});
    indices.sites.emplace(id, count32(sites.size()));
    sites.push_back({id, symbol(symbols, site.name), site.width, site.height,
                     static_cast<uint8_t>(site.site_class), symmetry(site), static_cast<uint16_t>(site.overlap)});
  }

  std::vector<CellMasterPod> masters;
  std::vector<MasterTermPod> terms;
  MasterGeometry geometry;
  for (auto [entity, master] : registry.view<const LibraryCellMaster>().each()) {
    CellMasterPod row{};
    row.id = id64(LibraryCellMasterId{entity});
    indices.masters.emplace(row.id, count32(masters.size()));
    row.name_sym = symbol(symbols, master.name);
    row.site_index = master.site ? indexOf(indices.sites, id64(*master.site)) : kNoIndex;
    const auto coordinate = [](int64_t value) {
      return static_cast<int32_t>(std::clamp(value, int64_t{INT32_MIN}, int64_t{INT32_MAX}));
    };
    row.bbox = {coordinate(master.origin_x), coordinate(master.origin_y),
                coordinate(int64_t{coordinate(master.origin_x)} + master.width),
                coordinate(int64_t{coordinate(master.origin_y)} + master.height)};
    row.flags = uint32_t{static_cast<uint8_t>(master.type)} | (uint32_t{symmetry(master)} << 8)
                | (master.core_filler << 11) | (master.pad_filler << 12);
    row.term_first = count32(terms.size());
    for (const auto term : master.terms) {
      indices.terms.emplace(id64(term), count32(terms.size()));
      const auto& value = registry.get<const LibraryMasterTerm>(term.entity());
      const auto rect_first = count32(geometry.rectangles.size());
      const auto poly_first = count32(geometry.polygons.size());
      if (chunks) {
        for (const auto port : value.ports) {
          const auto& payload = registry.get<const LibraryMasterPort>(port.entity());
          geometry.append(library, tech, payload.layer_clauses, payload.vias);
        }
      }
      terms.push_back({id64(term), symbol(symbols, value.name), rect_first, count32(geometry.rectangles.size() - rect_first),
                       poly_first, count32(geometry.polygons.size() - poly_first), static_cast<uint8_t>(value.direction),
                       static_cast<uint8_t>(value.use), static_cast<uint16_t>(value.shape)});
    }
    row.term_count = count32(terms.size() - row.term_first);
    row.obs_first = count32(geometry.rectangles.size());
    row.polygon_first = count32(geometry.polygons.size());
    if (const auto* obs = registry.try_get<const LibraryMasterObs>(entity); chunks && obs) {
      geometry.append(library, tech, obs->layer_clauses, obs->vias);
    }
    row.obs_count = count32(geometry.rectangles.size() - row.obs_first);
    row.polygon_count = count32(geometry.polygons.size() - row.polygon_first);
    masters.push_back(row);
  }

  if (chunks) {
    ChunkBuilder sites_chunk;
    sites_chunk.table(sites);
    chunks->push_back(sites_chunk.finish(kLibSitesPod, sizeof(SitePod)));

    ChunkBuilder masters_chunk(sizeof(LibMastersHeader));
    const LibMastersHeader header{masters_chunk.table(masters), masters_chunk.table(terms), masters_chunk.table(geometry.rectangles),
                                  masters_chunk.table(geometry.polygons), masters_chunk.table(geometry.points), masters_chunk.append(archive)};
    chunks->push_back(masters_chunk.finish(kLibMastersPod, sizeof(CellMasterPod), header));
  }
  return indices;
}

}  // namespace eccdb::binary_v3::detail
