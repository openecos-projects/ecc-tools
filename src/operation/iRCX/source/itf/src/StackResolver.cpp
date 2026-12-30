#include <algorithm>
#include <cmath>
#include <unordered_map>

#include "Builder.hpp"

namespace ircx::itf::detail {
namespace {

using Elevations = std::unordered_map<std::string, Elevation>;

std::optional<Elevation> lookup(const Elevations& layers, const std::string& name)
{
  if (upper(name) == "SUBSTRATE")
    return Elevation{0, 0, 0};
  auto it = layers.find(name);
  if (it == layers.end())
    return std::nullopt;
  return it->second;
}

Failure invalidReference(const Field& layer, std::string_view key, const std::string& name)
{
  const auto* field = find(layer, key);
  return fail(field ? *field : layer, "unresolved_reference", layer.name + " references unresolved " + std::string(key) + " layer " + name);
}

}  // namespace

Status resolveStack(Technology& model, const Document& document, bool strict)
{
  using Kind = LayerRef::Kind;
  NominalStack stack;
  Elevations dielectrics, conductors;
  std::unordered_map<std::string, const Field*> sources;
  for (const auto& field : document)
    if (!field.name.empty())
      sources.emplace(field.name, &field);

  // ITF declares films from the top down. A conductor occupies space in the
  // surrounding dielectric and never advances the planar deposition surface.
  double surface = 0;
  for (auto it = model.declaration_order.rbegin(); it != model.declaration_order.rend(); ++it) {
    const auto [kind, index] = *it;
    if (kind == Kind::kVia)
      continue;
    if (kind == Kind::kConductor) {
      const auto& layer = model.conductors[index];
      const double base = layer.explicit_height.value_or(surface);
      stack.conductors.push_back({index, base, base + layer.thickness});
      continue;
    }
    const auto& layer = model.dielectrics[index];
    double base = layer.explicit_height.value_or(surface);
    if (layer.mode == DepositionMode::kMeasuredFrom) {
      const auto ref = lookup(dielectrics, layer.measured_from);
      if (!ref)
        return invalidReference(*sources.at(layer.name), "MEASURED_FROM", layer.measured_from);
      base = ref->z1;
    }
    // TOP_OF_CHIP uses the exposed dielectric surface away from wires.
    // Sidewall, topwall, bottomwall and damage dimensions are local to a
    // feature. They must never be added to the nominal film thickness.
    const double top = base + layer.thickness;
    if (!std::isfinite(top))
      return fail(*sources.at(layer.name), "invalid_height", "dielectric elevation overflow");
    stack.dielectrics.push_back({index, base, top});
    // A local coating cannot provide a planar MEASURED_FROM reference.
    if (layer.mode != DepositionMode::kConformal) {
      dielectrics.emplace(layer.name, stack.dielectrics.back());
      surface = top;
    }
  }

  // All dielectric references are now available, including in abbreviated
  // files with an absolute or named base before the conductor declaration.
  for (auto& elevation : stack.conductors) {
    const auto& layer = model.conductors[elevation.index];
    if (!layer.measured_from.empty()) {
      const auto ref = lookup(dielectrics, layer.measured_from);
      if (!ref)
        return invalidReference(*sources.at(layer.name), "MEASURED_FROM", layer.measured_from);
      elevation.z0 = ref->z1;
      elevation.z1 = elevation.z0 + layer.thickness;
    }
    if (!std::isfinite(elevation.z1))
      return fail(*sources.at(layer.name), "invalid_height", "conductor elevation overflow");
    conductors.emplace(layer.name, elevation);
  }
  for (auto& elevation : stack.dielectrics) {
    const auto& layer = model.dielectrics[elevation.index];
    if (layer.associated_conductor.empty())
      continue;
    const auto it = conductors.find(layer.associated_conductor);
    if (it == conductors.end())
      return invalidReference(*sources.at(layer.name), "ASSOCIATED_CONDUCTOR", layer.associated_conductor);
    // An attached coating describes the local envelope around its host.
    elevation.z0 = it->second.z0 - layer.bw_t;
    elevation.z1 = it->second.z1 + layer.tw_t;
    if (!std::isfinite(elevation.z0) || !std::isfinite(elevation.z1))
      return fail(*sources.at(layer.name), "invalid_height", "coating elevation overflow");
  }

  for (std::size_t index = 0; index < model.vias.size(); ++index) {
    const auto& via = model.vias[index];
    auto from = lookup(conductors, via.from_layer);
    auto to = lookup(conductors, via.to_layer);
    if (!from || !to) {
      // A layout can supply external endpoints for abbreviated declarations.
      if (!strict)
        continue;
      return invalidReference(*sources.at(via.name), !from ? "FROM" : "TO", !from ? via.from_layer : via.to_layer);
    }
    const bool reverse = from->z0 > to->z0;
    if (reverse)
      std::swap(from, to);
    stack.vias.push_back({{index, from->z1, std::max(from->z1, to->z0)}, reverse ? via.to_layer : via.from_layer, reverse ? via.from_layer : via.to_layer});
  }
  std::ranges::stable_sort(stack.conductors, {}, &Elevation::z0);
  std::ranges::stable_sort(stack.vias, {}, &Elevation::z0);
  std::ranges::stable_sort(stack.dielectrics, {}, &Elevation::z0);
  stack.dielectric_deposition_order.resize(stack.dielectrics.size());
  for (std::size_t j = 0; j < stack.dielectrics.size(); ++j)
    stack.dielectric_deposition_order[stack.dielectrics.size() - 1 - stack.dielectrics[j].index] = j;
  if (!stack.dielectrics.empty() || !stack.conductors.empty())
    model.stack = std::move(stack);
  return {};
}

}  // namespace ircx::itf::detail
