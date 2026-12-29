// SPDX-License-Identifier: MulanPSL-2.0
#include <any>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "ACViolation.hpp"
#include "MJInterface.hpp"
#include "adapters/imj/AntennaEccdb.h"
#include "context/DatabaseContext.h"
#include "def/DefDesignImporter.h"
#include "design/DesignStore.h"
#include "json.hpp"
#include "lef/LefCombinedImporter.h"
#include "library/LibraryStore.h"
#include "tech/TechStore.h"

namespace {

void checkRuleless(const std::vector<imj::ACViolation>& violations)
{
  const auto expect = [&](const std::string& layer, imj::ACViolationType type, double ratio, double gate_area) {
    for (const auto& violation : violations) {
      if (violation.net_name == "ruleless" && violation.layer_name == layer && violation.type == type && std::abs(violation.ratio - ratio) < 1e-9
          && std::abs(violation.gate_area - gate_area) < 1e-9) {
        return;
      }
    }
    throw std::runtime_error("unexpected " + layer + " cumulative antenna ratio or gate area");
  };
  if (violations.size() != 5) {
    throw std::runtime_error("expected five antenna violations, got " + std::to_string(violations.size()));
  }
  // M1, ruleless M2 and M3 contribute (4 + 6.5 + 1) square microns to two gates.
  expect("M3", imj::ACViolationType::kAntennaCar, 5.75, 2.0);
  expect("M1", imj::ACViolationType::kAntennaCar, 4.0, 1.0);
  expect("V1", imj::ACViolationType::kAntennaCutCar, 0.04, 1.0);
}

}  // namespace

int main(int argc, char** argv)
{
  try {
    if (argc != 5) {
      throw std::runtime_error("expected technology LEF, cell LEF, DEF and output JSON or --check-ruleless");
    }
    eccdb::TechStore tech;
    eccdb::LibraryStore library{tech.techRegistry()};
    const std::array<std::filesystem::path, 2> lefs{argv[1], argv[2]};
    eccdb::LefCombinedImporter(tech, library).import(lefs);
    eccdb::DesignStore design{tech.techRegistry(), library.libraryRegistry()};
    eccdb::DefDesignImporter(design).import(argv[3]);
    eccdb::DatabaseContext context(tech, library, design);
    std::map<std::string, std::any> config;
    std::vector<imj::ACViolation> violations;
    const auto summary = imj::checkAntennaEccdb(context, config, &violations);
    if (!summary.checked || summary.violation_count != violations.size()) {
      throw std::runtime_error("incomplete antenna report");
    }
    if (std::string_view(argv[4]) == "--check-ruleless") {
      checkRuleless(violations);
    } else {
      auto rows = nlohmann::json::array();
      for (const auto& violation : violations) {
        rows.push_back({{"net", violation.net_name},
                        {"layer", violation.layer_name},
                        {"type", imj::GetACViolationTypeName{}(violation.type)},
                        {"ratio", violation.ratio},
                        {"threshold", violation.threshold}});
      }
      std::ofstream output(argv[4]);
      output.exceptions(std::ios::failbit | std::ios::badbit);
      output << rows << '\n';
      output.close();
    }
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
