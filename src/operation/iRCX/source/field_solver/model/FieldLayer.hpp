#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace ircx::field_solver {

struct FieldReferencePlane
{
  std::string process_name;
  double z0 = 0.0;  // Bottom elevation above substrate (um)
  double z1 = 0.0;  // Top elevation above substrate (um)

  double thickness() const noexcept { return z1 - z0; }
};

struct FieldLayer
{
  std::string design_name;
  std::string process_name;
  int32_t design_layer_idx = -1;
  double wmin = 0.0;                     // Post-shrink silicon minimum width (um)
  double smin = 0.0;                     // Post-shrink silicon minimum spacing (um)
  double nominal_width = 0.0;            // Characterized width (um; defaults to silicon wmin)
  double z0 = 0.0;                       // Bottom elevation above substrate (um)
  double z1 = 0.0;                       // Top elevation above substrate (um)
  double side_tangent = 0.0;             // Damascene trench sidewall slope
  double capacitive_etch = 0.0;          // Scalar per-sidewall capacitive etch (um, silicon)
  double resistive_etch = 0.0;           // Scalar per-sidewall resistive etch (um, silicon)
  std::optional<double> r_sheet_ohm;     // Reference sheet resistance (ohm/sq) when resolved
  double crt1 = 0.0;                     // Linear resistance temperature coefficient (1/C)
  double crt2 = 0.0;                     // Quadratic resistance temperature coefficient (1/C^2)

  double thickness() const noexcept { return z1 - z0; }

  FieldReferencePlane asReferencePlane() const { return {process_name, z0, z1}; }
};

struct FieldViaLayer
{
  std::string design_name;
  std::string process_name;
  std::string lower_process_name;
  std::string upper_process_name;
  int32_t design_layer_idx = -1;
  double z0 = 0.0;                    // Bottom elevation (um)
  double z1 = 0.0;                    // Top elevation (um)
  std::optional<double> r_via_ohm;    // Reference single-cut resistance (ohm) when resolved
  double area_um2 = 0.0;              // Reference physical cut area (um^2)
  double crt1 = 0.0;                  // Linear resistance temperature coefficient (1/C)
  double crt2 = 0.0;                  // Quadratic resistance temperature coefficient (1/C^2)
  bool is_inter_routing = false;      // True iff both endpoints are routing metal layers
  bool mapped_in_design = true;       // True iff present in design layer map (or unmapped mode)

  double height() const noexcept { return z1 - z0; }
};

}  // namespace ircx::field_solver
