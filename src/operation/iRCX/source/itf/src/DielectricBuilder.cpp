#include "Builder.hpp"

namespace ircx::itf::detail {

namespace {

Status spacingModel(const Field& field, Dielectric& model)
{
  if (!field.modifiers.empty())
    return fail(field, "invalid_option", "unexpected dielectric modifier");
  if (field.key == "ER_TABLE") {
    if (field.children.empty())
      return fail(field, "invalid_table", "ER_TABLE requires at least one name and permittivity");
    for (const auto& row : field.children) {
      if (row.key.empty() || row.values.front().value <= 0)
        return fail(row, "invalid_value", "ER_TABLE requires names and positive permittivities");
      if (!model.er_table.emplace(row.key, row.values.front().value).second)
        return fail(row, "duplicate_field", "duplicate ER_TABLE entry");
    }
  } else if (field.key == "ER_VS_SI_SPACING") {
    auto table = pairs(field);
    if (!table)
      return table.error;
    model.er_by_si_spacing = std::move(*table);
  } else if (field.key.starts_with("LATERAL_CAP_SCALING")) {
    if (model.lateral_cap_scaling)
      return fail(field, "conflicting_geometry", "choose a single lateral scaling spacing basis");
    auto selection = maskGroups(field, MaskUse::kScaling);
    if (!selection)
      return selection.error;
    auto& scaling = model.lateral_cap_scaling.emplace();
    scaling.count = selection->count;
    model.use_si_spacing = field.key == "LATERAL_CAP_SCALING_VS_SI_SPACING";
    for (auto& group : selection->groups) {
      auto table = pairs(*group.data);
      if (!table)
        return table.error;
      for (auto entry : table->entries)
        if (entry.value < .6 || entry.value > 1.4)
          return fail(*group.data, "invalid_value", "lateral scaling factors must be within [0.6,1.4]");
      if (table->entries.back().value > 1)
        return fail(*group.data, "invalid_value", "last lateral scaling factor must not exceed one");
      scaling.groups.push_back({std::move(group.pairs), std::move(*table)});
    }
  } else {
    auto table = matrix(field, "WIDTHS", "SPACINGS");
    if (!table)
      return table.error;
    for (double thickness : table->values)
      if (thickness < 0)
        return fail(field, "invalid_value", "side thickness must be nonnegative");
    (field.key == "SW_T_VS_WIDTH_AND_SPACING" ? model.sidewall_thickness : model.side_damage_thickness) = std::move(*table);
  }
  return {};
}

Status validateWalls(const Field& layer, const Dielectric& model, bool strict)
{
  const bool bottom = find(layer, "BW_T");
  if (bottom && (!model.is_conformal || model.associated_conductor.empty()))
    return fail(layer, "missing_field", "BW_T requires IS_CONFORMAL and ASSOCIATED_CONDUCTOR");
  if (model.damage_er && bottom)
    return fail(layer, "conflicting_geometry", "BW_T excludes damage models");
  if (model.damage_thickness && model.is_conformal)
    return fail(layer, "conflicting_geometry", "DAMAGE_THICKNESS requires a planar dielectric");
  if (model.damage_thickness && *model.damage_thickness < .001)
    return fail(layer, "invalid_value", "DAMAGE_THICKNESS must be at least 0.001");
  if (model.side_damage_thickness && model.damage_thickness)
    return fail(layer, "conflicting_geometry", "damage thickness models are mutually exclusive");
  if (model.damage_er.has_value() != (model.damage_thickness || model.side_damage_thickness))
    return fail(layer, "missing_field", "DAMAGE_ER requires exactly one damage thickness model and vice versa");
  if (model.sidewall_thickness && (!model.is_conformal || find(layer, "SW_T") || model.bw_t || model.tw_t || model.side_damage_thickness))
    return fail(layer, "conflicting_geometry", "variable SW_T requires a conformal sidewall without competing thickness models");
  if (model.measured_from_conductor && (!model.is_conformal || !find(layer, "THICKNESS") || model.thickness != 0 || model.explicit_height))
    return fail(layer, "conflicting_geometry", "MEASURED_FROM_CONDUCTOR requires IS_CONFORMAL and THICKNESS=0");
  if (model.lateral_cap_scaling && (model.is_conformal || !model.er_by_si_spacing.entries.empty()))
    return fail(layer, "conflicting_geometry", "lateral scaling requires a planar film without ER_VS_SI_SPACING");
  // Abbreviated coatings without THICKNESS can describe a combined local envelope.
  const bool envelope = !strict && !find(layer, "THICKNESS") && find(layer, "TW_T") && find(layer, "SW_T");
  if (model.bw_t && (model.tw_t || model.sw_t) && !envelope)
    return fail(layer, "conflicting_geometry", "a bottom coating requires zero TW_T and SW_T");
  if (strict && !model.is_conformal && model.measured_from.empty() && (find(layer, "SW_T") || find(layer, "TW_T")))
    return fail(layer, "conflicting_geometry", "wall dimensions require IS_CONFORMAL or MEASURED_FROM");
  if (strict && model.is_conformal && model.thickness > 0)
    return fail(layer, "conflicting_geometry", "a conformal coating cannot have planar thickness");
  if (strict && ((model.tw_t > 0 && model.tw_t < .005) || (model.sw_t > 0 && model.sw_t < .005) || (model.thickness > 0 && model.thickness < .001)))
    return fail(layer, "invalid_value", "dielectric thickness or wall dimension below minimum");
  return {};
}

}  // namespace

Result<Dielectric> buildDielectric(const Field& layer, bool strict, std::vector<Diagnostic>& diagnostics)
{
  if (auto valid = uniqueFields(layer); !valid)
    return valid.error;
  Dielectric model;
  model.name = layer.name;
  for (const auto& field : layer.children) {
    const auto& key = field.key;
    if (key == "IS_CONFORMAL") {
      model.is_conformal = true;
    } else if (key == "MEASURED_FROM_CONDUCTOR") {
      model.measured_from_conductor = true;
      deferEvaluation(field, EffectDomain::kCapacitance, "planar slabs cannot represent local conductor coatings", model.evaluation_issues, diagnostics);
    } else if (isOneOf(key, {"ER_TABLE", "ER_VS_SI_SPACING", "SIDE_DAMAGE_THICKNESS_VS_WIDTH_AND_SPACING", "SW_T_VS_WIDTH_AND_SPACING",
                             "LATERAL_CAP_SCALING_VS_SPACING", "LATERAL_CAP_SCALING_VS_SI_SPACING"})) {
      if (auto status = spacingModel(field, model); !status)
        return status.error;
      deferEvaluation(field, EffectDomain::kCapacitance,
                      key == "ER_TABLE" ? "device-dependent permittivity is unavailable" : "local dielectric variation is unavailable", model.evaluation_issues,
                      diagnostics);
    } else if (key == "MEASURED_FROM" || key == "ASSOCIATED_CONDUCTOR") {
      auto name = reference(field);
      if (!name)
        return name.error;
      (key == "MEASURED_FROM" ? model.measured_from : model.associated_conductor) = std::move(*name);
    } else if (isOneOf(key, {"ER", "THICKNESS", "HEIGHT", "TW_T", "SW_T", "BW_T", "DAMAGE_ER", "DAMAGE_THICKNESS"})) {
      auto value = scalar(field);
      if (!value)
        return value.error;
      if (isOneOf(key, {"ER", "DAMAGE_ER", "DAMAGE_THICKNESS"})) {
        if (auto valid = positive(*value, field); !valid)
          return valid.error;
      } else if (key != "HEIGHT" && *value < 0) {
        return fail(field, "invalid_value", key + " must be nonnegative");
      }
      if (key == "ER")
        model.er = *value;
      else if (key == "THICKNESS")
        model.thickness = *value;
      else if (key == "HEIGHT")
        model.explicit_height = *value;
      else if (key == "TW_T")
        model.tw_t = *value;
      else if (key == "SW_T")
        model.sw_t = *value;
      else if (key == "BW_T")
        model.bw_t = *value;
      else if (key == "DAMAGE_ER")
        model.damage_er = *value;
      else
        model.damage_thickness = *value;
    } else {
      return fail(field, "unknown_field", "unsupported dielectric field " + key);
    }
  }

  if (!find(layer, "ER"))
    return fail(layer, "missing_field", "dielectric requires ER");
  if (auto status = validateWalls(layer, model, strict); !status)
    return status.error;
  if (!model.measured_from.empty() && (model.is_conformal || model.explicit_height))
    return fail(layer, "conflicting_geometry", "MEASURED_FROM cannot be combined with IS_CONFORMAL or HEIGHT");
  if (!model.associated_conductor.empty() && model.explicit_height)
    return fail(layer, "conflicting_geometry", "ASSOCIATED_CONDUCTOR and HEIGHT define conflicting coating positions");
  if (!model.associated_conductor.empty() && !model.is_conformal)
    return fail(layer, "conflicting_geometry", "ASSOCIATED_CONDUCTOR requires IS_CONFORMAL");

  if (model.is_conformal)
    model.mode = DepositionMode::kConformal;
  else if (upper(model.measured_from) == "TOP_OF_CHIP")
    model.mode = DepositionMode::kTopOfChip;
  else if (!model.measured_from.empty())
    model.mode = DepositionMode::kMeasuredFrom;

  if (model.mode != DepositionMode::kConformal && !find(layer, "THICKNESS"))
    return fail(layer, "missing_thickness", "dielectric requires THICKNESS");
  if ((model.mode == DepositionMode::kPlanar || model.mode == DepositionMode::kMeasuredFrom) && model.thickness <= 0)
    return fail(layer, "invalid_value", "planar dielectric requires a positive THICKNESS");
  return model;
}

}  // namespace ircx::itf::detail
