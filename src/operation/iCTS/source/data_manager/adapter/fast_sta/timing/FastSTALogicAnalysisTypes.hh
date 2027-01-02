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
/** @file FastSTALogicAnalysisTypes.hh @brief Internal logic-analysis data contracts. */
#pragma once

#ifndef FAST_STA_LOGIC_ANALYSIS_TYPES_HH_
#define FAST_STA_LOGIC_ANALYSIS_TYPES_HH_

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#ifndef FAST_STA_LOGIC_ANALYSIS_TYPES_INCLUDED
#define FAST_STA_LOGIC_ANALYSIS_TYPES_INCLUDED
#include "FastSTALogicAnalysis.hh"
#undef FAST_STA_LOGIC_ANALYSIS_TYPES_INCLUDED
#endif

namespace icts {
namespace fast_sta {
inline constexpr auto kLogicHashCombineGoldenRatio = 0x9e3779b9U;
inline constexpr auto kLogicHashCombineShiftLeft = 6U;
inline constexpr auto kLogicHashCombineShiftRight = 2U;

inline constexpr auto kCellResponsesSizeLimit = 48U;
inline constexpr auto kLogicSlewRowSizeLimit = 104U;

struct CellResponse
{
  double gate_delay_ns = 0.0;
  double driver_slew_ns = 0.0;
  FastStaPointIndex arc_variant_index = 0U;
  FastStaTransition input_transition = FastStaTransition::kRise;
  FastStaTransition output_transition = FastStaTransition::kRise;
  std::uint8_t analysis_index = 0U;
  bool valid = false;
};

class CellResponses
{
 public:
  [[nodiscard]] auto find(FastStaPointIndex variant, FastStaTransition input, FastStaTransition output, std::uint8_t analysis,
                          const std::array<double, 4U>* slew) const -> std::optional<CellResponse>
  {
    if (_spill) {
      const auto found = std::ranges::find_if(*_spill, [&](const auto& value) {
        return value.arc_variant_index == variant && value.input_transition == input && value.output_transition == output && value.analysis_index == analysis;
      });
      return found == _spill->end() ? std::nullopt : std::optional{*found};
    }
    const auto slot = 2U * analysis + static_cast<unsigned>(input == FastStaTransition::kFall);
    if ((_present & (1U << slot)) == 0U || variant != _variant || falling(slot) != (output == FastStaTransition::kFall)) {
      return std::nullopt;
    }
    return response(slot, slew);
  }

  auto push_back(const CellResponse& value, std::array<double, 4U>& slew) -> void
  {
    if (!_spill) {
      const auto slot = 2U * value.analysis_index + static_cast<unsigned>(value.input_transition == FastStaTransition::kFall);
      const auto bit = 1U << slot;
      if ((_present == 0U || _variant == value.arc_variant_index) && (_present & bit) == 0U) {
        _variant = value.arc_variant_index;
        _delay[slot] = value.gate_delay_ns;
        slew[slot] = value.driver_slew_ns;
        _present |= bit;
        _falling |= value.output_transition == FastStaTransition::kFall ? bit : 0U;
        _valid |= value.valid ? bit : 0U;
        return;
      }
      _spill = std::make_unique<std::vector<CellResponse>>();
      for (std::size_t i = 0U; i < _delay.size(); ++i) {
        if ((_present & (1U << i)) != 0U) {
          _spill->push_back(response(i, &slew));
        }
      }
    }
    _spill->push_back(value);
  }

 private:
  [[nodiscard]] auto falling(std::size_t slot) const -> bool { return (_falling & (1U << slot)) != 0U; }

  [[nodiscard]] auto response(std::size_t slot, const std::array<double, 4U>* slew) const -> CellResponse
  {
    return {_delay[slot],
            slew == nullptr ? 0.0 : (*slew)[slot],
            _variant,
            (slot & 1U) ? FastStaTransition::kFall : FastStaTransition::kRise,
            falling(slot) ? FastStaTransition::kFall : FastStaTransition::kRise,
            static_cast<std::uint8_t>(slot / 2U),
            (_valid & (1U << slot)) != 0U};
  }

  // A single unate variant has one case per analysis and input edge.
  // Extra variants and non-unate responses retain their exact keys.
  std::array<double, 4U> _delay{};
  std::unique_ptr<std::vector<CellResponse>> _spill;
  FastStaPointIndex _variant = 0U;
  std::uint8_t _present = 0U;
  std::uint8_t _falling = 0U;
  std::uint8_t _valid = 0U;
};

static_assert(sizeof(CellResponses) <= kCellResponsesSizeLimit);

// The arrival pass only needs the selected electrical slew and its driver.
struct LogicSlewPoint
{
  double slew_ns = 0.0;
  double driver_input_slew_ns = 0.0;
  FastStaPointIndex driver_model_index = kInvalidFastStaPointIndex;
  FastStaPointIndex driver_arc_variant_index = kInvalidFastStaPointIndex;
  bool driver_is_launch = false;
  bool valid = false;
};

struct LogicSlewRow
{
  std::array<double, 4U> slew_ns{};
  std::array<double, 4U> driver_input_slew_ns{};
  std::array<FastStaPointIndex, 4U> driver{};
  std::array<FastStaPointIndex, 4U> arc{};
  std::uint8_t launch_mask = 0U;
  std::uint8_t valid_mask = 0U;

  auto set(std::size_t slot, const LogicElectricalPoint& point) -> void
  {
    slew_ns[slot] = point.slew_ns;
    driver_input_slew_ns[slot] = point.slew_input_slew_ns;
    driver[slot] = point.slew_driver;
    arc[slot] = point.slew_arc;
    const auto mask = 1U << slot;
    launch_mask = static_cast<std::uint8_t>((launch_mask & ~mask) | (point.slew_launch ? mask : 0U));
    valid_mask = static_cast<std::uint8_t>((valid_mask & ~mask) | (point.valid ? mask : 0U));
  }

  [[nodiscard]] auto at(std::size_t slot) const -> LogicSlewPoint
  {
    return {.slew_ns = slew_ns.at(slot),
            .driver_input_slew_ns = driver_input_slew_ns[slot],
            .driver_model_index = driver[slot],
            .driver_arc_variant_index = arc[slot],
            .driver_is_launch = (launch_mask & (1U << slot)) != 0U,
            .valid = (valid_mask & (1U << slot)) != 0U};
  }
};

static_assert(sizeof(LogicSlewRow) <= kLogicSlewRowSizeLimit);

struct LogicSlewSnapshot
{
  struct InputSlew
  {
    std::array<double, 4U> values{};
    unsigned valid = 0U;
  };

  LogicScratchRows<LogicSlewRow> drivers{};
  LogicScratchRows<InputSlew> inputs{};
  std::vector<FastStaPointIndex> input_drivers{};
  std::vector<FastStaPointIndex> storage_index{};
  std::vector<bool> compact_nodes{};

  auto retainDrivers(LogicAnalysis& analysis, std::size_t block) -> void
  {
    if (analysis.electrical.hasBlock(block)) {
      drivers.allocateBlock(block);
      const auto from = analysis.electrical.block(block);
      const auto to = drivers.block(block);
      for (std::size_t row = 0U; row < from.size(); ++row) {
        for (std::size_t state = 0U; state < from[row].size(); ++state) {
          to[row].set(state, from[row][state]);
        }
      }
      analysis.electrical.releaseBlock(block);
    }
  }

  auto retainInputs(LogicAnalysis& analysis, std::size_t block) -> void
  {
    if (analysis.electrical_inputs.hasBlock(block)) {
      inputs.allocateBlock(block);
      const auto from = analysis.electrical_inputs.block(block);
      const auto to = inputs.block(block);
      for (std::size_t row = 0U; row < from.size(); ++row) {
        for (std::size_t state = 0U; state < from[row].size(); ++state) {
          to[row].values[state] = from[row][state].slew_ns;
          to[row].valid |= static_cast<unsigned>(from[row][state].valid) << state;
        }
      }
      analysis.electrical_inputs.releaseBlock(block);
    }
  }

  auto retainIndex(LogicAnalysis& analysis) -> void
  {
    if (analysis.path_timing) {
      storage_index = std::move(analysis.path_timing->storage_index);
      compact_nodes = std::move(analysis.path_timing->compact_nodes);
      input_drivers = std::move(analysis.path_timing->input_drivers);
    }
  }

  [[nodiscard]] auto point(const LogicAnalysis& analysis, FastStaNodeId id, std::size_t state) const -> LogicSlewPoint
  {
    const auto index = analysis.index(id);
    const auto slot = storage_index.empty() ? index : storage_index[index];
    if (!compact_nodes.empty() && compact_nodes[index]) {
      const auto& input = inputs.getOrDefault(slot);
      LogicSlewPoint point{.slew_ns = input.values[state], .valid = (input.valid & (1U << state)) != 0U};
      if (point.valid && !input_drivers.empty()) {
        // A pin reached only by a net inherits the driver's electrical
        // provenance. The wire changes the receiver slew, never its model.
        const auto driver = input_drivers[slot];
        if (analysis.includes(driver)) {
          const auto source = drivers.getOrDefault(storage_index[analysis.index(driver)]).at(state);
          point.driver_input_slew_ns = source.driver_input_slew_ns;
          point.driver_model_index = source.driver_model_index;
          point.driver_arc_variant_index = source.driver_arc_variant_index;
          point.driver_is_launch = source.driver_is_launch;
        } else {
          const auto source = analysis.baseline->nodeTiming(driver, state < 2U)[state % 2U];
          point.driver_input_slew_ns = source.slew_driver_input_slew_ns;
          point.driver_model_index = source.slew_driver_model_index;
          point.driver_arc_variant_index = source.slew_driver_arc_variant_index;
          point.driver_is_launch = source.slew_driver_is_launch;
        }
      }
      return point;
    }
    return drivers.getOrDefault(slot).at(state);
  }
};

struct LogicDriverCache
{
  struct DriverKey
  {
    const FastStaLibertyCell* cell = nullptr;
    std::size_t arc = 0U;
    FastStaPiModel pi;
    FastStaTransition transition = FastStaTransition::kRise;
    double slew_ns = 0.0;
    auto operator==(const DriverKey&) const -> bool = default;
  };

  using DriverEntry = std::pair<DriverKey, FastStaDmpDriverResult>;
  // Workers own separate storage for this analysis. Results depend only on
  // the electrical inputs, so equal inputs can share responses across pins.
  mutable std::vector<std::vector<DriverEntry>> local_drivers{};
  std::optional<FastStaDriverResponseMemo::Frame> driver_memo = std::nullopt;
  LogicDriverCache() = default;
  explicit LogicDriverCache(const FastStaContext& context);
};

struct LogicResponseCache : LogicDriverCache
{
  LogicScratchRows<CellResponses> cell_responses{};
  LogicScratchRows<std::array<double, 4U>> cell_slews{};
  std::vector<FastStaPointIndex> cell_response_index{};
  std::vector<std::size_t> cell_response_level_end{};
  std::vector<FastStaPointIndex> net_load_begin{};
  std::vector<std::size_t> net_response_level_end{};
  std::vector<unsigned char> complete_nets{};
  using LoadEdges = std::array<std::array<double, 2U>, 2U>;
  LogicScratchRows<LoadEdges> load_delays{};
  LogicScratchRows<LoadEdges> load_slews{};

  using LogicDriverCache::LogicDriverCache;

  // Arrival reduction uses the selected slew snapshot once all incoming
  // responses for a point are merged. Keep the delays and drop the electrical
  // slew samples that can no longer affect that reduction.
  auto releaseSlewSamples() -> void
  {
    cell_slews.reset(0U);
    load_slews.reset(0U);
  }
};

class LaunchDag
{
 public:
  using Ref = FastStaPointIndex;
  struct Scratch
  {
    std::vector<Ref> work{};
    std::vector<bool> seen{};
    struct Item
    {
      double bound{};
      double offset{};
      Ref ref{};
      auto operator<(const Item& other) const -> bool { return bound > other.bound; }
    };
    std::vector<Item> queue{};
  };
  struct CorrectedResult
  {
    double bound_ns = std::numeric_limits<double>::infinity();
    double offset_ns = 0.0;
    double insertion_ns = 0.0;
    double crpr_ns = 0.0;
    Ref leaf_ref = kInvalidFastStaPointIndex;
  };
  explicit LaunchDag(std::span<const CompactLaunchMerge> merges);
  [[nodiscard]] auto empty() const -> bool { return _merges.empty(); }
  auto zero(Ref ref) const -> double;
  auto correctedWithWinner(Ref root, double best, Scratch& scratch, const std::function<double(Ref)>& insertion, const std::function<double(Ref)>& common)
      -> CorrectedResult;
  auto corrected(Ref root, double best, Scratch& scratch, const std::function<double(Ref)>& insertion, const std::function<double(Ref)>& common) -> double;

 private:
  std::span<const CompactLaunchMerge> _merges;
  std::vector<double> _zero, _raw;
};

}  // namespace fast_sta
}  // namespace icts

#endif  // FAST_STA_LOGIC_ANALYSIS_TYPES_HH_
