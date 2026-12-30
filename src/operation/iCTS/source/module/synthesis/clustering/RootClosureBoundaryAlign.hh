// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
// ***************************************************************************************
#pragma once

#include <algorithm>

#include "ClusterSynthesizer.hh"

namespace icts::clustering {

template <typename Window>
inline auto BoundarySkew(const Window& window) -> double
{
  return window.arrival_max_ns - window.arrival_min_ns;
}

template <typename Current, typename Candidate>
inline auto BoundaryWithinSkewBudget(const Current& current, const Candidate& candidate, double target_skew_ns) -> bool
{
  const auto delay_gain = std::max(0.0, current.arrival_max_ns - candidate.arrival_max_ns);
  return BoundarySkew(candidate) <= std::max(BoundarySkew(current), target_skew_ns) + delay_gain;
}

auto BoundaryDriverLegal(const FastStaLibertyCell* cell, const DriverTiming& driver, double slew_limit, const ElectricalEdgeLimits& electrical = {}) -> bool;
auto BoundaryNeedsSeparateEarlyTiming(const SourceTiming& source) -> bool;
auto BoundarySourceHopLegal(const ClusterSynthInput& input, const ClockLoad& load, double physical_cap_pf, double timing_cap_pf, double elmore_ns,
                            std::size_t legs) -> bool;

}  // namespace icts::clustering
