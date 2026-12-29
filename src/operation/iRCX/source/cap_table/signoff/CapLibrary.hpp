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

#include <algorithm>
#include <array>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ircx::signoff {

inline constexpr std::array<char, 16> kLibraryMagic
    = {'I', 'R', 'C', 'X', '_', 'C', 'A', 'P', 'T', 'A', 'B', '\0', '\0', '\0', '\0', '\0'};
inline constexpr std::uint16_t kFormatMajor = 3;
inline constexpr std::uint16_t kFormatMinor = 0;

inline constexpr std::size_t kMaxTensorDims = 5;
inline constexpr std::size_t kMaxTensorChannels = 6;

inline constexpr std::uint16_t kMaxPairSpan = 4;

enum class AxisTransform : std::uint8_t
{
  kLinear = 0,
  kLog = 1,
};

enum class AxisInterp : std::uint8_t
{
  kLinear = 0,
  kPchip = 1,
};

enum class ValueTransform : std::uint8_t
{
  kLinear = 0,
  kLogPositive = 1,
};

enum class ResponseKind : std::uint8_t
{
  kIsolated,
  kLateralSide,
  kLateralInteraction,
  kLayerPair,
  kLayerPairSide,         // Coupling ratio and changes in reference, below, above and lateral debits.
  kLayerPairInteraction,  // Coupling ratio residual and joint debit residuals for both sides.
  kTransmission,
  kTransmissionInteraction,
};

struct ContextId
{
  static constexpr std::uint16_t kSubstrate = 0xFFFFu;
  static constexpr std::uint16_t kOpen = 0xFFFEu;
  static constexpr std::uint16_t kNone = 0xFFFDu;

  std::uint16_t master = kNone;
  std::uint16_t lower = kSubstrate;
  std::uint16_t upper = kOpen;
  std::uint16_t other = kNone;
  std::uint16_t screen1 = kNone;
  std::uint16_t screen2 = kNone;

  auto operator<=>(const ContextId&) const = default;
};

struct ProcessLayerMeta
{
  std::string name;  // Strictly process layer name (never design/LEF alias).
  double wmin_um = 0.0;
  double smin_um = 0.0;
  double nominal_width_um = 0.0;
  double z0_um = 0.0;
  double z1_um = 0.0;
  double side_tangent = 0.0;
};

struct ContextAreaCoeff
{
  ContextId context;
  double area_ref_ff_per_um2 = 0.0;
  double area_below_ff_per_um2 = 0.0;
  double area_above_ff_per_um2 = 0.0;
};

struct AxisDef
{
  AxisTransform transform = AxisTransform::kLinear;
  AxisInterp interp = AxisInterp::kLinear;
  std::vector<double> knots;

  bool operator==(const AxisDef&) const = default;

  void validate() const
  {
    if (knots.empty()) {
      throw std::runtime_error("signoff::AxisDef: axis must have at least 1 knot");
    }
    if (transform > AxisTransform::kLog || interp > AxisInterp::kPchip) {
      throw std::runtime_error("signoff::AxisDef: invalid transform or interpolation");
    }
    for (std::size_t i = 0; i < knots.size(); ++i) {
      if (!std::isfinite(knots[i])) {
        throw std::runtime_error("signoff::AxisDef: nonfinite axis knot");
      }
      if (transform == AxisTransform::kLog && knots[i] <= 0.0) {
        throw std::runtime_error("signoff::AxisDef: log axis requires strictly positive knots");
      }
      if (i > 0 && knots[i] <= knots[i - 1]) {
        throw std::runtime_error("signoff::AxisDef: axis knots must be strictly increasing");
      }
    }
  }
};

struct TensorTable
{
  ResponseKind kind = ResponseKind::kIsolated;
  ContextId context;
  std::vector<std::uint32_t> axis_ids;
  std::vector<ValueTransform> channel_transforms;
  std::vector<float> payload;  // Row-major [n_0]...[n_{d-1}][C].

  std::size_t dims() const { return axis_ids.size(); }
  std::size_t channels() const { return channel_transforms.size(); }

  std::size_t expectedValues(const std::vector<AxisDef>& axes) const
  {
    if (axis_ids.empty() || axis_ids.size() > kMaxTensorDims) {
      throw std::runtime_error("signoff::TensorTable: invalid tensor rank");
    }
    if (channel_transforms.empty() || channel_transforms.size() > kMaxTensorChannels) {
      throw std::runtime_error("signoff::TensorTable: invalid channel count");
    }
    std::size_t total = channel_transforms.size();
    for (std::uint32_t aid : axis_ids) {
      if (aid >= axes.size()) {
        throw std::runtime_error("signoff::TensorTable: axis id out of range");
      }
      const std::size_t n = axes[aid].knots.size();
      if (n == 0 || total > std::numeric_limits<std::size_t>::max() / n) {
        throw std::runtime_error("signoff::TensorTable: tensor size overflow");
      }
      total *= n;
    }
    return total;
  }

  void validate(const std::vector<AxisDef>& axes) const
  {
    const std::size_t expected = expectedValues(axes);
    if (payload.size() != expected) {
      throw std::runtime_error("signoff::TensorTable: payload size mismatch");
    }
    std::size_t pchip_axes = 0;
    for (std::uint32_t aid : axis_ids) {
      if (axes[aid].interp == AxisInterp::kPchip) {
        ++pchip_axes;
      }
    }
    if (pchip_axes > 1) {
      throw std::runtime_error("signoff::TensorTable: at most one PCHIP axis per tensor is supported");
    }
    const std::size_t nc = channels();
    for (std::size_t i = 0; i < payload.size(); ++i) {
      const float v = payload[i];
      if (!std::isfinite(v)) {
        throw std::runtime_error("signoff::TensorTable: nonfinite payload value");
      }
      const auto tr = channel_transforms[i % nc];
      if (tr == ValueTransform::kLogPositive && v < 0.0f) {
        throw std::runtime_error("signoff::TensorTable: negative value in log-positive channel");
      }
    }
  }
};

// Enumerate the complete set of valid contexts for this process stack.
void forEachContext(ResponseKind kind, std::size_t layer_count, const std::function<void(ContextId)>& visit);

struct LibraryHeader
{
  std::uint16_t major_version = kFormatMajor;
  std::uint16_t minor_version = kFormatMinor;
  double lateral_window_um = 8.0;
  double half_node_scale = 1.0;
  double background_er = 1.0;
  std::string process_fingerprint;
  std::string process_model_version = "physical-post-etch-v1";
  std::string sampling_spec_version = "compact";
  std::string solver_info;
};

class CapLibrary
{
 public:
  LibraryHeader header;
  std::vector<ProcessLayerMeta> layers;
  std::vector<ContextAreaCoeff> area_coeffs;
  std::vector<AxisDef> axes;
  std::vector<TensorTable> tensors;

  // Intern the sampled axes with the transforms and interpolation defined for this response.
  TensorTable makeTensor(ResponseKind kind, ContextId context, std::initializer_list<std::span<const double>> knots);
  void validate() const;

  void buildIndices()
  {
    layer_index_.clear();
    for (std::size_t i = 0; i < layers.size(); ++i) {
      layer_index_.emplace(layers[i].name, static_cast<std::uint16_t>(i));
    }
    area_index_.clear();
    for (std::size_t i = 0; i < area_coeffs.size(); ++i) {
      area_index_.emplace(area_coeffs[i].context, i);
    }
    tensor_index_.clear();
    for (std::size_t i = 0; i < tensors.size(); ++i) {
      tensor_index_.emplace(std::make_pair(tensors[i].kind, tensors[i].context), i);
    }
  }

  std::optional<std::uint16_t> layerIndex(std::string_view name) const
  {
    const auto it = layer_index_.find(std::string(name));
    if (it == layer_index_.end()) return std::nullopt;
    return it->second;
  }

  const ContextAreaCoeff* findAreaCoeff(const ContextId& ctx) const
  {
    const auto it = area_index_.find(ctx);
    return it == area_index_.end() ? nullptr : &area_coeffs[it->second];
  }

  const TensorTable* findTensor(ResponseKind kind, const ContextId& ctx) const
  {
    const auto it = tensor_index_.find({kind, ctx});
    return it == tensor_index_.end() ? nullptr : &tensors[it->second];
  }

 private:
  std::unordered_map<std::string, std::uint16_t> layer_index_;
  std::map<ContextId, std::size_t> area_index_;
  std::map<std::pair<ResponseKind, ContextId>, std::size_t> tensor_index_;
};

}  // namespace ircx::signoff
