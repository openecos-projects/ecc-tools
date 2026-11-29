// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "design/netlist/storage/DesignNetlistStorage.h"

#include "design/netlist/storage/NetlistStorageHelpers.h"

#include <limits>
#include <stdexcept>
#include <utility>

#include "common/GeometryBounds.h"
#include "design/constraint/model/ConstraintComponents.h"
#include "geometry/DomainGeometryComponents.h"
#include "library/cell_master/model/CellMasterComponents.h"
#include "library/master_term/storage/MasterTermStorage.h"
#include "tech/TechRegistry.h"

#include "common/DenseMapCapacity.h"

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

DesignInstanceId DesignNetlistStorage::createInstance(DesignInstance instance, std::span<const Rect> region_bounds)
{
  const auto write = _design_registry.writeGuard();
  if (!instance.region_bounds.empty()) {
    throw std::invalid_argument("new design instance inline regions must use the region-bounds input");
  }
  validateInstance(instance, region_bounds);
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
  std::vector<GeometryShapeId> created_region_bounds;
  try {
    created_region_bounds = materializeInstanceRegionBounds(id, region_bounds);
    instance.region_bounds = created_region_bounds;
    _registry.emplace<DesignInstance>(entity, std::move(instance));
    _registry.emplace<GeometryBounds>(entity);
    auto& terms = _registry.emplace<DesignInstanceTerms>(entity, std::move(term_relations));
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
    for (const auto shape : created_region_bounds) {
      static_cast<void>(geometryRegistry().destroy(shape));
    }
    throw;
  }
  if (!created_region_bounds.empty()) {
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
  const auto old_region_bounds = stored.region_bounds;
  if (!instance.region_bounds.empty() && instance.region_bounds != old_region_bounds) {
    throw std::invalid_argument("design instance inline region IDs are storage-managed");
  }
  const bool replace_region_bounds = !region_bounds.empty();
  if (replace_region_bounds) {
    // A caller may pass a snapshot returned by instance(); its canonical IDs
    // are accepted as the existing value and replaced by the input rectangles.
    instance.region_bounds.clear();
  } else if (!old_region_bounds.empty()) {
    // A caller updating placement/name data should not need to round-trip
    // geometry handles merely to preserve a COMPONENT inline REGION.
    instance.flags |= DesignInstanceFlag::kHasRegionBounds;
    instance.region_bounds = old_region_bounds;
  }
  validateInstance(instance, region_bounds, id);

  const bool unchanged_name = instance.name == stored.name;
  SymbolId old_name{};
  SymbolId new_name{};
  if (!unchanged_name) {
    // Complete every allocation that is independent of new geometry before
    // creating shapes, so a failed name-index preparation cannot leak them.
    old_name = _symbols.find(stored.name);
    new_name = _symbols.intern(instance.name);
    detail::reserveDenseMapInsert(_instance_names);
  }

  std::vector<GeometryShapeId> created_region_bounds;
  const auto discard_created = [&]() noexcept {
    for (const auto shape : created_region_bounds) {
      static_cast<void>(geometryRegistry().destroy(shape));
    }
  };
  bool inserted_name = false;
  try {
    if (replace_region_bounds) {
      created_region_bounds = materializeInstanceRegionBounds(id, region_bounds);
      instance.region_bounds = created_region_bounds;
    }
    if (unchanged_name) {
      _registry.replace<DesignInstance>(id.entity(), std::move(instance));
    } else {
      const auto [unused, inserted] = _instance_names.emplace(new_name, id);
      if (!inserted) {
        throw std::logic_error("design instance name index is inconsistent");
      }
      inserted_name = true;
      _registry.replace<DesignInstance>(id.entity(), std::move(instance));
    }
  } catch (...) {
    if (inserted_name) {
      _instance_names.erase(new_name);
    }
    discard_created();
    throw;
  }
  if (!unchanged_name) {
    _instance_names.erase(old_name);
  }
  if (replace_region_bounds) {
    for (const auto shape : old_region_bounds) {
      static_cast<void>(geometryRegistry().destroy(shape));
    }
    _design_registry.markGeometryChanged();
  }
  _design_registry.markInstanceChanged(id);
}

void DesignNetlistStorage::swapMasterCompatible(DesignInstanceId id, LibraryCellMasterId master)
{
  const auto write = _design_registry.writeGuard();
  ensureInstance(id);
  const auto& libraries = _library_registry.registry();
  if (!master || !libraries.valid(master.entity()) || !libraries.all_of<LibraryCellMaster>(master.entity())) {
    throw std::invalid_argument("replacement master is not live in this library");
  }
  auto& instance = _registry.get<DesignInstance>(id.entity());
  if (instance.master == master) return;
  auto& terms = _registry.get<DesignInstanceTerms>(id.entity());
  const auto& replacement = libraries.get<const LibraryCellMaster>(master.entity());
  if (replacement.terms.size() != terms.values.size()) {
    throw std::invalid_argument("replacement master has an incompatible terminal set");
  }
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
    const auto found = findInstancePin(id, term.name);
    if (!found) {
      throw std::invalid_argument("replacement master has incompatible terminal names/directions/uses");
    }
    const auto indexed = findLibraryMasterTermName(libraries, master, term.name);
    if (!indexed || indexed->term != term_id || indexed->ordinal != ordered.size()) {
      throw std::invalid_argument("replacement master contains an invalid or duplicate terminal name");
    }
    const auto& record = uncheckedInstancePin(found);
    const auto& previous = libraries.get<const LibraryMasterTerm>(record.master_term.entity());
    if (previous.direction != term.direction || previous.use != term.use) {
      throw std::invalid_argument("replacement master has incompatible terminal names/directions/uses");
    }
    ordered.push_back(found);
  }
  auto& bounds = _registry.get_or_emplace<GeometryBounds>(id.entity());
  for (std::size_t ordinal = 0; ordinal < ordered.size(); ++ordinal) {
    auto& record = uncheckedInstancePin(ordered[ordinal]);
    record.master_term = replacement.terms[ordinal];
    record.term_ordinal = static_cast<uint16_t>(ordinal);
  }
  terms.values = std::move(ordered);
  instance.master = master;
  bounds.invalidate();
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

  const auto terms = instancePins(id);
  for (const auto term : terms) {
    if (!contains(term)) {
      return false;
    }
    const auto& stored = uncheckedInstancePin(term);
    if (stored.net || stored.special_net) {
      return false;
    }
  }
  for (const auto term : terms) {
    _registry.destroy(term.entity());
  }
  _instance_pin_count -= static_cast<uint32_t>(terms.size());
  const auto& region_bounds = _registry.get<const DesignInstance>(id.entity()).region_bounds;
  _instance_names.erase(_symbols.find(_registry.get<const DesignInstance>(id.entity()).name));
  for (const auto shape : region_bounds) {
    static_cast<void>(geometryRegistry().destroy(shape));
  }
  if (!region_bounds.empty()) {
    _design_registry.markGeometryChanged();
  }
  _registry.destroy(id.entity());
  _design_registry.markInstanceChanged(id);
  return true;
}

bool DesignNetlistStorage::contains(DesignInstanceId id) const
{
  return _registry.valid(id.entity()) && _registry.all_of<DesignInstance, DesignInstancePins>(id.entity());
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

std::span<const DesignInstancePinId> DesignNetlistStorage::instancePins(DesignInstanceId id) const
{
  ensureInstance(id);
  return _registry.get<const DesignInstancePins>(id.entity()).values;
}

std::vector<DesignInstanceId> DesignNetlistStorage::instances() const
{
  return componentIds<DesignInstanceId, DesignInstance>(_registry);
}

bool DesignNetlistStorage::contains(DesignInstancePinId id) const
{
  return id && _registry.valid(id.entity()) && _registry.all_of<DesignInstanceTerm>(id.entity());
}

const DesignInstancePin& DesignNetlistStorage::instancePin(DesignInstancePinId id) const
{
  ensureInstancePin(id);
  return uncheckedInstancePin(id);
}

DesignInstancePinId DesignNetlistStorage::findInstancePin(DesignInstanceId owner, LibraryMasterTermId term) const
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
  const auto found = findInstancePin(owner, master_term.name);
  return found && uncheckedInstancePin(found).master_term == term ? found : DesignInstancePinId{};
}

DesignInstancePinId DesignNetlistStorage::findInstancePin(DesignInstanceId owner, std::string_view term_name) const
{
  const auto pins = instancePins(owner);
  const auto& libraries = _library_registry.registry();
  const auto master = _registry.get<const DesignInstance>(owner.entity()).master;
  const auto indexed = findLibraryMasterTermName(libraries, master, term_name);
  if (!indexed || !libraries.valid(indexed->term.entity()) || !libraries.all_of<LibraryMasterTerm>(indexed->term.entity())) {
    return {};
  }
  const auto matches = [&](DesignInstancePinId pin) { return uncheckedInstancePin(pin).master_term == indexed->term; };
  if (indexed->ordinal < pins.size() && matches(pins[indexed->ordinal])) {
    return pins[indexed->ordinal];
  }
  // Deleting a library term can shift the dense master ordinals. Existing
  // instances retain their original pin IDs and never bind to a reused slot.
  const auto found = std::find_if(pins.begin(), pins.end(), matches);
  return found == pins.end() ? DesignInstancePinId{} : *found;
}

const DesignInstanceTerm* DesignNetlistStorage::findInstanceTermData(DesignInstanceId owner, std::string_view term_name) const
{
  const auto pin = findInstancePin(owner, term_name);
  return pin ? &uncheckedInstancePin(pin) : nullptr;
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

uint32_t DesignNetlistStorage::instancePinCount() const
{
  return _instance_pin_count;
}

void DesignNetlistStorage::validateRestoredInstancePins()
{
  const auto& libraries = _library_registry.registry();
  uint32_t count = 0;
  std::vector<LibraryMasterTermId> terms;
  const auto instances = _registry.view<const DesignInstanceTerms, const DesignInstance>();
  for (const auto entity : instances) {
    const auto& pins = instances.get<const DesignInstanceTerms>(entity).values;
    const auto master = instances.get<const DesignInstance>(entity).master;
    if (pins.size() > std::numeric_limits<uint16_t>::max() + std::size_t{1}
        || pins.size() > std::numeric_limits<uint32_t>::max() - count) {
      throw std::logic_error("restored design instance pin capacity exceeded");
    }
    terms.clear();
    for (std::size_t ordinal = 0; ordinal < pins.size(); ++ordinal) {
      const auto id = pins[ordinal];
      if (!contains(id)) {
        throw std::logic_error("restored design instance references a missing pin");
      }
      auto& pin = uncheckedInstancePin(id);
      if (pin.instance != DesignInstanceId{entity}
          || !libraries.valid(pin.master_term.entity()) || !libraries.all_of<LibraryMasterTerm>(pin.master_term.entity())
          || libraries.get<const LibraryMasterTerm>(pin.master_term.entity()).master != master) {
        throw std::logic_error("restored design instance pin has an invalid owner or master term");
      }
      pin.term_ordinal = static_cast<uint16_t>(ordinal);
      terms.push_back(pin.master_term);
    }
    std::sort(terms.begin(), terms.end(), [](auto lhs, auto rhs) { return lhs.packed() < rhs.packed(); });
    if (std::adjacent_find(terms.begin(), terms.end()) != terms.end()) {
      throw std::logic_error("restored design instance contains duplicate pin references");
    }
    count += static_cast<uint32_t>(pins.size());
  }
  const auto live = _registry.view<const DesignInstanceTerm>();
  if (static_cast<std::size_t>(std::distance(live.begin(), live.end())) != count) {
    throw std::logic_error("restored design instance pin is orphaned");
  }
  _instance_pin_count = count;
}

DesignInstancePin& DesignNetlistStorage::uncheckedInstancePin(DesignInstancePinId id) noexcept
{
  return _registry.get<DesignInstanceTerm>(id.entity());
}

const DesignInstancePin& DesignNetlistStorage::uncheckedInstancePin(DesignInstancePinId id) const noexcept
{
  return _registry.get<const DesignInstanceTerm>(id.entity());
}

void DesignNetlistStorage::validateInstance(const DesignInstance& value,
                                            std::span<const Rect> region_bounds,
                                            DesignInstanceId ignored) const
{
  constexpr uint32_t kKnownFlags = DesignInstanceFlag::kHasWeight | DesignInstanceFlag::kHasRegion | DesignInstanceFlag::kHasRegionBounds
                                   | DesignInstanceFlag::kHasHalo | DesignInstanceFlag::kHaloSoft | DesignInstanceFlag::kHasRouteHalo;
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
  const bool has_canonical_region_bounds = !value.region_bounds.empty();
  const bool has_input_region_bounds = !region_bounds.empty();
  if (has_canonical_region_bounds && has_input_region_bounds) {
    throw std::invalid_argument("design instance cannot mix canonical and input inline regions");
  }
  if (has_region_bounds != (has_canonical_region_bounds || has_input_region_bounds)) {
    throw std::invalid_argument("design instance inline region and flags are inconsistent");
  }
  for (const auto rectangle : region_bounds) {
    if (!rectangle.isValid() || !rectangle.hasArea()) {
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

std::vector<GeometryShapeId> DesignNetlistStorage::materializeInstanceRegionBounds(DesignInstanceId id,
                                                                                     std::span<const Rect> region_bounds)
{
  std::vector<GeometryShapeId> result;
  result.reserve(region_bounds.size());
  try {
    for (const auto rectangle : region_bounds) {
      result.push_back(geometryRegistry().create(designInstanceOwner(id), GeometryRectangle{.rectangle = rectangle.normalized()}));
    }
    return result;
  } catch (...) {
    for (const auto shape : result) {
      static_cast<void>(geometryRegistry().destroy(shape));
    }
    throw;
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

void DesignNetlistStorage::ensureInstancePin(DesignInstancePinId id) const
{
  if (!contains(id)) {
    throw std::out_of_range("invalid design instance pin id");
  }
}

}  // namespace eccdb
