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
#include "MPPlacementUtil.hpp"

namespace ifp::mp {
namespace {
double manhattan(Point first, Point second)
{
  return std::abs(first.first - second.first) + std::abs(first.second - second.second);
}

std::vector<Point> normalize(std::vector<Point> points, double vertical_threshold)
{
  for (auto axis : {&Point::first, &Point::second}) {
    auto [lower, upper] = std::minmax_element(points.begin(), points.end(), [&](Point first, Point second) { return first.*axis < second.*axis; });
    double low = (*lower).*axis, span = (*upper).*axis - low;
    if (span > (axis == &Point::first ? 0.05 : vertical_threshold)) {
      for (auto& point : points) {
        point.*axis = (point.*axis - low) / span;
      }
    }
  }
  return points;
}

using Anchors = std::map<AnchorKey, BoundaryAnchor>;

void addAnchors(Anchors& anchors, const MacroConnectivity& connectivity, const std::string& name)
{
  auto found = connectivity.boundary_anchors.find(name);
  if (found == connectivity.boundary_anchors.end()) {
    return;
  }
  for (auto& anchor : found->second) {
    if (!anchor.name.empty()) {
      anchors.try_emplace(anchor.key(), anchor);
    }
  }
}

double groupTimingDepth(const Ids& ids, const Macros& macros, const MacroConnectivity* connectivity)
{
  double depth = 0;
  int count = 0;
  if (connectivity) {
    for (int idx : ids) {
      auto entry = connectivity->macro_timing_depth.find(macros[idx].name);
      if (entry != connectivity->macro_timing_depth.end()) {
        depth += std::max(entry->second.in_depth, entry->second.out_depth);
        ++count;
      }
    }
  }
  return depth / std::max(count, 1);
}
}  // namespace

Coupling effectiveShared(const MacroConnectivity* connectivity, bool include_dataflow)
{
  if (!connectivity) {
    return {};
  }
  Coupling weights = connectivity->bidirectional_shared.empty() ? connectivity->shared : connectivity->bidirectional_shared;
  if (include_dataflow) {
    for (auto& [names, weight] : connectivity->dataflow_shared) {
      weights[names] += 0.20 * weight;
    }
  }
  if (connectivity->macro_timing_depth.empty() && (!include_dataflow || connectivity->dataflow_shared.empty())) {
    return weights;
  }
  int maximum = 0;
  std::map<std::string, int> depths;
  for (auto& [name, record] : connectivity->macro_timing_depth) {
    depths[name] = std::max(record.in_depth, record.out_depth);
    maximum = std::max(maximum, depths[name]);
  }
  std::erase_if(weights, [](auto& entry) { return entry.second <= kEps; });
  for (auto& [names, weight] : weights) {
    if (maximum) {
      weight *= 1 + 0.125 * (depths[names.first] + depths[names.second]) / maximum;
    }
    weight = rounded(weight);
  }
  return weights;
}

double coupling(const Coupling& weights, const std::string& first, const std::string& second)
{
  auto found = weights.find(std::minmax(first, second));
  return found == weights.end() ? 0 : found->second;
}

PlacementPriors extractPlacementPriors(const Macros& macros, const Groups& groups, const Box& core, const std::vector<std::pair<int, double>>& anchors)
{
  auto [xl, yl, xh, yh] = core;
  double width = xh - xl, height = yh - yl;
  if (groups.empty() || macros.empty() || width <= kEps || height <= kEps) {
    return {};
  }
  double left = INFINITY, bottom = INFINITY, right = -INFINITY, top = -INFINITY;
  for (auto& item : macros) {
    left = std::min(left, item.cx());
    right = std::max(right, item.cx());
    bottom = std::min(bottom, item.cy());
    top = std::max(top, item.cy());
  }
  if (left < xl - width * 0.05 || right > xh + width * 0.05 || bottom < yl - height * 0.05 || top > yh + height * 0.05
      || (right - left < 1 && top - bottom < 1)) {
    return {};
  }
  PlacementPriors priors;
  for (auto& group : groups) {
    double sum_x = 0, sum_y = 0;
    for (int idx : group.indices) {
      sum_x += macros[idx].cx();
      sum_y += macros[idx].cy();
    }
    priors.raw.emplace_back(std::clamp((sum_x / group.indices.size() - xl) / width, 0., 1.), std::clamp((sum_y / group.indices.size() - yl) / height, 0., 1.));
  }
  bool flip = false;
  if (anchors.size() >= 2) {
    double delta = priors.raw[anchors.back().first].second - priors.raw[anchors.front().first].second;
    double direction = anchors.back().second - anchors.front().second;
    flip = std::abs(delta) > 0.05 && std::abs(direction) > 1 && delta * direction < 0;
  }
  if (flip) {
    for (auto& point : priors.raw) {
      point.second = 1 - point.second;
    }
  }
  priors.relative = normalize(priors.raw, 0.03);
  for (auto& group : groups) {
    double low = 1, high = 0;
    for (int idx : group.indices) {
      auto& item = macros[idx];
      double value = std::clamp((item.cy() - yl) / height, 0., 1.);
      if (flip) {
        value = 1 - value;
      }
      low = std::min(low, value);
      high = std::max(high, value);
      priors.macro_y[item.name] = value;
    }
    for (int idx : group.indices) {
      auto& value = priors.macro_y[macros[idx].name];
      value = high - low > 0.01 ? (value - low) / (high - low) : 0.5;
    }
  }
  return priors;
}

void optimizeIntraGroupSlots(Macros& macros, const Groups& groups, const DrcAwareOptions& opts, const PlacementPriors& priors)
{
  const auto* connectivity = opts.connectivity;
  if (!connectivity) {
    return;
  }
  auto shared = effectiveShared(connectivity, false);
  const auto indices = sequence(macros.size());
  std::map<std::string, int> lookup;
  std::vector<Anchors> anchors(macros.size());
  std::vector<Point> centers;
  for (int idx : indices) {
    lookup[macros[idx].name] = idx;
    centers.emplace_back(macros[idx].cx(), macros[idx].cy());
    addAnchors(anchors[idx], *connectivity, macros[idx].name);
  }
  std::vector<std::vector<std::pair<int, double>>> adjacency(macros.size());
  for (auto& [names, weight] : shared) {
    if (lookup.contains(names.first) && lookup.contains(names.second) && weight > 0) {
      int first = lookup[names.first], second = lookup[names.second];
      adjacency[first].emplace_back(second, weight);
      adjacency[second].emplace_back(first, weight);
    }
  }
  std::vector<Ids> buckets;
  std::vector<double> relative(macros.size(), 0.5);
  for (auto& group : groups) {
    std::map<std::tuple<double, double, std::string_view, PlacementOrientation, int, double, double>, size_t> types;
    std::vector<Ids> members;
    for (int idx : group.indices) {
      const auto& item = macros[idx];
      auto [entry, added] = types.emplace(std::tuple{sizeKey(item.w, opts), sizeKey(item.h, opts), item.pin_side, item.orient, item.pin_count,
                                                     rounded(item.over_h_tracks_per_um, 1000), rounded(item.over_v_tracks_per_um, 1000)},
                                          members.size());
      if (added) {
        members.emplace_back();
      }
      members[entry->second].push_back(idx);
    }
    for (auto& ids : members) {
      if (ids.size() < 2) {
        continue;
      }
      std::set<double> columns;
      std::map<double, Ids> rows;
      double low = INFINITY, high = -INFINITY;
      for (int idx : ids) {
        columns.insert(rounded(macros[idx].x, 10));
        rows[rounded(macros[idx].y, 10)].push_back(idx);
        low = std::min(low, macros[idx].cy());
        high = std::max(high, macros[idx].cy());
      }
      if (columns.size() > 1 && rows.size() > 1) {
        std::set<double> visited;
        for (int idx : ids) {
          double row = rounded(macros[idx].y, 10);
          if (visited.insert(row).second && rows[row].size() > 1) {
            buckets.push_back(rows[row]);
          }
        }
      } else {
        buckets.push_back(ids);
        if (high - low > kEps) {
          for (int idx : ids) {
            relative[idx] = (macros[idx].cy() - low) / (high - low);
          }
        }
      }
    }
  }
  if (buckets.empty()) {
    return;
  }
  Ids slots = indices;
  auto cost = [&](const Ids& ids, double alpha) {
    double total = 0;
    for (int idx : ids) {
      auto point = centers[slots[idx]];
      for (auto [other, weight] : adjacency[idx]) {
        if (other > idx || !std::binary_search(ids.begin(), ids.end(), other)) {
          total += weight * manhattan(point, centers[slots[other]]);
        }
      }
      for (auto& [name, anchor] : anchors[idx]) {
        total += 0.25 * anchor.weight * manhattan(point, anchor.xy_um);
      }
      auto found = priors.macro_y.find(macros[idx].name);
      if (found != priors.macro_y.end()) {
        total += alpha * std::abs(relative[slots[idx]] - found->second);
      }
    }
    return total;
  };
  double raw = cost(indices, 0);
  if (raw <= kEps) {
    return;
  }
  double alpha = 0.015 * raw / macros.size(), before = cost(indices, alpha);
  for (int pass = 0; pass < 4; ++pass) {
    bool changed = false;
    for (auto& ids : buckets) {
      std::sort(ids.begin(), ids.end());
      double best = cost(ids, alpha);
      if (ids.size() <= 6) {
        Ids perm = sequence(ids.size()), initial;
        for (int idx : ids) {
          initial.push_back(slots[idx]);
        }
        Ids chosen = initial;
        do {
          for (size_t pos = 0; pos < ids.size(); ++pos) {
            slots[ids[pos]] = initial[perm[pos]];
          }
          double value = cost(ids, alpha);
          if (value < best - kEps) {
            best = value;
            for (size_t pos = 0; pos < ids.size(); ++pos) {
              chosen[pos] = slots[ids[pos]];
            }
          }
        } while (std::next_permutation(perm.begin(), perm.end()));
        for (size_t pos = 0; pos < ids.size(); ++pos) {
          slots[ids[pos]] = chosen[pos];
        }
        changed |= chosen != initial;
      } else {
        for (int first : ids) {
          for (int second : ids) {
            if (first < second) {
              std::swap(slots[first], slots[second]);
              double value = cost(ids, alpha);
              if (value < best - kEps) {
                best = value;
                changed = true;
              } else {
                std::swap(slots[first], slots[second]);
              }
            }
          }
        }
      }
    }
    if (!changed) {
      break;
    }
  }
  if (cost(indices, alpha) >= before * 0.995 - kEps || cost(indices, 0) > raw * 1.001 + kEps) {
    return;
  }
  const auto original = macros;
  for (int idx : indices) {
    macros[idx].copySlot(original[slots[idx]]);
  }
}

void optimizeCornerGroupSlots(Macros& macros, const Groups& groups, Ids& assignment, const DrcAwareOptions& opts, const PlacementPriors& priors)
{
  auto shared = effectiveShared(opts.connectivity);
  if (shared.empty() || groups.size() < 2) {
    return;
  }
  auto indices = sequence(groups.size());
  std::map<std::string, int> owner;
  using Signature = std::vector<std::tuple<double, double, std::string_view, int, double, double>>;
  std::map<Signature, Ids> signatures;
  std::vector<Anchors> anchors(groups.size());
  std::vector<Point> centers, normalized;
  std::vector<Box> boxes;
  Box exits{-INFINITY, -INFINITY, INFINITY, INFINITY};
  std::vector<double> depths;
  auto [xl, yl, xh, yh] = opts.core_um;
  for (int idx : indices) {
    const auto& ids = groups[idx].indices;
    Signature signature;
    for (int mid : ids) {
      const auto& item = macros[mid];
      owner[item.name] = idx;
      signature.emplace_back(sizeKey(item.w, opts), sizeKey(item.h, opts), item.pin_side, item.pin_count, rounded(item.over_h_tracks_per_um, 1000),
                             rounded(item.over_v_tracks_per_um, 1000));
    }
    signatures[signature].push_back(idx);
    boxes.push_back(bounds(macros, ids));
    centers.push_back(center(macros, ids));
    normalized.emplace_back((centers.back().first - xl) / std::max(kEps, xh - xl), (centers.back().second - yl) / std::max(kEps, yh - yl));
    depths.push_back(groupTimingDepth(ids, macros, opts.connectivity));
    int corner = assignment[idx];
    exits[corner] = corner < 2 ? std::max(exits[corner], boxes.back()[3]) : std::min(exits[corner], boxes.back()[1]);
  }
  std::map<std::pair<int, int>, double> weights;
  for (auto& [names, weight] : shared) {
    if (owner.contains(names.first) && owner.contains(names.second) && owner[names.first] != owner[names.second] && weight > 0) {
      weights[std::minmax(owner[names.first], owner[names.second])] += weight;
    }
  }
  if (weights.empty()) {
    return;
  }
  for (auto& [name, idx] : owner) {
    addAnchors(anchors[idx], *opts.connectivity, name);
  }
  auto relative = normalize(normalized, 0.05);
  double max_depth = *std::max_element(depths.begin(), depths.end());
  std::vector<double> blocked(groups.size());
  std::array<bool, 4> multi{};
  for (int idx : indices) {
    for (int other : indices) {
      if (idx != other && assignment[idx] == assignment[other]) {
        auto first = boxes[idx], second = boxes[other];
        int corner = assignment[idx];
        if (std::min(first[3], second[3]) > std::max(first[1], second[1]) + kEps
            && (corner % 2 ? second[2] <= first[0] + kEps : second[0] >= first[2] - kEps)) {
          blocked[idx] += second[2] - second[0];
          multi[corner] = true;
        }
      }
    }
  }
  using Score = std::array<double, 3>;
  std::vector<std::vector<double>> distances(groups.size(), std::vector<double>(groups.size()));
  std::vector<std::vector<Score>> costs(groups.size(), std::vector<Score>(groups.size()));
  for (int idx : indices) {
    for (int slot : indices) {
      int first = assignment[idx], second = assignment[slot];
      auto& length = distances[idx][slot];
      length = manhattan(centers[idx], centers[slot]);
      if (first != second && first / 2 == second / 2 && (multi[first] || multi[second])) {
        length += std::abs(exits[first] - centers[idx].second) + std::abs(exits[second] - centers[slot].second) + blocked[idx] + blocked[slot];
      }
      auto distance = [&](Point point) { return std::hypot(centers[slot].first - point.first, centers[slot].second - point.second); };
      auto& cost = costs[idx][slot];
      cost[0] = priors ? manhattan(relative[slot], priors.relative[idx]) : distance(groups[idx].center);
      for (auto& [name, anchor] : anchors[idx]) {
        cost[1] += anchor.weight * distance(anchor.xy_um);
      }
      cost[2] = max_depth ? depths[idx] / max_depth * std::abs(normalized[slot].second - 0.5) : 0;
    }
  }
  Ids slots = indices;
  auto raw = [&]() {
    double length = 0;
    for (auto& [pair, weight] : weights) {
      length += weight * distances[slots[pair.first]][slots[pair.second]];
    }
    return length;
  };
  const double alpha = priors ? 0.06 * raw() / groups.size() : 0;
  auto evaluate = [&]() {
    Score sums{};
    for (int idx : indices) {
      for (int axis : {0, 1, 2}) {
        sums[axis] += costs[idx][slots[idx]][axis];
      }
    }
    return Score{raw() + alpha * sums[0], sums[1], sums[0] + 0.5 * sums[2]};
  };
  const double before = evaluate()[0];
  std::vector<Ids> buckets;
  for (auto& [signature, ids] : signatures) {
    if (ids.size() > 1) {
      buckets.push_back(ids);
    }
  }
  sortBy(buckets, [](const Ids& ids) { return -int(ids.size()); });
  for (auto& ids : buckets) {
    if (ids.size() <= 8) {
      Ids perm = ids;
      std::vector<std::pair<Score, Ids>> candidates;
      double best = INFINITY;
      do {
        for (size_t pos = 0; pos < ids.size(); ++pos) {
          slots[ids[pos]] = perm[pos];
        }
        auto score = evaluate();
        best = std::min(best, score[0]);
        if (score[0] <= best * 1.005 + kEps) {
          candidates.emplace_back(score, perm);
        }
      } while (std::next_permutation(perm.begin(), perm.end()));
      std::erase_if(candidates, [&](auto& candidate) { return candidate.first[0] > best * 1.005 + kEps; });
      auto& chosen = minimumBy(candidates, [](auto& entry) {
                       auto score = entry.first;
                       return Score{rounded(score[1], 10), rounded(score[0], 10), rounded(score[2], 10)};
                     }).second;
      for (size_t pos = 0; pos < ids.size(); ++pos) {
        slots[ids[pos]] = chosen[pos];
      }
    } else {
      std::set<Ids> seen;
      while (seen.insert(slots).second) {
        auto base = evaluate();
        std::optional<std::tuple<Score, int, int>> best;
        for (int first : ids) {
          for (int second : ids) {
            if (first < second) {
              std::swap(slots[first], slots[second]);
              auto score = evaluate();
              if (score[0] < base[0] - kEps || (std::abs(score[0] - base[0]) <= base[0] * 0.005 && score[1] < base[1] - kEps)) {
                auto swap = std::tuple{score, first, second};
                if (!best || swap < *best) {
                  best = swap;
                }
              }
              std::swap(slots[first], slots[second]);
            }
          }
        }
        if (!best) {
          break;
        }
        std::swap(slots[std::get<1>(*best)], slots[std::get<2>(*best)]);
      }
    }
  }
  if (evaluate()[0] >= before * 0.995 - kEps) {
    return;
  }
  const auto original = macros;
  const auto corners = assignment;
  for (int idx : indices) {
    assignment[idx] = corners[slots[idx]];
    for (int pos : sequence(groups[idx].indices.size())) {
      macros[groups[idx].indices[pos]].copySlot(original[groups[slots[idx]].indices[pos]]);
    }
  }
}
}  // namespace ifp::mp
