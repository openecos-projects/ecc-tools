// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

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

struct ClockGateHoldCheck
{
  FastStaGateResizeTarget target;
  std::map<std::string, double> minimum_slack_ns;
};

class ClockGateResize
{
 public:
  using RouteCertification = std::function<bool(Design&, ClockLayout&, ScopedFastStaContext&, const std::unordered_set<std::string>&)>;
  using ResizeCertification = std::function<bool(Design&, ClockLayout&, ScopedFastStaContext&, const std::unordered_set<std::string>&, bool& modified)>;
  using SupplyPrecheck = std::function<bool(std::span<const PreexistingInstEdit>)>;
  using SupplyHeadroom = std::function<std::optional<double>(std::string_view)>;

  static auto run(Wrapper& wrapper, FastSTA& sta, FastStaContextId source, const SdcClockData& constraints, double skew_bound_ns, const std::string& clock_name,
                  const std::string& clock_net_name, std::unique_ptr<Design>& retained, ClockLayout& layout, ScopedFastStaContext& reusable_routes,
                  ClockGateResizeBaseline* fallback = nullptr, ClockPlacementCache* session_placement = nullptr, const RouteCertification& certify_bypass = {},
                  const std::unordered_set<std::string>& balancing_cells = {}, const ResizeCertification& certify_resize = {},
                  std::vector<ClockGateHoldCheck>* hold_checks = nullptr, std::optional<FastStaClockPathLimits>* retained_paths = nullptr,
                  const SupplyHeadroom& supply_headroom = {}, ScopedFastStaContext incumbent_timing = {}, const SupplyPrecheck& supply_precheck = {})
      -> std::size_t;

  static auto verifyHold(FastSTA& sta, FastStaContextId source, const SdcClockData& constraints, const Design& design, const ClockLayout& layout,
                         const std::string& clock_name, const std::string& net_name, std::span<const ClockGateHoldCheck> checks,
                         std::optional<FastStaContextId> reusable_routes, ScopedFastStaContext* verified_timing = nullptr) -> bool;
};

}  // namespace icts
