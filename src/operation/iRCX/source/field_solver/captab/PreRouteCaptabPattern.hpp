#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "preroute/OpenCapTab.hpp"
#include "sfs/fdm/FDMConfig.hpp"

namespace ircx::field_solver {

struct PreRouteCaptabOptions
{
  // Optional single-token process/corner label; normalized from FieldStack::technology_name when empty.
  std::string process_name;
  bool bake_etch = true;
  bool apply_half_node_scale = true;
  bool full_widths = true;           // true: {1x, 2x, 4x} min_w; false: {1x, 2x}
  bool apply_side_tangent = false;   // false: rectangular wires; true: trapezoidal slicing
  // Fail explicitly if any routing metal lacks r_sheet_ohm or inter-routing via lacks r_via_ohm.
  bool require_resistance = true;
  std::optional<double> override_via_cap_ff;
  double plane_width_um = 100.0;     // Drawn reference plate width (um); scaled by hns into silicon
  double domain_half_width_um = 1000.0;
  std::vector<double> spacing_ratios{1.0, 1.5, 2.0, 3.0, 5.0, 8.0, 14.0};
  sfs::fdm::FDM2DConfig fdm_config = sfs::fdm::FDM2DConfig::balanced();
  int num_threads = 16;
};

struct PreRouteCapRow
{
  opencaptab::PlateCfg plate = opencaptab::PlateCfg::kOpen;
  double width_um = 0.0;
  double space_um = -1.0;  // < 0 denotes isolated wire (inf)
  double c_ground = 0.0;
  double c_below = 0.0;
  double c_above = 0.0;
  double c_lateral = 0.0;
};

struct PreRouteLayerTable
{
  std::string layer_name;
  std::vector<PreRouteCapRow> rows;
};

struct PreRouteCaptabData
{
  std::string process_name;
  double temp_c = 25.0;
  std::vector<opencaptab::MetalLayer> metals;
  std::vector<opencaptab::ViaLayer> vias;
  std::vector<PreRouteLayerTable> layer_tables;
};

struct PreRouteCaptabStats
{
  std::size_t total_rows = 0;
  std::size_t solved_patterns = 0;
  double elapsed_sec = 0.0;
  double max_residual = 0.0;
  double max_charge_closure = 0.0;
  double max_symmetry_err = 0.0;
  double max_conservation_err = 0.0;
};

}  // namespace ircx::field_solver
