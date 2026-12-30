// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <stdexcept>

namespace ista::sdc {

inline constexpr const char* kErrorDomain = "ISTA";

// Preserve the failure category until the Tcl command boundary.
struct EmptySelection : std::invalid_argument
{
  static constexpr const char* code = "EMPTY_MATCH";
  using std::invalid_argument::invalid_argument;
};

struct InvalidOption : std::invalid_argument
{
  static constexpr const char* code = "OPTION_UNSUPPORTED";
  using std::invalid_argument::invalid_argument;
};
}  // namespace ista::sdc
