// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "FieldStackAdapter.hpp"
#include "ProcessReader.hpp"
#include "signoff/CapLibraryIO.hpp"

namespace ircx::test {

// Small analytic responses keep fixture expectations independent of solver discretization.
// For open wires C_ref = 1 + 10 W - 0.25 per neighbor, in fF/um. The gap samples distinguish
// scaled and etched coordinates. Opposite directions have deliberately different pair values.
inline signoff::CapLibrary fixtureLibrary(const field_solver::FieldStack& stack)
{
  using namespace signoff;
  CapLibrary lib;
  lib.header.process_fingerprint = field_solver::FieldStackAdapter::processFingerprint(stack);
  lib.header.half_node_scale = stack.geometry_scale;
  lib.header.background_er = stack.background_er;
  for (const auto& layer : stack.routing_layers) {
    lib.layers.push_back(
        {layer.process_name, layer.wmin, layer.smin, layer.nominal_width, layer.z0, layer.z1, layer.side_tangent});
  }
  const std::vector<double> width{.2}, unit{1.}, gaps{.005, .025, .12, .2, .22, .46};
  const std::vector<double> offsets{0., 5.}, zero{0.}, coverage{0., .5, 1.};
  auto add = [&](ResponseKind kind, std::initializer_list<std::span<const double>> axes, const std::vector<float>& row) {
    forEachContext(kind, lib.layers.size(), [&](ContextId ctx) {
      auto tensor = lib.makeTensor(kind, ctx, axes);
      tensor.payload = row;
      if (kind == ResponseKind::kIsolated) lib.area_coeffs.push_back({ctx, 10., 0., 0.});
      if (kind == ResponseKind::kLayerPair && ctx.master > ctx.other) {
        tensor.payload[0] = tensor.payload[4] = 2.f;
      }
      lib.tensors.push_back(std::move(tensor));
    });
  };
  add(ResponseKind::kIsolated, {width}, {1, 0, 0});
  add(ResponseKind::kLateralSide, {unit, gaps, unit},
      {-.25, 0, 0, 1, -.25, 0, 0, 1.5, -.25, 0, 0, 2, -.25, 0, 0, 3, -.25, 0, 0, 4, -.25, 0, 0, 5});
  add(ResponseKind::kLateralInteraction, {unit, unit, unit}, {0, 0, 0, 0, 0});
  add(ResponseKind::kLayerPair, {unit, unit, offsets}, {1, 0, 0, 0, 1, 0, 0, 0});
  add(ResponseKind::kLayerPairSide, {unit, unit, offsets, unit}, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0});
  add(ResponseKind::kLayerPairInteraction, {zero, unit, unit}, {0, 0, 0, 0, 0, 0});
  add(ResponseKind::kTransmission, {coverage, unit}, {1, .25, 0});
  add(ResponseKind::kTransmissionInteraction, {zero, zero, zero}, {1.5});
  lib.validate();
  lib.buildIndices();
  return lib;
}

// Resistance cases supply only the ITF properties under test. Complete their stack consistently,
// keeping the original conductor order, names and resistance properties.
inline void writeSignoffFixture(const std::filesystem::path& itf, const std::filesystem::path& table, std::string text)
{
  if (text.find("CONDUCTOR") == std::string::npos && text.find("VIA ") != std::string::npos) {
    text += "\nCONDUCTOR reference { THICKNESS=.1 RPSQ=.1 }";
  }
  std::size_t pos = 0;
  int level = 0;
  while ((pos = text.find("CONDUCTOR ", pos)) != std::string::npos) {
    pos = text.find('{', pos);
    if (pos == std::string::npos) break;
    const auto fields = text.substr(pos, text.find('}', pos) - pos);
    std::string geometry = " HEIGHT=" + std::to_string(++level * .5);
    if (fields.find("WMIN") == std::string::npos) geometry += " WMIN=.1";
    if (fields.find("SMIN") == std::string::npos) geometry += " SMIN=.1";
    text.insert(++pos, geometry + " ");
  }
  text += "\nDIELECTRIC ILD { HEIGHT=0 THICKNESS=5 ER=4 }\n";
  std::ofstream(itf) << text;
  const auto parsed = readProcessFile(itf.string());
  // Invalid ITF tests exercise the normal DataManager diagnostic path.
  if (parsed && !parsed.technology->conductors.empty()) {
    const auto stack = field_solver::FieldStackAdapter::build(*parsed.technology);
    signoff::writeCapLibraryFile(table.string(), fixtureLibrary(stack));
  }
}

}  // namespace ircx::test
