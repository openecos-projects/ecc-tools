// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "library/LibraryStore.h"

#include <algorithm>
#include <stdexcept>
#include <string>

#include "library/cell_master/model/CellMasterComponents.h"
#include "library/cell_master/model/MasterObsComponents.h"
#include "library/master_port/model/MasterPortComponents.h"
#include "library/master_term/model/MasterTermComponents.h"

namespace eccdb {

LibraryStore::LibraryStore(const TechRegistry& tech_registry)
    : _sites(_registry),
      _cell_masters(_registry, tech_registry),
      _master_terms(_registry),
      _master_ports(_registry, tech_registry)
{
}

void LibraryStore::validateRestoredGeometry() const
{
  auto& objects = _registry.registry();
  const auto port_view = objects.view<const LibraryMasterPort>();
  for (const auto entity : port_view) {
    const auto& port = port_view.get<const LibraryMasterPort>(entity);
    const auto port_id = LibraryMasterPortId{entity};
    if (!port.term || !objects.valid(port.term.entity()) || !objects.all_of<LibraryMasterTerm>(port.term.entity())) {
      throw std::runtime_error("binary library master PORT has an invalid TERM owner");
    }
    const auto& term = objects.get<const LibraryMasterTerm>(port.term.entity());
    if (std::count(term.ports.begin(), term.ports.end(), port_id) != 1) {
      throw std::runtime_error("binary library master PORT has a missing or duplicate TERM relation");
    }
    try {
      _master_ports.validateMasterPort(port);
    } catch (const std::invalid_argument& error) {
      throw std::runtime_error(std::string("binary library PORT geometry is invalid: ") + error.what());
    }
  }

  const auto term_view = objects.view<const LibraryMasterTerm>();
  for (const auto entity : term_view) {
    const auto& term = term_view.get<const LibraryMasterTerm>(entity);
    for (const auto port_id : term.ports) {
      if (!port_id || !objects.valid(port_id.entity()) || !objects.all_of<LibraryMasterPort>(port_id.entity())
          || objects.get<const LibraryMasterPort>(port_id.entity()).term != LibraryMasterTermId{entity}) {
        throw std::runtime_error("binary library TERM has an invalid PORT relation");
      }
    }
  }

  const auto obs_view = objects.view<const LibraryMasterObs>();
  for (const auto entity : obs_view) {
    if (!objects.all_of<LibraryCellMaster>(entity)) {
      throw std::runtime_error("binary library OBS has an invalid MACRO owner");
    }
    const auto& obs = obs_view.get<const LibraryMasterObs>(entity);
    try {
      _cell_masters.validateObs(obs);
    } catch (const std::invalid_argument& error) {
      throw std::runtime_error(std::string("binary library OBS geometry is invalid: ") + error.what());
    }
  }
}

}  // namespace eccdb
