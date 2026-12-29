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
#include "CapLibrary.hpp"

#include <set>

namespace ircx::signoff {
namespace {

enum class ContextFamily
{
  kBase,
  kPair,
  kAdjacent,
  kOneScreen,
  kTwoScreens
};
enum class Role
{
  kWidth,
  kGap,
  kOffset,
  kSignedOffset,
  kCoverage,
  kPitchOverHeight,
  kAlignment
};

struct AxisSpec
{
  Role role;
  AxisInterp interp = AxisInterp::kLinear;

  AxisTransform transform() const
  {
    return role == Role::kWidth || role == Role::kGap || role == Role::kPitchOverHeight ? AxisTransform::kLog
                                                                                        : AxisTransform::kLinear;
  }
};

struct ResponseSchema
{
  ResponseKind kind;
  const char* name;
  ContextFamily family;
  std::vector<AxisSpec> axes;
  std::vector<ValueTransform> channels;
  std::vector<AxisSpec> extended_axes{};
};

constexpr AxisSpec width{Role::kWidth}, gap{Role::kGap}, coverage{Role::kCoverage};
constexpr auto linear = ValueTransform::kLinear;
constexpr auto positive = ValueTransform::kLogPositive;
constexpr auto pchip = AxisInterp::kPchip;

// Axes are in payload order. A lateral joint residual can also resolve both neighbor widths.
const std::array<ResponseSchema, 8> schemas{{
    {ResponseKind::kIsolated, "isolated", ContextFamily::kBase, {{Role::kWidth, pchip}}, {linear, linear, linear}},
    {ResponseKind::kLateralSide,
     "lateral side",
     ContextFamily::kBase,
     {width, {Role::kGap, pchip}, width},
     {linear, linear, linear, positive}},
    {ResponseKind::kLateralInteraction,
     "lateral interaction",
     ContextFamily::kBase,
     {width, gap, gap},
     {linear, linear, linear, linear, linear},
     {width, gap, width, gap, width}},
    {ResponseKind::kLayerPair,
     "layer pair",
     ContextFamily::kPair,
     {width, width, {Role::kOffset, pchip}},
     {positive, linear, linear, linear}},
    {ResponseKind::kLayerPairSide,
     "layer pair side",
     ContextFamily::kAdjacent,
     {width, width, {Role::kSignedOffset, pchip}, gap},
     {linear, linear, linear, linear, linear}},
    {ResponseKind::kLayerPairInteraction,
     "layer pair interaction",
     ContextFamily::kAdjacent,
     {{Role::kOffset}, gap, gap},
     {linear, linear, linear, linear, linear, linear}},
    {ResponseKind::kTransmission,
     "transmission",
     ContextFamily::kOneScreen,
     {{Role::kCoverage, pchip}, {Role::kPitchOverHeight}},
     {linear}},
    {ResponseKind::kTransmissionInteraction,
     "transmission interaction",
     ContextFamily::kTwoScreens,
     {coverage, coverage, {Role::kAlignment}},
     {linear}},
}};

const ResponseSchema& schemaFor(ResponseKind kind)
{
  const auto index = static_cast<std::size_t>(kind);
  if (index >= schemas.size() || schemas[index].kind != kind) {
    throw std::runtime_error("signoff: unknown response kind");
  }
  return schemas[index];
}

const std::vector<AxisSpec>& axesFor(const ResponseSchema& schema, std::size_t dims)
{
  if (dims == schema.axes.size()) return schema.axes;
  if (dims != 0 && dims == schema.extended_axes.size()) return schema.extended_axes;
  throw std::runtime_error(std::string("signoff: invalid tensor dimensions for ") + schema.name);
}

bool matchesAxis(const AxisDef& axis, AxisSpec spec)
{
  if (axis.interp != spec.interp || axis.transform != spec.transform()) return false;
  if (axis.transform == AxisTransform::kLog || spec.role == Role::kSignedOffset) return true;
  if (axis.knots.front() < 0.0) return false;
  return spec.role == Role::kOffset || axis.knots.back() <= 1.0;
}

}  // namespace

TensorTable CapLibrary::makeTensor(ResponseKind kind, ContextId context,
                                   std::initializer_list<std::span<const double>> knots)
{
  const auto& schema = schemaFor(kind);
  const auto& specs = axesFor(schema, knots.size());
  TensorTable tensor{kind, context, {}, schema.channels, {}};
  tensor.axis_ids.reserve(specs.size());
  for (const auto samples : knots) {
    const auto spec = specs[tensor.axis_ids.size()];
    const auto found = std::find_if(axes.begin(), axes.end(), [&](const AxisDef& axis) {
      return axis.transform == spec.transform() && axis.interp == spec.interp && std::ranges::equal(axis.knots, samples);
    });
    tensor.axis_ids.push_back(static_cast<std::uint32_t>(found - axes.begin()));
    if (found == axes.end()) {
      AxisDef axis{spec.transform(), spec.interp, {samples.begin(), samples.end()}};
      axis.validate();
      if (!matchesAxis(axis, spec)) throw std::runtime_error(std::string("signoff: invalid axis for ") + schema.name);
      axes.push_back(std::move(axis));
    }
  }
  return tensor;
}

void forEachContext(ResponseKind kind, std::size_t count, const std::function<void(ContextId)>& visit)
{
  if (count == 0 || count > 256) throw std::runtime_error("signoff: invalid layer count");
  const auto family = schemaFor(kind).family;
  // Enumerate the substrate/open case first, then all bounding planes outside the pair.
  auto with_planes = [&](ContextId ctx, int low, int high) {
    for (int below = -1; below < low; ++below) {
      ctx.lower = below < 0 ? ContextId::kSubstrate : static_cast<std::uint16_t>(below);
      ctx.upper = ContextId::kOpen;
      visit(ctx);
      for (ctx.upper = high + 1; ctx.upper < count; ++ctx.upper) visit(ctx);
    }
  };
  for (std::uint16_t m = 0; m < count; ++m) {
    if (family == ContextFamily::kBase) {
      with_planes({m}, m, m);
      continue;
    }
    for (std::uint16_t other = 0; other < count; ++other) {
      const int span = std::abs(m - other);
      if (span == 0 || span > kMaxPairSpan) continue;
      ContextId ctx{m};
      ctx.other = other;
      if (family == ContextFamily::kPair || family == ContextFamily::kAdjacent) {
        if (span == 1) with_planes(ctx, std::min(m, other), std::max(m, other));
        else if (family == ContextFamily::kPair) visit(ctx);
        continue;
      }
      // Transmission is reciprocal. Store one ascending pair and ordered interior screens.
      ctx.lower = ctx.upper = ContextId::kNone;
      for (ctx.screen1 = m + 1; ctx.screen1 < other; ++ctx.screen1) {
        if (family == ContextFamily::kOneScreen) visit(ctx);
        else
          for (ctx.screen2 = ctx.screen1 + 1; ctx.screen2 < other; ++ctx.screen2) visit(ctx);
      }
    }
  }
}

void CapLibrary::validate() const
{
  if (header.major_version != kFormatMajor || header.minor_version != kFormatMinor) {
    throw std::runtime_error("signoff: unsupported captab version, expected 3.0");
  }
  const auto positive_finite = [](double value) { return std::isfinite(value) && value > 0.0; };
  if (!positive_finite(header.lateral_window_um) || !positive_finite(header.half_node_scale)
      || !positive_finite(header.background_er) || header.process_fingerprint.empty()) {
    throw std::runtime_error("signoff: invalid process metadata");
  }
  std::set<std::string_view> names;
  for (const auto& layer : layers) {
    if (layer.name.empty() || !names.insert(layer.name).second || !positive_finite(layer.wmin_um)
        || !positive_finite(layer.smin_um) || !positive_finite(layer.nominal_width_um) || !std::isfinite(layer.z0_um)
        || !std::isfinite(layer.z1_um) || layer.z1_um <= layer.z0_um || !std::isfinite(layer.side_tangent)) {
      throw std::runtime_error("signoff: invalid or duplicate process layer " + layer.name);
    }
  }
  for (const auto& axis : axes) axis.validate();

  std::set<ContextId> areas;
  for (const auto& area : area_coeffs) {
    for (double value : {area.area_ref_ff_per_um2, area.area_below_ff_per_um2, area.area_above_ff_per_um2}) {
      if (!std::isfinite(value) || value < 0.0) throw std::runtime_error("signoff: invalid area coefficient");
    }
    if (!areas.insert(area.context).second) throw std::runtime_error("signoff: duplicate area coefficient");
  }

  std::set<std::pair<ResponseKind, ContextId>> inventory;
  for (const auto& tensor : tensors) {
    const auto& schema = schemaFor(tensor.kind);
    const auto& roles = axesFor(schema, tensor.dims());
    if (tensor.channel_transforms != schema.channels) {
      throw std::runtime_error(std::string("signoff: invalid channels for ") + schema.name);
    }
    tensor.validate(axes);
    for (std::size_t i = 0; i < roles.size(); ++i) {
      if (!matchesAxis(axes[tensor.axis_ids[i]], roles[i])) {
        throw std::runtime_error(std::string("signoff: invalid axis for ") + schema.name);
      }
    }
    if (!inventory.emplace(tensor.kind, tensor.context).second) throw std::runtime_error("signoff: duplicate tensor");
  }
  for (const auto& schema : schemas) {
    forEachContext(schema.kind, layers.size(), [&](ContextId ctx) {
      if (schema.kind == ResponseKind::kIsolated && !areas.erase(ctx)) {
        throw std::runtime_error("signoff: missing area coefficient for " + layers[ctx.master].name);
      }
      if (!inventory.erase({schema.kind, ctx})) {
        throw std::runtime_error(std::string("signoff: missing ") + schema.name + " tensor for " + layers[ctx.master].name);
      }
    });
  }
  if (!inventory.empty() || !areas.empty()) throw std::runtime_error("signoff: invalid response context");
}

}  // namespace ircx::signoff
