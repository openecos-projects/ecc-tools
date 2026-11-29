// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include "tcl/MacroTclExporter.h"

#include <algorithm>
#include <fstream>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <stdexcept>

#include "design/DesignStore.h"
#include "library/LibraryStore.h"

namespace eccdb {
namespace {

const char* macroOrientation(DesignOrientation orientation)
{
  switch (orientation) {
    case DesignOrientation::kN:
      return "R0";
    case DesignOrientation::kS:
      return "R180";
    case DesignOrientation::kE:
      return "R270";
    case DesignOrientation::kW:
      return "R90";
    case DesignOrientation::kFN:
      return "MY";
    case DesignOrientation::kFS:
      return "MX";
    case DesignOrientation::kFE:
      return "MY90";
    case DesignOrientation::kFW:
      return "MX90";
  }
  throw std::invalid_argument("invalid macro orientation");
}

bool isBlock(LibraryCellMasterType type)
{
  return type == LibraryCellMasterType::kBlock || type == LibraryCellMasterType::kBlockBlackbox
         || type == LibraryCellMasterType::kBlockSoft;
}

}  // namespace

void MacroTclExporter::write(std::ostream& output, const DesignStore& design, const LibraryStore& library)
{
  const auto units = design.globalStorage().info().database_units_per_micron;
  const auto& netlist = design.netlistStorage();
  std::vector<const DesignInstance*> macros;
  netlist.forEachInstance([&](auto, const DesignInstance& instance, auto) {
    if (isBlock(library.cellMasterStorage().cellMaster(instance.master).type)) {
      macros.push_back(&instance);
    }
  });
  std::ranges::sort(macros, {}, &DesignInstance::name);

  std::ostringstream commands;
  commands.imbue(std::locale::classic());
  commands << std::setprecision(std::numeric_limits<double>::max_digits10);
  for (const auto* macro : macros) {
    if (macro->placement_status == DesignPlacementStatus::kUnplaced) {
      throw std::invalid_argument("iFP macro placement requires coordinates for " + macro->name);
    }
    if (macro->name.find_first_of(" \t\r\n\f\v") != std::string::npos) {
      throw std::invalid_argument("iFP macro placement requires a single-token instance name: " + macro->name);
    }
    commands << "placeInstance " << macro->name << ' ' << static_cast<double>(macro->origin.x) / units << ' '
             << static_cast<double>(macro->origin.y) / units << ' ' << macroOrientation(macro->orientation) << '\n';
  }
  output << commands.view();
  if (!output) {
    throw std::runtime_error("failed to write macro placement");
  }
}

void MacroTclExporter::write(const std::filesystem::path& path, const DesignStore& design, const LibraryStore& library)
{
  std::ofstream output(path);
  if (!output) {
    throw std::runtime_error("cannot open macro placement file: " + path.string());
  }
  write(output, design, library);
  output.close();
  if (!output) {
    throw std::runtime_error("failed to close macro placement file: " + path.string());
  }
}

}  // namespace eccdb
