// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "design/Clock.hh"

namespace icts {
class Design;

struct BoundaryRegionPlan
{
  std::vector<ClockPropagationArc> arcs;
  std::unordered_map<const Pin*, std::string> suffixes;
  std::unordered_set<const Net*> region_output_nets;
  std::unordered_set<const Pin*> region_output_pins;
  std::vector<std::size_t> parent;
  std::vector<std::size_t> remaining_children;
  std::vector<std::size_t> ready;
  std::size_t no_parent = 0U;
};

auto makeBoundaryRegionPlan(Clock& clock, Design& design, const std::function<bool(const ClockPropagationArc&)>& extra_boundary = {})
    -> std::optional<BoundaryRegionPlan>;
auto collectBoundaryRegion(Clock& owner, Clock& region, const ClockPropagationArc& stage, std::string suffix,
                           const std::unordered_set<const Pin*>* region_output_pins = nullptr) -> bool;
}  // namespace icts
