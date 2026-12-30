#include <algorithm>
#include <cmath>
#include <map>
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

struct FilmConstraints
{
  bool has_side_table = false;
  bool has_er_table = false;
  std::optional<unsigned> mask_count;
  std::optional<bool> si_spacing;
  std::map<MaskPair, const Table1D*> axes;
};

Status checkFilm(const Dielectric& film, const Field& source, const Conductor& wire, const Field& conductor, FilmConstraints& constraints)
{
  if (wire.bottom_dielectric_thickness && find(source, "BW_T"))
    return fail(source, "conflicting_geometry", "BW_T conflicts with the conductor bottom dielectric");
  if (film.sidewall_thickness || film.side_damage_thickness) {
    if (constraints.has_side_table)
      return fail(source, "conflicting_geometry", "only one variable sidewall or side damage model is allowed per conductor");
    constraints.has_side_table = true;
    const auto& table = film.sidewall_thickness ? *film.sidewall_thickness : *film.side_damage_thickness;
    if ((wire.wmin > 0 && table.rows.front() != wire.wmin) || (wire.smin > 0 && table.columns.front() != wire.smin))
      return fail(source, "invalid_table", "first side thickness width and spacing must match WMIN and SMIN of " + wire.name);
  }
  constraints.has_er_table |= !film.er_by_si_spacing.entries.empty();
  if (constraints.has_er_table && (constraints.mask_count || film.lateral_cap_scaling))
    return fail(source, "conflicting_geometry", "ER_VS_SI_SPACING conflicts with lateral scaling on " + wire.name);
  if (wire.dielectric_fill_emulation && (constraints.has_er_table || film.lateral_cap_scaling))
    return fail(source, "conflicting_geometry", "dielectric fill emulation conflicts with local permittivity or scaling on " + wire.name);
  if (!film.lateral_cap_scaling)
    return {};
  const auto& scaling = *film.lateral_cap_scaling;
  if (find(conductor, "DROP_FACTOR"))
    return fail(source, "conflicting_geometry", "lateral scaling excludes DROP_FACTOR on " + wire.name);
  if (constraints.mask_count && (*constraints.mask_count != scaling.count || constraints.si_spacing != film.use_si_spacing))
    return fail(source, "invalid_table", "inconsistent lateral scaling masks or spacing basis on " + wire.name);
  constraints.mask_count = scaling.count;
  constraints.si_spacing = film.use_si_spacing;
  for (const auto& etch : wire.etch_tables)
    if (etch.masks.count && etch.masks.count != scaling.count)
      return fail(source, "invalid_table", "etch and lateral scaling mask counts differ on " + wire.name);
  for (const auto& group : scaling.groups) {
    if (wire.smin > 0 && group.data.entries.back().key >= 5 * wire.smin)
      return fail(source, "invalid_table", "lateral scaling spacings must be less than five times SMIN");
    auto matches = [&](MaskPair selection) {
      const auto* first = constraints.axes.emplace(selection, &group.data).first->second;
      return std::ranges::equal(first->entries, group.data.entries, {}, &Table1D::Entry::key, &Table1D::Entry::key);
    };
    if (group.pairs.empty() ? !matches({}) : !std::ranges::all_of(group.pairs, matches))
      return fail(source, "invalid_table", "lateral scaling spacing axes differ on " + wire.name);
  }
  return {};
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
  const Conductor* below = nullptr;
  const Dielectric* last_film = nullptr;
  for (auto it = model.declaration_order.rbegin(); it != model.declaration_order.rend(); ++it) {
    const auto [kind, index] = *it;
    if (kind == Kind::kVia)
      continue;
    if (kind == Kind::kTsv) {
      const auto& tsv = model.tsvs[index];
      stack.evaluation_issues.insert(stack.evaluation_issues.end(), tsv.evaluation_issues.begin(), tsv.evaluation_issues.end());
      // Frontside and backside depositions start at independent surfaces.
      surface = 0;
      below = nullptr;
      last_film = nullptr;
      continue;
    }
    if (kind == Kind::kConductor) {
      const auto& layer = model.conductors[index];
      if (layer.ild_variation && (!last_film || last_film->name != layer.ild_variation->dielectric || last_film->is_conformal))
        return fail(*sources.at(layer.name), "unresolved_reference", "ILD variation requires the dielectric directly below " + layer.name);
      last_film = nullptr;
      below = &layer;
      double base = layer.explicit_height.value_or(surface);
      if (layer.bottom_dielectric_thickness)
        base += *layer.bottom_dielectric_thickness;
      stack.conductors.push_back({index, base, base + layer.thickness});
      continue;
    }
    auto& layer = model.dielectrics[index];
    last_film = &layer;
    if (layer.associated_conductor.empty() && layer.is_conformal
        && (layer.measured_from_conductor || layer.sidewall_thickness || layer.side_damage_thickness)) {
      if (!below)
        return fail(*sources.at(layer.name), "unresolved_reference", "conformal geometry requires a conductor below " + layer.name);
      layer.associated_conductor = below->name;
    }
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
      if (layer.bottom_dielectric_thickness)
        elevation.z0 += *layer.bottom_dielectric_thickness;
      elevation.z1 = elevation.z0 + layer.thickness;
    }
    if (!std::isfinite(elevation.z1))
      return fail(*sources.at(layer.name), "invalid_height", "conductor elevation overflow");
    conductors.emplace(layer.name, elevation);
  }
  for (const auto& wire : model.conductors)
    if (!wire.linked_to.empty() && (wire.linked_to == wire.name || !conductors.contains(wire.linked_to)))
      return invalidReference(*sources.at(wire.name), "LINKED_TO", wire.linked_to);
  for (const auto& tsv : model.tsvs) {
    const auto& source = *sources.at(tsv.name);
    if (!conductors.contains(tsv.from_layer))
      return invalidReference(source, "FROM", tsv.from_layer);
    if (!conductors.contains(tsv.to_layer))
      return invalidReference(source, "TO", tsv.to_layer);
    if ((sources.at(tsv.from_layer)->position.offset < source.position.offset) == (sources.at(tsv.to_layer)->position.offset < source.position.offset))
      return fail(source, "invalid_layer", "TSV must appear between its frontside and backside conductors");
  }

  std::vector<FilmConstraints> constraints(model.conductors.size());
  std::vector<double> bottom_depth(model.conductors.size());
  // Visit coatings in declaration order so the first bottom film touches the metal.
  for (auto iter = stack.dielectrics.rbegin(); iter != stack.dielectrics.rend(); ++iter) {
    auto& elevation = *iter;
    const auto& layer = model.dielectrics[elevation.index];
    const auto& source = *sources.at(layer.name);
    const auto check = [&](std::size_t index) {
      const auto& wire = model.conductors[index];
      return checkFilm(layer, source, wire, *sources.at(wire.name), constraints[index]);
    };
    if (layer.associated_conductor.empty()) {
      if (!layer.side_damage_thickness && !layer.lateral_cap_scaling && layer.er_by_si_spacing.entries.empty())
        continue;
      bool matched = false;
      for (const auto& span : stack.conductors) {
        if (span.z0 >= elevation.z1 || span.z1 <= elevation.z0)
          continue;
        if (auto status = check(span.index); !status)
          return status;
        matched = true;
      }
      if (!matched && strict && (layer.side_damage_thickness || layer.lateral_cap_scaling))
        return fail(source, "unresolved_reference", "dielectric spacing model requires a covertical conductor");
      continue;
    }
    const auto it = conductors.find(layer.associated_conductor);
    if (it == conductors.end())
      return invalidReference(*sources.at(layer.name), "ASSOCIATED_CONDUCTOR", layer.associated_conductor);
    const auto& host = it->second;
    if (strict && sources.at(layer.associated_conductor)->position.offset < source.position.offset)
      return fail(source, "invalid_layer", "associated conductor must be below the coating");
    if (auto status = check(host.index); !status)
      return status;
    // A measured coating starts at the metal top. Other coatings span the local envelope.
    auto& depth = bottom_depth[host.index];
    if (layer.measured_from_conductor)
      elevation.z0 = host.z1;
    else if (layer.bw_t > 0) {
      depth += layer.bw_t;
      elevation.z0 = host.z0 - depth;
    } else
      elevation.z0 = host.z0 - model.conductors[host.index].bottom_dielectric_thickness.value_or(0);
    elevation.z1 = host.z1 + layer.tw_t;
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
