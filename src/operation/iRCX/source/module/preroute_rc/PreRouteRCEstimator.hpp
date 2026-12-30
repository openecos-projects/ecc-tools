// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the License at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "Utilization.hpp"

namespace ircx {

using ieda::routing::Utilization;

enum class WireId : std::uint32_t
{
};
enum class ViaId : std::uint32_t
{
};

struct WireRule
{
  std::uint32_t metal;  // Zero-based index into captab metals (bottom to top).
  double width_um;      // Drawn wire width in microns.
  double first_gap_um;  // Edge-to-edge gap to nearest eligible neighbor (explicitly supports NDR).
  double pitch_um;      // Successive neighbor track pitch: s_k = first_gap_um + k * pitch_um (k = 0..3).
};

struct WireRC
{
  double r_ohm = 0.0;
  double c_total_ff = 0.0;    // c_ground + c_below + c_above + 2 * c_lateral
  double c_ground_ff = 0.0;   // Capacitance to substrate/ground.
  double c_below_ff = 0.0;    // Vertical coupling to lower layer.
  double c_above_ff = 0.0;    // Vertical coupling to upper layer.
  double c_lateral_ff = 0.0;  // Per-side lateral coupling; total sidewall is 2 * c_lateral_ff.
};

class ViaRC
{
 public:
  constexpr ViaRC(double r_ohm, double c_ff) noexcept : _r_ohm(r_ohm), _c_ff(c_ff) {}
  [[nodiscard]] constexpr double r_ohm() const noexcept { return _r_ohm; }
  [[nodiscard]] constexpr double c_ff() const noexcept { return _c_ff; }

 private:
  double _r_ohm;
  double _c_ff;
};

class PreRouteRCEstimator
{
 public:
  // Load and compile an OPEN_CAPTAB table for a target temperature.
  // Nominal rules default to {metal, min_w, min_s, min_w + min_s}; overrides replace nominal rules
  // keyed by metal; extra rules are appended in input order (e.g., NDR rules).
  // cluster_gamma defaults to 1.0 (discrete Erlang-2 with mean track distance 1/u).
  [[nodiscard]] static PreRouteRCEstimator load(const std::string& captab_path, double temp_c, std::span<const WireRule> overrides = {},
                                                std::span<const WireRule> extra = {}, double cluster_gamma = 1.0);
  [[nodiscard]] static PreRouteRCEstimator load(std::istream& in, double temp_c, std::span<const WireRule> overrides = {}, std::span<const WireRule> extra = {},
                                                double cluster_gamma = 1.0);

  ~PreRouteRCEstimator();
  PreRouteRCEstimator(const PreRouteRCEstimator&) = delete;
  PreRouteRCEstimator& operator=(const PreRouteRCEstimator&) = delete;
  PreRouteRCEstimator(PreRouteRCEstimator&&) noexcept;
  PreRouteRCEstimator& operator=(PreRouteRCEstimator&&) noexcept;

  [[nodiscard]] std::size_t metalCount() const noexcept;
  [[nodiscard]] std::size_t wireCount() const noexcept;
  [[nodiscard]] std::size_t viaCount() const noexcept;
  [[nodiscard]] std::optional<std::uint32_t> findMetal(std::string_view name) const noexcept;
  [[nodiscard]] WireId nominalWire(std::uint32_t metal) const;
  [[nodiscard]] WireId extraWire(std::size_t index) const;
  [[nodiscard]] std::optional<ViaId> findVia(std::string_view name) const noexcept;

  // First VIA declared between consecutive metals, independent of declaration order.
  [[nodiscard]] std::optional<ViaId> viaForLayer(std::uint32_t bottom_metal) const noexcept;

  // O(1) allocation-free, thread-safe hot-path physics queries.
  // Valid IDs obtained from this estimator must be passed.
  [[nodiscard]] WireRC wireRC(WireId id, double length_um, Utilization u) const noexcept;
  // Parallel cuts share resistance. Capacitance stays nominal per via.
  [[nodiscard]] ViaRC viaRC(ViaId id, int32_t cut_count = 1) const noexcept;

 private:
  struct Impl;
  explicit PreRouteRCEstimator(std::unique_ptr<const Impl> impl) noexcept;
  std::unique_ptr<const Impl> _impl;
};

}  // namespace ircx
