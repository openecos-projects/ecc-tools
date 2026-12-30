#pragma once

#include <map>
#include <optional>
#include <string>

#include "ircx/itf/Table.hpp"

namespace ircx::itf {

enum class DepositionMode
{
  kPlanar,
  kMeasuredFrom,
  kTopOfChip,
  kConformal
};

struct Dielectric
{
  std::string name;
  DepositionMode mode = DepositionMode::kPlanar;
  double er = 0.0;
  double thickness = 0.0;
  std::string measured_from;
  bool is_conformal = false;
  std::string associated_conductor;
  double tw_t = 0.0;
  double sw_t = 0.0;
  double bw_t = 0.0;
  std::optional<double> explicit_height;
  std::optional<double> damage_er;
  std::optional<double> damage_thickness;
  bool measured_from_conductor = false;
  std::optional<Table2D> side_damage_thickness;
  std::optional<Table2D> sidewall_thickness;
  Table1D er_by_si_spacing;
  std::map<std::string, double> er_table;
  std::optional<MaskTables<Table1D>> lateral_cap_scaling;
  bool use_si_spacing = false;
  std::vector<EvaluationIssue> evaluation_issues;
};

}  // namespace ircx::itf
