// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "design/netlist/storage/DesignNetlistStorage.h"

#include "design/netlist/storage/NetlistStorageHelpers.h"

#include <stdexcept>
#include <unordered_set>
#include <utility>

#include "common/GeometryBounds.h"
#include "common/VectorCapacity.h"
#include "design/pin_access/model/PinAccessComponents.h"
#include "design/via/component/ViaComponents.h"
#include "geometry/DomainGeometryComponents.h"
#include "tech/TechRegistry.h"
#include "tech/common/TechLayerTypes.h"

#include "common/DenseMapCapacity.h"

namespace eccdb {

using netlist_detail::isValidPlacementStatus;
using netlist_detail::isValidSignalUse;
using netlist_detail::componentIds;

namespace {

bool isValidIoPinDirection(DesignIoPinDirection direction)
{
  switch (direction) {
    case DesignIoPinDirection::kNone:
    case DesignIoPinDirection::kInput:
    case DesignIoPinDirection::kOutput:
    case DesignIoPinDirection::kInOut:
    case DesignIoPinDirection::kFeedThru:
      return true;
  }
  return false;
}

void validatePinShapeFields(const TechRegistry& tech_registry, TechLayerId layer, uint32_t flags, uint32_t mask, int32_t spacing,
                            int32_t design_rule_width)
{
  constexpr uint32_t kKnownFlags = DesignPinShapeFlag::kHasMask | DesignPinShapeFlag::kHasSpacing | DesignPinShapeFlag::kHasDesignRuleWidth;
  const auto& tech = tech_registry.registry();
  const bool has_mask = (flags & DesignPinShapeFlag::kHasMask) != 0u;
  const bool has_spacing = (flags & DesignPinShapeFlag::kHasSpacing) != 0u;
  const bool has_design_rule_width = (flags & DesignPinShapeFlag::kHasDesignRuleWidth) != 0u;
  if (!layer || !tech.valid(layer.entity()) || !tech.all_of<TechLayerInfo>(layer.entity()) || (flags & ~kKnownFlags) != 0u
      || has_mask != (mask != 0u) || has_spacing == (spacing == 0) || has_design_rule_width == (design_rule_width == 0)
      || (has_spacing && has_design_rule_width) || spacing < 0 || design_rule_width < 0) {
    throw std::invalid_argument("design IO pin shape layer or optional fields are invalid");
  }
}

void validateBlockPinPayload(const DesignNetlistStorage::registry_type& registry,
                             const TechRegistry& tech_registry,
                             const DesignBlockPinInput& pin)
{
  constexpr uint32_t kKnownFlags = DesignIoPinPortFlag::kExplicit | DesignIoPinPortFlag::kHasPlacement;
  const bool has_placement = (pin.flags & DesignIoPinPortFlag::kHasPlacement) != 0u;
  if ((pin.flags & ~kKnownFlags) != 0u || !isValidPlacementStatus(pin.placement_status) || !isValidDesignOrientation(pin.orientation)
      || (!has_placement
          && (pin.placement_status != DesignPlacementStatus::kUnplaced || pin.origin != Point{}
              || pin.orientation != DesignOrientation::kN))) {
    throw std::invalid_argument("design IO pin port placement or flags are invalid");
  }
  for (const auto& rectangle : pin.rectangles) {
    validatePinShapeFields(tech_registry, rectangle.layer, rectangle.flags, rectangle.mask, rectangle.spacing, rectangle.design_rule_width);
    if (!rectangle.rectangle.hasArea()) {
      throw std::invalid_argument("design IO pin rectangle must have area");
    }
  }
  for (const auto& polygon : pin.polygons) {
    validatePinShapeFields(tech_registry, polygon.layer, polygon.flags, polygon.mask, polygon.spacing, polygon.design_rule_width);
    if (polygon.points.size() < 3u) {
      throw std::invalid_argument("design IO pin polygon requires at least three points");
    }
  }
  const auto& tech = tech_registry.registry();
  for (const auto& via : pin.vias) {
    constexpr uint32_t kKnownViaFlags = DesignPinViaFlag::kHasMask;
    const bool has_tech_via = static_cast<bool>(via.tech_via);
    const bool has_design_via = static_cast<bool>(via.design_via);
    const bool has_mask = (via.flags & DesignPinViaFlag::kHasMask) != 0u;
    const bool any_mask = via.top_mask != 0u || via.cut_mask != 0u || via.bottom_mask != 0u;
    if ((via.flags & ~kKnownViaFlags) != 0u || has_tech_via == has_design_via || has_mask != any_mask
        || (has_tech_via && (!tech.valid(via.tech_via.entity()) || !tech.all_of<TechViaMaster>(via.tech_via.entity())))
        || (has_design_via && (!registry.valid(via.design_via.entity()) || !registry.all_of<DesignVia>(via.design_via.entity())))) {
      throw std::invalid_argument("design IO pin via reference or mask is invalid");
    }
  }
}

}  // namespace

DesignIoPinId DesignNetlistStorage::createIoPin(DesignIoPin pin, std::vector<DesignBlockPinInput> pins)
{
  if (pin.net || pin.special_net) {
    throw std::invalid_argument("create IO pin before connecting it to a net");
  }
  // The term owns its relation. Ignore caller-provided IDs rather than
  // accepting a cross-term or stale entity reference.
  pin.pins.clear();
  validateIoPin(pin);
  const auto name = _symbols.intern(pin.name);
  detail::reserveDenseMapInsert(_io_pin_names);
  const auto entity = _registry.create();
  try {
    const auto id = DesignIoPinId{entity};
    _registry.emplace<DesignBlockTerm>(entity, std::move(pin));
    _registry.emplace<GeometryBounds>(entity);
    for (auto& block_pin : pins) {
      static_cast<void>(createBlockPin(id, std::move(block_pin)));
    }
    const auto [unused, inserted] = _io_pin_names.emplace(name, id);
    if (!inserted) {
      throw std::logic_error("design IO pin name index is inconsistent");
    }
  } catch (...) {
    const auto id = DesignIoPinId{entity};
    const auto indexed = _io_pin_names.find(name);
    if (indexed != _io_pin_names.end() && indexed->second == id) {
      _io_pin_names.erase(name);
    }
    if (_registry.valid(entity) && _registry.all_of<DesignBlockTerm>(entity)) {
      const auto block_pins = _registry.get<const DesignBlockTerm>(entity).pins;
      for (const auto block_pin : block_pins) {
        if (_registry.valid(block_pin.entity())) {
          destroyBlockPinGeometry(_registry.get<const DesignBlockPin>(block_pin.entity()));
          _registry.destroy(block_pin.entity());
        }
      }
    }
    if (_registry.valid(entity)) {
      _registry.destroy(entity);
    }
    throw;
  }
  return DesignIoPinId{entity};
}

void DesignNetlistStorage::updateIoPin(DesignIoPinId id, DesignIoPin pin)
{
  ensureIoPin(id);
  const auto& stored = _registry.get<const DesignIoPin>(id.entity());
  if (pin.net != stored.net || pin.special_net != stored.special_net) {
    throw std::invalid_argument("use connect or disconnect to change an IO pin net");
  }
  // dbBPin ownership and ordering are edited through the BlockPin APIs.
  pin.pins = stored.pins;
  validateIoPin(pin, id);
  if (pin.name == stored.name) {
    _registry.replace<DesignBlockTerm>(id.entity(), std::move(pin));
    return;
  }

  const auto old_name = _symbols.find(stored.name);
  const auto new_name = _symbols.intern(pin.name);
  detail::reserveDenseMapInsert(_io_pin_names);
  try {
    const auto [unused, inserted] = _io_pin_names.emplace(new_name, id);
    if (!inserted) {
      throw std::logic_error("design IO pin name index is inconsistent");
    }
    _registry.replace<DesignBlockTerm>(id.entity(), std::move(pin));
  } catch (...) {
    const auto indexed = _io_pin_names.find(new_name);
    if (indexed != _io_pin_names.end() && indexed->second == id) {
      _io_pin_names.erase(new_name);
    }
    throw;
  }
  _io_pin_names.erase(old_name);
}

bool DesignNetlistStorage::destroyIoPin(DesignIoPinId id)
{
  if (!contains(id)) {
    return false;
  }
  const auto& pin = _registry.get<const DesignIoPin>(id.entity());
  if (pin.net || pin.special_net) {
    return false;
  }
  const auto name = _symbols.find(pin.name);
  const auto block_pins = pin.pins;
  for (const auto block_pin : block_pins) {
    if (!contains(block_pin)) {
      throw std::logic_error("design block term contains an invalid block pin relation");
    }
    if (blockPin(block_pin).term != id) {
      throw std::logic_error("design block term and block pin ownership are inconsistent");
    }
  }
  for (const auto block_pin : block_pins) {
    static_cast<void>(destroyBlockPin(block_pin));
  }
  _io_pin_names.erase(name);
  _registry.destroy(id.entity());
  return true;
}

bool DesignNetlistStorage::contains(DesignIoPinId id) const
{
  return _registry.valid(id.entity()) && _registry.all_of<DesignIoPin>(id.entity());
}

DesignIoPinId DesignNetlistStorage::findIoPin(std::string_view name) const
{
  const auto found = _io_pin_names.find(_symbols.find(name));
  return found == _io_pin_names.end() ? DesignIoPinId{} : found->second;
}

const DesignIoPin& DesignNetlistStorage::ioPin(DesignIoPinId id) const
{
  ensureIoPin(id);
  return _registry.get<const DesignBlockTerm>(id.entity());
}

std::vector<DesignIoPinId> DesignNetlistStorage::ioPins() const
{
  return componentIds<DesignIoPinId, DesignIoPin>(_registry);
}

std::span<const DesignIoPinId> DesignNetlistStorage::ioPins(DesignNetId owner) const
{
  ensureNet(owner);
  const auto* connections = _registry.try_get<const DesignNetIoPins>(owner.entity());
  return connections == nullptr ? std::span<const DesignIoPinId>{} : std::span<const DesignIoPinId>{connections->values};
}

bool DesignNetlistStorage::contains(DesignBlockPinId id) const
{
  return id && _registry.valid(id.entity()) && _registry.all_of<DesignBlockPin>(id.entity());
}

const DesignBlockPin& DesignNetlistStorage::blockPin(DesignBlockPinId id) const
{
  ensureBlockPin(id);
  return _registry.get<const DesignBlockPin>(id.entity());
}

std::span<const DesignBlockPinId> DesignNetlistStorage::blockPins(DesignBlockTermId term) const
{
  ensureIoPin(term);
  return _registry.get<const DesignBlockTerm>(term.entity()).pins;
}

DesignBlockPinId DesignNetlistStorage::createBlockPin(DesignBlockTermId term, DesignBlockPinInput pin)
{
  ensureIoPin(term);
  validateBlockPin(pin);
  validateBlockPinRelation(term, pin);
  auto& term_pins = _registry.get<DesignBlockTerm>(term.entity()).pins;
  detail::reserveAppendSlot(term_pins);

  const auto entity = _registry.create();
  const DesignBlockPinId id{entity};
  DesignBlockPin materialized;
  try {
    materialized = materializeBlockPin(id, term, std::move(pin));
    _registry.emplace<DesignBlockPin>(entity, std::move(materialized));
    _registry.emplace<GeometryBounds>(entity);
    term_pins.emplace_back(entity);
  } catch (...) {
    destroyBlockPinGeometry(materialized);
    if (_registry.valid(entity)) {
      _registry.destroy(entity);
    }
    throw;
  }
  _design_registry.markGeometryChanged();
  return id;
}

void DesignNetlistStorage::updateBlockPin(DesignBlockPinId id, DesignBlockPinInput pin)
{
  ensureBlockPin(id);
  const auto old = blockPin(id);
  const auto term = old.term;
  validateBlockPin(pin);
  validateBlockPinRelation(term, pin, id);
  auto replacement = materializeBlockPin(id, term, std::move(pin));
  try {
    _registry.replace<DesignBlockPin>(id.entity(), std::move(replacement));
  } catch (...) {
    destroyBlockPinGeometry(replacement);
    throw;
  }
  destroyBlockPinGeometry(old);
  if (_registry.all_of<DesignBlockPinAccessGroups>(id.entity())) {
    _registry.remove<DesignBlockPinAccessGroups>(id.entity());
  }
  _design_registry.markGeometryChanged();
}

bool DesignNetlistStorage::destroyBlockPin(DesignBlockPinId id)
{
  if (!contains(id)) {
    return false;
  }
  const auto term = blockPin(id).term;
  ensureIoPin(term);
  auto& pins = _registry.get<DesignBlockTerm>(term.entity()).pins;
  const auto found = std::find(pins.begin(), pins.end(), id);
  if (found == pins.end()) {
    throw std::logic_error("design block pin is missing from its owner relation");
  }
  const auto value = blockPin(id);
  pins.erase(found);
  _registry.destroy(id.entity());
  destroyBlockPinGeometry(value);
  _design_registry.markGeometryChanged();
  return true;
}

std::vector<DesignBlockPinId> DesignNetlistStorage::replaceBlockPins(DesignBlockTermId term,
                                                                      std::span<const DesignBlockPinId> retired,
                                                                      std::vector<DesignBlockPinInput> replacements)
{
  ensureIoPin(term);
  validateBlockPinReplacement(term, retired, replacements);

  const auto current = blockPins(term);
  std::vector<DesignBlockPinId> final_pins;
  final_pins.reserve(current.size() - retired.size() + replacements.size());

  // Finish every allocation that can fail before changing the owner relation.
  // The new entities intentionally remain unattached to the BTerm until their
  // geometry and components are complete.
  auto& pin_storage = _registry.storage<DesignBlockPin>();
  auto& bounds_storage = _registry.storage<GeometryBounds>();
  pin_storage.reserve(pin_storage.size() + replacements.size());
  bounds_storage.reserve(bounds_storage.size() + replacements.size());

  struct StagedPin
  {
    DesignBlockPinId id;
    DesignBlockPin value;
  };
  std::vector<StagedPin> staged;
  staged.reserve(replacements.size());
  std::vector<DesignBlockPinId> result;
  result.reserve(replacements.size());

  const auto discard_staged = [&]() noexcept {
    for (auto& staged_pin : staged) {
      if (!_registry.valid(staged_pin.id.entity())) {
        continue;
      }
      if (_registry.all_of<DesignBlockPin>(staged_pin.id.entity())) {
        auto value = std::move(_registry.get<DesignBlockPin>(staged_pin.id.entity()));
        _registry.destroy(staged_pin.id.entity());
        destroyBlockPinGeometry(value);
      } else {
        destroyBlockPinGeometry(staged_pin.value);
        _registry.destroy(staged_pin.id.entity());
      }
    }
  };

  try {
    for (auto& replacement : replacements) {
      const auto entity = _registry.create();
      const DesignBlockPinId id{entity};
      DesignBlockPin materialized;
      try {
        materialized = materializeBlockPin(id, term, std::move(replacement));
        staged.push_back(StagedPin{.id = id, .value = std::move(materialized)});
      } catch (...) {
        destroyBlockPinGeometry(materialized);
        if (_registry.valid(entity)) {
          _registry.destroy(entity);
        }
        throw;
      }
    }

    // Preserve every untouched port in its original order. Replacement ports
    // occupy the first selected position, or append for a pure add operation.
    bool inserted_replacements = false;
    for (const auto id : current) {
      if (std::find(retired.begin(), retired.end(), id) == retired.end()) {
        final_pins.push_back(id);
        continue;
      }
      if (!inserted_replacements) {
        for (const auto& staged_pin : staged) {
          final_pins.push_back(staged_pin.id);
        }
        inserted_replacements = true;
      }
    }
    if (!inserted_replacements) {
      for (const auto& staged_pin : staged) {
        final_pins.push_back(staged_pin.id);
      }
    }

    for (const auto& staged_pin : staged) {
      result.push_back(staged_pin.id);
    }

    for (auto& staged_pin : staged) {
      _registry.emplace<DesignBlockPin>(staged_pin.id.entity(), std::move(staged_pin.value));
      _registry.emplace<GeometryBounds>(staged_pin.id.entity());
    }

  } catch (...) {
    discard_staged();
    throw;
  }

  // All potentially throwing work has succeeded. Keep this irreversible
  // relation commit out of the staging cleanup scope: an exception while
  // constructing a new port must never clean an already-installed port.
  _registry.get<DesignBlockTerm>(term.entity()).pins.swap(final_pins);
  for (const auto id : retired) {
    auto value = std::move(_registry.get<DesignBlockPin>(id.entity()));
    _registry.destroy(id.entity());
    destroyBlockPinGeometry(value);
  }
  _design_registry.markGeometryChanged();
  return result;
}

uint32_t DesignNetlistStorage::ioPinCount() const
{
  return static_cast<uint32_t>(_registry.storage<DesignBlockTerm>().size());
}

uint32_t DesignNetlistStorage::blockPinCount() const
{
  return static_cast<uint32_t>(_registry.storage<DesignBlockPin>().size());
}

void DesignNetlistStorage::validateIoPin(const DesignIoPin& value, DesignIoPinId ignored) const
{
  constexpr uint32_t kKnownFlags = DesignIoPinFlag::kSpecial;
  if (value.name.empty() || ioPinNameInUse(value.name, ignored) || !isValidIoPinDirection(value.direction) || !isValidSignalUse(value.use)
      || (value.flags & ~kKnownFlags) != 0u) {
    throw std::invalid_argument("design IO pin name or enum is invalid");
  }
  if ((value.net && (!contains(value.net) || isSpecialNet(value.net)))
      || (value.special_net && (!contains(value.special_net) || !isSpecialNet(value.special_net)))) {
    throw std::invalid_argument("design IO pin references a net of the wrong kind");
  }
}

void DesignNetlistStorage::validateBlockPin(const DesignBlockPinInput& value) const
{
  validateBlockPinPayload(_registry, _tech_registry, value);
}

void DesignNetlistStorage::validateBlockPinRelation(DesignBlockTermId term,
                                                     const DesignBlockPinInput& value,
                                                     DesignBlockPinId ignored) const
{
  ensureIoPin(term);

  bool has_explicit_port = false;
  bool has_implicit_port = false;
  std::size_t count = 0;
  const auto& term_pins = _registry.get<const DesignBlockTerm>(term.entity()).pins;
  for (const auto pin_id : term_pins) {
    if (pin_id == ignored) {
      continue;
    }
    if (!contains(pin_id)) {
      throw std::logic_error("design block term contains an invalid block pin relation");
    }
    const auto& sibling = _registry.get<const DesignBlockPin>(pin_id.entity());
    if (sibling.term != term) {
      throw std::logic_error("design block term and block pin ownership are inconsistent");
    }
    has_explicit_port |= (sibling.flags & DesignIoPinPortFlag::kExplicit) != 0u;
    has_implicit_port |= (sibling.flags & DesignIoPinPortFlag::kExplicit) == 0u;
    ++count;
  }
  has_explicit_port |= (value.flags & DesignIoPinPortFlag::kExplicit) != 0u;
  has_implicit_port |= (value.flags & DesignIoPinPortFlag::kExplicit) == 0u;
  ++count;
  if ((has_explicit_port && has_implicit_port) || (has_implicit_port && count != 1u)) {
    throw std::invalid_argument("design IO pin cannot mix explicit and implicit ports");
  }
}

void DesignNetlistStorage::validateBlockPinReplacement(DesignBlockTermId term,
                                                        std::span<const DesignBlockPinId> retired,
                                                        std::span<const DesignBlockPinInput> replacements) const
{
  ensureIoPin(term);
  const auto term_pins = blockPins(term);
  for (std::size_t index = 0; index < retired.size(); ++index) {
    const auto id = retired[index];
    ensureBlockPin(id);
    if (blockPin(id).term != term) {
      throw std::invalid_argument("replacement block pin does not belong to the specified block term");
    }
    if (std::find(retired.begin(), retired.begin() + index, id) != retired.begin() + index) {
      throw std::invalid_argument("replacement block pin list contains a duplicate ID");
    }
  }

  bool has_explicit_port = false;
  bool has_implicit_port = false;
  std::size_t count = 0;
  for (const auto id : term_pins) {
    if (std::find(retired.begin(), retired.end(), id) != retired.end()) {
      continue;
    }
    const auto& pin = blockPin(id);
    has_explicit_port |= (pin.flags & DesignIoPinPortFlag::kExplicit) != 0u;
    has_implicit_port |= (pin.flags & DesignIoPinPortFlag::kExplicit) == 0u;
    ++count;
  }
  for (const auto& pin : replacements) {
    validateBlockPin(pin);
    has_explicit_port |= (pin.flags & DesignIoPinPortFlag::kExplicit) != 0u;
    has_implicit_port |= (pin.flags & DesignIoPinPortFlag::kExplicit) == 0u;
    ++count;
  }
  if ((has_explicit_port && has_implicit_port) || (has_implicit_port && count != 1u)) {
    throw std::invalid_argument("design IO pin cannot mix explicit and implicit ports");
  }
}

DesignBlockPin DesignNetlistStorage::materializeBlockPin(DesignBlockPinId id,
                                                          DesignBlockTermId term,
                                                          DesignBlockPinInput input)
{
  DesignBlockPin result{.flags = input.flags,
                        .placement_status = input.placement_status,
                        .origin = input.origin,
                        .orientation = input.orientation,
                        .term = term};
  std::vector<GeometryShapeId> created;
  created.reserve(input.rectangles.size() + input.polygons.size() + input.vias.size());
  try {
    result.rectangles.reserve(input.rectangles.size());
    result.polygons.reserve(input.polygons.size());
    result.vias.reserve(input.vias.size());
    for (auto& rectangle : input.rectangles) {
      const auto shape = geometryRegistry().create(designBlockPinOwner(id), GeometryShape{.flags = rectangle.flags},
                                                   std::move(rectangle));
      created.push_back(shape);
      result.rectangles.push_back(shape);
    }
    for (auto& polygon : input.polygons) {
      const auto shape = geometryRegistry().create(designBlockPinOwner(id), GeometryShape{.flags = polygon.flags},
                                                   std::move(polygon));
      created.push_back(shape);
      result.polygons.push_back(shape);
    }
    for (auto& via : input.vias) {
      const auto shape = geometryRegistry().create(designBlockPinOwner(id), GeometryShape{.flags = via.flags}, std::move(via));
      created.push_back(shape);
      result.vias.push_back(shape);
    }
    return result;
  } catch (...) {
    for (const auto shape : created) {
      static_cast<void>(geometryRegistry().destroy(shape));
    }
    throw;
  }
}

void DesignNetlistStorage::destroyBlockPinGeometry(const DesignBlockPin& pin) noexcept
{
  for (const auto shape : pin.rectangles) {
    static_cast<void>(geometryRegistry().destroy(shape));
  }
  for (const auto shape : pin.polygons) {
    static_cast<void>(geometryRegistry().destroy(shape));
  }
  for (const auto shape : pin.vias) {
    static_cast<void>(geometryRegistry().destroy(shape));
  }
}

bool DesignNetlistStorage::ioPinNameInUse(std::string_view name, DesignIoPinId ignored) const
{
  const auto found = _io_pin_names.find(_symbols.find(name));
  return found != _io_pin_names.end() && found->second != ignored;
}

void DesignNetlistStorage::ensureIoPin(DesignIoPinId id) const
{
  if (!contains(id)) {
    throw std::out_of_range("invalid design IO pin id");
  }
}

void DesignNetlistStorage::ensureBlockPin(DesignBlockPinId id) const
{
  if (!contains(id)) {
    throw std::out_of_range("invalid design block pin id");
  }
}

}  // namespace eccdb
