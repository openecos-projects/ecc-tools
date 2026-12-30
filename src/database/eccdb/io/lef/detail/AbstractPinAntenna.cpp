// SPDX-License-Identifier: MulanPSL-2.0
#include "lef/detail/AbstractPinAntenna.h"

#include <cmath>
#include <map>
#include <optional>
#include <ostream>
#include <string>
#include <utility>

#include "antenna/AntennaService.h"
#include "design/DesignStore.h"
#include "geometry/PhysicalDesignService.h"
#include "lef/LefExportFormat.h"
#include "tech/TechStore.h"

namespace eccdb::lef_export_detail {
namespace {

// iMJ adds unqualified areas independently. For a layer-qualified terminal
// only its latest exposed area applies at each step of the technology stack.
struct AreaSeries
{
  using Layer = std::pair<uint32_t, std::string>;
  std::optional<double> base;
  std::map<Layer, double> levels;

  void addTerminal(const AreaSeries& terminal)
  {
    if (terminal.base)
      base = base.value_or(0) + *terminal.base;
    double previous = 0;
    for (const auto& [layer, area] : terminal.levels) {
      // A zero annotation creates no terminal in iMJ, so it cannot
      // supersede a positive contribution from a lower layer.
      if (area == 0 && previous > 0)
        continue;
      levels[layer] += area - previous;
      previous = area;
    }
  }

  void write(std::ostream& out, const char* keyword) const
  {
    if (base)
      out << "    " << keyword << ' ' << number(*base) << " ;\n";
    double total = 0;
    for (const auto& [layer, change] : levels) {
      total += change;
      out << "    " << keyword << ' ' << number(total) << " LAYER " << layer.second << " ;\n";
    }
  }
};

using Areas = std::map<std::string, AreaSeries>;  // Diffusion is oxide-independent (empty key).

bool addArea(Areas& load, const TechStore& tech, const std::string& oxide, AntennaMetric metric, double area, const std::string& layer)
{
  if (metric != AntennaMetric::kGateArea && metric != AntennaMetric::kDiffArea)
    return true;
  if (!std::isfinite(area) || area < 0)
    return false;
  auto& series = load[metric == AntennaMetric::kGateArea ? oxide : ""];
  if (layer.empty()) {
    series.base = series.base.value_or(0) + area;
  } else {
    const auto order = tech.layerPosition(tech.findLayer(layer));
    if (!order)
      return false;
    series.levels[{*order, layer}] += area;
  }
  return true;
}

bool addLoad(Areas& totals, const LibraryMasterTermAntenna& pin, const TechStore& tech)
{
  Areas load;
  const auto collect = [&](const auto& source, const std::string& oxide) {
    for (const auto& value : source.values) {
      if (!addArea(load, tech, oxide, value.metric, value.value, {}))
        return false;
    }
    for (const auto& value : source.layer_values) {
      if (!addArea(load, tech, oxide, value.metric, value.value, value.layer))
        return false;
    }
    return true;
  };
  if (!collect(pin, "OXIDE1"))
    return false;
  for (const auto& model : pin.models) {
    if (!collect(model, model.oxide.empty() ? "OXIDE1" : model.oxide))
      return false;
  }
  for (const auto& [oxide, area] : load)
    totals[oxide].addTerminal(area);
  return !load.empty();
}

}  // namespace

void writeAbstractPinAntenna(std::ostream& output, const PhysicalDesignService& physical, const DesignBlockTerm& pin)
{
  const auto& design = physical.design();
  const auto& nets = design.netlistStorage();
  // A multi-port net has no unique owner for its internal load.
  if (!pin.net || pin.special_net || nets.blockTerms(pin.net).size() != 1)
    return;
  const auto& net = nets.net(pin.net);
  const auto supply = [](DesignSignalUse use) { return use == DesignSignalUse::kPower || use == DesignSignalUse::kGround; };
  if (supply(net.use) || supply(pin.use))
    return;
  const auto terms = nets.instanceTerms(pin.net);
  if (terms.empty()) {
    // Only a netlist input with no other terminal or wiring is provably
    // unloaded. A missing cell annotation is never a zero-area load.
    if (pin.direction == DesignBlockTermDirection::kInput && net.source == DesignNetSource::kNetlist
        && design.routingStorage().wireIds(pin.net).empty()) {
      output << "    ANTENNADIFFAREA 0 ;\n";
    }
    return;
  }

  const AntennaService antenna(physical.library());
  Areas totals;
  for (const auto term : terms) {
    const auto* load = antenna.masterTermAntenna(nets.instanceTerm(term).master_term);
    if (!load || !addLoad(totals, *load, physical.tech()))
      return;
  }
  for (const auto& [oxide, area] : totals) {
    if (!oxide.empty())
      output << "    ANTENNAMODEL " << oxide << " ;\n";
    area.write(output, oxide.empty() ? "ANTENNADIFFAREA" : "ANTENNAGATEAREA");
  }
}

}  // namespace eccdb::lef_export_detail
