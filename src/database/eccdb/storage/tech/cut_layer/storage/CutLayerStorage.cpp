// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "tech/cut_layer/storage/CutLayerStorage.h"

#include <stdexcept>
#include <utility>

namespace eccdb {

namespace {

void validateSpacingRule(const TechCutSpacingRule& rule)
{
  if (rule.spacing < 0) {
    throw std::invalid_argument("CUT spacing must be non-negative");
  }
  if ((rule.flags & TechCutSpacingRuleFlag::kSameNetPgOnly) != 0 && (rule.flags & TechCutSpacingRuleFlag::kSameNet) == 0) {
    throw std::invalid_argument("CUT SPACING PGONLY requires SAMENET");
  }
  if ((rule.flags & TechCutSpacingRuleFlag::kHasSecondLayer) != 0 && rule.second_layer_name.empty()) {
    throw std::invalid_argument("CUT SPACING LAYER requires a layer name");
  }
  if ((rule.flags & TechCutSpacingRuleFlag::kStack) != 0 && (rule.flags & TechCutSpacingRuleFlag::kHasSecondLayer) == 0) {
    throw std::invalid_argument("CUT SPACING STACK requires LAYER");
  }
  if ((rule.flags & TechCutSpacingRuleFlag::kExceptSamePgNet) != 0 && (rule.flags & TechCutSpacingRuleFlag::kHasAdjacentCuts) == 0) {
    throw std::invalid_argument("CUT SPACING EXCEPTSAMEPGNET requires ADJACENTCUTS");
  }
  if ((rule.flags & TechCutSpacingRuleFlag::kHasCutArea) != 0 && rule.cut_area < 0) {
    throw std::invalid_argument("CUT SPACING AREA must be non-negative");
  }
}

void validateArraySpacingRule(const TechCutArraySpacingRule& rule)
{
  if ((rule.flags & TechCutArraySpacingRuleFlag::kHasViaWidth) != 0 && rule.via_width < 0) {
    throw std::invalid_argument("CUT array-spacing WIDTH must be non-negative");
  }
  uint32_t previous_count = 0;
  for (const auto& item : rule.items) {
    if (item.array_cut_count == 0 || item.array_cut_count <= previous_count || item.spacing < 0) {
      throw std::invalid_argument("CUT array-spacing entries must have increasing cut counts and non-negative spacing");
    }
    previous_count = item.array_cut_count;
  }
}

void validateOrthogonalSpacingTableRule(const TechCutOrthogonalSpacingTableRule& rule)
{
  if (rule.items.empty()) {
    throw std::invalid_argument("CUT orthogonal spacing table requires at least one row");
  }
  for (const auto& item : rule.items) {
    if (item.within < 0 || item.spacing < 0) {
      throw std::invalid_argument("CUT orthogonal spacing-table distances must be non-negative");
    }
  }
}

}  // namespace

TechCutLayerId TechCutLayerStorage::createLayer(TechLayerInfo info, TechCutLayer cut)
{
  validateLayerInfo(info);
  const auto entity = _registry.create();
  try {
    _registry.emplace<TechLayerInfo>(entity, std::move(info));
    _registry.emplace<TechCutLayer>(entity, std::move(cut));
  } catch (...) {
    if (_registry.valid(entity)) {
      _registry.destroy(entity);
    }
    throw;
  }
  return TechCutLayerId{entity};
}

void TechCutLayerStorage::validateLayerInfo(const TechLayerInfo& info)
{
  if (info.name.empty()) {
    throw std::invalid_argument("cut layer name is required");
  }
  if (info.mask_count == 0) {
    throw std::invalid_argument("cut layer mask count must be positive");
  }
}

bool TechCutLayerStorage::contains(TechCutLayerId id) const
{
  return _registry.valid(id.entity()) && _registry.all_of<TechLayerInfo, TechCutLayer>(id.entity());
}

TechCutLayerId TechCutLayerStorage::findLayerById(uint32_t id) const
{
  const auto entity = static_cast<TechEntity>(id);
  return _registry.valid(entity) && _registry.all_of<TechLayerInfo, TechCutLayer>(entity) ? TechCutLayerId{entity} : TechCutLayerId{};
}

TechLayerInfo& TechCutLayerStorage::layerInfo(TechCutLayerId id)
{
  ensureLayer(id);
  return _registry.get<TechLayerInfo>(id.entity());
}

const TechLayerInfo& TechCutLayerStorage::layerInfo(TechCutLayerId id) const
{
  ensureLayer(id);
  return _registry.get<TechLayerInfo>(id.entity());
}

TechCutLayer& TechCutLayerStorage::cutLayer(TechCutLayerId id)
{
  ensureLayer(id);
  return _registry.get<TechCutLayer>(id.entity());
}

const TechCutLayer& TechCutLayerStorage::cutLayer(TechCutLayerId id) const
{
  ensureLayer(id);
  return _registry.get<TechCutLayer>(id.entity());
}

uint32_t TechCutLayerStorage::ruleCount(TechCutLayerId id) const
{
  ensureLayer(id);

  uint32_t count = 0;
  if (const auto* refs = _registry.try_get<TechRuleRefs<TechCutSpacingRuleId>>(id.entity()); refs != nullptr) {
    count += static_cast<uint32_t>(refs->values.size());
  }
  if (const auto* refs = _registry.try_get<TechRuleRefs<TechCutEnclosureRuleId>>(id.entity()); refs != nullptr) {
    count += static_cast<uint32_t>(refs->values.size());
  }
  if (const auto* ref = _registry.try_get<TechRuleRef<TechCutArraySpacingRuleId>>(id.entity()); ref != nullptr && ref->rule) {
    ++count;
  }
  if (const auto* refs = _registry.try_get<TechRuleRefs<TechCutOrthogonalSpacingTableRuleId>>(id.entity()); refs != nullptr) {
    count += static_cast<uint32_t>(refs->values.size());
  }
  if (const auto* refs = _registry.try_get<TechRuleRefs<TechCutLef58CutClassRuleId>>(id.entity()); refs != nullptr) {
    count += static_cast<uint32_t>(refs->values.size());
  }
  if (const auto* refs = _registry.try_get<TechRuleRefs<TechCutLef58EnclosureRuleId>>(id.entity()); refs != nullptr) {
    count += static_cast<uint32_t>(refs->values.size());
  }
  if (const auto* refs = _registry.try_get<TechRuleRefs<TechCutLef58EnclosureEdgeRuleId>>(id.entity()); refs != nullptr) {
    count += static_cast<uint32_t>(refs->values.size());
  }
  if (const auto* ref = _registry.try_get<TechRuleRef<TechCutLef58EolEnclosureRuleId>>(id.entity()); ref != nullptr && ref->rule) {
    ++count;
  }
  if (const auto* ref = _registry.try_get<TechRuleRef<TechCutLef58EolSpacingRuleId>>(id.entity()); ref != nullptr && ref->rule) {
    ++count;
  }
  if (const auto* refs = _registry.try_get<TechRuleRefs<TechCutLef58SpacingTableRuleId>>(id.entity()); refs != nullptr) {
    count += static_cast<uint32_t>(refs->values.size());
  }
  if (const auto* refs = _registry.try_get<TechRuleRefs<TechCutCurrentDensityRuleId>>(id.entity()); refs != nullptr) {
    count += static_cast<uint32_t>(refs->values.size());
  }
  return count;
}

TechCutSpacingRuleId TechCutLayerStorage::addSpacingRule(TechCutLayerId owner, TechCutSpacingRule rule)
{
  validateSpacingRule(rule);
  return addRepeatedRule(owner, std::move(rule));
}

std::vector<TechCutSpacingRuleId> TechCutLayerStorage::spacingRules(TechCutLayerId owner) const
{
  return repeatedRules<TechCutSpacingRule>(owner);
}

TechCutEnclosureRuleId TechCutLayerStorage::addEnclosureRule(TechCutLayerId owner, TechCutEnclosureRule rule)
{
  return addRepeatedRule(owner, std::move(rule));
}

TechCutEnclosureRuleId TechCutLayerStorage::enclosureRule(TechCutLayerId owner, CutLayerSide side) const
{
  const auto rules = enclosureRules(owner);
  const auto match = std::find_if(rules.begin(), rules.end(), [&](const auto id) { return enclosureRule(id).side == side; });
  return match == rules.end() ? TechCutEnclosureRuleId{} : *match;
}

std::vector<TechCutEnclosureRuleId> TechCutLayerStorage::enclosureRules(TechCutLayerId owner) const
{
  return repeatedRules<TechCutEnclosureRule>(owner);
}

TechCutArraySpacingRuleId TechCutLayerStorage::setArraySpacingRule(TechCutLayerId owner, TechCutArraySpacingRule rule)
{
  ensureLayer(owner);
  validateArraySpacingRule(rule);

  const auto* ref = _registry.try_get<TechRuleRef<TechCutArraySpacingRuleId>>(owner.entity());
  if (ref != nullptr && ref->rule) {
    if (!hasArraySpacingRule(ref->rule)) {
      throw std::logic_error("corrupt CUT array-spacing rule reference");
    }
    _registry.replace<TechCutArraySpacingRule>(ref->rule.entity(), std::move(rule));
    return ref->rule;
  }

  const auto entity = createOwnedRule(owner);
  try {
    _registry.emplace<TechCutArraySpacingRule>(entity, std::move(rule));
    if (ref == nullptr) {
      _registry.emplace<TechRuleRef<TechCutArraySpacingRuleId>>(
          owner.entity(), TechRuleRef<TechCutArraySpacingRuleId>{.rule = TechCutArraySpacingRuleId{entity}});
    } else {
      _registry.get<TechRuleRef<TechCutArraySpacingRuleId>>(owner.entity()).rule = TechCutArraySpacingRuleId{entity};
    }
  } catch (...) {
    if (_registry.valid(entity)) {
      _registry.destroy(entity);
    }
    throw;
  }
  return TechCutArraySpacingRuleId{entity};
}

TechCutArraySpacingRuleId TechCutLayerStorage::arraySpacingRule(TechCutLayerId owner) const
{
  ensureLayer(owner);
  const auto* ref = _registry.try_get<TechRuleRef<TechCutArraySpacingRuleId>>(owner.entity());
  if (ref == nullptr) {
    return {};
  }
  if (ref->rule && !hasArraySpacingRule(ref->rule)) {
    throw std::logic_error("corrupt CUT array-spacing rule reference");
  }
  return ref->rule;
}

TechCutOrthogonalSpacingTableRuleId TechCutLayerStorage::addOrthogonalSpacingTableRule(TechCutLayerId owner,
                                                                                       TechCutOrthogonalSpacingTableRule rule)
{
  validateOrthogonalSpacingTableRule(rule);
  return addRepeatedRule(owner, std::move(rule));
}

std::vector<TechCutOrthogonalSpacingTableRuleId> TechCutLayerStorage::orthogonalSpacingTableRules(TechCutLayerId owner) const
{
  return repeatedRules<TechCutOrthogonalSpacingTableRule>(owner);
}

bool TechCutLayerStorage::hasSpacingRule(TechCutSpacingRuleId id) const
{
  return _registry.valid(id.entity()) && _registry.all_of<TechRuleOwner, TechCutSpacingRule>(id.entity());
}

TechCutSpacingRuleId TechCutLayerStorage::findSpacingRuleById(uint32_t id) const
{
  const auto entity = static_cast<TechEntity>(id);
  return _registry.valid(entity) && _registry.all_of<TechRuleOwner, TechCutSpacingRule>(entity) ? TechCutSpacingRuleId{entity}
                                                                                                : TechCutSpacingRuleId{};
}

TechCutSpacingRule& TechCutLayerStorage::spacingRule(TechCutSpacingRuleId id)
{
  if (!hasSpacingRule(id)) {
    throw std::out_of_range("invalid CUT spacing rule id");
  }
  return _registry.get<TechCutSpacingRule>(id.entity());
}

const TechCutSpacingRule& TechCutLayerStorage::spacingRule(TechCutSpacingRuleId id) const
{
  if (!hasSpacingRule(id)) {
    throw std::out_of_range("invalid CUT spacing rule id");
  }
  return _registry.get<TechCutSpacingRule>(id.entity());
}

TechCutLayerId TechCutLayerStorage::spacingRuleOwner(TechCutSpacingRuleId id) const
{
  if (!hasSpacingRule(id)) {
    throw std::out_of_range("invalid CUT spacing rule id");
  }
  return ownerOf(id.entity());
}

bool TechCutLayerStorage::destroySpacingRule(TechCutSpacingRuleId id)
{
  return destroyRepeatedRule(id);
}

bool TechCutLayerStorage::hasEnclosureRule(TechCutEnclosureRuleId id) const
{
  return _registry.valid(id.entity()) && _registry.all_of<TechRuleOwner, TechCutEnclosureRule>(id.entity());
}

TechCutEnclosureRuleId TechCutLayerStorage::findEnclosureRuleById(uint32_t id) const
{
  const auto entity = static_cast<TechEntity>(id);
  return _registry.valid(entity) && _registry.all_of<TechRuleOwner, TechCutEnclosureRule>(entity) ? TechCutEnclosureRuleId{entity}
                                                                                                  : TechCutEnclosureRuleId{};
}

const TechCutEnclosureRule& TechCutLayerStorage::enclosureRule(TechCutEnclosureRuleId id) const
{
  if (!hasEnclosureRule(id)) {
    throw std::out_of_range("invalid CUT enclosure rule id");
  }
  return _registry.get<TechCutEnclosureRule>(id.entity());
}

TechCutEnclosureRule& TechCutLayerStorage::enclosureRule(TechCutEnclosureRuleId id)
{
  return const_cast<TechCutEnclosureRule&>(std::as_const(*this).enclosureRule(id));
}

TechCutLayerId TechCutLayerStorage::enclosureRuleOwner(TechCutEnclosureRuleId id) const
{
  if (!hasEnclosureRule(id)) {
    throw std::out_of_range("invalid CUT enclosure rule id");
  }
  return ownerOf(id.entity());
}

bool TechCutLayerStorage::destroyEnclosureRule(TechCutEnclosureRuleId id)
{
  return destroyRepeatedRule(id);
}

bool TechCutLayerStorage::hasArraySpacingRule(TechCutArraySpacingRuleId id) const
{
  return _registry.valid(id.entity()) && _registry.all_of<TechRuleOwner, TechCutArraySpacingRule>(id.entity());
}

TechCutArraySpacingRuleId TechCutLayerStorage::findArraySpacingRuleById(uint32_t id) const
{
  const auto entity = static_cast<TechEntity>(id);
  return _registry.valid(entity) && _registry.all_of<TechRuleOwner, TechCutArraySpacingRule>(entity) ? TechCutArraySpacingRuleId{entity}
                                                                                                     : TechCutArraySpacingRuleId{};
}

const TechCutArraySpacingRule& TechCutLayerStorage::arraySpacingRule(TechCutArraySpacingRuleId id) const
{
  if (!hasArraySpacingRule(id)) {
    throw std::out_of_range("invalid CUT array-spacing rule id");
  }
  return _registry.get<TechCutArraySpacingRule>(id.entity());
}

TechCutLayerId TechCutLayerStorage::arraySpacingRuleOwner(TechCutArraySpacingRuleId id) const
{
  if (!hasArraySpacingRule(id)) {
    throw std::out_of_range("invalid CUT array-spacing rule id");
  }
  return ownerOf(id.entity());
}

bool TechCutLayerStorage::destroyArraySpacingRule(TechCutArraySpacingRuleId id)
{
  if (!hasArraySpacingRule(id)) {
    return false;
  }
  const auto owner = ownerOf(id.entity());
  auto* ref = _registry.try_get<TechRuleRef<TechCutArraySpacingRuleId>>(owner.entity());
  if (ref == nullptr || ref->rule != id) {
    throw std::logic_error("corrupt CUT array-spacing rule reference");
  }
  _registry.remove<TechRuleRef<TechCutArraySpacingRuleId>>(owner.entity());
  _registry.destroy(id.entity());
  return true;
}

bool TechCutLayerStorage::hasOrthogonalSpacingTableRule(TechCutOrthogonalSpacingTableRuleId id) const
{
  return _registry.valid(id.entity()) && _registry.all_of<TechRuleOwner, TechCutOrthogonalSpacingTableRule>(id.entity());
}

TechCutOrthogonalSpacingTableRuleId TechCutLayerStorage::findOrthogonalSpacingTableRuleById(uint32_t id) const
{
  const auto entity = static_cast<TechEntity>(id);
  return _registry.valid(entity) && _registry.all_of<TechRuleOwner, TechCutOrthogonalSpacingTableRule>(entity)
             ? TechCutOrthogonalSpacingTableRuleId{entity}
             : TechCutOrthogonalSpacingTableRuleId{};
}

TechCutOrthogonalSpacingTableRule& TechCutLayerStorage::orthogonalSpacingTableRule(TechCutOrthogonalSpacingTableRuleId id)
{
  if (!hasOrthogonalSpacingTableRule(id)) {
    throw std::out_of_range("invalid CUT orthogonal spacing-table rule id");
  }
  return _registry.get<TechCutOrthogonalSpacingTableRule>(id.entity());
}

const TechCutOrthogonalSpacingTableRule& TechCutLayerStorage::orthogonalSpacingTableRule(TechCutOrthogonalSpacingTableRuleId id) const
{
  if (!hasOrthogonalSpacingTableRule(id)) {
    throw std::out_of_range("invalid CUT orthogonal spacing-table rule id");
  }
  return _registry.get<TechCutOrthogonalSpacingTableRule>(id.entity());
}

TechCutLayerId TechCutLayerStorage::orthogonalSpacingTableRuleOwner(TechCutOrthogonalSpacingTableRuleId id) const
{
  if (!hasOrthogonalSpacingTableRule(id)) {
    throw std::out_of_range("invalid CUT orthogonal spacing-table rule id");
  }
  return ownerOf(id.entity());
}

bool TechCutLayerStorage::destroyOrthogonalSpacingTableRule(TechCutOrthogonalSpacingTableRuleId id)
{
  return destroyRepeatedRule(id);
}

void TechCutLayerStorage::ensureLayer(TechCutLayerId id) const
{
  if (!contains(id)) {
    throw std::out_of_range("invalid CUT layer id");
  }
}

void TechCutLayerStorage::ensureOwnedRule(TechEntity id) const
{
  if (!_registry.valid(id) || !_registry.all_of<TechRuleOwner>(id)) {
    throw std::out_of_range("invalid CUT rule entity");
  }
}

TechEntity TechCutLayerStorage::createOwnedRule(TechCutLayerId owner)
{
  ensureLayer(owner);
  const auto entity = _registry.create();
  try {
    _registry.emplace<TechRuleOwner>(entity, TechRuleOwner{.owner = owner.entity()});
  } catch (...) {
    if (_registry.valid(entity)) {
      _registry.destroy(entity);
    }
    throw;
  }
  return entity;
}

TechCutLayerId TechCutLayerStorage::ownerOf(TechEntity rule) const
{
  ensureOwnedRule(rule);
  const auto owner = TechCutLayerId{_registry.get<TechRuleOwner>(rule).owner};
  ensureLayer(owner);
  return owner;
}

}  // namespace eccdb
