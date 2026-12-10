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

  [[nodiscard]] auto spread() const -> double { return max_ns - min_ns; }
};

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
};

auto physicallyCongruentLoad(const ClockLoad& a, const ClockLoad& b) -> bool;
auto MakeDriverAnchors(std::span<const ClockLoad> loads, const RouteEstimator& routing) -> std::vector<DriverAnchor>;
auto CellSpanDbu(const ClockCellGeometry& geometry) -> double;
auto TrunkCapReservePf(const RouteEstimator& routing, const ClockCellGeometry& geometry, std::span<const ClockLoad> loads,
                       const LocalLegalization::CellPlacement* parent = nullptr) -> double;

auto EvaluateNet(const DriverTiming& driver, const NetParasitics& route, std::span<const ClockLoad> loads) -> std::optional<ArrivalWindow>;
auto EvaluateNet(const DriverTiming& early_driver, const DriverTiming& late_driver, const NetParasitics& route, std::span<const ClockLoad> loads,
                 std::optional<double> built_buffer_wire_slew_limit_ns = std::nullopt, std::vector<ArrivalWindow>* child_delays = nullptr)
    -> std::optional<ArrivalWindow>;

class DriverPlacement
{
 public:
  enum class TrunkAnchors
  {
    kCentered,
    kSourceFacing,
  };

  enum class TrunkPull
  {
    kWireNeutral,
    kRecoverDepth,
  };

  DriverPlacement(const StageTimingModel& timing, const RouteEstimator& routing, const CellPlacementEnvironment& environment, const Point<int>& source,
                  double slew_limit_ns, const std::optional<std::vector<int32_t>>& source_layers = {}, TrunkAnchors trunk_anchors = TrunkAnchors::kCentered,
                  std::shared_ptr<const LocalLegalization::PreparedCellEnvironment> prepared = nullptr);

  [[nodiscard]] auto select(std::span<const ClockLoad> loads, Polarity upstream_polarity) const -> std::optional<DriverChoice>;
  [[nodiscard]] auto selectMerge(std::span<const ClockLoad> loads, Polarity upstream_polarity) const -> std::optional<DriverChoice>;
  [[nodiscard]] auto selectAt(std::span<const ClockLoad> loads, Polarity upstream_polarity, const Point<int>& point) const -> std::optional<DriverChoice>;
  [[nodiscard]] auto selectRobustAt(std::span<const ClockLoad> loads, Polarity upstream_polarity, const Point<int>& point) const -> std::optional<DriverChoice>;
  [[nodiscard]] auto withCertificationReuse() const -> DriverPlacement;
  [[nodiscard]] auto repositionRobustAt(const DriverChoice& driver, std::span<const ClockLoad> loads, const Point<int>& point,
                                        std::vector<ArrivalWindow>* child_delays = nullptr, const DriverChoice* other_legal_pose = nullptr) const
      -> std::optional<DriverChoice>;
  [[nodiscard]] auto pullTrunkWithinLoads(const DriverChoice& current, std::span<const ClockLoad> loads, double target_skew_ns) const
      -> std::optional<DriverChoice>;
  [[nodiscard]] auto pullTrunkTowardSource(const DriverChoice& current, std::span<const ClockLoad> loads, double target_skew_ns, double min_step_dbu,
                                           TrunkPull objective = TrunkPull::kWireNeutral, double max_pull_dbu = std::numeric_limits<double>::infinity()) const
      -> std::optional<DriverChoice>;
  [[nodiscard]] auto selectRepeaterAt(const ClockLoad& child, const Point<int>& point, double input_cap_limit_pf,
                                      SingleLoadFallback fallback = SingleLoadFallback::kAllow, const MasterTiming* required_master = nullptr) const
      -> std::optional<DriverChoice>;
  [[nodiscard]] auto recertifyAt(const DriverChoice& current, const MasterTiming& master, std::span<const ClockLoad> loads) const
      -> std::optional<DriverChoice>;
  [[nodiscard]] auto minSingleEntryCapFromSource() const -> std::optional<double>;
  [[nodiscard]] auto source() const -> const Point<int>& { return _source; }
  [[nodiscard]] auto sourceDistanceUm(const ClockLoad& load) const -> double;

 private:
  enum class Selection
  {
    kLocal,
    kLevel,
    kClosure,
    kMerge,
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
                                      bool robust) const -> std::optional<DriverChoice>;
  [[nodiscard]] auto selectRepeater(const ClockLoad& child, const DriverAnchor& anchor, double input_cap_limit_pf, bool robust, bool enforce_trunk_slew,
                                    const MasterTiming* required_master) const -> std::optional<DriverChoice>;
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
  std::uint64_t _placement_revision;
};

auto LoadBounds(std::span<const ClockLoad> loads) -> Rect<int>;

}  // namespace icts::clustering
