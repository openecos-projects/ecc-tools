#include "ProcessBuilder.hpp"

namespace ircx::process_detail {
namespace {
using R = WireResistanceModel;

Status selectResistance(ProcessConductor& model, const Field& layer, const std::vector<R>& candidates)
{
  if (candidates.empty())
    return fail(layer, "missing_resistance", "conductor requires a resistance model");
  if (candidates.size() != 1)
    return fail(layer, "conflicting_resistance", "conductor resistance specifications are mutually exclusive");
  model.set_resistance_model(candidates.front());
  return {};
}
}  // namespace

Result<ProcessConductor> buildConductor(const Field& layer, std::vector<ProcessDiagnostic>& diagnostics)
{
  auto unique = uniqueFields(layer, {"ETCH_VS_WIDTH_AND_SPACING", "THICKNESS_VS_WIDTH_AND_SPACING"});
  if (!unique)
    return unique.error;
  ProcessConductor model;
  model.set_layer_name(layer.name);
  std::vector<R> resistance;
  for (const auto& field : layer.children) {
    const auto& key = field.key;
    if (key == "LAYER_TYPE") {
      if (field.references.size() != 1 || field.references.front().empty() || !field.values.empty() || !field.children.empty() || !field.modifiers.empty())
        return fail(field, "invalid_value", "LAYER_TYPE requires one name");
      model.set_layer_type(field.references.front());
    } else if (isOneOf(key, {"THICKNESS", "RPSQ", "RHO", "T0", "CRT1", "CRT2", "ETCH", "RESISTIVE_ONLY_ETCH",
                             "CAPACITIVE_ONLY_ETCH", "FILL_SPACING", "SMIN"})) {
      auto value = scalar(field);
      if (!value)
        return value.error;
      if (isOneOf(key, {"THICKNESS", "RPSQ", "RHO"})) {
        auto valid = positive(*value, field);
        if (!valid)
          return valid.error;
      }
      if (key == "THICKNESS")
        model.set_thickness(*value);
      else if (key == "RPSQ") {
        model.set_sheet_resistance(*value);
        resistance.push_back(R::kSheet);
      } else if (key == "RHO") {
        model.set_resistivity(*value);
        resistance.push_back(R::kResistivity);
      } else if (key == "T0")
        model.set_nominal_tmpr(*value);
      else if (key == "CRT1")
        model.set_tmpr_coefficient1(*value);
      else if (key == "CRT2")
        model.set_tmpr_coefficient2(*value);
      else if (key == "ETCH")
        model.set_etch(*value);
      else if (key == "RESISTIVE_ONLY_ETCH")
        model.set_resistive_only_etch(*value);
      else if (key == "CAPACITIVE_ONLY_ETCH")
        model.set_capacitive_only_etch(*value);
      else if (key == "FILL_SPACING")
        model.set_fill_spacing(*value);
      else if (key == "SMIN")
        model.set_min_spacing(*value);
    } else if (key == "RPSQ_VS_SI_WIDTH") {
      auto status = table1D(field, model.get_sheet_resistance_by_width_table(), nullptr, true);
      if (!status)
        return status.error;
      resistance.push_back(R::kSheetByWidth);
    } else if (key == "CRT_VS_SI_WIDTH") {
      auto status = table1D(field, model.get_tmpr_coefficient1_by_width_table(), &model.get_tmpr_coefficient2_by_width_table());
      if (!status)
        return status.error;
    } else if (key == "RHO_VS_SI_WIDTH_AND_THICKNESS") {
      auto table = table2D(field, "THICKNESS", "WIDTH", true);
      if (!table)
        return table.error;
      model.get_resistivity_by_width_thickness_table() = std::move(*table);
      resistance.push_back(R::kResistivityByWidthThickness);
    } else if (key == "RHO_VS_WIDTH_AND_SPACING") {
      auto table = table2D(field, "WIDTHS", "SPACINGS", true);
      if (!table)
        return table.error;
      model.get_resistivity_by_width_spacing_table() = std::move(*table);
      resistance.push_back(R::kResistivityByWidthSpacing);
    } else if (key == "RPSQ_VS_WIDTH_AND_SPACING") {
      auto table = table2D(field, "WIDTHS", "SPACINGS", true);
      if (!table)
        return table.error;
      model.get_sheet_resistance_by_width_spacing_table() = std::move(*table);
      resistance.push_back(R::kSheetByWidthSpacing);
    } else if (key == "ETCH_VS_WIDTH_AND_SPACING" || key == "THICKNESS_VS_WIDTH_AND_SPACING") {
      ProcessEtchTable table;
      auto domain = effect(field);
      if (!domain)
        return domain.error;
      table.set_effect_type(*domain);
      auto values = table2D(field, "WIDTHS", "SPACINGS");
      if (!values)
        return values.error;
      if (!field.modifiers.empty() && field.modifiers.front() == "ETCH_FROM_TOP") {
        model.set_has_top_etch(true);
        deferEvaluation(field, ProcessEffectType::kCapacitance, "trapezoidal geometry evaluation is not implemented", model.get_evaluation_issues(),
                        diagnostics);
        continue;
      }
      table.set_table(*values);
      if (key == "ETCH_VS_WIDTH_AND_SPACING") model.get_etch_table_list().push_back(std::move(table));
      else {
        for (double delta : table.get_table().get_value_list())
          if (delta <= -1)
            return fail(field, "invalid_value", "fractional thickness change must be greater than -1");
        model.get_thickness_change_table_list().push_back(std::move(table));
      }
    } else if (key == "SIDE_TANGENT") {
      const auto value = scalar(field);
      if (!value) return value.error;
      model.set_side_tangent(*value);
    } else if (key == "POLYNOMIAL_BASED_THICKNESS_VARIATION") {
      auto polynomial = buildThicknessPolynomial(field);
      if (!polynomial) return polynomial.error;
      model.get_thickness_polynomial() = std::move(*polynomial);
    } else if (isOneOf(key, {"CLAD_RPSQ", "CLAD_THICKNESS", "FILL_RATIO"})) {
      auto value = scalar(field);
      if (!value)
        return value.error;
      if (*value != 0)
        deferEvaluation(field, ProcessEffectType::kBoth, "evaluation of this geometry model is not implemented", model.get_evaluation_issues(), diagnostics);
    } else if (isOneOf(key, {"THICKNESS_VS_DENSITY", "DENSITY_BOX_WEIGHTING_FACTOR", "BOTTOM_THICKNESS_VS_SI_WIDTH",
                             "WIDTH_SI_VS_WIDTH_AND_SPACING"})) {
      auto domain = effect(field);
      if (!domain)
        return domain.error;
      auto valid = validateDeferredModel(field);
      if (!valid)
        return valid.error;
      if (key == "DENSITY_BOX_WEIGHTING_FACTOR" && find(layer, "POLYNOMIAL_BASED_THICKNESS_VARIATION"))
        continue;
      deferEvaluation(field, *domain, "evaluation of this geometry model is not implemented", model.get_evaluation_issues(), diagnostics);
    } else if (isOneOf(key, {"WMIN",
                             "PITCH",
                             "HEIGHT",
                             "MEASURED_FROM",
                             "GATE_TO_CONTACT_SMIN",
                             "GATE_TO_DIFFUSION_CAP",
                             "ILD_VS_WIDTH_AND_SPACING",
                             "T",
                             "CAP_DENSITY",
                             "FILL_WIDTH",
                             "FILL_TYPE",
                             "DROP_FACTOR"})) {
      ignored(field, diagnostics);
    } else
      return fail(field, "unknown_field", "unsupported conductor field " + key);
  }
  if (model.get_thickness() <= 0)
    return fail(layer, "missing_thickness", "conductor requires a positive THICKNESS");
  auto selected = selectResistance(model, layer, resistance);
  if (!selected)
    return selected.error;
  return model;
}
}  // namespace ircx::process_detail
