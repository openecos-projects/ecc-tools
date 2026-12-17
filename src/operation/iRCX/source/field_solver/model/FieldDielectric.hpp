#pragma once

#include <string>

namespace ircx::field_solver {

struct FieldDielectric
{
  std::string name;
  double z0 = 0.0;
  double z1 = 0.0;
  double er = 1.0;

  double thickness() const noexcept { return z1 - z0; }
};

}  // namespace ircx::field_solver
