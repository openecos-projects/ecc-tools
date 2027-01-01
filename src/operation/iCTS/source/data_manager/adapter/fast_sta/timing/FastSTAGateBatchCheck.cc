// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// ***************************************************************************************
/** @file FastSTAGateBatchCheck.cc @brief Logic timing relation extraction. */
#include <omp.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "FastSTAClockState.hh"
#include "FastSTAClockTiming.hh"
#include "FastSTAConstraints.hh"
#include "FastSTAEvents.hh"
#include "FastSTALiberty.hh"
#include "FastSTALogicAnalysis.hh"
#include "Logger.hh"
#include "TimingConstraints.hh"
#include "io/Wrapper.hh"

namespace icts::fast_sta {
constexpr int kLogPrecision = 17;

const auto extractLogicRelationsImpl = [](const FastStaContext& context, const std::unordered_map<FastStaNodeId, double>& clock_deltas, LogicAnalysis& result,
                                          std::span<FastStaClockPathCapture> path_limits, bool compact_checks) -> bool {
  // A context with more clock names can still publish the full relations.
  compact_checks &= context.timing_clock_names == nullptr
                    || context.timing_clock_names->names.size() <= static_cast<std::size_t>(std::numeric_limits<std::uint16_t>::max()) + 1U;
  std::unordered_map<std::string_view, std::size_t> clock_indices;
  const auto path_count = path_limits.size();
  for (std::size_t i = 0; i < path_count; ++i) {
    clock_indices.emplace(path_limits[i].clock_name, i);
  }
  auto* batch = path_limits.empty() ? nullptr : path_limits.front().batch;
  const bool stream = batch && (batch->phase == FastStaGateBatch::Phase::kInput || batch->phase == FastStaGateBatch::Phase::kFinal);
  struct PathRelation
  {
    std::tuple<FastStaPointIndex, FastStaPointIndex, FastStaPointIndex, FastStaPointIndex, unsigned, unsigned, std::string_view> identity;
    std::size_t clock_index;
    double slack_ns;
    double adverse_skew_ns;
    FastStaPointIndex launch;
    FastStaPointIndex capture;
    FastStaTransition launch_edge;
    FastStaTransition capture_edge;
    bool setup;
    bool output;
    FastStaLaunchRole role;
    bool gating;
    bool asynchronous;
    FastStaPointIndex window;
  };
  struct Sample
  {
    FastStaGateBatch::Group group;
    FastStaPointIndex ep, ck, launch;
    unsigned edges;
    double raw, corrected, zero, delta;
    const char* status;
  };
  LaunchDag dag(result.launch_merges ? std::span<const CompactLaunchMerge>(result.launch_merges->merges) : std::span<const CompactLaunchMerge>{});
  struct LaunchClockLeafInfo
  {
    FastStaPointIndex output_node_id = kInvalidFastStaPointIndex;
    FastStaTransition clock_transition = FastStaTransition::kRise;
    bool valid = false;
    bool ambiguous_transition = false;
  };
  std::vector<LaunchClockLeafInfo> launch_leaves;
  if (!dag.empty()) {
    launch_leaves.resize(context.nodes.size());
    for (const auto& launch : context.logicGraph().launches) {
      if (launch.clock_node_id >= launch_leaves.size() || launch.output_node_id >= context.nodes.size()) {
        continue;
      }
      auto& info = launch_leaves[launch.clock_node_id];
      if (!info.valid) {
        info.output_node_id = launch.output_node_id;
        info.clock_transition = launch.clock_transition;
        info.valid = true;
      } else if (info.clock_transition != launch.clock_transition) {
        info.ambiguous_transition = true;
      }
    }
  }
  struct CheckShard
  {
    std::map<std::tuple<std::string, std::string, bool, std::string_view>, std::size_t> exemptions;
    std::vector<std::pair<std::string, double>> holds;
    LaunchDag::Scratch scratch;
    std::vector<Sample> samples;
    std::vector<FastStaTimingRelationFact> relations;
    std::vector<PathRelation> paths;
    std::vector<std::optional<FastStaTimingRelationFact>> worst_setup;
    std::vector<FastStaStoredCheck> checks;
    std::string diagnostic;
    std::exception_ptr exception;
    std::size_t fallback_count = 0U;
    std::size_t extrema_count = 0U;
    bool reconvergent_winners = false;
  };
  std::map<std::tuple<std::string, std::string, bool, std::string_view>, std::size_t> exemptions;
  const auto extract = [&](const FastStaTimingCheck& check, CheckShard& shard, const SdcIoDelay* output = nullptr) -> bool {
    if (check.data_node_id >= context.nodes.size() || (output == nullptr && check.clock_node_id >= context.nodes.size())) {
      shard.diagnostic = "timing_check_node_out_of_range";
      return false;
    }
    if (context.nodes[check.data_node_id].case_value.has_value()) {
      return true;
    }
    const auto setup = check.kind == FastStaTimingCheckKind::kSetup;
    FastStaTimingPoint reference;
    if (output != nullptr) {
      reference.launch_clock_transition = check.clock_transition;
      reference.clock = &output->clock_name;
      reference.valid = true;
    } else {
      const auto& capture_node = context.nodes[check.clock_node_id];
      if (capture_node.clock_inactive || capture_node.domain != FastStaNodeDomain::kClock) {
        return true;
      }
      reference = setup ? capture_node.side().early_timing.at(static_cast<std::size_t>(check.clock_transition))
                        : capture_node.side().late_timing.at(static_cast<std::size_t>(check.clock_transition));
      if (!reference.valid) {
        shard.diagnostic = "capture_clock_state_unavailable:" + capture_node.name();
        return false;
      }
    }
    const auto& capture = reference;
    for (const auto transition : {FastStaTransition::kRise, FastStaTransition::kFall}) {
      if (output != nullptr && !FastStaConstraints::transitionMatches(output->transition, transition)) {
        continue;
      }
      FastStaTimingPoint scratch;
      const auto timing_sources = fast_sta::kTimingSources;
      const auto sources = timing_sources(result, check.data_node_id, (transition == FastStaTransition::kRise ? 0U : 1U), !setup, scratch);
      for (const auto& data : sources) {
        if (!data.valid || (data.launch_clock_node_id == kInvalidFastStaPointIndex && data.clockName().empty())) {
          continue;
        }
        const auto rule = FastStaEvents::rule(context, check, transition, data, capture);
        if (rule.exempt) {
          if (batch) {
            ++shard.exemptions[{data.clockName(), capture.clockName(), !setup, rule.status}];
          }
          continue;
        }
        auto requirement = std::isnan(check.requirement_override_ns) ? std::nullopt : std::optional{check.requirement_override_ns};
        if (!requirement.has_value() && context.wrapper != nullptr) {
          const auto& data_node = context.nodes.at(check.data_node_id);
          const auto& master = data_node.cellMaster().empty() ? context.symbol(check.cell_master) : data_node.cellMaster();
          const auto measured
              = FastStaLiberty::queryTimingCheck(*context.wrapper, master, context.symbol(check.clock_port), context.symbol(check.data_port), check.kind,
                                                 check.clock_transition, transition, capture.slew_ns, data.slew_ns, shard.fallback_count, shard.extrema_count,
                                                 FastStaConstraints::caseLookup(context, context.nodes.at(check.data_node_id).instName()), check.asynchronous);
          if (measured.status == FastStaCheckStatus::kInactive) {
            continue;
          }
          if (measured.status == FastStaCheckStatus::kMeasured) {
            requirement = measured.requirement_ns;
          }
        }
        if (!requirement.has_value()) {
          shard.diagnostic = "timing_check_table_unavailable:" + context.symbol(check.cell_master) + ":" + context.symbol(check.clock_port) + ":"
                             + context.symbol(check.data_port);
          return false;
        }
        if (!check.output_delay) {
          const auto& data_node = context.nodes.at(check.data_node_id);
          const auto& master = data_node.cellMaster().empty() ? context.symbol(check.cell_master) : data_node.cellMaster();
          *requirement
              = FastStaConstraints::applyDerate(*requirement, context, !setup, false, transition, SdcDerateDelayKind::kCheck, data_node.instName(), master);
        }
        struct ReconvergentWinner
        {
          double slack_ns = std::numeric_limits<double>::infinity();
          double arrival_ns = 0.0;
          double required_ns = 0.0;
          double adverse_clock_skew_ns = 0.0;
          double crpr_ns = 0.0;
          FastStaPointIndex launch_node_id = kInvalidFastStaPointIndex;
          FastStaPointIndex launch_clock_node_id = kInvalidFastStaPointIndex;
          FastStaTransition launch_pin_edge = FastStaTransition::kRise;
          bool invalid_bound = false;
        };
        const auto resolve_reconvergent = [&](const FastStaEvents::RelationTiming& timing) -> std::optional<ReconvergentWinner> {
          if (rule.budget || check.output_delay || data.window == 0U || timing.crpr_ns <= 0.0 || dag.empty()) {
            return std::nullopt;
          }
          const auto resolve_leaf = [&](FastStaPointIndex ref) -> std::optional<std::pair<double, FastStaTransition>> {
            if (ref >= context.nodes.size()) {
              return std::nullopt;
            }
            const auto& side = context.nodes[ref].side();
            const auto src_idx = data.launch_clock_transition == FastStaTransition::kRise ? 0U : 1U;
            const auto& matrix = setup ? side.clock_late_timing : side.clock_early_timing;
            const auto& scalar = setup ? side.late_timing : side.early_timing;
            const auto delta_ref = ProposedDelta(clock_deltas, ref);
            const auto try_edge = [&](FastStaTransition edge) -> std::optional<std::pair<double, FastStaTransition>> {
              const auto idx = edge == FastStaTransition::kRise ? 0U : 1U;
              if (const auto& pt = matrix.at(src_idx).at(idx); pt.valid) {
                return std::pair{pt.arrival_ns + delta_ref, edge};
              }
              if (const auto& pt = scalar.at(idx); pt.valid && pt.launch_clock_transition == data.launch_clock_transition) {
                return std::pair{pt.arrival_ns + delta_ref, edge};
              }
              return std::nullopt;
            };
            if (ref < launch_leaves.size() && launch_leaves[ref].valid && !launch_leaves[ref].ambiguous_transition) {
              if (auto found = try_edge(launch_leaves[ref].clock_transition)) {
                return found;
              }
            }
            std::optional<std::pair<double, FastStaTransition>> best_leaf;
            for (const auto edge : {FastStaTransition::kRise, FastStaTransition::kFall}) {
              if (auto found = try_edge(edge)) {
                if (!best_leaf.has_value() || (setup ? found->first > best_leaf->first : found->first < best_leaf->first)) {
                  best_leaf = found;
                }
              }
            }
            return best_leaf;
          };
          const auto ep_delay = [&](FastStaNodeId node_id, bool early) -> double {
            const auto found = context.endpoint_insertion_delay_ns.find(node_id);
            return found == context.endpoint_insertion_delay_ns.end() ? 0.0 : found->second.at(early ? 0U : 1U);
          };
          const auto insertion = [&](FastStaPointIndex ref) -> double {
            const auto leaf = resolve_leaf(ref);
            return leaf.has_value() ? (setup ? -1.0 : 1.0) * (leaf->first + ep_delay(ref, !setup)) : std::numeric_limits<double>::infinity();
          };
          const auto common = [&](FastStaPointIndex ref) -> double {
            const auto leaf = resolve_leaf(ref);
            if (!leaf.has_value()) {
              return 0.0;
            }
            return FastStaEvents::crpr(context, ref, data.clockName(), data.launch_clock_transition, leaf->second, check.clock_node_id, capture.clockName(),
                                       capture.launch_clock_transition, check.clock_transition, setup);
          };
          const double cap_arr = capture.arrival_ns + ep_delay(check.clock_node_id, setup) + ProposedDelta(clock_deltas, check.clock_node_id);
          const double base = timing.slack_ns + timing.adverse_clock_skew_ns + (setup ? 1.0 : -1.0) * cap_arr;
          const auto win = dag.correctedWithWinner(data.window, timing.slack_ns - base, shard.scratch, insertion, common);
          if (!std::isfinite(win.bound_ns)) {
            return ReconvergentWinner{.slack_ns = win.bound_ns, .invalid_bound = true};
          }
          if (win.leaf_ref == kInvalidFastStaPointIndex || win.leaf_ref == data.launch_clock_node_id || base + win.bound_ns >= timing.slack_ns - 1e-15) {
            return std::nullopt;
          }
          const auto leaf = resolve_leaf(win.leaf_ref);
          const double win_launch_clk_arr = (setup ? -1.0 : 1.0) * win.insertion_ns;
          const double win_slack = base + win.bound_ns;
          const double win_adverse_skew = (setup ? 1.0 : -1.0) * (win_launch_clk_arr - cap_arr) - win.crpr_ns;
          const double win_required = timing.required_ns + (setup ? 1.0 : -1.0) * (win.crpr_ns - timing.crpr_ns);
          const double win_arrival = setup ? (win_required - win_slack) : (win_required + win_slack);
          const FastStaPointIndex win_launch_node
              = (win.leaf_ref < launch_leaves.size() && launch_leaves[win.leaf_ref].output_node_id != kInvalidFastStaPointIndex)
                    ? launch_leaves[win.leaf_ref].output_node_id
                    : win.leaf_ref;
          const FastStaTransition win_pin_edge = leaf.has_value() ? leaf->second : data.launch_clock_transition;
          shard.reconvergent_winners = true;
          return ReconvergentWinner{.slack_ns = win_slack,
                                    .arrival_ns = win_arrival,
                                    .required_ns = win_required,
                                    .adverse_clock_skew_ns = win_adverse_skew,
                                    .crpr_ns = win.crpr_ns,
                                    .launch_node_id = win_launch_node,
                                    .launch_clock_node_id = win.leaf_ref,
                                    .launch_pin_edge = win_pin_edge,
                                    .invalid_bound = false};
        };
        const auto store_compact_check = [&](const auto& timing, const auto& win) -> void {
          const auto clocks = static_cast<std::uint32_t>(context.timingClockIndex(data.clockName()))
                              | (static_cast<std::uint32_t>(context.timingClockIndex(capture.clockName())) << 16U);
          const FastStaStoredCheck stored{.slack_ns = timing.slack_ns,
                                          .arrival_ns = timing.arrival_ns,
                                          .required_ns = timing.required_ns,
                                          .requirement_ns = *requirement,
                                          .adverse_clock_skew_ns = timing.adverse_clock_skew_ns,
                                          .launch_node_id = data.launch_node_id,
                                          .capture_node_id = check.data_node_id,
                                          .launch_clock_node_id = data.launch_clock_node_id,
                                          .capture_clock_node_id = check.clock_node_id,
                                          .clocks = clocks,
                                          .check = check.kind,
                                          .data_transition = transition,
                                          .launch_clock_transition = data.launch_clock_transition,
                                          .capture_clock_transition = capture.launch_clock_transition,
                                          .reference_transition = check.clock_transition,
                                          .clock_gating = check.clock_gating,
                                          .asynchronous = check.asynchronous,
                                          .output_delay = check.output_delay,
                                          .launch_clock_pin_fall = data.launch_clock_pin_fall,
                                          .has_launch_clock_pin_transition = data.has_launch_clock_pin_transition};
          shard.checks.push_back(stored);
          if (win && !win->invalid_bound) {
            auto win_stored = stored;
            win_stored.slack_ns = win->slack_ns;
            win_stored.arrival_ns = win->arrival_ns;
            win_stored.required_ns = win->required_ns;
            win_stored.adverse_clock_skew_ns = win->adverse_clock_skew_ns;
            win_stored.launch_node_id = win->launch_node_id;
            win_stored.launch_clock_node_id = win->launch_clock_node_id;
            win_stored.launch_clock_pin_fall = win->launch_pin_edge == FastStaTransition::kFall;
            win_stored.has_launch_clock_pin_transition = true;
            shard.checks.push_back(win_stored);
          }
        };
        if (!path_limits.empty()) {
          const auto timing = FastStaEvents::measure(context, check, data, capture, *requirement, rule.cycle_adjustment_ns, clock_deltas, rule.budget);
          const auto winner = batch || compact_checks ? resolve_reconvergent(timing) : std::nullopt;
          const auto role = FastStaEvents::role(context, data);
          const auto edges = (static_cast<std::size_t>(data.launch_clock_transition) << 3) | (static_cast<std::size_t>(capture.launch_clock_transition) << 2)
                             | (static_cast<std::size_t>(check.clock_transition) << 1) | (transition == FastStaTransition::kRise ? 0U : 1U);
          if (batch) {
            const auto ep = check.data_node_id;
            const auto ck = check.output_delay ? 0U : check.clock_node_id + 1U;
            double zero = timing.slack_ns + timing.adverse_clock_skew_ns;
            const double raw = timing.slack_ns - timing.crpr_ns;
            double corrected = timing.slack_ns;
            if (data.window && !rule.budget && !dag.empty())
              zero += std::min(0.0, dag.zero(data.window));
            if (const auto& win = winner; win.has_value()) {
              corrected = win->invalid_bound ? win->slack_ns : std::min(corrected, win->slack_ns);
            }
            shard.samples.push_back(
                {{data.clockName(), capture.clockName(), role, check.kind, check.clock_gating, check.output_delay, check.asynchronous, rule.index},
                 ep,
                 ck,
                 data.launch_clock_node_id,
                 static_cast<unsigned>(edges),
                 raw,
                 corrected,
                 zero,
                 capture.arrival_ns
                     + (context.endpoint_insertion_delay_ns.contains(check.clock_node_id)
                            ? context.endpoint_insertion_delay_ns.at(check.clock_node_id).at(setup ? 0U : 1U)
                            : 0.0)
                     - data.launch_clock_arrival_ns
                     - (context.endpoint_insertion_delay_ns.contains(data.launch_clock_node_id)
                            ? context.endpoint_insertion_delay_ns.at(data.launch_clock_node_id).at(setup ? 1U : 0U)
                            : 0.0),
                 rule.status});
            if (!setup && check.clock_gating && !batch->holds.empty()) {
              shard.holds.emplace_back(FastStaEvents::relationIdentity(context, check, transition, data, capture), timing.slack_ns);
            }
          }
          if (compact_checks)
            store_compact_check(timing, winner);
          if (stream || rule.budget)
            continue;
          const auto owner = clock_indices.find(data.clockName());
          const auto capture_owner = clock_indices.find(capture.clockName());
          const auto selected_owner = owner != clock_indices.end() ? owner : capture_owner;
          if (data.launch_clock_node_id < context.nodes.size() && selected_owner != clock_indices.end()) {
            auto& worst = shard.worst_setup[selected_owner->second];
            if (output == nullptr && setup && (!worst || timing.slack_ns < worst->slack_ns) && data.launch_node_id < context.nodes.size()) {
              worst = FastStaEvents::relation(context, check, transition, data, capture, *requirement, clock_deltas);
            }
            const auto kind = static_cast<unsigned>(setup | (check.output_delay << 1) | (check.clock_gating << 2) | (check.asynchronous << 3));
            shard.paths.push_back({{data.launch_node_id, check.data_node_id, data.launch_clock_node_id, check.clock_node_id, edges, kind, capture.clockName()},
                                   selected_owner->second,
                                   timing.slack_ns,
                                   timing.adverse_clock_skew_ns,
                                   data.launch_clock_node_id,
                                   check.clock_node_id,
                                   data.launch_clock_transition,
                                   capture.launch_clock_transition,
                                   setup,
                                   check.output_delay,
                                   role,
                                   check.clock_gating,
                                   check.asynchronous,
                                   data.window});
          }
        } else if (compact_checks) {
          const auto timing = FastStaEvents::measure(context, check, data, capture, *requirement, rule.cycle_adjustment_ns, clock_deltas, rule.budget);
          store_compact_check(timing, resolve_reconvergent(timing));
        } else if (auto relation = FastStaEvents::relation(context, check, transition, data, capture, *requirement, clock_deltas); relation.has_value()) {
          const FastStaEvents::RelationTiming timing{relation->arrival_ns, relation->required_ns, relation->slack_ns, relation->adverse_clock_skew_ns,
                                                     relation->crpr_ns};
          const auto win = resolve_reconvergent(timing);
          if (win.has_value() && !win->invalid_bound) {
            auto win_data = data;
            win_data.launch_node_id = win->launch_node_id;
            win_data.launch_clock_node_id = win->launch_clock_node_id;
            win_data.launch_clock_pin_fall = (win->launch_pin_edge == FastStaTransition::kFall);
            win_data.has_launch_clock_pin_transition = true;
            auto win_relation = *relation;
            win_relation.relation_id = FastStaEvents::relationIdentity(context, check, transition, win_data, capture);
            win_relation.launch_pin_name = context.nodes.at(win->launch_node_id).name();
            win_relation.launch_node_id = win->launch_node_id;
            win_relation.launch_clock_node_id = win->launch_clock_node_id;
            win_relation.slack_ns = win->slack_ns;
            win_relation.arrival_ns = win->arrival_ns;
            win_relation.required_ns = win->required_ns;
            win_relation.adverse_clock_skew_ns = win->adverse_clock_skew_ns;
            win_relation.crpr_ns = win->crpr_ns;
            shard.relations.push_back(std::move(win_relation));
          }
          shard.relations.push_back(std::move(*relation));
        }
      }
    }
    return true;
  };
  // Load Liberty before workers take read-only views of the timing tables.
  if (context.wrapper != nullptr) {
    (void) context.wrapper->queryLibertyRevision();
  }
  const auto check_count = context.logicGraph().checks.size();
  const auto workers = std::clamp(context.worker_count, std::size_t{1}, std::size_t{16});
  const auto shard_count = std::min(workers, 1U + check_count / 1024U);
  std::vector<CheckShard> shards(shard_count);
  const auto drain = [&](CheckShard& shard) {
    for (const auto& s : shard.samples)
      batch->observe(s.group, s.ep, s.ck, s.edges, s.raw, s.corrected, s.zero, s.delta, s.status, s.launch);
    for (auto& [key, hits] : shard.exemptions)
      exemptions[key] += hits;
    shard.exemptions.clear();
    for (const auto& [id, slack] : shard.holds)
      if (auto it = batch->holds.find(id); it != batch->holds.end()) {
        batch->valid &= slack >= it->second;
        batch->holds.erase(it);
      }
    shard.holds.clear();
    shard.samples.clear();
  };
  for (auto& shard : shards) {
    const auto capacity = 2U * (check_count / shard_count + 1U);
    if (!path_limits.empty()) {
      shard.worst_setup.resize(path_count);
      if (!stream)
        shard.paths.reserve(capacity);
    } else if (!compact_checks) {
      shard.relations.reserve(capacity);
    }
    if (compact_checks)
      shard.checks.reserve(capacity);
  }
  const auto stride = batch ? 1024U * shard_count : check_count;
  for (std::size_t first = 0; first < check_count; first += stride) {
    std::exception_ptr worker_exception;
    const auto count = std::min(stride, check_count - first);
#pragma omp parallel for schedule(static) num_threads(static_cast<int>(workers)) if (!omp_in_parallel() && shard_count > 1U)
    for (std::ptrdiff_t index = 0; index < std::ssize(shards); ++index) {
      const auto slot = static_cast<std::size_t>(index);
      auto& shard = shards[slot];
      try {
        for (auto i = first + count * slot / shard_count; i < first + count * (slot + 1U) / shard_count; ++i)
          if (!extract(context.logicGraph().checks[i], shard))
            break;
      } catch (...) {
        worker_exception = std::current_exception();
        shard.exception = worker_exception;
      }
    }
    if (worker_exception) {
      std::rethrow_exception(worker_exception);
    }
    for (auto& shard : shards) {
      if (shard.exception)
        std::rethrow_exception(shard.exception);
      if (!shard.diagnostic.empty()) {
        result.diagnostic = shard.diagnostic;
        return false;
      }
      if (batch)
        drain(shard);
    }
  }
  std::vector<const SdcIoDelay*> outputs;
  for (const auto& delay : context.constraints.io_delays)
    if (!delay.input)
      outputs.push_back(&delay);
  if (batch)
    std::ranges::stable_sort(outputs, {}, [&](const auto* delay) { return context.findNodeId(delay->port.name); });
  for (const auto* output : outputs) {
    const auto& delay = *output;
    const auto id = context.findNodeId(delay.port.name);
    if (id >= context.nodes.size() || !context.nodes[id].top_level || !context.nodes[id].output) {
      result.diagnostic = "output_delay_port_unresolved:" + delay.port.name;
      return false;
    }
    const auto* clock = FastStaConstraints::clock(context, delay.clock_name);
    if (clock == nullptr || clock->kind != SdcClockDecl::Kind::kPrimary || delay.reference_pin || delay.level_sensitive || delay.network_latency_included
        || delay.source_latency_included || delay.clock_transition == SdcTransition::kBoth || !std::isfinite(delay.delay_ns)) {
      CTSLOG.warn(Loc::current(), "FastSTA skipped unsupported_output_delay_reference: port=", delay.port.name, ", clock=", delay.clock_name,
                  ", reference_pin=", delay.reference_pin ? delay.reference_pin->name : "");
      continue;
    }
    const FastStaTimingCheck check{.data_node_id = FastStaPointIndexOf(id),
                                   .kind = delay.minimum ? FastStaTimingCheckKind::kHold : FastStaTimingCheckKind::kSetup,
                                   .clock_transition = delay.clock_transition == SdcTransition::kRise ? FastStaTransition::kRise : FastStaTransition::kFall,
                                   .output_delay = true,
                                   .requirement_override_ns = delay.minimum ? -delay.delay_ns : delay.delay_ns};
    if (!extract(check, shards.front(), &delay)) {
      break;
    }
    if (batch)
      drain(shards.front());
  }
  dag = LaunchDag({});
  std::size_t relation_count = 0U;
  for (const auto& shard : shards) {
    if (shard.exception) {
      std::rethrow_exception(shard.exception);
    }
    if (!shard.diagnostic.empty()) {
      result.diagnostic = shard.diagnostic;
      return false;
    }
    relation_count += compact_checks ? shard.checks.size() : shard.relations.size();
    result.conditional_fallback_arc_count += shard.fallback_count;
    result.conditional_extrema_bundle_count += shard.extrema_count;
    result.has_reconvergent_crpr_winners |= shard.reconvergent_winners;
  }
  // Keep one original data witness per clock, outside the compact path
  // table. The optimizer can match the same constraint by its clock pins
  // and zero-skew slack after common-path removal.
  const auto report_setup = [&](const FastStaTimingRelationFact& check) {
    if (check.launch_clock_node_id >= context.nodes.size() || check.capture_clock_node_id >= context.nodes.size()
        || check.launch_node_id >= context.nodes.size() || check.capture_node_id >= context.nodes.size()) {
      return;
    }
    std::size_t launch_fanout = 0;
    for (const auto id : context.nodes[check.launch_node_id].output_net_ids) {
      if (id < context.nets.size()) {
        launch_fanout += context.netLoads(context.nets[id]).size();
      }
    }
    const FastStaNetId net = context.nodes[check.capture_node_id].incoming_net_id;
    CTSLOG.info(Loc::current(), "Clock delay setup witness: clock=", check.launch_clock_name, ", launch=", check.launch_pin_name,
                ", capture=", check.capture_pin_name, ", launch_clock_pin=", context.nodes[check.launch_clock_node_id].name(),
                ", capture_clock_pin=", context.nodes[check.capture_clock_node_id].name(),
                ", slack_at_zero_skew_ns=", std::setprecision(std::numeric_limits<double>::max_digits10), check.slack_ns + check.adverse_clock_skew_ns,
                ", arrival_ns=", check.arrival_ns, ", required_ns=", check.required_ns, ", requirement_ns=", check.requirement_ns,
                ", captured_slack_ns=", check.slack_ns, ", launch_fanout=", launch_fanout,
                ", capture_net_fanout=", net < context.nets.size() ? context.netLoads(context.nets[net]).size() : 0U);
  };
  if (batch && context.wrapper && !context.logicGraph().launches.empty()) {
    std::vector<FastStaTimingRelationFact> composed;
    if (batch->controls && !batch->controls(context, result, composed)) {
      result.diagnostic = "clock_batch_controls_unavailable";
      return false;
    }
    std::ranges::sort(composed, {}, &FastStaTimingRelationFact::capture_node_id);
    for (const auto& fact : composed) {
      const auto edges = (static_cast<std::size_t>(fact.launch_clock_transition) << 3) | (static_cast<std::size_t>(fact.capture_clock_transition) << 2)
                         | (static_cast<std::size_t>(fact.reference_transition) << 1) | static_cast<std::size_t>(fact.data_transition);
      const auto launch = FastStaPointIndexOf(fact.launch_clock_node_id);
      const auto capture = FastStaPointIndexOf(fact.capture_clock_node_id);
      const FastStaTimingPoint point{.launch_node_id = FastStaPointIndexOf(fact.launch_node_id), .launch_clock_node_id = launch};
      const double raw_slack = fact.slack_ns - fact.crpr_ns;
      const double raw_skew_delta = (fact.check == FastStaTimingCheckKind::kSetup ? -1.0 : 1.0) * (fact.adverse_clock_skew_ns + fact.crpr_ns);
      batch->observe({fact.launch_clock_name, fact.capture_clock_name, FastStaEvents::role(context, point), fact.check, true, false, false, 0},
                     FastStaPointIndexOf(fact.capture_node_id), capture + 1, static_cast<unsigned>(edges), raw_slack, fact.slack_ns,
                     fact.slack_ns + fact.adverse_clock_skew_ns, raw_skew_delta, "composed", launch);
      if (auto it = batch->holds.find(fact.relation_id); it != batch->holds.end()) {
        batch->valid &= fact.slack_ns >= it->second;
        batch->holds.erase(it);
      }
    }
  }
  if (batch && check_count == 0 && outputs.empty() && batch->groups.empty() && batch->holds.empty() && context.logicGraph().launches.empty()) {
    return true;
  }
  if (batch) {
    if (batch->phase == FastStaGateBatch::Phase::kReference)
      for (const auto& [group, hits] : exemptions) {
        const auto& [from, to, hold, status] = group;
        CTSLOG.info(Loc::current(), "Clock attribution: from=", from, ", to=", to, ", group=exempt, hold=", hold,
                    ", bare_zero_skew_WNS=NA, CP1_interclock_latency_delta=NA, CP1_WNS=NA, SDC_exception_status=", status, ", ep=NA, hits=", hits);
      }
    const bool safe = batch->finish();
    CTSLOG.info(Loc::current(), "Clock batch: phase=", static_cast<unsigned>(batch->phase), ", keys=", batch->count, ", groups=", batch->groups.size(),
                ", shards=", shard_count, ", stream=", stream, ", accepted=", safe, ", failed_endpoint=", batch->failed);
    if (!safe) {
      batch->failed_pin = batch->failed < context.nodes.size() ? context.nodes[batch->failed].name() : std::string{};
      const auto pin = [&](auto id) { return id < context.nodes.size() ? context.nodes[id].name() : std::string{}; };
      for (const auto& event : batch->failures)
        for (auto id : {event.launch, event.capture})
          if (id < context.nodes.size())
            batch->failed_clock_pins.push_back(pin(id));
      auto& [from, to, role, kind, gating, output, async, rule] = batch->rejected;
      batch->failed_group = from + "/" + to + "/" + std::to_string(static_cast<unsigned>(role)) + "/"
                            + (kind == FastStaTimingCheckKind::kSetup ? "setup" : "hold") + "/" + std::to_string(gating) + "/" + std::to_string(output) + "/"
                            + std::to_string(async) + "/" + std::to_string(rule);
      const auto it = batch->groups.find(batch->rejected);
      const auto side = batch->rejected_side;
      FastStaGateBatch::Summary ref, cand;
      if (it != batch->groups.end()) {
        ref = it->second.retained[side];
        cand = it->second.trial[side];
      }
      const auto witness = batch->failures.empty() ? FastStaGateBatch::Witness{} : batch->failures.front();
      CTSLOG.info(Loc::current(), "Clock batch rejected: reason=", batch->reason, ", group=", batch->failed_group, ", cppr=", side,
                  ", ref_W/N/TNS_ep=", std::setprecision(kLogPrecision), ref.worst, "/", ref.sum, "/", ref.endpoints, ", cand_W/N/TNS_ep=", cand.worst, "/",
                  cand.sum, "/", cand.endpoints, ", failed_pin=", batch->failed_pin, ", launch_clock=", pin(witness.launch),
                  ", capture_clock=", pin(witness.capture), ", witnesses=", batch->failures.size());
      result.diagnostic = "clock_batch_rejected";
      return false;
    }
    if (stream)
      return true;
  }
  if (!path_limits.empty()) {
    // Retain the published relation order and deduplication without copying
    // launch/capture pin strings or storing the full timing facts.
    std::vector<std::vector<const PathRelation*>> paths_by_clock(path_count);
    for (const auto& shard : shards) {
      for (const auto& path : shard.paths) {
        paths_by_clock[path.clock_index].push_back(&path);
      }
    }
    auto merges = result.launch_merges ? std::move(result.launch_merges->merges) : std::vector<CompactLaunchMerge>{};
    result.launch_merges.reset();
    constexpr auto tag = CompactLaunchMerge::kMerge;
    for (std::size_t i = 0; i < path_count; ++i) {
      auto& limits = path_limits[i].limits;
      const FastStaTimingRelationFact* selected = nullptr;
      for (const auto& shard : shards) {
        const auto& worst = shard.worst_setup[i];
        if (worst && (!selected || worst->slack_ns < selected->slack_ns)) {
          selected = &*worst;
        }
      }
      if (selected) {
        report_setup(*selected);
      }
      auto& paths = paths_by_clock[i];
      const auto order = [&](const PathRelation* path) {
        const auto& [q, ep, launch, ck, edges, kind, to] = path->identity;
        const auto name = [&](auto id) -> std::tuple<std::string_view, std::string_view, FastStaPointIndex> {
          if (id >= context.nodes.size())
            return {};
          const auto& node = context.nodes[id];
          return {node.source_pin ? node.instName() : node.side().name, node.portName(), id};
        };
        const std::string_view prefix = path->output ? "output_" : path->gating ? "gating_" : "";
        const std::string_view check = path->asynchronous ? (path->setup ? "recovery" : "removal") : (path->setup ? "setup" : "hold");
        return std::tuple{to, name(q), name(ep), prefix, check, !(edges & 1), !(edges & 8), !(edges & 4), name(ck), name(launch), !(edges & 2), path->slack_ns};
      };
      std::ranges::sort(paths, {}, order);
      std::vector<FastStaPointIndex> pin_index(context.nodes.size(), kInvalidFastStaPointIndex);
      const auto pin = [&](FastStaNodeId node) {
        auto& index = pin_index[node];
        if (index == kInvalidFastStaPointIndex) {
          index = FastStaPointIndexOf(limits.pins.size());
          limits.pins.push_back(context.nodes[node].name());
        }
        return index;
      };
      auto& checks = limits.checks;
      std::size_t directed_relations = 0;
      std::size_t outputs = 0U;
      const PathRelation* previous = nullptr;
      for (const auto* path : paths) {
        if (previous != nullptr && previous->identity == path->identity) {
          continue;
        }
        previous = path;
        const double slack = path->slack_ns + path->adverse_skew_ns;
        if (path->window || path->output || path->role != FastStaLaunchRole::kRegister) {
          limits.windows.push_back({path->window ? path->window : pin(path->launch), path->output ? kInvalidFastStaPointIndex : pin(path->capture), slack,
                                    path->setup ? FastStaTimingCheckKind::kSetup : FastStaTimingCheckKind::kHold, path->launch_edge, path->capture_edge,
                                    path->output, path->role, path->gating, path->asynchronous});
        }
        if (path->output) {
          ++outputs;
          continue;
        }
        pin(path->launch);
        pin(path->capture);
        paths[directed_relations++] = path;
      }
      const auto ends = [&](const PathRelation* p) {
        const auto a = pin_index[p->launch], b = pin_index[p->capture];
        return std::tuple{p->setup ? a : b,
                          p->setup ? b : a,
                          p->setup ? p->launch_edge : p->capture_edge,
                          p->setup ? p->capture_edge : p->launch_edge,
                          p->setup ? FastStaTimingCheckKind::kSetup : FastStaTimingCheckKind::kHold,
                          p->role,
                          p->gating,
                          p->asynchronous};
      };
      auto rows = std::span(paths).first(directed_relations);
      std::ranges::sort(rows, {}, ends);
      std::size_t unique = 0;
      for (std::size_t j = 0; j < rows.size(); ++j)
        unique += !j || ends(rows[j]) != ends(rows[j - 1]);
      checks = std::vector<FastStaClockPathLimit>(unique);
      std::size_t pos = 0;
      for (std::size_t j = 0; j < rows.size();) {
        auto key = ends(rows[j]);
        auto [a, b, x, y, kind, role, gate, async] = key;
        double slack = std::numeric_limits<double>::infinity();
        while (j < rows.size()) {
          slack = std::min(slack, rows[j]->slack_ns + rows[j]->adverse_skew_ns);
          ++j;
          if (j >= rows.size() || key != ends(rows[j])) {
            break;
          }
        }
        checks[pos++] = {a, b, x, y, slack, kind, role, gate, async};
      }
      CTSLOG.info(Loc::current(), "Clock relation coverage: clock=", path_limits[i].clock_name, ", raw=", paths.size(),
                  ", duplicates=", paths.size() - directed_relations - outputs, ", outputs=", outputs, ", unique_directed=", directed_relations,
                  ", collapsed=", directed_relations - checks.size(), ", retained=", checks.size());
      if (limits.windows.empty()) {
        continue;
      }
      std::vector<FastStaPointIndex> remap(merges.size());
      const auto mark = [&](FastStaPointIndex ref) -> void {
        if (ref & tag) {
          remap[ref ^ tag] = tag;
        }
      };
      for (const auto& check : limits.windows) {
        mark(check.launch_ref);
      }
      for (auto j = merges.size(); j-- > 0U;) {
        if (remap[j]) {
          mark(merges[j].left_ref);
          mark(merges[j].right_ref);
        }
      }
      const auto project = [&](FastStaPointIndex ref) -> FastStaPointIndex { return (ref & tag) ? remap[ref ^ tag] : pin(ref); };
      auto& packed = limits.window_merges;
      const bool reuse = path_count == 1U;
      if (reuse) {
        packed = std::move(merges);
      }
      std::size_t count = 0U;
      for (std::size_t j = 0U; j < remap.size(); ++j) {
        if (remap[j]) {
          auto merge = reuse ? packed[j] : merges[j];
          merge.left_ref = project(merge.left_ref);
          merge.right_ref = project(merge.right_ref);
          remap[j] = tag | static_cast<FastStaPointIndex>(count);
          if (reuse) {
            packed[count] = merge;
          } else {
            packed.push_back(merge);
          }
          ++count;
        }
      }
      packed.resize(count);
      for (auto& check : limits.windows) {
        if (check.launch_ref & tag) {
          check.launch_ref = remap[check.launch_ref ^ tag];
        }
      }
    }
    if (!compact_checks)
      return true;
    for (auto& shard : shards)
      std::vector<PathRelation>().swap(shard.paths);
  }
  const auto merge = [&](auto& target, auto member) {
    if (shards.size() == 1U) {
      target = std::move(shards.front().*member);
    } else {
      target.reserve(relation_count);
      for (auto& shard : shards) {
        auto& values = shard.*member;
        std::ranges::move(values, std::back_inserter(target));
        std::remove_reference_t<decltype(values)>{}.swap(values);
      }
    }
    std::ranges::sort(target,
                      [](const auto& lhs, const auto& rhs) { return std::tie(lhs.relation_id, lhs.slack_ns) < std::tie(rhs.relation_id, rhs.slack_ns); });
    const auto identity = [](const auto& relation) -> const std::string& { return relation.relation_id; };
    target.erase(std::ranges::unique(target, {}, identity).begin(), target.end());
  };
  if (compact_checks) {
    // Keep the original identity order and minimum slack. Only materialize
    // long endpoint names for one launch group at a time, after DAG packing.
    std::map<std::string, std::vector<const FastStaStoredCheck*>> launches;
    for (const auto& shard : shards) {
      for (const auto& check : shard.checks) {
        auto prefix = check.launchClock(context) + "|" + check.captureClock(context) + "|" + context.nodes.at(check.launch_node_id).name() + "|";
        // Include exactly three separators even for escaped pin names.
        prefix.resize(prefix.find('|', prefix.find('|', prefix.find('|') + 1U) + 1U) + 1U);
        launches[std::move(prefix)].push_back(&check);
      }
    }
    result.stored_checks.reserve(relation_count);
    std::vector<std::pair<std::string, const FastStaStoredCheck*>> ordered;
    const FastStaStoredCheck* worst = nullptr;
    for (const auto& [prefix, checks] : launches) {
      ordered.clear();
      for (const auto* row : checks)
        ordered.emplace_back(row->identity(context), row);
      std::ranges::sort(ordered, [](const auto& lhs, const auto& rhs) -> bool {
        return std::tie(lhs.first, lhs.second->slack_ns) < std::tie(rhs.first, rhs.second->slack_ns);
      });
      std::string_view previous;
      for (const auto& [key, row] : ordered) {
        if (previous == key)
          continue;
        previous = key;
        result.stored_checks.push_back(*row);
        if (row->check == FastStaTimingCheckKind::kSetup && (!worst || row->slack_ns < worst->slack_ns) && row->launch_clock_node_id < context.nodes.size()
            && row->capture_clock_node_id < context.nodes.size() && row->launch_node_id < context.nodes.size()
            && row->launchClock(context) == row->captureClock(context))
          worst = row;
      }
    }
    if (worst && path_limits.empty())
      report_setup(worst->materialize(context));
  } else {
    merge(result.relations, &CheckShard::relations);
  }
  result.launch_merges.reset();
  return true;
};

auto ExtractLogicRelations(const FastStaContext& context, const std::unordered_map<FastStaNodeId, double>& clock_deltas, LogicAnalysis& result,
                           std::span<FastStaClockPathCapture> path_limits, bool compact_checks) -> bool
{
  return extractLogicRelationsImpl(context, clock_deltas, result, path_limits, compact_checks);
}

}  // namespace icts::fast_sta
