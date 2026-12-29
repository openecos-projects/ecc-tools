// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "tech/via_master/ViaArrayGeometry.h"
#include "FPInterfaceEccdb.h"

#include "FPInterface.hpp"
#include "FPInterfaceEccdbDetail.h"
#include "FPInterfaceEccdbCuts.h"
#include "tech/via_master/ViaCutPattern.h"
#include "FPInterfaceEccdbGeometry.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "DataManager.hpp"
#include "context/DatabaseContext.h"
#include "design/DesignStore.h"
#include "design/floorplan/model/FloorplanComponents.h"
#include "design/global/model/DesignGlobalComponents.h"
#include "design/netlist/model/NetlistComponents.h"
#include "design/netlist/storage/DesignNetlistStorage.h"
#include "design/routing/component/RoutingComponents.h"
#include "design/routing/via/ViaComponents.h"
#include "library/LibraryStore.h"
#include "library/cell_master/model/CellMasterComponents.h"
#include "library/master_port/model/MasterPortComponents.h"
#include "library/master_term/model/MasterTermComponents.h"
#include "service/connectivity/ConnectivityService.h"
#include "service/floorplan/FloorplanService.h"
#include "service/geometry/PhysicalDesignService.h"
#include "service/instance/InstanceService.h"
#include "service/routing/RoutingService.h"
#include "tech/TechStore.h"
#include "tech/cut_layer/model/CutRuleComponents.h"
#include "tech/routing_layer/model/RoutingLayerComponents.h"
#include "tech/via_rule_generate/model/ViaRuleGenerateComponents.h"

namespace ifp {
namespace eccdb_detail {
PgViaTechnology::PgViaTechnology(const eccdb::PhysicalDesignService& physical)
  {
    physical.forEachRoutingLayer([&](auto id, uint32_t position, uint32_t, const auto&, const auto&) {
      routing_layers.push_back({id, position});
    });
    physical.forEachCutLayer([&](auto id, uint32_t position, const auto&, const auto&) {
      cut_layers.push_back({id, position});
    });
    physical.forEachTechVia([&](auto id, const auto& via, const auto&) { tech_vias.try_emplace(via.name, id); });
    physical.forEachTechViaRuleGenerate([&](auto id, const auto&, const auto&, const auto& cut, const auto&) {
      rules_by_cut[cut.layer.packed()].push_back(id);
    });
    const auto& via_rules = physical.tech().viaRuleGenerateStorage();
    for (auto& [cut, rules] : rules_by_cut) {
      static_cast<void>(cut);
      std::sort(rules.begin(), rules.end(), [&](auto lhs, auto rhs) {
        const auto& left = via_rules.viaRuleGenerate(lhs);
        const auto& right = via_rules.viaRuleGenerate(rhs);
        if (left.isDefault() != right.isDefault()) {
          return left.isDefault();
        }
        return left.name < right.name;
      });
    }
  }
}  // namespace eccdb_detail

namespace {
using eccdb_detail::PgViaTechnology;
using eccdb_detail::requireRoutingLayer;

struct GeneratedPgViaSpec
{
  eccdb::TechViaRuleGenerateId rule;
  eccdb::TechRoutingLayerId bottom_layer;
  eccdb::TechCutLayerId cut_layer;
  eccdb::TechRoutingLayerId top_layer;
  eccdb::TechRoutingLayerId entry_layer;
  eccdb::TechRoutingLayerId exit_layer;
  int32_t cut_size_x = 0;
  int32_t cut_size_y = 0;
  int32_t cut_spacing_x = 0;
  int32_t cut_spacing_y = 0;
  int32_t bottom_enclosure_x = 0;
  int32_t bottom_enclosure_y = 0;
  int32_t top_enclosure_x = 0;
  int32_t top_enclosure_y = 0;
  uint32_t rows = 1;
  uint32_t columns = 1;
  std::string cut_pattern;

  uint32_t flags() const
  {
    return eccdb::DesignGeneratedViaFlag::kHasRowCol | (cut_pattern.empty() ? 0u : eccdb::DesignGeneratedViaFlag::kHasCutPattern);
  }
};

struct PgViaEdge
{
  eccdb::TechRoutingLayerId entry;
  eccdb::TechRoutingLayerId exit;
  eccdb::TechCutLayerId cut;
  eccdb::TechRoutingLayerId stack_base;
};



std::vector<PgViaEdge> pgViaEdges(const eccdb::PhysicalDesignService& physical, const PgViaTechnology& technology,
                                  const PGSegment& segment)
{
  const auto entry = requireRoutingLayer(physical, segment.get_bottom_layer_name());
  const auto exit = requireRoutingLayer(physical, segment.get_top_layer_name());
  if (entry == exit) {
    throw std::invalid_argument("iFP native PG VIA requires distinct routing layers");
  }

  const auto find_index = [&](eccdb::TechRoutingLayerId layer) {
    const auto found = std::find_if(technology.routing_layers.begin(), technology.routing_layers.end(),
                                    [layer](const auto& candidate) { return candidate.id == layer; });
    if (found == technology.routing_layers.end()) {
      throw std::invalid_argument("iFP native PG VIA routing layer is absent from the technology stack");
    }
    return static_cast<std::size_t>(std::distance(technology.routing_layers.begin(), found));
  };
  const auto entry_index = find_index(entry);
  const auto exit_index = find_index(exit);

  eccdb::TechCutLayerId requested_cut;
  if (!segment.get_cut_layer_name().empty()) {
    const auto generic = physical.tech().findLayer(segment.get_cut_layer_name());
    if (!generic || physical.layerKind(generic) != eccdb::GeometryLayerKind::kCut) {
      throw std::invalid_argument("iFP native PG VIA references an unknown cut layer: " + segment.get_cut_layer_name());
    }
    requested_cut = eccdb::TechCutLayerId{generic.entity()};
  }

  std::vector<PgViaEdge> edges;
  const auto first = std::min(entry_index, exit_index);
  const auto last = std::max(entry_index, exit_index);
  edges.reserve(last - first);
  bool matched_requested_cut = !requested_cut;
  for (auto index = first; index < last; ++index) {
    const auto& lower = technology.routing_layers[index];
    const auto& upper = technology.routing_layers[index + 1];
    std::vector<eccdb::TechCutLayerId> cuts;
    for (const auto& cut : technology.cut_layers) {
      if (cut.position > lower.position && cut.position < upper.position) {
        cuts.push_back(cut.id);
      }
    }
    eccdb::TechCutLayerId selected_cut;
    if (requested_cut && std::find(cuts.begin(), cuts.end(), requested_cut) != cuts.end()) {
      selected_cut = requested_cut;
      matched_requested_cut = true;
    } else if (cuts.size() == 1u) {
      selected_cut = cuts.front();
    } else {
      throw std::invalid_argument("iFP native PG VIA cannot resolve a unique cut layer between "
                                  + physical.layerInfo(eccdb::TechLayerId{lower.id.entity()}).name + " and "
                                  + physical.layerInfo(eccdb::TechLayerId{upper.id.entity()}).name);
    }
    edges.push_back({lower.id, upper.id, selected_cut, technology.routing_layers[first].id});
  }
  if (!matched_requested_cut) {
    throw std::invalid_argument("iFP native PG VIA cut layer is outside the requested routing stack: "
                                + segment.get_cut_layer_name());
  }
  if (entry_index > exit_index) {
    std::reverse(edges.begin(), edges.end());
    for (auto& edge : edges) {
      std::swap(edge.entry, edge.exit);
    }
  }
  return edges;
}

// The requested rectangle bounds the via. Each metal layer starts at its
// own rule enclosure and grows only when its minimum area requires it.
struct PadAxis
{
  int64_t cuts;
  int64_t enclosure;
  int64_t limit;

  int64_t span() const { return cuts + 2 * enclosure; }
};

std::optional<eccdb::Point> fitPgEnclosure(PadAxis x, PadAxis y, int64_t area, int64_t grid)
{
  if (x.span() * y.span() >= area)
    return eccdb::Point{static_cast<int32_t>(x.enclosure), static_cast<int32_t>(y.enclosure)};

  x.limit = x.limit / grid * grid;
  y.limit = y.limit / grid * grid;
  if (x.limit < x.enclosure || y.limit < y.enclosure || (x.cuts + 2 * x.limit) * (y.cuts + 2 * y.limit) < area)
    return std::nullopt;

  const auto grow = [area, grid](PadAxis& axis, int64_t other_span) {
    const int64_t required = 1 + (area - 1) / other_span;
    const int64_t extra = std::max<int64_t>(0, required - axis.cuts);
    const int64_t aligned = (extra + 2 * grid - 1) / (2 * grid) * grid;
    axis.enclosure = std::clamp(aligned, axis.enclosure, axis.limit);
  };

  // Match iFP's X-first tie break after minimizing growth, then area.
  std::optional<eccdb::Point> best;
  std::pair<int64_t, int64_t> best_cost;
  for (bool vertical_first : {false, true}) {
    auto a = x;
    auto b = y;
    auto& first = vertical_first ? b : a;
    auto& second = vertical_first ? a : b;
    grow(first, second.span());
    grow(second, first.span());
    const auto cost = std::pair{a.enclosure + b.enclosure, a.span() * b.span()};
    if (!best || cost < best_cost) {
      best_cost = cost;
      best = eccdb::Point{static_cast<int32_t>(a.enclosure), static_cast<int32_t>(b.enclosure)};
    }
  }
  return best;
}

std::optional<GeneratedPgViaSpec> generatedPgViaSpec(const eccdb::PhysicalDesignService& physical,
                                                    const PgViaTechnology& technology, const PgViaEdge& edge,
                                                    const PGSegment& segment)
{
  const auto candidates = technology.rules_by_cut.find(edge.cut.packed());
  if (candidates == technology.rules_by_cut.end()) {
    return std::nullopt;
  }

  const auto& storage = physical.tech().cutLayerStorage();
  const auto limits = eccdb_detail::cutSpacings(storage, edge.cut);
  const auto& via_rules = physical.tech().viaRuleGenerateStorage();
  for (const auto selected : candidates->second) {
    const auto& bottom = via_rules.bottomLayer(selected);
    const auto& cut = via_rules.cutLayer(selected);
    const auto& top = via_rules.topLayer(selected);
    if (bottom.layer.kind != eccdb::TechConductorLayerKind::kRouting
        || top.layer.kind != eccdb::TechConductorLayerKind::kRouting) {
      continue;
    }
    const auto bottom_layer = eccdb::TechRoutingLayerId{bottom.layer.entity};
    const auto top_layer = eccdb::TechRoutingLayerId{top.layer.entity};
    if (!((bottom_layer == edge.entry && top_layer == edge.exit) || (bottom_layer == edge.exit && top_layer == edge.entry))) {
      continue;
    }

    int64_t cut_size_x = static_cast<int64_t>(cut.cut_rect.ur_x) - cut.cut_rect.ll_x;
    int64_t cut_size_y = static_cast<int64_t>(cut.cut_rect.ur_y) - cut.cut_rect.ll_y;
    if (cut_size_x <= 0 || cut_size_y <= 0) {
      const auto& cut_layer = physical.cutLayer(cut.layer);
      cut_size_x = cut_layer.width;
      cut_size_y = cut_layer.width;
    }
    if (cut_size_x <= 0 || cut_size_y <= 0 || cut_size_x > std::numeric_limits<int32_t>::max()
        || cut_size_y > std::numeric_limits<int32_t>::max()) {
      continue;
    }
    // GENERATE SPACING is pitch; generated-VIA CUTSPACING is the gap.
    const auto min_pitch_x = eccdb_detail::resolveCutPitch(limits, cut.spacing_x, cut_size_x, cut_size_y);
    const auto min_pitch_y = eccdb_detail::resolveCutPitch(limits, cut.spacing_y, cut_size_y, cut_size_x);
    const int64_t requested_width = segment.get_via_width() > 0 ? segment.get_via_width() : cut_size_x;
    const int64_t requested_height = segment.get_via_height() > 0 ? segment.get_via_height() : cut_size_y;

    struct Choice
    {
      uint32_t rows = 0;
      uint32_t columns = 0;
      uint64_t cuts = 0;
      int32_t pitch_x = 0;
      int32_t pitch_y = 0;
      eccdb::Point bottom;
      eccdb::Point top;
    };
    Choice best;
    const auto grid = std::max(physical.manufacturingGrid().value_or(1), 1);
    for (int bottom_swap = 0; bottom_swap < 2; ++bottom_swap) {
      const int64_t bottom_x = std::max(bottom_swap == 0 ? bottom.enclosure_overhang1 : bottom.enclosure_overhang2, 0);
      const int64_t bottom_y = std::max(bottom_swap == 0 ? bottom.enclosure_overhang2 : bottom.enclosure_overhang1, 0);
      for (int top_swap = 0; top_swap < 2; ++top_swap) {
        const int64_t top_x = std::max(top_swap == 0 ? top.enclosure_overhang1 : top.enclosure_overhang2, 0);
        const int64_t top_y = std::max(top_swap == 0 ? top.enclosure_overhang2 : top.enclosure_overhang1, 0);
        const int64_t minimum_width = cut_size_x + 2 * std::max(bottom_x, top_x);
        const int64_t minimum_height = cut_size_y + 2 * std::max(bottom_y, top_y);
        if (requested_width < minimum_width || requested_height < minimum_height) {
          continue;
        }
        const auto array = eccdb_detail::resolveCutArray(storage, cut.layer, cut_size_x, cut_size_y,
            requested_width - 2 * std::max(bottom_x, top_x), requested_height - 2 * std::max(bottom_y, top_y),
            min_pitch_x, min_pitch_y, grid);
        const auto rows = static_cast<uint32_t>(array.row_num);
        const auto columns = static_cast<uint32_t>(array.col_num);
        const auto cuts = static_cast<uint64_t>(rows) * columns;
        if (cuts <= best.cuts)
          continue;
        const int64_t width = cut_size_x + int64_t{columns - 1u} * array.cut_pitch_x;
        const int64_t height = cut_size_y + int64_t{rows - 1u} * array.cut_pitch_y;
        const auto fit = [&](eccdb::TechRoutingLayerId layer, int64_t x, int64_t y) {
          return fitPgEnclosure({width, x, (requested_width - width) / 2}, {height, y, (requested_height - height) / 2},
                                physical.routingLayer(layer).area, grid);
        };
        const auto lower = fit(bottom_layer, bottom_x, bottom_y);
        const auto upper = fit(top_layer, top_x, top_y);
        if (lower && upper)
          best = Choice{.rows = rows, .columns = columns, .cuts = cuts, .pitch_x = array.cut_pitch_x,
                        .pitch_y = array.cut_pitch_y, .bottom = *lower, .top = *upper};
      }
    }
    if (best.cuts == 0) {
      continue;
    }
    return GeneratedPgViaSpec{.rule = selected,
                              .bottom_layer = bottom_layer,
                              .cut_layer = cut.layer,
                              .top_layer = top_layer,
                              .entry_layer = edge.entry,
                              .exit_layer = edge.exit,
                              .cut_size_x = static_cast<int32_t>(cut_size_x),
                              .cut_size_y = static_cast<int32_t>(cut_size_y),
                              .cut_spacing_x = static_cast<int32_t>(best.pitch_x - cut_size_x),
                              .cut_spacing_y = static_cast<int32_t>(best.pitch_y - cut_size_y),
                              .bottom_enclosure_x = best.bottom.x,
                              .bottom_enclosure_y = best.bottom.y,
                              .top_enclosure_x = best.top.x,
                              .top_enclosure_y = best.top.y,
                              .rows = best.rows,
                              .columns = best.columns,
                              .cut_pattern = eccdb_detail::cutPattern(best.rows, best.columns, eccdb_detail::arrayCutMinimum(storage, cut.layer))};
  }
  return std::nullopt;
}

// A followpin is centered on a row boundary. A cell placed later can
// expose either edge of its master to the via, even after mirroring.
int32_t coreViaHeightLimit(const eccdb::PhysicalDesignService& physical, eccdb::TechRoutingLayerId layer, int32_t width)
{
  const int32_t grid = std::max(physical.manufacturingGrid().value_or(1), 1);
  const int32_t base_spacing = physical.routingSpacing(layer, 0);
  int32_t limit = std::numeric_limits<int32_t>::max();
  physical.forEachMaster([&](auto id, const eccdb::LibraryCellMaster& master) {
    using Type = eccdb::LibraryCellMasterType;
    if (master.type < Type::kCore || master.type > Type::kCoreWelltap || master.height == 0) {
      return;
    }
    const auto inspect = [&](const eccdb::PhysicalLayerRect& shape) {
      if (shape.layer.entity() != layer.entity()) {
        return;
      }
      const auto& rect = shape.rectangle;
      const auto cell_height = static_cast<int32_t>(master.height);
      const int32_t distance = std::min(rect.ll_y > 0 ? rect.ll_y : cell_height,
                                        rect.ur_y < cell_height ? cell_height - rect.ur_y : cell_height);
      if (distance >= cell_height || distance <= base_spacing) {
        return;
      }
      const int32_t dx = rect.ur_x - rect.ll_x;
      const int32_t shape_width = std::min(dx, rect.ur_y - rect.ll_y);
      const int32_t prl = std::min(width, dx);
      // LEF effective width is the smaller dimension of each metal pad.
      int32_t half = std::min(distance - base_spacing, std::numeric_limits<int32_t>::max() / 2) / grid * grid;
      while (half > 0) {
        const int32_t effective_width = std::max(std::min(width, 2 * half), shape_width);
        const auto spacing = physical.routingSpacing(layer, effective_width, prl);
        if (distance - half >= spacing) {
          limit = std::min(limit, 2 * half);
          break;
        }
        half = (distance - spacing) / grid * grid;
      }
    };
    const auto visitor = eccdb_detail::routingRectangles(physical, inspect);
    physical.forEachMasterObstructionGeometry(id, visitor);
    for (auto term_id : physical.library().masterTermStorage().masterTerms(id)) {
      const auto use = physical.masterTerm(term_id).use;
      if (use == eccdb::LibraryMasterTermUse::kGround || use == eccdb::LibraryMasterTermUse::kPower) {
        continue;
      }
      for (auto port : physical.masterPorts(term_id)) {
        physical.forEachMasterPinGeometry(port, visitor);
      }
    }
  });
  return limit;
}

PGSegment effectiveViaSegment(const eccdb::PhysicalDesignService& physical, PgViaTechnology& technology,
                              const PgViaEdge& edge, const PGSegment& segment)
{
  const int32_t width = segment.get_via_width();
  if (!segment.is_followpin_via() || width <= 0) {
    return segment;
  }
  // Both cuts adjacent to an intermediate layer land on that layer.
  // Only the lowest rail itself is exempt from the cell-edge limit.
  int32_t height = segment.get_via_height();
  for (const auto layer : {edge.entry, edge.exit}) {
    if (layer == edge.stack_base) {
      continue;
    }
    auto [it, inserted] = technology.followpin_limits.try_emplace(std::pair{layer.packed(), width});
    if (inserted) {
      it->second = coreViaHeightLimit(physical, layer, width);
    }
    height = std::min(height, it->second);
  }
  if (height >= segment.get_via_height()) {
    return segment;
  }
  auto capped = segment;
  capped.set_via_height(height);
  const auto spec = generatedPgViaSpec(physical, technology, edge, capped);
  if (!spec) {
    return segment;
  }
  const eccdb::ViaArrayGeometry array({}, spec->rows, spec->columns, {spec->cut_size_x, spec->cut_size_y},
                                      {spec->cut_spacing_x, spec->cut_spacing_y});
  const auto legal = [&](eccdb::TechRoutingLayerId layer, eccdb::Point enclosure) {
    const auto pad = array.enclosure(enclosure);
    const int32_t dx = pad.ur_x - pad.ll_x;
    const int32_t dy = pad.ur_y - pad.ll_y;
    const auto& metal = physical.routingLayer(layer);
    return std::min(dx, dy) >= metal.min_width && int64_t{dx} * dy >= metal.area;
  };
  if (!legal(spec->bottom_layer, {spec->bottom_enclosure_x, spec->bottom_enclosure_y})
      || !legal(spec->top_layer, {spec->top_enclosure_x, spec->top_enclosure_y})) {
    return segment;
  }
  return capped;
}

bool sameGeneratedPgVia(const eccdb::DesignVia& via, const GeneratedPgViaSpec& spec) noexcept
{
  if (via.flags != eccdb::DesignViaFlag::kGenerated) {
    return false;
  }
  const auto& generated = via.generated;
  return generated.flags == spec.flags() && generated.cut_pattern == spec.cut_pattern && generated.via_rule == spec.rule
         && generated.bottom_layer == spec.bottom_layer && generated.cut_layer == spec.cut_layer
         && generated.top_layer == spec.top_layer && generated.cut_size_x == spec.cut_size_x && generated.cut_size_y == spec.cut_size_y
         && generated.cut_spacing_x == spec.cut_spacing_x && generated.cut_spacing_y == spec.cut_spacing_y
         && generated.bottom_enclosure_x == spec.bottom_enclosure_x && generated.bottom_enclosure_y == spec.bottom_enclosure_y
         && generated.top_enclosure_x == spec.top_enclosure_x && generated.top_enclosure_y == spec.top_enclosure_y
         && generated.row_count == spec.rows && generated.column_count == spec.columns;
}

eccdb::DesignViaId getOrCreateGeneratedPgVia(eccdb::RoutingService& routing, const PgViaTechnology& technology,
                                             const GeneratedPgViaSpec& spec, std::string_view preferred_name,
                                             std::unordered_map<std::string, eccdb::DesignViaId>& cache)
{
  // iDB names generated PG vias after the cut layer and requested enclosure
  // dimensions (for example VIA1_1000x160).  Keep that name as the canonical
  // design-VIA name; the fallback suffix is only for a real name collision.
  const auto key = std::string{preferred_name} + ":" + std::to_string(spec.rule.packed()) + ":"
                   + std::to_string(spec.cut_size_x) + "x"
                   + std::to_string(spec.cut_size_y) + ":" + std::to_string(spec.rows) + "x" + std::to_string(spec.columns)
                   + ":" + std::to_string(spec.cut_spacing_x) + "," + std::to_string(spec.cut_spacing_y)
                   + ":" + std::to_string(spec.bottom_enclosure_x) + "," + std::to_string(spec.bottom_enclosure_y)
                   + ":" + std::to_string(spec.top_enclosure_x) + "," + std::to_string(spec.top_enclosure_y) + ":" + spec.cut_pattern;
  if (const auto found = cache.find(key); found != cache.end()) {
    return found->second;
  }

  const auto base_name = std::string{preferred_name};
  auto name = base_name;
  eccdb::DesignViaId existing;
  for (uint32_t suffix = 1;; ++suffix) {
    existing = routing.findVia(name);
    if (!technology.tech_vias.contains(name) && (!existing || sameGeneratedPgVia(routing.via(existing), spec))) {
      break;
    }
    name = base_name + "_" + std::to_string(suffix);
  }
  if (existing) {
    cache.emplace(key, existing);
    return existing;
  }

  const auto created = routing.createVia(eccdb::DesignVia{
      .name = name,
      .flags = eccdb::DesignViaFlag::kGenerated,
      .generated = {.via_rule = spec.rule,
                    .bottom_layer = spec.bottom_layer,
                    .cut_layer = spec.cut_layer,
                    .top_layer = spec.top_layer,
                    .flags = spec.flags(),
                    .cut_size_x = spec.cut_size_x,
                    .cut_size_y = spec.cut_size_y,
                    .cut_spacing_x = spec.cut_spacing_x,
                    .cut_spacing_y = spec.cut_spacing_y,
                    .bottom_enclosure_x = spec.bottom_enclosure_x,
                    .bottom_enclosure_y = spec.bottom_enclosure_y,
                    .top_enclosure_x = spec.top_enclosure_x,
                    .top_enclosure_y = spec.top_enclosure_y,
                    .row_count = spec.rows,
                    .column_count = spec.columns,
                    .cut_pattern = spec.cut_pattern}});
  cache.emplace(key, created);
  return created;
}

bool compatiblePgVia(const eccdb::PhysicalDesignService& physical, const PgViaEdge& edge, const eccdb::DesignWireVia& via,
                     const std::optional<GeneratedPgViaSpec>& spec)
{
  try {
    const auto layers = physical.routingViaLayers(via.tech_via, via.design_via);
    if (!((layers.bottom == edge.entry && layers.top == edge.exit) || (layers.bottom == edge.exit && layers.top == edge.entry))) {
      return false;
    }
    if (via.design_via) {
      const auto& design_via = physical.design().routingStorage().via(via.design_via);
      if (design_via.flags & eccdb::DesignViaFlag::kGenerated) return spec && sameGeneratedPgVia(design_via, *spec);
    }
    const auto& masters = physical.tech().viaMasterStorage();
    if (via.tech_via && masters.hasGeneratedViaMaster(via.tech_via)) {
      const auto& gen = masters.generatedViaMaster(via.tech_via);
      if (!spec || gen.via_rule_generate != spec->rule || gen.row_count != spec->rows || gen.column_count != spec->columns
          || gen.cut_spacing_x != spec->cut_spacing_x || gen.cut_spacing_y != spec->cut_spacing_y || gen.pattern != spec->cut_pattern) return false;
    }

    std::vector<eccdb::Rect> cuts;
    std::vector<eccdb::Rect> bottom;
    std::vector<eccdb::Rect> top;
    bool other_cut = false;
    const auto collect = [&](eccdb::TechLayerId layer, const eccdb::Rect& box) {
      if (box.ll_x >= box.ur_x || box.ll_y >= box.ur_y) return;
      if (layer.entity() == edge.cut.entity()) cuts.push_back(box);
      else if (layer.entity() == layers.bottom.entity()) bottom.push_back(box);
      else if (layer.entity() == layers.top.entity()) top.push_back(box);
      else if (physical.layerKind(layer) == eccdb::GeometryLayerKind::kCut) other_cut = true;
    };
    const eccdb::PhysicalGeometryVisitor visitor{
        .rectangle = [&](const auto& r) { collect(r.layer, r.rectangle); },
        .polygon = [&](const auto& p) {
          for (const auto& box : eccdb::decomposePolygonToRectangles(p.points)) collect(p.layer, box);
        }};
    if (via.design_via) physical.forEachDesignViaGeometry(via.design_via, visitor);
    else physical.forEachTechViaGeometry(via.tech_via, visitor);
    if (bottom.empty() || top.empty() || cuts.empty() || other_cut) return false;
    const int32_t grid = std::max(1, physical.manufacturingGrid().value_or(1));
    for (const auto& cut : cuts) {
      if (cut.ll_x % grid || cut.ll_y % grid || cut.ur_x % grid || cut.ur_y % grid) return false;
    }
    // Keep supporting fixed-only technologies. With a rule, require the same landing pads and cut envelope.
    if (spec) {
      const eccdb::ViaArrayGeometry array({}, spec->rows, spec->columns, {spec->cut_size_x, spec->cut_size_y},
                                         {spec->cut_spacing_x, spec->cut_spacing_y});
      if (bottom.size() != 1 || top.size() != 1
          || bottom.front() != array.enclosure({spec->bottom_enclosure_x, spec->bottom_enclosure_y})
          || top.front() != array.enclosure({spec->top_enclosure_x, spec->top_enclosure_y})) return false;
      const auto bounds = array.enclosure();
      for (const auto& cut : cuts) {
        if (int64_t{cut.ur_x} - cut.ll_x != spec->cut_size_x || int64_t{cut.ur_y} - cut.ll_y != spec->cut_size_y
            || cut.ll_x < bounds.ll_x || cut.ur_x > bounds.ur_x || cut.ll_y < bounds.ll_y || cut.ur_y > bounds.ur_y) return false;
      }
    }
    return eccdb_detail::validFixedCuts(cuts, eccdb_detail::cutSpacings(physical.tech().cutLayerStorage(), edge.cut));
  } catch (const std::logic_error&) {
    return false;
  } catch (const std::overflow_error&) {
    return false;
  }
}

std::string pgViaName(const eccdb::PhysicalDesignService& physical, const PgViaEdge& edge, const PGSegment& segment)
{
  return physical.layerInfo(eccdb::TechLayerId{edge.cut.entity()}).name + "_" + std::to_string(segment.get_via_width())
         + "x" + std::to_string(segment.get_via_height());
}

eccdb::DesignWireVia existingPgVia(const eccdb::PhysicalDesignService& physical, const PgViaTechnology& technology,
                                   const PgViaEdge& edge, const std::string& name, const std::optional<GeneratedPgViaSpec>& spec)
{
  const auto design_via = physical.design().routingStorage().findVia(name);
  const auto tech = technology.tech_vias.find(name);
  // A DEF reference cannot disambiguate Design/Tech VIAs with the same name.
  if (static_cast<bool>(design_via) == (tech != technology.tech_vias.end())) return {};
  const auto via = design_via ? eccdb::DesignWireVia{.design_via = design_via} : eccdb::DesignWireVia{.tech_via = tech->second};
  return compatiblePgVia(physical, edge, via, spec) ? via : eccdb::DesignWireVia{};
}

eccdb::DesignWireVia resolvePgVia(const eccdb::PhysicalDesignService& physical, eccdb::RoutingService& routing,
                                  const PgViaTechnology& technology, const PgViaEdge& edge, const PGSegment& segment,
                                  std::unordered_map<std::string, eccdb::DesignWireVia>& resolved,
                                  std::unordered_map<std::string, eccdb::DesignViaId>& generated)
{
  const auto& cut_name = physical.layerInfo(eccdb::TechLayerId{edge.cut.entity()}).name;
  const auto name = pgViaName(physical, edge, segment);
  if (const auto found = resolved.find(name); found != resolved.end()) {
    return found->second;
  }

  const auto spec = generatedPgViaSpec(physical, technology, edge, segment);
  const auto candidate = existingPgVia(physical, technology, edge, name, spec);
  if (candidate.tech_via || candidate.design_via) {
    resolved.emplace(name, candidate);
    return candidate;
  }
  if (!spec) {
    throw std::invalid_argument("iFP native PG VIA has no compatible existing VIA or satisfiable VIARULE GENERATE for "
                                + physical.layerInfo(eccdb::TechLayerId{edge.entry.entity()}).name + " to "
                                + physical.layerInfo(eccdb::TechLayerId{edge.exit.entity()}).name + " using " + cut_name
                                + " (requested " + std::to_string(segment.get_via_width()) + "x"
                                + std::to_string(segment.get_via_height()) + ")");
  }
  const eccdb::DesignWireVia result{.design_via = getOrCreateGeneratedPgVia(routing, technology, *spec, name, generated)};
  resolved.emplace(name, result);
  return result;
}

void writePgSegmentsImpl(eccdb::DatabaseContext& context, Database& database, FPInterface& interface)
{
  const eccdb::PhysicalDesignService physical{context};
  std::optional<PgViaTechnology> via_technology;
  eccdb::RoutingService routing{context};
  std::map<std::string, eccdb::DesignWireId> wires;
  std::set<std::string> regenerated;
  for (const auto& net : database.get_pg_net_list()) {
    if (net.get_generated()) regenerated.insert(net.get_name());
  }
  std::unordered_map<std::string, eccdb::DesignViaId> generated_vias;
  std::unordered_map<std::string, eccdb::DesignWireVia> resolved_vias;
  std::map<std::pair<std::string, std::string>, std::vector<PGSegment*>> lines;
  for (auto& segment : database.get_pg_segment_list()) {
    if (segment.get_generated() && segment.is_line() && segment.get_type() != PGSegmentType::kFollowPin
        && segment.get_type() != PGSegmentType::kRing) {
      lines[{segment.get_net_name(), segment.get_layer_name()}].push_back(&segment);
    }
  }

  struct PreparedVia
  {
    eccdb::DesignWireVia via;
    eccdb::TechRoutingLayerId entry_layer;
    eccdb::TechRoutingLayerId exit_layer;
  };
  std::unordered_map<const PGSegment*, std::vector<PreparedVia>> prepared_vias;
  for (auto& segment : database.get_pg_segment_list()) {
    if (!segment.get_generated() || segment.get_type() != PGSegmentType::kVia) {
      continue;
    }
    if (!via_technology) {
      via_technology.emplace(physical);
    }
    const auto edges = pgViaEdges(physical, *via_technology, segment);
    auto& prepared = prepared_vias[&segment];
    prepared.reserve(edges.size());
    for (const auto& edge : edges) {
      const auto effective = effectiveViaSegment(physical, *via_technology, edge, segment);
      const auto via = resolvePgVia(physical, routing, *via_technology, edge, effective, resolved_vias, generated_vias);
      prepared.push_back({via, edge.entry, edge.exit});
      const auto adjust_line = [&](eccdb::TechLayerId layer, const eccdb::Rect& enclosure) {
        const auto candidates = lines.find({segment.get_net_name(), physical.layerInfo(layer).name});
        if (candidates != lines.end()) {
          interface.adjustLineSegmentByViaEnclosure(candidates->second, enclosure.ll_x, enclosure.ll_y, enclosure.ur_x, enclosure.ur_y);
        }
      };
      // Reuse iFP's pure stripe-coverage algorithm. EccDB supplies concrete
      // enclosure geometry through its Service, including every stacked edge.
      const eccdb::PhysicalGeometryVisitor visitor{
          .rectangle = [&](const eccdb::PhysicalLayerRect& rectangle) {
            if (physical.layerKind(rectangle.layer) == eccdb::GeometryLayerKind::kRouting) {
              adjust_line(rectangle.layer, rectangle.rectangle);
            }
          },
          .polygon = [&](const eccdb::PhysicalLayerPolygon& polygon) {
            if (polygon.points.empty() || physical.layerKind(polygon.layer) != eccdb::GeometryLayerKind::kRouting) {
              return;
            }
            adjust_line(polygon.layer, eccdb::pointBounds(polygon.points));
          }};
      const eccdb::Point origin{segment.get_start_x(), segment.get_start_y()};
      if (via.design_via) {
        physical.forEachDesignViaGeometry(via.design_via, origin, eccdb::DesignOrientation::kN, visitor);
      } else {
        physical.forEachTechViaGeometry(via.tech_via, origin, eccdb::DesignOrientation::kN, visitor);
      }
    }
  }

  for (auto& segment : database.get_pg_segment_list()) {
    if (!segment.get_generated()) {
      continue;
    }
    const auto net = physical.design().netlistStorage().findSpecialNet(segment.get_net_name());
    if (!net) {
      throw std::invalid_argument("iFP native PG segment references a missing special net: " + segment.get_net_name()
                                  + " (type=" + std::to_string(static_cast<int>(segment.get_type())) + ", layer="
                                  + segment.get_layer_name() + ", bottom=" + segment.get_bottom_layer_name() + ", top="
                                  + segment.get_top_layer_name() + ", origin=" + std::to_string(segment.get_start_x()) + ","
                                  + std::to_string(segment.get_start_y()) + ")");
    }
    auto [wire_it, inserted] = wires.try_emplace(segment.get_net_name());
    if (inserted) {
      // A full PDN rebuild planned around retained geometry only. Replace the
      // old special routing once, leaving incremental edits to imported nets additive.
      if (regenerated.contains(segment.get_net_name())) {
        const auto& storage = physical.design().routingStorage();
        for (const auto wire : storage.wires(net)) {
          static_cast<void>(routing.destroyWire(wire));
        }
        while (!storage.netShapes(net).empty()) {
          if (!routing.destroyNetShape(net, storage.netShapes(net).back().id)) {
            throw std::runtime_error("Failed to replace special routing on " + segment.get_net_name());
          }
        }
      }
      wire_it->second = routing.createWire(eccdb::DesignWire{.net = net, .status = eccdb::DesignWireStatus::kFixed});
    }
    if (segment.get_type() == PGSegmentType::kVia) {
      for (const auto& prepared : prepared_vias.at(&segment)) {
        const eccdb::DesignRouteShape shape{
            .wire = wire_it->second,
            .layer = prepared.entry_layer,
            .flags = eccdb::DesignWirePathFlag::kHasWidth | eccdb::DesignWirePathFlag::kHasShape,
            .geometry = eccdb::DesignRouteVia{.origin = {.position = {segment.get_start_x(), segment.get_start_y()}},
                                               .via = prepared.via,
                                               .exit_layer = prepared.exit_layer}};
        static_cast<void>(routing.createShape(wire_it->second, shape,
                                              eccdb::DesignRouteShapeAttributes{.width = 0, .shape = "STRIPE"}));
      }
    } else {
      if (!segment.is_line()) {
        throw std::runtime_error("iFP native PG output encountered an unsupported segment type");
      }
      const auto layer = requireRoutingLayer(physical, segment.get_layer_name());
      const auto width = segment.get_width();
      if (width <= 0) {
        throw std::invalid_argument("iFP native PG segment width must be positive");
      }
      const eccdb::DesignRouteShape shape{
          .wire = wire_it->second,
          .layer = layer,
          .flags = eccdb::DesignWirePathFlag::kHasWidth | eccdb::DesignWirePathFlag::kHasShape,
          .geometry = eccdb::DesignRouteSegment{.begin = {.position = {segment.get_start_x(), segment.get_start_y()}},
                                                 .end = {.position = {segment.get_end_x(), segment.get_end_y()}}}};
      const char* shape_name = "STRIPE";
      switch (segment.get_type()) {
        case PGSegmentType::kFollowPin: shape_name = "FOLLOWPIN"; break;
        case PGSegmentType::kRing: shape_name = "RING"; break;
        case PGSegmentType::kBlockWire: shape_name = "BLOCKWIRE"; break;
        case PGSegmentType::kIoWire: shape_name = "IOWIRE"; break;
        default: break;
      }
      static_cast<void>(routing.createShape(wire_it->second, shape,
                                            eccdb::DesignRouteShapeAttributes{.width = width, .shape = shape_name}));
    }
    segment.set_generated(false);
  }
}

}  // namespace

namespace eccdb_detail {
void writePgSegments(eccdb::DatabaseContext& context, Database& database, FPInterface& interface)
{
  writePgSegmentsImpl(context, database, interface);
}
}  // namespace eccdb_detail

void EccdbFpSource::clearCaches()
{
  _via_technology.reset();
  _via_plans.clear();
  _cached_cuts = 0;
}

eccdb_detail::PgViaTechnology& EccdbFpSource::viaTechnology(const eccdb::PhysicalDesignService& physical)
{
  const auto revision = _database_context->revision();
  if (!_via_technology || revision != _via_revision) {
    clearCaches();
    _via_technology.emplace(physical);
    _via_revision = revision;
  }
  return *_via_technology;
}

PGCutSpacingRule EccdbFpSource::cutLayerSpacingRule(const std::string& name)
{
  const eccdb::PhysicalDesignService physical{*_database_context};
  const auto layer = physical.tech().findLayer(name);
  if (!layer || physical.layerKind(layer) != eccdb::GeometryLayerKind::kCut) return {};
  return eccdb_detail::cutSpacings(physical.tech().cutLayerStorage(), eccdb::TechCutLayerId{layer.entity()});
}

std::pair<int32_t, int32_t> EccdbFpSource::pgViaCutPitch(const std::string& name)
{
  if (!_database_context || !_database_context->technology()) return {};
  const eccdb::PhysicalDesignService physical{*_database_context};
  const auto layer = physical.tech().findLayer(name);
  if (!layer || physical.layerKind(layer) != eccdb::GeometryLayerKind::kCut) return {};
  const eccdb::TechCutLayerId id{layer.entity()};
  const auto& rules = viaTechnology(physical).rules_by_cut;
  const auto it = rules.find(id.packed());
  if (it == rules.end()) return {};
  const auto limits = eccdb_detail::cutSpacings(physical.tech().cutLayerStorage(), id);
  for (const auto rule : it->second) {
    const auto& cut = physical.tech().viaRuleGenerateStorage().cutLayer(rule);
    const int64_t width = int64_t{cut.cut_rect.ur_x} - cut.cut_rect.ll_x;
    const int64_t height = int64_t{cut.cut_rect.ur_y} - cut.cut_rect.ll_y;
    if (width <= 0 || height <= 0 || width > INT32_MAX || height > INT32_MAX) continue;
    return {eccdb_detail::resolveCutPitch(limits, cut.spacing_x, width, height),
            eccdb_detail::resolveCutPitch(limits, cut.spacing_y, height, width)};
  }
  return {};
}

std::vector<std::string> EccdbFpSource::pgViaCutLayerNames(const std::string& bottom, const std::string& top)
{
  const eccdb::PhysicalDesignService physical{*_database_context};
  const auto& technology = viaTechnology(physical);
  const auto lower = physical.tech().findLayer(bottom);
  const auto upper = physical.tech().findLayer(top);
  if (!lower || !upper || lower == upper) return {};
  std::optional<uint32_t> first, last;
  for (const auto& layer : technology.routing_layers) {
    if (layer.id.entity() == lower.entity()) first = layer.position;
    if (layer.id.entity() == upper.entity()) last = layer.position;
  }
  if (!first || !last) return {};
  if (*first > *last) std::swap(first, last);
  std::vector<std::string> names;
  for (const auto& cut : technology.cut_layers) {
    if (*first < cut.position && cut.position < *last) names.push_back(physical.layerInfo(eccdb::TechLayerId{cut.id.entity()}).name);
  }
  return names;
}

// Store generated arrays compactly so metal previews and count queries never allocate cut rectangles.
struct EccdbFpSource::PGViaPlan
{
  struct CutArray
  {
    std::string layer;
    eccdb::ViaArrayGeometry geometry;
    uint32_t rows;
    uint32_t columns;
    std::string pattern;
  };
  std::vector<PGViaLayerRect> metals;
  std::vector<std::variant<CutArray, PGViaLayerRect>> cuts;
  size_t cut_count = 0;
};

std::shared_ptr<const EccdbFpSource::PGViaPlan> EccdbFpSource::pgViaPlan(const PGSegment& segment)
{
  const eccdb::PhysicalDesignService physical{*_database_context};
  auto& technology = viaTechnology(physical);
  const auto& tech = physical.tech();
  const auto& storage = tech.cutLayerStorage();
  const auto& rules = tech.viaRuleGenerateStorage();
  std::vector<PgViaEdge> edges;
  try {
    edges = pgViaEdges(physical, technology, segment);
  } catch (const std::invalid_argument&) {
    return {};
  }
  if (!segment.get_cut_layer_name().empty() && edges.size() != 1) return {};

  // Direct technology edits need not bump the design revision. Include the rule values that affect fitting.
  std::vector<int64_t> signature{physical.manufacturingGrid().value_or(1)};
  std::vector<PGSegment> effective;
  bool cacheable = true;
  for (const auto& edge : edges) {
    effective.push_back(effectiveViaSegment(physical, technology, edge, segment));
    const auto name = pgViaName(physical, edge, effective.back());
    if (physical.design().routingStorage().findVia(name) || technology.tech_vias.contains(name)) cacheable = false;
    const auto limits = eccdb_detail::cutSpacings(storage, edge.cut);
    const auto spacing_ids = storage.spacingRules(edge.cut);
    signature.insert(signature.end(), {physical.routingLayer(edge.entry).area, physical.routingLayer(edge.exit).area,
        limits.same_net, limits.has_same_net, limits.prl, limits.prl_spacing,
        eccdb_detail::arrayCutMinimum(storage, edge.cut), physical.cutLayer(edge.cut).width, static_cast<int64_t>(spacing_ids.size())});
    for (auto id : spacing_ids) {
      const auto& rule = storage.spacingRule(id);
      signature.insert(signature.end(), {rule.flags, rule.spacing, rule.adjacent_cut_count, rule.adjacent_cut_within});
    }
    if (auto it = technology.rules_by_cut.find(edge.cut.packed()); it != technology.rules_by_cut.end()) {
      for (auto id : it->second) {
        const auto& cut = rules.cutLayer(id);
        const auto& lower = rules.bottomLayer(id);
        const auto& upper = rules.topLayer(id);
        signature.insert(signature.end(), {cut.cut_rect.ll_x, cut.cut_rect.ll_y, cut.cut_rect.ur_x, cut.cut_rect.ur_y,
            cut.spacing_x, cut.spacing_y, lower.enclosure_overhang1, lower.enclosure_overhang2,
            upper.enclosure_overhang1, upper.enclosure_overhang2});
      }
    }
  }
  PGViaKey key{segment.get_bottom_layer_name(), segment.get_top_layer_name(), segment.get_cut_layer_name(),
               segment.get_via_width(), segment.get_via_height(), segment.is_followpin_via(), std::move(signature)};
  if (cacheable) {
    if (auto it = _via_plans.find(key); it != _via_plans.end()) return it->second;
  }

  auto plan = std::make_shared<PGViaPlan>();
  const auto append = [&](eccdb::TechLayerId layer, const eccdb::Rect& box) {
    const auto& name = physical.layerInfo(layer).name;
    if (physical.layerKind(layer) == eccdb::GeometryLayerKind::kCut) {
      plan->cuts.emplace_back(PGViaLayerRect{name, box.ll_x, box.ll_y, box.ur_x, box.ur_y});
      ++plan->cut_count;
    } else if (physical.layerKind(layer) == eccdb::GeometryLayerKind::kRouting) {
      plan->metals.push_back({name, box.ll_x, box.ll_y, box.ur_x, box.ur_y});
    }
  };
  for (size_t index = 0; index < edges.size(); ++index) {
    const auto& edge = edges[index];
    const auto& actual = effective[index];
    const auto spec = generatedPgViaSpec(physical, technology, edge, actual);
    if (!cacheable) {
      const auto via = existingPgVia(physical, technology, edge, pgViaName(physical, edge, actual), spec);
      // A matching generated design via already has exactly this formula.
      const bool generated = via.design_via && (physical.design().routingStorage().via(via.design_via).flags & eccdb::DesignViaFlag::kGenerated);
      if (!generated && (via.design_via || via.tech_via)) {
        const eccdb::PhysicalGeometryVisitor visitor{
            .rectangle = [&](const auto& r) { append(r.layer, r.rectangle); },
            .polygon = [&](const auto& p) {
              for (const auto& box : eccdb::decomposePolygonToRectangles(p.points)) append(p.layer, box);
            }};
        if (via.design_via) physical.forEachDesignViaGeometry(via.design_via, visitor);
        else physical.forEachTechViaGeometry(via.tech_via, visitor);
        continue;
      }
    }
    if (!spec) return {};
    const eccdb::ViaArrayGeometry array({}, spec->rows, spec->columns, {spec->cut_size_x, spec->cut_size_y},
                                        {spec->cut_spacing_x, spec->cut_spacing_y});
    append(eccdb::TechLayerId{spec->bottom_layer.entity()}, array.enclosure({spec->bottom_enclosure_x, spec->bottom_enclosure_y}));
    append(eccdb::TechLayerId{spec->top_layer.entity()}, array.enclosure({spec->top_enclosure_x, spec->top_enclosure_y}));
    plan->cuts.emplace_back(PGViaPlan::CutArray{physical.layerInfo(eccdb::TechLayerId{edge.cut.entity()}).name,
                                                 array, spec->rows, spec->columns, spec->cut_pattern});
    if (spec->cut_pattern.empty()) {
      plan->cut_count += size_t{spec->rows} * spec->columns;
    } else {
      eccdb::detail::visitViaCuts(array, spec->rows, spec->columns, spec->cut_pattern, false, [&](auto) { ++plan->cut_count; });
    }
  }
  constexpr size_t max_cuts = 128 * 1024;
  if (cacheable && plan->cut_count <= max_cuts) {
    if (_via_plans.size() >= 2048 || _cached_cuts + plan->cut_count > max_cuts) {
      _via_plans.clear();
      _cached_cuts = 0;
    }
    _cached_cuts += plan->cut_count;
    _via_plans.emplace(std::move(key), plan);
  }
  return plan;
}

static void appendPlacedShape(std::vector<InstancePinShape>& shapes, const PGSegment& segment,
                              const std::string& layer, const eccdb::Rect& box)
{
  auto& shape = shapes.emplace_back();
  shape.set_layer_name(layer);
  const int64_t x = segment.get_start_x();
  const int64_t y = segment.get_start_y();
  shape.set_rect(eccdb::checkedDbu(x + box.ll_x), eccdb::checkedDbu(y + box.ll_y),
                 eccdb::checkedDbu(x + box.ur_x), eccdb::checkedDbu(y + box.ur_y));
}

std::vector<InstancePinShape> EccdbFpSource::pgViaShapes(const PGSegment& segment)
{
  std::vector<InstancePinShape> shapes;
  if (const auto plan = pgViaPlan(segment)) {
    shapes.reserve(plan->metals.size());
    for (const auto& box : plan->metals) appendPlacedShape(shapes, segment, box.layer_name, {box.ll_x, box.ll_y, box.ur_x, box.ur_y});
  }
  return shapes;
}

std::vector<InstancePinShape> EccdbFpSource::pgViaCutShapes(const PGSegment& segment)
{
  std::vector<InstancePinShape> shapes;
  if (const auto plan = pgViaPlan(segment)) {
    shapes.reserve(plan->cut_count);
    for (const auto& cut : plan->cuts) {
      if (const auto* box = std::get_if<PGViaLayerRect>(&cut)) {
        appendPlacedShape(shapes, segment, box->layer_name, {box->ll_x, box->ll_y, box->ur_x, box->ur_y});
        continue;
      }
      const auto& array = std::get<PGViaPlan::CutArray>(cut);
      eccdb::detail::visitViaCuts(array.geometry, array.rows, array.columns, array.pattern, false,
          [&](const auto& box) { appendPlacedShape(shapes, segment, array.layer, box); });
    }
  }
  return shapes;
}

size_t EccdbFpSource::pgViaCutCount(const PGSegment& segment)
{
  const auto plan = pgViaPlan(segment);
  return plan ? plan->cut_count : 0;
}

std::pair<int32_t, int32_t> EccdbFpSource::pgViaMinSize(const std::string& bottom, const std::string& top)
{
  const eccdb::PhysicalDesignService physical{*_database_context};
  const auto& technology = viaTechnology(physical);
  if (bottom == top || !physical.tech().findLayer(bottom) || !physical.tech().findLayer(top)) {
    return {};
  }
  PGSegment segment;
  segment.set_bottom_layer_name(bottom);
  segment.set_top_layer_name(top);
  std::pair<int32_t, int32_t> required;
  for (const auto& edge : pgViaEdges(physical, technology, segment)) {
    const auto rules = technology.rules_by_cut.find(edge.cut.packed());
    if (rules == technology.rules_by_cut.end()) {
      return {};
    }
    std::pair<int32_t, int32_t> best;
    int64_t best_span = std::numeric_limits<int64_t>::max();
    const auto& via_rules = physical.tech().viaRuleGenerateStorage();
    for (const auto rule : rules->second) {
      const auto& lower = via_rules.bottomLayer(rule);
      const auto& upper = via_rules.topLayer(rule);
      const auto& cut = via_rules.cutLayer(rule).cut_rect;
      for (const auto& [bx, by] : {std::pair{lower.enclosure_overhang1, lower.enclosure_overhang2},
                                    std::pair{lower.enclosure_overhang2, lower.enclosure_overhang1}}) {
        for (const auto& [tx, ty] : {std::pair{upper.enclosure_overhang1, upper.enclosure_overhang2},
                                      std::pair{upper.enclosure_overhang2, upper.enclosure_overhang1}}) {
          const auto width = cut.ur_x - cut.ll_x + 2 * std::max({bx, tx, 0});
          const auto height = cut.ur_y - cut.ll_y + 2 * std::max({by, ty, 0});
          const auto span = std::max(width, height);
          if (span < best_span) {
            best_span = span;
            best = {width, height};
          }
        }
      }
    }
    required.first = std::max(required.first, best.first);
    required.second = std::max(required.second, best.second);
  }
  return required;
}
}  // namespace ifp
