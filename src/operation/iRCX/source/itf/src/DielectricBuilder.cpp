#include "Builder.hpp"

namespace ircx::itf::detail {

Result<Dielectric> buildDielectric(const Field& layer)
{
  if (auto valid = uniqueFields(layer); !valid)
    return valid.error;
  Dielectric model;
  model.name = layer.name;
  for (const auto& field : layer.children) {
    const auto& key = field.key;
    if (key == "IS_CONFORMAL") {
      model.is_conformal = true;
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
  if (model.damage_er.has_value() != model.damage_thickness.has_value())
    return fail(layer, "missing_field", "DAMAGE_ER and DAMAGE_THICKNESS must be specified together");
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
