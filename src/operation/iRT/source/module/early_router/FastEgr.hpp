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
#pragma once

#include <algorithm>
#include <any>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace irt {

// Default Jacobi equilibrium iterations when FastEgrRefreshConfig::num_iters is unset.
constexpr int32_t kFastEgrDefaultSoftLIters = 3;
constexpr int32_t kFastEgrDefaultSoftZIters = 5;

constexpr int8_t kFastEgrDirHFirst = 0;
constexpr int8_t kFastEgrDirVFirst = 1;
constexpr int8_t kFastEgrDirStraight = 2;
constexpr int8_t kFastEgrDirUnknown = -1;

struct FastEgrGridSpec
{
  bool uniform_mode = true;
  double xl = 0.0;
  double yl = 0.0;
  double xh = 0.0;
  double yh = 0.0;
  int32_t nx = 0;
  int32_t ny = 0;
  int32_t track_gcell_pitch_num = 15;
};

struct FastEgrInitConfig
{
  FastEgrGridSpec grid_spec;
  std::string bottom_routing_layer;
  std::string top_routing_layer;
  bool skip_bottom_layer = false;
  int32_t num_threads = 0;
  bool build_netlist_from_idb = true;
  float local_route_span_tracks = 15.0f;
};

struct FastEgrRefreshConfig
{
  std::optional<int32_t> num_iters;  // Unset: kFastEgrDefaultSoftZIters if enable_soft_z else kFastEgrDefaultSoftLIters.
  bool enable_soft_z = false;
  bool reset_history = false;
  bool update_history = true;
  bool return_topology = false;
  bool return_soft_l_prob = true;
  bool return_hard_l_dir = true;
  bool compute_inflation_map = false;

  int32_t resolvedNumIters() const { return num_iters.value_or(enable_soft_z ? kFastEgrDefaultSoftZIters : kFastEgrDefaultSoftLIters); }
};

struct FastEgrExternalSteinerInput
{
  const float* newx = nullptr;
  const float* newy = nullptr;
  int32_t num_vertices = 0;
  const int32_t* flat_pin_from = nullptr;
  const int32_t* flat_pin_to = nullptr;
  const int32_t* edge_net_id = nullptr;
  int32_t num_edges = 0;
  int32_t num_real_pins = 0;
  const int32_t* ignored_net_ids = nullptr;
  int32_t num_ignored_nets = 0;
  const uint8_t* pin_movable = nullptr;  // One flag per real pin, all movable by default.
};

struct FastEgrExternalPinNetlistInput
{
  const float* pin_x = nullptr;
  const float* pin_y = nullptr;
  int32_t num_pins = 0;
  const int32_t* flat_net2pin = nullptr;
  int32_t num_net2pin = 0;
  const int32_t* flat_net2pin_start = nullptr;
  int32_t num_nets = 0;
  const int32_t* ignored_net_ids = nullptr;
  int32_t num_ignored_nets = 0;
  const uint8_t* pin_movable = nullptr;  // All pins are movable when omitted.
};

struct FastEgrStaticLayerSpec
{
  bool horizontal = false;
  double pitch = 0.0;
  double spacing = 0.0;
  double min_width = 0.0;
  double track_origin = 0.0;
  bool has_track_origin = false;
};

struct FastEgrStaticObsRect
{
  int32_t layer = 0;
  double xl = 0.0;
  double yl = 0.0;
  double xh = 0.0;
  double yh = 0.0;
  bool is_hard_macro = false;
  bool is_pg = false;  // Cell rail in master geometry, SPECIALNETS metal in fixed geometry.
};

// Accessible preferred directions on active layers. Zero means below the active stack.
constexpr uint8_t kFastEgrAccessH = 1;
constexpr uint8_t kFastEgrAccessV = 2;

struct FastEgrMaster
{
  std::vector<FastEgrStaticObsRect> metal;  // Oriented PIN, OBS and via rectangles relative to the node.
  std::vector<uint8_t> pin_access;          // Non-PG terminals for the external pin average.
  int32_t instances = 0;                    // Multiplicity when node_master is omitted.
};

// Pins are grouped by net. node=-1 denotes an absolute pin, otherwise x/y are offsets.
struct FastEgrNetlist
{
  std::vector<float> node_x;
  std::vector<float> node_y;
  std::vector<float> pin_x;
  std::vector<float> pin_y;
  std::vector<int32_t> pin_node;
  std::vector<int32_t> offsets{0};
  std::vector<uint8_t> node_movable;  // Empty for an all-movable synthetic netlist.
  std::vector<FastEgrMaster> masters;
  std::vector<int32_t> node_master;  // -1 for nodes without a movable footprint.
  std::vector<uint8_t> pin_access;   // One access mask per routed pin, independent of metal.
};

struct FastEgrResult
{
  std::vector<float> raw_capacity_h;
  std::vector<float> raw_capacity_v;
  std::vector<float> fix_usage_h;
  std::vector<float> fix_usage_v;
  std::vector<float> mov_usage_h;
  std::vector<float> mov_usage_v;
  std::vector<float> wire_demand_h;
  std::vector<float> wire_demand_v;
  std::vector<float> via_demand_h;
  std::vector<float> via_demand_v;
  std::vector<float> overflow_h;
  std::vector<float> overflow_v;
  // L probability and hard direction describe the scalar alternative even with soft Z enabled.
  std::vector<float> soft_l_prob;
  std::vector<float> inflation_overflow;
  double est_shorts = 0.0;
  double gr_wirelength = 0.0;
  double gr_num_vias = 0.0;
  int32_t soft_z_edge_count = 0;
  float inflation_ovfl_max = 0.0f;
  float inflation_ovfl_mean = 0.0f;
  float inflation_ovfl_bin_ratio = 0.0f;
  std::vector<uint8_t> macro_block_h;
  std::vector<uint8_t> macro_block_v;
  std::vector<int8_t> hard_l_dir;
  std::vector<int32_t> z_edge_indices;  // Only edges whose highest-weight pattern is a Z.
  std::vector<int32_t> z_seg_edge_idx;
  std::vector<int32_t> edge_from;
  std::vector<int32_t> edge_to;
  std::vector<int32_t> edge_net_id;
  std::vector<float> z_seg_x1;
  std::vector<float> z_seg_y1;
  std::vector<float> z_seg_x2;
  std::vector<float> z_seg_y2;
  std::vector<float> steiner_x;
  std::vector<float> steiner_y;
  int32_t num_overflow_nets = 0;
  int32_t macro_detour_edge_count = 0;
  int32_t total_diagonal_edges = 0;
  int32_t total_straight_edges = 0;
  float h_util_max = 0.0f;
  float v_util_max = 0.0f;
  float h_util_top1pct = 0.0f;
  float v_util_top1pct = 0.0f;
  float moved_ratio = 0.0f;
  float flip_ratio = 0.0f;
  bool history_reset_triggered = false;
  double elapsed_ms = 0.0;
  double prep_ms = 0.0;
  double topo_ms = 0.0;
  double solver_ms = 0.0;
  double output_ms = 0.0;
  double expected_bends = 0.0;
};

using FastEgrOptions = std::map<std::string, std::any>;

inline std::string optionString(const std::any& value)
{
  if (auto* ptr = std::any_cast<std::string>(&value)) {
    return *ptr;
  }
  if (auto* ptr = std::any_cast<const char*>(&value)) {
    if (*ptr == nullptr) {
      throw std::invalid_argument("Null string FastEGR option");
    }
    return *ptr;
  }
  if (auto* ptr = std::any_cast<int>(&value)) {
    return std::to_string(*ptr);
  }
  if (auto* ptr = std::any_cast<bool>(&value)) {
    return *ptr ? "true" : "false";
  }
  throw std::invalid_argument("Invalid FastEGR option type");
}

template <class T>
void readOption(const FastEgrOptions& options, const std::string& name, T& out)
{
  auto it = options.find("-" + name);
  if (it == options.end()) {
    it = options.find(name);
  }
  if (it == options.end()) {
    return;
  }
  if (auto* ptr = std::any_cast<T>(&it->second)) {
    if constexpr (std::is_floating_point_v<T>) {
      if (!std::isfinite(*ptr)) {
        throw std::invalid_argument("Nonfinite number for " + name);
      }
    }
    out = *ptr;
    return;
  }
  if constexpr (std::is_floating_point_v<T>) {
    if (auto* ptr = std::any_cast<double>(&it->second)) {
      const T narrowed = static_cast<T>(*ptr);
      if (!std::isfinite(*ptr) || !std::isfinite(narrowed)) {
        throw std::invalid_argument("Nonfinite number for " + name);
      }
      out = narrowed;
      return;
    }
    if (auto* ptr = std::any_cast<float>(&it->second)) {
      const T narrowed = static_cast<T>(*ptr);
      if (!std::isfinite(*ptr) || !std::isfinite(narrowed)) {
        throw std::invalid_argument("Nonfinite number for " + name);
      }
      out = narrowed;
      return;
    }
  }
  const std::string text = optionString(it->second);
  if constexpr (std::is_same_v<T, std::string>) {
    out = text;
  } else if constexpr (std::is_same_v<T, bool>) {
    if (text == "true" || text == "True" || text == "1") {
      out = true;
    } else if (text == "false" || text == "False" || text == "0") {
      out = false;
    } else {
      throw std::invalid_argument("Invalid boolean for " + name);
    }
  } else {
    size_t end_pos = 0;
    if constexpr (std::is_integral_v<T>) {
      out = static_cast<T>(std::stoi(text, &end_pos));
    } else {
      const double parsed = std::stod(text, &end_pos);
      const T narrowed = static_cast<T>(parsed);
      if (!std::isfinite(parsed) || !std::isfinite(narrowed)) {
        throw std::invalid_argument("Nonfinite number for " + name);
      }
      out = narrowed;
    }
    if (end_pos != text.size()) {
      throw std::invalid_argument("Invalid number for " + name);
    }
  }
}

inline FastEgrInitConfig fastEgrInitOptions(const FastEgrOptions& options)
{
  FastEgrInitConfig config;
  readOption(options, "bottom_routing_layer", config.bottom_routing_layer);
  readOption(options, "top_routing_layer", config.top_routing_layer);
  readOption(options, "skip_bottom_layer", config.skip_bottom_layer);
  readOption(options, "num_threads", config.num_threads);
  readOption(options, "build_netlist_from_idb", config.build_netlist_from_idb);
  readOption(options, "uniform_mode", config.grid_spec.uniform_mode);
  readOption(options, "xl", config.grid_spec.xl);
  readOption(options, "yl", config.grid_spec.yl);
  readOption(options, "xh", config.grid_spec.xh);
  readOption(options, "yh", config.grid_spec.yh);
  readOption(options, "nx", config.grid_spec.nx);
  readOption(options, "ny", config.grid_spec.ny);
  readOption(options, "track_gcell_pitch_num", config.grid_spec.track_gcell_pitch_num);
  readOption(options, "local_route_span_tracks", config.local_route_span_tracks);
  return config;
}

inline FastEgrRefreshConfig fastEgrRefreshOptions(const FastEgrOptions& options)
{
  FastEgrRefreshConfig config;
  if (options.find("num_iters") != options.end()) {
    int32_t iters = 0;
    readOption(options, "num_iters", iters);
    config.num_iters = iters;
  }
  readOption(options, "enable_congestion_z", config.enable_soft_z);
  readOption(options, "enable_soft_z", config.enable_soft_z);
  readOption(options, "reset_history", config.reset_history);
  readOption(options, "update_history", config.update_history);
  readOption(options, "return_topology", config.return_topology);
  readOption(options, "return_soft_l_prob", config.return_soft_l_prob);
  readOption(options, "return_hard_l_dir", config.return_hard_l_dir);
  readOption(options, "compute_inflation_map", config.compute_inflation_map);
  return config;
}

// Inclusive span with a constant stride in the flattened grid.
struct FastEgrSpan
{
  int32_t first = 0;
  int32_t last = 0;
  int32_t stride = 1;
  double left = 0.0;
  double right = 0.0;

  template <class T>
  double cost(const std::vector<T>& prefix) const
  {
    auto value = [&](int32_t bin_idx) { return prefix[bin_idx + stride] - prefix[bin_idx]; };
    if (first == last) {
      return left * value(first);
    }
    return left * value(first) + right * value(last) + (prefix[last] - prefix[first + stride]);
  }
};

class FastEgrGrid
{
 public:
  FastEgrGrid(FastEgrGridSpec spec, double pitch_x, double pitch_y);

  std::vector<double> x_edges;
  std::vector<double> y_edges;
  int32_t nx = 0;
  int32_t ny = 0;

  // function
  int32_t xToBin(double x) const;
  int32_t yToBin(double y) const;
  FastEgrSpan span(bool horizontal, double a, double b, int32_t line) const;
  FastEgrSpan span(bool horizontal, double a, double b, int32_t line, int32_t bin_a, int32_t bin_b) const;

  template <class T, class Src>
  void prefixInParallel(bool horizontal, const std::vector<Src>& values, std::vector<T>& prefix_sum, int32_t num_threads) const
  {
    if (horizontal) {
      const int32_t y_tile = ny >= 256 ? (num_threads <= 4 ? 64 : 32) : 16;
      const int32_t num_tiles = (ny + y_tile - 1) / y_tile;
#pragma omp for nowait
      for (int32_t tile = 0; tile < num_tiles; ++tile) {
        const int32_t y0 = tile * y_tile;
        const int32_t y1 = std::min(y0 + y_tile, ny);
        for (int32_t y = y0; y < y1; ++y) {
          prefix_sum[y] = static_cast<T>(0);
        }
        for (int32_t x = 0; x < nx; ++x) {
          const T* prev = prefix_sum.data() + static_cast<size_t>(x) * ny;
          T* cur = prefix_sum.data() + static_cast<size_t>(x + 1) * ny;
          const Src* src = values.data() + static_cast<size_t>(x) * ny;
          for (int32_t y = y0; y < y1; ++y) {
            cur[y] = prev[y] + static_cast<T>(src[y]);
          }
        }
      }
      return;
    }
#pragma omp for nowait
    for (int32_t x = 0; x < nx; ++x) {
      T* dst = prefix_sum.data() + static_cast<size_t>(x) * (ny + 1);
      const Src* src = values.data() + static_cast<size_t>(x) * ny;
      T acc = static_cast<T>(0);
      dst[0] = acc;
      for (int32_t y = 0; y < ny; ++y) {
        acc += static_cast<T>(src[y]);
        dst[y + 1] = acc;
      }
    }
  }

  template <class Out = void, class Src>
  auto prefix(bool horizontal, const std::vector<Src>& values, int32_t num_threads = 1) const -> std::vector<std::conditional_t<std::is_void_v<Out>, Src, Out>>
  {
    using T = std::conditional_t<std::is_void_v<Out>, Src, Out>;
    num_threads = std::max(1, num_threads);
    std::vector<T> prefix_sum(horizontal ? static_cast<size_t>(nx + 1) * ny : static_cast<size_t>(nx) * (ny + 1));
#pragma omp parallel num_threads(num_threads)
    {
      prefixInParallel(horizontal, values, prefix_sum, num_threads);
    }
    return prefix_sum;
  }

  template <class T>
  double cost(bool horizontal, double a, double b, int32_t line, const std::vector<T>& prefix_sum) const
  {
    return cost(span(horizontal, a, b, line), horizontal ? 0 : line, prefix_sum);
  }

  template <class T>
  double cost(FastEgrSpan seg_span, int32_t row_offset, const std::vector<T>& prefix_sum) const
  {
    seg_span.first += row_offset;
    seg_span.last += row_offset;
    return seg_span.cost(prefix_sum);
  }

 private:
  bool _uniform = true;
};

struct FastEgrLayerSupply
{
  FastEgrStaticLayerSpec spec;
  std::vector<float> raw_cap;
  std::vector<float> fix_usage;
};

struct FastEgrSupply : FastEgrResult
{
  double bottom_layer_pitch = 0.0;
  bool bottom_layer_horizontal = false;
  std::vector<FastEgrLayerSupply> layers;
};

struct FastEgrSupplyBuilder
{
  static void readIdb(FastEgrInitConfig& config, std::vector<FastEgrStaticLayerSpec>& layers, std::vector<FastEgrStaticObsRect>& rects,
                      FastEgrNetlist& netlist);
  static FastEgrSupply buildFromSynthetic(const FastEgrGrid& grid, const std::vector<FastEgrStaticLayerSpec>& layers,
                                          const std::vector<FastEgrStaticObsRect>& obstacles, int32_t num_threads = 1);
};

struct FastEgrFluteManager
{
  // Populate a global pin prefix and append Steiner/MST vertices/edges grouped by net.
  static void buildFromPins(FastEgrResult& result, const FastEgrExternalPinNetlistInput& pin_netlist, const std::vector<uint8_t>& ignored_nets,
                            int32_t accuracy, int32_t num_threads);
  static void build(FastEgrResult& topology, const FastEgrNetlist& netlist, const float* node_x, const float* node_y, const std::vector<uint8_t>& ignored_nets,
                    int32_t accuracy, int32_t num_threads);
};

class FastEgrSession
{
 public:
  static std::unique_ptr<FastEgrSession> initFromIdb(const FastEgrInitConfig& config);
  static std::unique_ptr<FastEgrSession> initSynthetic(const FastEgrInitConfig& config, const std::vector<FastEgrStaticLayerSpec>& layers,
                                                       const std::vector<FastEgrStaticObsRect>& obstacles, FastEgrNetlist netlist = {});
  ~FastEgrSession();

  // getter
  double get_bottom_layer_pitch() const { return _bottom_layer_pitch; }
  const FastEgrGrid& get_grid() const { return _grid; }
  const std::string& get_bottom_layer_name() const { return _bottom_layer_name; }
  const std::string& get_top_layer_name() const { return _top_layer_name; }
  bool get_bottom_layer_horizontal() const { return _bottom_layer_horizontal; }
  int32_t get_active_h_layers() const { return _active_h_layers; }
  int32_t get_active_v_layers() const { return _active_v_layers; }
  // function
  FastEgrResult refresh(const float* node_x, const float* node_y, int32_t num_nodes, const FastEgrExternalSteinerInput* ext_steiner,
                        const FastEgrRefreshConfig& config = {}, const FastEgrExternalPinNetlistInput* pin_netlist = nullptr,
                        const int32_t* ignored_net_ids = nullptr, int32_t num_ignored_nets = 0);
  void resetHistory();

 private:
  struct RefreshContext;
  struct Workspace;

  struct PrevDiagEdge
  {
    int32_t u = 0;
    int32_t v = 0;
    float mid_x = 0.0f;
    float mid_y = 0.0f;
    int8_t dir = 0;
    uint8_t is_real_pair = 0;
  };

  struct Scratch
  {
    std::vector<float> value;
    std::vector<float> local;
    std::vector<int32_t> touched;

    Scratch() = default;
    explicit Scratch(int32_t size) : value(size), local(size) { touched.reserve(256); }

    void add(int32_t index, float weight)
    {
      if (weight <= 0.0f) {
        return;
      }
      if (value[index] == 0.0f) {
        touched.push_back(index);
      }
      value[index] += weight;
    }

    template <class F>
    void flush(F&& callback)
    {
      for (int32_t bin_idx : touched) {
        callback(bin_idx, std::min(value[bin_idx], 1.0f));
        value[bin_idx] = 0.0f;
      }
      touched.clear();
    }
  };

  enum class PositionSource
  {
    kNodes,
    kExternalPins
  };

  FastEgrSession(FastEgrGrid grid, int32_t num_threads);

  // refresh pipeline helpers
  void reduceScratch(std::vector<float>& horiz, std::vector<float>& vert);
  void reduceScratchInParallel(std::vector<float>& horiz, std::vector<float>& vert);
  int32_t partitionStart(int32_t part, int32_t size) const { return static_cast<int32_t>(int64_t(size) * part / _threads); }
  void computeFootprintUsage(RefreshContext& ctx);
  void computeMovablePinUsage(RefreshContext& ctx);
  void buildNetEdgesAndStraights(RefreshContext& ctx);
  void solveEquilibrium(RefreshContext& ctx);
  void resolveHistoryAndVias(RefreshContext& ctx);
  void finalizeDemandsAndMetrics(RefreshContext& ctx);
  void computeOverflowStats(RefreshContext& ctx);
  void exportDetourTopology(RefreshContext& ctx);
  void commitHistory(RefreshContext& ctx);

  // member
  std::mutex _mutex;
  FastEgrGrid _grid;
  int32_t _threads = 1;
  std::string _bottom_layer_name;
  std::string _top_layer_name;
  int32_t _active_h_layers = 0;
  int32_t _active_v_layers = 0;
  std::vector<Scratch> _scratch;
  std::unique_ptr<Workspace> _work;
  FastEgrNetlist _nets;
  double _bottom_layer_pitch = 0.0;
  bool _bottom_layer_horizontal = false;
  struct Footprint
  {
    double metal_area = 0.0;
    double interruption_area = 0.0;
    double xl = 0.0, yl = 0.0, xh = 0.0, yh = 0.0;
  };
  struct FootprintLayer
  {
    int32_t layer = 0;
    std::vector<Footprint> masters;
    Footprint average;
  };
  void buildFootprints(const std::vector<FastEgrStaticObsRect>& obstacles);
  std::vector<FootprintLayer> _footprints;
  double _span_tracks = 0.0;
  double _span_h = 0.0;
  double _span_v = 0.0;
  float _access_below = 0.0f;
  float _access_h_only = 0.0f;
  float _access_v_only = 0.0f;
  FastEgrSupply _supply;
  std::vector<int32_t> _macro_h;
  std::vector<int32_t> _macro_v;
  std::vector<int32_t> _prev_net_edge_offsets;
  std::vector<int32_t> _prev_net_keys;
  std::vector<PrevDiagEdge> _prev_edges;
  std::vector<float> _prev_node_x;
  std::vector<float> _prev_node_y;
  PositionSource _prev_source = PositionSource::kNodes;
  bool _has_prev_pos = false;
};

}  // namespace irt
