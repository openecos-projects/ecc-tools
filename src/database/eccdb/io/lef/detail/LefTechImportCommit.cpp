// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <cmath>
#include <entt/container/dense_map.hpp>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "antenna/AntennaService.h"
#include "lef/detail/LefTechImportState.h"
#include "lef/detail/LefTechLayerProperties.h"
#include "tech/TechStore.h"

namespace eccdb::lef_detail {

namespace {

using Staging = TechImport::State;
using namespace tech_import;

struct PreparedImplantSpacing
{
  int32_t min_spacing = 0;
  std::optional<std::string> other_layer;
};

struct PreparedImplantLayer
{
  TechImplantLayer component;
  std::vector<PreparedImplantSpacing> spacing_rules;
};

struct PreparedRoutingLayer
{
  TechRoutingLayer component;
  lef_detail::PreparedRoutingRules rules;
  lef_detail::PreparedRoutingLef58Properties lef58_properties;
};

struct PreparedCutLayer
{
  TechCutLayer component;
  lef_detail::PreparedCutRules rules;
  lef_detail::PreparedCutLef58Properties lef58_properties;
};

struct PreparedMastersliceLayer
{
  TechMastersliceLayer component;
  std::optional<lef_detail::PreparedTrimmedMetalRule> trimmed_metal_rule;
};

using PreparedLayerPayload
    = std::variant<PreparedRoutingLayer, PreparedCutLayer, PreparedImplantLayer, PreparedMastersliceLayer, TechOverlapLayer>;

struct PreparedLayer
{
  TechLayerInfo info;
  PreparedLayerPayload payload;
  std::vector<TechProperty> properties;
  std::optional<TechLayerAntenna> antenna;
};

struct PreparedImport
{
  std::optional<TechGlobalUnits> units;
  std::optional<int32_t> manufacturing_grid;
  std::optional<bool> use_min_spacing_obs;
  std::optional<bool> use_min_spacing_pin;
  std::optional<StagedMaxViaStack> max_via_stack;
  std::vector<PreparedLayer> layers;
  lef_detail::PreparedTechObjects objects;
};

int32_t databaseUnitsPerMicron(const Staging& staging)
{
  if (!staging.units || (staging.units->flags & TechGlobalUnitsFlag::kHasDatabaseUnitsPerMicron) == 0u) {
    throw std::runtime_error("LEF distance data requires UNITS DATABASE MICRONS");
  }
  return staging.units->database_units_per_micron;
}

int32_t toDatabaseUnits(double value, const Staging& staging, const char* field)
{
  if (!std::isfinite(value) || value < 0.0) {
    throw std::runtime_error(std::string(field) + " must be non-negative");
  }
  const auto scaled = value * static_cast<double>(databaseUnitsPerMicron(staging));
  if (!std::isfinite(scaled) || scaled > static_cast<double>(std::numeric_limits<int32_t>::max())) {
    throw std::runtime_error(std::string(field) + " is outside int32 DBU range");
  }
  return static_cast<int32_t>(std::llround(scaled));
}

int64_t toDatabaseArea(double value, const Staging& staging, const char* field)
{
  if (!std::isfinite(value) || value < 0.0) {
    throw std::runtime_error(std::string(field) + " must be non-negative");
  }
  const auto units = static_cast<long double>(databaseUnitsPerMicron(staging));
  const auto scaled = value * units * units;
  if (!std::isfinite(scaled) || scaled > static_cast<long double>(std::numeric_limits<int64_t>::max())) {
    throw std::runtime_error(std::string(field) + " is outside int64 DBU area range");
  }
  return static_cast<int64_t>(std::llround(scaled));
}

TechRoutingLayer prepareRoutingLayer(const StagedRoutingLayer& source, const Staging& staging)
{
  TechRoutingLayer target;
  target.direction = source.direction;
  target.pitch_form = source.pitch_form;
  target.offset_form = source.offset_form;
  if (source.width) {
    target.flags |= TechRoutingLayerFlag::kHasWidth;
    target.width = toDatabaseUnits(*source.width, staging, "ROUTING WIDTH");
  }
  if (source.min_width) {
    target.flags |= TechRoutingLayerFlag::kHasMinWidth;
    target.min_width = toDatabaseUnits(*source.min_width, staging, "ROUTING MINWIDTH");
  }
  if (source.max_width) {
    target.flags |= TechRoutingLayerFlag::kHasMaxWidth;
    target.max_width = toDatabaseUnits(*source.max_width, staging, "ROUTING MAXWIDTH");
  }
  if (source.diag_width) {
    target.flags |= TechRoutingLayerFlag::kHasDiagWidth;
    target.diag_width = toDatabaseUnits(*source.diag_width, staging, "ROUTING DIAGWIDTH");
  }
  if (source.diag_spacing) {
    target.flags |= TechRoutingLayerFlag::kHasDiagSpacing;
    target.diag_spacing = toDatabaseUnits(*source.diag_spacing, staging, "ROUTING DIAGSPACING");
  }
  if (source.pitch) {
    target.pitch_x = toDatabaseUnits(source.pitch->first, staging, "ROUTING PITCH X");
    target.pitch_y = toDatabaseUnits(source.pitch->second, staging, "ROUTING PITCH Y");
    if (source.pitch_form == TechRoutingAxisValueForm::kSeparateXY) {
      target.flags |= TechRoutingLayerFlag::kHasPitchY;
    }
  }
  if (source.offset) {
    target.offset_x = toDatabaseUnits(source.offset->first, staging, "ROUTING OFFSET X");
    target.offset_y = toDatabaseUnits(source.offset->second, staging, "ROUTING OFFSET Y");
    if (source.offset_form == TechRoutingAxisValueForm::kSeparateXY) {
      target.flags |= TechRoutingLayerFlag::kHasOffsetY;
    }
  }
  if (source.wire_extension) {
    target.flags |= TechRoutingLayerFlag::kHasWireExtension;
    target.wire_extension = toDatabaseUnits(*source.wire_extension, staging, "ROUTING WIREEXTENSION");
  }
  if (source.thickness) {
    target.flags |= TechRoutingLayerFlag::kHasThickness;
    target.thickness = toDatabaseUnits(*source.thickness, staging, "ROUTING THICKNESS");
  }
  if (source.height) {
    target.flags |= TechRoutingLayerFlag::kHasHeight;
    target.height = toDatabaseUnits(*source.height, staging, "ROUTING HEIGHT");
  }
  if (source.shrinkage) {
    target.flags |= TechRoutingLayerFlag::kHasShrinkage;
    target.shrinkage = toDatabaseUnits(*source.shrinkage, staging, "ROUTING SHRINKAGE");
  }
  if (source.cap_multiplier) {
    target.flags |= TechRoutingLayerFlag::kHasCapMultiplier;
    target.cap_multiplier = *source.cap_multiplier;
  }
  if (source.fill_active_spacing) {
    target.flags |= TechRoutingLayerFlag::kHasFillActiveSpacing;
    target.fill_active_spacing = toDatabaseUnits(*source.fill_active_spacing, staging, "ROUTING FILLACTIVESPACING");
  }
  if (source.area) {
    target.flags |= TechRoutingLayerFlag::kHasArea;
    target.area = toDatabaseArea(*source.area, staging, "ROUTING AREA");
  }
  if (source.resistance) {
    target.flags |= TechRoutingLayerFlag::kHasResistance;
    target.resistance = *source.resistance;
  }
  if (source.capacitance) {
    target.flags |= TechRoutingLayerFlag::kHasCapacitance;
    target.capacitance = *source.capacitance;
  }
  if (source.edge_capacitance) {
    target.flags |= TechRoutingLayerFlag::kHasEdgeCapacitance;
    target.edge_capacitance = *source.edge_capacitance;
  }
  if (source.min_density) {
    target.flags |= TechRoutingLayerFlag::kHasMinDensity;
    target.min_density = *source.min_density;
  }
  if (source.max_density) {
    target.flags |= TechRoutingLayerFlag::kHasMaxDensity;
    target.max_density = *source.max_density;
  }
  if (source.density_check_window) {
    target.flags |= TechRoutingLayerFlag::kHasDensityCheckWindow;
    target.density_check_length = toDatabaseUnits(source.density_check_window->first, staging, "ROUTING DENSITYCHECKWINDOW length");
    target.density_check_width = toDatabaseUnits(source.density_check_window->second, staging, "ROUTING DENSITYCHECKWINDOW width");
  }
  if (source.density_check_step) {
    target.flags |= TechRoutingLayerFlag::kHasDensityCheckStep;
    target.density_check_step = toDatabaseUnits(*source.density_check_step, staging, "ROUTING DENSITYCHECKSTEP");
  }
  if (source.protrusion) {
    target.flags |= TechRoutingLayerFlag::kHasProtrusion;
    target.protrusion_width1 = toDatabaseUnits((*source.protrusion)[0], staging, "ROUTING PROTRUSION width1");
    target.protrusion_length = toDatabaseUnits((*source.protrusion)[1], staging, "ROUTING PROTRUSION length");
    target.protrusion_width2 = toDatabaseUnits((*source.protrusion)[2], staging, "ROUTING PROTRUSION width2");
  }
  if (source.poly_routing) {
    target.flags |= TechRoutingLayerFlag::kPolyRouting;
  }
  return target;
}

TechCutLayer prepareCutLayer(const StagedCutLayer& source, const Staging& staging)
{
  TechCutLayer target;
  if (source.width) {
    target.flags |= TechCutLayerFlag::kHasWidth;
    target.width = toDatabaseUnits(*source.width, staging, "CUT WIDTH");
  }
  if (source.resistance_per_cut) {
    target.flags |= TechCutLayerFlag::kHasResistance;
    target.resistance_per_cut = *source.resistance_per_cut;
  }
  return target;
}

PreparedImplantLayer prepareImplantLayer(const StagedImplantLayer& source, const Staging& staging)
{
  PreparedImplantLayer target;
  if (source.min_width) {
    target.component.flags |= TechImplantLayerFlag::kHasMinWidth;
    target.component.min_width = toDatabaseUnits(*source.min_width, staging, "IMPLANT WIDTH");
    if (target.component.min_width <= 0) {
      throw std::runtime_error("IMPLANT WIDTH rounds to zero DBU");
    }
  }
  target.spacing_rules.reserve(source.spacing_rules.size());
  for (const auto& source_rule : source.spacing_rules) {
    const auto spacing = toDatabaseUnits(source_rule.min_spacing, staging, "IMPLANT SPACING");
    if (spacing <= 0) {
      throw std::runtime_error("IMPLANT SPACING rounds to zero DBU");
    }
    target.spacing_rules.push_back(PreparedImplantSpacing{.min_spacing = spacing, .other_layer = source_rule.other_layer});
  }
  return target;
}

PreparedImport prepareImport(const Staging& staging)
{
  PreparedImport prepared{.units = staging.units,
                          .use_min_spacing_obs = staging.use_min_spacing_obs,
                          .use_min_spacing_pin = staging.use_min_spacing_pin,
                          .max_via_stack = staging.max_via_stack};
  if (staging.manufacturing_grid) {
    prepared.manufacturing_grid = toDatabaseUnits(*staging.manufacturing_grid, staging, "MANUFACTURINGGRID");
    if (*prepared.manufacturing_grid <= 0) {
      throw std::runtime_error("MANUFACTURINGGRID rounds to zero DBU");
    }
  }

  prepared.layers.reserve(staging.layers.size());
  for (const auto& layer : staging.layers) {
    PreparedLayerPayload payload;
    if (const auto* routing = std::get_if<StagedRoutingLayer>(&layer.payload)) {
      payload = PreparedRoutingLayer{
          .component = prepareRoutingLayer(*routing, staging),
          .rules = lef_detail::prepareRoutingRules(routing->rules, databaseUnitsPerMicron(staging)),
          .lef58_properties = lef_detail::prepareRoutingLef58Properties(layer.properties, databaseUnitsPerMicron(staging))};
    } else if (const auto* cut = std::get_if<StagedCutLayer>(&layer.payload)) {
      payload
          = PreparedCutLayer{.component = prepareCutLayer(*cut, staging),
                             .rules = lef_detail::prepareCutRules(cut->rules, databaseUnitsPerMicron(staging)),
                             .lef58_properties = lef_detail::prepareCutLef58Properties(layer.properties, databaseUnitsPerMicron(staging))};
    } else if (const auto* implant = std::get_if<StagedImplantLayer>(&layer.payload)) {
      payload = prepareImplantLayer(*implant, staging);
    } else if (const auto* masterslice = std::get_if<StagedMastersliceLayer>(&layer.payload)) {
      payload = PreparedMastersliceLayer{.component = TechMastersliceLayer{.subtype = masterslice->subtype},
                                         .trimmed_metal_rule = lef_detail::prepareMastersliceLef58Properties(layer.properties)};
    } else {
      payload = TechOverlapLayer{};
    }
    prepared.layers.push_back(
        PreparedLayer{.info = layer.info, .payload = std::move(payload), .properties = layer.properties, .antenna = layer.antenna});
  }

  entt::dense_map<std::string, size_t> layer_indexes;
  for (size_t index = 0; index < prepared.layers.size(); ++index) {
    layer_indexes.emplace(prepared.layers[index].info.name, index);
  }
  for (const auto& layer : prepared.layers) {
    const auto* implant = std::get_if<PreparedImplantLayer>(&layer.payload);
    if (implant == nullptr) {
      continue;
    }
    for (const auto& rule : implant->spacing_rules) {
      if (!rule.other_layer) {
        continue;
      }
      const auto peer = layer_indexes.find(*rule.other_layer);
      if (peer == layer_indexes.end() || !std::holds_alternative<PreparedImplantLayer>(prepared.layers[peer->second].payload)) {
        throw std::runtime_error("IMPLANT SPACING references a missing or non-IMPLANT layer: " + *rule.other_layer);
      }
      if (prepared.layers[peer->second].info.name == layer.info.name) {
        throw std::runtime_error("IMPLANT SPACING peer layer must differ from its owner: " + layer.info.name);
      }
    }
  }
  if (prepared.max_via_stack && prepared.max_via_stack->range) {
    const auto& [bottom_name, top_name] = *prepared.max_via_stack->range;
    const auto bottom = layer_indexes.find(bottom_name);
    const auto top = layer_indexes.find(top_name);
    if (bottom == layer_indexes.end() || top == layer_indexes.end()
        || !std::holds_alternative<PreparedRoutingLayer>(prepared.layers[bottom->second].payload)
        || !std::holds_alternative<PreparedRoutingLayer>(prepared.layers[top->second].payload)) {
      throw std::runtime_error("MAXVIASTACK RANGE requires two ROUTING layers");
    }
    if (bottom->second >= top->second) {
      throw std::runtime_error("MAXVIASTACK bottom ROUTING layer must precede its top layer");
    }
  }
  prepared.objects = lef_detail::prepareTechObjects(staging.objects, databaseUnitsPerMicron(staging));
  return prepared;
}

void rollbackImport(TechStore& database) noexcept
{
  auto& registry = database.techRegistry().registry();
  const auto root = database.techRootId().entity();
  std::vector<TechEntity> entities;
  entities.reserve(registry.storage<TechEntity>().size());
  for (const auto [entity] : registry.storage<TechEntity>().each()) {
    if (entity != root) {
      entities.push_back(entity);
    }
  }
  for (const auto entity : entities) {
    registry.destroy(entity);
  }
  registry.get<TechLayerSequence>(root).layers.clear();
  database.globalStorage().removeMaxViaStack();
  database.globalStorage().removeUseMinSpacingPin();
  database.globalStorage().removeUseMinSpacingObs();
  database.globalStorage().removeManufacturingGrid();
  database.globalStorage().removeUnits();
  auto& geometry_registry = database.geometryRegistry().registry();
  std::vector<GeometryShapeId> shapes;
  for (const auto entity : geometry_registry.view<const GeometryShape>()) {
    shapes.emplace_back(entity);
  }
  for (const auto shape : shapes) {
    static_cast<void>(database.geometryRegistry().destroy(shape));
  }
}

void commitImport(TechStore& database, const PreparedImport& prepared)
{
  AntennaService antenna_service(database);
  entt::dense_map<std::string, TechLayerId> layer_ids;
  const auto layerId = [&layer_ids](const std::string& name) {
    const auto found = layer_ids.find(name);
    if (found == layer_ids.end()) {
      throw std::out_of_range("missing imported LEF layer: " + name);
    }
    return found->second;
  };
  try {
    if (prepared.units) {
      database.globalStorage().setUnits(*prepared.units);
    }
    if (prepared.manufacturing_grid) {
      database.globalStorage().setManufacturingGrid(*prepared.manufacturing_grid);
    }
    if (prepared.use_min_spacing_obs) {
      database.globalStorage().setUseMinSpacingObs(*prepared.use_min_spacing_obs);
    }
    if (prepared.use_min_spacing_pin) {
      database.globalStorage().setUseMinSpacingPin(*prepared.use_min_spacing_pin);
    }

    for (const auto& layer : prepared.layers) {
      TechLayerId id;
      if (const auto* routing = std::get_if<PreparedRoutingLayer>(&layer.payload)) {
        const auto routing_id = database.createRoutingLayer(layer.info, routing->component);
        id = TechLayerId{routing_id.entity()};
        lef_detail::commitRoutingRules(database.routingLayerStorage(), routing_id, routing->rules);
        lef_detail::commitRoutingLef58Properties(database.routingLayerStorage(), routing_id, routing->lef58_properties);
      } else if (const auto* cut = std::get_if<PreparedCutLayer>(&layer.payload)) {
        const auto cut_id = database.createCutLayer(layer.info, cut->component);
        id = TechLayerId{cut_id.entity()};
        lef_detail::commitCutRules(database.cutLayerStorage(), cut_id, cut->rules);
        lef_detail::commitCutLef58Properties(database.cutLayerStorage(), cut_id, cut->lef58_properties);
      } else if (const auto* implant = std::get_if<PreparedImplantLayer>(&layer.payload)) {
        id = TechLayerId{database.createImplantLayer(layer.info, implant->component).entity()};
      } else if (const auto* masterslice = std::get_if<PreparedMastersliceLayer>(&layer.payload)) {
        id = TechLayerId{database.createMastersliceLayer(layer.info, masterslice->component).entity()};
      } else {
        id = TechLayerId{database.createOverlapLayer(layer.info).entity()};
      }
      layer_ids.emplace(layer.info.name, id);
      if (layer.antenna) {
        antenna_service.setLayerAntenna(id, *layer.antenna);
      }
      for (const auto& property : layer.properties) {
        database.appendLayerProperty(id, property);
      }
    }

    for (const auto& layer : prepared.layers) {
      const auto* implant = std::get_if<PreparedImplantLayer>(&layer.payload);
      if (implant == nullptr) {
        continue;
      }
      const auto owner = TechImplantLayerId{layerId(layer.info.name).entity()};
      for (const auto& source_rule : implant->spacing_rules) {
        TechImplantSpacingRule rule{.min_spacing = source_rule.min_spacing};
        if (source_rule.other_layer) {
          rule.flags |= TechImplantSpacingRuleFlag::kHasOtherLayer;
          rule.other_layer = TechImplantLayerId{layerId(*source_rule.other_layer).entity()};
        }
        database.implantLayerStorage().addSpacingRule(owner, rule);
      }
    }

    for (const auto& layer : prepared.layers) {
      const auto* masterslice = std::get_if<PreparedMastersliceLayer>(&layer.payload);
      if (masterslice != nullptr && masterslice->trimmed_metal_rule) {
        lef_detail::commitTrimmedMetalRule(database, TechMastersliceLayerId{layerId(layer.info.name).entity()},
                                           *masterslice->trimmed_metal_rule);
      }
    }

    lef_detail::commitTechObjects(database, prepared.objects);

    if (prepared.max_via_stack) {
      TechMaxViaStack stack{.max_stack_count = prepared.max_via_stack->max_stack_count};
      if (prepared.max_via_stack->range) {
        stack.flags |= TechMaxViaStackFlag::kHasRange;
        stack.bottom_layer = TechRoutingLayerId{layerId(prepared.max_via_stack->range->first).entity()};
        stack.top_layer = TechRoutingLayerId{layerId(prepared.max_via_stack->range->second).entity()};
      }
      database.globalStorage().setMaxViaStack(stack);
    }
  } catch (...) {
    rollbackImport(database);
    throw;
  }
}

}  // namespace

void TechImport::commit()
{
  commitImport(_technology, prepareImport(*_state));
}

void TechImport::rollback() noexcept
{
  rollbackImport(_technology);
}

}  // namespace eccdb::lef_detail
