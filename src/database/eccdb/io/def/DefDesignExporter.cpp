#include "def/DefDesignExporter.h"
#include "def/detail/DefExportWriter.h"
#include "def/detail/GzipDef.h"

#include <algorithm>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>

#include "design/constraint/model/ConstraintComponents.h"
#include "design/floorplan/model/FloorplanComponents.h"
#include "design/global/model/DesignGlobalComponents.h"
#include "design/netlist/model/NetlistComponents.h"
#include "library/cell_master/model/CellMasterComponents.h"
#include "library/master_term/model/MasterTermComponents.h"
#include "library/site/model/SiteComponents.h"
#include "tech/via_rule_generate/model/ViaRuleGenerateComponents.h"

namespace eccdb {
using namespace def_detail;















































// Check before opening either plain or compressed output so a failed export
// cannot replace an existing design with an incomplete representation.
static void requireModeledRouting(const DesignStore& design)
{
  const auto& nets = design.netlistStorage();
  if (const auto id = nets.findUnmodeledRouting()) {
    throw std::runtime_error("cannot export unmodeled DEF routing on net " + nets.net(id).name);
  }
}

void DefDesignExporter::write(std::ostream& stream) const
{
  if (!stream) {
    throw std::invalid_argument("DEF output stream is not writable");
  }
  requireModeledRouting(_design);
  DefTextOutput output(stream);
  const DefNameCache names(_design);
  const auto& global = _design.globalStorage();
  if (!global.hasInfo() || !global.hasDieArea()) {
    throw std::logic_error("DEF export requires DesignInfo and DieArea");
  }
  const auto& info = global.info();
  output << "VERSION 5.8 ;\n";
  output << "DIVIDERCHAR \"" << info.divider_character << "\" ;\n";
  output << "BUSBITCHARS \"" << info.bus_bit_characters << "\" ;\n";
  output << "DESIGN " << info.name << " ;\n";
  output << "UNITS DISTANCE MICRONS " << info.database_units_per_micron << " ;\n\n";

  const DefFloorplanExtensions empty_extensions;
  const auto* stored_extensions = _design.floorplanStorage().defExtensions();
  const auto& extensions = stored_extensions ? *stored_extensions : empty_extensions;
  writePropertyDefinitions(output, extensions.property_definitions);

  output << "DIEAREA";
  for (const auto point : global.dieBoundary()) {
    output << " ( " << point.x << ' ' << point.y << " )";
  }
  output << " ;\n\n";

  writeFloorplanGrid(output, _design, names);

  writeViasAndNonDefaultRules(output, _design, names);

  const auto& netlist = _design.netlistStorage();
  const auto& constraints = _design.constraintStorage();
  const auto& library = _design.libraryRegistry().registry();
  // AntennaService exposes the optional term component without coupling the
  // DEF writer to EnTT storage.
  const AntennaService antenna_service(_design);
  // EnTT visits packed storage backwards. Emit components in forward
  // storage order so a DEF handoff to Sizer keeps the placement tie-breaks.
  auto instances = netlist.instances();
  std::ranges::reverse(instances);
  const auto regions = constraints.regions();

  // COMPONENT inline REGION boxes are obsolete in DEF 5.5 and later. Keep
  // the output valid at 5.8 by normalizing each one to an export-only FENCE
  // region; the canonical DesignInstance remains unchanged.
  entt::dense_map<std::string, bool> used_region_names;
  used_region_names.reserve(regions.size() + instances.size());
  for (const auto id : regions) {
    used_region_names.emplace(constraints.region(id).name, true);
  }
  entt::dense_map<uint64_t, std::string> inline_region_names;
  inline_region_names.reserve(instances.size());
  for (const auto id : instances) {
    const auto& instance = netlist.instance(id);
    if ((instance.flags & DesignInstanceFlag::kHasRegionBounds) == 0u) {
      continue;
    }
    const std::string base = "__ECCDB_INLINE_REGION_" + std::to_string(id.packed());
    std::string name = base;
    std::size_t suffix = 0u;
    while (!used_region_names.emplace(name, true).second) {
      name = base + '_' + std::to_string(++suffix);
    }
    inline_region_names.emplace(id.packed(), std::move(name));
  }

  if (!instances.empty()) {
    output << "COMPONENTS " << instances.size() << " ;\n";
    for (const auto id : instances) {
      const auto& instance = netlist.instance(id);
      const auto& master = library.get<const LibraryCellMaster>(instance.master.entity());
      output << "- " << instance.name << ' ' << master.name;
      if (const auto source = instanceSourceName(instance.source); !source.empty()) {
        output << "\n  + SOURCE " << source;
      }
      if ((instance.flags & DesignInstanceFlag::kHasWeight) != 0u) {
        output << "\n  + WEIGHT " << instance.weight;
      }
      if ((instance.flags & DesignInstanceFlag::kHasRegion) != 0u) {
        output << "\n  + REGION " << constraints.region(instance.region).name;
      } else if ((instance.flags & DesignInstanceFlag::kHasRegionBounds) != 0u) {
        output << "\n  + REGION " << inline_region_names.at(id.packed());
      }
      if ((instance.flags & DesignInstanceFlag::kHasHalo) != 0u) {
        output << "\n  + HALO";
        if ((instance.flags & DesignInstanceFlag::kHaloSoft) != 0u) {
          output << " SOFT";
        }
        output << ' ' << instance.halo.left << ' ' << instance.halo.bottom << ' ' << instance.halo.right << ' ' << instance.halo.top;
      }
      if ((instance.flags & DesignInstanceFlag::kHasRouteHalo) != 0u) {
        output << "\n  + ROUTEHALO " << instance.route_halo.distance << ' ' << names.layerName(instance.route_halo.min_layer) << ' '
               << names.layerName(instance.route_halo.max_layer);
      }
      output << "\n  + " << placementName(instance.placement_status);
      if (instance.placement_status != DesignPlacementStatus::kUnplaced) {
        output << " ( " << instance.origin.x << ' ' << instance.origin.y << " ) " << orientationName(instance.orientation);
      }
      writeObjectProperties(output, _design, id.entity());
      output << "\n  ;\n";
    }
    output << "END COMPONENTS\n\n";
  }

  // Preserve the packed port order used by iFP. EnTT enumerates this
  // storage backwards, while the DEF reader creates terminals in file order.
  auto io_pins = netlist.blockTerms();
  std::ranges::reverse(io_pins);
  if (!io_pins.empty()) {
    output << "PINS " << io_pins.size() << " ;\n";
    for (const auto id : io_pins) {
      const auto& pin = netlist.blockTerm(id);
      output << "- " << pin.name;
      const auto pin_net = pin.net ? pin.net : pin.special_net;
      if (!pin_net) {
        throw std::logic_error("DEF PIN must reference a regular or special NET");
      }
      output << "\n  + NET " << netlist.net(pin_net).name;
      if ((pin.flags & DesignBlockTermFlag::kSpecial) != 0u) {
        output << "\n  + SPECIAL";
      }
      if (const auto direction = ioDirectionName(pin.direction); !direction.empty()) {
        output << "\n  + DIRECTION " << direction;
      }
      if (const auto use = signalUseName(pin.use); !use.empty()) {
        output << "\n  + USE " << use;
      }
      for (const auto block_pin : netlist.blockPins(id)) {
        writeBlockPin(output, names, netlist.blockPin(block_pin));
      }
      if (const auto* antenna = antenna_service.blockTermAntenna(id); antenna != nullptr) {
        writeBlockTermAntenna(output, *antenna);
      }
      output << "\n  ;\n";
    }
    output << "END PINS\n\n";
  }

  writeFloorplanSections(output, names, _design, extensions, instances, regions, inline_region_names);

  writeNets(output, _design, names);
  if (!extensions.pin_properties.empty()) {
    output << "PINPROPERTIES " << extensions.pin_properties.size() << " ;\n";
    for (const auto& pin : extensions.pin_properties) {
      output << "- " << pin.instance << ' ' << pin.pin;
      writeProperties(output, pin.properties.values);
      output << " ;\n";
    }
    output << "END PINPROPERTIES\n\n";
  }
  output << "END DESIGN\n";
  output.flush();
  if (!stream) {
    throw std::runtime_error("failed to write DEF output stream");
  }
}

std::string DefDesignExporter::exportText() const
{
  std::ostringstream output;
  write(output);
  return std::move(output).str();
}

void DefDesignExporter::write(const std::filesystem::path& file) const
{
  if (file.empty()) {
    throw std::invalid_argument("DEF output path must not be empty");
  }
  requireModeledRouting(_design);
  if (def_detail::hasGzipExtension(file)) {
    def_detail::writeGzipDef(*this, file);
    return;
  }
  std::ofstream output(file, std::ios::binary | std::ios::trunc);
  if (!output) {
    throw std::runtime_error("cannot open DEF output file: " + file.string());
  }
  try {
    write(output);
    output.flush();
  } catch (const std::runtime_error&) {
    throw std::runtime_error("failed to write DEF output file: " + file.string());
  }
  if (!output) {
    throw std::runtime_error("failed to write DEF output file: " + file.string());
  }
}

}  // namespace eccdb
