// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "design/Clock.hh"

namespace icts {
class Design;

struct BoundaryRegionPlan
{
  std::vector<ClockPropagationArc> arcs;
  std::unordered_map<const Pin*, std::string> suffixes;
  std::vector<std::size_t> parent;
  std::vector<std::size_t> remaining_children;
  std::vector<std::size_t> ready;
  std::size_t no_parent = 0U;
};

auto makeBoundaryRegionPlan(Clock& clock, Design& design) -> std::optional<BoundaryRegionPlan>;
auto collectBoundaryRegion(Clock& owner, Clock& region, const ClockPropagationArc& stage, std::string suffix) -> bool;
}  // namespace icts
