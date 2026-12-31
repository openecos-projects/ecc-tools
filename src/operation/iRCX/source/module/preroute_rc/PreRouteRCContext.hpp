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

#include <initializer_list>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

#include "PreRouteRCEstimator.hpp"

namespace idb {
class IdbDesign;
}

namespace ircx {

struct PreRouteRCGrid
{
  int32_t micron_dbu = 0;
  std::vector<int32_t> x_edges, y_edges;
  std::vector<std::string> all_layer_names;
  int32_t bottom_active_layer = -1;  // Auto: skip the first layer on a multi-layer stack.
  int32_t nx() const noexcept { return static_cast<int32_t>(x_edges.size()) - 1; }
  int32_t ny() const noexcept { return static_cast<int32_t>(y_edges.size()) - 1; }
};

struct PreRouteRCOptions
{
  double cluster_gamma = 1.0;
  bool include_stdcell_metal = true;
  bool include_endpoint_extension = true;  // Extend whole-net wire rectangles by half the drawn width at each end.
  bool include_macro_metal = true;
  // Orthogonal adjacent layers default to quasi-static Miller k=1. Enable to include their signal capacitance in c_switching_ff.
  bool include_vertical_switching = false;
};

struct PreRouteRect
{
  int32_t xl, yl, xh, yh;
};

// All geometry is in DBU. Master shapes are local, placed boxes are absolute.
struct PreRouteRCGridSpec : PreRouteRCGrid
{
  struct Metal
  {
    int32_t layer;
    PreRouteRect rect;
  };
  struct Master
  {
    double area_dbu2;
    std::vector<Metal> obs_and_signal_pins;
  };
  struct Cell
  {
    std::size_t master;
    PreRouteRect bbox;
  };
  std::vector<WireRule> nominal;  // In routing order.
  std::vector<WireRule> extra;
  std::map<std::string, std::map<int32_t, std::size_t>, std::less<>> net_rules;  // Indices into extra.
  std::map<std::string, std::map<int32_t, int32_t>, std::less<>> net_via_cuts;   // Net -> lower routing layer -> cuts.
  std::set<std::string, std::less<>> shielded;
  std::vector<Metal> pdn;
  std::vector<Master> masters;
  std::vector<Cell> cells;
  std::vector<Metal> macro_metal;  // Placed BLOCK obstructions and power/ground ports.
};

struct PreRouteNetRC
{
  WireRC wire;
  double via_r_ohm = 0, via_c_ff = 0;
  double c_quiet_ff = 0;      // Ground, gate plane, static metal, shields, vias and, by default, all vertical coupling.
  double c_switching_ff = 0;  // Lateral coupling to unshielded signals plus optional adjacent-layer signal coupling.
  int32_t wire_vias = 0, pin_access_vias = 0;
  double total_r_ohm() const noexcept { return wire.r_ohm + via_r_ohm; }
  double total_c_ff() const noexcept { return wire.c_total_ff + via_c_ff; }
  double effective_c_ff(double miller_k) const noexcept { return c_quiet_ff + miller_k * c_switching_ff; }
  void addVia(ViaRC via, bool pin_access = false) noexcept;
};

struct PreRouteSegment
{
  int32_t layer, x1, y1, x2, y2;
};

struct PreRouteVia
{
  int32_t bottom_layer = 0;
  int32_t cut_count = 1;  // Nonpositive selects the net rule.
};

struct NoSignal
{
  Utilization sampleSegment(int32_t, int32_t, int32_t, int32_t, int32_t) const noexcept { return {}; }
};

class PreRouteRCContext
{
 public:
  static PreRouteRCContext fromSpec(PreRouteRCGridSpec spec, std::istream& captab, double temp_c, PreRouteRCOptions options = {});
  // An empty grid selects two placement rows per GCell. Supplied additional rules
  // occupy the first extraWire slots, before the design's automatically resolved NDRs.
  static PreRouteRCContext fromIdb(idb::IdbDesign* design, const std::string& captab_path, double temp_c, PreRouteRCGrid grid = {},
                                   PreRouteRCOptions options = {}, std::span<const WireRule> additional = {});

  static PreRouteRCContext fromIdb(idb::IdbDesign* design, std::istream& captab, double temp_c, PreRouteRCGrid grid = {}, PreRouteRCOptions options = {},
                                   std::span<const WireRule> additional = {});

  const PreRouteRCEstimator& estimator() const noexcept { return _rc; }
  const PreRouteRCGrid& gridInfo() const noexcept { return _grid; }
  bool includeEndpointExtension() const noexcept { return _include_endpoint_extension; }
  bool includeVerticalSwitching() const noexcept { return _include_vertical_switching; }
  WireId wireIdForNet(std::string_view net, int32_t layer) const;
  bool isNetShielded(std::string_view net) const;
  std::size_t shieldedNetCount() const noexcept { return _shielded.size(); }
  ViaId viaIdForLayer(int32_t bottom_layer) const;
  int32_t viaCutCountForNet(std::string_view net, int32_t bottom_layer) const;
  ViaRC viaRCForNet(std::string_view net, int32_t bottom_layer, int32_t cut_count = 0) const;
  double staticMetalMean(int32_t layer) const { return _means.at(layer).combined; }
  double pdnCoverageMean(int32_t layer) const { return _means.at(layer).pdn; }
  double macroMetalMean(int32_t layer) const { return _means.at(layer).macro; }
  double cellMetalMean(int32_t layer) const { return _means.at(layer).cell; }
  double cellMetalCoverage(int32_t layer, int32_t gx, int32_t gy) const noexcept;
  // Fraction of GCell area covered by static metal, without track-width normalization.
  double staticCoverage(int32_t layer, int32_t gx, int32_t gy) const noexcept;
  double staticVerticalEquiv(int32_t layer, int32_t gx, int32_t gy) const noexcept;
  Utilization combineUtilization(int32_t layer, int32_t gx, int32_t gy, Utilization signal, bool shielded = false) const noexcept;

  WireRC estimateSegment(int32_t layer, int32_t x1, int32_t y1, int32_t x2, int32_t y2, WireId wire, bool shielded = false) const;

  // A visitor preserves sub-GCell changes even on a different router grid.
  // A sample-only provider supplies one effective utilization per clipped interval.
  template <typename SignalSampler>
  WireRC estimateSegment(int32_t layer, int32_t x1, int32_t y1, int32_t x2, int32_t y2, WireId wire, const SignalSampler& sampler, bool shielded = false) const
  {
    WireRC total;
    visitSegmentRC({layer, x1, y1, x2, y2}, wire, sampler, shielded,
                   [&](PreRouteSegment, int32_t, int32_t, Utilization, const WireRC& rc) { accumulate(total, rc); });
    return total;
  }

  // Each callback gets the clipped context GCell and one raw sampler interval.
  // Finer samples repeat the same cell endpoints. Split their capacitances before
  // summing them into a single section. Endpoint extension is a whole-net operation.
  template <typename SignalSampler, typename Emit>
  void visitSegmentRC(PreRouteSegment segment, WireId wire, const SignalSampler& sampler, bool shielded, Emit&& emit) const
  {
    const int32_t layer = segment.layer;
    auto integrate = [&](int32_t gx, int32_t gy, PreRouteSegment s, double length) {
      auto add = [&](double um, Utilization u) { emit(s, gx, gy, u, _rc.wireRC(wire, um, combineUtilization(layer, gx, gy, u, shielded))); };
      if constexpr (requires { sampler.visitSegment(layer, s.x1, s.y1, s.x2, s.y2, add); }) {
        sampler.visitSegment(layer, s.x1, s.y1, s.x2, s.y2, add);
      } else {
        add(length, sampler.sampleSegment(layer, s.x1, s.y1, s.x2, s.y2));
      }
    };
    traverse(segment, &integrate,
             [](void* fn, int32_t gx, int32_t gy, PreRouteSegment s, double length) { (*static_cast<decltype(integrate)*>(fn))(gx, gy, s, length); });
  }

  // One multiplier per layer, using the resolved rule for each centerline.
  std::vector<double> endpointScales(std::span<const PreRouteSegment> wires, std::span<const WireId> rules) const;

  // Return quiet and switching capacitance using signal occupancy before static metal is added.
  // static_same is raw area coverage. Adjacent layers use equivalent track occupancy.
  // Shielding makes all lateral coupling quiet independently of vertical switching.
  static std::pair<double, double> splitCapacitance(int32_t layer, Utilization signal, double static_below, double static_above, const WireRC& rc,
                                                    bool shielded = false, bool include_vertical_switching = false, double static_same = 0.0) noexcept;

  std::pair<double, double> splitIntervalCapacitance(int32_t layer, int32_t gx, int32_t gy, Utilization signal, const WireRC& rc, bool shielded) const noexcept
  {
    return splitCapacitance(layer, signal, staticVerticalEquiv(layer - 1, gx, gy), staticVerticalEquiv(layer + 1, gx, gy), rc, shielded,
                            _include_vertical_switching, staticCoverage(layer, gx, gy));
  }

  // Wire segments and lower-layer indices of adjacent cuts, with optional signal sampling.
  template <typename SignalSampler = NoSignal>
  PreRouteNetRC estimateRoute(std::string_view net, std::span<const PreRouteSegment> wires, std::span<const int32_t> vias = {},
                              const SignalSampler& sampler = {}, std::optional<bool> shielded = {}) const
  {
    auto result = estimateWires(net, wires, sampler, shielded);
    for (auto layer : vias)
      result.addVia(viaRCForNet(net, layer));
    return result;
  }

  template <typename SignalSampler = NoSignal>
  PreRouteNetRC estimateRoute(std::string_view net, std::span<const PreRouteSegment> wires, std::span<const PreRouteVia> vias,
                              const SignalSampler& sampler = {}, std::optional<bool> shielded = {}) const
  {
    auto result = estimateWires(net, wires, sampler, shielded);
    for (const auto& v : vias)
      result.addVia(viaRCForNet(net, v.bottom_layer, v.cut_count));
    return result;
  }

  // Keep calls with an empty braced via list unambiguous between the two spans.
  template <typename SignalSampler = NoSignal>
  PreRouteNetRC estimateRoute(std::string_view net, std::span<const PreRouteSegment> wires, std::initializer_list<int32_t> vias,
                              const SignalSampler& sampler = {}, std::optional<bool> shielded = {}) const
  {
    return estimateRoute(net, wires, std::span<const int32_t>(vias), sampler, shielded);
  }

  static void accumulate(WireRC& total, const WireRC& part) noexcept;

  // Layer-wide endpoint extension changes the drawn area, not centerline resistance.
  static PreRouteNetRC sumWireLayers(std::span<const PreRouteNetRC> layers, std::span<const double> scales)
  {
    if (layers.size() != scales.size())
      throw std::invalid_argument("Expected one endpoint scale per layer");
    PreRouteNetRC result;
    for (std::size_t l = 0; l < layers.size(); ++l) {
      const auto& part = layers[l];
      auto wire = part.wire;
      wire.c_total_ff *= scales[l];
      wire.c_ground_ff *= scales[l];
      wire.c_below_ff *= scales[l];
      wire.c_above_ff *= scales[l];
      wire.c_lateral_ff *= scales[l];
      accumulate(result.wire, wire);
      result.c_quiet_ff += part.c_quiet_ff * scales[l];
      result.c_switching_ff += part.c_switching_ff * scales[l];
    }
    return result;
  }

 private:
  template <typename SignalSampler>
  PreRouteNetRC estimateWires(std::string_view net, std::span<const PreRouteSegment> wires, const SignalSampler& sampler, std::optional<bool> shielded) const
  {
    const bool shield = shielded.value_or(isNetShielded(net));
    std::vector<PreRouteNetRC> layers(_means.size());
    std::vector<WireId> rules;
    rules.reserve(wires.size());
    for (auto s : wires) {
      if (s.layer < 0)
        throw std::out_of_range("RC segment layer");
      const auto wire = wireIdForNet(net, s.layer);
      rules.push_back(wire);
      auto& part = layers.at(static_cast<std::size_t>(s.layer));
      visitSegmentRC(s, wire, sampler, shield, [&](PreRouteSegment, int32_t gx, int32_t gy, Utilization signal, const WireRC& rc) {
        accumulate(part.wire, rc);
        auto [quiet, switching] = splitIntervalCapacitance(s.layer, gx, gy, signal, rc, shield);
        part.c_quiet_ff += quiet;
        part.c_switching_ff += switching;
      });
    }
    const auto scales = endpointScales(wires, rules);
    return sumWireLayers(layers, scales);
  }

  struct Means
  {
    double pdn = 0, macro = 0, cell = 0, combined = 0;
  };
  PreRouteRCContext(PreRouteRCGridSpec&& spec, PreRouteRCEstimator&& rc, PreRouteRCOptions options);
  std::size_t index(int32_t l, int32_t x, int32_t y) const noexcept;
  bool inside(int32_t l, int32_t x, int32_t y) const noexcept;
  void traverse(PreRouteSegment segment, void* data, void (*visit)(void*, int32_t, int32_t, PreRouteSegment, double)) const;
  PreRouteRCGrid _grid;
  PreRouteRCEstimator _rc;
  decltype(PreRouteRCGridSpec::net_rules) _rules;
  decltype(PreRouteRCGridSpec::net_via_cuts) _via_cuts;
  decltype(PreRouteRCGridSpec::shielded) _shielded;
  std::vector<Means> _means;
  bool _include_endpoint_extension;
  bool _include_vertical_switching;
  std::vector<double> _width_pitch, _width_um;
  std::vector<float> _static, _cells;
};

}  // namespace ircx
