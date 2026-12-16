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
};

auto MakeDriverAnchors(std::span<const ClockLoad> loads, const RouteEstimator& routing) -> std::vector<DriverAnchor>;

auto EvaluateNet(const DriverTiming& driver, const NetParasitics& route, std::span<const ClockLoad> loads) -> std::optional<ArrivalWindow>;
auto EvaluateNet(const DriverTiming& early_driver, const DriverTiming& late_driver, const NetParasitics& route, std::span<const ClockLoad> loads,
                 std::optional<double> built_buffer_wire_slew_limit_ns = std::nullopt) -> std::optional<ArrivalWindow>;

class DriverPlacement
{
 public:
  DriverPlacement(const StageTimingModel& timing, const RouteEstimator& routing, const CellPlacementEnvironment& environment, const Point<int>& source,
                  double slew_limit_ns, const std::optional<std::vector<int32_t>>& source_layers = {});

  [[nodiscard]] auto select(std::span<const ClockLoad> loads, Polarity upstream_polarity) const -> std::optional<DriverChoice>;
  [[nodiscard]] auto selectAt(std::span<const ClockLoad> loads, Polarity upstream_polarity, const Point<int>& point) const -> std::optional<DriverChoice>;
  [[nodiscard]] auto selectRobustAt(std::span<const ClockLoad> loads, Polarity upstream_polarity, const Point<int>& point) const -> std::optional<DriverChoice>;
  [[nodiscard]] auto selectRepeaterAt(const ClockLoad& child, const Point<int>& point, double input_cap_limit_pf,
                                      SingleLoadFallback fallback = SingleLoadFallback::kAllow) const -> std::optional<DriverChoice>;
  [[nodiscard]] auto minSingleEntryCapFromSource() const -> std::optional<double>;

 private:
  enum class Selection
  {
    kLevel,
    kClosure,
  };

  [[nodiscard]] auto certify(const MasterTiming& master, const DriverAnchor& anchor, std::span<const ClockLoad> loads, Polarity polarity, std::size_t weight,
                             bool robust, bool enforce_trunk_slew = true) const -> std::optional<DriverChoice>;
  [[nodiscard]] auto selectFrom(std::span<const ClockLoad> loads, Polarity upstream_polarity, std::span<const DriverAnchor> anchors, Selection selection) const
      -> std::optional<DriverChoice>;
  [[nodiscard]] auto selectWithLimits(std::span<const ClockLoad> loads, Polarity upstream_polarity, std::span<const DriverAnchor> anchors, Selection selection,
                                      bool robust) const -> std::optional<DriverChoice>;
  [[nodiscard]] auto selectRepeater(const ClockLoad& child, const DriverAnchor& anchor, double input_cap_limit_pf, bool robust,
                                    bool enforce_trunk_slew = true) const -> std::optional<DriverChoice>;

  const StageTimingModel* _timing;
  std::vector<const MasterTiming*> _masters_by_area;
  const RouteEstimator* _routing;
  std::shared_ptr<const LocalLegalization::PreparedCellEnvironment> _environment;
  Point<int> _source;
  std::optional<std::vector<int32_t>> _source_layers;
  double _slew_limit_ns;
};

}  // namespace icts::clustering
