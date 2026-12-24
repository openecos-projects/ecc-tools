// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "design/netlist/storage/DesignNetlistStorage.h"

#include "design/netlist/storage/NetlistStorageHelpers.h"

#include <limits>
#include <stdexcept>
#include <utility>

#include "common/ContainerUtils.h"
#include "design/constraint/model/ConstraintComponents.h"
#include "library/cell_master/model/CellMasterComponents.h"
#include "library/master_term/storage/MasterTermStorage.h"
#include "tech/TechRegistry.h"
#include "tech/layer/TechLayerTypes.h"
#include "tech/routing_layer/model/RoutingLayerComponents.h"

namespace eccdb {

using netlist_detail::isValidPlacementStatus;
using netlist_detail::componentIds;

namespace {

bool isValidInstanceSource(DesignInstanceSource source)
{
  switch (source) {
    case DesignInstanceSource::kNone:
    case DesignInstanceSource::kNetlist:
    case DesignInstanceSource::kDist:
    case DesignInstanceSource::kUser:
    case DesignInstanceSource::kTiming:
      return true;
  }
  return false;
}

}  // namespace

void DesignNetlistStorage::createInstanceTerms(DesignInstanceId id, LibraryCellMasterId master_id, DesignInstanceTerms& terms)
{
  const auto& term_registry = _library_registry.registry();
  const auto& master = term_registry.get<const LibraryCellMaster>(master_id.entity());
  auto& term_storage = _registry.storage<DesignInstanceTerm>();
  const auto* names = term_registry.try_get<const LibraryMasterTermNameIndex>(master_id.entity());
  for (const auto term : master.terms) {
    if (!term || !term_registry.valid(term.entity()) || !term_registry.all_of<LibraryMasterTerm>(term.entity())) {
      throw std::logic_error("library cell master contains an invalid master term relation");
    }
    const auto& master_term = term_registry.get<const LibraryMasterTerm>(term.entity());
    const auto ordinal = terms.values.size();
    if (master_term.master != master_id || names == nullptr) {
      throw std::logic_error("library cell master contains an invalid master term relation");
    }
    const auto indexed = names->find(master_term.name);
    if (indexed == names->end() || indexed->second.ordinal != ordinal || indexed->second.term != term) {
      throw std::logic_error("library cell master contains an invalid or duplicate master term name");
    }
    const auto term_entity = _registry.create();
    const DesignInstanceTermId term_id{term_entity};
    // The owner relation is pre-reserved and doubles as the rollback list.
    // Emplacing a different component cannot invalidate this reference.
    terms.values.push_back(term_id);
    term_storage.emplace(term_entity, DesignInstanceTerm{.instance = id, .master_term = term,
                                                        .term_ordinal = static_cast<uint16_t>(ordinal)});
  }
}

DesignInstanceId DesignNetlistStorage::createInstance(DesignInstance instance, std::span<const Rect> region_bounds)
{
  const auto write = _design_registry.writeGuard();
  if (!region_bounds.empty()) {
    if (!instance.region_bounds.empty()) {
      throw std::invalid_argument("design instance cannot mix owner and input inline regions");
    }
    instance.region_bounds.assign(region_bounds.begin(), region_bounds.end());
  }
  validateInstance(instance);
  const bool has_region_bounds = !instance.region_bounds.empty();
  const auto master_id = instance.master;
  const auto& term_registry = _library_registry.registry();
  const auto& master = term_registry.get<const LibraryCellMaster>(master_id.entity());
  const auto name = _symbols.intern(instance.name);

  // Reserve before registry mutation so a dense_map insertion cannot need to
  // rehash during rollback.
  detail::reserveDenseMapInsert(_instance_names);

  DesignInstanceTerms term_relations;
  if (master.terms.size() > std::numeric_limits<uint16_t>::max() + std::size_t{1}
      || master.terms.size() > std::numeric_limits<uint32_t>::max() - _instance_pin_count) {
    throw std::length_error("design instance term capacity exceeded");
  }
  term_relations.values.reserve(master.terms.size());

  const auto entity = _registry.create();
  const DesignInstanceId id{entity};
  try {
    _registry.emplace<DesignInstance>(entity, std::move(instance));
    auto& terms = _registry.emplace<DesignInstanceTerms>(entity, std::move(term_relations));
    createInstanceTerms(id, master_id, terms);
    const auto [unused, inserted] = _instance_names.emplace(name, id);
    if (!inserted) {
      throw std::logic_error("design instance name index is inconsistent");
    }
  } catch (...) {
    const auto indexed = _instance_names.find(name);
    if (indexed != _instance_names.end() && indexed->second == id) {
      _instance_names.erase(name);
    }
    if (_registry.valid(entity) && _registry.all_of<DesignInstanceTerms>(entity)) {
      for (const auto term_id : _registry.get<const DesignInstanceTerms>(entity).values) {
        if (_registry.valid(term_id.entity())) {
          _registry.destroy(term_id.entity());
        }
      }
    }
    if (_registry.valid(entity)) {
      _registry.destroy(entity);
    }
    throw;
  }
  if (has_region_bounds) {
    _design_registry.markGeometryChanged();
  }
  _instance_pin_count += static_cast<uint32_t>(master.terms.size());
  _design_registry.markInstanceChanged(id);
  return id;
}

void DesignNetlistStorage::updateInstance(DesignInstanceId id, DesignInstance instance, std::span<const Rect> region_bounds)
{
  const auto write = _design_registry.writeGuard();
  ensureInstance(id);
  const auto& stored = _registry.get<const DesignInstance>(id.entity());
  if (instance.master != stored.master) {
    throw std::invalid_argument("changing a design instance master requires recreating its pins");
  }
  if (!region_bounds.empty()) {
    // A snapshot may contain the installed bounds while the separate span
    // supplies their replacement. Other simultaneous inputs are ambiguous.
    if (!instance.region_bounds.empty() && instance.region_bounds != stored.region_bounds) {
      throw std::invalid_argument("design instance cannot mix owner and input inline regions");
    }
    instance.region_bounds.assign(region_bounds.begin(), region_bounds.end());
  } else if (instance.region_bounds.empty() && !stored.region_bounds.empty()) {
    // A caller updating placement/name data should not need to round-trip
    // geometry values merely to preserve a COMPONENT inline REGION.
    instance.flags |= DesignInstanceFlag::kHasRegionBounds;
    instance.region_bounds = stored.region_bounds;
  }
  // Quoting belongs to the imported name, not to the instance's placement.
  const bool unchanged_name = instance.name == stored.name;
  instance.flags &= ~DesignInstanceFlag::kDefNameEscapes;
  if (unchanged_name) instance.flags |= stored.flags & DesignInstanceFlag::kDefNameEscapes;
  validateInstance(instance, id);
  const bool replace_region_bounds = !region_bounds.empty() || instance.region_bounds != stored.region_bounds;

  SymbolId old_name{};
  SymbolId new_name{};
  if (!unchanged_name) {
    // Prepare the name index before publishing the replacement component.
    old_name = _symbols.find(stored.name);
    new_name = _symbols.intern(instance.name);
    detail::reserveDenseMapInsert(_instance_names);
  }

  bool inserted_name = false;
  try {
    if (!unchanged_name) {
      const auto [unused, inserted] = _instance_names.emplace(new_name, id);
      if (!inserted) {
        throw std::logic_error("design instance name index is inconsistent");
      }
      inserted_name = true;
    }
    detail::replaceWithRollback(_registry, id.entity(), instance);
  } catch (...) {
    if (inserted_name) {
      const auto indexed = _instance_names.find(new_name);
      if (indexed != _instance_names.end() && indexed->second == id) {
        _instance_names.erase(new_name);
      }
    }
    throw;
  }
  if (!unchanged_name) {
    _instance_names.erase(old_name);
  }
  if (replace_region_bounds) {
    _design_registry.markGeometryChanged();
  }
  _design_registry.markInstanceChanged(id);
}

void DesignNetlistStorage::swapMasterCompatible(DesignInstanceId id, LibraryCellMasterId master)
{
  if (!trySwapMasterCompatible(id, master)) {
    throw std::invalid_argument("replacement master has an incompatible terminal set");
  }
}

bool DesignNetlistStorage::trySwapMasterCompatible(DesignInstanceId id, LibraryCellMasterId master)
{
  const auto write = _design_registry.writeGuard();
  ensureInstance(id);
  const auto& libraries = _library_registry.registry();
  if (!master || !libraries.valid(master.entity()) || !libraries.all_of<LibraryCellMaster>(master.entity())) {
    throw std::invalid_argument("replacement master is not live in this library");
  }
  auto& instance = _registry.get<DesignInstance>(id.entity());
  if (instance.master == master) return true;
  auto& terms = _registry.get<DesignInstanceTerms>(id.entity());
  const auto& replacement = libraries.get<const LibraryCellMaster>(master.entity());
  if (replacement.terms.size() != terms.values.size()) return false;
  std::vector<DesignInstanceTermId> ordered;
  ordered.reserve(replacement.terms.size());
  for (const auto term_id : replacement.terms) {
    if (!term_id || !libraries.valid(term_id.entity()) || !libraries.all_of<LibraryMasterTerm>(term_id.entity())) {
      throw std::invalid_argument("replacement master contains an invalid terminal relation");
    }
    const auto& term = libraries.get<const LibraryMasterTerm>(term_id.entity());
    if (term.master != master) {
      throw std::invalid_argument("replacement master contains a terminal owned by another master");
    }
    const auto found = findInstanceTerm(id, term.name);
    if (!found) {
      return false;
    }
    const auto indexed = findLibraryMasterTermName(libraries, master, term.name);
    if (!indexed || indexed->term != term_id || indexed->ordinal != ordered.size()) {
      throw std::invalid_argument("replacement master contains an invalid or duplicate terminal name");
    }
    const auto& record = uncheckedInstanceTerm(found);
    const auto& previous = libraries.get<const LibraryMasterTerm>(record.master_term.entity());
    if (previous.direction != term.direction || previous.use != term.use) {
      return false;
    }
    ordered.push_back(found);
  }
  for (std::size_t ordinal = 0; ordinal < ordered.size(); ++ordinal) {
    auto& record = uncheckedInstanceTerm(ordered[ordinal]);
    record.master_term = replacement.terms[ordinal];
    record.term_ordinal = static_cast<uint16_t>(ordinal);
  }
  terms.values = std::move(ordered);
  instance.master = master;
  _design_registry.markGeometryChanged();
  _design_registry.markInstanceChanged(id);
  return true;
}

void DesignNetlistStorage::replaceMasterTerms(DesignInstanceId id, LibraryCellMasterId master, bool preserve_pins,
                                               const std::function<void()>& before_retire)
{
  // InstanceService owns the write guard and keeps the instance (including
  // placement, constraints and inline regions) alive through the replacement.
  const auto& library = _library_registry.registry();
  if (!master || !library.valid(master.entity()) || !library.all_of<LibraryCellMaster>(master.entity())) {
    throw std::invalid_argument("replacement master is not live in this library");
  }
  auto& old = _registry.get<DesignInstanceTerms>(id.entity()).values;
  const auto count = library.get<const LibraryCellMaster>(master.entity()).terms.size();
  const auto retained = _instance_pin_count - static_cast<uint32_t>(old.size());
  if (count > std::numeric_limits<uint16_t>::max() + std::size_t{1} || count > std::numeric_limits<uint32_t>::max() - retained) {
    throw std::length_error("design instance term capacity exceeded");
  }

  // Build the new reverse links before removing old ones so failures can
  // roll back without reconstructing the old instance or its pin access.
  DesignInstanceTerms replacement;
  replacement.values.reserve(count);
  try {
    createInstanceTerms(id, master, replacement);
    for (const auto pin : old) {
      const auto& previous = uncheckedInstanceTerm(pin);
      const auto& term = library.get<const LibraryMasterTerm>(previous.master_term.entity());
      const auto target = findLibraryMasterTermName(library, master, term.name);
      if (!preserve_pins || !target) {
        if (previous.net && (net(previous.net).flags & DesignNetFlag::kMustJoin)) {
          throw std::invalid_argument("master replacement would disconnect a MUSTJOIN endpoint");
        }
        continue;
      }
      const auto next = replacement.values[target->ordinal];
      if (previous.net) connect(next, previous.net);
      if (previous.special_net) connect(next, previous.special_net);
    }
    before_retire();
  } catch (...) {
    for (const auto pin : replacement.values) {
      if (contains(pin)) disconnect(pin);
      _registry.destroy(pin.entity());
    }
    throw;
  }
  for (const auto pin : old) {
    disconnect(pin);
    _registry.destroy(pin.entity());
  }
  old = std::move(replacement.values);
  _instance_pin_count = retained + static_cast<uint32_t>(count);
  _registry.get<DesignInstance>(id.entity()).master = master;
  _design_registry.markGeometryChanged();
  _design_registry.markInstanceChanged(id);
}

bool DesignNetlistStorage::destroyInstance(DesignInstanceId id)
{
  const auto write = _design_registry.writeGuard();
  if (!contains(id)) {
    return false;
  }

  if (const auto* references = _registry.try_get<const DesignInstanceConstraintReferences>(id.entity());
      references != nullptr && !references->values.empty()) {
    return false;
  }

  const auto terms = instanceTerms(id);
  for (const auto term : terms) {
    if (!contains(term)) {
      return false;
    }
    const auto& stored = uncheckedInstanceTerm(term);
    if (stored.net || stored.special_net) {
      return false;
    }
  }
  destroyDetachedInstance(id, terms);
  return true;
}

void DesignNetlistStorage::destroyDetachedInstance(DesignInstanceId id, std::span<const DesignInstanceTermId> terms) noexcept
{
  for (const auto term : terms) {
    _registry.destroy(term.entity());
  }
  _instance_pin_count -= static_cast<uint32_t>(terms.size());
  const auto& region_bounds = _registry.get<const DesignInstance>(id.entity()).region_bounds;
  _instance_names.erase(_symbols.find(_registry.get<const DesignInstance>(id.entity()).name));
  if (!region_bounds.empty()) {
    _design_registry.markGeometryChanged();
  }
  _registry.destroy(id.entity());
  _design_registry.markInstanceChanged(id);
}

bool DesignNetlistStorage::contains(DesignInstanceId id) const
{
  return _registry.valid(id.entity()) && _registry.all_of<DesignInstance, DesignInstanceTerms>(id.entity());
}

DesignInstanceId DesignNetlistStorage::findInstance(std::string_view name) const
{
  const auto found = _instance_names.find(_symbols.find(name));
  return found == _instance_names.end() ? DesignInstanceId{} : found->second;
}

const DesignInstance& DesignNetlistStorage::instance(DesignInstanceId id) const
{
  ensureInstance(id);
  return _registry.get<const DesignInstance>(id.entity());
}

std::span<const DesignInstanceTermId> DesignNetlistStorage::instanceTerms(DesignInstanceId id) const
{
  ensureInstance(id);
  return _registry.get<const DesignInstanceTerms>(id.entity()).values;
}

std::vector<DesignInstanceId> DesignNetlistStorage::instances() const
{
  return componentIds<DesignInstanceId, DesignInstance>(_registry);
}

bool DesignNetlistStorage::contains(DesignInstanceTermId id) const
{
  return id && _registry.valid(id.entity()) && _registry.all_of<DesignInstanceTerm>(id.entity());
}

const DesignInstanceTerm& DesignNetlistStorage::instanceTerm(DesignInstanceTermId id) const
{
  ensureInstanceTerm(id);
  return uncheckedInstanceTerm(id);
}

DesignInstanceTermId DesignNetlistStorage::findInstanceTerm(DesignInstanceId owner, LibraryMasterTermId term) const
{
  ensureInstance(owner);
  const auto& term_registry = _library_registry.registry();
  if (!term || !term_registry.valid(term.entity()) || !term_registry.all_of<LibraryMasterTerm>(term.entity())) {
    return {};
  }
  const auto& master_term = term_registry.get<const LibraryMasterTerm>(term.entity());
  if (master_term.master != _registry.get<const DesignInstance>(owner.entity()).master) {
    return {};
  }
  const auto found = findInstanceTerm(owner, master_term.name);
  return found && uncheckedInstanceTerm(found).master_term == term ? found : DesignInstanceTermId{};
}

DesignInstanceTermId DesignNetlistStorage::findInstanceTerm(DesignInstanceId owner, std::string_view term_name) const
{
  const auto pins = instanceTerms(owner);
  const auto& libraries = _library_registry.registry();
  const auto master = _registry.get<const DesignInstance>(owner.entity()).master;
  const auto indexed = findLibraryMasterTermName(libraries, master, term_name);
  if (!indexed || !libraries.valid(indexed->term.entity()) || !libraries.all_of<LibraryMasterTerm>(indexed->term.entity())) {
    return {};
  }
  const auto matches = [&](DesignInstanceTermId pin) { return uncheckedInstanceTerm(pin).master_term == indexed->term; };
  if (indexed->ordinal < pins.size() && matches(pins[indexed->ordinal])) {
    return pins[indexed->ordinal];
  }
  // Deleting a library term can shift the dense master ordinals. Existing
  // instances retain their original pin IDs and never bind to a reused slot.
  const auto found = std::find_if(pins.begin(), pins.end(), matches);
  return found == pins.end() ? DesignInstanceTermId{} : *found;
}

const DesignInstanceTerm* DesignNetlistStorage::findInstanceTermData(DesignInstanceId owner, std::string_view term_name) const
{
  const auto pin = findInstanceTerm(owner, term_name);
  return pin ? &uncheckedInstanceTerm(pin) : nullptr;
}

bool DesignNetlistStorage::referencesMaster(LibraryCellMasterId master) const
{
  const auto view = _registry.view<const DesignInstance>();
  for (const auto entity : view) {
    if (view.get<const DesignInstance>(entity).master == master) {
      return true;
    }
  }
  return false;
}

bool DesignNetlistStorage::referencesMasterTerm(LibraryMasterTermId term) const
{
  const auto view = _registry.view<const DesignInstanceTerm>();
  for (const auto entity : view) {
    if (view.get<const DesignInstanceTerm>(entity).master_term == term) {
      return true;
    }
  }
  return false;
}

uint32_t DesignNetlistStorage::instanceCount() const
{
  return static_cast<uint32_t>(_instance_names.size());
}

uint32_t DesignNetlistStorage::instanceTermCount() const
{
  return _instance_pin_count;
}

void DesignNetlistStorage::rebuildInstanceTerms()
{
  uint32_t count = 0;
  auto& terms = _registry.storage<DesignInstanceTerm>();
  for (const auto [entity, pins] : _registry.view<const DesignInstanceTerms>().each()) {
    if (pins.values.size() > std::numeric_limits<uint16_t>::max() + std::size_t{1}
        || pins.values.size() > std::numeric_limits<uint32_t>::max() - count) {
      throw std::logic_error("restored design instance pin capacity exceeded");
    }
    for (std::size_t ordinal = 0; ordinal < pins.values.size(); ++ordinal) {
      const auto id = pins.values[ordinal].entity();
      if (!terms.contains(id)) throw std::logic_error("restored design instance references a missing pin");
      terms.get(id).term_ordinal = static_cast<uint16_t>(ordinal);
    }
    count += static_cast<uint32_t>(pins.values.size());
  }
  _instance_pin_count = count;
}

void DesignNetlistStorage::validateRestoredInstanceTerms() const
{
  const auto& libraries = _library_registry.registry();
  uint32_t count = 0;
  std::vector<LibraryMasterTermId> terms;
  const auto instances = _registry.view<const DesignInstanceTerms, const DesignInstance>();
  for (const auto entity : instances) {
    const auto& pins = instances.get<const DesignInstanceTerms>(entity).values;
    const auto master = instances.get<const DesignInstance>(entity).master;
    terms.clear();
    for (std::size_t ordinal = 0; ordinal < pins.size(); ++ordinal) {
      const auto id = pins[ordinal];
      if (!contains(id)) {
        throw std::logic_error("restored design instance references a missing pin");
      }
      const auto& pin = uncheckedInstanceTerm(id);
      if (pin.term_ordinal != ordinal || pin.instance != DesignInstanceId{entity}
          || !libraries.valid(pin.master_term.entity()) || !libraries.all_of<LibraryMasterTerm>(pin.master_term.entity())
          || libraries.get<const LibraryMasterTerm>(pin.master_term.entity()).master != master) {
        throw std::logic_error("restored design instance pin has an invalid owner or master term");
      }
      terms.push_back(pin.master_term);
    }
    std::sort(terms.begin(), terms.end(), [](auto lhs, auto rhs) { return lhs.packed() < rhs.packed(); });
    if (std::adjacent_find(terms.begin(), terms.end()) != terms.end()) {
      throw std::logic_error("restored design instance contains duplicate pin references");
    }
    count += static_cast<uint32_t>(pins.size());
  }
  const auto live = _registry.view<const DesignInstanceTerm>();
  if (count != _instance_pin_count || static_cast<std::size_t>(std::distance(live.begin(), live.end())) != count) {
    throw std::logic_error("restored design instance pin is orphaned");
  }
}

DesignInstanceTerm& DesignNetlistStorage::uncheckedInstanceTerm(DesignInstanceTermId id) noexcept
{
  return _registry.get<DesignInstanceTerm>(id.entity());
}

const DesignInstanceTerm& DesignNetlistStorage::uncheckedInstanceTerm(DesignInstanceTermId id) const noexcept
{
  return _registry.get<const DesignInstanceTerm>(id.entity());
}

void DesignNetlistStorage::validateRestoredInstances() const
{
  for (const auto [entity, instance] : _registry.view<const DesignInstance>().each()) {
    validateInstance(instance, DesignInstanceId{entity});
  }
}

void DesignNetlistStorage::validateInstance(const DesignInstance& value, DesignInstanceId ignored) const
{
  constexpr uint32_t kKnownFlags = DesignInstanceFlag::kHasWeight | DesignInstanceFlag::kHasRegion | DesignInstanceFlag::kHasRegionBounds
                                   | DesignInstanceFlag::kHasHalo | DesignInstanceFlag::kHaloSoft | DesignInstanceFlag::kHasRouteHalo
                                   | DesignInstanceFlag::kDefNameEscapes;
  if (value.name.empty() || instanceNameInUse(value.name, ignored)) {
    throw std::invalid_argument("design instance name is empty or duplicated");
  }
  if (!isValidDesignOrientation(value.orientation) || !isValidPlacementStatus(value.placement_status)
      || !isValidInstanceSource(value.source) || (value.flags & ~kKnownFlags) != 0u) {
    throw std::invalid_argument("design instance enum or flags are invalid");
  }
  const bool has_weight = (value.flags & DesignInstanceFlag::kHasWeight) != 0u;
  if (value.weight < 0 || (!has_weight && value.weight != 0)) {
    throw std::invalid_argument("design instance weight and flags are inconsistent");
  }

  const bool has_region = (value.flags & DesignInstanceFlag::kHasRegion) != 0u;
  const bool has_region_bounds = (value.flags & DesignInstanceFlag::kHasRegionBounds) != 0u;
  if (has_region && has_region_bounds) {
    throw std::invalid_argument("design instance cannot use named and inline regions together");
  }
  if (has_region != static_cast<bool>(value.region)
      || (has_region && (!_registry.valid(value.region.entity()) || !_registry.all_of<DesignRegion>(value.region.entity())))) {
    throw std::invalid_argument("design instance region and flags are inconsistent");
  }
  if (has_region_bounds != !value.region_bounds.empty()) {
    throw std::invalid_argument("design instance inline region and flags are inconsistent");
  }
  for (const auto rectangle : value.region_bounds) {
    if (!rectangle.hasArea()) {
      throw std::invalid_argument("design instance inline region rectangle must have area");
    }
  }

  const bool has_halo = (value.flags & DesignInstanceFlag::kHasHalo) != 0u;
  const bool soft_halo = (value.flags & DesignInstanceFlag::kHaloSoft) != 0u;
  const bool halo_is_zero = value.halo.left == 0 && value.halo.bottom == 0 && value.halo.right == 0 && value.halo.top == 0;
  if (soft_halo && !has_halo) {
    throw std::invalid_argument("design instance SOFT halo requires HALO");
  }
  if ((!has_halo && !halo_is_zero) || value.halo.left < 0 || value.halo.bottom < 0 || value.halo.right < 0 || value.halo.top < 0) {
    throw std::invalid_argument("design instance halo and flags are inconsistent");
  }

  const bool has_route_halo = (value.flags & DesignInstanceFlag::kHasRouteHalo) != 0u;
  const bool has_route_layers = static_cast<bool>(value.route_halo.min_layer) && static_cast<bool>(value.route_halo.max_layer);
  if (has_route_halo != has_route_layers || (has_route_halo ? value.route_halo.distance < 0 : value.route_halo.distance != 0)) {
    throw std::invalid_argument("design instance route halo and flags are inconsistent");
  }
  if (has_route_halo) {
    const auto& tech = _tech_registry.registry();
    for (const auto layer : {value.route_halo.min_layer, value.route_halo.max_layer}) {
      if (!tech.valid(layer.entity()) || !tech.all_of<TechLayerInfo, TechRoutingLayer>(layer.entity())) {
        throw std::invalid_argument("design instance route halo references an invalid routing layer");
      }
    }
  }

  const auto& registry = _library_registry.registry();
  if (!value.master || !registry.valid(value.master.entity()) || !registry.all_of<LibraryCellMaster>(value.master.entity())) {
    throw std::invalid_argument("design instance references an invalid cell master");
  }
}

bool DesignNetlistStorage::instanceNameInUse(std::string_view name, DesignInstanceId ignored) const
{
  const auto found = _instance_names.find(_symbols.find(name));
  return found != _instance_names.end() && found->second != ignored;
}

void DesignNetlistStorage::ensureInstance(DesignInstanceId id) const
{
  if (!contains(id)) {
    throw std::out_of_range("invalid design instance id");
  }
}

void DesignNetlistStorage::ensureInstanceTerm(DesignInstanceTermId id) const
{
  if (!contains(id)) {
    throw std::out_of_range("invalid design instance term id");
  }
}

}  // namespace eccdb
