#include "Builder.hpp"

namespace ircx::itf::detail {

// Global declarations may follow layers in abbreviated files. Resolve their
// effects only once the entire document is available.
Status applyDefaults(Technology& model, const Document& document)
{
  const auto& globals = model.globals;
  std::size_t conductor_index = 0, via_index = 0, dielectric_index = 0, tsv_index = 0;
  for (const auto& field : document) {
    if (field.key == "CONDUCTOR") {
      auto& conductor = model.conductors[conductor_index++];
      if (!conductor.temperature.has_explicit_t0)
        conductor.temperature.nominal_c = globals.temperature_c;
      if (auto table = find(field, "THICKNESS_VS_DENSITY_AND_WIDTH");
          table && globals.use_si_density.has_value() && (find(*table, "SI_WIDTHS") || find(*table, "SI_DENSITIES")))
        return fail(*table, "conflicting_geometry_basis", "USE_SI_DENSITY conflicts with explicit SI_ table axes");
      if (auto status = resolveThicknessPolynomial(conductor, field, globals.use_si_density.value_or(false)); !status)
        return status;
    } else if (field.key == "VIA") {
      auto& temperature = model.vias[via_index++].temperature;
      if (!temperature.has_explicit_t0)
        temperature.nominal_c = globals.temperature_c;
    } else if (field.key == "TSV") {
      auto& tsv = model.tsvs[tsv_index++];
      if (!find(field, "T0"))
        tsv.nominal_c = globals.temperature_c;
    } else if (field.key == "DIELECTRIC") {
      auto& dielectric = model.dielectrics[dielectric_index++];
      if (dielectric.mode == DepositionMode::kTopOfChip) {
        if (!find(field, "TW_T"))
          dielectric.tw_t = dielectric.thickness;
        if (!find(field, "SW_T"))
          dielectric.sw_t = dielectric.thickness;
      }
    }
  }
  return {};
}

}  // namespace ircx::itf::detail
