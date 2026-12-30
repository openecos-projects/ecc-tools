#include "ProcessBuilder.hpp"

#include <cmath>

namespace ircx::process_detail {
namespace {
Result<std::string> reference(const Field& field)
{
  if (field.references.size() != 1 || field.references.front().empty() || !field.values.empty() || !field.children.empty())
    return fail(field, "unsupported_physics", "exactly one connected layer is required");
  return field.references.front();
}
Result<ProcessViaEtchTable> viaEtch(const Field& field)
{
  const auto* data = find(field, "VALUES");
  if (!data || data->values.size() % 2)
    return fail(field, "invalid_table", "via etch requires length/width pairs");
  auto length_field = field, width_field = field;
  for (auto& child : length_field.children) if (child.key == "VALUES") {
    child.values.clear();
    for (std::size_t i = 0; i < data->values.size(); i += 2) child.values.push_back(data->values[i]);
  }
  for (auto& child : width_field.children) if (child.key == "VALUES") {
    child.values.clear();
    for (std::size_t i = 1; i < data->values.size(); i += 2) child.values.push_back(data->values[i]);
  }
  ProcessViaEtchTable table;
  auto domain = effect(field);
  if (!domain)
    return domain.error;
  table.set_effect_type(*domain);
  auto length = table2D(length_field, "WIDTHS", "LENGTHS");
  if (!length)
    return length.error;
  table.set_length_table(*length);
  auto width = table2D(width_field, "WIDTHS", "LENGTHS");
  if (!width)
    return width.error;
  table.set_width_table(*width);
  return table;
}
}  // namespace
Result<ProcessVia> buildVia(const Field& layer, std::vector<ProcessDiagnostic>& diagnostics)
{
  auto unique = uniqueFields(layer, {"ETCH_VS_WIDTH_AND_LENGTH"});
  if (!unique)
    return unique.error;
  ProcessVia model;
  model.set_layer_name(layer.name);
  bool scalar_resistance = false, table_resistance = false, deferred_resistance = false;
  std::optional<double> width;
  for (const auto& field : layer.children) {
    const auto& key = field.key;
    if (key == "FROM" || key == "TO") {
      auto name = reference(field);
      if (!name)
        return name.error;
      if (key == "FROM")
        model.set_from_layer_name(*name);
      else
        model.set_to_layer_name(*name);
    } else if (isOneOf(key, {"AREA", "WIDTH", "RPV", "T0", "CRT1", "CRT2"})) {
      auto value = scalar(field);
      if (!value)
        return value.error;
      if (isOneOf(key, {"AREA", "WIDTH", "RPV"})) {
        auto valid = positive(*value, field);
        if (!valid)
          return valid.error;
      }
      if (key == "AREA")
        model.set_area(*value);
      else if (key == "WIDTH")
        width = *value;
      else if (key == "RPV") {
        model.set_resistance(*value);
        scalar_resistance = true;
      } else if (key == "T0")
        model.set_nominal_tmpr(*value);
      else if (key == "CRT1")
        model.set_tmpr_coefficient1(*value);
      else if (key == "CRT2")
        model.set_tmpr_coefficient2(*value);
    } else if (key == "RPV_VS_AREA") {
      auto status = table1D(field, model.get_resistance_by_area_table(), nullptr, true);
      if (!status)
        return status.error;
      table_resistance = true;
    } else if (key == "CRT_VS_AREA") {
      auto status = table1D(field, model.get_tmpr_coefficient1_by_area_table(), &model.get_tmpr_coefficient2_by_area_table());
      if (!status)
        return status.error;
    } else if (key == "ETCH_VS_WIDTH_AND_LENGTH") {
      auto table = viaEtch(field);
      if (!table)
        return table.error;
      // Via capacitance is not modelled, so a table that also targets the
      // capacitance domain would be dropped silently. Report it instead of
      // leaving the ITF statement looking consumed.
      if (table->get_effect_type() != ProcessEffectType::kResistance)
        deferEvaluation(field, ProcessEffectType::kCapacitance, "evaluation of this via geometry model is not implemented",
                        model.get_evaluation_issues(), diagnostics);
      model.get_etch_table_list().push_back(std::move(*table));
    } else if (key == "CAPACITIVE_ONLY_ETCH") {
      auto value = scalar(field);
      if (!value)
        return value.error;
      if (*value != 0)
        deferEvaluation(field, ProcessEffectType::kCapacitance, "evaluation of this via geometry model is not implemented", model.get_evaluation_issues(),
                        diagnostics);
    } else if (key == "ETCH_VS_CONTACT_AND_GATE_SPACINGS") {
      auto domain = effect(field);
      if (!domain)
        return domain.error;
      auto valid = validateDeferredModel(field);
      if (!valid)
        return valid.error;
      deferEvaluation(field, *domain, "evaluation of this via geometry model is not implemented", model.get_evaluation_issues(), diagnostics);
    } else if (key == "RPV_VS_NUM" || key == "RHO") {
      if (key == "RHO") {
        auto value = scalar(field);
        if (!value)
          return value.error;
        auto valid = positive(*value, field);
        if (!valid)
          return valid.error;
      } else {
        auto valid = validateDeferredModel(field);
        if (!valid)
          return valid.error;
      }
      deferred_resistance = true;
      deferEvaluation(field, ProcessEffectType::kResistance, "evaluation of this via resistance model is not implemented", model.get_evaluation_issues(),
                      diagnostics);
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
    if (model.get_area() > 0 && std::abs(area - model.get_area()) > 1e-9 * std::max(area, model.get_area()))
      return fail(layer, "conflicting_geometry", "WIDTH and AREA specify different reference cuts");
    model.set_area(area);
  }
  if (!scalar_resistance && !table_resistance && !deferred_resistance)
    return fail(layer, "missing_resistance", "via requires a resistance model");
  if (scalar_resistance && table_resistance)
    return fail(layer, "conflicting_resistance", "via resistance specifications are mutually exclusive");
  if (scalar_resistance && model.get_area() <= 0) {
    diagnostics.push_back({ProcessSeverity::kWarning,
                           "missing_reference_area",
                           {},
                           layer.position,
                           layer.position,
                           "VIA[" + layer.name + "].AREA",
                           "scalar via resistance evaluation requires a reference AREA or WIDTH"});
  }
  return model;
}
}  // namespace ircx::process_detail
