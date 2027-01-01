// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <vector>

#include "FastSTA.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "synthesis/model/ClockBuildResult.hh"

namespace icts {

class Wrapper;
class Config;
class ScopedElectricalLimits;
struct ClockPropagationArc;
namespace clustering {
struct ClusterSynthInput;
struct ClusterSynthMetrics;
struct DriverAnchorPullStats;
}  // namespace clustering
class ClockPlacementCache;
struct SdcClockData;

struct ClockGateResizeBaseline
{
  struct Branch
  {
    std::string instance, master, input, output, net;
    Point<int> origin, input_offset, output_offset;
    CellOrientation orientation;
    bool inverted;
    std::vector<std::string> loads;
  };
  struct Connection
  {
    std::string clock, source, net;
    bool replaces_buffered = false;
    bool original_electrically_illegal = false;
    std::vector<std::string> roots;
    std::vector<Branch> branches;
  };
  std::map<std::string, Connection> originals;
  std::unordered_set<std::string> original_electrically_illegal;
  std::unique_ptr<Design> design;
  ClockLayout layout;
  ScopedFastStaContext routes;
};

struct ClockGateHoldCheck
{
  FastStaGateResizeTarget target;
  std::map<std::string, double> minimum_slack_ns;
};

namespace detail {

struct GatePriority
{
  std::string name;
  std::size_t fanout;
  std::int64_t hpwl_dbu;
};

void rankAndLimitGates(std::vector<GatePriority>& gates);
auto gateTimeBudgetExpired(std::size_t eligible, std::size_t evaluated, double elapsed_seconds) -> bool;

}  // namespace detail

class ClockGateResize
{
 public:
  struct Choices
  {
    PreexistingInstEdit edit;
    std::vector<std::string> masters;
  };

  static auto detachSynthesizedSubtree(Design& draft, Clock& owner, Net& root) -> std::map<std::string, std::vector<std::string>>;
  static auto restoreBaseline(Design& draft, ClockLayout& projection, const ClockGateResizeBaseline::Connection& plan) -> std::optional<std::string>;
  static auto restoreSources(Design& draft, ClockLayout& projection, const Design& original, const Wrapper& wrapper,
                             const std::unordered_set<std::string>& rejected, const ClockGateResizeBaseline* baseline = nullptr) -> bool;
  static auto prepare(Design& design, Wrapper& wrapper, std::span<const ClockPropagationArc> arcs) -> std::map<std::string, Choices>;
  static auto sizeSource(Design& design, Clock& clock, Wrapper& wrapper, ClockPlacementCache& placement, const Config& config, const FastSTA& sta,
                         FastStaContextId context, const Choices& choices, const ScopedElectricalLimits& limits, clustering::ClusterSynthInput& input,
                         clustering::ClusterSynthMetrics* metrics = nullptr, clustering::DriverAnchorPullStats* pulls = nullptr,
                         ClockGateResizeBaseline* baseline = nullptr) -> std::optional<ClockBuildResult>;

  using RouteCertification = std::function<bool(Design&, ClockLayout&, ScopedFastStaContext&, const std::unordered_set<std::string>&)>;
  using ResizeCertification = std::function<bool(Design&, ClockLayout&, ScopedFastStaContext&, const std::unordered_set<std::string>&, bool& modified)>;
  using SupplyPrecheck = std::function<bool(std::span<const PreexistingInstEdit>)>;
  using SupplyHeadroom = std::function<std::optional<double>(std::string_view)>;

  struct HoldVerificationInput
  {
    FastStaContextId source;
    const SdcClockData& constraints;
    const Design& design;
    const ClockLayout& layout;
    std::string_view clock_name;
    std::string_view net_name;
    std::span<const ClockGateHoldCheck> checks;
    std::optional<FastStaContextId> reusable_routes;
    ScopedFastStaContext* verified_timing = nullptr;
  };

  struct PathTrial
  {
    FastStaGateBatch batch;
    FastStaClockPathLimits limits;
  };
  static auto isResizeGate(const ClockPropagationArc& arc) -> bool;
  static auto run(Wrapper& wrapper, FastSTA& sta, FastStaContextId source, const SdcClockData& constraints, double skew_bound_ns, const std::string& clock_name,
                  const std::string& clock_net_name, std::unique_ptr<Design>& retained, ClockLayout& layout, ScopedFastStaContext& reusable_routes,
                  ClockGateResizeBaseline* fallback = nullptr, ClockPlacementCache* session_placement = nullptr, const RouteCertification& certify_bypass = {},
                  const std::unordered_set<std::string>& balancing_cells = {}, const ResizeCertification& certify_resize = {},
                  std::vector<ClockGateHoldCheck>* hold_checks = nullptr, const SupplyHeadroom& supply_headroom = {},
                  ScopedFastStaContext incumbent_timing = {}, const SupplyPrecheck& supply_precheck = {}, const FastStaGateBatch* reference = nullptr,
                  std::optional<PathTrial>* accepted_paths = nullptr) -> std::size_t;

  static auto verifyHold(FastSTA& sta, const HoldVerificationInput& input) -> bool;

  template <typename... Args>
  static auto verifyHold(FastSTA& sta, FastStaContextId source, Args&&... args) -> bool
  {
    static_assert(sizeof...(Args) == 7U || sizeof...(Args) == 8U);
    auto values = std::forward_as_tuple(std::forward<Args>(args)...);
    const HoldVerificationInput input{source,
                                      std::get<0>(values),
                                      std::get<1>(values),
                                      std::get<2>(values),
                                      std::get<3>(values),
                                      std::get<4>(values),
                                      std::get<5>(values),
                                      std::get<6>(values),
                                      [&]() -> ScopedFastStaContext* {
                                        if constexpr (sizeof...(Args) == 8U)
                                          return std::get<7>(values);
                                        return nullptr;
                                      }()};
    return verifyHold(sta, input);
  }
};

}  // namespace icts
