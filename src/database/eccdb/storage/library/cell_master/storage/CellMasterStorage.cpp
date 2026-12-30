// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "library/cell_master/storage/CellMasterStorage.h"

#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

#include "library/LibraryGeometry.h"
#include "library/master_port/model/MasterPortComponents.h"
#include "library/master_term/model/MasterTermComponents.h"
#include "library/site/model/SiteComponents.h"
#include "tech/TechRegistry.h"

namespace eccdb {

LibraryCellMasterId LibraryCellMasterStorage::createCellMaster(LibraryCellMaster master)
{
  validateCellMaster(master);
  return createCellMasterTrusted(std::move(master));
}

LibraryCellMasterId LibraryCellMasterStorage::createCellMasterTrusted(LibraryCellMaster master)
{
  master.terms.clear();
  const auto entity = _registry.create();
  try {
    _registry.emplace<LibraryCellMaster>(entity, std::move(master));
    return LibraryCellMasterId{entity};
  } catch (...) {
    if (_registry.valid(entity)) {
      _registry.destroy(entity);
    }
    throw;
  }
}

bool LibraryCellMasterStorage::contains(LibraryCellMasterId id) const
{
  return _registry.valid(id.entity()) && _registry.all_of<LibraryCellMaster>(id.entity());
}

LibraryCellMasterId LibraryCellMasterStorage::findCellMasterById(uint32_t id) const
{
  const auto entity = static_cast<LibraryEntity>(id);
  return _registry.valid(entity) && _registry.all_of<LibraryCellMaster>(entity) ? LibraryCellMasterId{entity} : LibraryCellMasterId{};
}

LibraryCellMasterId LibraryCellMasterStorage::findCellMaster(std::string_view name) const
{
  const auto view = _registry.view<const LibraryCellMaster>();
  for (const auto entity : view) {
    if (view.get<const LibraryCellMaster>(entity).name == name) {
      return LibraryCellMasterId{entity};
    }
  }
  return {};
}

std::vector<LibraryCellMasterId> LibraryCellMasterStorage::cellMasters() const
{
  std::vector<LibraryCellMasterId> result;
  const auto view = _registry.view<const LibraryCellMaster>();
  for (const auto entity : view) {
    result.emplace_back(entity);
  }
  return result;
}

std::size_t LibraryCellMasterStorage::cellMasterCount() const
{
  std::size_t count = 0;
  const auto view = _registry.view<const LibraryCellMaster>();
  for (const auto entity : view) {
    static_cast<void>(entity);
    ++count;
  }
  return count;
}

const LibraryCellMaster& LibraryCellMasterStorage::cellMaster(LibraryCellMasterId id) const
{
  ensureCellMaster(id);
  return _registry.get<const LibraryCellMaster>(id.entity());
}

void LibraryCellMasterStorage::updateCellMaster(LibraryCellMasterId id, LibraryCellMaster master)
{
  ensureCellMaster(id);
  validateCellMaster(master, id);
  updateCellMasterTrusted(id, std::move(master));
}

void LibraryCellMasterStorage::updateCellMasterTrusted(LibraryCellMasterId id, LibraryCellMaster master)
{
  ensureCellMaster(id);
  master.terms = _registry.get<const LibraryCellMaster>(id.entity()).terms;
  _registry.replace<LibraryCellMaster>(id.entity(), std::move(master));
}

bool LibraryCellMasterStorage::destroyCellMaster(LibraryCellMasterId id)
{
  if (!contains(id)) {
    return false;
  }

  const auto term_ids = _registry.get<const LibraryCellMaster>(id.entity()).terms;
  for (const auto term_id : term_ids) {
    if (!_registry.valid(term_id.entity()) || !_registry.all_of<LibraryMasterTerm>(term_id.entity())) {
      continue;
    }

    const auto& term = _registry.get<const LibraryMasterTerm>(term_id.entity());
    if (term.master != id) {
      continue;
    }
    for (const auto port_id : term.ports) {
      if (_registry.valid(port_id.entity()) && _registry.all_of<LibraryMasterPort>(port_id.entity())
          && _registry.get<const LibraryMasterPort>(port_id.entity()).term == term_id) {
        _registry.destroy(port_id.entity());
      }
    }
    _registry.destroy(term_id.entity());
  }

  _registry.destroy(id.entity());
  return true;
}

bool LibraryCellMasterStorage::hasObs(LibraryCellMasterId owner) const
{
  ensureCellMaster(owner);
  return _registry.all_of<LibraryMasterObs>(owner.entity());
}

const LibraryMasterObs& LibraryCellMasterStorage::obs(LibraryCellMasterId owner) const
{
  ensureCellMaster(owner);
  const auto* value = _registry.try_get<const LibraryMasterObs>(owner.entity());
  if (value == nullptr) {
    throw std::out_of_range("library cell master has no OBS component");
  }
  return *value;
}

void LibraryCellMasterStorage::setObs(LibraryCellMasterId owner, LibraryMasterObs obs)
{
  ensureCellMaster(owner);
  validateObs(obs);
  _registry.emplace_or_replace<LibraryMasterObs>(owner.entity(), std::move(obs));
}

void LibraryCellMasterStorage::appendObs(LibraryCellMasterId owner, LibraryMasterObs obs)
{
  ensureCellMaster(owner);
  validateObs(obs);
  auto* existing = _registry.try_get<LibraryMasterObs>(owner.entity());
  if (existing == nullptr) {
    _registry.emplace<LibraryMasterObs>(owner.entity(), std::move(obs));
    return;
  }
  // Finish every potentially allocating step before publishing either list.
  // Clause and placement moves are non-throwing, so a failed reserve leaves
  // all existing values and their source order unchanged.
  static_assert(std::is_nothrow_move_constructible_v<LibraryObsLayerClause>);
  static_assert(std::is_nothrow_move_constructible_v<LibraryViaPlacement>);
  existing->layer_clauses.reserve(existing->layer_clauses.size() + obs.layer_clauses.size());
  existing->vias.reserve(existing->vias.size() + obs.vias.size());
  for (auto& clause : obs.layer_clauses) {
    existing->layer_clauses.push_back(std::move(clause));
  }
  for (auto& via : obs.vias) {
    existing->vias.push_back(std::move(via));
  }
}

void LibraryCellMasterStorage::validateObs(const LibraryMasterObs& obs) const
{
  if (obs.layer_clauses.empty() && obs.vias.empty()) {
    throw std::invalid_argument("library cell master OBS must contain geometry");
  }
  for (const auto& clause : obs.layer_clauses) {
    constexpr uint32_t kKnownFlags = LibraryObsLayerFlag::kExceptPgNet | LibraryObsLayerFlag::kHasSpacing
                                    | LibraryObsLayerFlag::kHasDesignRuleWidth | LibraryObsLayerFlag::kHasPathWidth;
    if ((clause.flags & ~kKnownFlags) != 0u) {
      throw std::invalid_argument("library OBS layer clause has unknown flags");
    }
    const bool has_spacing = (clause.flags & LibraryObsLayerFlag::kHasSpacing) != 0u;
    const bool has_design_rule_width = (clause.flags & LibraryObsLayerFlag::kHasDesignRuleWidth) != 0u;
    const bool has_path_width = (clause.flags & LibraryObsLayerFlag::kHasPathWidth) != 0u;
    if (has_spacing && has_design_rule_width) {
      throw std::invalid_argument("library OBS layer clause cannot combine SPACING and DESIGNRULEWIDTH");
    }
    if ((has_spacing && clause.spacing <= 0) || (!has_spacing && clause.spacing != 0)) {
      throw std::invalid_argument("library OBS layer clause has inconsistent SPACING payload");
    }
    if ((has_design_rule_width && clause.design_rule_width <= 0) || (!has_design_rule_width && clause.design_rule_width != 0)) {
      throw std::invalid_argument("library OBS layer clause has inconsistent DESIGNRULEWIDTH payload");
    }
    if ((has_path_width && clause.path_width <= 0) || (!has_path_width && clause.path_width != 0)) {
      throw std::invalid_argument("library OBS layer clause has inconsistent WIDTH payload");
    }
    validateLibraryLayerGeometry(_tech_registry, clause.layer, clause.geometry);
  }
  validateLibraryViaPlacements(_tech_registry, obs.vias);
}

void LibraryCellMasterStorage::clearObs(LibraryCellMasterId owner)
{
  ensureCellMaster(owner);
  _registry.remove<LibraryMasterObs>(owner.entity());
}

void LibraryCellMasterStorage::ensureCellMaster(LibraryCellMasterId id) const
{
  if (!contains(id)) {
    throw std::out_of_range("invalid library cell master id");
  }
}

void LibraryCellMasterStorage::validateCellMaster(const LibraryCellMaster& master, LibraryCellMasterId ignored) const
{
  if (master.name.empty()) {
    throw std::invalid_argument("library cell master name is required");
  }

  const auto existing = findCellMaster(master.name);
  if (existing && existing != ignored) {
    throw std::invalid_argument("duplicate library cell master name: " + master.name);
  }

  if (master.site.has_value() && (!_registry.valid(master.site->entity()) || !_registry.all_of<LibrarySite>(master.site->entity()))) {
    throw std::invalid_argument("library cell master references an invalid site");
  }
}

}  // namespace eccdb
