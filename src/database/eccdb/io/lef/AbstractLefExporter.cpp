// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip


#include "lef/AbstractLefExporter.h"

#include <algorithm>
#include <fstream>
#include <sstream>
#include <stdexcept>

#include "design/DesignStore.h"
#include "geometry/PhysicalDesignService.h"
#include "lef/LefExportFormat.h"
#include "tech/TechStore.h"

namespace eccdb {
namespace {

const char* pinDirection(DesignBlockTermDirection direction)
{
  switch (direction) {
    case DesignBlockTermDirection::kInput: return "INPUT";
    case DesignBlockTermDirection::kOutput: return "OUTPUT";
    case DesignBlockTermDirection::kInOut: return "INOUT";
    case DesignBlockTermDirection::kFeedThru: return "FEEDTHRU";
    case DesignBlockTermDirection::kNone: return nullptr;
  }
  throw std::invalid_argument("invalid abstract pin direction");
}

const char* pinUse(DesignSignalUse use)
{
  switch (use) {
    case DesignSignalUse::kNone: return nullptr;
    case DesignSignalUse::kSignal: return "SIGNAL";
    case DesignSignalUse::kAnalog: return "ANALOG";
    case DesignSignalUse::kPower: return "POWER";
    case DesignSignalUse::kGround: return "GROUND";
    case DesignSignalUse::kClock: return "CLOCK";
    case DesignSignalUse::kTieOff: return "TIEOFF";
    case DesignSignalUse::kScan: return "SCAN";
    case DesignSignalUse::kReset: return "RESET";
  }
  throw std::invalid_argument("invalid abstract pin use");
}

class AbstractWriter
{
 public:
  AbstractWriter(std::ostream& output, const TechStore& tech, const LibraryStore& library, const DesignStore& design)
      : _output(output), _tech(tech), _design(design), _physical(tech, library, design), _info(design.globalStorage().info()),
        _die(design.globalStorage().dieBounds())
  {
  }

  void write()
  {
    _output << "VERSION 5.8 ;\n";
    _output << "BUSBITCHARS ";
    lef_export_detail::writeQuoted(_output, _info.bus_bit_characters);
    _output << " ;\nDIVIDERCHAR ";
    lef_export_detail::writeQuoted(_output, _info.divider_character);
    _output << " ;\n\nMACRO " << _info.name << "\n  CLASS BLOCK ;\n  ORIGIN 0 0 ;\n  SIZE "
            << distance(static_cast<int64_t>(_die.ur_x) - _die.ll_x) << " BY "
            << distance(static_cast<int64_t>(_die.ur_y) - _die.ll_y) << " ;\n";

    const auto& netlist = _design.netlistStorage();
    auto pins = netlist.blockTerms();
    std::ranges::sort(pins, {}, [&](auto id) -> const std::string& { return netlist.blockTerm(id).name; });
    for (const auto id : pins) {
      const auto& pin = netlist.blockTerm(id);
      _output << "  PIN " << pin.name << '\n';
      if (const auto* direction = pinDirection(pin.direction)) {
        _output << "    DIRECTION " << direction << " ;\n";
      }
      if (const auto* use = pinUse(pin.use)) {
        _output << "    USE " << use << " ;\n";
      }
      for (const auto port : netlist.blockPins(id)) {
        std::ostringstream shapes;
        _physical.forEachBlockPinGeometry(port, visitor(shapes));
        if (!shapes.view().empty()) {
          _output << "    PORT\n" << shapes.view() << "    END\n";
        }
      }
      _output << "  END " << pin.name << '\n';
    }

    std::ostringstream obs;
    const auto obs_visitor = visitor(obs);
    for (const auto id : _design.constraintStorage().blockages()) {
      if (_design.constraintStorage().blockage(id).kind == DesignBlockageKind::kRouting) {
        _physical.forEachRoutingBlockageGeometry(id, obs_visitor);
      }
    }
    if (!obs.view().empty()) {
      _output << "  OBS\n" << obs.view() << "  END\n";
    }
    _output << "END " << _info.name << "\n\nEND LIBRARY\n";
  }

 private:
  std::string distance(int64_t dbu) const { return lef_export_detail::distance(dbu, _info.database_units_per_micron); }

  void point(std::ostream& output, Point p) const
  {
    output << distance(static_cast<int64_t>(p.x) - _die.ll_x) << ' ' << distance(static_cast<int64_t>(p.y) - _die.ll_y);
  }

  PhysicalGeometryVisitor visitor(std::ostream& output) const
  {
    return {
        .rectangle = [this, &output](const PhysicalLayerRect& shape) {
          const auto& rect = shape.rectangle;
          output << "      LAYER " << _tech.layerInfo(shape.layer).name << " ;\n      RECT ";
          point(output, {rect.ll_x, rect.ll_y});
          output << ' ';
          point(output, {rect.ur_x, rect.ur_y});
          output << " ;\n";
        },
        .polygon = [this, &output](const PhysicalLayerPolygon& shape) {
          output << "      LAYER " << _tech.layerInfo(shape.layer).name << " ;\n      POLYGON";
          for (const auto p : shape.points) {
            output << ' ';
            point(output, p);
          }
          output << " ;\n";
        },
    };
  }

  std::ostream& _output;
  const TechStore& _tech;
  const DesignStore& _design;
  PhysicalDesignService _physical;
  const DesignInfo& _info;
  Rect _die;
};

}  // namespace

void AbstractLefExporter::write(std::ostream& output, const TechStore& tech, const LibraryStore& library, const DesignStore& design)
{
  AbstractWriter{output, tech, library, design}.write();
  if (!output) {
    throw std::runtime_error("failed to write abstract LEF");
  }
}

void AbstractLefExporter::write(const std::filesystem::path& path, const TechStore& tech, const LibraryStore& library,
                                const DesignStore& design)
{
  std::ofstream output(path);
  if (!output) {
    throw std::runtime_error("cannot open abstract LEF file: " + path.string());
  }
  write(output, tech, library, design);
  output.close();
  if (!output) {
    throw std::runtime_error("failed to close abstract LEF file: " + path.string());
  }
}

}  // namespace eccdb
