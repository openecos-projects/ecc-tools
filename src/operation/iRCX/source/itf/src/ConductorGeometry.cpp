#include <algorithm>
#include <cmath>

#include "Builder.hpp"

namespace ircx::itf::detail {
namespace {

Status fillParameters(const Field& layer, Conductor& model, bool strict, std::vector<Diagnostic>& diagnostics)
{
  const auto* spacing = find(layer, "FILL_SPACING");
  const auto* width = find(layer, "FILL_WIDTH");
  const auto* ratio = find(layer, "FILL_RATIO");
  const auto* type = find(layer, "FILL_TYPE");
  const bool spacing_hint = !strict && !width && !ratio && !type;
  if (spacing) {
    auto value = scalar(*spacing);
    if (!value || *value < 0 || (!spacing_hint && *value == 0))
      return fail(*spacing, "invalid_value", "FILL_SPACING must be positive");
    model.fill_spacing = *value;
  }
  // Abbreviated wire models have historically carried just a spacing hint.
  if (spacing_hint || (!width && !ratio && !type && !spacing))
    return {};
  if (!width || !ratio || !spacing)
    return fail(layer, "missing_field", "metal fill requires FILL_RATIO, FILL_WIDTH and FILL_SPACING");
  auto w = scalar(*width);
  auto r = scalar(*ratio);
  if (!w || *w <= 0)
    return fail(*width, "invalid_value", "FILL_WIDTH must be positive");
  if (!r || *r < 0 || *r > 1)
    return fail(*ratio, "invalid_value", "FILL_RATIO must be within [0,1]");
  MetalFill fill{*r, *w, model.fill_spacing};
  if (type) {
    auto name = reference(*type);
    if (!name || !isOneOf(upper(*name), {"GROUNDED", "FLOATING"}))
      return fail(*type, "invalid_value", "FILL_TYPE requires GROUNDED or FLOATING");
    if (upper(*name) == "FLOATING")
      fill.type = MetalFill::Type::kFloating;
  }
  model.metal_fill = fill;
  deferEvaluation(*ratio, EffectDomain::kCapacitance, "metal fill emulation is unavailable", model.evaluation_issues, diagnostics);
  return {};
}

Status gapGeometry(const Field& field, Conductor& model)
{
  const bool air = field.key == "AIR_GAP_VS_SPACING";
  const auto* spacings = find(field, "SPACINGS");
  const auto* widths = find(field, air ? "AIR_GAP_WIDTHS" : "WIDTHS");
  const auto* thicknesses = find(field, air ? "AIR_GAP_THICKNESSES" : "THICKNESSES");
  const auto* heights = find(field, air ? "AIR_GAP_BOTTOM_HEIGHTS" : "BOTTOM_HEIGHTS");
  const auto* tangents = find(field, "SIDE_TANGENTS");
  const auto* ers = find(field, "ERS");
  if (!spacings || !widths || !thicknesses || !heights || (!air && (!tangents || !ers)) || field.children.size() != (air ? 4u : 6u) || !field.values.empty()
      || !field.modifiers.empty())
    return fail(field, "invalid_table", "expected spacing and matching geometry lists");
  for (const auto& list : field.children)
    if (!list.is_block || !numericRows(list, 1) || list.values.size() != spacings->values.size())
      return fail(list, "invalid_table", "geometry lists must have equal nonzero length");
  if (model.smin <= 0)
    return fail(field, "missing_field", field.key + " requires SMIN");
  for (std::size_t i = 0; i < spacings->values.size(); ++i) {
    const double spacing = spacings->values[i].value;
    if ((i && spacing <= spacings->values[i - 1].value) || (air && !i && spacing != model.smin) || (!air && (spacing < model.smin || spacing > 5 * model.smin)))
      return fail(*spacings, "invalid_table", "spacings must increase and respect the layer SMIN range");
    GapGeometry shape{spacing, widths->values[i].value, thicknesses->values[i].value, heights->values[i].value};
    if (shape.width <= 0 || shape.width > spacing || shape.thickness <= 0 || (air && shape.bottom_height < 0))
      return fail(field, "invalid_value", "invalid gap geometry");
    if (air) {
      model.air_gaps.push_back(shape);
    } else {
      if (ers->values[i].value <= 0)
        return fail(*ers, "invalid_value", "fill permittivity must be positive");
      model.dielectric_fill.push_back({shape, tangents->values[i].value, ers->values[i].value});
    }
  }
  return {};
}

Result<IldVariation> ildVariation(const Field& field, const Field& layer, bool strict)
{
  const auto* dielectric = find(field, "DIELECTRIC");
  if (const auto* alias = find(field, "DIELECTRIC_LAYER")) {
    if (strict)
      return fail(*alias, "invalid_table", "ILD variation requires DIELECTRIC in strict mode");
    if (dielectric)
      return fail(field, "invalid_table", "ILD variation requires exactly one of DIELECTRIC or DIELECTRIC_LAYER");
    dielectric = alias;
  }
  if (!dielectric || !dielectric->reference || dielectric->reference->empty() || field.children.size() != 4 || !find(field, "THICKNESS_CHANGES"))
    return fail(field, "invalid_table", "ILD variation requires DIELECTRIC, WIDTHS, SPACINGS and THICKNESS_CHANGES");
  if ((!find(layer, "POLYNOMIAL_BASED_THICKNESS_VARIATION") && !find(layer, "THICKNESS_VS_DENSITY_AND_WIDTH")) || find(layer, "BOTTOM_THICKNESS_VS_SI_WIDTH"))
    return fail(field, "conflicting_thickness", "ILD variation requires density-dependent thickness and excludes bottom thickness variation");
  Field grid = field;
  std::erase_if(grid.children, [dielectric](const Field& child) { return child.key == dielectric->key; });
  for (auto& child : grid.children)
    if (child.key == "THICKNESS_CHANGES")
      child.key = "VALUES";
  auto changes = matrix(grid, "WIDTHS", "SPACINGS");
  if (!changes)
    return changes.error;
  for (double value : changes->values)
    if (std::abs(value) > 0.2)
      return fail(field, "invalid_table", "ILD thickness changes must lie within [-0.2,0.2]");
  return IldVariation{*dielectric->reference, std::move(*changes)};
}

}  // namespace

Status buildConductorGeometry(const Field& layer, Conductor& model, bool strict, std::vector<Diagnostic>& diagnostics)
{
  if (auto status = fillParameters(layer, model, strict, diagnostics); !status)
    return status;
  const auto* er = find(layer, "BOTTOM_DIELECTRIC_ER");
  const auto* thickness = find(layer, "BOTTOM_DIELECTRIC_THICKNESS");
  if (er || thickness) {
    if (!er || !thickness)
      return fail(layer, "missing_field", "bottom dielectric requires both permittivity and thickness");
    auto value = scalar(*er);
    auto length = scalar(*thickness);
    if (!value || !length || *value <= 0 || *length <= 0)
      return fail(layer, "invalid_value", "bottom dielectric permittivity and thickness must be positive");
    model.bottom_dielectric_er = *value;
    model.bottom_dielectric_thickness = *length;
    deferEvaluation(*er, EffectDomain::kCapacitance, "local bottom dielectric regions are unavailable", model.evaluation_issues, diagnostics);
  }
  for (const auto& field : layer.children) {
    if (isOneOf(field.key, {"AIR_GAP_VS_SPACING", "DIELECTRIC_FILL_VS_SI_SPACING"})) {
      if (auto status = gapGeometry(field, model); !status)
        return status;
    } else if (field.key == "DIELECTRIC_FILL_EMULATION_VS_SI_SPACING") {
      if (model.layer_type != LayerType::kRouting)
        return fail(field, "invalid_layer", "dielectric fill emulation requires a routing layer");
      auto table = matrix(field, "LENGTHS", find(field, "SI_SPACINGS") ? "SI_SPACINGS" : "SPACINGS", true);
      if (!table)
        return table.error;
      model.dielectric_fill_emulation = std::move(*table);
    } else if (field.key == "SIDE_TANGENT_VS_SI_WIDTH_AND_SPACING") {
      if (find(layer, "SIDE_TANGENT"))
        return fail(field, "conflicting_geometry", "choose either scalar or tabulated SIDE_TANGENT");
      auto table = matrix(field, "WIDTHS", "SPACINGS");
      if (!table)
        return table.error;
      model.side_tangent_by_si_width_spacing = std::move(*table);
    } else if (field.key == "ILD_VS_WIDTH_AND_SPACING") {
      auto variation = ildVariation(field, layer, strict);
      if (!variation)
        return variation.error;
      model.ild_variation = std::move(*variation);
      // ILD variation shifts dielectric elevations without changing the conductor thickness.
      if (strict) {
        deferEvaluation(field, EffectDomain::kCapacitance, "local dielectric elevation shifts are unavailable", model.evaluation_issues, diagnostics,
                        EvaluationStage::kExtraction);
      } else {
        diagnostics.push_back(
            {Severity::kWarning, "unevaluated_model", {}, field.position, field.position, field.key, field.key + " is unevaluated. Using nominal elevations."});
      }
      continue;
    } else {
      continue;
    }
    deferEvaluation(field, EffectDomain::kCapacitance, "evaluation of this local geometry is unavailable", model.evaluation_issues, diagnostics);
  }
  return {};
}

}  // namespace ircx::itf::detail
