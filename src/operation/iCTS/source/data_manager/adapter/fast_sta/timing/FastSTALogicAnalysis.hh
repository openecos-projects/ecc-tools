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
/**
 * @file FastSTALogicAnalysis.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-09-13
 * @brief Prepared logic traversal, four-state results and propagation contracts.
 */

#pragma once

#include <sys/mman.h>

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "FastSTAClockState.hh"
#include "FastSTAClockTiming.hh"
#include "FastSTADriverResponseMemo.hh"
#include "FastSTATypes.hh"

namespace icts {
struct FastStaDirtyRegion;
namespace fast_sta {
using LogicEdge = FastStaLogicEdge;
using LogicTraversal = FastStaLogicTraversal;

// The electrical pass needs arrival ordering only for the fallback driver.
// Launch-clock tags and predecessor pins are collected in the arrival pass.
struct LogicElectricalPoint
{
  double arrival_ns = 0.0;
  double slew_ns = 0.0;
  double driver_input_slew_ns = 0.0;
  double slew_input_slew_ns = 0.0;
  FastStaPointIndex launch_node = kInvalidFastStaPointIndex;
  FastStaPointIndex driver = kInvalidFastStaPointIndex;
  FastStaPointIndex driver_arc = kInvalidFastStaPointIndex;
  FastStaPointIndex slew_driver = kInvalidFastStaPointIndex;
  FastStaPointIndex slew_arc = kInvalidFastStaPointIndex;
  bool driver_launch = false;
  bool slew_launch = false;
  bool valid = false;

  [[nodiscard]] auto timingPoint() const -> FastStaTimingPoint
  {
    return {.arrival_ns = arrival_ns,
            .slew_ns = slew_ns,
            .launch_node_id = launch_node,
            .driver_model_index = driver,
            .driver_arc_variant_index = driver_arc,
            .driver_input_slew_ns = driver_input_slew_ns,
            .slew_driver_model_index = slew_driver,
            .slew_driver_arc_variant_index = slew_arc,
            .slew_driver_input_slew_ns = slew_input_slew_ns,
            .driver_is_launch = driver_launch,
            .slew_driver_is_launch = slew_launch,
            .valid = valid};
  }

  void set(const FastStaTimingPoint& point)
  {
    *this = {point.arrival_ns,
             point.slew_ns,
             point.driver_input_slew_ns,
             point.slew_driver_input_slew_ns,
             point.launch_node_id,
             point.driver_model_index,
             point.driver_arc_variant_index,
             point.slew_driver_model_index,
             point.slew_driver_arc_variant_index,
             point.driver_is_launch,
             point.slew_driver_is_launch,
             point.valid};
  }
};

static_assert(sizeof(LogicElectricalPoint) <= 56U);

// Pins without an outgoing net do not need a driver waveform during path
// capture. Retain the arrival tie-break and exact slew on these pins.
struct LogicElectricalInput
{
  double arrival_ns = 0.0;
  double slew_ns = 0.0;
  FastStaPointIndex launch = kInvalidFastStaPointIndex;
  bool valid = false;

  [[nodiscard]] auto timingPoint() const -> FastStaTimingPoint
  {
    return {.arrival_ns = arrival_ns, .slew_ns = slew_ns, .launch_node_id = launch, .valid = valid};
  }

  auto set(const FastStaTimingPoint& point) -> void { *this = {point.arrival_ns, point.slew_ns, point.launch_node_id, point.valid}; }
};

static_assert(sizeof(LogicElectricalInput) <= 24U);

struct LogicPathPoint
{
  double arrival_ns = 0.0;
  double slew_ns = 0.0;
  FastStaPointIndex launch = kInvalidFastStaPointIndex;
};

struct LogicPathRow
{
  std::array<double, 4U> arrival_ns{};
  std::array<double, 4U> slew_ns{};
  std::array<FastStaPointIndex, 4U> launch{kInvalidFastStaPointIndex, kInvalidFastStaPointIndex, kInvalidFastStaPointIndex, kInvalidFastStaPointIndex};

  [[nodiscard]] auto point(std::size_t state) const -> LogicPathPoint { return {arrival_ns[state], slew_ns[state], launch[state]}; }

  void set(std::size_t state, const FastStaTimingPoint& point, FastStaPointIndex launch_id)
  {
    arrival_ns[state] = point.arrival_ns;
    slew_ns[state] = point.slew_ns;
    launch[state] = launch_id;
  }
};

static_assert(sizeof(LogicPathRow) == 80U);

// Mapping large electrical blocks keeps the memory lifetime independent of
// malloc arena retention. Every block has one owner and can be freed as soon
// as its last consumer finishes.
template <typename Row>
class LogicScratchRows
{
 public:
  static constexpr std::size_t rows_per_block = 16384U;

  void reset(std::size_t count)
  {
    _blocks.clear();
    _size = count;
    _blocks.resize((count + rows_per_block - 1U) / rows_per_block);
  }

  void resize(std::size_t count)
  {
    reset(count);
    for (std::size_t i = 0; i < blockCount(); ++i) {
      allocateBlock(i);
    }
  }

  [[nodiscard]] auto size() const -> std::size_t { return _size; }
  [[nodiscard]] auto blockCount() const -> std::size_t { return _blocks.size(); }
  [[nodiscard]] auto hasBlock(std::size_t i) const -> bool { return static_cast<bool>(_blocks[i]); }
  auto operator[](std::size_t i) -> Row& { return _blocks[i / rows_per_block].get()[i % rows_per_block]; }
  auto operator[](std::size_t i) const -> const Row& { return _blocks[i / rows_per_block].get()[i % rows_per_block]; }
  auto block(std::size_t i) -> std::span<Row> { return {_blocks[i].get(), std::min(rows_per_block, _size - i * rows_per_block)}; }

  void allocateBlock(std::size_t i)
  {
    static_assert(std::is_nothrow_default_constructible_v<Row>);
    const auto count = std::min(rows_per_block, _size - i * rows_per_block);
    const auto bytes = count * sizeof(Row);
    if (bytes < std::size_t{128U} * 1024U) {
      _blocks[i] = Block(new Row[count]{}, Release{.bytes = 0U});
      return;
    }
    auto* data = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (data == MAP_FAILED) {
      throw std::bad_alloc();
    }
    _blocks[i] = Block(static_cast<Row*>(data), Release{.bytes = bytes});
    std::uninitialized_value_construct_n(_blocks[i].get(), count);
  }

  [[nodiscard]] auto getOrDefault(std::size_t i) const -> const Row&
  {
    static const Row empty{};
    const auto& block = _blocks[i / rows_per_block];
    return block ? block[i % rows_per_block] : empty;
  }

  void ensureBlock(std::size_t i)
  {
    if (!_blocks[i]) {
      allocateBlock(i);
    }
  }

  void releaseBlock(std::size_t i) { _blocks[i].reset(); }

 private:
  struct Release
  {
    std::size_t bytes = 0U;
    void operator()(Row* rows) const noexcept
    {
      if (bytes == 0U) {
        delete[] rows;
      } else {
        std::destroy_n(rows, bytes / sizeof(Row));
        (void) munmap(rows, bytes);
      }
    }
  };
  using Block = std::unique_ptr<Row[], Release>;
  std::vector<Block> _blocks;
  std::size_t _size = 0U;
};

// Distinct clock events are uncommon. Allocate tag rows only for blocks
// that actually contain a distinct event, leaving ordinary paths in the
// aggregate timing row. Level barriers publish each target's completed tags.
class LogicTagRows
{
 public:
  LogicTagRows() = default;
  LogicTagRows(const LogicTagRows&) = delete;
  auto operator=(const LogicTagRows&) -> LogicTagRows& = delete;
  LogicTagRows(LogicTagRows&& other) noexcept { _blocks.swap(other._blocks); }
  auto operator=(LogicTagRows&& other) noexcept -> LogicTagRows&
  {
    clear();
    _blocks.swap(other._blocks);
    return *this;
  }

  ~LogicTagRows() { clear(); }

  auto resize(std::size_t count) -> void
  {
    clear();
    _blocks.assign((count + kRows - 1U) / kRows, nullptr);
  }

  auto get(std::size_t slot) const -> const FastStaLogicTags&
  {
    static const FastStaLogicTags empty;
    const auto* block = std::atomic_ref(_blocks.at(slot / kRows)).load(std::memory_order_acquire);
    return block ? block[slot % kRows] : empty;
  }

  auto take(std::size_t slot) -> FastStaLogicTags
  {
    auto* block = std::atomic_ref(_blocks.at(slot / kRows)).load(std::memory_order_acquire);
    return block ? std::move(block[slot % kRows]) : FastStaLogicTags{};
  }

  auto edit(std::size_t slot) -> FastStaLogicTags&
  {
    auto entry = std::atomic_ref(_blocks.at(slot / kRows));
    auto* block = entry.load(std::memory_order_acquire);
    if (block == nullptr) {
      auto next = std::make_unique<FastStaLogicTags[]>(kRows);
      if (entry.compare_exchange_strong(block, next.get(), std::memory_order_acq_rel)) {
        block = next.release();
      }
    }
    return block[slot % kRows];
  }

 private:
  auto clear() noexcept -> void
  {
    for (auto* block : _blocks) {
      delete[] block;
    }
    _blocks.clear();
  }

  static constexpr std::size_t kRows = 64U;
  mutable std::vector<FastStaLogicTags*> _blocks;
};

struct LogicDriverProvenance
{
  double input_slew_ns;
  double worst_input_slew_ns;
  FastStaPointIndex stage_input;
  FastStaPointIndex driver;
  FastStaPointIndex arc;
  FastStaPointIndex slew_driver;
  FastStaPointIndex slew_arc;
  bool launch;
  bool slew_launch;
  bool valid;

  auto set(const FastStaTimingPoint& point) -> void
  {
    *this = {point.driver_input_slew_ns,          point.slew_driver_input_slew_ns,
             point.stage_input_node_id,           point.driver_model_index,
             point.driver_arc_variant_index,      point.slew_driver_model_index,
             point.slew_driver_arc_variant_index, point.driver_is_launch,
             point.slew_driver_is_launch,         point.valid};
  }

  auto apply(FastStaTimingPoint& point) const -> void
  {
    point.stage_input_node_id = stage_input;
    point.driver_model_index = driver;
    point.driver_arc_variant_index = arc;
    point.driver_input_slew_ns = input_slew_ns;
    point.driver_is_launch = launch;
    point.slew_driver_model_index = slew_driver;
    point.slew_driver_arc_variant_index = slew_arc;
    point.slew_driver_input_slew_ns = worst_input_slew_ns;
    point.slew_driver_is_launch = slew_launch;
  }
};

static_assert(sizeof(LogicDriverProvenance) <= 40U);

struct LogicAnalysis : LogicTimingBuffers
{
  struct PathTiming
  {
    struct Launch
    {
      double clock_arrival_ns;
      const std::string* clock;
      FastStaPointIndex node;
      FastStaPointIndex clock_node;
      FastStaPointIndex next;
      FastStaTransition edge;

      auto matches(const FastStaTimingPoint& point) const -> bool
      {
        return clock == point.clock && clock_node == point.launch_clock_node_id && edge == point.launch_clock_transition
               && std::bit_cast<std::uint64_t>(clock_arrival_ns) == std::bit_cast<std::uint64_t>(point.launch_clock_arrival_ns);
      }
    };

    LogicScratchRows<LogicPathRow> points;
    LogicScratchRows<std::array<FastStaTimingEdges, 2U>> waveforms;
    std::vector<std::pair<std::size_t, std::size_t>> level_ends;
    std::vector<FastStaPointIndex> storage_index;
    std::vector<bool> compact_nodes;
    std::vector<FastStaPointIndex> input_drivers;
    std::vector<std::unique_ptr<std::array<LogicDriverProvenance, 4U>>> provenance_overrides;
    std::vector<FastStaPointIndex> launch_heads;
    std::vector<Launch> launches;
    bool sealing_launches = true;

    [[nodiscard]] auto headIndex(FastStaPointIndex node) const -> std::size_t { return node == kInvalidFastStaPointIndex ? launch_heads.size() - 1U : node; }

    [[nodiscard]] auto findLaunch(const FastStaTimingPoint& point) const -> FastStaPointIndex
    {
      for (auto id = launch_heads.at(headIndex(point.launch_node_id)); id != kInvalidFastStaPointIndex; id = launches[id].next) {
        if (launches[id].matches(point)) {
          return id;
        }
      }
      return kInvalidFastStaPointIndex;
    }

    auto rememberLaunch(const FastStaTimingPoint& point) -> void
    {
      if (!sealing_launches || !point.valid || findLaunch(point) != kInvalidFastStaPointIndex) {
        return;
      }
      auto& head = launch_heads[headIndex(point.launch_node_id)];
      const auto id = FastStaPointIndexOf(launches.size());
      launches.push_back({point.launch_clock_arrival_ns, point.clock, point.launch_node_id, point.launch_clock_node_id, head, point.launch_clock_transition});
      head = id;
    }

    [[nodiscard]] auto timingPoint(const LogicPathPoint& point) const -> FastStaTimingPoint
    {
      if (point.launch == kInvalidFastStaPointIndex) {
        return {};
      }
      const auto& launch = launches[point.launch];
      return {.arrival_ns = point.arrival_ns,
              .slew_ns = point.slew_ns,
              .launch_node_id = launch.node,
              .launch_clock_node_id = launch.clock_node,
              .launch_clock_arrival_ns = launch.clock_arrival_ns,
              .launch_clock_transition = launch.edge,
              .valid = true,
              .clock = launch.clock};
    }
  };

  std::vector<FastStaTimingRelationFact> relations;
  std::vector<FastStaStoredCheck> stored_checks;
  LogicScratchRows<std::array<LogicElectricalPoint, 4U>> electrical;
  LogicScratchRows<std::array<LogicElectricalInput, 4U>> electrical_inputs;
  std::unique_ptr<PathTiming> path_timing;
  std::vector<FastStaNodeId> clock_seeds;
  bool sparse_clock_seeds = false;
  bool tagged = false;
  bool electrical_pass = false;
  bool dense_publication = false;
  bool compact_publication = false;
  bool capture_paths_only = false;
  std::vector<bool> gate_control_fanin;
  std::size_t node_count = 0U;
  LogicTagRows tagged_early;
  LogicTagRows tagged_late;
  std::size_t skipped_launch_arc_count = 0U;
  std::size_t conditional_fallback_arc_count = 0U;
  std::size_t conditional_extrema_bundle_count = 0U;
  double propagation_runtime_s = 0.0;
  double relation_extraction_runtime_s = 0.0;
  std::string diagnostic;
  const FastStaContext* baseline = nullptr;
  std::vector<FastStaPointIndex> local_index;
  std::size_t updated_logic_node_count = 0U;
  std::size_t visited_logic_node_count = 0U;

  auto initialize(const FastStaContext& context, bool retain_tags, const std::vector<bool>* affected = nullptr, bool electrical_only = false,
                  bool paths_only = false, std::span<const unsigned char> complete_nets = {}, const LogicTraversal* traversal = nullptr,
                  bool publish_compact = false) -> void
  {
    baseline = &context;
    node_count = context.nodes.size();
    compact_publication = publish_compact;
    capture_paths_only = paths_only;
    tagged = retain_tags;
    electrical_pass = electrical_only;
    std::size_t count = context.nodes.size();
    if (affected != nullptr) {
      local_index.assign(context.nodes.size(), kInvalidFastStaPointIndex);
      count = 0U;
      for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
        if (affected->at(node_id) || context.nodes.at(node_id).domain == FastStaNodeDomain::kClock) {
          local_index.at(node_id) = FastStaPointIndexOf(count++);
        }
      }
    }
    if (paths_only || compact_publication || (electrical_pass && traversal != nullptr)) {
      // Only drivers retain the electrical state needed to calculate a
      // missing receiver response. Other nodes propagate arrival and tags.
      std::vector<bool> drives_net(context.nodes.size(), false);
      std::vector<bool> seed_clock(context.nodes.size(), false);
      for (FastStaNetId id = 0U; id < context.nets.size(); ++id) {
        const auto& net = context.nets[id];
        if (net.domain == FastStaNetDomain::kLogic && net.driver_node_id < drives_net.size()) {
          if (complete_nets.empty() || !complete_nets[id]) {
            drives_net[net.driver_node_id] = true;
          }
          seed_clock[net.driver_node_id] = true;
        }
      }
      if (traversal != nullptr) {
        sparse_clock_seeds = true;
        for (const auto& arc : context.logicGraph().arcs) {
          if (context.nodes[arc.from_node_id].domain == FastStaNodeDomain::kClock && context.nodes[arc.to_node_id].domain == FastStaNodeDomain::kLogic) {
            seed_clock[arc.from_node_id] = true;
          }
        }
        for (const auto& check : context.logicGraph().checks) {
          if (check.data_node_id < seed_clock.size()) {
            seed_clock[check.data_node_id] = true;
          }
        }
        // Omit scratch rows for unobserved clock pins. Clock propagation
        // already owns their waveforms, including the launch clock of each FF.
        for (FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
          if (context.nodes[id].domain == FastStaNodeDomain::kClock && seed_clock[id]) {
            clock_seeds.push_back(id);
          }
        }
      }
      std::vector<bool> launch_outputs;
      if (!paths_only) {
        launch_outputs.resize(context.nodes.size());
        for (const auto& launch : context.logicGraph().launches) {
          launch_outputs[launch.output_node_id] = true;
        }
      }
      path_timing = std::make_unique<PathTiming>();
      path_timing->storage_index.resize(count, kInvalidFastStaPointIndex);
      path_timing->compact_nodes.resize(count);
      std::size_t waveform_count = 0U;
      std::size_t path_count = 0U;
      const auto assign_storage = [&](FastStaNodeId id) {
        if (!includes(id)) {
          return;
        }
        const auto slot = index(id);
        const auto& node = context.nodes[id];
        if (sparse_clock_seeds && node.domain == FastStaNodeDomain::kClock && !seed_clock[id]) {
          return;
        }
        bool compact = node.domain == FastStaNodeDomain::kLogic && !drives_net[id];
        if (compact && !paths_only) {
          const auto incoming = traversal->incoming.at(id);
          compact = !node.top_level && !launch_outputs[id] && incoming.size() == 1U && incoming.front().second.isNet()
                    && (!compact_publication || includes(incoming.front().first));
          if (compact) {
            path_timing->input_drivers.push_back(incoming.front().first);
          }
        }
        path_timing->compact_nodes[slot] = compact;
        path_timing->storage_index[slot] = FastStaPointIndexOf(compact ? path_count++ : waveform_count++);
      };
      if (traversal != nullptr) {
        std::vector<bool> assigned(context.nodes.size());
        for (const auto& level : traversal->nodes_by_level) {
          for (const auto id : level) {
            assign_storage(id);
            assigned[id] = true;
          }
          path_timing->level_ends.emplace_back(waveform_count, path_count);
        }
        for (FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
          if (!assigned[id]) {
            assign_storage(id);
          }
        }
      } else {
        for (FastStaNodeId id = 0U; id < context.nodes.size(); ++id) {
          assign_storage(id);
        }
      }
      if (electrical_pass) {
        electrical.reset(waveform_count);
        electrical_inputs.reset(path_count);
      } else {
        path_timing->waveforms.reset(waveform_count);
        path_timing->points.reset(path_count);
        if (compact_publication) {
          path_timing->provenance_overrides.resize(path_count);
        }
        path_timing->launch_heads.resize(context.nodes.size() + 1U, kInvalidFastStaPointIndex);
      }
    } else if (electrical_pass) {
      electrical.resize(count);
    } else {
      // On the initial commit the destination is empty. Build directly in
      // resident node order so publication can move the timings in one step.
      dense_publication = affected == nullptr || (count != 0U && context.logic_timing.early.empty() && count >= context.nodes.size() / 2U);
      early.resize(dense_publication ? context.nodes.size() : count);
      late.resize(dense_publication ? context.nodes.size() : count);
    }
    if (tagged) {
      tagged_early.resize(count);
      tagged_late.resize(count);
    }
    for (FastStaNodeId node_id = 0U; node_id < context.nodes.size(); ++node_id) {
      updated_logic_node_count += includes(node_id) && context.nodes.at(node_id).domain == FastStaNodeDomain::kLogic ? 1U : 0U;
    }
  }

  [[nodiscard]] auto includes(FastStaNodeId node_id) const -> bool { return local_index.empty() || local_index.at(node_id) != kInvalidFastStaPointIndex; }

  [[nodiscard]] auto index(FastStaNodeId node_id) const -> std::size_t { return local_index.empty() ? node_id : local_index.at(node_id); }

  [[nodiscard]] auto compactPathPoint(FastStaNodeId id) const -> bool { return path_timing && includes(id) && path_timing->compact_nodes[index(id)]; }

  [[nodiscard]] auto pointStorageIndex(FastStaNodeId id) const -> std::size_t
  {
    if (dense_publication) {
      return id;
    }
    const auto slot = index(id);
    return path_timing ? path_timing->storage_index[slot] : slot;
  }

  [[nodiscard]] auto states(FastStaNodeId node_id, bool is_early) const -> const std::array<FastStaTimingPoint, 2U>&
  {
    const auto slot = pointStorageIndex(node_id);
    if (path_timing) {
      return path_timing->waveforms.getOrDefault(slot)[is_early ? 0U : 1U];
    }
    return is_early ? early.at(slot) : late.at(slot);
  }

  auto mutableStates(FastStaNodeId node_id, bool is_early) -> std::array<FastStaTimingPoint, 2U>&
  {
    const auto slot = pointStorageIndex(node_id);
    if (path_timing) {
      return path_timing->waveforms[slot][is_early ? 0U : 1U];
    }
    return is_early ? early.at(slot) : late.at(slot);
  }

  [[nodiscard]] auto inputProvenance(std::size_t storage, bool is_early, std::size_t edge) const -> FastStaTimingPoint
  {
    const auto driver = path_timing->input_drivers[storage];
    auto provenance = states(driver, is_early)[edge];
    provenance.stage_input_node_id = driver;
    return provenance;
  }

  [[nodiscard]] auto point(FastStaNodeId node_id, bool is_early, std::size_t edge) const -> FastStaTimingPoint
  {
    const auto state = (is_early ? 0U : 2U) + edge;
    if (!includes(node_id)) {
      return baseline->nodeTiming(node_id, is_early)[edge];
    }
    if (path_timing && path_timing->storage_index[index(node_id)] == kInvalidFastStaPointIndex) {
      return {};
    }
    if (electrical_pass) {
      const auto slot = pointStorageIndex(node_id);
      return compactPathPoint(node_id) ? electrical_inputs.getOrDefault(slot)[state].timingPoint() : electrical.getOrDefault(slot)[state].timingPoint();
    }
    if (compactPathPoint(node_id)) {
      const auto storage = pointStorageIndex(node_id);
      const auto packed = path_timing->points.getOrDefault(storage).point(state);
      auto point = path_timing->timingPoint(packed);
      if (compact_publication && point.valid) {
        const auto& override = path_timing->provenance_overrides[storage];
        if (override && (*override)[state].valid) {
          (*override)[state].apply(point);
        } else {
          LogicDriverProvenance provenance;
          provenance.set(inputProvenance(storage, is_early, edge));
          provenance.apply(point);
        }
      }
      return point;
    }
    return states(node_id, is_early)[edge];
  }

  void setPoint(FastStaNodeId node_id, bool is_early, std::size_t edge, const FastStaTimingPoint& point)
  {
    const auto state = (is_early ? 0U : 2U) + edge;
    if (electrical_pass) {
      const auto slot = pointStorageIndex(node_id);
      if (compactPathPoint(node_id)) {
        if (path_timing->sealing_launches) {
          electrical_inputs.ensureBlock(slot / decltype(electrical_inputs)::rows_per_block);
        }
        electrical_inputs[slot][state].set(point);
      } else {
        if (path_timing && path_timing->sealing_launches) {
          electrical.ensureBlock(slot / decltype(electrical)::rows_per_block);
        }
        electrical[slot][state].set(point);
      }
    } else if (compactPathPoint(node_id)) {
      const auto launch = point.valid ? path_timing->findLaunch(point) : kInvalidFastStaPointIndex;
      if (point.valid && launch == kInvalidFastStaPointIndex) {
        throw std::logic_error("FastSTA path propagation lost launch identity");
      }
      const auto storage = pointStorageIndex(node_id);
      path_timing->points[storage].set(state, point, launch);
      if (compact_publication && point.valid) {
        const auto identity = [](const FastStaTimingPoint& value) {
          return std::tuple{value.stage_input_node_id,
                            value.driver_model_index,
                            value.driver_arc_variant_index,
                            std::bit_cast<std::uint64_t>(value.driver_input_slew_ns),
                            value.driver_is_launch,
                            value.slew_driver_model_index,
                            value.slew_driver_arc_variant_index,
                            std::bit_cast<std::uint64_t>(value.slew_driver_input_slew_ns),
                            value.slew_driver_is_launch};
        };
        auto& override = path_timing->provenance_overrides[storage];
        if (identity(point) != identity(inputProvenance(storage, is_early, edge))) {
          if (!override) {
            override = std::make_unique<std::array<LogicDriverProvenance, 4U>>();
          }
          (*override)[state].set(point);
        } else if (override) {
          (*override)[state].valid = false;
        }
      }
    } else {
      mutableStates(node_id, is_early)[edge] = point;
    }
  }

  [[nodiscard]] auto tagStates(FastStaNodeId node_id, bool is_early) const -> const FastStaLogicTags&
  {
    if (!includes(node_id)) {
      return baseline->logicTags(node_id, is_early);
    }
    return is_early ? tagged_early.get(index(node_id)) : tagged_late.get(index(node_id));
  }

  auto mutableTagStates(FastStaNodeId node_id, bool is_early) -> FastStaLogicTags&
  {
    return is_early ? tagged_early.edit(index(node_id)) : tagged_late.edit(index(node_id));
  }

  auto takeTagStates(FastStaNodeId node_id, bool is_early) -> FastStaLogicTags
  {
    return is_early ? tagged_early.take(index(node_id)) : tagged_late.take(index(node_id));
  }

  [[nodiscard]] auto complete() const -> bool { return diagnostic.empty(); }
};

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

static_assert(sizeof(CellResponses) <= 48U);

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
  std::array<double, 4U> slew_ns;
  std::array<double, 4U> driver_input_slew_ns;
  std::array<FastStaPointIndex, 4U> driver;
  std::array<FastStaPointIndex, 4U> arc;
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

static_assert(sizeof(LogicSlewRow) <= 104U);

struct LogicSlewSnapshot
{
  struct InputSlew
  {
    std::array<double, 4U> values;
    unsigned valid = 0U;
  };

  LogicScratchRows<LogicSlewRow> drivers;
  LogicScratchRows<InputSlew> inputs;
  std::vector<FastStaPointIndex> input_drivers;
  std::vector<FastStaPointIndex> storage_index;
  std::vector<bool> compact_nodes;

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

struct LogicResponseCache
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
  mutable std::vector<std::vector<DriverEntry>> local_drivers;
  std::optional<FastStaDriverResponseMemo::Frame> driver_memo = std::nullopt;
  LogicScratchRows<CellResponses> cell_responses;
  LogicScratchRows<std::array<double, 4U>> cell_slews;
  std::vector<FastStaPointIndex> cell_response_index;
  std::vector<std::size_t> cell_response_level_end;
  std::vector<FastStaPointIndex> net_load_begin;
  std::vector<std::size_t> net_response_level_end;
  std::vector<unsigned char> complete_nets;
  using LoadEdges = std::array<std::array<double, 2U>, 2U>;
  LogicScratchRows<LoadEdges> load_delays;
  LogicScratchRows<LoadEdges> load_slews;

  LogicResponseCache() = default;
  explicit LogicResponseCache(const FastStaContext& context);

  // Arrival reduction uses the selected slew snapshot once all incoming
  // responses for a point are merged. Keep the delays and drop the electrical
  // slew samples that can no longer affect that reduction.
  auto releaseSlewSamples() -> void
  {
    cell_slews.reset(0U);
    load_slews.reset(0U);
  }
};

auto LogicNetLoad(const FastStaContext& context, const FastStaNet& net) -> double;
auto ProposedDelta(const std::unordered_map<FastStaNodeId, double>& deltas, FastStaNodeId node_id) -> double;
auto TimingSources(const LogicAnalysis& analysis, FastStaNodeId node, std::size_t transition, bool early, FastStaTimingPoint& scratch)
    -> std::span<const FastStaTimingPoint>;
auto MakeLogicPreparation(const FastStaContext& context) -> std::shared_ptr<const FastStaLogicPreparation>;
auto PrepareLogicTopology(FastStaContext& context) -> bool;
auto SeedLogicTiming(const FastStaContext& context, const std::unordered_map<FastStaNodeId, double>& clock_deltas, LogicAnalysis& result,
                     const LogicResponseCache* response_cache = nullptr) -> bool;
auto SeedLogicRootSlew(const FastStaContext& context, const LogicTraversal& traversal, LogicAnalysis& result) -> void;
auto PropagateLogicTiming(const FastStaContext& context, const LogicTraversal& traversal, LogicAnalysis& result, LogicResponseCache* response_cache = nullptr,
                          LogicSlewSnapshot* slew_snapshot = nullptr, LogicSlewSnapshot* retained_slew = nullptr) -> bool;
auto CollectDeferredClockPathLimits(const FastStaContext& context, std::span<const FastStaNodeId> late, std::span<const FastStaNodeId> early)
    -> std::optional<FastStaClockPathLimits>;
auto AnalyzeLogic(const FastStaContext& context, const std::unordered_map<FastStaNodeId, double>& clock_deltas,
                  std::span<FastStaClockPathCapture> path_limits = {}, bool compact_checks = false, bool compact_replacement = false) -> LogicAnalysis;
auto AffectedLogicNodes(const FastStaContext& context, const FastStaDirtyRegion& dirty_region, const FastStaLogicAdjacency<LogicEdge>& outgoing,
                        const std::vector<FastStaNodeId>* changed_launch_clocks = nullptr) -> std::vector<bool>;
auto AnalyzeLogicRegion(const FastStaContext& context, const FastStaDirtyRegion& dirty_region,
                        const std::vector<FastStaNodeId>* changed_launch_clocks = nullptr, std::span<FastStaClockPathCapture> path_limits = {},
                        bool compact_checks = false) -> LogicAnalysis;
auto FillLogicSummary(const FastStaContext& context, const LogicAnalysis& analysis, FastStaTimingSummary& summary) -> void;

struct PendingLogicPublication
{
  LogicAnalysis analysis;
  FastStaTimingSeedSet seeds;
  std::shared_ptr<LogicAnalysis> compact_destination;

  void apply(FastStaContext& context) &&;
};

auto PrepareLogicPublication(LogicAnalysis analysis) -> PendingLogicPublication;
auto PublishLogicAnalysis(FastStaContext& context, LogicAnalysis analysis, const std::function<void(const LogicAnalysis&)>& before_publish = {}) -> void;
}  // namespace fast_sta
}  // namespace icts
