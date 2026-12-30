#include <algorithm>
#include <cmath>
#include <limits>
#include <set>

#include "Builder.hpp"

namespace ircx::itf::detail {

namespace {
Status numericValues(const Field& field, bool allow_modifiers = false)
{
  if (field.values.empty() || field.reference || !field.children.empty() || !field.name.empty())
    return fail(field, "invalid_table", "expected a nonempty numeric list");
  if (!allow_modifiers && !field.modifiers.empty())
    return fail(field, "invalid_option", "numeric list does not accept modifiers");
  for (const auto& quantity : field.values) {
    auto value = finiteValue(quantity, field);
    if (!value)
      return value.error;
  }
  return {};
}

Status increasingWidths(const Field& field)
{
  auto valid = numericValues(field);
  if (!valid)
    return valid;
  double previous = 0;
  for (const auto& quantity : field.values) {
    if (quantity.value <= previous)
      return fail(field, "invalid_table", "widths must be positive and strictly increasing");
    previous = quantity.value;
  }
  return {};
}

Status polynomial(const Field& field)
{
  auto unique = uniqueFields(field, {"POLYNOMIAL_COEFFICIENTS"});
  if (!unique)
    return unique;
  if (!field.values.empty() || field.reference || !field.modifiers.empty())
    return fail(field, "invalid_table", "polynomial requires property blocks");
  const Field* density = nullptr;
  const Field* width = nullptr;
  const Field* ranges = nullptr;
  std::size_t coefficient_count = 0;
  for (const auto& child : field.children) {
    if (isOneOf(child.key, {"DENSITY_POLYNOMIAL_ORDERS", "SI_DENSITY_POLYNOMIAL_ORDERS", "WIDTH_POLYNOMIAL_ORDERS", "SI_WIDTH_POLYNOMIAL_ORDERS"})) {
      const bool density_orders = isOneOf(child.key, {"DENSITY_POLYNOMIAL_ORDERS", "SI_DENSITY_POLYNOMIAL_ORDERS"});
      auto*& orders = density_orders ? density : width;
      if (orders)
        return fail(child, "duplicate_field", "polynomial orders already specified");
      orders = &child;
      auto valid = numericValues(child);
      if (!valid)
        return valid;
      std::set<double> seen;
      for (const auto& quantity : child.values)
        if (std::floor(quantity.value) != quantity.value || !seen.insert(quantity.value).second)
          return fail(child, "invalid_table", "polynomial orders must be distinct integers");
    } else if (child.key == "WIDTH_RANGES") {
      ranges = &child;
      auto valid = increasingWidths(child);
      if (!valid)
        return valid;
    } else if (child.key == "POLYNOMIAL_COEFFICIENTS") {
      ++coefficient_count;
      auto valid = numericValues(child);
      if (!valid)
        return valid;
    } else if (child.key == "DENSITY_BOUNDS_VS_WIDTH") {
      auto valid = numericRows(child, 3);
      if (!valid)
        return valid;
      double previous = 0;
      for (std::size_t i = 0; i < child.values.size(); i += 3) {
        const double bound_width = child.values[i].value;
        if (bound_width <= previous || child.values[i + 1].value > child.values[i + 2].value)
          return fail(child, "invalid_table", "density bounds require increasing widths and ordered bounds");
        previous = bound_width;
      }
    } else if (child.key == "THICKNESS_BOUNDS") {
      auto valid = numericValues(child);
      if (!valid)
        return valid;
      if (child.values.size() != 2 || child.values[0].value >= child.values[1].value)
        return fail(child, "invalid_table", "thickness bounds require one minimum and one larger maximum");
    } else {
      return fail(child, "unknown_field", "unsupported polynomial field " + child.key);
    }
  }
  if (!density || !width)
    return fail(field, "invalid_table", "polynomial requires density and width orders");
  if (coefficient_count != (ranges ? ranges->values.size() + 1 : 1))
    return fail(field, "invalid_table", "expected one coefficient table per width interval");
  for (const auto& child : field.children)
    if (child.key == "POLYNOMIAL_COEFFICIENTS" && child.values.size() != density->values.size() * width->values.size())
      return fail(child, "invalid_table", "coefficient count does not match polynomial orders");
  return {};
}

}  // namespace

Result<ThicknessPolynomial> buildThicknessPolynomial(const Field& field)
{
  const auto valid = polynomial(field);
  if (!valid)
    return valid.error;
  ThicknessPolynomial model;
  for (const auto& child : field.children) {
    const auto& key = child.key;
    if (isOneOf(key, {"DENSITY_POLYNOMIAL_ORDERS", "SI_DENSITY_POLYNOMIAL_ORDERS", "WIDTH_POLYNOMIAL_ORDERS", "SI_WIDTH_POLYNOMIAL_ORDERS"})) {
      const bool density = isOneOf(key, {"DENSITY_POLYNOMIAL_ORDERS", "SI_DENSITY_POLYNOMIAL_ORDERS"});
      auto& orders = density ? model.density_orders : model.width_orders;
      for (const auto& quantity : child.values) {
        if (quantity.value < std::numeric_limits<int>::min() || quantity.value > std::numeric_limits<int>::max())
          return fail(child, "invalid_table", "polynomial exponent is outside the supported integer range");
        orders.push_back(static_cast<int>(quantity.value));
      }
      (density ? model.density_basis : model.width_basis) = key.starts_with("SI_") ? GeometryBasis::kFabricated : GeometryBasis::kDrawn;
    } else if (key == "WIDTH_RANGES") {
      for (const auto& value : child.values)
        model.width_ranges.push_back(value.value);
    } else if (key == "DENSITY_BOUNDS_VS_WIDTH") {
      model.bounds_source = DensityBoundsSource::kExplicit;
      for (std::size_t i = 0; i < child.values.size(); i += 3) {
        const double minimum = child.values[i + 1].value, maximum = child.values[i + 2].value;
        if (minimum < 0 || maximum > 1)
          return fail(child, "invalid_table", "density bounds must be within [0,1]");
        model.density_bounds.push_back({child.values[i].value, minimum, maximum});
      }
    } else if (key == "THICKNESS_BOUNDS") {
      const double minimum = child.values[0].value;
      const double maximum = child.values[1].value;
      if (minimum <= 0)
        return fail(child, "invalid_table", "minimum thickness must be positive");
      model.thickness_bounds = {minimum, maximum};
    }
  }
  for (const auto& child : field.children) {
    if (child.key != "POLYNOMIAL_COEFFICIENTS")
      continue;
    auto& values = model.coefficients.emplace_back();
    values.reserve(child.values.size());
    for (const auto& quantity : child.values) {
      values.push_back(quantity.value);
    }
  }
  return model;
}

Status resolveThicknessPolynomial(Conductor& conductor, const Field& layer, bool use_si_density)
{
  if (!conductor.thickness_polynomial)
    return {};
  auto& model = *conductor.thickness_polynomial;
  const auto& field = *find(layer, "POLYNOMIAL_BASED_THICKNESS_VARIATION");
  if (use_si_density) {
    if (model.width_basis == GeometryBasis::kFabricated || model.density_basis == GeometryBasis::kFabricated)
      return fail(field, "conflicting_geometry_basis", "USE_SI_DENSITY=YES cannot be combined with SI_ polynomial orders");
    model.density_basis = GeometryBasis::kFabricated;
  }
  for (const auto& child : layer.children)
    if (isOneOf(child.key, {"THICKNESS_VS_DENSITY", "THICKNESS_VS_DENSITY_AND_WIDTH", "THICKNESS_VS_WIDTH_AND_SPACING"}))
      return fail(child, "conflicting_thickness", "polynomial thickness cannot be combined with " + child.key);
  if (const auto* window = find(layer, "DENSITY_BOX_WEIGHTING_FACTOR")) {
    if (window->values.size() != 2 || window->values[1].value != 1)
      return fail(*window, "invalid_table", "polynomial thickness requires one density window with unit weight");
    const auto size = finiteValue(window->values[0], *window);
    if (!size)
      return size.error;
    if (*size <= 0 || *size > 500)
      return fail(*window, "invalid_table", "density window size must be within (0,500] micrometres");
    model.density_window = *size;
  }
  if (model.thickness_bounds && (model.thickness_bounds->first >= conductor.thickness || model.thickness_bounds->second <= conductor.thickness))
    return fail(field, "invalid_table", "thickness bounds must enclose the nominal thickness");
  if (model.bounds_source == DensityBoundsSource::kExplicit)
    return {};
  // Keep source axis extrema: the two density limits depend on query width.
  const auto& tables = conductor.etch_tables;
  if (conductor.has_top_etch || std::any_of(tables.begin(), tables.end(), [](const auto& table) { return table.effect != EffectDomain::kBoth; })) {
    model.bounds_source = DensityBoundsSource::kAmbiguous;
    return {};
  }
  EtchDensityBounds bounds{std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity(), 0};
  for (const auto& table : tables) {
    const auto& widths = table.table.rows;
    const auto& spaces = table.table.columns;
    // A zero singleton is the normalized sentinel for an absent axis.
    if (!widths.empty() && widths.front() > 0)
      bounds.minimum_width = std::min(bounds.minimum_width, widths.front());
    if (!spaces.empty() && spaces.front() > 0) {
      bounds.minimum_spacing = std::min(bounds.minimum_spacing, spaces.front());
      bounds.maximum_spacing = std::max(bounds.maximum_spacing, spaces.back());
    }
  }
  if (!std::isfinite(bounds.minimum_width) || !std::isfinite(bounds.minimum_spacing) || !std::isfinite(bounds.maximum_spacing) || bounds.maximum_spacing <= 0)
    return {};
  model.etch_density_bounds = bounds;
  model.bounds_source = DensityBoundsSource::kEtchTable;
  return {};
}

}  // namespace ircx::itf::detail
