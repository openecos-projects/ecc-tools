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
 * @file StageTimingModel.hh
 * @brief Liberty reference-slew calibration and per-net NLDM timing.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <vector>

#include "FastSTATypes.hh"
#include "constraints/ElectricalLimits.hh"
#include "design/CellPlacement.hh"
#include "liberty_model/FastSTALibertyModel.hh"
#include "wire/ClockRouteSegmentRC.hh"

namespace icts {

struct FastStaPiModel;

struct DriverMaster
{
  FastStaLibertyCell liberty;
  ClockCellGeometry geometry;
  std::optional<std::vector<int32_t>> input_layers = std::nullopt;
  std::optional<std::vector<int32_t>> output_layers = std::nullopt;
  ClockPinElectricalLimits input_limits{};
  ClockPinElectricalLimits output_limits{};
};

struct LibraryStageTiming
{
  double median_load_pf;
  double median_slew_ns;
  double median_delay_ns;
  double fastest_delay_ns;
  double robust_slew_limit_ns;
  double unit_buffer_delay_ns = 0.0;
};

auto MeasureLibraryStageTiming(std::span<const DriverMaster> masters, double cap_limit_pf, double slew_limit_ns, const ClockRouteSegmentRc* rc = nullptr)
    -> std::optional<LibraryStageTiming>;

struct NetParasitics
{
  double wirelength_um = 0.0;
  double physical_load_pf = 0.0;
  double timing_load_pf = 0.0;
  std::vector<double> elmore_ns;
  // Additional physical coupling if all neighboring tracks along this route are occupied.
  ClockWireCoupling remaining_coupling{};
  double via_cap_pf = 0.0;
  double occupied_sidewall_cap_pf = 0.0;
  double detailed_route_reserve_pf = 0.0;
  double macro_escape_reserve_pf = 0.0;
  double exterior_route_reserve_pf = 0.0;
  double promoted_exterior_load_pf = 0.0;
  double preferred_run_cap_pf = 0.0;
  double preferred_wire_cap_pf = 0.0;
  double receiver_cap_pf = 0.0;
  double dense_drop_reserve_pf = 0.0;
  double competing_access_reserve_pf = 0.0;
  double terminal_escape_cap_pf = 0.0;
  double access_detour_reserve_pf = 0.0;
  double terminal_detour_reserve_pf = 0.0;
  [[nodiscard]] auto fullTrackLoadPf() const -> double { return physical_load_pf + remaining_coupling.physicalPf(); }
  [[nodiscard]] auto projectedTrunkLoadPf(double receiver_cap_pf, double span_um, double cap_limit_pf) const -> double;
};

using EdgeValues = std::array<double, 2U>;  // rise, fall

struct SlewEnvelopePoint
{
  double load_pf;
  EdgeValues min_ns;
  EdgeValues max_ns;
};

struct MasterTiming
{
  DriverMaster driver;
  double intercept_ns = 0.0;
  double slope_ns_per_pf = 0.0;
  double safe_cap_pf = 0.0;
  double hard_cap_pf = 0.0;
  // Self-consistent NLDM input/output slew at the safe operating load.
  double safe_slew_ns = 0.0;
  // Hard receiver transition limit, bounded by the characterized input axis.
  double safe_input_slew_ns = 0.0;
  double safe_wirelength_um = 0.0;
  // Bounds over every admissible input slew, sampled at all output-load knots.
  std::vector<SlewEnvelopePoint> slew_envelope;
  // Trunks must sustain repeated propagation. Terminals need just one
  // transfer from a legal upstream slew into a fixed receiver.
  double terminal_cap_pf = 0.0;
  double terminal_slew_ns = 0.0;
  double terminal_wirelength_um = 0.0;
  double access_pf = 0.0;
  double terminal_stack_pf = 0.0;
  double transition_budget_ns = 0.0;

  [[nodiscard]] auto reservesAccess() const -> bool { return transition_budget_ns > 0.0; }
  [[nodiscard]] auto loadLimitPf(bool leaf) const -> double { return leaf && reservesAccess() ? terminal_cap_pf : safe_cap_pf; }
  [[nodiscard]] auto wireLimitUm(bool leaf) const -> double { return leaf && reservesAccess() ? terminal_wirelength_um : safe_wirelength_um; }
  [[nodiscard]] auto slewLimitNs(bool leaf) const -> double { return leaf && reservesAccess() ? terminal_slew_ns : safe_slew_ns; }
  [[nodiscard]] auto operatingLimitNs(bool leaf) const -> double { return leaf && reservesAccess() ? terminal_slew_ns : transition_budget_ns; }
  [[nodiscard]] auto accessReservePf(std::size_t terminal_drops) const -> double
  {
    // Only the driver can move on a leaf net. Pin geometry already
    // includes the receiver row. Count only missing terminal vias.
    if (terminal_drops == 0U)
      return access_pf;
    const double one_way = access_pf / 2.0;
    // Without resolved pin layers a transition-limited driver must also
    // survive a lateral escape returning to the original track. Only the
    // horizontal/vertical run returns. Each stack is still counted once.
    const double escape = terminal_stack_pf > 0.0 && terminal_cap_pf < hard_cap_pf ? one_way - terminal_stack_pf : 0.0;
    return one_way + escape + terminal_drops * terminal_stack_pf;
  }
  [[nodiscard]] auto operatingLoadPf(const NetParasitics& route, double projected_pf, std::size_t terminal_drops) const -> double;

  [[nodiscard]] auto worstOutputSlew(double load_pf) const -> std::optional<EdgeValues>;
  [[nodiscard]] auto constrainInputSlew(double load_pf, const EdgeValues& output_limits) const -> std::optional<EdgeValues>;

  [[nodiscard]] auto delay(double cap_pf) const -> double { return intercept_ns + slope_ns_per_pf * cap_pf; }
};

struct DriverTiming
{
  EdgeValues delay_ns{};
  EdgeValues slew_ns{};
  // Electrical checking includes arcs that did not win the arrival comparison.
  EdgeValues worst_slew_ns = slew_ns;

  [[nodiscard]] auto acceptsSlew(const ElectricalEdgeLimits& limits, double fallback) const -> bool
  {
    return worst_slew_ns[0] <= std::min(fallback, limits[0].value_or(fallback)) && worst_slew_ns[1] <= std::min(fallback, limits[1].value_or(fallback));
  }
};

struct ChildTiming
{
  EdgeValues delay_ns{};
  EdgeValues slew_ns{};
  EdgeValues worst_slew_ns{};
};

// Budget one stage's operating slew for wire degradation. The receiver's
// electrical limit independently bounds the total slew at its input.
[[nodiscard]] constexpr auto RobustTrunkWireSlewLimit(double stage_slew_ns) -> double
{
  return stage_slew_ns;
}

class StageTimingModel;

struct BalancingWorkpoint
{
  const MasterTiming* master;
  double wirelength_um;
  double delay_ns;
};

auto BalancingWorkpoints(const StageTimingModel& timing, const ClockRouteSegmentRc& rc, double full_track_cap_per_um, double slew_limit_ns,
                         bool use_settled_waveform = true) -> std::vector<BalancingWorkpoint>;
auto BalancingAnchors(const Point<int>& source, const Point<int>& sink, std::size_t stages, double reach_dbu, double direction) -> std::vector<Point<int>>;

class StageTimingModel
{
 public:
  static auto calibrate(std::span<const DriverMaster> drivers, const ClockRouteSegmentRc& rc, double cap_limit_pf, double slew_limit_ns,
                        std::optional<double> design_slew_ns = std::nullopt) -> std::optional<StageTimingModel>;
  static auto calibrateTopology(std::span<const DriverMaster> drivers, const ClockRouteSegmentRc& rc, double cap_limit_pf, double slew_limit_ns,
                                std::optional<double> design_slew_ns = std::nullopt) -> std::optional<StageTimingModel>;

  [[nodiscard]] auto referenceSlew() const -> EdgeValues { return {_reference_slew_ns, _reference_slew_ns}; }
  [[nodiscard]] auto reservesAccess() const -> bool { return _station_span_um > 0.0; }
  [[nodiscard]] auto robustSlewLimit() const -> double { return _robust_slew_limit_ns; }
  [[nodiscard]] auto stageDelay() const -> double { return _stage_delay_ns; }
  [[nodiscard]] auto bufferedDelayPerUm() const -> double { return _buffered_delay_ns_per_um; }
  [[nodiscard]] auto masters() const -> const std::vector<MasterTiming>& { return _masters; }

  [[nodiscard]] auto characterize(const DriverMaster& driver, const ClockRouteSegmentRc& rc, double cap_limit_pf, double slew_limit_ns) const
      -> std::optional<MasterTiming>;
  [[nodiscard]] auto unbufferedPortCapLimit(double source_cap_pf) const -> double;
  static auto evaluateDriver(const FastStaLibertyCell& cell, const EdgeValues& input_slew_ns, double output_load_pf, FastStaAnalysisKind analysis)
      -> std::optional<DriverTiming>;
  static auto projectedDriverSlew(const FastStaLibertyCell& cell, const EdgeValues& input_slew_ns, const FastStaPiModel& pi, double nominal_pf,
                                  double projected_pf, FastStaAnalysisKind analysis) -> std::optional<EdgeValues>;
  static auto projectedTransition(double distributed_ns, double nominal_ns, double projected_ns) -> double;
  static auto evaluateChild(const DriverTiming& driver, double elmore_ns, const FastStaLibertyCell* receiver) -> ChildTiming;

 private:
  static auto calibrateWithStage(std::span<const DriverMaster> drivers, const ClockRouteSegmentRc& rc, double cap_limit_pf, double slew_limit_ns,
                                 const std::optional<LibraryStageTiming>& stage, double design_slew_ns) -> std::optional<StageTimingModel>;
  double _station_span_um = 0.0;
  double _reference_slew_ns = 0.0;
  double _robust_slew_limit_ns = 0.0;
  double _stage_delay_ns = 0.0;
  double _buffered_delay_ns_per_um = 0.0;
  std::vector<MasterTiming> _masters;
};

}  // namespace icts
