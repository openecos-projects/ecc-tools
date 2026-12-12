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
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace irt {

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
  bool exact_track_clearance = false;
};

struct FastEgrRefreshConfig
{
  int32_t num_iters = 3;
  float eta = 0.5f;
  float tau = 0.25f;
  float w_ovfl = 10.0f;
  float w_util = 1.0f;
  float w_macro = 100.0f;
  float hysteresis_delta = 0.1f;
  float steiner_match_max_dist_bins = 1.5f;
  float moved_ratio_reset_threshold = 0.50f;
  float cell_move_bin_threshold = 3.0f;
  bool reset_history = false;
  float mov_pin_weight = 1.0f;
  float mov_bottom_pin_coeff = 1.25f;
  float mov_orth_pin_coeff = 0.10f;
  bool include_mov_usage_in_solver = true;
  float via_weight = 0.25f;
  bool enable_macro_inbox_z = true;
  bool return_topology = false;
  bool return_soft_l_prob = true;
  bool return_hard_l_dir = true;
  bool return_net_overflow = false;
  bool net_overflow_interior_only = false;
  int32_t net_overflow_min_span_bins = 0;
  int32_t ignore_net_degree = 100;
  int32_t flute_accuracy = 3;
  bool update_history = true;
  bool enable_macro_outbox_u = false;
  int32_t max_outbox_detour_bins = 32;
  float outbox_detour_len_penalty = 0.05f;
  bool compute_inflation_map = false;
  int32_t inflation_congestion_mode = 0;  // 0: max H/V, 1: max H/V with effective capacity, 2: union.
  float eff_cap_floor_ratio = 0.25f;
  bool mask_macro_blocked_overflow = true;
  int32_t outbox_u_max_channels = 6;  // Macro-free channels per scan direction.
  float outbox_u_tau = 2.0f;
  int32_t outbox_u_trunk_spread = 0;  // Lateral rows/cols for spreading congested Outbox-U leg 1/3.
  float pin_via_bottom_coeff = 0.0f;
  float pin_via_orth_coeff = 0.0f;
  bool solver_use_eff_cap = false;
  bool exempt_endpoint_macro_block = false;
  bool enable_congestion_z = false;
  int32_t congestion_z_max_channels = 6;
  float congestion_z_tau = 2.0f;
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
};

struct FastEgrStaticObsRect
{
  int32_t layer = 0;
  double xl = 0.0;
  double yl = 0.0;
  double xh = 0.0;
  double yh = 0.0;
  bool is_hard_macro = false;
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
  std::vector<float> soft_l_prob;
  std::vector<float> inflation_overflow;
  std::vector<float> net_overflow_h;
  std::vector<float> net_overflow_v;
  double est_shorts = 0.0;
  double gr_wirelength = 0.0;
  double gr_num_vias = 0.0;
  int32_t outbox_detour_edge_count = 0;
  int32_t congestion_z_edge_count = 0;
  float inflation_ovfl_max = 0.0f;
  float inflation_ovfl_mean = 0.0f;
  float inflation_ovfl_bin_ratio = 0.0f;
  std::vector<uint8_t> macro_block_h;
  std::vector<uint8_t> macro_block_v;
  std::vector<int8_t> hard_l_dir;
  std::vector<int32_t> z_edge_indices;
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
  readOption(options, "exact_track_clearance", config.exact_track_clearance);
  return config;
}

inline FastEgrRefreshConfig fastEgrRefreshOptions(const FastEgrOptions& options)
{
  FastEgrRefreshConfig config;
  readOption(options, "num_iters", config.num_iters);
  readOption(options, "eta", config.eta);
  readOption(options, "tau", config.tau);
  readOption(options, "w_ovfl", config.w_ovfl);
  readOption(options, "w_util", config.w_util);
  readOption(options, "w_macro", config.w_macro);
  readOption(options, "hysteresis_delta", config.hysteresis_delta);
  readOption(options, "steiner_match_max_dist_bins", config.steiner_match_max_dist_bins);
  readOption(options, "moved_ratio_reset_threshold", config.moved_ratio_reset_threshold);
  readOption(options, "cell_move_bin_threshold", config.cell_move_bin_threshold);
  readOption(options, "reset_history", config.reset_history);
  readOption(options, "mov_pin_weight", config.mov_pin_weight);
  readOption(options, "mov_bottom_pin_coeff", config.mov_bottom_pin_coeff);
  readOption(options, "mov_orth_pin_coeff", config.mov_orth_pin_coeff);
  readOption(options, "include_mov_usage_in_solver", config.include_mov_usage_in_solver);
  readOption(options, "via_weight", config.via_weight);
  readOption(options, "enable_macro_inbox_z", config.enable_macro_inbox_z);
  readOption(options, "return_topology", config.return_topology);
  readOption(options, "return_soft_l_prob", config.return_soft_l_prob);
  readOption(options, "return_hard_l_dir", config.return_hard_l_dir);
  readOption(options, "return_net_overflow", config.return_net_overflow);
  readOption(options, "net_overflow_interior_only", config.net_overflow_interior_only);
  readOption(options, "net_overflow_min_span_bins", config.net_overflow_min_span_bins);
  readOption(options, "ignore_net_degree", config.ignore_net_degree);
  readOption(options, "update_history", config.update_history);
  readOption(options, "enable_macro_outbox_u", config.enable_macro_outbox_u);
  readOption(options, "max_outbox_detour_bins", config.max_outbox_detour_bins);
  readOption(options, "outbox_detour_len_penalty", config.outbox_detour_len_penalty);
  readOption(options, "outbox_u_max_channels", config.outbox_u_max_channels);
  readOption(options, "outbox_u_tau", config.outbox_u_tau);
  readOption(options, "outbox_u_trunk_spread", config.outbox_u_trunk_spread);
  readOption(options, "pin_via_bottom_coeff", config.pin_via_bottom_coeff);
  readOption(options, "pin_via_orth_coeff", config.pin_via_orth_coeff);
  readOption(options, "solver_use_eff_cap", config.solver_use_eff_cap);
  readOption(options, "exempt_endpoint_macro_block", config.exempt_endpoint_macro_block);
  readOption(options, "enable_congestion_z", config.enable_congestion_z);
  readOption(options, "congestion_z_max_channels", config.congestion_z_max_channels);
  readOption(options, "congestion_z_tau", config.congestion_z_tau);
  readOption(options, "compute_inflation_map", config.compute_inflation_map);
  readOption(options, "inflation_congestion_mode", config.inflation_congestion_mode);
  readOption(options, "eff_cap_floor_ratio", config.eff_cap_floor_ratio);
  readOption(options, "mask_macro_blocked_overflow", config.mask_macro_blocked_overflow);
  readOption(options, "flute_accuracy", config.flute_accuracy);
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

struct FastEgrSupply : FastEgrResult
{
  double bottom_layer_pitch = 0.0;
  bool bottom_layer_horizontal = false;
  std::vector<float> bottom_layer_raw_cap;
  std::vector<float> bottom_avail_ratio;
};

struct FastEgrSupplyBuilder
{
  static void readIdb(FastEgrInitConfig& config, std::vector<FastEgrStaticLayerSpec>& layers, std::vector<FastEgrStaticObsRect>& rects,
                      FastEgrNetlist& netlist);
  static FastEgrSupply buildFromSynthetic(const FastEgrGrid& grid, const std::vector<FastEgrStaticLayerSpec>& layers,
                                          const std::vector<FastEgrStaticObsRect>& obstacles, int32_t num_threads = 1, bool exact_track_clearance = false);
};

struct FastEgrFluteManager
{
  // Populate a global pin prefix and append Steiner vertices/edges grouped by net.
  static void buildFromPins(FastEgrResult& result, const FastEgrExternalPinNetlistInput& pin_netlist, const std::vector<uint8_t>& ignored_nets,
                            int32_t degree_limit, int32_t accuracy, int32_t num_threads);
  static void build(FastEgrResult& topology, const FastEgrNetlist& netlist, const float* node_x, const float* node_y, int32_t degree_limit, int32_t accuracy,
                    int32_t num_threads);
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
                        const FastEgrRefreshConfig& config = {}, const FastEgrExternalPinNetlistInput* pin_netlist = nullptr);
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
  void validateRefreshConfig(const FastEgrRefreshConfig& config) const;
  void reduceScratch(std::vector<float>& horiz, std::vector<float>& vert);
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
  std::vector<float> _bottom_layer_raw_cap;
  std::vector<float> _bottom_avail_ratio;
  FastEgrResult _supply;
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
