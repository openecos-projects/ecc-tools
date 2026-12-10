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
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "FastSTATypes.hh"
#include "constraints/ElectricalLimits.hh"
#include "design/CellPlacement.hh"
#include "liberty_model/FastSTALibertyModel.hh"
#include "wire/ClockRouteSegmentRC.hh"

namespace icts {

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
  [[nodiscard]] auto fullTrackLoadPf() const -> double { return physical_load_pf + remaining_coupling.physicalPf(); }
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

class StageTimingModel
{
 public:
  static auto calibrate(std::span<const DriverMaster> drivers, const ClockRouteSegmentRc& rc, double cap_limit_pf, double slew_limit_ns)
      -> std::optional<StageTimingModel>;

  [[nodiscard]] auto referenceSlew() const -> EdgeValues { return {_reference_slew_ns, _reference_slew_ns}; }
  [[nodiscard]] auto robustSlewLimit() const -> double { return _robust_slew_limit_ns; }
  [[nodiscard]] auto stageDelay() const -> double { return _stage_delay_ns; }
  [[nodiscard]] auto bufferedDelayPerUm() const -> double { return _buffered_delay_ns_per_um; }
  [[nodiscard]] auto masters() const -> const std::vector<MasterTiming>& { return _masters; }
  [[nodiscard]] auto unbufferedPortCapLimit(double source_cap_pf) const -> double;

  [[nodiscard]] auto characterize(const DriverMaster& driver, const ClockRouteSegmentRc& rc, double cap_limit_pf, double slew_limit_ns) const
      -> std::optional<MasterTiming>;
  static auto evaluateDriver(const FastStaLibertyCell& cell, const EdgeValues& input_slew_ns, double output_load_pf, FastStaAnalysisKind analysis)
      -> std::optional<DriverTiming>;
  static auto evaluateChild(const DriverTiming& driver, double elmore_ns, const FastStaLibertyCell* receiver) -> ChildTiming;

 private:
  double _reference_slew_ns = 0.0;
  double _robust_slew_limit_ns = 0.0;
  double _stage_delay_ns = 0.0;
  double _buffered_delay_ns_per_um = 0.0;
  std::vector<MasterTiming> _masters;
};

}  // namespace icts
