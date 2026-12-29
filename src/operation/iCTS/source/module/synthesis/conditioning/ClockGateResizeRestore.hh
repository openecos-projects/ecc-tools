// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <optional>
#include <string>

#include "ClockGateResize.hh"

namespace icts {
namespace detail {

auto shouldRestoreBufferedBaseline(bool replaces_buffered, bool original_electrically_illegal, bool root_present, std::optional<double> max_cap_pf,
                                   double load_cap_pf) -> bool;

}  // namespace detail
}  // namespace icts
