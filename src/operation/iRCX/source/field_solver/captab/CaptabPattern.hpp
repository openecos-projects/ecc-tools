#pragma once

#include <string>
#include <vector>

#include "sfs/fdm/FDMConfig.hpp"

namespace ircx::field_solver {

struct CaptabOptions
{
  double plane_width_um = 100.0;
  std::vector<double> spacing_ratios{
      1.0, 1.5, 2.0, 2.5, 3.0, 3.5, 4.0, 4.5, 5.0, 6.0, 8.0, 10.0, 12.0, 24.0, 48.0, 96.0, 192.0};
  sfs::fdm::FDM2DConfig fdm_config = sfs::fdm::FDM2DConfig::balanced();
  int num_threads = 16;

  // Convert table header width, gap axes, and fF/um entries from silicon space to LEF/DEF drawn space
  // when HALF_NODE_SCALE_FACTOR != 1.0 so CapExtractor (which queries drawn dims and multiplies by
  // drawn wire length) reproduces exact post-shrink silicon capacitance.
  bool apply_half_node_scale = true;
  bool nominal_width_is_drawn = false;
  // Emit 7-column directional PatternGrid rows (ground_low, ground_high summing to ground).
  bool directional_ground = false;
};

struct CaptabRowResult
{
  double left_gap = -1.0;
  double right_gap = -1.0;
  double ground = 0.0;
  double left = 0.0;
  double right = 0.0;
  bool has_directional_ground = false;
  double ground_low = 0.0;
  double ground_high = 0.0;
};

struct CaptabSection
{
  std::string master_layer;
  std::string below_layer;
  std::string above_layer;
  double width = 0.0;
  std::vector<CaptabRowResult> rows;
};

}  // namespace ircx::field_solver
