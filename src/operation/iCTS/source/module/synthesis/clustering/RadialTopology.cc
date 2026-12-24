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

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>
#include <numeric>
#include <ranges>
#include <tuple>

#include "ClusterTree.hh"
#include "Logger.hh"

namespace icts::clustering {
namespace {

struct Reach
{
  double source_dbu;
  double stage_dbu;
  std::size_t fanout;
  double wire_pf_per_dbu;
  double stage_cap_pf;
  double source_cap_pf;
  double min_input_cap_pf;
  double pin_span_dbu;
};

auto estimateReach(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing) -> Reach
{
  const double rate = routing.minFullTrackCapPerUm();
  double cap = 0.0;
  double pin_span = 0.0;
  double pin_cap = std::numeric_limits<double>::infinity();
  for (const auto& master : timing.masters()) {
    cap = std::max(cap, master.hard_cap_pf);
    pin_cap = std::min(pin_cap, master.driver.liberty.input_cap_pf);
    const auto& geometry = master.driver.geometry;
    pin_span = std::max(pin_span, ManhattanDbu(geometry.input_offset_dbu, geometry.output_offset_dbu));
  }
  const double source_cap = input.source.full_track_cap_limit_pf.value_or(input.source.cap_limit_pf);
  const auto dbu = routing.rc().dbu_per_um;
  const bool has_wire_cap = rate > 0.0 && dbu > 0.0;
  const double unbounded = std::numeric_limits<double>::infinity();
  return {has_wire_cap ? source_cap * dbu / rate : unbounded,
          has_wire_cap ? cap * dbu / rate + pin_span : unbounded,
          std::max<std::size_t>(1U, input.max_fanout),
          has_wire_cap ? rate / dbu : 0.0,
          cap,
          source_cap,
          pin_cap,
          pin_span};
}

auto capacity(std::size_t degree, std::size_t levels, std::size_t ceiling) -> std::size_t
{
  std::size_t limit = 1U;
  for (; levels != 0U && limit < ceiling; --levels) {
    limit = limit > ceiling / degree ? ceiling : degree * limit;
  }
  return limit;
}

auto interpolate(Point<int> from, Point<int> to, double fraction) -> Point<int>
{
  return {static_cast<int>(std::lround(std::lerp(from.get_x(), to.get_x(), fraction))),
          static_cast<int>(std::lround(std::lerp(from.get_y(), to.get_y(), fraction)))};
}

enum class PartitionOrder
{
  kSector,
  kReachSector,
  kMedian,
  kRadius,
};

struct Profile
{
  PartitionOrder order;
  unsigned desired_fanout;
  bool pull_leaves = false;
  bool shared_entrance = false;
  bool mixed_depth = false;
  bool repair_source = false;
};

struct SearchWork
{
  std::size_t remaining = 0U;
  std::size_t pose_remaining = 0U;
  std::size_t pose_queries = 0U;
  std::size_t cap_pruned = 0U;
  std::size_t partitions = 0U;
  std::size_t formed = 0U;
  std::size_t partial = 0U;
  std::size_t unreachable = 0U;
  std::size_t no_pose = 0U;
  std::size_t exhausted = 0U;
  double minimum_source_load = std::numeric_limits<double>::infinity();
  double minimum_heaviest_l1 = std::numeric_limits<double>::infinity();
  double minimum_upper_peak_load = std::numeric_limits<double>::infinity();
  double closest_over_cap_l1_bound = std::numeric_limits<double>::infinity();
};

// A preserved boundary has timing arcs as well as already synthesized
// downstream buffers. Only the latter consume the generated depth budget.
// Full source-to-sink timing is still checked by CertifyRadialTree.
auto generatedHeight(const ClusterNode& node) -> std::size_t
{
  return node.driver ? node.height : node.load.downstream_generated_depth.value_or(node.height);
}

auto canReachFrontier(const ClusterSynthInput& input, std::span<const ClusterNode> nodes, const LoadGroup& frontier, const Reach& reach, std::size_t depth)
    -> bool
{
  if (!(reach.wire_pf_per_dbu > 0.0)) {
    return true;
  }
  // Every extra stage consumes at least one characterized input pin. The
  // last hop pays the actual frontier receiver's pin capacitance.
  const double stage = reach.stage_dbu - reach.min_input_cap_pf / reach.wire_pf_per_dbu;
  return std::ranges::all_of(frontier, [&](auto id) {
    const auto& node = nodes[id];
    const auto radius = ManhattanDbu(input.source.point, node.load.access_geom.point);
    const auto height = generatedHeight(node);
    return height <= depth && radius + node.load.pin_cap_pf / reach.wire_pf_per_dbu <= reach.source_dbu + (depth - height) * std::max(0.0, stage);
  });
}

struct PulledFrontier
{
  std::vector<ClusterNode> nodes;
  LoadGroup frontier;
  std::size_t moved = 0U;
  std::size_t split = 0U;
  double outer_radius_dbu = 0.0;
  double source_reach_um = 0.0;
  double stage_reach_um = 0.0;
};

auto pullOuterLeaves(const ClusterSynthInput& input, const StageTimingModel& timing, const DriverPlacement& placement, const RouteEstimator& routing,
                     std::span<const ClusterNode> nodes, const LoadGroup& frontier, const Reach& reach, std::size_t depth, bool shallow,
                     std::size_t incumbent_entries) -> PulledFrontier
{
  if (depth < 2U || !(reach.wire_pf_per_dbu > 0.0) || !std::isfinite(reach.stage_dbu)) {
    return {};
  }
  // Use the single-path cap bound as the optimistic envelope. Restrict leaf
  // trials to its outer shell when shortening several trunk stages.
  const double hop = reach.stage_dbu - reach.min_input_cap_pf / reach.wire_pf_per_dbu;
  const double boundary = reach.source_dbu + (depth - 1U) * hop;
  const double shorter_boundary = boundary - hop;
  const double shell = shallow ? 0.0 : std::max(0.0, shorter_boundary);
  const auto& source = input.source.point;
  const bool qualified = routing.hasPinAccessObstructions() && input.source.default_port_cap_budget;
  const double dbu = routing.rc().dbu_per_um;
  const auto source_distance = [&](const ClockLoad& load) {
    if (qualified) {
      const double wire = placement.sourceDistanceUm(load);
      if (std::isfinite(wire)) {
        return wire * dbu;
      }
    }
    return ManhattanDbu(source, load.access_geom.point);
  };
  std::vector<double> routed_radius(qualified ? nodes.size() : 0U);
  if (qualified) {
    for (const auto id : frontier) {
      routed_radius[id] = source_distance(nodes[id].load);
    }
  }
  const auto radius = [&](std::size_t id) { return qualified ? routed_radius[id] : source_distance(nodes[id].load); };
  const double outer = radius(std::ranges::max(frontier, {}, radius));
  if (!qualified && !shallow && (outer < shell || outer > boundary + hop)) {
    return {};
  }
  auto stage_reach = qualified ? std::min(hop, RepeaterReachUm(timing, routing, input.max_slew_ns, outer / dbu) * dbu) : hop;
  const double source_rate = routing.fullTrackExtensionCapPf(dbu) / dbu;
  auto source_reach = qualified && source_rate > 0.0 ? std::min(reach.source_dbu, reach.source_cap_pf / source_rate) : reach.source_dbu;
  if (qualified && incumbent_entries > 0U && source_rate > 0.0) {
    const double cap_share = reach.source_cap_pf / incumbent_entries;
    const double end_cap = std::max(routing.rc().capacitance_end_pf, routing.rc().timing_capacitance_end_pf);
    const auto degree = std::clamp<std::size_t>(std::ceil(std::pow(static_cast<double>(frontier.size()) / incumbent_entries, 1.0 / (depth - 1U))), 1U,
                                                std::min(frontier.size(), reach.fanout));
    const double pin_cap
        = std::accumulate(frontier.begin(), frontier.end(), 0.0, [&](double cap, auto id) { return cap + nodes[id].load.pin_cap_pf; }) / frontier.size();
    source_reach = std::max(0.0, cap_share - pin_cap - 2.0 * end_cap) / source_rate;

    // Estimate the footprint of a compact cluster at the required fanout
    // using the leaf forest's actual pin coordinates.
    std::vector<double> spans;
    spans.reserve(frontier.size());
    LoadGroup neighbors = frontier;
    std::vector<ClockLoad> group_loads;
    group_loads.reserve(degree);
    for (const auto id : frontier) {
      const auto& pin = nodes[id].load.access_geom.point;
      const auto nearest = [&](auto child) { return std::pair{ManhattanDbu(pin, nodes[child].load.access_geom.point), child}; };
      std::ranges::nth_element(neighbors, neighbors.begin() + static_cast<std::ptrdiff_t>(degree - 1U), {}, nearest);
      const auto group = std::span(neighbors).first(degree);
      group_loads.clear();
      for (const auto child : group) {
        group_loads.push_back(nodes[child].load);
      }
      const auto bounds = LoadBounds(group_loads);
      const auto local = routing.measure(pin, group_loads);
      spans.push_back(local ? local->wirelength_um * dbu : ManhattanDbu(bounds.get_lower_left(), bounds.get_upper_right()));
    }
    const auto median = spans.begin() + static_cast<std::ptrdiff_t>(spans.size() / 2U);
    std::ranges::nth_element(spans, median);
    stage_reach = std::min(stage_reach, LoadedRadialAdvanceUm(timing, routing, input.max_slew_ns, outer / dbu, degree, degree * pin_cap, *median) * dbu);
    CTSLOG.info(Loc::current(), "Clock radial cluster load: root=", input.root_net->get_name(), ", depth=", depth, ", source_entries=", incumbent_entries,
                ", trunk_fanout=", degree, ", trunk_pin_cap_pf=", degree * pin_cap, ", receiver_span_um=", *median / dbu);
  }
  const double covered = source_reach + (depth - 1U) * stage_reach;
  LoadGroup outer_leaves;
  std::ranges::copy_if(frontier, std::back_inserter(outer_leaves),
                       [&](auto id) { return nodes[id].driver && nodes[id].height == 1U && (qualified ? radius(id) > covered : radius(id) >= shell); });
  if (qualified) {
    CTSLOG.info(Loc::current(), "Clock radial frontier reach: root=", input.root_net->get_name(), ", depth=", depth, ", radius_um=", outer / dbu,
                ", source_reach_um=", source_reach / dbu, ", hop_reach_um=", stage_reach / dbu, ", covered_um=", covered / dbu,
                ", deficit_branches=", outer_leaves.size());
  }
  std::ranges::stable_sort(outer_leaves, std::greater{}, radius);
  const auto root_fanout = std::min<std::size_t>(EffectiveRootMaxFanout(input), frontier.size());
  if (!qualified) {
    outer_leaves.resize(std::min(outer_leaves.size(), reach.fanout * root_fanout));
  }
  PulledFrontier result{{nodes.begin(), nodes.end()}, frontier};
  result.source_reach_um = source_reach / dbu;
  result.stage_reach_um = stage_reach / dbu;
  for (const auto id : outer_leaves) {
    const auto& node = nodes[id];
    const auto& old = *node.driver;
    const auto make_loads = [&](const LoadGroup& children) {
      std::vector<ClockLoad> loads;
      loads.reserve(children.size());
      for (const auto child : children) {
        loads.push_back(nodes[child].load);
      }
      return loads;
    };
    const auto loads = make_loads(node.children);
    const auto cap = LoadConstrainedCap(shallow ? old.master->hard_cap_pf : reach.stage_cap_pf, old.master->driver.output_limits.cap_forced, loads);
    const double min_step = shallow ? input.minimum_route_pitch_dbu : std::max(input.minimum_route_pitch_dbu, CellSpanDbu(old.placement.geometry));
    const auto moved_radius = [&](const DriverChoice& driver) { return source_distance(driver.load); };
    const auto select = [&](std::span<const ClockLoad> children, Point<int> start, double headroom) -> std::optional<DriverChoice> {
      const double distance = ManhattanDbu(start, source);
      if (distance < min_step) {
        return std::nullopt;
      }
      // The reachable upstream tiers pay their own wire. A leaf only
      // needs to recover the radial deficit that exceeds that coverage.
      const double needed = qualified ? std::min(std::max(0.0, radius(id) - covered) + min_step, stage_reach) : shallow ? reach.stage_dbu : hop / 2.0;
      const double max_pull = std::min(1.0, needed / distance);
      const double predicted = std::min(max_pull, headroom);
      const auto at = [&](const Point<int>& anchor) -> std::optional<DriverChoice> {
        auto moved = shallow ? placement.repositionRobustAt(old, children, anchor)
                             : placement.selectRadialAt(children, old.load.polarity, anchor, timing.stageDelay(), timing.masters().front().slope_ns_per_pf);
        if (!moved || moved->route.fullTrackLoadPf() > cap || moved_radius(*moved) >= radius(id)
            || (qualified && (ManhattanDbu(start, moved->output) > predicted * distance || routing.blocksPinAccessMove(old.output, moved->output)))
            || moved->load.arrival_max_ns > old.load.arrival_max_ns + timing.stageDelay()) {
          return std::nullopt;
        }
        return moved;
      };
      // Try the electrical reach, then bisect down to a legal cell step.
      const double initial = shallow || qualified ? predicted : max_pull;
      for (double fraction = initial; fraction > 0.0 && fraction * distance >= min_step;
           fraction = fraction > predicted ? predicted : std::midpoint(0.0, fraction)) {
        if (auto moved = at(interpolate(start, source, fraction))) {
          return moved;
        }
        if (!shallow && radius(id) > shorter_boundary) {
          // A rectilinear approach can keep a pin accessible when the
          // diagonal preference lands behind a macro or between rows.
          for (const Point<int> bend : {Point<int>{source.get_x(), start.get_y()}, Point<int>{start.get_x(), source.get_y()}}) {
            const double first = ManhattanDbu(start, bend) / distance;
            if (first > 0.0 && first < 1.0) {
              const auto anchor
                  = fraction <= first ? interpolate(start, bend, fraction / first) : interpolate(bend, source, (fraction - first) / (1.0 - first));
              if (auto moved = at(anchor)) {
                return moved;
              }
            }
          }
        }
      }
      return std::nullopt;
    };
    const double extension_cap = routing.fullTrackExtensionCapPf(ManhattanDbu(old.output, source));
    const double headroom = extension_cap > 0.0 ? (cap - old.route.fullTrackLoadPf()) / extension_cap : 1.0;
    auto moved = select(loads, old.output, headroom);
    const double best_radius = moved ? moved_radius(*moved) : radius(id);
    if (!shallow && best_radius > (qualified ? covered : shorter_boundary) && node.children.size() >= 2U && result.split < root_fanout) {
      // Dividing an over-tight leaf cuts both the pin sum and receiver span.
      // Retain the split only when both halves are legal and improve reach.
      auto children = node.children;
      const auto bounds = LoadBounds(loads);
      const bool horizontal = static_cast<double>(bounds.get_max_x()) - bounds.get_min_x() >= static_cast<double>(bounds.get_max_y()) - bounds.get_min_y();
      std::ranges::stable_sort(children, {}, [&](auto child) {
        const auto& pin = nodes[child].load.access_geom.point;
        return horizontal ? pin.get_x() : pin.get_y();
      });
      const auto mid = children.begin() + static_cast<std::ptrdiff_t>(children.size() / 2U);
      std::array<LoadGroup, 2U> halves{LoadGroup{children.begin(), mid}, LoadGroup{mid, children.end()}};
      std::array<std::optional<DriverChoice>, 2U> drivers;
      for (std::size_t i = 0; i < halves.size(); ++i) {
        const auto half_loads = make_loads(halves[i]);
        drivers[i] = select(half_loads, LoadBounds(half_loads).clamp(old.output), 1.0);
      }
      if (drivers[0] && drivers[1] && drivers[0]->placement.origin != drivers[1]->placement.origin
          && std::max(moved_radius(*drivers[0]), moved_radius(*drivers[1])) + min_step < best_radius) {
        result.nodes[id] = {drivers[0]->load, std::move(halves[0]), std::move(drivers[0]), 1U};
        result.frontier.push_back(result.nodes.size());
        result.nodes.push_back({drivers[1]->load, std::move(halves[1]), std::move(drivers[1]), 1U});
        ++result.split;
        ++result.moved;
        continue;
      }
    }
    if (moved) {
      result.nodes[id].load = moved->load;
      result.nodes[id].driver = std::move(moved);
      ++result.moved;
    }
  }
  for (const auto id : result.frontier) {
    result.outer_radius_dbu = std::max(result.outer_radius_dbu, ManhattanDbu(source, result.nodes[id].load.access_geom.point));
  }
  return result;
}

class RadialPlanner
{
 public:
  RadialPlanner(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, const DriverPlacement& placement,
                std::span<const ClusterNode> seed, Reach reach)
      : _input(input), _timing(timing), _routing(routing), _placement(placement), _seed(seed), _reach(reach)
  {
    for (const auto& load : input.loads) {
      _endpoints += load.sink_weight;
    }
  }

  auto plan(const LoadGroup& frontier, std::size_t branches, std::size_t depth, const Profile& profile, SearchWork& work) -> std::optional<RadialTree>
  {
    ++work.partitions;
    _nodes.assign(_seed.begin(), _seed.end());
    _entries.clear();
    _profile = profile;
    auto groups = partition(frontier, branches, profile.order);
    std::ranges::stable_sort(groups, std::greater{},
                             [&](const LoadGroup& group) { return radius(std::ranges::max(group, {}, [&](auto id) { return radius(id); })); });
    const auto& source = _input.source.point;
    // Reserve wire and pin capacitance on the source before forming its
    // children. The planned entrances can use a common source corridor.
    const double width
        = std::ranges::max(_timing.masters() | std::views::transform([](const auto& master) { return static_cast<double>(master.driver.geometry.width_dbu); }));
    const double limit = _reach.source_cap_pf;
    const double share = limit > 0.0 ? std::max(0.0, 1.0 - branches * _reach.min_input_cap_pf / limit) : 0.0;
    const auto shared = profile.shared_entrance ? entranceGuide(frontier, _reach.source_dbu * share) : source;
    LoadGroup roots;
    for (const auto& group : groups) {
      const auto slot_x = static_cast<double>(shared.get_x()) + width * static_cast<double>(roots.size());
      const auto entry = profile.shared_entrance ? Point<int>{static_cast<int>(std::clamp(slot_x, static_cast<double>(std::numeric_limits<int>::min()),
                                                                                          static_cast<double>(std::numeric_limits<int>::max()))),
                                                              shared.get_y()}
                                                 : source;
      auto root = grow(group, depth, 1U, _input.source.polarity, entry, work);
      if (!root) {
        work.partial = std::max(work.partial, roots.size());
        return std::nullopt;
      }
      roots.push_back(*root);
      _entries.push_back(_nodes[*root].load);
      // Adding more entrances cannot reduce the pin sum or bounding box
      // of the fixed entrances in this partition.
      if (profile.mixed_depth && !profile.repair_source && roots.size() < branches && sourceCapLowerBound() > limit) {
        ++work.cap_pruned;
        return std::nullopt;
      }
    }
    ++work.formed;
    double heaviest_l1 = 0.0;
    for (const auto root : roots) {
      if (const auto& driver = _nodes[root].driver) {
        heaviest_l1 = std::max(heaviest_l1, driver->route.fullTrackLoadPf());
      }
    }
    if (const auto route = _routing.measure(_input.source.point, _entries, _input.source.pin_layers)) {
      const double source_load = route->fullTrackLoadPf();
      work.minimum_source_load = std::min(work.minimum_source_load, source_load);
      work.minimum_heaviest_l1 = std::min(work.minimum_heaviest_l1, heaviest_l1);
      work.minimum_upper_peak_load = std::min(work.minimum_upper_peak_load, std::max(source_load, heaviest_l1));
    }
    auto metrics = CertifyRadialTree(_input, _routing, _placement, _timing, _nodes, roots);
    if (!metrics) {
      return std::nullopt;
    }
    return RadialTree{std::move(_nodes), {std::move(roots), std::move(*metrics), 0U, "radial_top_down"}};
  }

 private:
  auto point(std::size_t id) const -> const Point<int>& { return _nodes[id].load.access_geom.point; }

  auto radius(std::size_t id) const -> double { return ManhattanDbu(_input.source.point, point(id)); }

  auto bound(std::size_t upstream_hops) const -> double
  {
    const double reach = upstream_hops == 1U ? _reach.source_dbu : _reach.source_dbu + (upstream_hops - 1U) * _reach.stage_dbu;
    // A complete set of trunk groups also lets source closure try a joint
    // repair with the actual routed net. Keep its guidance bound finite.
    return _profile.repair_source ? reach + _reach.stage_dbu / 2.0 : reach;
  }

  auto sourceCapLowerBound() const -> double
  {
    const auto bounds = LoadBounds(_entries);
    const auto& source = _input.source.point;
    const double span = ManhattanDbu(bounds.get_lower_left(), bounds.get_upper_right()) + ManhattanDbu(source, bounds.clamp(source));
    return std::accumulate(_entries.begin(), _entries.end(), span * _reach.wire_pf_per_dbu,
                           [](double sum, const ClockLoad& load) { return sum + load.pin_cap_pf; });
  }

  auto partition(LoadGroup ids, std::size_t count, PartitionOrder order) const -> std::vector<LoadGroup>
  {
    if (count == 1U) {
      return {std::move(ids)};
    }
    if (order == PartitionOrder::kMedian) {
      const auto [left, right] = std::ranges::minmax(ids, {}, [&](auto id) { return point(id).get_x(); });
      const auto [bottom, top] = std::ranges::minmax(ids, {}, [&](auto id) { return point(id).get_y(); });
      const bool horizontal
          = static_cast<double>(point(right).get_x()) - point(left).get_x() >= static_cast<double>(point(top).get_y()) - point(bottom).get_y();
      std::ranges::sort(ids, {}, [&](auto id) {
        const auto& p = point(id);
        return horizontal ? std::tuple{p.get_x(), p.get_y(), id} : std::tuple{p.get_y(), p.get_x(), id};
      });
      const auto left_count = count / 2U;
      const auto cut = ids.begin() + static_cast<std::ptrdiff_t>(ids.size() * left_count / count);
      auto first = partition({ids.begin(), cut}, left_count, order);
      auto second = partition({cut, ids.end()}, count - left_count, order);
      std::ranges::move(second, std::back_inserter(first));
      return first;
    }
    const auto& source = _input.source.point;
    // Put the angular seam through the largest empty wedge so a sector
    // around the negative x axis is contiguous as well.
    if (order == PartitionOrder::kSector || order == PartitionOrder::kReachSector) {
      const auto angle = [&](auto id) {
        return std::atan2(static_cast<double>(point(id).get_y()) - source.get_y(), static_cast<double>(point(id).get_x()) - source.get_x());
      };
      std::ranges::sort(ids, {}, [&](auto id) { return std::tuple{angle(id), radius(id), id}; });
      const double circle = 2.0 * std::acos(-1.0);
      double largest_gap = angle(ids.front()) + circle - angle(ids.back());
      auto seam = ids.begin();
      for (auto it = ids.begin() + 1; it != ids.end(); ++it) {
        if (const double gap = angle(*it) - angle(*(it - 1)); gap > largest_gap) {
          largest_gap = gap;
          seam = it;
        }
      }
      std::rotate(ids.begin(), seam, ids.end());
    } else {
      std::ranges::sort(ids, {}, [&](auto id) { return std::pair{radius(id), id}; });
    }
    std::vector<double> cumulative{0.0};
    for (const auto id : ids) {
      const double demand = order == PartitionOrder::kReachSector && _reach.source_dbu > 0.0 ? std::max(1.0, radius(id) / _reach.source_dbu) : 1.0;
      cumulative.push_back(cumulative.back() + demand);
    }
    std::vector<LoadGroup> groups;
    std::size_t first = 0U;
    for (std::size_t i = 1U; i < count; ++i) {
      const double share = cumulative.back() * i / count;
      const auto split = static_cast<std::size_t>(std::ranges::upper_bound(cumulative, share) - cumulative.begin() - 1);
      const auto last = std::clamp(split, first + 1U, ids.size() - (count - i));
      groups.emplace_back(ids.begin() + static_cast<std::ptrdiff_t>(first), ids.begin() + static_cast<std::ptrdiff_t>(last));
      first = last;
    }
    groups.emplace_back(ids.begin() + static_cast<std::ptrdiff_t>(first), ids.end());
    return groups;
  }

  auto place(const LoadGroup& children, Polarity polarity, std::size_t upstream_hops, const Point<int>& entrance, SearchWork& work) const
      -> std::optional<DriverChoice>
  {
    std::vector<ClockLoad> loads;
    loads.reserve(children.size());
    for (const auto id : children) {
      loads.push_back(_nodes[id].load);
    }
    if (std::ranges::any_of(loads, [&](const auto& load) { return load.polarity != loads.front().polarity; })) {
      return std::nullopt;
    }
    const auto& source = _input.source.point;
    double max_radius = bound(upstream_hops);
    if (_profile.mixed_depth && !_profile.repair_source && upstream_hops == 1U && _reach.wire_pf_per_dbu > 0.0) {
      const double pin_cap
          = std::accumulate(_entries.begin(), _entries.end(), _reach.min_input_cap_pf, [](double sum, const ClockLoad& load) { return sum + load.pin_cap_pf; });
      max_radius = std::max(0.0, (_reach.source_cap_pf - pin_cap) / _reach.wire_pf_per_dbu);
    }
    const auto box = LoadBounds(loads);
    const double span = ManhattanDbu(box.get_lower_left(), box.get_upper_right());
    const double pin_cap = std::accumulate(loads.begin(), loads.end(), 0.0, [](double sum, const ClockLoad& load) { return sum + load.pin_cap_pf; });
    const double available = _reach.stage_cap_pf - pin_cap;
    const double output_radius = max_radius + _reach.pin_span_dbu;
    const auto radius_of_load = [&](auto id) { return radius(id); };
    const double min_wire = std::max(span + std::max(0.0, ManhattanDbu(source, box.clamp(source)) - output_radius),
                                     radius(std::ranges::max(children, {}, radius_of_load)) - output_radius);
    const double cap_floor = pin_cap + min_wire * _reach.wire_pf_per_dbu;
    if (cap_floor > _reach.stage_cap_pf) {
      ++work.cap_pruned;
      if (upstream_hops == 1U) {
        work.closest_over_cap_l1_bound = std::min(work.closest_over_cap_l1_bound, cap_floor);
      }
      return std::nullopt;
    }
    const auto radius_of = [&](const DriverChoice& driver) { return ManhattanDbu(source, driver.load.access_geom.point); };
    const auto rank = [&](const DriverChoice& driver) {
      const double distance = ManhattanDbu(entrance, driver.load.access_geom.point);
      double source_cap = 0.0;
      if (upstream_hops == 1U) {
        auto entries = _entries;
        entries.push_back(driver.load);
        const auto route = _routing.measure(source, entries, _input.source.pin_layers);
        source_cap = route ? route->fullTrackLoadPf() : std::numeric_limits<double>::infinity();
      }
      const double limit = _reach.source_cap_pf;
      // A legal shared approach keeps the planned portal near the other
      // portals. Overflowing partial routes compete by their actual cap.
      const double overflow = _profile.shared_entrance ? std::max(0.0, source_cap - limit) : source_cap;
      return std::tuple{radius_of(driver) > max_radius, overflow, distance, driver.pin_access_detours, driver.score_ns};
    };
    // The local delay is averaged over this branch. Extra input capacitance
    // at a shared root delays every endpoint, including those on siblings.
    // Convert the upstream delay to the same weighted time units. At an
    // uncharacterized port the minimum-area legal driver is the reference.
    const auto weight = std::accumulate(loads.begin(), loads.end(), std::size_t{0}, [](auto count, const auto& load) { return count + load.sink_weight; });
    const auto& reference = std::ranges::min(_timing.masters(), {}, [](const auto& master) { return master.driver.liberty.area_um2; });
    double cap_price = reference.slope_ns_per_pf;
    if (upstream_hops == 1U && weight > 0U) {
      const auto& source_model = _input.source;
      if (source_model.liberty && source_model.cap_limit_pf > 0.0) {
        const auto at_cap
            = [&](double cap) { return StageTimingModel::evaluateDriver(*source_model.liberty, source_model.slew_ns, cap, FastStaAnalysisKind::kLate); };
        const auto unloaded = at_cap(0.0);
        const auto loaded = at_cap(source_model.cap_limit_pf);
        if (loaded && unloaded) {
          cap_price = std::max(0.0, std::ranges::max(loaded->delay_ns) - std::ranges::max(unloaded->delay_ns)) / source_model.cap_limit_pf;
        }
      }
      cap_price *= static_cast<double>(_endpoints) / weight;
    }
    std::vector<Point<int>> tried;
    const auto at = [&](const Point<int>& anchor) -> std::optional<DriverChoice> {
      if (work.pose_remaining == 0U || std::ranges::find(tried, anchor) != tried.end()) {
        return std::nullopt;
      }
      tried.push_back(anchor);
      --work.pose_remaining;
      ++work.pose_queries;
      auto candidate = _placement.selectRadialAt(loads, polarity, anchor, _timing.stageDelay(), cap_price);
      if (candidate && box.clamp(candidate->output) != candidate->output
          && std::ranges::any_of(loads, [](const auto& load) { return load.kind == LoadKind::kBuiltBuffer; })) {
        const auto& master = *candidate->master;
        const auto limit = LoadConstrainedCap(master.hard_cap_pf, master.driver.output_limits.cap_forced, loads);
        // An unbuffered port gives the radial builder freedom to
        // redistribute wire without moving across a fixed source arc.
        const auto& route = candidate->route;
        const double projected = _input.source.default_port_cap_budget ? RouteEstimator::projectedDetailedLoadPf(route, limit, true)
                                                                       : route.fullTrackLoadPf() + route.exterior_route_reserve_pf;
        if (projected > limit) {
          return std::nullopt;
        }
      }
      return candidate;
    };
    const auto facing = box.clamp(entrance);
    if (_profile.mixed_depth) {
      // HPWL plus the distance outside the receiver box is a lower bound
      // independent of the branching and detours in the actual route.
      std::optional<DriverChoice> guided;
      const auto probe_toward = [&](const Point<int>& direction) {
        const auto edge = box.clamp(direction);
        const double distance = ManhattanDbu(direction, edge);
        const double room = _reach.wire_pf_per_dbu > 0.0 ? available / _reach.wire_pf_per_dbu - span : distance;
        // The wire available outside the receiver box is bounded by the
        // electrical headroom. Halve it until the next point snaps to the
        // same routing track, then check the receiver boundary itself.
        const double pitch = std::max(1.0, _input.minimum_route_pitch_dbu);
        for (double pull = std::clamp(room, 0.0, distance);; pull = pull <= pitch ? 0.0 : std::midpoint(0.0, pull)) {
          const auto anchor = distance > 0.0 ? interpolate(edge, direction, pull / distance) : edge;
          auto candidate = at(anchor);
          if (candidate && radius_of(*candidate) <= max_radius) {
            if (upstream_hops > 1U) {
              guided = std::move(candidate);
              return true;
            }
            const auto candidate_rank = rank(*candidate);
            if (!guided || candidate_rank < rank(*guided)) {
              guided = std::move(candidate);
            }
            if (std::get<1>(candidate_rank) <= 0.0) {
              return true;
            }
          }
          if (pull == 0.0) {
            break;
          }
        }
        return false;
      };
      const auto target = upstream_hops == 1U ? source : entrance;
      if (probe_toward(target)
          || (_routing.hasPinAccessObstructions() && _input.source.default_port_cap_budget
              && (probe_toward({target.get_x(), facing.get_y()}) || probe_toward({facing.get_x(), target.get_y()})))
          || (upstream_hops == 1U && entrance != source && probe_toward(entrance)) || guided) {
        return guided;
      }
    }
    auto best = at(facing);
    if (upstream_hops == 1U && _profile.shared_entrance) {
      if (auto candidate = at(entrance); candidate && (!best || rank(*candidate) < rank(*best))) {
        best = std::move(candidate);
      }
    }
    if (!best || best->pin_access_detours != 0U) {
      for (const auto& anchor : MakeDriverAnchors(loads, _routing)) {
        if (auto candidate = at(anchor.point); candidate && (!best || rank(*candidate) < rank(*best))) {
          best = std::move(candidate);
        }
      }
    }
    if (!best) {
      ++work.no_pose;
      return std::nullopt;
    }
    const auto begin = best->output;
    const double distance = ManhattanDbu(begin, entrance);
    if (!_profile.mixed_depth && distance >= _input.minimum_route_pitch_dbu) {
      const auto owner_cap = LoadConstrainedCap(best->master->hard_cap_pf, best->master->driver.output_limits.cap_forced, loads);
      const double per_leg = _routing.fullTrackExtensionCapPf(distance);
      const double predicted = per_leg > 0.0 ? std::clamp((owner_cap - best->route.fullTrackLoadPf()) / per_leg, 0.0, 1.0) : 1.0;
      auto best_rank = rank(*best);
      const auto pull = [&](const auto& anchor_at) {
        double low = 0.0;
        double high = 1.0;
        double trial = high;
        // Routing and row legalization are discrete. Keep the certified pose
        // at each successful probe and contract the remaining search interval.
        for (unsigned probe = 0U; (high - low) * distance >= std::max(1.0, _input.minimum_route_pitch_dbu) && work.pose_remaining > 0U; ++probe) {
          auto candidate = at(anchor_at(trial));
          if (candidate) {
            const auto candidate_rank = rank(*candidate);
            if (candidate_rank < best_rank) {
              best = std::move(candidate);
              best_rank = candidate_rank;
            }
            low = trial;
          } else {
            high = trial;
          }
          trial = probe == 0U && predicted > 0.0 && predicted < high ? predicted : std::midpoint(low, high);
        }
      };
      pull([&](double fraction) { return interpolate(begin, entrance, fraction); });
      if (radius_of(*best) > max_radius) {
        const ClockLoad anchor_load{.access_geom = {.point = begin}};
        const auto path = _routing.repeaterPath(entrance, anchor_load);
        const auto distances = RoutePathDistances(path);
        if (path.size() > 2U && distances.back() > 0.0) {
          pull([&](double fraction) { return RoutePathPoint(path, distances, (1.0 - fraction) * distances.back()); });
        }
      }
      if (upstream_hops == 1U) {
        // The same radial distance can offer very different sharing with
        // the already planned entries. Price both rectilinear approaches.
        for (const Point<int> bend : {Point<int>{begin.get_x(), entrance.get_y()}, Point<int>{entrance.get_x(), begin.get_y()}}) {
          const double first = ManhattanDbu(begin, bend) / distance;
          if (first > 0.0 && first < 1.0) {
            pull([&](double fraction) {
              return fraction <= first ? interpolate(begin, bend, fraction / first) : interpolate(bend, entrance, (fraction - first) / (1.0 - first));
            });
          }
        }
      }
    }
    if (radius_of(*best) > max_radius) {
      ++work.unreachable;
      return std::nullopt;
    }
    return best;
  }

  auto append(const LoadGroup& children, DriverChoice driver) -> std::size_t
  {
    PlacedCluster cluster;
    cluster.members.resize(children.size());
    std::iota(cluster.members.begin(), cluster.members.end(), 0U);
    cluster.driver = std::move(driver);
    return AppendCluster(_nodes, cluster, children);
  }

  auto entranceGuide(const LoadGroup& ids, double radial_budget) const -> Point<int>
  {
    const auto& source = _input.source.point;
    const auto [left, right] = std::ranges::minmax(ids, {}, [&](auto id) { return point(id).get_x(); });
    const auto [bottom, top] = std::ranges::minmax(ids, {}, [&](auto id) { return point(id).get_y(); });
    const Point<int> center{std::midpoint(point(left).get_x(), point(right).get_x()), std::midpoint(point(bottom).get_y(), point(top).get_y())};
    const auto radius = ManhattanDbu(source, center);
    return radius > 0.0 ? interpolate(source, center, std::min(1.0, radial_budget / radius)) : source;
  }

  auto grow(const LoadGroup& ids, std::size_t depth, std::size_t upstream_hops, Polarity polarity, const Point<int>& entrance, SearchWork& work,
            std::size_t siblings = 0U) -> std::optional<std::size_t>
  {
    if (work.remaining == 0U || work.pose_remaining == 0U) {
      ++work.exhausted;
      return std::nullopt;
    }
    --work.remaining;
    const auto height = std::ranges::max(ids | std::views::transform([&](auto id) { return generatedHeight(_nodes[id]); }));
    if (height > depth) {
      return std::nullopt;
    }
    const auto stages = depth - height;
    const double max_radius = bound(upstream_hops);
    const auto near_source = [&](auto id) { return radius(id) <= 2.0 * _reach.stage_dbu; };
    const bool preserve_far_level = _profile.mixed_depth && !_profile.repair_source;
    if (ids.size() == 1U && radius(ids.front()) <= max_radius && _nodes[ids.front()].load.polarity == polarity) {
      const double leg = ManhattanDbu(entrance, point(ids.front()));
      const double reach = upstream_hops == 1U ? _reach.source_dbu : _reach.stage_dbu;
      // A singleton shares the parent output with its siblings. Spending
      // their pin capacitance on this leg strands an otherwise legal fork.
      const double pins = _nodes[ids.front()].load.pin_cap_pf + siblings * _reach.min_input_cap_pf;
      const double limit = upstream_hops == 1U ? _reach.source_cap_pf : _reach.stage_cap_pf;
      const bool fits = leg <= reach && pins + leg * _reach.wire_pf_per_dbu <= limit;
      if (stages == 0U || (fits && (!preserve_far_level || near_source(ids.front())))) {
        return ids.front();
      }
    }
    if (stages == 0U || ids.size() > capacity(_reach.fanout, stages, ids.size())) {
      return std::nullopt;
    }
    // Far leaves need the remaining stage even when a direct candidate is
    // legal in isolation. A direct far leg can strand the upstream branch.
    if (ids.size() <= _input.max_fanout && (!preserve_far_level || stages == 1U || std::ranges::all_of(ids, near_source))) {
      if (auto driver = place(ids, polarity, upstream_hops, entrance, work)) {
        return append(ids, std::move(*driver));
      }
    }
    if (stages == 1U) {
      return std::nullopt;
    }
    const auto before = _nodes.size();
    const auto preferred = capacity(_profile.desired_fanout, stages - 1U, ids.size());
    const auto minimum = 1U + (ids.size() - 1U) / preferred;
    const auto maximum = std::min<std::size_t>(_reach.fanout, ids.size());
    // A common provisional entry lets sibling inputs converge on a shared route.
    const auto guide = upstream_hops == 1U && _profile.shared_entrance ? entrance : entranceGuide(ids, max_radius);
    for (std::size_t count = std::min(minimum, maximum); count <= maximum && work.remaining > 0U && work.pose_remaining > 0U; ++count) {
      // Mixing phases below a branch is possible only through a driver.
      // Try the inherited phase first and invert when it is the only way
      // to close the stage.
      for (const auto phase : {polarity, polarity == Polarity::kInverted ? Polarity::kNonInverted : Polarity::kInverted}) {
        if (std::ranges::none_of(_timing.masters(),
                                 [&](const auto& master) { return master.driver.liberty.timing_arc.negative_unate == (phase != polarity); })) {
          continue;
        }
        const auto order = !_profile.mixed_depth && _profile.order == PartitionOrder::kRadius ? PartitionOrder::kSector : PartitionOrder::kMedian;
        // At the penultimate branch, use spare child slots to drive nearby
        // leaves directly. Far leaves still get the remaining trunk stage.
        LoadGroup direct;
        LoadGroup split = ids;
        if (_profile.mixed_depth && stages == 2U && count < _reach.fanout) {
          const auto near = [&](auto id) {
            const auto& load = _nodes[id].load;
            const auto distance = ManhattanDbu(guide, point(id));
            const auto load_floor = load.pin_cap_pf + count * _reach.min_input_cap_pf + distance * _reach.wire_pf_per_dbu;
            return generatedHeight(_nodes[id]) == 1U && load.polarity == phase && near_source(id) && load_floor <= _reach.stage_cap_pf;
          };
          std::ranges::stable_partition(split, near);
          const auto near_end = std::ranges::find_if_not(split, near);
          std::stable_sort(split.begin(), near_end, [&](auto a, auto b) { return ManhattanDbu(guide, point(a)) < ManhattanDbu(guide, point(b)); });
          const auto slots = std::min(_reach.fanout - count, ids.size() - count);
          // A feasible direct leg on its own can exceed the common
          // capacitance budget together with the other bypassed inputs.
          // Include the mandatory branch pins and the growing receiver box.
          auto low = guide;
          auto high = guide;
          double pin_sum = count * _reach.min_input_cap_pf;
          for (auto it = split.begin(); it != near_end && direct.size() < slots; ++it) {
            const auto& pin = point(*it);
            low = {std::min(low.get_x(), pin.get_x()), std::min(low.get_y(), pin.get_y())};
            high = {std::max(high.get_x(), pin.get_x()), std::max(high.get_y(), pin.get_y())};
            pin_sum += _nodes[*it].load.pin_cap_pf;
            if (pin_sum + ManhattanDbu(low, high) * _reach.wire_pf_per_dbu > _reach.stage_cap_pf) {
              break;
            }
            direct.push_back(*it);
          }
          split.erase(split.begin(), split.begin() + static_cast<std::ptrdiff_t>(direct.size()));
        }
        for (const bool mixed : {true, false}) {
          if (mixed && direct.empty()) {
            continue;
          }
          auto groups = partition(mixed ? split : ids, count, order);
          if (_reach.wire_pf_per_dbu > 0.0 && std::isfinite(_reach.stage_dbu)) {
            double max_min_x = -std::numeric_limits<double>::infinity();
            double min_max_x = std::numeric_limits<double>::infinity();
            double max_min_y = -std::numeric_limits<double>::infinity();
            double min_max_y = std::numeric_limits<double>::infinity();
            double max_min_r = 0.0;
            double pin_cap_lb = 0.0;
            bool feasible = true;
            if (mixed) {
              for (const auto id : direct) {
                const auto& pin = point(id);
                max_min_x = std::max(max_min_x, static_cast<double>(pin.get_x()));
                min_max_x = std::min(min_max_x, static_cast<double>(pin.get_x()));
                max_min_y = std::max(max_min_y, static_cast<double>(pin.get_y()));
                min_max_y = std::min(min_max_y, static_cast<double>(pin.get_y()));
                max_min_r = std::max(max_min_r, radius(id));
                pin_cap_lb += _nodes[id].load.pin_cap_pf;
              }
            }
            for (const auto& group : groups) {
              double lo_x = -std::numeric_limits<double>::infinity();
              double hi_x = std::numeric_limits<double>::infinity();
              double lo_y = -std::numeric_limits<double>::infinity();
              double hi_y = std::numeric_limits<double>::infinity();
              double lo_r = 0.0;
              double group_min_pin = std::numeric_limits<double>::infinity();
              for (const auto id : group) {
                const auto id_height = generatedHeight(_nodes[id]);
                if (id_height + 1U > depth) {
                  feasible = false;
                  break;
                }
                const double reach_id = static_cast<double>(depth - 1U - id_height) * _reach.stage_dbu + _reach.pin_span_dbu;
                const auto& pin = point(id);
                lo_x = std::max(lo_x, static_cast<double>(pin.get_x()) - reach_id);
                hi_x = std::min(hi_x, static_cast<double>(pin.get_x()) + reach_id);
                lo_y = std::max(lo_y, static_cast<double>(pin.get_y()) - reach_id);
                hi_y = std::min(hi_y, static_cast<double>(pin.get_y()) + reach_id);
                lo_r = std::max(lo_r, radius(id) - reach_id);
                group_min_pin = std::min(group_min_pin, _nodes[id].load.pin_cap_pf);
              }
              if (!feasible || lo_x > hi_x || lo_y > hi_y) {
                feasible = false;
                break;
              }
              max_min_x = std::max(max_min_x, lo_x);
              min_max_x = std::min(min_max_x, hi_x);
              max_min_y = std::max(max_min_y, lo_y);
              min_max_y = std::min(min_max_y, hi_y);
              max_min_r = std::max(max_min_r, lo_r);
              pin_cap_lb += group.size() == 1U ? std::min(_reach.min_input_cap_pf, group_min_pin) : _reach.min_input_cap_pf;
            }
            if (!feasible) {
              ++work.unreachable;
              continue;
            }
            const double span_lb = std::max(0.0, max_min_x - min_max_x) + std::max(0.0, max_min_y - min_max_y);
            const double min_wire = std::max(span_lb, max_min_r - (max_radius + _reach.pin_span_dbu));
            const double cap_floor = pin_cap_lb + min_wire * _reach.wire_pf_per_dbu;
            if (cap_floor > _reach.stage_cap_pf) {
              ++work.cap_pruned;
              if (upstream_hops == 1U) {
                work.closest_over_cap_l1_bound = std::min(work.closest_over_cap_l1_bound, cap_floor);
              }
              continue;
            }
          }
          if (_profile.mixed_depth) {
            const auto farthest = [&](const LoadGroup& group) { return radius(std::ranges::max(group, {}, [&](auto id) { return radius(id); })); };
            std::ranges::stable_sort(groups, std::greater{}, farthest);
          }
          LoadGroup children = mixed ? direct : LoadGroup{};
          bool complete = true;
          for (const auto& group : groups) {
            auto child = grow(group, depth - 1U, upstream_hops + 1U, phase, guide, work, groups.size() - 1U + (mixed ? direct.size() : 0U));
            if (!child) {
              complete = false;
              break;
            }
            children.push_back(*child);
          }
          if (complete) {
            if (auto driver = place(children, polarity, upstream_hops, entrance, work)) {
              return append(children, std::move(*driver));
            }
          }
          _nodes.resize(before);
        }
      }
    }
    return std::nullopt;
  }

  const ClusterSynthInput& _input;
  const StageTimingModel& _timing;
  const RouteEstimator& _routing;
  const DriverPlacement& _placement;
  std::span<const ClusterNode> _seed;
  Reach _reach;
  std::vector<ClusterNode> _nodes;
  std::vector<ClockLoad> _entries;
  Profile _profile{};
  std::size_t _endpoints = 0U;
};

}  // namespace

auto LoadedRadialAdvanceUm(const StageTimingModel& timing, const RouteEstimator& routing, double design_slew, double distance_um, std::size_t fanout,
                           double pin_cap_pf, double receiver_span_dbu) -> double
{
  const double wire_cap = routing.fullTrackExtensionCapPf(receiver_span_dbu);
  const ClockLoad branch{
      .kind = LoadKind::kBuiltBuffer, .pin_cap_pf = pin_cap_pf + wire_cap + routing.detailedTrunkReservePf(0.0, fanout), .slew_limit_ns = design_slew};
  const double dbu = routing.rc().dbu_per_um;
  const double full_track_rate = routing.fullTrackExtensionCapPf(dbu) + routing.detailedTrunkReservePf(dbu, 0U);
  const double hard_cap = std::ranges::max(timing.masters(), {}, &MasterTiming::hard_cap_pf).hard_cap_pf;
  const double routed_reach = full_track_rate > 0.0 ? std::max(0.0, hard_cap - branch.pin_cap_pf) / full_track_rate : distance_um;
  // Reserve promoted-track capacitance on the through run and access drops
  // before finding the remaining Liberty-legal wire reach.
  return RepeaterReachUm(timing, routing, design_slew, std::min(routed_reach, distance_um), branch);
}

auto PullRadialDeficitLeaves(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, const DriverPlacement& placement,
                             std::vector<ClusterNode>& nodes, LoadGroup& frontier, std::size_t depth, std::size_t source_entries)
    -> std::optional<RadialPullCoverage>
{
  if (frontier.empty() || source_entries == 0U || !input.source.default_port_cap_budget || !routing.hasPinAccessObstructions()) {
    return std::nullopt;
  }
  const auto height = std::ranges::max(frontier | std::views::transform([&](auto id) { return generatedHeight(nodes[id]); }));
  if (depth <= height) {
    return std::nullopt;
  }
  auto moved
      = pullOuterLeaves(input, timing, placement, routing, nodes, frontier, estimateReach(input, timing, routing), depth, depth - height == 1U, source_entries);
  if (moved.moved != 0U) {
    nodes = std::move(moved.nodes);
    frontier = std::move(moved.frontier);
  }
  if (!(moved.stage_reach_um > 0.0)) {
    return std::nullopt;
  }
  return RadialPullCoverage{depth, moved.source_reach_um, moved.stage_reach_um, moved.moved};
}

auto TargetRadialDepth(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, std::span<const ClusterNode> nodes,
                       const LoadGroup& frontier) -> std::size_t
{
  if (frontier.empty()) {
    return 0U;
  }
  const auto reach = estimateReach(input, timing, routing);
  const auto root_fanout = EffectiveRootMaxFanout(input);
  if (root_fanout == 0U || (reach.fanout == 1U && frontier.size() > root_fanout)) {
    return std::numeric_limits<std::size_t>::max();
  }
  std::size_t levels = 0U;
  while (capacity(reach.fanout, levels, frontier.size()) < 1U + (frontier.size() - 1U) / root_fanout) {
    ++levels;
  }
  std::size_t min_height = std::numeric_limits<std::size_t>::max();
  std::size_t depth = 0U;
  for (const auto id : frontier) {
    const auto& node = nodes[id];
    const auto height = generatedHeight(node);
    min_height = std::min(min_height, height);
    const auto radius = ManhattanDbu(input.source.point, node.load.access_geom.point);
    const auto hop_count = reach.stage_dbu > 0.0 ? std::ceil(std::max(0.0, radius - reach.source_dbu) / reach.stage_dbu) : 0.0;
    depth = std::max(depth, height + static_cast<std::size_t>(hop_count));
  }
  return std::max(depth, levels + min_height);
}

auto PlanRadialTree(const ClusterSynthInput& input, const StageTimingModel& timing, const RouteEstimator& routing, const DriverPlacement& placement,
                    std::span<const ClusterNode> nodes, const LoadGroup& frontier, std::size_t max_depth, const ClusterSynthMetrics* incumbent,
                    std::size_t incumbent_entries, double exterior_limit_um) -> std::optional<RadialTree>
{
  if (frontier.empty() || EffectiveRootMaxFanout(input) == 0U) {
    return std::nullopt;
  }
  const auto height = std::ranges::max(frontier | std::views::transform([&](auto id) { return generatedHeight(nodes[id]); }));
  const auto reach = estimateReach(input, timing, routing);
  if (height > max_depth || EffectiveRootMaxFanout(input) < 1U + (frontier.size() - 1U) / capacity(reach.fanout, max_depth, frontier.size())) {
    return std::nullopt;
  }
  const auto initial_depth = TargetRadialDepth(input, timing, routing, nodes, frontier);
  const auto radius_of = [&](auto id) { return ManhattanDbu(input.source.point, nodes[id].load.access_geom.point); };
  const double radius = radius_of(std::ranges::max(frontier, {}, radius_of));
  const auto cached_placement = placement.withCertificationReuse();
  const bool routed_reach = height > 0U && routing.hasPinAccessObstructions() && input.source.default_port_cap_budget;
  const auto pull_leaves = [&](std::size_t depth) {
    return pullOuterLeaves(input, timing, cached_placement, routing, nodes, frontier, reach, depth, depth - height <= 1U, incumbent_entries);
  };
  const auto shared_pull = height > 0U && !routed_reach ? pull_leaves(max_depth) : PulledFrontier{};
  const auto target = shared_pull.moved != 0U ? TargetRadialDepth(input, timing, routing, shared_pull.nodes, shared_pull.frontier)
                      : routed_reach          ? std::min(initial_depth, max_depth)
                                              : initial_depth;
  if (target > max_depth) {
    CTSLOG.info(Loc::current(), "Clock radial topology reach: root=", input.root_net->get_name(), ", depth_lower_bound=", target,
                ", searched_depth=", max_depth, ", original_radius_um=", radius / routing.rc().dbu_per_um, ", moved_frontier_drivers=", shared_pull.moved);
    return std::nullopt;
  }
  // Only a whole-tree replacement with a retained clock boundary can
  // still align early arms. Local replacements and plain sink groups have
  // no such pass and must meet the existing window on their own.
  const bool pending_alignment = input.align_boundary_latency && !std::isfinite(exterior_limit_um) && std::ranges::any_of(input.loads, [](const auto& load) {
                                   return load.kind == LoadKind::kExistingClockBranch && load.downstream_depth != 0U;
                                 });
  const auto wins = [&](const ClusterSynthMetrics& candidate) {
    if (!incumbent) {
      return true;
    }
    const auto depth = candidate.max_generated_depth;
    const auto baseline_depth = incumbent->max_generated_depth;
    const double mean = candidate.weighted_arrival_sum_ns / candidate.terminal_count;
    const double baseline_mean = incumbent->weighted_arrival_sum_ns / incumbent->terminal_count;
    if (depth > baseline_depth || !(mean < baseline_mean)) {
      return false;
    }
    // Fixed downstream latency is common to both trees. It cannot pay for
    // extra area or dilute the benefit of removing a generated stage.
    // A larger tree must improve area times depth without borrowing any
    // timing margin from the subsequent balancing pass.
    if (candidate.buffer_area_um2 > incumbent->buffer_area_um2) {
      return depth < baseline_depth && candidate.arrival_max_ns <= incumbent->arrival_max_ns && candidate.skewNs() <= incumbent->skewNs()
             && candidate.buffer_area_um2 * depth <= incumbent->buffer_area_um2 * baseline_depth;
    }
    // A shallower tree has real room for balancing before reaching the
    // incumbent depth. Charge both the late-end regression and additional
    // skew against one shared budget. Never borrow a preserved gate stage.
    const auto path_saving = incumbent->max_path_depth - std::min(incumbent->max_path_depth, candidate.max_path_depth);
    const auto saved = std::min(baseline_depth - depth, path_saving);
    const double budget = pending_alignment ? saved * timing.stageDelay() : 0.0;
    const double latest_cost = std::max(0.0, candidate.arrival_max_ns - incumbent->arrival_max_ns);
    const double skew_cost = std::max(0.0, candidate.skewNs() - std::max(input.target_skew_ns, incumbent->skewNs()));
    return latest_cost + skew_cost <= budget;
  };
  // A local replacement has a fixed exterior wire budget and needs to
  // save one stage. Give it that entire depth allowance. The whole-tree
  // planner instead compares the minimum achievable depth to its incumbent.
  const auto first_depth = std::isfinite(exterior_limit_um) ? max_depth : target;
  for (std::size_t depth = first_depth; depth <= max_depth; ++depth) {
    // A branch that fits at the incumbent depth can still limit a shallower
    // trial. Price its deficit using the tiers available to this trial.
    const auto depth_pull = routed_reach ? pull_leaves(depth) : PulledFrontier{};
    const auto& pulled = routed_reach ? depth_pull : shared_pull;
    const auto seed = pulled.moved == 0U ? nodes : std::span<const ClusterNode>(pulled.nodes);
    const auto& pulled_frontier = pulled.moved == 0U ? frontier : pulled.frontier;
    const auto stages = depth - height;
    std::optional<RadialTree> best;
    std::size_t certified = 0U;
    double fastest_mean = std::numeric_limits<double>::infinity();
    std::optional<std::array<double, 3U>> fastest_cost;
    SearchWork work;
    const bool mixed = stages >= 2U;
    // An even tree needs this much fanout to span the frontier in the
    // available tiers. Use the same degree and physical price for every
    // partition order. The final certificate still uses the actual route.
    const auto entries = std::min<std::size_t>(EffectiveRootMaxFanout(input), pulled_frontier.size());
    const double per_entry = static_cast<double>(pulled_frontier.size()) / entries;
    const auto degree = std::clamp(static_cast<unsigned>(std::ceil(std::pow(per_entry, 1.0 / std::max<std::size_t>(1U, stages)))),
                                   std::min(2U, input.max_fanout), input.max_fanout);
    std::vector<Profile> profiles;
    for (const auto order : {PartitionOrder::kSector, PartitionOrder::kReachSector, PartitionOrder::kMedian, PartitionOrder::kRadius}) {
      if (mixed) {
        // Binary merges maximize the number of independent legs available
        // for connecting near receivers directly. Also try an even tree
        // when its larger branches need joint source closure.
        profiles.push_back({order, std::min(2U, degree), true, true, true, false});
        profiles.push_back({order, degree, true, true, true, true});
      } else {
        profiles.push_back({order, degree});
        if (pulled.moved != 0U) {
          profiles.push_back({order, degree, true});
        }
        profiles.push_back({order, degree, pulled.moved != 0U, true});
      }
    }
    for (const auto& profile : profiles) {
      const auto trial_seed = profile.pull_leaves ? seed : nodes;
      const auto& loads = profile.pull_leaves ? pulled_frontier : frontier;
      if ((!profile.pull_leaves && depth < initial_depth) || (!mixed && profile.pull_leaves && pulled.moved == 0U)
          || !canReachFrontier(input, trial_seed, loads, reach, depth)) {
        continue;
      }
      RadialPlanner planner(input, timing, routing, cached_placement, trial_seed, reach);
      const auto branches_max = std::min<std::size_t>(EffectiveRootMaxFanout(input), loads.size());
      const auto branch_capacity = capacity(reach.fanout, stages, loads.size());
      const auto branches_min = 1U + (loads.size() - 1U) / branch_capacity;
      if (branches_min > branches_max) {
        continue;
      }
      // Bound search by O(n log f) probes per partition order. One
      // bisection of the fanout range gives each receiver a chance to
      // move. Divide the budget between branch counts for mixed levels.
      const auto levels = std::bit_width(reach.fanout);
      work.remaining = loads.size() * (stages + 1U);
      work.pose_remaining = std::min(loads.size() * levels, std::max<std::size_t>(2048U, loads.size() * 2U));
      const auto branch_limit = std::min(branches_max, branches_min + std::bit_width(loads.size()));
      const auto preferred = capacity(profile.desired_fanout, stages, loads.size());
      const auto initial_branches = mixed ? std::clamp(1U + (loads.size() - 1U) / preferred, branches_min, branch_limit) : branches_min;
      for (std::size_t branches = initial_branches; branches <= branch_limit && work.remaining > 0U && work.pose_remaining > 0U; ++branches) {
        const auto reserved = mixed && branches != branch_limit ? work.pose_remaining / 2U : 0U;
        work.pose_remaining -= reserved;
        auto candidate = planner.plan(loads, branches, depth, profile, work);
        work.pose_remaining += reserved;
        if (!candidate) {
          if (loads.size() > 256U && work.exhausted > 0U && work.formed == 0U) {
            break;
          }
          continue;
        }
        ++certified;
        const auto& metrics = candidate->tree.metrics;
        const auto mean = metrics.weighted_arrival_sum_ns / metrics.terminal_count;
        if (mean < fastest_mean) {
          fastest_mean = mean;
          fastest_cost = {metrics.buffer_area_um2, metrics.arrival_max_ns, metrics.skewNs()};
        }
        if (std::isfinite(exterior_limit_um)) {
          std::vector<ClockLoad> loads;
          for (const auto root : candidate->tree.roots) {
            loads.push_back(candidate->nodes[root].load);
          }
          const auto point = input.source.point;
          const auto source_extension = ManhattanDbu(point, LoadBounds(loads).clamp(point));
          const auto exterior_um = (source_extension + TrunkExtensionDbu(candidate->nodes, candidate->tree.roots)) / routing.rc().dbu_per_um;
          if (exterior_um > exterior_limit_um) {
            continue;
          }
        }
        if (metrics.max_generated_depth <= depth && wins(metrics)
            && (!best || BetterClosure(candidate->tree, best->tree, input.target_skew_ns, true, timing.stageDelay()))) {
          best = std::move(candidate);
        }
      }
      if (loads.size() > 256U && work.formed == 0U && work.pose_queries >= std::max<std::size_t>(16384U, loads.size() * 4U)) {
        break;
      }
    }
    const double dbu = routing.rc().dbu_per_um;
    CTSLOG.info(Loc::current(), "Clock radial topology search: root=", input.root_net->get_name(), ", target_depth=", depth, ", frontier_height=", height,
                ", source_fanout=", EffectiveRootMaxFanout(input), ", moved_frontier_drivers=", pulled.moved, ", split_frontier_drivers=", pulled.split,
                ", original_radius_um=", radius / dbu, ", pulled_radius_um=", (pulled.moved == 0U ? radius : pulled.outer_radius_dbu) / dbu,
                ", pose_queries=", work.pose_queries, ", cap_pruned=", work.cap_pruned, ", partitions=", work.partitions, ", formed=", work.formed,
                ", partial=", work.partial, ", unreachable=", work.unreachable, ", no_pose=", work.no_pose, ", exhausted=", work.exhausted,
                ", minimum_source_full_track_pf=", work.minimum_source_load, ", minimum_heaviest_l1_full_track_pf=", work.minimum_heaviest_l1,
                ", minimum_upper_peak_full_track_pf=", work.minimum_upper_peak_load, ", closest_over_cap_l1_lower_bound_pf=", work.closest_over_cap_l1_bound,
                ", certified=", certified, ", fastest_mean_ns=", fastest_mean, ", competitive=", best.has_value());
    if (fastest_cost && incumbent && !best) {
      const auto& [area, latest, skew] = *fastest_cost;
      CTSLOG.info(Loc::current(), "Clock radial timing comparison: root=", input.root_net->get_name(), ", mean_ns=", fastest_mean, "/",
                  incumbent->weighted_arrival_sum_ns / incumbent->terminal_count, ", area_um2=", area, "/", incumbent->buffer_area_um2, ", latest_ns=", latest,
                  "/", incumbent->arrival_max_ns, ", skew_ns=", skew, "/", incumbent->skewNs());
    }
    if (best) {
      return best;
    }
  }
  return std::nullopt;
}

}  // namespace icts::clustering
