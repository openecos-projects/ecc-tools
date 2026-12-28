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
/**
 * @file DriverPlacement.hh
 * @brief Discrete, row-legal driver placement and sizing on FLUTE routes.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "routing/legalization/LocalLegalization.hh"
#include "synthesis/model/ClockLoad.hh"
#include "synthesis/model/RouteEstimator.hh"
#include "synthesis/model/StageTimingModel.hh"

namespace icts::clustering {

enum class AnchorKind
{
  kMedian,
  kExplicit,
  kLateWeighted,
  kMacroEscape,
  kSourceFacing,
};

enum class SingleLoadFallback
{
  kDisallow,
  kAllowTrunkWireSlew,
  kAllow,
};

struct DriverAnchor
{
  AnchorKind kind;
  Point<int> point;
};

struct ArrivalWindow
{
  double min_ns = 0.0;
  double max_ns = 0.0;
  EdgeArrivalWindow late;

  [[nodiscard]] auto spread() const -> double { return max_ns - min_ns; }
};

auto IncludeRoutedArrival(ArrivalWindow& window, const ArrivalWindow& delay, const ClockLoad& load, bool inverts) -> void;

struct DriverChoice
{
  const MasterTiming* master;
  LocalLegalization::CellPlacement placement;
  AnchorKind anchor;
  ClockLoad load;
  Point<int> output;
  NetParasitics route;
  double score_ns;
  std::size_t pin_access_detours;
  std::uint64_t placement_revision = 0;
  bool safe_output_slew = false;
};

auto physicallyCongruentLoad(const ClockLoad& a, const ClockLoad& b) -> bool;
auto MakeDriverAnchors(std::span<const ClockLoad> loads, const RouteEstimator& routing) -> std::vector<DriverAnchor>;
auto CellSpanDbu(const ClockCellGeometry& geometry) -> double;
auto TrunkCapReservePf(const RouteEstimator& routing, const ClockCellGeometry& geometry, std::span<const ClockLoad> loads,
                       const LocalLegalization::CellPlacement* parent = nullptr) -> double;

auto EvaluateNet(const DriverTiming& driver, const NetParasitics& route, std::span<const ClockLoad> loads) -> std::optional<ArrivalWindow>;
auto EvaluateNet(const DriverTiming& early_driver, const DriverTiming& late_driver, const NetParasitics& route, std::span<const ClockLoad> loads,
                 std::optional<double> built_buffer_wire_slew_limit_ns = std::nullopt, std::vector<ArrivalWindow>* child_delays = nullptr, bool inverts = false)
    -> std::optional<ArrivalWindow>;

class DriverPlacement
{
 public:
  enum class TrunkAccess
  {
    kPinAccess,
    kPromotedPartition,
    kPromotedDirections,
    kPromotedReach,
    kDepthReach,
  };

  [[nodiscard]] auto usesPromotedTrunkAccess() const -> bool { return _trunk_access == TrunkAccess::kPromotedDirections; }
  [[nodiscard]] auto pricesPromotedPartitions() const -> bool { return _trunk_access == TrunkAccess::kPromotedPartition; }
  [[nodiscard]] auto usesPromotedReach() const -> bool { return _trunk_access == TrunkAccess::kPromotedReach; }
  [[nodiscard]] auto blocksTrunkAccessMove(const Point<int>& from, const Point<int>& to) const -> bool
  {
    return !usesPromotedReach() && (usesPromotedTrunkAccess() ? _routing->blocksTrunkAccessMove(from, to) : _routing->blocksPinAccessMove(from, to));
  }
  [[nodiscard]] auto trunkAccessTarget(const Point<int>& from, const Point<int>& to) const -> Point<int>
  {
    return usesPromotedTrunkAccess() ? _routing->trunkAccessTarget(from, to) : to;
  }

  enum class TrunkAnchors
  {
    kCentered,
    kSourceFacing,
  };

  enum class TrunkSizing
  {
    kMinimumArea,
    kLongReach,
  };

  enum class TrunkPull
  {
    kWireNeutral,
    kRecoverDepth,
    kRadialDeficit,
  };

  enum class ExteriorPull
  {
    kUnrestricted,
    kBoundedLeaves,
    kBoundedLeavesAndTrunks,
  };

  DriverPlacement(const StageTimingModel& timing, const RouteEstimator& routing, const CellPlacementEnvironment& environment, const Point<int>& source,
                  double slew_limit_ns, const std::optional<std::vector<int32_t>>& source_layers = {}, TrunkAnchors trunk_anchors = TrunkAnchors::kCentered,
                  std::shared_ptr<const LocalLegalization::PreparedCellEnvironment> prepared = nullptr,
                  ExteriorPull exterior_pull = ExteriorPull::kUnrestricted, bool independent_route = false, TrunkAccess trunk_access = TrunkAccess::kPinAccess,
                  TrunkSizing trunk_sizing = TrunkSizing::kMinimumArea);

  [[nodiscard]] auto select(std::span<const ClockLoad> loads, Polarity upstream_polarity, bool pack = false) const -> std::optional<DriverChoice>;
  [[nodiscard]] auto selectIrreducibleSingleTerminal(const ClockLoad& load, Polarity upstream_polarity) const -> std::optional<DriverChoice>;
  [[nodiscard]] auto selectDepthDriver(std::span<const ClockLoad> loads, Polarity upstream_polarity) const -> std::optional<DriverChoice>;
  [[nodiscard]] auto selectRadialAt(std::span<const ClockLoad> loads, Polarity upstream_polarity, const Point<int>& point, double area_price,
                                    double input_cap_price) const -> std::optional<DriverChoice>;
  [[nodiscard]] auto selectMerge(std::span<const ClockLoad> loads, Polarity upstream_polarity, std::optional<double> replacement_area = std::nullopt) const
      -> std::optional<DriverChoice>;
  [[nodiscard]] auto selectMergeAt(std::span<const ClockLoad> loads, Polarity upstream_polarity, const Point<int>& point) const -> std::optional<DriverChoice>;
  [[nodiscard]] auto selectAt(std::span<const ClockLoad> loads, Polarity upstream_polarity, const Point<int>& point, bool allow_hard_trunk = false) const
      -> std::optional<DriverChoice>;
  [[nodiscard]] auto selectRobustAt(std::span<const ClockLoad> loads, Polarity upstream_polarity, const Point<int>& point) const -> std::optional<DriverChoice>;
  [[nodiscard]] auto withCertificationReuse() const -> DriverPlacement;
  [[nodiscard]] auto withoutCertificationReuse() const -> DriverPlacement;
  [[nodiscard]] auto repositionRobustAt(const DriverChoice& driver, std::span<const ClockLoad> loads, const Point<int>& point,
                                        std::vector<ArrivalWindow>* child_delays = nullptr, const DriverChoice* other_legal_pose = nullptr) const
      -> std::optional<DriverChoice>;
  [[nodiscard]] auto routedStageDelays(const DriverChoice& driver, std::span<const ClockLoad> loads) const -> std::vector<ArrivalWindow>;
  [[nodiscard]] auto pullTrunkWithinLoads(const DriverChoice& current, std::span<const ClockLoad> loads, double target_skew_ns) const
      -> std::optional<DriverChoice>;
  [[nodiscard]] auto pullTrunkTowardSource(const DriverChoice& current, std::span<const ClockLoad> loads, double target_skew_ns, double min_step_dbu,
                                           TrunkPull objective = TrunkPull::kWireNeutral, double max_pull_dbu = std::numeric_limits<double>::infinity(),
                                           std::optional<ArrivalWindow> arrival_window = std::nullopt) const -> std::optional<DriverChoice>;
  [[nodiscard]] auto selectRepeaterAt(const ClockLoad& child, const Point<int>& point, double input_cap_limit_pf,
                                      SingleLoadFallback fallback = SingleLoadFallback::kAllow, const MasterTiming* required_master = nullptr,
                                      bool optimize_delay = false) const -> std::optional<DriverChoice>;
  struct SingleEntrySourceCap
  {
    double actual_pf = 0.0;
    double full_track_pf = 0.0;
  };

  [[nodiscard]] auto minSingleEntryCapFromSource() const -> std::optional<double>;
  [[nodiscard]] auto minSingleEntrySourceCap(const std::shared_ptr<const LocalLegalization::PreparedCellEnvironment>& placement_override = nullptr,
                                             double cap_limit_pf = 0.0, bool independent_routes = false) const -> std::optional<SingleEntrySourceCap>;
  [[nodiscard]] auto recertifyAt(const DriverChoice& current, const MasterTiming& master, std::span<const ClockLoad> loads) const
      -> std::optional<DriverChoice>;
  [[nodiscard]] auto exteriorPull() const -> ExteriorPull { return _exterior_pull; }
  [[nodiscard]] auto source() const -> const Point<int>& { return _source; }
  [[nodiscard]] auto needsLongTrunk() const -> bool { return _trunk_sizing == TrunkSizing::kLongReach; }
  [[nodiscard]] auto sourceDistanceUm(const ClockLoad& load) const -> double;

 private:
  enum class Selection
  {
    kLocal,
    kLevel,
    kPack,
    kClosure,
    kMerge,
    kContraction,
    kDepth,
  };

  struct PinAccess
  {
    std::optional<bool> fixed_sink_detour;
    std::optional<std::size_t> built_buffer_detours;
  };
  using PinAccessCache = std::map<std::pair<int, int>, PinAccess>;

  [[nodiscard]] auto certify(const MasterTiming& master, const DriverAnchor& anchor, std::span<const ClockLoad> loads, Polarity polarity, std::size_t weight,
                             bool robust, bool enforce_trunk_slew = true, PinAccessCache* access_cache = nullptr,
                             std::vector<ArrivalWindow>* child_delays = nullptr) const -> std::optional<DriverChoice>;
  [[nodiscard]] auto certifyUncached(const MasterTiming& master, const DriverAnchor& anchor, std::span<const ClockLoad> loads, Polarity polarity,
                                     std::size_t weight, bool robust, bool enforce_trunk_slew, PinAccessCache* access_cache,
                                     std::vector<ArrivalWindow>* child_delays) const -> std::optional<DriverChoice>;
  [[nodiscard]] auto selectFrom(std::span<const ClockLoad> loads, Polarity upstream_polarity, std::span<const DriverAnchor> anchors, Selection selection) const
      -> std::optional<DriverChoice>;
  [[nodiscard]] auto selectWithLimits(std::span<const ClockLoad> loads, Polarity upstream_polarity, std::span<const DriverAnchor> anchors, Selection selection,
                                      bool robust, double max_area = std::numeric_limits<double>::infinity()) const -> std::optional<DriverChoice>;
  [[nodiscard]] auto selectRepeater(const ClockLoad& child, const DriverAnchor& anchor, double input_cap_limit_pf, bool robust, bool enforce_trunk_slew,
                                    const MasterTiming* required_master, bool optimize_delay) const -> std::optional<DriverChoice>;
  [[nodiscard]] auto placeAnchor(const DriverAnchor& anchor, const ClockCellGeometry& geometry) const -> const std::optional<LocalLegalization::CellPlacement>&;

  struct CertificationCache;
  std::shared_ptr<CertificationCache> _certifications;
  const StageTimingModel* _timing;
  std::vector<const MasterTiming*> _masters_by_area;
  const RouteEstimator* _routing;
  std::shared_ptr<const LocalLegalization::PreparedCellEnvironment> _environment;
  Point<int> _source;
  std::optional<std::vector<int32_t>> _source_layers;
  double _slew_limit_ns;
  TrunkAnchors _trunk_anchors;
  ExteriorPull _exterior_pull;
  bool _independent_route;
  TrunkAccess _trunk_access;
  TrunkSizing _trunk_sizing;
  std::uint64_t _placement_revision;
};

auto LoadBounds(std::span<const ClockLoad> loads) -> Rect<int>;

}  // namespace icts::clustering
