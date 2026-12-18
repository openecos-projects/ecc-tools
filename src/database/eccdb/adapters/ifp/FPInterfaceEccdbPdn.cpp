// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "tech/via_master/ViaArrayGeometry.h"
#include "FPInterfaceEccdb.h"

#include "FPInterface.hpp"
#include "FPInterfaceEccdbDetail.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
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

  int64_t unconditional_spacing = 0;
  int64_t center_spacing = 0;
  physical.forEachCutSpacingRule(edge.cut, [&](eccdb::TechCutSpacingRuleId, const eccdb::TechCutSpacingRule& spacing) {
    if (spacing.flags == 0u) {
      unconditional_spacing = std::max(unconditional_spacing, static_cast<int64_t>(spacing.spacing));
    } else if (spacing.flags == eccdb::TechCutSpacingRuleFlag::kCenterToCenter) {
      center_spacing = std::max(center_spacing, static_cast<int64_t>(spacing.spacing));
    }
  });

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
    const int64_t pitch_x = std::max({static_cast<int64_t>(cut.spacing_x), cut_size_x + unconditional_spacing, center_spacing});
    const int64_t pitch_y = std::max({static_cast<int64_t>(cut.spacing_y), cut_size_y + unconditional_spacing, center_spacing});
    const int64_t cut_spacing_x = pitch_x - cut_size_x;
    const int64_t cut_spacing_y = pitch_y - cut_size_y;
    if (cut_spacing_x > std::numeric_limits<int32_t>::max() || cut_spacing_y > std::numeric_limits<int32_t>::max()) {
      continue;
    }
    const int64_t requested_width = segment.get_via_width() > 0 ? segment.get_via_width() : cut_size_x;
    const int64_t requested_height = segment.get_via_height() > 0 ? segment.get_via_height() : cut_size_y;

    struct Choice
    {
      uint32_t rows = 0;
      uint32_t columns = 0;
      uint64_t cuts = 0;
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
        const auto columns = static_cast<uint32_t>(1 + (requested_width - minimum_width) / pitch_x);
        const auto rows = static_cast<uint32_t>(1 + (requested_height - minimum_height) / pitch_y);
        const auto cuts = static_cast<uint64_t>(rows) * columns;
        if (cuts <= best.cuts)
          continue;
        const int64_t width = cut_size_x + (columns - 1u) * pitch_x;
        const int64_t height = cut_size_y + (rows - 1u) * pitch_y;
        const auto fit = [&](eccdb::TechRoutingLayerId layer, int64_t x, int64_t y) {
          return fitPgEnclosure({width, x, (requested_width - width) / 2}, {height, y, (requested_height - height) / 2},
                                physical.routingLayer(layer).area, grid);
        };
        const auto lower = fit(bottom_layer, bottom_x, bottom_y);
        const auto upper = fit(top_layer, top_x, top_y);
        if (lower && upper)
          best = Choice{.rows = rows, .columns = columns, .cuts = cuts, .bottom = *lower, .top = *upper};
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
                              .cut_spacing_x = static_cast<int32_t>(cut_spacing_x),
                              .cut_spacing_y = static_cast<int32_t>(cut_spacing_y),
                              .bottom_enclosure_x = best.bottom.x,
                              .bottom_enclosure_y = best.bottom.y,
                              .top_enclosure_x = best.top.x,
                              .top_enclosure_y = best.top.y,
                              .rows = best.rows,
                              .columns = best.columns};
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
    const eccdb::PhysicalGeometryVisitor visitor{.rectangle = inspect};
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
  return generated.flags == eccdb::DesignGeneratedViaFlag::kHasRowCol && generated.via_rule == spec.rule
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
                   + ":" + std::to_string(spec.top_enclosure_x) + "," + std::to_string(spec.top_enclosure_y);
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
                    .flags = eccdb::DesignGeneratedViaFlag::kHasRowCol,
                    .cut_size_x = spec.cut_size_x,
                    .cut_size_y = spec.cut_size_y,
                    .cut_spacing_x = spec.cut_spacing_x,
                    .cut_spacing_y = spec.cut_spacing_y,
                    .bottom_enclosure_x = spec.bottom_enclosure_x,
                    .bottom_enclosure_y = spec.bottom_enclosure_y,
                    .top_enclosure_x = spec.top_enclosure_x,
                    .top_enclosure_y = spec.top_enclosure_y,
                    .row_count = spec.rows,
                    .column_count = spec.columns}});
  cache.emplace(key, created);
  return created;
}

bool compatiblePgVia(const eccdb::PhysicalDesignService& physical, const PgViaEdge& edge, const eccdb::DesignWireVia& via)
{
  try {
    const auto layers = physical.routingViaLayers(via.tech_via, via.design_via);
    if (!((layers.bottom == edge.entry && layers.top == edge.exit) || (layers.bottom == edge.exit && layers.top == edge.entry))) {
      return false;
    }

    bool entry_geometry = false;
    bool exit_geometry = false;
    bool cut_geometry = false;
    bool other_cut_geometry = false;
    const auto consider = [&](eccdb::TechLayerId layer, bool has_area) {
      if (!has_area) {
        return;
      }
      if (layer == eccdb::TechLayerId{edge.entry.entity()}) {
        entry_geometry = true;
      } else if (layer == eccdb::TechLayerId{edge.exit.entity()}) {
        exit_geometry = true;
      } else if (physical.layerKind(layer) == eccdb::GeometryLayerKind::kCut) {
        if (layer == eccdb::TechLayerId{edge.cut.entity()}) {
          cut_geometry = true;
        } else {
          other_cut_geometry = true;
        }
      }
    };
    const eccdb::PhysicalGeometryVisitor visitor{
        .rectangle = [&](const eccdb::PhysicalLayerRect& rectangle) {
          consider(rectangle.layer, rectangle.rectangle.ll_x < rectangle.rectangle.ur_x
                                        && rectangle.rectangle.ll_y < rectangle.rectangle.ur_y);
        },
        .polygon = [&](const eccdb::PhysicalLayerPolygon& polygon) {
          if (polygon.points.size() < 3u) {
            return;
          }
          int32_t min_x = polygon.points.front().x;
          int32_t min_y = polygon.points.front().y;
          int32_t max_x = min_x;
          int32_t max_y = min_y;
          for (const auto point : polygon.points) {
            min_x = std::min(min_x, point.x);
            min_y = std::min(min_y, point.y);
            max_x = std::max(max_x, point.x);
            max_y = std::max(max_y, point.y);
          }
          consider(polygon.layer, min_x < max_x && min_y < max_y);
        }};
    if (via.design_via) {
      physical.forEachDesignViaGeometry(via.design_via, visitor);
    } else {
      physical.forEachTechViaGeometry(via.tech_via, visitor);
    }
    return entry_geometry && exit_geometry && cut_geometry && !other_cut_geometry;
  } catch (const std::logic_error&) {
    return false;
  } catch (const std::overflow_error&) {
    return false;
  }
}

eccdb::DesignWireVia resolvePgVia(const eccdb::PhysicalDesignService& physical, eccdb::RoutingService& routing,
                                  const PgViaTechnology& technology, const PgViaEdge& edge, const PGSegment& segment,
                                  std::unordered_map<std::string, eccdb::DesignWireVia>& resolved,
                                  std::unordered_map<std::string, eccdb::DesignViaId>& generated)
{
  const auto& cut_name = physical.layerInfo(eccdb::TechLayerId{edge.cut.entity()}).name;
  const auto name = cut_name + "_" + std::to_string(segment.get_via_width()) + "x" + std::to_string(segment.get_via_height());
  if (const auto found = resolved.find(name); found != resolved.end()) {
    return found->second;
  }

  const auto design_via = routing.findVia(name);
  const auto tech = technology.tech_vias.find(name);
  const bool has_tech_via = tech != technology.tech_vias.end();
  // A DEF reference cannot disambiguate Design/Tech VIAs with the same name.
  if (static_cast<bool>(design_via) != has_tech_via) {
    const auto candidate = design_via ? eccdb::DesignWireVia{.design_via = design_via}
                                      : eccdb::DesignWireVia{.tech_via = tech->second};
    if (compatiblePgVia(physical, edge, candidate)) {
      resolved.emplace(name, candidate);
      return candidate;
    }
  }

  const auto spec = generatedPgViaSpec(physical, technology, edge, segment);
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
  std::unordered_map<std::string, eccdb::DesignViaId> generated_vias;
  std::unordered_map<std::string, eccdb::DesignWireVia> resolved_vias;
  std::map<std::pair<std::string, std::string>, std::vector<PGSegment*>> lines;
  for (auto& segment : database.get_pg_segment_list()) {
    if (segment.get_generated() && segment.is_line() && segment.get_type() != PGSegmentType::kFollowPin) {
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
      const auto shape_name = segment.get_type() == PGSegmentType::kFollowPin ? "FOLLOWPIN" : "STRIPE";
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

std::vector<InstancePinShape> EccdbFpSource::pgViaShapes(const PGSegment& segment)
{
  const eccdb::PhysicalDesignService physical{*_database_context};
  if (!_via_technology) {
    _via_technology.emplace(physical);
  }
  auto& technology = *_via_technology;
  if (!physical.tech().findLayer(segment.get_bottom_layer_name())
      || !physical.tech().findLayer(segment.get_top_layer_name())) {
    return {};
  }
  std::vector<InstancePinShape> shapes;
  const eccdb::Point origin{segment.get_start_x(), segment.get_start_y()};
  for (const auto& edge : pgViaEdges(physical, technology, segment)) {
    const auto effective = effectiveViaSegment(physical, technology, edge, segment);
    const auto spec = generatedPgViaSpec(physical, technology, edge, effective);
    if (!spec) {
      return {};
    }
    const eccdb::ViaArrayGeometry array(origin, spec->rows, spec->columns, {spec->cut_size_x, spec->cut_size_y},
                                        {spec->cut_spacing_x, spec->cut_spacing_y});
    auto append = [&](eccdb::TechRoutingLayerId layer, int32_t enclosure_x, int32_t enclosure_y) {
      const auto rect = array.enclosure({enclosure_x, enclosure_y});
      auto& shape = shapes.emplace_back();
      shape.set_layer_name(physical.layerInfo(eccdb::TechLayerId{layer.entity()}).name);
      shape.set_rect(rect.ll_x, rect.ll_y, rect.ur_x, rect.ur_y);
    };
    append(spec->bottom_layer, spec->bottom_enclosure_x, spec->bottom_enclosure_y);
    append(spec->top_layer, spec->top_enclosure_x, spec->top_enclosure_y);
  }
  return shapes;
}

std::pair<int32_t, int32_t> EccdbFpSource::pgViaMinSize(const std::string& bottom, const std::string& top)
{
  const eccdb::PhysicalDesignService physical{*_database_context};
  if (!_via_technology) {
    _via_technology.emplace(physical);
  }
  const auto& technology = *_via_technology;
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
