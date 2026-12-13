// SPDX-License-Identifier: MulanPSL-2.0

#include "design/netlist/storage/DesignNetlistStorage.h"

#include <algorithm>
#include <stdexcept>

#include "library/LibraryRegistry.h"
#include "library/master_term/model/MasterTermComponents.h"

#include "common/ContainerUtils.h"

namespace eccdb {

void DesignNetlistStorage::addSpecialNetWildcard(DesignNetId net, std::string_view term_name)
{
  if (!isSpecialNet(net) || term_name.empty()) {
    throw std::invalid_argument("DEF wildcard requires a special net and a terminal name");
  }
  const auto symbol = _symbols.intern(term_name);
  if (_wildcard_order == UINT64_MAX) {
    throw std::length_error("DEF wildcard order capacity exceeded");
  }
  detail::reserveDenseMapInsert(_wildcards_by_name);
  auto& wildcard = _registry.get_or_emplace<DesignSpecialNetWildcard>(net.entity());
  if (std::any_of(wildcard.selectors.begin(), wildcard.selectors.end(),
                  [&](const auto& selector) { return selector.term_name == term_name; })) {
    return;
  }
  try {
    wildcard.selectors.push_back({std::string{term_name}, _wildcard_order});
    try {
      _wildcards_by_name[symbol].push_back({net, _wildcard_order});
    } catch (...) {
      if (const auto found = _wildcards_by_name.find(symbol); found != _wildcards_by_name.end() && found->second.empty()) {
        _wildcards_by_name.erase(found);
      }
      wildcard.selectors.pop_back();
      throw;
    }
  } catch (...) {
    if (wildcard.selectors.empty()) {
      _registry.remove<DesignSpecialNetWildcard>(net.entity());
    }
    throw;
  }
  ++_wildcard_order;
}

const DesignSpecialNetWildcard* DesignNetlistStorage::specialNetWildcard(DesignNetId net) const
{
  ensureNet(net);
  return _registry.try_get<const DesignSpecialNetWildcard>(net.entity());
}

void DesignNetlistStorage::clearSpecialNetWildcards(DesignNetId net)
{
  if (const auto* wildcard = specialNetWildcard(net)) {
    for (const auto& selector : wildcard->selectors) {
      const auto found = _wildcards_by_name.find(_symbols.find(selector.term_name));
      std::erase_if(found->second, [net](const auto& owner) { return owner.net == net; });
      if (found->second.empty()) {
        _wildcards_by_name.erase(found);
      }
    }
    _registry.remove<DesignSpecialNetWildcard>(net.entity());
  }
}

DesignNetId DesignNetlistStorage::specialNetForInstanceTerm(DesignInstanceTermId id) const
{
  const auto& pin = instanceTerm(id);
  if (pin.special_net || _wildcards_by_name.empty()) {
    return pin.special_net;
  }
  const auto& library = _library_registry.registry();
  if (!library.valid(pin.master_term.entity())) {
    return {};
  }
  const auto* term = library.try_get<const LibraryMasterTerm>(pin.master_term.entity());
  if (term == nullptr) {
    return {};
  }
  const auto found = _wildcards_by_name.find(_symbols.find(term->name));
  return found == _wildcards_by_name.end() || found->second.empty() ? DesignNetId{} : found->second.back().net;
}

void DesignNetlistStorage::forEachConnectedInstanceTerm(DesignNetId net, const std::function<void(DesignInstanceTermId)>& visitor) const
{
  for (const auto pin : instanceTerms(net)) {
    visitor(pin);
  }
  if (const auto* wildcard = specialNetWildcard(net)) {
    for (const auto [entity, instance] : _registry.view<const DesignInstance>().each()) {
      for (const auto& selector : wildcard->selectors) {
        const auto pin = findInstanceTerm(DesignInstanceId{entity}, selector.term_name);
        if (pin && !uncheckedInstanceTerm(pin).special_net && specialNetForInstanceTerm(pin) == net) {
          visitor(pin);
        }
      }
    }
  }
}

std::vector<DesignInstanceTermId> DesignNetlistStorage::resolvedInstanceTerms(DesignNetId net) const
{
  std::vector<DesignInstanceTermId> pins;
  pins.reserve(instanceTerms(net).size());
  forEachConnectedInstanceTerm(net, [&](auto pin) { pins.push_back(pin); });
  return pins;
}

void DesignNetlistStorage::rebuildSpecialNetWildcards()
{
  decltype(_wildcards_by_name) names;
  uint64_t next_order = 0;
  for (const auto [entity, wildcard] : _registry.view<const DesignSpecialNetWildcard>().each()) {
    const DesignNetId net{entity};
    if (!isSpecialNet(net) || wildcard.selectors.empty()) {
      throw std::logic_error("restored DEF wildcard has an invalid owner or no selectors");
    }
    for (const auto& selector : wildcard.selectors) {
      if (selector.term_name.empty() || selector.order == UINT64_MAX) {
        throw std::logic_error("restored DEF wildcard has an invalid selector");
      }
      names[_symbols.intern(selector.term_name)].push_back({net, selector.order});
      next_order = std::max(next_order, selector.order + 1);
    }
  }
  for (auto [symbol, owners] : names) {
    std::sort(owners.begin(), owners.end(), [](const auto& lhs, const auto& rhs) { return lhs.order < rhs.order; });
  }
  _wildcards_by_name.swap(names);
  _wildcard_order = next_order;
}

}  // namespace eccdb
