// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "design/netlist/storage/DesignNetlistStorage.h"

#include "design/netlist/storage/NetlistStorageHelpers.h"

#include <stdexcept>
#include <unordered_set>
#include <utility>

#include "common/ContainerUtils.h"
#include "design/pin_access/model/PinAccessComponents.h"
#include "design/routing/via/ViaReference.h"
#include "tech/TechRegistry.h"
#include "tech/layer/TechLayerTypes.h"

namespace eccdb {

using netlist_detail::isValidPlacementStatus;
using netlist_detail::isValidSignalUse;
using netlist_detail::componentIds;

namespace {

bool isValidBlockTermDirection(DesignBlockTermDirection direction)
{
  switch (direction) {
    case DesignBlockTermDirection::kNone:
    case DesignBlockTermDirection::kInput:
    case DesignBlockTermDirection::kOutput:
    case DesignBlockTermDirection::kInOut:
    case DesignBlockTermDirection::kFeedThru:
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
                             const DesignBlockPin& pin)
{
  constexpr uint32_t kKnownFlags = DesignBlockPinFlag::kExplicit | DesignBlockPinFlag::kHasPlacement;
  const bool has_placement = (pin.flags & DesignBlockPinFlag::kHasPlacement) != 0u;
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
    const bool has_mask = (via.flags & DesignPinViaFlag::kHasMask) != 0u;
    const bool any_mask = via.top_mask != 0u || via.cut_mask != 0u || via.bottom_mask != 0u;
    if ((via.flags & ~kKnownViaFlags) != 0u || has_mask != any_mask
        || !detail::hasValidViaReference(registry, tech, via.tech_via, via.design_via)) {
      throw std::invalid_argument("design IO pin via reference or mask is invalid");
    }
  }
}

}  // namespace

DesignBlockTermId DesignNetlistStorage::createBlockTerm(DesignBlockTerm pin, std::vector<DesignBlockPin> pins)
{
  if (pin.net || pin.special_net) {
    throw std::invalid_argument("create IO pin before connecting it to a net");
  }
  // The term owns its relation. Ignore caller-provided IDs rather than
  // accepting a cross-term or stale entity reference.
  pin.pins.clear();
  validateBlockTerm(pin);
  const auto name = _symbols.intern(pin.name);
  detail::reserveDenseMapInsert(_io_pin_names);
  const auto entity = _registry.create();
  try {
    const auto id = DesignBlockTermId{entity};
    _registry.emplace<DesignBlockTerm>(entity, std::move(pin));
    for (auto& block_pin : pins) {
      static_cast<void>(createBlockPin(id, std::move(block_pin)));
    }
    const auto [unused, inserted] = _io_pin_names.emplace(name, id);
    if (!inserted) {
      throw std::logic_error("design IO pin name index is inconsistent");
    }
  } catch (...) {
    const auto id = DesignBlockTermId{entity};
    const auto indexed = _io_pin_names.find(name);
    if (indexed != _io_pin_names.end() && indexed->second == id) {
      _io_pin_names.erase(name);
    }
    if (_registry.valid(entity) && _registry.all_of<DesignBlockTerm>(entity)) {
      const auto block_pins = _registry.get<const DesignBlockTerm>(entity).pins;
      for (const auto block_pin : block_pins) {
        if (_registry.valid(block_pin.entity())) {
          _registry.destroy(block_pin.entity());
        }
      }
    }
    if (_registry.valid(entity)) {
      _registry.destroy(entity);
    }
    throw;
  }
  return DesignBlockTermId{entity};
}

void DesignNetlistStorage::updateBlockTerm(DesignBlockTermId id, DesignBlockTerm pin)
{
  ensureBlockTerm(id);
  const auto& stored = _registry.get<const DesignBlockTerm>(id.entity());
  if (pin.net != stored.net || pin.special_net != stored.special_net) {
    throw std::invalid_argument("use connect or disconnect to change an IO pin net");
  }
  // dbBPin ownership and ordering are edited through the BlockPin APIs.
  pin.pins = stored.pins;
  validateBlockTerm(pin, id);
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

bool DesignNetlistStorage::destroyBlockTerm(DesignBlockTermId id)
{
  if (!contains(id)) {
    return false;
  }
  const auto& pin = _registry.get<const DesignBlockTerm>(id.entity());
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

bool DesignNetlistStorage::contains(DesignBlockTermId id) const
{
  return _registry.valid(id.entity()) && _registry.all_of<DesignBlockTerm>(id.entity());
}

DesignBlockTermId DesignNetlistStorage::findBlockTerm(std::string_view name) const
{
  const auto found = _io_pin_names.find(_symbols.find(name));
  return found == _io_pin_names.end() ? DesignBlockTermId{} : found->second;
}

const DesignBlockTerm& DesignNetlistStorage::blockTerm(DesignBlockTermId id) const
{
  ensureBlockTerm(id);
  return _registry.get<const DesignBlockTerm>(id.entity());
}

std::vector<DesignBlockTermId> DesignNetlistStorage::blockTerms() const
{
  return componentIds<DesignBlockTermId, DesignBlockTerm>(_registry);
}

std::span<const DesignBlockTermId> DesignNetlistStorage::blockTerms(DesignNetId owner) const
{
  ensureNet(owner);
  const auto* connections = _registry.try_get<const DesignNetBlockTerms>(owner.entity());
  return connections == nullptr ? std::span<const DesignBlockTermId>{} : std::span<const DesignBlockTermId>{connections->values};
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
  ensureBlockTerm(term);
  return _registry.get<const DesignBlockTerm>(term.entity()).pins;
}

DesignBlockPinId DesignNetlistStorage::createBlockPin(DesignBlockTermId term, DesignBlockPin pin)
{
  ensureBlockTerm(term);
  validateBlockPin(pin);
  validateBlockPinRelation(term, pin);
  auto& term_pins = _registry.get<DesignBlockTerm>(term.entity()).pins;
  detail::reserveAppendSlot(term_pins);

  const auto entity = _registry.create();
  const DesignBlockPinId id{entity};
  try {
    pin.term = term;
    _registry.emplace<DesignBlockPin>(entity, std::move(pin));
    term_pins.emplace_back(entity);
  } catch (...) {
    if (_registry.valid(entity)) {
      _registry.destroy(entity);
    }
    throw;
  }
  _design_registry.markGeometryChanged();
  return id;
}

void DesignNetlistStorage::updateBlockPin(DesignBlockPinId id, DesignBlockPin pin)
{
  ensureBlockPin(id);
  const auto term = blockPin(id).term;
  validateBlockPin(pin);
  validateBlockPinRelation(term, pin, id);
  pin.term = term;
  _registry.replace<DesignBlockPin>(id.entity(), std::move(pin));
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
  ensureBlockTerm(term);
  auto& pins = _registry.get<DesignBlockTerm>(term.entity()).pins;
  const auto found = std::find(pins.begin(), pins.end(), id);
  if (found == pins.end()) {
    throw std::logic_error("design block pin is missing from its owner relation");
  }
  pins.erase(found);
  _registry.destroy(id.entity());
  _design_registry.markGeometryChanged();
  return true;
}

std::vector<DesignBlockPinId> DesignNetlistStorage::replaceBlockPins(DesignBlockTermId term,
                                                                      std::span<const DesignBlockPinId> retired,
                                                                      std::vector<DesignBlockPin> replacements)
{
  ensureBlockTerm(term);
  validateBlockPinReplacement(term, retired, replacements);

  const auto current = blockPins(term);
  std::vector<DesignBlockPinId> final_pins;
  final_pins.reserve(current.size() - retired.size() + replacements.size());

  // Finish every allocation that can fail before changing the owner relation.
  // The new entities intentionally remain unattached to the BTerm until their
  // geometry and components are complete.
  auto& pin_storage = _registry.storage<DesignBlockPin>();
  pin_storage.reserve(pin_storage.size() + replacements.size());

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
      _registry.destroy(staged_pin.id.entity());
    }
  };

  try {
    for (auto& replacement : replacements) {
      const auto entity = _registry.create();
      const DesignBlockPinId id{entity};
      try {
        replacement.term = term;
        staged.push_back(StagedPin{.id = id, .value = std::move(replacement)});
      } catch (...) {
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
    _registry.destroy(id.entity());
  }
  _design_registry.markGeometryChanged();
  return result;
}

uint32_t DesignNetlistStorage::blockTermCount() const
{
  return static_cast<uint32_t>(_registry.storage<DesignBlockTerm>().size());
}

uint32_t DesignNetlistStorage::blockPinCount() const
{
  return static_cast<uint32_t>(_registry.storage<DesignBlockPin>().size());
}

void DesignNetlistStorage::validateBlockTerm(const DesignBlockTerm& value, DesignBlockTermId ignored) const
{
  constexpr uint32_t kKnownFlags = DesignBlockTermFlag::kSpecial;
  if (value.name.empty() || blockTermNameInUse(value.name, ignored) || !isValidBlockTermDirection(value.direction) || !isValidSignalUse(value.use)
      || (value.flags & ~kKnownFlags) != 0u) {
    throw std::invalid_argument("design IO pin name or enum is invalid");
  }
  if ((value.net && (!contains(value.net) || isSpecialNet(value.net)))
      || (value.special_net && (!contains(value.special_net) || !isSpecialNet(value.special_net)))) {
    throw std::invalid_argument("design IO pin references a net of the wrong kind");
  }
}

void DesignNetlistStorage::validateBlockPin(const DesignBlockPin& value) const
{
  validateBlockPinPayload(_registry, _tech_registry, value);
}

void DesignNetlistStorage::validateBlockPinRelation(DesignBlockTermId term,
                                                     const DesignBlockPin& value,
                                                     DesignBlockPinId ignored) const
{
  ensureBlockTerm(term);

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
    has_explicit_port |= (sibling.flags & DesignBlockPinFlag::kExplicit) != 0u;
    has_implicit_port |= (sibling.flags & DesignBlockPinFlag::kExplicit) == 0u;
    ++count;
  }
  has_explicit_port |= (value.flags & DesignBlockPinFlag::kExplicit) != 0u;
  has_implicit_port |= (value.flags & DesignBlockPinFlag::kExplicit) == 0u;
  ++count;
  if ((has_explicit_port && has_implicit_port) || (has_implicit_port && count != 1u)) {
    throw std::invalid_argument("design IO pin cannot mix explicit and implicit ports");
  }
}

void DesignNetlistStorage::validateBlockPinReplacement(DesignBlockTermId term,
                                                        std::span<const DesignBlockPinId> retired,
                                                        std::span<const DesignBlockPin> replacements) const
{
  ensureBlockTerm(term);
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
    has_explicit_port |= (pin.flags & DesignBlockPinFlag::kExplicit) != 0u;
    has_implicit_port |= (pin.flags & DesignBlockPinFlag::kExplicit) == 0u;
    ++count;
  }
  for (const auto& pin : replacements) {
    validateBlockPin(pin);
    has_explicit_port |= (pin.flags & DesignBlockPinFlag::kExplicit) != 0u;
    has_implicit_port |= (pin.flags & DesignBlockPinFlag::kExplicit) == 0u;
    ++count;
  }
  if ((has_explicit_port && has_implicit_port) || (has_implicit_port && count != 1u)) {
    throw std::invalid_argument("design IO pin cannot mix explicit and implicit ports");
  }
}

void DesignNetlistStorage::validateRestoredBlockPins() const
{
  try {
    std::unordered_set<DesignEntity> claimed;
    for (const auto entity : _registry.view<const DesignBlockTerm>()) {
      const auto term = DesignBlockTermId{entity};
      const auto& pins = _registry.get<const DesignBlockTerm>(entity).pins;
      bool has_explicit_port = false;
      bool has_implicit_port = false;
      for (const auto id : pins) {
        if (!contains(id) || !claimed.insert(id.entity()).second || blockPin(id).term != term) {
          throw std::invalid_argument("design block term and block pin ownership are inconsistent");
        }
        const auto& pin = blockPin(id);
        validateBlockPinPayload(_registry, _tech_registry, pin);
        has_explicit_port |= (pin.flags & DesignBlockPinFlag::kExplicit) != 0u;
        has_implicit_port |= (pin.flags & DesignBlockPinFlag::kExplicit) == 0u;
      }
      if ((has_explicit_port && has_implicit_port) || (has_implicit_port && pins.size() != 1u)) {
        throw std::invalid_argument("design IO pin cannot mix explicit and implicit ports");
      }
    }
    for (const auto entity : _registry.view<const DesignBlockPin>()) {
      if (!claimed.contains(entity)) {
        throw std::invalid_argument("design block pin is missing from its owner relation");
      }
    }
  } catch (const std::exception& error) {
    throw std::runtime_error(std::string{"invalid restored block pins: "} + error.what());
  }
}

bool DesignNetlistStorage::blockTermNameInUse(std::string_view name, DesignBlockTermId ignored) const
{
  const auto found = _io_pin_names.find(_symbols.find(name));
  return found != _io_pin_names.end() && found->second != ignored;
}

void DesignNetlistStorage::ensureBlockTerm(DesignBlockTermId id) const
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
