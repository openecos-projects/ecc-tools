#include "Builder.hpp"

namespace ircx::itf::detail {

Result<Tsv> buildTsv(const Field& layer, std::vector<Diagnostic>& diagnostics)
{
  if (auto status = uniqueFields(layer); !status)
    return status.error;
  Tsv tsv;
  tsv.name = layer.name;
  for (const auto& field : layer.children) {
    const auto& key = field.key;
    if (key == "FROM" || key == "TO") {
      auto name = reference(field);
      if (!name)
        return name.error;
      (key == "FROM" ? tsv.from_layer : tsv.to_layer) = std::move(*name);
    } else if (key == "CSUB_VS_SPACING" || key == "RSUB_VS_SPACING") {
      auto data = pairs(field);
      if (!data)
        return data.error;
      if (data->entries.size() > 8)
        return fail(field, "invalid_table", "substrate tables allow at most eight pairs");
      (key == "CSUB_VS_SPACING" ? tsv.substrate_capacitance : tsv.substrate_resistance) = std::move(*data);
    } else if (key == "CEFF_VS_FREQUENCY_AND_SPACING") {
      auto table = matrix(field, "FREQUENCY", "SPACINGS", true);
      if (!table)
        return table.error;
      tsv.effective_capacitance = std::move(*table);
    } else if (isOneOf(key, {"RHO", "AREA", "THICKNESS", "INSULATION_THICKNESS", "INSULATION_ER", "CRT1", "CRT2", "T0"})) {
      auto value = scalar(field);
      if (!value)
        return value.error;
      if (!isOneOf(key, {"CRT1", "CRT2", "T0"}) && *value <= 0)
        return fail(field, "invalid_value", key + " must be positive");
      if (key == "AREA")
        tsv.area = *value;
      else if (key == "RHO")
        tsv.resistivity = *value;
      else if (key == "THICKNESS")
        tsv.thickness = *value;
      else if (key == "INSULATION_THICKNESS")
        tsv.insulation_thickness = *value;
      else if (key == "INSULATION_ER")
        tsv.insulation_er = *value;
      else if (key == "CRT1")
        tsv.crt1 = *value;
      else if (key == "CRT2")
        tsv.crt2 = *value;
      else
        tsv.nominal_c = *value;
    } else {
      return fail(field, "unknown_field", "unsupported TSV field " + key);
    }
  }
  for (auto key : {"FROM", "TO", "AREA", "RHO", "THICKNESS", "INSULATION_ER", "INSULATION_THICKNESS"})
    if (!find(layer, key))
      return fail(layer, "missing_field", std::string("TSV requires ") + key);
  if (tsv.from_layer == tsv.to_layer)
    return fail(layer, "invalid_layer", "TSV endpoints must be distinct conductors");
  if (tsv.substrate_capacitance.entries.empty() != tsv.substrate_resistance.entries.empty())
    return fail(layer, "missing_field", "CSUB_VS_SPACING and RSUB_VS_SPACING must be paired");
  deferEvaluation(layer, EffectDomain::kBoth, "through-substrate extraction is unavailable", tsv.evaluation_issues, diagnostics);
  return tsv;
}

}  // namespace ircx::itf::detail
