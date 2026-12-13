// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "design/guide/storage/DesignGuideStorage.h"

#include <stdexcept>
#include <string>
#include <utility>

#include "design/netlist/model/NetlistComponents.h"
#include "tech/TechRegistry.h"
#include "tech/layer/TechLayerTypes.h"
#include "tech/routing_layer/model/RoutingLayerComponents.h"

namespace eccdb {

void DesignGuideStorage::replaceGuideStage(DesignNetId net,
                                          std::optional<std::vector<DesignRouteGuide>> guides,
                                          std::vector<DesignTrackAssignmentShape> assignments)
{
  ensureNet(net);
  if (guides && !guides->empty()) validateGuides(*guides);
  if (!assignments.empty()) validateTrackAssignments(assignments);
  const bool had_guides = _registry.all_of<DesignNetRouteGuides>(net.entity());
  const bool had_assignments = _registry.all_of<DesignNetTrackAssignments>(net.entity());
  try {
    // Allocate both optional components before publishing either result.
    // Their vectors then move without further allocation.
    if (guides && !guides->empty()) static_cast<void>(_registry.get_or_emplace<DesignNetRouteGuides>(net.entity()));
    if (!assignments.empty()) static_cast<void>(_registry.get_or_emplace<DesignNetTrackAssignments>(net.entity()));
  } catch (...) {
    if (!had_guides) _registry.remove<DesignNetRouteGuides>(net.entity());
    if (!had_assignments) _registry.remove<DesignNetTrackAssignments>(net.entity());
    throw;
  }
  const auto install = [&]<typename Component, typename Value>(std::vector<Value>& values) {
    if (values.empty()) _registry.remove<Component>(net.entity());
    else _registry.get<Component>(net.entity()).values = std::move(values);
  };
  if (guides) install.template operator()<DesignNetRouteGuides>(*guides);
  install.template operator()<DesignNetTrackAssignments>(assignments);
  _design_registry.markGeometryChanged();
}

void DesignGuideStorage::replaceGuides(DesignNetId net, std::vector<DesignRouteGuide> values)
{
  ensureNet(net);
  if (values.empty()) {
    clearGuides(net);
    return;
  }
  validateGuides(values);

  _registry.emplace_or_replace<DesignNetRouteGuides>(net.entity(), DesignNetRouteGuides{std::move(values)});
  _design_registry.markGeometryChanged();
}

void DesignGuideStorage::clearGuides(DesignNetId net)
{
  ensureNet(net);
  if (_registry.remove<DesignNetRouteGuides>(net.entity()) != 0u) {
    _design_registry.markGeometryChanged();
  }
}

bool DesignGuideStorage::hasGuides(DesignNetId net) const
{
  ensureNet(net);
  return _registry.all_of<DesignNetRouteGuides>(net.entity());
}

std::span<const DesignRouteGuide> DesignGuideStorage::guides(DesignNetId net) const
{
  ensureNet(net);
  const auto* component = _registry.try_get<const DesignNetRouteGuides>(net.entity());
  return component == nullptr ? std::span<const DesignRouteGuide>{} : std::span<const DesignRouteGuide>{component->values};
}

void DesignGuideStorage::replaceTrackAssignments(DesignNetId net, std::vector<DesignTrackAssignmentShape> values)
{
  ensureNet(net);
  if (values.empty()) {
    clearTrackAssignments(net);
    return;
  }
  validateTrackAssignments(values);

  _registry.emplace_or_replace<DesignNetTrackAssignments>(net.entity(), DesignNetTrackAssignments{std::move(values)});
  _design_registry.markGeometryChanged();
}

void DesignGuideStorage::appendTrackAssignments(DesignNetId net, std::vector<DesignTrackAssignmentShape> values)
{
  ensureNet(net);
  if (values.empty()) {
    return;
  }
  validateTrackAssignments(values);

  if (auto* component = _registry.try_get<DesignNetTrackAssignments>(net.entity())) {
    auto& installed = component->values;
    if (values.size() > installed.max_size() - installed.size()) {
      throw std::length_error("net track-assignment capacity exceeded");
    }
    installed.reserve(installed.size() + values.size());
    installed.insert(installed.end(), values.begin(), values.end());
  } else {
    _registry.emplace<DesignNetTrackAssignments>(net.entity(), DesignNetTrackAssignments{std::move(values)});
  }
  _design_registry.markGeometryChanged();
}

void DesignGuideStorage::clearTrackAssignments(DesignNetId net)
{
  ensureNet(net);
  if (_registry.remove<DesignNetTrackAssignments>(net.entity()) != 0u) {
    _design_registry.markGeometryChanged();
  }
}

bool DesignGuideStorage::hasTrackAssignments(DesignNetId net) const
{
  ensureNet(net);
  return _registry.all_of<DesignNetTrackAssignments>(net.entity());
}

std::span<const DesignTrackAssignmentShape> DesignGuideStorage::trackAssignments(DesignNetId net) const
{
  ensureNet(net);
  const auto* component = _registry.try_get<const DesignNetTrackAssignments>(net.entity());
  return component == nullptr ? std::span<const DesignTrackAssignmentShape>{} : std::span<const DesignTrackAssignmentShape>{component->values};
}

void DesignGuideStorage::validateRestoredState() const
{
  const auto guide_view = _registry.view<const DesignNetRouteGuides>();
  for (const auto entity : guide_view) {
    try {
      const auto net = DesignNetId{entity};
      ensureNet(net);
      validateGuides(guide_view.get<const DesignNetRouteGuides>(entity).values);
    } catch (const std::exception& error) {
      throw std::runtime_error(std::string{"binary design has invalid net route guides: "} + error.what());
    }
  }

  const auto track_view = _registry.view<const DesignNetTrackAssignments>();
  for (const auto entity : track_view) {
    try {
      const auto net = DesignNetId{entity};
      ensureNet(net);
      validateTrackAssignments(track_view.get<const DesignNetTrackAssignments>(entity).values);
    } catch (const std::exception& error) {
      throw std::runtime_error(std::string{"binary design has invalid net track assignments: "} + error.what());
    }
  }
}

void DesignGuideStorage::validateGuides(std::span<const DesignRouteGuide> values) const
{
  constexpr uint32_t kKnownFlags = DesignRouteGuideFlag::kCongested | DesignRouteGuideFlag::kJumper
                                   | DesignRouteGuideFlag::kConnectedToTerm;
  if (values.empty()) {
    throw std::invalid_argument("net route guide component is empty");
  }
  for (const auto& value : values) {
    if (!value.box.hasArea() || (value.flags & ~kKnownFlags) != 0u) {
      throw std::invalid_argument("net route guide geometry or flags are invalid");
    }
    validateRoutingLayer(value.layer);
    if (value.via_layer) {
      validateRoutingLayer(value.via_layer);
    }
  }
}

void DesignGuideStorage::validateTrackAssignments(std::span<const DesignTrackAssignmentShape> values) const
{
  if (values.empty()) {
    throw std::invalid_argument("net track-assignment component is empty");
  }
  for (const auto& value : values) {
    if (!value.box.isValid()) {
      throw std::invalid_argument("net track-assignment geometry is invalid");
    }
    validateRoutingLayer(value.layer);
  }
}

void DesignGuideStorage::validateRoutingLayer(TechRoutingLayerId layer) const
{
  const auto& technology = _tech_registry.registry();
  if (!layer || !technology.valid(layer.entity()) || !technology.all_of<TechLayerInfo, TechRoutingLayer>(layer.entity())) {
    throw std::invalid_argument("net guide references an invalid routing layer");
  }
}

void DesignGuideStorage::ensureNet(DesignNetId net) const
{
  if (!net || !_registry.valid(net.entity()) || !_registry.all_of<DesignNet>(net.entity())) {
    throw std::out_of_range("invalid design net id");
  }
}

}  // namespace eccdb
