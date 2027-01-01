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
/** @file ElectricalLimits.hh
 *  @brief Scoped SDC limits in the timing convention of each Liberty pin.
 */
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "TimingConstraints.hh"

namespace icts {

using ElectricalEdgeLimits = std::array<std::optional<double>, 2U>;

struct LibertyElectricalPin
{
  std::string library_name;
  std::array<double, 2U> slew_range{};
  std::optional<double> max_slew_ns = std::nullopt;
  std::optional<double> max_cap_pf = std::nullopt;
};

struct ElectricalPinId
{
  std::string_view name = {};
  std::string_view master = {};
  std::string_view port = {};
  bool top_level = false;
};

struct ResolvedElectricalLimit
{
  std::optional<double> value;
  bool from_liberty = false;
  bool forced = false;
};

struct ClockPinElectricalLimits
{
  ElectricalEdgeLimits slew_ns{};
  std::optional<double> cap_pf = std::nullopt;
  bool cap_forced = false;
};

inline auto TighterElectricalLimit(std::optional<double> current, std::optional<double> candidate) -> std::optional<double>
{
  return candidate && (!current || *candidate < *current) ? candidate : current;
}

inline auto UsableElectricalLimit(double limit) -> std::optional<double>
{
  return std::isfinite(limit) && limit > 0.0 ? std::optional{limit} : std::nullopt;
}

inline auto EffectiveClockSlewTarget(std::optional<double> configured, std::optional<double> sdc_clock_transition) -> std::optional<double>
{
  return TighterElectricalLimit(UsableElectricalLimit(configured.value_or(0.0)), UsableElectricalLimit(sdc_clock_transition.value_or(0.0)));
}

inline auto LibertySlewRange(double lower, double upper, double derate) -> double
{
  const auto fraction = [](double value) -> double { return value > 1.0 ? 0.01 * value : value; };
  return (fraction(upper) - fraction(lower)) / derate;
}

class ScopedElectricalLimits
{
 public:
  ScopedElectricalLimits() = default;
  explicit ScopedElectricalLimits(const SdcClockData& data) : _main_slew_range(data.main_slew_range)
  {
    for (const auto& rule : data.electrical_limits) {
      if (rule.rule != SdcElectricalRule::kFanout && std::isfinite(rule.value) && rule.value >= 0.0) {
        _by_scope.at(index(rule.scope))[rule.scope == SdcElectricalScope::kDesign ? std::string{} : rule.object_name].push_back(rule);
        if (rule.scope == SdcElectricalScope::kClock) {
          _clock_scoped.at(static_cast<std::size_t>(rule.rule)).at(rule.clock_path) = true;
        }
      }
    }
  }

  [[nodiscard]] auto clockScoped(SdcElectricalRule rule, bool clock_path) const -> bool
  {
    return _clock_scoped.at(static_cast<std::size_t>(rule)).at(clock_path);
  }

  [[nodiscard]] auto hasNamedPinLimits(bool top_level) const -> bool
  {
    return !_by_scope.at(index(top_level ? SdcElectricalScope::kPort : SdcElectricalScope::kPin)).empty();
  }

  [[nodiscard]] auto hasExplicitPortLimit(SdcElectricalRule rule, std::string_view port_name) const -> bool
  {
    const auto& entries = _by_scope.at(index(SdcElectricalScope::kPort));
    const auto match = entries.find(port_name);
    if (match == entries.end()) {
      return false;
    }
    return std::ranges::any_of(match->second, [rule](const SdcElectricalLimit& limit) -> bool { return limit.rule == rule; });
  }

  [[nodiscard]] auto resolve(SdcElectricalRule rule, const ElectricalPinId& pin, const LibertyElectricalPin& liberty, std::string_view clock, bool clock_path,
                             std::size_t edge, std::optional<double> configured = std::nullopt, std::optional<double> design = std::nullopt) const
      -> ResolvedElectricalLimit
  {
    const auto scale = [&](std::optional<double> sdc) -> std::optional<double> {
      if (sdc && rule == SdcElectricalRule::kTransition && UsableElectricalLimit(_main_slew_range.at(edge))
          && UsableElectricalLimit(liberty.slew_range.at(edge))) {
        *sdc *= liberty.slew_range.at(edge) / _main_slew_range.at(edge);
      }
      return sdc;
    };

    std::optional<double> sdc;
    std::optional<double> force;
    bool has_design_rule = design.has_value();
    const auto collect = [&](SdcElectricalScope scope, std::string_view name) -> void {
      const auto& entries = _by_scope.at(index(scope));
      if (entries.empty()) {
        return;
      }
      if (const auto match = entries.find(name); match != entries.end()) {
        for (const auto& limit : match->second) {
          if (limit.rule != rule || (scope == SdcElectricalScope::kClock && limit.clock_path != clock_path)
              || (limit.transition != SdcTransition::kBoth && limit.transition != (edge == 0U ? SdcTransition::kRise : SdcTransition::kFall))) {
            continue;
          }
          if (limit.force && (scope == SdcElectricalScope::kPin || scope == SdcElectricalScope::kPort)) {
            force = TighterElectricalLimit(force, limit.value);
          } else {
            sdc = TighterElectricalLimit(sdc, limit.value);
            has_design_rule |= scope == SdcElectricalScope::kDesign;
          }
        }
      }
    };

    if (!pin.name.empty()) {
      collect(pin.top_level ? SdcElectricalScope::kPort : SdcElectricalScope::kPin, pin.name);
    }
    if (force) {
      return {.value = scale(force), .forced = true};
    }
    collect(SdcElectricalScope::kDesign, {});
    if (!clock.empty()) {
      collect(SdcElectricalScope::kClock, clock);
    }
    if (!_by_scope.at(index(SdcElectricalScope::kLibPin)).empty() && !pin.master.empty() && !pin.port.empty()) {
      const auto short_name = std::string(pin.master) + "/" + std::string(pin.port);
      collect(SdcElectricalScope::kLibPin, short_name);
      if (!liberty.library_name.empty()) {
        collect(SdcElectricalScope::kLibPin, liberty.library_name + "/" + short_name);
      }
    }

    auto limit = scale(TighterElectricalLimit(sdc, design));
    if (!has_design_rule) {
      limit = TighterElectricalLimit(limit, configured);
    }
    const auto master_limit = rule == SdcElectricalRule::kTransition ? liberty.max_slew_ns : liberty.max_cap_pf;
    const bool from_liberty = master_limit && (!limit || *master_limit < *limit);
    return {.value = TighterElectricalLimit(limit, master_limit), .from_liberty = from_liberty};
  }

  [[nodiscard]] auto clockPin(const ElectricalPinId& pin, const LibertyElectricalPin& liberty, std::string_view clock,
                              std::optional<double> configured_slew = std::nullopt, std::optional<double> configured_cap = std::nullopt,
                              std::optional<double> design_slew = std::nullopt, std::optional<double> design_cap = std::nullopt) const
      -> ClockPinElectricalLimits
  {
    ClockPinElectricalLimits limits;
    for (std::size_t edge = 0U; edge < 2U; ++edge) {
      limits.slew_ns[edge] = resolve(SdcElectricalRule::kTransition, pin, liberty, clock, true, edge, configured_slew, design_slew).value;
      const auto cap = resolve(SdcElectricalRule::kCapacitance, pin, liberty, clock, true, edge, configured_cap, design_cap);
      limits.cap_pf = TighterElectricalLimit(limits.cap_pf, cap.value);
      limits.cap_forced |= cap.forced;
    }
    return limits;
  }

 private:
  static constexpr auto index(SdcElectricalScope scope) -> std::size_t { return static_cast<std::size_t>(scope); }

  std::array<double, 2U> _main_slew_range{};
  std::array<std::array<bool, 2U>, 3U> _clock_scoped{};
  std::array<std::map<std::string, std::vector<SdcElectricalLimit>, std::less<>>, 5U> _by_scope;
};

}  // namespace icts
