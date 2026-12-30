#pragma once

#include <optional>
#include <string>
#include <vector>

#include "ircx/itf/Conductor.hpp"
#include "ircx/itf/Dielectric.hpp"
#include "ircx/itf/Stack.hpp"
#include "ircx/itf/Via.hpp"

namespace ircx::itf {

enum class ReferenceDirection
{
  kVertical,
  kHorizontal,
  kGate
};

struct ProcessInfo
{
  std::string foundry;
  double node = 0.0;
  std::string type;
  double version = 0.0;
  std::string corner;
};

struct Globals
{
  std::string technology;
  double temperature_c = 25.0;
  double background_er = 1.0;
  double half_node_scale = 1.0;
  double drop_lateral_spacing = 0.5;
  std::optional<bool> use_si_density;
  std::optional<ReferenceDirection> reference_direction;
  std::optional<ProcessInfo> process_info;
};

struct Tsv
{
  std::string name;
  std::string from_layer;
  std::string to_layer;
  double resistivity = 0;
  double area = 0;
  double thickness = 0;
  double insulation_thickness = 0;
  double insulation_er = 0;
  double nominal_c = 25;
  double crt1 = 0;
  double crt2 = 0;
  Table1D substrate_capacitance;
  Table1D substrate_resistance;
  std::optional<Table2D> effective_capacitance;
  std::vector<EvaluationIssue> evaluation_issues;
};

// All dimensions are in micrometres, areas in square micrometres and resistance in ohms.
struct Technology
{
  std::string source_name;
  Globals globals;
  std::vector<Conductor> conductors;
  std::vector<Dielectric> dielectrics;
  std::vector<Via> vias;
  std::vector<Tsv> tsvs;
  std::vector<LayerRef> declaration_order;
  std::optional<NominalStack> stack;
};

}  // namespace ircx::itf
