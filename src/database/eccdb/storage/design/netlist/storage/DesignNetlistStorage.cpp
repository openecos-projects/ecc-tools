// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "design/netlist/storage/NetlistStorageHelpers.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "design/guide/model/GuideComponents.h"
#include "design/non_default_rule/component/NonDefaultRuleComponents.h"
#include "common/GeometryBounds.h"
#include "design/routing/component/RoutingComponents.h"
#include "design/routing/storage/DesignRoutingStorage.h"
#include "design/via/component/ViaComponents.h"
#include "geometry/DomainGeometryComponents.h"
#include "tech/TechRegistry.h"
#include "tech/common/TechLayerTypes.h"
#include "tech/non_default_rule/model/NonDefaultRuleComponents.h"
#include "tech/routing_layer/model/RoutingLayerComponents.h"

#include "common/DenseMapCapacity.h"

namespace eccdb {

using netlist_detail::isValidSignalUse;
using netlist_detail::componentIds;

namespace {

bool isValidNetSource(DesignNetSource source)
{
  switch (source) {
    case DesignNetSource::kNone:
    case DesignNetSource::kNetlist:
    case DesignNetSource::kDist:
    case DesignNetSource::kUser:
    case DesignNetSource::kTiming:
    case DesignNetSource::kTest:
      return true;
  }
  return false;
}

template <typename Component, typename Id>
void unlinkNetPin(DesignNetlistStorage::registry_type& registry, DesignNetId owner, Id pin)
{
  auto* connections = registry.try_get<Component>(owner.entity());
  if (connections == nullptr) {
    throw std::logic_error("design net reverse connection is missing");
  }
  connections->erase(pin);
  if (connections->values.empty()) {
    registry.remove<Component>(owner.entity());
  }
}

}  // namespace

std::span<const DesignInstancePinId> DesignNetlistStorage::instancePins(DesignNetId owner) const
{
  ensureNet(owner);
  const auto* connections = _registry.try_get<const DesignNetInstancePins>(owner.entity());
  return connections == nullptr ? std::span<const DesignInstancePinId>{} : std::span<const DesignInstancePinId>{connections->values};
}

DesignNetId DesignNetlistStorage::createNet(DesignNet net)
{
  return createNet(std::move(net), false);
}

DesignNetId DesignNetlistStorage::createSpecialNet(DesignNet net)
{
  return createNet(std::move(net), true);
}

void DesignNetlistStorage::updateNet(DesignNetId id, DesignNet net)
{
  ensureNet(id);
  const bool special = isSpecialNet(id);
  validateNet(net, special, id);
  const auto& stored = _registry.get<const DesignNet>(id.entity());
  const bool geometry_changed = net.non_default_rule != stored.non_default_rule
                                 || net.design_non_default_rule != stored.design_non_default_rule;
  if (net.name == stored.name) {
    _registry.replace<DesignNet>(id.entity(), std::move(net));
    if (geometry_changed) _design_registry.markGeometryChanged();
    return;
  }

  auto& names = special ? _special_net_names : _regular_net_names;
  const auto old_name = _symbols.find(stored.name);
  const auto new_name = _symbols.intern(net.name);
  detail::reserveDenseMapInsert(names);
  try {
    const auto [unused, inserted] = names.emplace(new_name, id);
    if (!inserted) {
      throw std::logic_error("design net name index is inconsistent");
    }
    _registry.replace<DesignNet>(id.entity(), std::move(net));
  } catch (...) {
    const auto indexed = names.find(new_name);
    if (indexed != names.end() && indexed->second == id) {
      names.erase(new_name);
    }
    throw;
  }
  names.erase(old_name);
  if (geometry_changed) _design_registry.markGeometryChanged();
}

bool DesignNetlistStorage::destroyNet(DesignNetId id)
{
  if (!contains(id) || !instancePins(id).empty() || !ioPins(id).empty() || specialNetWildcard(id) != nullptr) {
    return false;
  }
  if (const auto* geometry = _registry.try_get<const DesignNetGeometry>(id.entity());
      geometry != nullptr && !geometry->shapes.empty()) {
    return false;
  }
  if (!_routing.wireIds(id).empty()) {
    return false;
  }
  std::vector<GeometryShapeId> guide_shapes;
  if (const auto* guides = _registry.try_get<const DesignNetRouteGuides>(id.entity()); guides != nullptr) {
    guide_shapes = guides->values;
  }
  std::vector<GeometryShapeId> track_shapes;
  if (const auto* tracks = _registry.try_get<const DesignNetTrackAssignments>(id.entity()); tracks != nullptr) {
    track_shapes = tracks->values;
  }
  auto& names = isSpecialNet(id) ? _special_net_names : _regular_net_names;
  names.erase(_symbols.find(_registry.get<const DesignNet>(id.entity()).name));
  _registry.destroy(id.entity());
  geometryRegistry().destroy(guide_shapes);
  geometryRegistry().destroy(track_shapes);
  if (!guide_shapes.empty() || !track_shapes.empty()) {
    _design_registry.markGeometryChanged();
  }
  return true;
}

bool DesignNetlistStorage::contains(DesignNetId id) const
{
  return _registry.valid(id.entity()) && _registry.all_of<DesignNet>(id.entity());
}

bool DesignNetlistStorage::isSpecialNet(DesignNetId id) const
{
  ensureNet(id);
  return _registry.all_of<DesignSpecialNet>(id.entity());
}

DesignNetId DesignNetlistStorage::findNet(std::string_view name) const
{
  const auto regular = findRegularNet(name);
  return regular ? regular : findSpecialNet(name);
}

DesignNetId DesignNetlistStorage::findRegularNet(std::string_view name) const
{
  const auto found = _regular_net_names.find(_symbols.find(name));
  return found == _regular_net_names.end() ? DesignNetId{} : found->second;
}

DesignNetId DesignNetlistStorage::findSpecialNet(std::string_view name) const
{
  const auto found = _special_net_names.find(_symbols.find(name));
  return found == _special_net_names.end() ? DesignNetId{} : found->second;
}

const DesignNet& DesignNetlistStorage::net(DesignNetId id) const
{
  ensureNet(id);
  return _registry.get<const DesignNet>(id.entity());
}

std::vector<DesignNetId> DesignNetlistStorage::nets() const
{
  return componentIds<DesignNetId, DesignNet>(_registry);
}

std::vector<DesignNetId> DesignNetlistStorage::regularNets() const
{
  const auto view = _registry.view<const DesignNet>(entt::exclude<DesignSpecialNet>);
  std::vector<DesignNetId> result;
  for (const auto entity : view) {
    result.emplace_back(entity);
  }
  return result;
}

std::vector<DesignNetId> DesignNetlistStorage::specialNets() const
{
  const auto view = _registry.view<const DesignNet, const DesignSpecialNet>();
  std::vector<DesignNetId> result;
  for (const auto entity : view) {
    result.emplace_back(entity);
  }
  return result;
}

void DesignNetlistStorage::setNetOptions(DesignNetId net, DesignNetOptions options)
{
  validateNetOptions(net, options);
  _registry.emplace_or_replace<DesignNetOptions>(net.entity(), std::move(options));
}

const DesignNetOptions* DesignNetlistStorage::netOptions(DesignNetId net) const
{
  ensureNet(net);
  return _registry.try_get<const DesignNetOptions>(net.entity());
}

void DesignNetlistStorage::setNetAliases(DesignNetId net, DesignNetAliases aliases)
{
  ensureNet(net);
  if (aliases.names.empty()) {
    _registry.remove<DesignNetAliases>(net.entity());
    return;
  }
  _registry.emplace_or_replace<DesignNetAliases>(net.entity(), std::move(aliases));
}

const DesignNetAliases* DesignNetlistStorage::netAliases(DesignNetId net) const
{
  ensureNet(net);
  return _registry.try_get<const DesignNetAliases>(net.entity());
}

void DesignNetlistStorage::connect(DesignInstancePinId pin, DesignNetId owner)
{
  auto& stored = uncheckedInstancePin(pin);
  auto& relation = _registry.all_of<DesignSpecialNet>(owner.entity()) ? stored.special_net : stored.net;
  if (relation == owner) {
    return;
  }
  _registry.get_or_emplace<DesignNetInstancePins>(owner.entity()).append(pin);
  if (relation) {
    unlinkNetPin<DesignNetInstancePins>(_registry, relation, pin);
  }
  relation = owner;
}

void DesignNetlistStorage::disconnect(DesignInstancePinId pin)
{
  ensureInstancePin(pin);
  auto& stored = uncheckedInstancePin(pin);
  if (stored.net) {
    unlinkNetPin<DesignNetInstancePins>(_registry, stored.net, pin);
  }
  if (stored.special_net) {
    unlinkNetPin<DesignNetInstancePins>(_registry, stored.special_net, pin);
  }
  stored.net = {};
  stored.special_net = {};
}

void DesignNetlistStorage::disconnect(DesignInstancePinId pin, DesignNetId owner)
{
  ensureInstancePin(pin);
  ensureNet(owner);
  auto& stored = uncheckedInstancePin(pin);
  auto& relation = isSpecialNet(owner) ? stored.special_net : stored.net;
  if (relation != owner) {
    throw std::logic_error("design instance pin is not connected to the requested net");
  }
  unlinkNetPin<DesignNetInstancePins>(_registry, owner, pin);
  relation = {};
}

void DesignNetlistStorage::connect(DesignIoPinId pin, DesignNetId owner)
{
  auto& stored = _registry.get<DesignIoPin>(pin.entity());
  auto& relation = _registry.all_of<DesignSpecialNet>(owner.entity()) ? stored.special_net : stored.net;
  if (relation == owner) {
    return;
  }
  _registry.get_or_emplace<DesignNetIoPins>(owner.entity()).append(pin);
  if (relation) {
    unlinkNetPin<DesignNetIoPins>(_registry, relation, pin);
  }
  relation = owner;
  _design_registry.markGeometryChanged();
}

void DesignNetlistStorage::disconnect(DesignIoPinId pin)
{
  ensureIoPin(pin);
  auto& stored = _registry.get<DesignIoPin>(pin.entity());
  if (stored.net) {
    unlinkNetPin<DesignNetIoPins>(_registry, stored.net, pin);
  }
  if (stored.special_net) {
    unlinkNetPin<DesignNetIoPins>(_registry, stored.special_net, pin);
  }
  stored.net = {};
  stored.special_net = {};
  _design_registry.markGeometryChanged();
}

void DesignNetlistStorage::disconnect(DesignIoPinId pin, DesignNetId owner)
{
  ensureIoPin(pin);
  ensureNet(owner);
  auto& stored = _registry.get<DesignIoPin>(pin.entity());
  auto& relation = isSpecialNet(owner) ? stored.special_net : stored.net;
  if (relation != owner) {
    throw std::logic_error("design IO pin is not connected to the requested net");
  }
  unlinkNetPin<DesignNetIoPins>(_registry, owner, pin);
  relation = {};
  _design_registry.markGeometryChanged();
}

void DesignNetlistStorage::disconnectAll(DesignNetId owner)
{
  ensureNet(owner);
  clearSpecialNetWildcards(owner);
  const bool special = _registry.all_of<DesignSpecialNet>(owner.entity());
  if (const auto* pins = _registry.try_get<DesignNetInstancePins>(owner.entity())) {
    for (const auto id : pins->values) {
      auto& term = uncheckedInstancePin(id);
      (special ? term.special_net : term.net) = {};
    }
    _registry.remove<DesignNetInstancePins>(owner.entity());
  }
  if (const auto* pins = _registry.try_get<DesignNetIoPins>(owner.entity())) {
    for (const auto id : pins->values) {
      auto& term = _registry.get<DesignBlockTerm>(id.entity());
      (special ? term.special_net : term.net) = {};
    }
    _registry.remove<DesignNetIoPins>(owner.entity());
    _design_registry.markGeometryChanged();
  }
}

void DesignNetlistStorage::replaceConnections(DesignNetId owner,
                                             std::span<const DesignInstanceTermId> instance_terms,
                                             std::span<const DesignBlockTermId> block_terms)
{
  ensureNet(owner);
  // Own inputs first: they may borrow target or source reverse lists.
  DesignNetInstancePins new_instance_pins;
  DesignNetIoPins new_block_pins;
  auto& new_instances = new_instance_pins.values;
  auto& new_blocks = new_block_pins.values;
  new_instances.assign(instance_terms.begin(), instance_terms.end());
  new_blocks.assign(block_terms.begin(), block_terms.end());
  new_instance_pins.rebuildPositions();
  new_block_pins.rebuildPositions();
  const bool special = _registry.all_of<DesignSpecialNet>(owner.entity());
  struct Source
  {
    DesignNetId net;
    DesignNetInstancePins instances;
    DesignNetIoPins blocks;
  };
  std::vector<Source> sources;
  std::unordered_map<uint64_t, std::size_t> source_indices;
  std::unordered_set<uint64_t> incoming_instances;
  std::unordered_set<uint64_t> incoming_blocks;
  incoming_instances.reserve(new_instances.size());
  incoming_blocks.reserve(new_blocks.size());
  const auto add_source = [&](DesignNetId source) {
    if (!source || source == owner || source_indices.contains(source.packed())) return;
    source_indices.emplace(source.packed(), sources.size());
    sources.push_back(Source{.net = source});
  };
  for (const auto id : new_instances) {
    const auto& term = uncheckedInstancePin(id);
    incoming_instances.insert(id.packed());
    add_source(special ? term.special_net : term.net);
  }
  for (const auto id : new_blocks) {
    const auto& term = _registry.get<const DesignBlockTerm>(id.entity());
    incoming_blocks.insert(id.packed());
    add_source(special ? term.special_net : term.net);
  }
  // Filter each affected source once rather than repeatedly find/erase the
  // same large vector. Every allocation precedes the first relation change.
  for (auto& source : sources) {
    const auto old_instances = instancePins(source.net);
    source.instances.values.reserve(old_instances.size());
    for (const auto id : old_instances) {
      if (!incoming_instances.contains(id.packed())) source.instances.values.push_back(id);
    }
    const auto old_blocks = ioPins(source.net);
    source.blocks.values.reserve(old_blocks.size());
    for (const auto id : old_blocks) {
      if (!incoming_blocks.contains(id.packed())) source.blocks.values.push_back(id);
    }
    source.instances.rebuildPositions();
    source.blocks.rebuildPositions();
  }
  static_cast<void>(_registry.get_or_emplace<DesignNetInstancePins>(owner.entity()));
  static_cast<void>(_registry.get_or_emplace<DesignNetIoPins>(owner.entity()));
  clearSpecialNetWildcards(owner);
  for (const auto id : instancePins(owner)) {
    auto& term = uncheckedInstancePin(id);
    (special ? term.special_net : term.net) = {};
  }
  const bool block_geometry_changed = !ioPins(owner).empty() || !new_blocks.empty();
  for (const auto id : ioPins(owner)) {
    auto& term = _registry.get<DesignBlockTerm>(id.entity());
    (special ? term.special_net : term.net) = {};
  }
  for (auto& source : sources) {
    if (auto* list = _registry.try_get<DesignNetInstancePins>(source.net.entity())) {
      *list = std::move(source.instances);
      if (list->values.empty()) _registry.remove<DesignNetInstancePins>(source.net.entity());
    }
    if (auto* list = _registry.try_get<DesignNetIoPins>(source.net.entity())) {
      *list = std::move(source.blocks);
      if (list->values.empty()) _registry.remove<DesignNetIoPins>(source.net.entity());
    }
  }
  // Removing a source component can swap another component into its dense
  // slot. Reacquire target references only after all source removals.
  auto& instances = _registry.get<DesignNetInstancePins>(owner.entity());
  auto& blocks = _registry.get<DesignNetIoPins>(owner.entity());
  instances = std::move(new_instance_pins);
  blocks = std::move(new_block_pins);
  for (const auto id : instances.values) {
    auto& term = uncheckedInstancePin(id);
    (special ? term.special_net : term.net) = owner;
  }
  for (const auto id : blocks.values) {
    auto& term = _registry.get<DesignBlockTerm>(id.entity());
    (special ? term.special_net : term.net) = owner;
  }
  if (instances.values.empty()) _registry.remove<DesignNetInstancePins>(owner.entity());
  if (blocks.values.empty()) _registry.remove<DesignNetIoPins>(owner.entity());
  if (block_geometry_changed) _design_registry.markGeometryChanged();
}

uint32_t DesignNetlistStorage::netCount() const
{
  return static_cast<uint32_t>(_registry.storage<DesignNet>().size());
}

void DesignNetlistStorage::rebuildNameIndexes()
{
  decltype(_instance_names) instance_names;
  decltype(_io_pin_names) io_pin_names;
  decltype(_regular_net_names) regular_net_names;
  decltype(_special_net_names) special_net_names;
  instance_names.reserve(_registry.storage<DesignInstance>().size());
  io_pin_names.reserve(ioPinCount());
  regular_net_names.reserve(netCount());
  special_net_names.reserve(_registry.storage<DesignSpecialNet>().size());

  const auto instance_view = _registry.view<const DesignInstance>();
  for (const auto entity : instance_view) {
    if (!instance_names.emplace(_symbols.intern(instance_view.get<const DesignInstance>(entity).name), DesignInstanceId{entity}).second) {
      throw std::logic_error("duplicate design instance while rebuilding name indexes");
    }
  }

  const auto io_pin_view = _registry.view<const DesignIoPin>();
  for (const auto entity : io_pin_view) {
    const auto& term = io_pin_view.get<const DesignIoPin>(entity);
    if (!io_pin_names.emplace(_symbols.intern(term.name), DesignIoPinId{entity}).second) {
      throw std::logic_error("duplicate design IO pin while rebuilding name indexes");
    }
    // Restore/rollback boundary only: both sides of the persistent ownership
    // relation must refer to the same live BTerm and BPin entities.
    for (const auto pin : term.pins) {
      if (!contains(pin) || _registry.get<const DesignBlockPin>(pin.entity()).term != DesignBlockTermId{entity}) {
        throw std::logic_error("invalid block term to block pin relation after restore");
      }
    }
  }
  const auto block_pin_view = _registry.view<const DesignBlockPin>();
  for (const auto entity : block_pin_view) {
    const auto owner = block_pin_view.get<const DesignBlockPin>(entity).term;
    if (!contains(owner)) {
      throw std::logic_error("invalid block pin owner after restore");
    }
    const auto& ids = _registry.get<const DesignBlockTerm>(owner.entity()).pins;
    if (std::count(ids.begin(), ids.end(), DesignBlockPinId{entity}) != 1) {
      throw std::logic_error("block pin must occur once in its owner relation after restore");
    }
  }

  const auto net_view = _registry.view<const DesignNet>();
  for (const auto entity : net_view) {
    auto& names = _registry.all_of<DesignSpecialNet>(entity) ? special_net_names : regular_net_names;
    if (!names.emplace(_symbols.intern(net_view.get<const DesignNet>(entity).name), DesignNetId{entity}).second) {
      throw std::logic_error("duplicate design net while rebuilding name indexes");
    }
  }

  _instance_names.swap(instance_names);
  _io_pin_names.swap(io_pin_names);
  _regular_net_names.swap(regular_net_names);
  _special_net_names.swap(special_net_names);
}

DesignNetId DesignNetlistStorage::createNet(DesignNet net, bool special)
{
  validateNet(net, special);
  const auto name = _symbols.intern(net.name);
  auto& names = special ? _special_net_names : _regular_net_names;
  detail::reserveDenseMapInsert(names);
  const auto entity = _registry.create();
  const DesignNetId id{entity};
  try {
    _registry.emplace<DesignNet>(entity, std::move(net));
    _registry.emplace<GeometryBounds>(entity);
    if (special) {
      _registry.emplace<DesignSpecialNet>(entity);
    }
    const auto [unused, inserted] = names.emplace(name, id);
    if (!inserted) {
      throw std::logic_error("design net name index is inconsistent");
    }
  } catch (...) {
    const auto indexed = names.find(name);
    if (indexed != names.end() && indexed->second == id) {
      names.erase(name);
    }
    _registry.destroy(entity);
    throw;
  }
  return id;
}

void DesignNetlistStorage::validateNet(const DesignNet& value, bool special, DesignNetId ignored) const
{
  constexpr uint32_t kKnownFlags
      = DesignNetFlag::kHasWeight | DesignNetFlag::kFixedBump | DesignNetFlag::kHasNonDefaultRule | DesignNetFlag::kMustJoin
        | DesignNetFlag::kHasJumpers;
  if (value.name.empty() || netNameInUse(value.name, special, ignored) || !isValidSignalUse(value.use) || !isValidNetSource(value.source)
      || (value.flags & ~kKnownFlags) != 0u) {
    throw std::invalid_argument("design net name, enum or flags are invalid");
  }
  const bool has_weight = (value.flags & DesignNetFlag::kHasWeight) != 0u;
  if (value.weight < 0 || (!has_weight && value.weight != 0)) {
    throw std::invalid_argument("design net weight and flags are inconsistent");
  }
  const bool has_ndr = (value.flags & DesignNetFlag::kHasNonDefaultRule) != 0u;
  const bool must_join = (value.flags & DesignNetFlag::kMustJoin) != 0u;
  if ((must_join && special) || (must_join && ignored && !ioPins(ignored).empty())) {
    throw std::invalid_argument("design MUSTJOIN must be a regular net without top-level IO pins");
  }
  const auto& tech = _tech_registry.registry();
  const bool has_tech_ndr = static_cast<bool>(value.non_default_rule);
  const bool has_design_ndr = static_cast<bool>(value.design_non_default_rule);
  const bool valid_tech_ndr
      = has_tech_ndr && tech.valid(value.non_default_rule.entity()) && tech.all_of<TechNonDefaultRule>(value.non_default_rule.entity());
  const bool valid_design_ndr = has_design_ndr && _registry.valid(value.design_non_default_rule.entity())
                                && _registry.all_of<DesignNonDefaultRule>(value.design_non_default_rule.entity());
  if (has_ndr != (has_tech_ndr || has_design_ndr) || (has_tech_ndr && has_design_ndr)
      || (has_tech_ndr && !valid_tech_ndr) || (has_design_ndr && !valid_design_ndr)) {
    throw std::invalid_argument("design net non-default rule and flags are inconsistent");
  }
}

void DesignNetlistStorage::validateNetOptions(DesignNetId net, const DesignNetOptions& value) const
{
  ensureNet(net);
  constexpr uint32_t kKnownFlags = DesignNetOptionsFlag::kHasOriginal | DesignNetOptionsFlag::kHasPattern
                                   | DesignNetOptionsFlag::kHasEstimatedCapacitance | DesignNetOptionsFlag::kHasFrequency
                                   | DesignNetOptionsFlag::kHasXTalk | DesignNetOptionsFlag::kHasStyle | DesignNetOptionsFlag::kHasVoltage;
  if ((value.flags & ~kKnownFlags) != 0u || (value.flags == 0u && value.spacing_rules.empty())) {
    throw std::invalid_argument("design net options are empty or contain unknown flags");
  }

  const bool has_original = (value.flags & DesignNetOptionsFlag::kHasOriginal) != 0u;
  const bool has_pattern = (value.flags & DesignNetOptionsFlag::kHasPattern) != 0u;
  const bool valid_pattern = value.pattern == DesignNetPattern::kNone || value.pattern == DesignNetPattern::kBalanced
                             || value.pattern == DesignNetPattern::kSteiner || value.pattern == DesignNetPattern::kTrunk
                             || value.pattern == DesignNetPattern::kWiredLogic;
  const bool has_capacitance = (value.flags & DesignNetOptionsFlag::kHasEstimatedCapacitance) != 0u;
  const bool has_frequency = (value.flags & DesignNetOptionsFlag::kHasFrequency) != 0u;
  const bool has_xtalk = (value.flags & DesignNetOptionsFlag::kHasXTalk) != 0u;
  const bool has_style = (value.flags & DesignNetOptionsFlag::kHasStyle) != 0u;
  const bool has_voltage = (value.flags & DesignNetOptionsFlag::kHasVoltage) != 0u;
  if (has_original == value.original.empty() || !valid_pattern || has_pattern != (value.pattern != DesignNetPattern::kNone)
      || !std::isfinite(value.estimated_capacitance) || value.estimated_capacitance < 0.0
      || (!has_capacitance && value.estimated_capacitance != 0.0) || !std::isfinite(value.frequency) || value.frequency < 0.0
      || (!has_frequency && value.frequency != 0.0) || value.xtalk < 0 || (!has_xtalk && value.xtalk != 0) || value.style < 0
      || (!has_style && value.style != 0) || value.voltage < 0 || (!has_voltage && value.voltage != 0)) {
    throw std::invalid_argument("design net option values and flags are inconsistent");
  }

  const bool special = isSpecialNet(net);
  if ((!special && (has_voltage || !value.spacing_rules.empty())) || (special && has_xtalk)) {
    throw std::invalid_argument("design net options do not match NET or SPECIALNET syntax");
  }
  const auto& tech = _tech_registry.registry();
  for (const auto& rule : value.spacing_rules) {
    constexpr uint32_t kKnownSpacingFlags = DesignNetSpacingRuleFlag::kHasRange;
    const bool has_range = (rule.flags & DesignNetSpacingRuleFlag::kHasRange) != 0u;
    if (!rule.layer || !tech.valid(rule.layer.entity()) || !tech.all_of<TechLayerInfo, TechRoutingLayer>(rule.layer.entity())
        || rule.spacing < 0 || (rule.flags & ~kKnownSpacingFlags) != 0u
        || (has_range && (rule.range_left < 0 || rule.range_right < rule.range_left))
        || (!has_range && (rule.range_left != 0 || rule.range_right != 0))) {
      throw std::invalid_argument("design SPECIALNET spacing rule is invalid");
    }
  }
}

bool DesignNetlistStorage::netNameInUse(std::string_view name, bool special, DesignNetId ignored) const
{
  const auto& names = special ? _special_net_names : _regular_net_names;
  const auto found = names.find(_symbols.find(name));
  return found != names.end() && found->second != ignored;
}

void DesignNetlistStorage::ensureNet(DesignNetId id) const
{
  if (!contains(id)) {
    throw std::out_of_range("invalid design net id");
  }
}

}  // namespace eccdb
