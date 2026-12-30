#include <algorithm>
#include <cmath>

#include "Builder.hpp"

namespace ircx::itf::detail {
namespace {
Result<ViaEtchTable> viaEtch(const Field& field)
{
  auto domain = effect(field);
  if (!domain)
    return domain.error;
  // VALUES interleaves length and width etches at each grid point.
  Table2D width;
  auto length = table2D(field, "WIDTHS", "LENGTHS", false, &width);
  if (!length)
    return length.error;
  return ViaEtchTable{*domain, std::move(*length), std::move(width)};
}
}  // namespace
Result<Via> buildVia(const Field& layer, std::vector<Diagnostic>& diagnostics)
{
  auto unique = uniqueFields(layer, {"ETCH_VS_WIDTH_AND_LENGTH", "RPV_VS_COVERAGE", "RPV_VS_SI_COVERAGE"});
  if (!unique)
    return unique.error;
  if (find(layer, "CRT_VS_AREA") && (find(layer, "CRT1") || find(layer, "CRT2")))
    return fail(layer, "conflicting_temperature", "CRT_VS_AREA excludes scalar CRT1 and CRT2");
  Via model;
  model.name = layer.name;
  const auto resistance_models
      = std::ranges::count_if(layer.children, [](const Field& field) { return isOneOf(field.key, {"RPV", "RPV_VS_AREA", "RPV_VS_NUM", "RHO"}); });
  if (resistance_models > 1)
    return fail(layer, "conflicting_resistance", "via resistance specifications are mutually exclusive");
  std::optional<double> width;
  for (const auto& field : layer.children) {
    const auto& key = field.key;
    if (key == "LAYER_TYPE") {
      auto type = layerType(field);
      if (!type)
        return type.error;
      model.layer_type = *type;
    } else if (key == "FROM" || key == "TO") {
      auto name = reference(field);
      if (!name)
        return name.error;
      if (key == "FROM")
        model.from_layer = *name;
      else
        model.to_layer = *name;
    } else if (isOneOf(key, {"AREA", "WIDTH", "RPV", "WMIN", "SMIN", "SIDE_TANGENT", "T0", "CRT1", "CRT2"})) {
      auto value = scalar(field);
      if (!value)
        return value.error;
      if (isOneOf(key, {"AREA", "WIDTH", "RPV", "WMIN", "SMIN"})) {
        auto valid = positive(*value, field);
        if (!valid)
          return valid.error;
      }
      if (key == "SIDE_TANGENT")
        model.side_tangent = *value;
      else if (key == "WMIN")
        model.wmin = *value;
      else if (key == "SMIN")
        model.smin = *value;
      else if (key == "AREA")
        model.area = *value;
      else if (key == "WIDTH")
        width = *value;
      else if (key == "RPV") {
        model.resistance = *value;
      } else if (key == "T0") {
        model.temperature.nominal_c = *value;
        model.temperature.has_explicit_t0 = true;
      } else if (key == "CRT1")
        model.temperature.crt1 = *value;
      else if (key == "CRT2")
        model.temperature.crt2 = *value;
    } else if (isOneOf(key, {"RPV_VS_COVERAGE", "RPV_VS_SI_COVERAGE", "VIA_COVERAGE"})) {
      if (auto status = buildViaCoverage(field, model); !status)
        return status.error;
      deferEvaluation(field, EffectDomain::kResistance, "via coverage requires enclosure geometry or classification", model.evaluation_issues, diagnostics,
                      EvaluationStage::kExtraction);
    } else if (key == "RPV_VS_AREA") {
      auto status = table1D(field, model.resistance_by_area, nullptr, true);
      if (!status)
        return status.error;
    } else if (key == "CRT_VS_AREA") {
      auto status = table1D(field, model.temperature.crt1_by_area, &model.temperature.crt2_by_area);
      if (!status)
        return status.error;
    } else if (key == "ETCH_VS_WIDTH_AND_LENGTH") {
      auto table = viaEtch(field);
      if (!table)
        return table.error;
      // Via capacitance is not modelled, so a table that also targets the
      // capacitance domain would be dropped silently. Report it instead of
      // leaving the ITF statement looking consumed.
      if (table->effect != EffectDomain::kResistance)
        deferEvaluation(field, EffectDomain::kCapacitance, "evaluation of this via geometry model is not implemented", model.evaluation_issues, diagnostics,
                        EvaluationStage::kExtraction);
      model.etch_tables.push_back(std::move(*table));
    } else if (key == "CAPACITIVE_ONLY_ETCH") {
      auto value = scalar(field);
      if (!value)
        return value.error;
      if (*value != 0)
        deferEvaluation(field, EffectDomain::kCapacitance, "evaluation of this via geometry model is not implemented", model.evaluation_issues, diagnostics,
                        EvaluationStage::kExtraction);
    } else if (key == "ETCH_VS_CONTACT_AND_GATE_SPACINGS") {
      auto domain = effect(field);
      if (!domain)
        return domain.error;
      auto valid = validateDeferredModel(field);
      if (!valid)
        return valid.error;
      deferEvaluation(field, *domain, "evaluation of this via geometry model is not implemented", model.evaluation_issues, diagnostics,
                      EvaluationStage::kExtraction);
    } else if (key == "RPV_VS_NUM" || key == "RHO") {
      if (key == "RHO") {
        auto value = scalar(field);
        if (!value)
          return value.error;
        auto valid = positive(*value, field);
        if (!valid)
          return valid.error;
        model.resistivity = *value;
      } else {
        auto valid = validateDeferredModel(field);
        if (!valid)
          return valid.error;
      }
      deferEvaluation(field, EffectDomain::kResistance, "evaluation of this via resistance model is not implemented", model.evaluation_issues, diagnostics,
                      EvaluationStage::kExtraction);
    } else if (key == "T")
      ignored(field, diagnostics);
    else
      return fail(field, "unknown_field", "unsupported via field " + key);
  }
  if (width) {
    const double area = *width * *width;
    auto valid = positive(area, layer);
    if (!valid)
      return valid.error;
    if (model.area > 0 && std::abs(area - model.area) > 1e-9 * std::max(area, model.area))
      return fail(layer, "conflicting_geometry", "WIDTH and AREA specify different reference cuts");
    model.area = area;
  }
  if (resistance_models == 0)
    return fail(layer, "missing_resistance", "via requires a resistance model");
  if (model.resistance > 0 && model.area <= 0) {
    diagnostics.push_back({Severity::kWarning,
                           "missing_reference_area",
                           {},
                           layer.position,
                           layer.position,
                           "VIA[" + layer.name + "].AREA",
                           "scalar via resistance evaluation requires a reference AREA or WIDTH"});
  }
  return model;
}
}  // namespace ircx::itf::detail
