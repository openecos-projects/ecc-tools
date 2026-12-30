#pragma once

#include <cstdint>
#include <string>

namespace ircx::field_solver {

struct FieldLayer
{
  std::string design_name;
  std::string process_name;
  int32_t design_layer_idx = -1;
  double wmin = 0.0;             // Post-shrink silicon minimum width (um)
  double smin = 0.0;             // Post-shrink silicon minimum spacing (um)
  double nominal_width = 0.0;    // Characterized silicon width (um; defaults to wmin)
  double z0 = 0.0;               // Bottom elevation above substrate (um)
  double z1 = 0.0;               // Top elevation above substrate (um)
  double side_tangent = 0.0;     // Damascene trench sidewall slope
  double capacitive_etch = 0.0;  // Scalar per-sidewall capacitive etch (um)

  double thickness() const noexcept { return z1 - z0; }
};

struct FieldViaLayer
{
  std::string design_name;
  std::string process_name;
  std::string lower_process_name;
  std::string upper_process_name;
  int32_t design_layer_idx = -1;
  double z0 = 0.0;  // Bottom elevation (um)
  double z1 = 0.0;  // Top elevation (um)

  double height() const noexcept { return z1 - z0; }
};

}  // namespace ircx::field_solver
