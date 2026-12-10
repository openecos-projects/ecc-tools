// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <memory>
#include <string>

#include "FastSTA.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"

namespace icts {

class Wrapper;
class ClockPlacementCache;
struct SdcClockData;

struct ClockGateResizeBaseline
{
  std::unique_ptr<Design> design;
  ClockLayout layout;
  ScopedFastStaContext routes;
};

class ClockGateResize
{
 public:
  static auto run(Wrapper& wrapper, FastSTA& sta, FastStaContextId source, const SdcClockData& constraints, double skew_bound_ns, const std::string& clock_name,
                  const std::string& clock_net_name, std::unique_ptr<Design>& retained, ClockLayout& layout, ScopedFastStaContext& reusable_routes,
                  ClockGateResizeBaseline* fallback = nullptr, ClockPlacementCache* session_placement = nullptr) -> std::size_t;
};

}  // namespace icts
