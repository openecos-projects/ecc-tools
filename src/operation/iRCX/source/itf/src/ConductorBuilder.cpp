#include "Builder.hpp"

namespace ircx::itf::detail {
namespace {
using R = WireResistanceModel;

Status selectResistance(Conductor& model, const Field& layer, const std::vector<R>& candidates)
{
  if (candidates.empty())
    return fail(layer, "missing_resistance", "conductor requires a resistance model");
  if (candidates.size() != 1)
    return fail(layer, "conflicting_resistance", "conductor resistance specifications are mutually exclusive");
  model.resistance_model = candidates.front();
  return {};
}
}  // namespace

Result<Conductor> buildConductor(const Field& layer, bool strict, std::optional<ReferenceDirection> reference_direction, std::vector<Diagnostic>& diagnostics)
{
  auto unique = uniqueFields(layer, {"ETCH_VS_WIDTH_AND_SPACING", "THICKNESS_VS_WIDTH_AND_SPACING"});
  if (!unique)
    return unique.error;
  if (find(layer, "CRT_VS_SI_WIDTH") && (find(layer, "CRT1") || find(layer, "CRT2")))
    return fail(layer, "conflicting_temperature", "CRT_VS_SI_WIDTH excludes scalar CRT1 and CRT2");
  Conductor model;
  model.name = layer.name;
  std::vector<R> resistance;
  for (const auto& field : layer.children) {
    const auto& key = field.key;
    if (key == "LAYER_TYPE") {
      auto type = layerType(field);
      if (!type)
        return type.error;
      if (*type == LayerType::kTallContact)
        return fail(field, "invalid_value", "TALL_CONTACT requires a VIA layer");
      model.layer_type = *type;
    } else if (key == "IS_PLANAR") {
      model.is_planar = true;
    } else if (key == "MEASURED_FROM" || key == "LINKED_TO") {
      auto name = reference(field);
      if (!name)
        return name.error;
      (key == "MEASURED_FROM" ? model.measured_from : model.linked_to) = std::move(*name);
    } else if (isOneOf(key, {"THICKNESS", "RPSQ", "RHO", "T0", "CRT1", "CRT2", "ETCH", "RESISTIVE_ONLY_ETCH", "CAPACITIVE_ONLY_ETCH", "SMIN", "WMIN", "HEIGHT",
                             "DROP_FACTOR", "GATE_TO_CONTACT_SMIN"})) {
      auto value = scalar(field);
      if (!value)
        return value.error;
      if (isOneOf(key, {"THICKNESS", "RPSQ", "RHO", "WMIN", "SMIN"})) {
        auto valid = positive(*value, field);
        if (!valid)
          return valid.error;
      }
      if (isOneOf(key, {"DROP_FACTOR", "GATE_TO_CONTACT_SMIN"}) && *value < 0)
        return fail(field, "invalid_value", key + " must be nonnegative");
      if (key == "HEIGHT")
        model.explicit_height = *value;
      else if (key == "WMIN")
        model.wmin = *value;
      else if (key == "DROP_FACTOR")
        model.drop_factor = *value;
      else if (key == "GATE_TO_CONTACT_SMIN")
        model.gate_to_contact_smin = *value;
      else if (key == "THICKNESS")
        model.thickness = *value;
      else if (key == "RPSQ") {
        model.sheet_resistance = *value;
        resistance.push_back(R::kSheet);
      } else if (key == "RHO") {
        model.resistivity = *value;
        resistance.push_back(R::kResistivity);
      } else if (key == "T0") {
        model.temperature.nominal_c = *value;
        model.temperature.has_explicit_t0 = true;
      } else if (key == "CRT1")
        model.temperature.crt1 = *value;
      else if (key == "CRT2")
        model.temperature.crt2 = *value;
      else if (key == "ETCH")
        model.etch = *value;
      else if (key == "RESISTIVE_ONLY_ETCH")
        model.resistive_only_etch = *value;
      else if (key == "CAPACITIVE_ONLY_ETCH")
        model.capacitive_only_etch = *value;
      else if (key == "SMIN")
        model.smin = *value;
    } else if (key == "RPSQ_VS_SI_WIDTH") {
      auto status = table1D(field, model.sheet_resistance_by_width, nullptr, true);
      if (!status)
        return status.error;
      resistance.push_back(R::kSheetByWidth);
    } else if (key == "CRT_VS_SI_WIDTH") {
      auto status = table1D(field, model.temperature.crt1_by_width, &model.temperature.crt2_by_width);
      if (!status)
        return status.error;
    } else if (key == "RHO_VS_SI_WIDTH_AND_THICKNESS") {
      auto table = table2D(field, "THICKNESS", "WIDTH", true);
      if (!table)
        return table.error;
      model.resistivity_by_width_thickness = std::move(*table);
      resistance.push_back(R::kResistivityByWidthThickness);
    } else if (key == "RHO_VS_WIDTH_AND_SPACING") {
      auto table = table2D(field, "WIDTHS", "SPACINGS", true);
      if (!table)
        return table.error;
      model.resistivity_by_width_spacing = std::move(*table);
      resistance.push_back(R::kResistivityByWidthSpacing);
    } else if (key == "RPSQ_VS_WIDTH_AND_SPACING") {
      auto table = table2D(field, "WIDTHS", "SPACINGS", true);
      if (!table)
        return table.error;
      model.sheet_resistance_by_width_spacing = std::move(*table);
      resistance.push_back(R::kSheetByWidthSpacing);
    } else if (key == "THICKNESS_VS_WIDTH_AND_SPACING") {
      EtchTable table;
      auto domain = effect(field);
      if (!domain)
        return domain.error;
      table.effect = *domain;
      auto values = table2D(field, "WIDTHS", "SPACINGS");
      if (!values)
        return values.error;
      for (double delta : values->values)
        if (delta <= -1)
          return fail(field, "invalid_value", "fractional thickness change must be greater than -1");
      table.table = std::move(*values);
      model.thickness_change_tables.push_back(std::move(table));
    } else if (key == "SIDE_TANGENT") {
      const auto value = scalar(field);
      if (!value)
        return value.error;
      model.side_tangent = *value;
    } else if (key == "POLYNOMIAL_BASED_THICKNESS_VARIATION") {
      auto polynomial = buildThicknessPolynomial(field);
      if (!polynomial)
        return polynomial.error;
      model.thickness_polynomial = std::move(*polynomial);
    } else if (isOneOf(key, {"CLAD_RPSQ", "CLAD_THICKNESS"})) {
      auto value = scalar(field);
      if (!value)
        return value.error;
      if (*value != 0)
        deferEvaluation(field, EffectDomain::kBoth, "evaluation of this geometry model is not implemented", model.evaluation_issues, diagnostics,
                        EvaluationStage::kExtraction);
    } else if (isOneOf(key, {"THICKNESS_VS_DENSITY", "THICKNESS_VS_DENSITY_AND_WIDTH", "DENSITY_BOX_WEIGHTING_FACTOR", "BOTTOM_THICKNESS_VS_SI_WIDTH",
                             "WIDTH_SI_VS_WIDTH_AND_SPACING"})) {
      auto domain = effect(field);
      if (!domain)
        return domain.error;
      auto valid = validateDeferredModel(field);
      if (!valid)
        return valid.error;
      if (key == "DENSITY_BOX_WEIGHTING_FACTOR" && find(layer, "POLYNOMIAL_BASED_THICKNESS_VARIATION"))
        continue;
      deferEvaluation(field, *domain, "evaluation of this geometry model is not implemented", model.evaluation_issues, diagnostics,
                      EvaluationStage::kExtraction);
    } else if (isOneOf(key, {"ETCH_VS_WIDTH_AND_SPACING", "LINE_END_EXTENSION_TABLE", "CUT_END_EXTENSION_TABLE", "AIR_GAP_VS_SPACING",
                             "DIELECTRIC_FILL_VS_SI_SPACING", "DIELECTRIC_FILL_EMULATION_VS_SI_SPACING", "SIDE_TANGENT_VS_SI_WIDTH_AND_SPACING",
                             "ILD_VS_WIDTH_AND_SPACING", "FILL_SPACING", "FILL_WIDTH", "FILL_TYPE", "FILL_RATIO", "BOTTOM_DIELECTRIC_ER",
                             "BOTTOM_DIELECTRIC_THICKNESS"})) {
      // Resolve these after layer type and minimum dimensions are known.
      continue;
    } else if (isOneOf(key, {"PITCH", "GATE_TO_DIFFUSION_CAP", "T", "CAP_DENSITY"})) {
      ignored(field, diagnostics);
    } else
      return fail(field, "unknown_field", "unsupported conductor field " + key);
  }
  if (model.thickness <= 0)
    return fail(layer, "missing_thickness", "conductor requires a positive THICKNESS");
  if (model.explicit_height && !model.measured_from.empty())
    return fail(layer, "conflicting_geometry", "HEIGHT and MEASURED_FROM are mutually exclusive");
  if (find(layer, "THICKNESS_VS_DENSITY_AND_WIDTH") && (find(layer, "THICKNESS_VS_WIDTH_AND_SPACING") || find(layer, "THICKNESS_VS_DENSITY")))
    return fail(layer, "conflicting_thickness", "competing thickness tables");
  if (auto status = buildPatternTables(layer, model, reference_direction, diagnostics); !status)
    return status.error;
  if (auto status = buildConductorGeometry(layer, model, strict, diagnostics); !status)
    return status.error;
  auto selected = selectResistance(model, layer, resistance);
  if (!selected)
    return selected.error;
  return model;
}
}  // namespace ircx::itf::detail
