#pragma once

#include <optional>
#include <string>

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
};

}  // namespace ircx::itf
