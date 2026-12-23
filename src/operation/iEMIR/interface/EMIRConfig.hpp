// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <array>
#include <filesystem>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace iemir {

enum class SolverMethod
{
  kHierarchical,
  kIccg,
};

inline SolverMethod parseSolverMethod(std::string_view name)
{
  if (name == "hierarchical") {
    return SolverMethod::kHierarchical;
  }
  if (name == "iccg") {
    return SolverMethod::kIccg;
  }
  throw std::invalid_argument("IR solver must be hierarchical or iccg");
}

inline std::string_view solverMethodName(SolverMethod method)
{
  switch (method) {
    case SolverMethod::kHierarchical:
      return "hierarchical";
    case SolverMethod::kIccg:
      return "iccg";
  }
  return "hierarchical";
}

struct SolverConfig
{
  SolverMethod method = SolverMethod::kHierarchical;
  double relative_tolerance = 1.e-10;
  int max_iterations = 2000;
};

struct Config
{
  std::filesystem::path power;
  std::filesystem::path technology_file;
  std::filesystem::path output_directory = "./emir_temp_directory";

  std::vector<std::filesystem::path> ploc_files;

  std::map<std::string, std::string> supply_ground_nets;
  bool allow_unmapped_pg_pins = false;

  // PLOC pad name -> GDS-derived [xl, yl, xh, yh] in microns. Analysis only.
  std::map<std::string, std::array<double, 4>> io_rail_boxes_um;

  double temperature_c = 25.0;
  double em_violation_threshold_percent = 100.0;
  int thread_number = 128;

  SolverConfig solver;
};

}  // namespace iemir
