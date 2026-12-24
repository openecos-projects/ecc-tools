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
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ircx::cap_v2 {

inline constexpr std::array<char, 16> kLibraryMagic = {'I', 'R', 'C', 'X', '_', 'C', 'A', 'P',
                                                       'T', 'A', 'B', '_', 'V', '3', '\0', '\0'};
inline constexpr std::uint16_t kFormatMajor = 2;
inline constexpr std::uint16_t kFormatMinor = 0;

inline constexpr std::size_t kMaxTensorDims = 6;
inline constexpr std::size_t kMaxTensorChannels = 10;

// Capability bit flags stored in LibraryHeader::capability_flags.
inline constexpr std::uint32_t kCapabilityBase = 1u << 0;
inline constexpr std::uint32_t kCapabilityJointInteraction = 1u << 1;
inline constexpr std::uint32_t kCapabilityLayerPair = 1u << 2;
inline constexpr std::uint32_t kCapabilityRetention = 1u << 3;
inline constexpr std::uint32_t kCapabilityTransmission = 1u << 4;
inline constexpr std::uint32_t kCapabilityRank2 = 1u << 5;

enum class AxisTransform : std::uint8_t
{
  kLinear = 0,
  kLog = 1,
  kAsinh = 2,
  kPiecewiseOffset = 3,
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
  kGeomNormalized = 2,
  kLogGeomNormalized = 3,
};

enum class ResponseKind : std::uint16_t
{
  kIsolated = 0,               // 1D (W) -> [F_ref, F_below, F_above]
  kLateralSide = 1,            // 3D (W, g, w_n) -> [dC_ref, dC_below, dC_above, C_lat]
  kLateralInteraction = 2,     // 3D (W, g_L, g_R) or 5D (W, g_L, w_L, g_R, w_R) -> [J_ref, J_below, J_above, J_lat_L, J_lat_R]
  kLayerPair = 3,              // 3D (W, V, xi) -> [C_f, D_ref, D_below, D_above]
  kLayerPairSide = 4,          // 4D (W, V, xi, g_s) -> [dC_f, dD_ref, dD_below, dD_above, dD_lat]
  kLayerPairInteraction = 5,   // 3D/4D -> joint 2-side shielding residual
  kRetention = 6,              // 2D/3D (cov, pitch/h[, phase]) -> [retention]
  kTransmission = 7,           // 2D/3D (cov, pitch/h[, phase]) -> [transmission]
  kTransmissionInteraction = 8,// 3D (cov1, cov2, phase) -> [transmission_ratio]
  kLateralRankIncrement = 9,   // Optional rank-2+ incremental response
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
  double scale = 1.0;  // Positive scale parameter for kAsinh / normalization.
  std::vector<double> knots;

  void validate() const
  {
    if (knots.empty()) {
      throw std::runtime_error("cap_v2::AxisDef: axis must have at least 1 knot");
    }
    if (!std::isfinite(scale) || scale <= 0.0) {
      throw std::runtime_error("cap_v2::AxisDef: scale must be finite and positive");
    }
    for (std::size_t i = 0; i < knots.size(); ++i) {
      if (!std::isfinite(knots[i])) {
        throw std::runtime_error("cap_v2::AxisDef: nonfinite axis knot");
      }
      if (transform == AxisTransform::kLog && knots[i] <= 0.0) {
        throw std::runtime_error("cap_v2::AxisDef: log axis requires strictly positive knots");
      }
      if (i > 0 && knots[i] <= knots[i - 1]) {
        throw std::runtime_error("cap_v2::AxisDef: axis knots must be strictly increasing");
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
      throw std::runtime_error("cap_v2::TensorTable: invalid tensor rank");
    }
    if (channel_transforms.empty() || channel_transforms.size() > kMaxTensorChannels) {
      throw std::runtime_error("cap_v2::TensorTable: invalid channel count");
    }
    std::size_t total = channel_transforms.size();
    for (std::uint32_t aid : axis_ids) {
      if (aid >= axes.size()) {
        throw std::runtime_error("cap_v2::TensorTable: axis id out of range");
      }
      const std::size_t n = axes[aid].knots.size();
      if (n == 0 || total > std::numeric_limits<std::size_t>::max() / n) {
        throw std::runtime_error("cap_v2::TensorTable: tensor size overflow");
      }
      total *= n;
    }
    return total;
  }

  void validate(const std::vector<AxisDef>& axes) const
  {
    const std::size_t expected = expectedValues(axes);
    if (payload.size() != expected) {
      throw std::runtime_error("cap_v2::TensorTable: payload size mismatch");
    }
    std::size_t pchip_axes = 0;
    for (std::uint32_t aid : axis_ids) {
      if (axes[aid].interp == AxisInterp::kPchip) {
        ++pchip_axes;
      }
    }
    if (pchip_axes > 1) {
      throw std::runtime_error("cap_v2::TensorTable: at most one PCHIP axis per tensor is supported");
    }
    const std::size_t nc = channels();
    for (std::size_t i = 0; i < payload.size(); ++i) {
      const float v = payload[i];
      if (!std::isfinite(v)) {
        throw std::runtime_error("cap_v2::TensorTable: nonfinite payload value");
      }
      const auto tr = channel_transforms[i % nc];
      if ((tr == ValueTransform::kLogPositive || tr == ValueTransform::kLogGeomNormalized) && v < 0.0f) {
        throw std::runtime_error("cap_v2::TensorTable: negative value in log-positive channel");
      }
    }
  }
};

struct LibraryHeader
{
  std::uint16_t major_version = kFormatMajor;
  std::uint16_t minor_version = kFormatMinor;
  std::uint32_t capability_flags = 0;
  std::uint8_t max_lateral_rank = 1;
  double lateral_window_um = 8.0;
  double half_node_scale = 1.0;
  double background_er = 1.0;
  std::string process_fingerprint;
  std::string process_model_version = "physical-post-etch-v1";
  std::string sampling_spec_version = "v2-accurate-1";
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

  void validate() const
  {
    if (header.major_version != kFormatMajor) {
      throw std::runtime_error("cap_v2::CapLibrary: unsupported major version");
    }
    if (!std::isfinite(header.lateral_window_um) || header.lateral_window_um <= 0.0) {
      throw std::runtime_error("cap_v2::CapLibrary: invalid lateral_window_um");
    }
    if (!std::isfinite(header.half_node_scale) || header.half_node_scale <= 0.0) {
      throw std::runtime_error("cap_v2::CapLibrary: invalid half_node_scale");
    }
    if (!std::isfinite(header.background_er) || header.background_er <= 0.0) {
      throw std::runtime_error("cap_v2::CapLibrary: invalid background_er");
    }
    if (header.max_lateral_rank != 1) {
      throw std::runtime_error("cap_v2::CapLibrary: unsupported max_lateral_rank (only rank 1 is supported)");
    }
    if (layers.empty() || layers.size() > 256) {
      throw std::runtime_error("cap_v2::CapLibrary: invalid layer count");
    }

    std::unordered_map<std::string_view, std::uint16_t> seen_layers;
    for (std::size_t i = 0; i < layers.size(); ++i) {
      const auto& l = layers[i];
      if (l.name.empty() || !seen_layers.emplace(l.name, static_cast<std::uint16_t>(i)).second) {
        throw std::runtime_error("cap_v2::CapLibrary: empty or duplicate process layer name");
      }
      if (!std::isfinite(l.wmin_um) || l.wmin_um <= 0.0 || !std::isfinite(l.smin_um) || l.smin_um <= 0.0 ||
          !std::isfinite(l.nominal_width_um) || l.nominal_width_um <= 0.0 || !std::isfinite(l.z0_um) ||
          !std::isfinite(l.z1_um) || l.z1_um <= l.z0_um || !std::isfinite(l.side_tangent)) {
        throw std::runtime_error("cap_v2::CapLibrary: invalid process layer geometry: " + l.name);
      }
    }

    for (const auto& ax : axes) {
      ax.validate();
    }

    auto valid_layer_or = [&](std::uint16_t id, std::uint16_t sentinel1, std::uint16_t sentinel2) {
      return id < layers.size() || id == sentinel1 || id == sentinel2;
    };
    auto check_ctx = [&](const ContextId& c) {
      if (c.master >= layers.size()) {
        throw std::runtime_error("cap_v2::CapLibrary: invalid master layer index");
      }
      if (!valid_layer_or(c.lower, ContextId::kSubstrate, ContextId::kNone)) {
        throw std::runtime_error("cap_v2::CapLibrary: invalid lower layer index");
      }
      if (!valid_layer_or(c.upper, ContextId::kOpen, ContextId::kNone)) {
        throw std::runtime_error("cap_v2::CapLibrary: invalid upper layer index");
      }
      if (!valid_layer_or(c.other, ContextId::kNone, ContextId::kNone)) {
        throw std::runtime_error("cap_v2::CapLibrary: invalid other layer index");
      }
      if (!valid_layer_or(c.screen1, ContextId::kNone, ContextId::kNone) ||
          !valid_layer_or(c.screen2, ContextId::kNone, ContextId::kNone)) {
        throw std::runtime_error("cap_v2::CapLibrary: invalid screen layer index");
      }
    };

    std::map<ContextId, std::size_t> seen_areas;
    for (std::size_t i = 0; i < area_coeffs.size(); ++i) {
      const auto& ac = area_coeffs[i];
      check_ctx(ac.context);
      if (!std::isfinite(ac.area_ref_ff_per_um2) || ac.area_ref_ff_per_um2 < 0.0 ||
          !std::isfinite(ac.area_below_ff_per_um2) || ac.area_below_ff_per_um2 < 0.0 ||
          !std::isfinite(ac.area_above_ff_per_um2) || ac.area_above_ff_per_um2 < 0.0) {
        throw std::runtime_error("cap_v2::CapLibrary: invalid area coefficient");
      }
      if (!seen_areas.emplace(ac.context, i).second) {
        throw std::runtime_error("cap_v2::CapLibrary: duplicate context area coefficient");
      }
    }

    auto validate_tensor_schema = [](const TensorTable& t) {
      const std::size_t d = t.dims();
      const std::size_t c = t.channels();
      switch (t.kind) {
        case ResponseKind::kIsolated:
          if (d != 1 || c != 3) {
            throw std::runtime_error("cap_v2::CapLibrary: kIsolated requires dims=1, channels=3");
          }
          break;
        case ResponseKind::kLateralSide:
          if (d != 3 || c != 4) {
            throw std::runtime_error("cap_v2::CapLibrary: kLateralSide requires dims=3, channels=4");
          }
          break;
        case ResponseKind::kLateralInteraction:
          if ((d != 3 && d != 5) || c != 5) {
            throw std::runtime_error("cap_v2::CapLibrary: kLateralInteraction requires dims=3 or 5, channels=5");
          }
          break;
        case ResponseKind::kLayerPair:
          if (d != 3 || c != 4 || t.context.other == ContextId::kNone) {
            throw std::runtime_error("cap_v2::CapLibrary: kLayerPair requires dims=3, channels=4, valid other layer");
          }
          break;
        case ResponseKind::kLayerPairSide:
          if (d != 4 || c != 5 || t.context.other == ContextId::kNone) {
            throw std::runtime_error("cap_v2::CapLibrary: kLayerPairSide requires dims=4, channels=5, valid other layer");
          }
          break;
        case ResponseKind::kLayerPairInteraction:
          if (d != 3 || c != 6 || t.context.other == ContextId::kNone) {
            throw std::runtime_error("cap_v2::CapLibrary: kLayerPairInteraction requires dims=3, channels=6, valid other layer");
          }
          break;
        case ResponseKind::kRetention:
          if (d != 2 || c != 1 || t.context.other == ContextId::kNone) {
            throw std::runtime_error("cap_v2::CapLibrary: kRetention requires dims=2, channels=1, valid cross layer");
          }
          break;
        case ResponseKind::kTransmission:
          if (d != 2 || c != 1 || t.context.other == ContextId::kNone || t.context.screen1 == ContextId::kNone) {
            throw std::runtime_error("cap_v2::CapLibrary: kTransmission requires dims=2, channels=1, valid pair and screen1");
          }
          break;
        case ResponseKind::kTransmissionInteraction:
          if (d != 3 || c != 1 || t.context.other == ContextId::kNone || t.context.screen1 == ContextId::kNone ||
              t.context.screen2 == ContextId::kNone) {
            throw std::runtime_error("cap_v2::CapLibrary: kTransmissionInteraction requires dims=3, channels=1, valid pair and screens");
          }
          break;
        default:
          throw std::runtime_error("cap_v2::CapLibrary: unsupported ResponseKind");
      }
    };

    std::map<std::pair<ResponseKind, ContextId>, std::size_t> seen_tensors;
    for (std::size_t i = 0; i < tensors.size(); ++i) {
      const auto& t = tensors[i];
      check_ctx(t.context);
      t.validate(axes);
      validate_tensor_schema(t);
      if (!seen_tensors.emplace(std::make_pair(t.kind, t.context), i).second) {
        throw std::runtime_error("cap_v2::CapLibrary: duplicate tensor (kind, context)");
      }
    }
  }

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

}  // namespace ircx::cap_v2
