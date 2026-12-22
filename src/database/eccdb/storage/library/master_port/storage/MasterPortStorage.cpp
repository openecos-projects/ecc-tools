// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "library/master_port/storage/MasterPortStorage.h"

#include <algorithm>
#include <stdexcept>
#include <utility>

#include "library/LibraryGeometry.h"
#include "library/master_term/model/MasterTermComponents.h"
#include "tech/TechRegistry.h"
#include "tech/via_master/model/ViaMasterComponents.h"

namespace eccdb {

LibraryMasterPortId LibraryMasterPortStorage::createMasterPort(LibraryMasterTermId owner, LibraryMasterPort port)
{
  ensureMasterTerm(owner);
  validateMasterPort(port);
  auto& ports = _registry.get<LibraryMasterTerm>(owner.entity()).ports;
  const auto entity = _registry.create();
  const LibraryMasterPortId id{entity};
  try {
    port.term = owner;
    _registry.emplace<LibraryMasterPort>(entity, std::move(port));
    ports.push_back(id);
    return id;
  } catch (...) {
    if (_registry.valid(entity)) {
      _registry.destroy(entity);
    }
    throw;
  }
}

bool LibraryMasterPortStorage::contains(LibraryMasterPortId id) const
{
  return _registry.valid(id.entity()) && _registry.all_of<LibraryMasterPort>(id.entity());
}

LibraryMasterPortId LibraryMasterPortStorage::findMasterPortById(uint32_t id) const
{
  const auto entity = static_cast<LibraryEntity>(id);
  return _registry.valid(entity) && _registry.all_of<LibraryMasterPort>(entity) ? LibraryMasterPortId{entity} : LibraryMasterPortId{};
}

std::vector<LibraryMasterPortId> LibraryMasterPortStorage::masterPorts() const
{
  std::vector<LibraryMasterPortId> result;
  const auto view = _registry.view<const LibraryMasterPort>();
  for (const auto entity : view) {
    result.emplace_back(entity);
  }
  return result;
}

std::vector<LibraryMasterPortId> LibraryMasterPortStorage::masterPorts(LibraryMasterTermId owner) const
{
  ensureMasterTerm(owner);
  const auto& ports = _registry.get<const LibraryMasterTerm>(owner.entity()).ports;
  std::vector<LibraryMasterPortId> result;
  result.reserve(ports.size());
  for (const auto id : ports) {
    if (!contains(id) || _registry.get<const LibraryMasterPort>(id.entity()).term != owner) {
      throw std::logic_error("corrupt library master-port relation");
    }
    result.push_back(id);
  }
  return result;
}

std::size_t LibraryMasterPortStorage::masterPortCount() const
{
  std::size_t count = 0;
  for (const auto entity : _registry.view<const LibraryMasterPort>()) {
    static_cast<void>(entity);
    ++count;
  }
  return count;
}

const LibraryMasterPort& LibraryMasterPortStorage::masterPort(LibraryMasterPortId id) const
{
  ensureMasterPort(id);
  return _registry.get<const LibraryMasterPort>(id.entity());
}

LibraryMasterTermId LibraryMasterPortStorage::owner(LibraryMasterPortId id) const
{
  return masterPort(id).term;
}

std::optional<Rect> LibraryMasterPortStorage::boundingBox(LibraryMasterPortId id) const
{
  const auto& port = masterPort(id);
  std::optional<Rect> result;
  const auto appendBounds = [&result](Rect bounds) {
    result = result.has_value() ? result->united(bounds) : bounds;
  };
  for (const auto& clause : port.layer_clauses) {
    for (const auto rect : clause.geometry.rects) {
      appendBounds(rect);
    }
    for (const auto& polygon : clause.geometry.polygons) {
      appendBounds(polygon.bounds());
    }
  }

  const auto& tech_registry = _tech_registry.registry();
  for (const auto& placement : port.vias) {
    const auto& via = tech_registry.get<const TechViaGeometry>(placement.via.entity());
    const auto bounds = via.bounding_box.offset(placement.origin.x, placement.origin.y);
    appendBounds(bounds);
  }
  return result;
}

void LibraryMasterPortStorage::updateMasterPort(LibraryMasterPortId id, LibraryMasterPort port)
{
  ensureMasterPort(id);
  validateMasterPort(port);
  port.term = _registry.get<const LibraryMasterPort>(id.entity()).term;
  _registry.replace<LibraryMasterPort>(id.entity(), std::move(port));
}

bool LibraryMasterPortStorage::destroyMasterPort(LibraryMasterPortId id)
{
  if (!contains(id)) {
    return false;
  }

  const auto term = owner(id);
  if (_registry.valid(term.entity()) && _registry.all_of<LibraryMasterTerm>(term.entity())) {
    auto& ports = _registry.get<LibraryMasterTerm>(term.entity()).ports;
    const auto first = std::remove(ports.begin(), ports.end(), id);
    ports.erase(first, ports.end());
  }

  _registry.destroy(id.entity());
  return true;
}

void LibraryMasterPortStorage::ensureMasterTerm(LibraryMasterTermId id) const
{
  if (!_registry.valid(id.entity()) || !_registry.all_of<LibraryMasterTerm>(id.entity())) {
    throw std::out_of_range("invalid library master term id");
  }
}

void LibraryMasterPortStorage::ensureMasterPort(LibraryMasterPortId id) const
{
  if (!contains(id)) {
    throw std::out_of_range("invalid library master port id");
  }
}

void LibraryMasterPortStorage::validateMasterPort(const LibraryMasterPort& port) const
{
  for (const auto& clause : port.layer_clauses) {
    validateLibraryLayerGeometry(_tech_registry, clause.layer, clause.geometry);
  }
  validateLibraryViaPlacements(_tech_registry, port.vias);
}

}  // namespace eccdb
