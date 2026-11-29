// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "design/routing/storage/DesignRoutingStorage.h"

#include <algorithm>
#include <stdexcept>

#include "design/geometry/DesignGeometryComponents.h"
#include "design/netlist/model/NetlistComponents.h"
#include "design/pin_access/model/PinAccessComponents.h"
#include "tech/TechRegistry.h"
#include "tech/common/TechLayerTypes.h"
#include "tech/cut_layer/model/CutLayerComponents.h"
#include "tech/routing_layer/model/RoutingLayerComponents.h"
#include "tech/via_rule_generate/model/ViaRuleGenerateComponents.h"

namespace eccdb {

DesignViaId DesignRoutingStorage::createVia(DesignViaInput input)
{
  validateVia(input);
  DesignVia via{.name = std::move(input.name),
                .flags = input.flags,
                .pattern_name = std::move(input.pattern_name),
                .generated = std::move(input.generated)};
  std::vector<GeometryShapeId> created;
  created.reserve(input.rectangles.size() + input.polygons.size());
  via.rectangles.reserve(input.rectangles.size());
  via.polygons.reserve(input.polygons.size());

  const auto entity = _registry.create();
  const DesignViaId id{entity};
  try {
    for (auto& rectangle : input.rectangles) {
      const auto shape = _geometry_registry.create(designViaOwner(id), std::move(rectangle));
      created.push_back(shape);
      via.rectangles.push_back(shape);
    }
    for (auto& polygon : input.polygons) {
      const auto shape = _geometry_registry.create(designViaOwner(id), std::move(polygon));
      created.push_back(shape);
      via.polygons.push_back(shape);
    }
    _registry.emplace<DesignVia>(entity, std::move(via));
  } catch (...) {
    for (const auto shape : created) {
      static_cast<void>(_geometry_registry.destroy(shape));
    }
    _registry.destroy(entity);
    throw;
  }
  markGeometryChanged();
  return id;
}

void DesignRoutingStorage::updateVia(DesignViaId id, DesignViaInput input)
{
  ensureVia(id);
  validateVia(input, id);
  DesignVia replacement{.name = std::move(input.name),
                         .flags = input.flags,
                         .pattern_name = std::move(input.pattern_name),
                         .generated = std::move(input.generated)};
  std::vector<GeometryShapeId> created;
  created.reserve(input.rectangles.size() + input.polygons.size());
  replacement.rectangles.reserve(input.rectangles.size());
  replacement.polygons.reserve(input.polygons.size());
  try {
    for (auto& rectangle : input.rectangles) {
      const auto shape = _geometry_registry.create(designViaOwner(id), std::move(rectangle));
      created.push_back(shape);
      replacement.rectangles.push_back(shape);
    }
    for (auto& polygon : input.polygons) {
      const auto shape = _geometry_registry.create(designViaOwner(id), std::move(polygon));
      created.push_back(shape);
      replacement.polygons.push_back(shape);
    }
    const auto& previous = _registry.get<const DesignVia>(id.entity());
    const auto previous_rectangles = previous.rectangles;
    const auto previous_polygons = previous.polygons;
    _registry.replace<DesignVia>(id.entity(), std::move(replacement));
    for (const auto shape : previous_rectangles) {
      static_cast<void>(_geometry_registry.destroy(shape));
    }
    for (const auto shape : previous_polygons) {
      static_cast<void>(_geometry_registry.destroy(shape));
    }
  } catch (...) {
    for (const auto shape : created) {
      static_cast<void>(_geometry_registry.destroy(shape));
    }
    throw;
  }
  markGeometryChanged();
}

bool DesignRoutingStorage::destroyVia(DesignViaId id)
{
  if (!contains(id) || referencesVia(id)) {
    return false;
  }
  const auto& value = _registry.get<const DesignVia>(id.entity());
  for (const auto shape : value.rectangles) {
    static_cast<void>(_geometry_registry.destroy(shape));
  }
  for (const auto shape : value.polygons) {
    static_cast<void>(_geometry_registry.destroy(shape));
  }
  _registry.destroy(id.entity());
  markGeometryChanged();
  return true;
}

bool DesignRoutingStorage::contains(DesignViaId id) const
{
  return _registry.valid(id.entity()) && _registry.all_of<DesignVia>(id.entity());
}

DesignViaId DesignRoutingStorage::findVia(std::string_view name) const
{
  const auto view = _registry.view<const DesignVia>();
  for (const auto entity : view) {
    if (view.get<const DesignVia>(entity).name == name) {
      return DesignViaId{entity};
    }
  }
  return {};
}

const DesignVia& DesignRoutingStorage::via(DesignViaId id) const
{
  ensureVia(id);
  return _registry.get<const DesignVia>(id.entity());
}

std::vector<DesignViaId> DesignRoutingStorage::vias() const
{
  const auto view = _registry.view<const DesignVia>();
  std::vector<DesignViaId> result;
  for (const auto entity : view) {
    result.emplace_back(entity);
  }
  return result;
}

DesignNonDefaultRuleId DesignRoutingStorage::createNonDefaultRule(DesignNonDefaultRule rule)
{
  validateNonDefaultRule(rule);
  const auto entity = _registry.create();
  try {
    _registry.emplace<DesignNonDefaultRule>(entity, std::move(rule));
  } catch (...) {
    _registry.destroy(entity);
    throw;
  }
  return DesignNonDefaultRuleId{entity};
}

void DesignRoutingStorage::updateNonDefaultRule(DesignNonDefaultRuleId id, DesignNonDefaultRule rule)
{
  ensureNonDefaultRule(id);
  validateNonDefaultRule(rule, id);
  _registry.replace<DesignNonDefaultRule>(id.entity(), std::move(rule));
  // Segment bounds can derive their width from the net's NDR.
  markGeometryChanged();
}

bool DesignRoutingStorage::destroyNonDefaultRule(DesignNonDefaultRuleId id)
{
  if (!contains(id)) {
    return false;
  }
  const auto nets = _registry.view<const DesignNet>();
  for (const auto entity : nets) {
    if (nets.get<const DesignNet>(entity).design_non_default_rule == id) {
      return false;
    }
  }
  _registry.destroy(id.entity());
  return true;
}

bool DesignRoutingStorage::contains(DesignNonDefaultRuleId id) const
{
  return _registry.valid(id.entity()) && _registry.all_of<DesignNonDefaultRule>(id.entity());
}

DesignNonDefaultRuleId DesignRoutingStorage::findNonDefaultRule(std::string_view name) const
{
  const auto view = _registry.view<const DesignNonDefaultRule>();
  for (const auto entity : view) {
    if (view.get<const DesignNonDefaultRule>(entity).name == name) {
      return DesignNonDefaultRuleId{entity};
    }
  }
  return {};
}

const DesignNonDefaultRule& DesignRoutingStorage::nonDefaultRule(DesignNonDefaultRuleId id) const
{
  ensureNonDefaultRule(id);
  return _registry.get<const DesignNonDefaultRule>(id.entity());
}

std::vector<DesignNonDefaultRuleId> DesignRoutingStorage::nonDefaultRules() const
{
  const auto view = _registry.view<const DesignNonDefaultRule>();
  std::vector<DesignNonDefaultRuleId> result;
  result.reserve(view.size());
  for (const auto entity : view) {
    result.emplace_back(entity);
  }
  return result;
}

uint32_t DesignRoutingStorage::viaCount() const
{
  return static_cast<uint32_t>(_registry.storage<DesignVia>().size());
}

uint32_t DesignRoutingStorage::nonDefaultRuleCount() const
{
  return static_cast<uint32_t>(_registry.storage<DesignNonDefaultRule>().size());
}

void DesignRoutingStorage::validateVia(const DesignViaInput& value, DesignViaId ignored) const
{
  constexpr uint32_t kKnownFlags = DesignViaFlag::kGenerated | DesignViaFlag::kHasPatternName;
  if (value.name.empty() || viaNameInUse(value.name, ignored) || (value.flags & ~kKnownFlags) != 0u
      || ((value.flags & DesignViaFlag::kHasPatternName) != 0u) == value.pattern_name.empty()) {
    throw std::invalid_argument("design via name is empty or duplicated");
  }
  const bool generated = (value.flags & DesignViaFlag::kGenerated) != 0u;
  if (generated) {
    if (!value.rectangles.empty() || !value.polygons.empty()) {
      throw std::invalid_argument("generated design via cannot also contain fixed geometry");
    }
    const auto& formula = value.generated;
    constexpr uint32_t kKnownGeneratedFlags = DesignGeneratedViaFlag::kHasRowCol | DesignGeneratedViaFlag::kHasOrigin
                                              | DesignGeneratedViaFlag::kHasOffset | DesignGeneratedViaFlag::kHasCutPattern;
    const auto& tech = _tech_registry.registry();
    if ((formula.flags & ~kKnownGeneratedFlags) != 0u || !formula.via_rule || !tech.valid(formula.via_rule.entity())
        || !tech.all_of<TechViaRuleGenerate, TechViaRuleGenerateBottomLayer, TechViaRuleGenerateCutLayer, TechViaRuleGenerateTopLayer>(
            formula.via_rule.entity())
        || !formula.bottom_layer || !tech.valid(formula.bottom_layer.entity())
        || !tech.all_of<TechLayerInfo, TechRoutingLayer>(formula.bottom_layer.entity()) || !formula.cut_layer
        || !tech.valid(formula.cut_layer.entity()) || !tech.all_of<TechLayerInfo, TechCutLayer>(formula.cut_layer.entity())
        || !formula.top_layer || !tech.valid(formula.top_layer.entity())
        || !tech.all_of<TechLayerInfo, TechRoutingLayer>(formula.top_layer.entity()) || formula.cut_size_x <= 0 || formula.cut_size_y <= 0
        || formula.cut_spacing_x < 0 || formula.cut_spacing_y < 0 || formula.bottom_enclosure_x < 0 || formula.bottom_enclosure_y < 0
        || formula.top_enclosure_x < 0 || formula.top_enclosure_y < 0) {
      throw std::invalid_argument("generated design via formula or references are invalid");
    }
    if (tech.get<const TechViaRuleGenerateBottomLayer>(formula.via_rule.entity()).layer != formula.bottom_layer
        || tech.get<const TechViaRuleGenerateCutLayer>(formula.via_rule.entity()).layer != formula.cut_layer
        || tech.get<const TechViaRuleGenerateTopLayer>(formula.via_rule.entity()).layer != formula.top_layer) {
      throw std::invalid_argument("generated design via layers do not match its technology VIARULE");
    }
    const bool has_row_col = (formula.flags & DesignGeneratedViaFlag::kHasRowCol) != 0u;
    const bool has_origin = (formula.flags & DesignGeneratedViaFlag::kHasOrigin) != 0u;
    const bool has_offset = (formula.flags & DesignGeneratedViaFlag::kHasOffset) != 0u;
    const bool has_cut_pattern = (formula.flags & DesignGeneratedViaFlag::kHasCutPattern) != 0u;
    if ((has_row_col && (formula.row_count == 0u || formula.column_count == 0u))
        || (!has_row_col && (formula.row_count != 1u || formula.column_count != 1u)) || (!has_origin && formula.origin != Point{})
        || (!has_offset && (formula.bottom_offset != Point{} || formula.top_offset != Point{}))
        || has_cut_pattern == formula.cut_pattern.empty()) {
      throw std::invalid_argument("generated design via optional fields and flags are inconsistent");
    }
    return;
  }

  const auto& formula = value.generated;
  if (formula.via_rule || formula.bottom_layer || formula.cut_layer || formula.top_layer || formula.flags != 0u || formula.cut_size_x != 0
      || formula.cut_size_y != 0 || formula.cut_spacing_x != 0 || formula.cut_spacing_y != 0 || formula.bottom_enclosure_x != 0
      || formula.bottom_enclosure_y != 0 || formula.top_enclosure_x != 0 || formula.top_enclosure_y != 0 || formula.row_count != 1u
      || formula.column_count != 1u || formula.origin != Point{} || formula.bottom_offset != Point{} || formula.top_offset != Point{}
      || !formula.cut_pattern.empty() || (value.rectangles.empty() && value.polygons.empty())) {
    throw std::invalid_argument("fixed design via contains generated fields or no geometry");
  }
  const auto& tech = _tech_registry.registry();
  for (const auto& rectangle : value.rectangles) {
    if (!rectangle.layer || !tech.valid(rectangle.layer.entity()) || !tech.all_of<TechLayerInfo>(rectangle.layer.entity())
        || !rectangle.rectangle.hasArea()) {
      throw std::invalid_argument("fixed design via rectangle is invalid");
    }
  }
  for (const auto& polygon : value.polygons) {
    if (!polygon.layer || !tech.valid(polygon.layer.entity()) || !tech.all_of<TechLayerInfo>(polygon.layer.entity())
        || polygon.points.size() < 3u) {
      throw std::invalid_argument("fixed design via polygon is invalid");
    }
  }
}

void DesignRoutingStorage::validateVia(const DesignVia& value, DesignViaId id) const
{
  constexpr uint32_t kKnownFlags = DesignViaFlag::kGenerated | DesignViaFlag::kHasPatternName;
  if (!id || value.name.empty() || viaNameInUse(value.name, id) || (value.flags & ~kKnownFlags) != 0u
      || ((value.flags & DesignViaFlag::kHasPatternName) != 0u) == value.pattern_name.empty()) {
    throw std::invalid_argument("design via name is empty or duplicated");
  }

  const bool generated = (value.flags & DesignViaFlag::kGenerated) != 0u;
  if (generated) {
    if (!value.rectangles.empty() || !value.polygons.empty()) {
      throw std::invalid_argument("generated design via cannot also contain fixed geometry");
    }
    DesignViaInput input{.name = value.name,
                         .flags = value.flags,
                         .pattern_name = value.pattern_name,
                         .generated = value.generated};
    validateVia(input, id);
    return;
  }

  const auto& formula = value.generated;
  if (formula.via_rule || formula.bottom_layer || formula.cut_layer || formula.top_layer || formula.flags != 0u || formula.cut_size_x != 0
      || formula.cut_size_y != 0 || formula.cut_spacing_x != 0 || formula.cut_spacing_y != 0 || formula.bottom_enclosure_x != 0
      || formula.bottom_enclosure_y != 0 || formula.top_enclosure_x != 0 || formula.top_enclosure_y != 0 || formula.row_count != 1u
      || formula.column_count != 1u || formula.origin != Point{} || formula.bottom_offset != Point{} || formula.top_offset != Point{}
      || !formula.cut_pattern.empty() || (value.rectangles.empty() && value.polygons.empty())) {
    throw std::invalid_argument("fixed design via contains generated fields or no geometry");
  }

  const auto owner = designViaOwner(id);
  const auto& tech = _tech_registry.registry();
  for (const auto shape : value.rectangles) {
    if (!_geometry_registry.contains(shape)) {
      throw std::invalid_argument("fixed design via references a missing rectangle geometry");
    }
    const auto& metadata = _geometry_registry.shape(shape);
    const auto* rectangle = _geometry_registry.tryGet<DesignViaRectangle>(shape);
    if (metadata.owner.domain != owner.domain || metadata.owner.value != owner.value
        || metadata.kind != GeometryShapeKind::kRectangle || rectangle == nullptr || !rectangle->layer
        || !tech.valid(rectangle->layer.entity()) || !tech.all_of<TechLayerInfo>(rectangle->layer.entity())
        || !rectangle->rectangle.hasArea()) {
      throw std::invalid_argument("fixed design via rectangle is invalid");
    }
  }
  for (const auto shape : value.polygons) {
    if (!_geometry_registry.contains(shape)) {
      throw std::invalid_argument("fixed design via references a missing polygon geometry");
    }
    const auto& metadata = _geometry_registry.shape(shape);
    const auto* polygon = _geometry_registry.tryGet<DesignViaPolygon>(shape);
    if (metadata.owner.domain != owner.domain || metadata.owner.value != owner.value
        || metadata.kind != GeometryShapeKind::kPolygon || polygon == nullptr || !polygon->layer
        || !tech.valid(polygon->layer.entity()) || !tech.all_of<TechLayerInfo>(polygon->layer.entity())
        || polygon->points.size() < 3u) {
      throw std::invalid_argument("fixed design via polygon is invalid");
    }
  }
}

void DesignRoutingStorage::validateNonDefaultRule(const DesignNonDefaultRule& value, DesignNonDefaultRuleId ignored) const
{
  if (value.name.empty() || nonDefaultRuleNameInUse(value.name, ignored)
      || (value.flags & ~DesignNonDefaultRuleFlag::kHardSpacing) != 0u) {
    throw std::invalid_argument("design non-default rule name or flags are invalid");
  }

  const auto& tech = _tech_registry.registry();
  constexpr uint32_t kKnownLayerFlags
      = DesignNdrLayerRuleFlag::kHasDiagWidth | DesignNdrLayerRuleFlag::kHasSpacing | DesignNdrLayerRuleFlag::kHasWireExtension;
  for (std::size_t index = 0; index < value.layer_rules.size(); ++index) {
    const auto& rule = value.layer_rules[index];
    const bool has_diag_width = (rule.flags & DesignNdrLayerRuleFlag::kHasDiagWidth) != 0u;
    const bool has_spacing = (rule.flags & DesignNdrLayerRuleFlag::kHasSpacing) != 0u;
    const bool has_wire_extension = (rule.flags & DesignNdrLayerRuleFlag::kHasWireExtension) != 0u;
    if (!rule.layer || !tech.valid(rule.layer.entity()) || !tech.all_of<TechLayerInfo>(rule.layer.entity()) || rule.width <= 0
        || (rule.flags & ~kKnownLayerFlags) != 0u || (has_diag_width ? rule.diag_width <= 0 : rule.diag_width != 0)
        || (has_spacing ? rule.spacing < 0 : rule.spacing != 0)
        || (has_wire_extension ? rule.wire_extension < 0 : rule.wire_extension != 0)) {
      throw std::invalid_argument("design non-default layer rule is invalid");
    }
    for (std::size_t prior = 0; prior < index; ++prior) {
      if (value.layer_rules[prior].layer == rule.layer) {
        throw std::invalid_argument("design non-default rule repeats a layer");
      }
    }
  }

  for (const auto& via : value.vias) {
    const bool has_tech_via = static_cast<bool>(via.tech_via);
    const bool has_design_via = static_cast<bool>(via.design_via);
    if (has_tech_via == has_design_via
        || (has_tech_via && (!tech.valid(via.tech_via.entity()) || !tech.all_of<TechViaMaster>(via.tech_via.entity())))
        || (has_design_via && !contains(via.design_via))) {
      throw std::invalid_argument("design non-default rule VIA reference is invalid");
    }
  }
  for (const auto via_rule : value.via_rules) {
    if (!via_rule || !tech.valid(via_rule.entity()) || !tech.all_of<TechViaRuleGenerate>(via_rule.entity())) {
      throw std::invalid_argument("design non-default rule VIARULE reference is invalid");
    }
  }
  for (std::size_t index = 0; index < value.min_cuts.size(); ++index) {
    const auto& min_cuts = value.min_cuts[index];
    if (!min_cuts.layer || !tech.valid(min_cuts.layer.entity()) || !tech.all_of<TechLayerInfo, TechCutLayer>(min_cuts.layer.entity())
        || min_cuts.cut_count == 0u) {
      throw std::invalid_argument("design non-default rule MINCUTS is invalid");
    }
    for (std::size_t prior = 0; prior < index; ++prior) {
      if (value.min_cuts[prior].layer == min_cuts.layer) {
        throw std::invalid_argument("design non-default rule repeats MINCUTS for a layer");
      }
    }
  }
  if (std::any_of(value.properties.begin(), value.properties.end(), [](const auto& property) { return property.name.empty(); })) {
    throw std::invalid_argument("design non-default rule property name is required");
  }
}

bool DesignRoutingStorage::viaNameInUse(std::string_view name, DesignViaId ignored) const
{
  const auto view = _registry.view<const DesignVia>();
  for (const auto entity : view) {
    if (entity != ignored.entity() && view.get<const DesignVia>(entity).name == name) {
      return true;
    }
  }
  return false;
}

bool DesignRoutingStorage::nonDefaultRuleNameInUse(std::string_view name, DesignNonDefaultRuleId ignored) const
{
  const auto view = _registry.view<const DesignNonDefaultRule>();
  for (const auto entity : view) {
    if (entity != ignored.entity() && view.get<const DesignNonDefaultRule>(entity).name == name) {
      return true;
    }
  }
  return false;
}

bool DesignRoutingStorage::referencesVia(DesignViaId id) const
{
  const auto pin_access_references = [id](const auto& groups) {
    for (const auto& group : groups) {
      for (const auto& point : group.points) {
        if (std::any_of(point.vias.begin(), point.vias.end(), [id](const auto& via) { return via.design_via == id; })) {
          return true;
        }
      }
    }
    return false;
  };
  const auto ndr_view = _registry.view<const DesignNonDefaultRule>();
  for (const auto entity : ndr_view) {
    for (const auto& via : ndr_view.get<const DesignNonDefaultRule>(entity).vias) {
      if (via.design_via == id) {
        return true;
      }
    }
  }
  for (const auto wire_id : wires()) {
    const auto& owner = wire(wire_id);
    for (uint32_t index = 0; index < owner.order.size(); ++index) {
      if (wireOrderKind(owner.order[index]) == RoutePrimitiveKind::kVia && !owner.deleted(index)) {
        const auto shape = owner.decode(wire_id, index, 0);
        if (std::get<DesignRouteVia>(shape.geometry).via.design_via == id) return true;
      }
    }
  }
  const auto pin_view = _registry.view<const DesignBlockPin>();
  for (const auto entity : pin_view) {
    for (const auto shape : pin_view.get<const DesignBlockPin>(entity).vias) {
      const auto* via = _geometry_registry.tryGet<DesignPinVia>(shape);
      if (via != nullptr && via->design_via == id) {
        return true;
      }
    }
  }
  const auto geometry_view = _registry.view<const DesignNetGeometry>();
  for (const auto entity : geometry_view) {
    for (const auto shape_id : geometry_view.get<const DesignNetGeometry>(entity).shapes) {
      const auto* via = _geometry_registry.tryGet<DesignGeometryNetVia>(shape_id);
      if (via != nullptr && via->design_via == id) {
        return true;
      }
    }
  }
  const auto catalog_view = _registry.view<const DesignPinAccessCatalog>();
  for (const auto entity : catalog_view) {
    for (const auto& port_groups : catalog_view.get<const DesignPinAccessCatalog>(entity).master_port_groups) {
      if (pin_access_references(port_groups.groups)) {
        return true;
      }
    }
  }
  const auto block_pin_access_view = _registry.view<const DesignBlockPin, const DesignBlockPinAccessGroups>();
  for (const auto entity : block_pin_access_view) {
    if (pin_access_references(block_pin_access_view.get<const DesignBlockPinAccessGroups>(entity).groups)) {
      return true;
    }
  }
  return false;
}

void DesignRoutingStorage::ensureVia(DesignViaId id) const
{
  if (!contains(id)) {
    throw std::out_of_range("invalid design via id");
  }
}

void DesignRoutingStorage::ensureNonDefaultRule(DesignNonDefaultRuleId id) const
{
  if (!contains(id)) {
    throw std::out_of_range("invalid design non-default rule id");
  }
}

}  // namespace eccdb
