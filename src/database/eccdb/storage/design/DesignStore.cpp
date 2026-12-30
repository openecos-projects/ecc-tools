// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "design/DesignStore.h"

#include <stdexcept>

#include "design/netlist/model/NetlistComponents.h"
#include "design/routing/component/RoutingComponents.h"
#include "design/global/model/DesignGlobalComponents.h"

namespace eccdb {
namespace {

DesignRootId createRoot(DesignRegistry& registry)
{
  const auto entity = registry.registry().create();
  registry.registry().emplace<DesignRoot>(entity);
  return DesignRootId{entity};
}

}  // namespace

DesignStore::DesignStore(const TechRegistry& tech_registry, const LibraryRegistry& library_registry)
    : _tech_registry(tech_registry),
      _library_registry(library_registry),
      _root(createRoot(_registry)),
      _global(_registry, _root),
      _floorplan(_registry, _tech_registry, _library_registry, _root),
      _routing(_registry, _tech_registry),
      _netlist(_registry, _tech_registry, _library_registry, _routing),
      _instance_index(*this),
      _guides(_registry, _tech_registry),
      _pin_access(_registry, _tech_registry, _library_registry, _netlist, _root),
      _constraints(_registry, _tech_registry),
      _fills(_registry, _tech_registry)
{
  _registry.bindInstanceIndex(_instance_index);
}

void DesignRegistry::markInstanceChanged(DesignInstanceId id) noexcept
{
  ++_instances_epoch;
  if (_instance_index)
    _instance_index->markChanged(id);
}

void DesignStore::resetForBinaryLoad()
{
  const auto write = writeGuard();
  _registry.markInstanceChanged({});
  _registry.registry() = DesignRegistry::registry_type{};
  _netlist.rebuildInstanceTerms();
  _root = {};
  _global.rebindRoot(_root);
  _floorplan.rebindRoot(_root);
  _pin_access.rebindRoot(_root);
  _netlist.rebuildNameIndexes();
  _netlist.rebuildSpecialNetWildcards();
  _routing.rebuildWireIndex();
  _routing.markGeometryChanged();
}

void DesignStore::bindBinaryLoadedRoot()
{
  const auto write = writeGuard();
  _registry.markInstanceChanged({});
  auto view = _registry.registry().view<DesignRoot>();
  auto current = view.begin();
  if (current == view.end()) {
    throw std::runtime_error("binary design has no DesignRoot");
  }
  const auto root = *current;
  if (++current != view.end()) {
    throw std::runtime_error("binary design has multiple DesignRoot entities");
  }
  _root = DesignRootId{root};
  _global.rebindRoot(_root);
  _floorplan.rebindRoot(_root);
  _pin_access.rebindRoot(_root);
  _netlist.rebuildNameIndexes();
  _netlist.rebuildSpecialNetWildcards();
  _routing.rebuildWireIndex();
  _routing.markGeometryChanged();
  _netlist.rebuildInstanceTerms();
  _constraints.rebuildInstanceReferences();
  _fills.rebuildSourceOrder();
}

void DesignStore::validate() const
{
  const auto read = freezeReads();
  _global.validateRestoredDieArea();
  _floorplan.validateRestoredCoreArea();
  _netlist.validateRestoredInstances();
  _netlist.validateRestoredBlockPins();
  _routing.validateRestoredRoutingState();
  _guides.validateRestoredState();
  _netlist.validateRestoredInstanceTerms();
  _constraints.validateRestoredState();
  _fills.validateRestoredState();
  _pin_access.validateRestoredState();
}

}  // namespace eccdb
