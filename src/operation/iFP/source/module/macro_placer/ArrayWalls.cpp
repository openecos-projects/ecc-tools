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
std::vector<BoundaryAnchor> uniqueAnchors(const Ids& ids, const Macros& macros, const MacroConnectivity* connectivity)
{
  std::vector<BoundaryAnchor> result;
  if (!connectivity) {
    return result;
  }
  std::set<AnchorKey> seen;
  for (int idx : ids) {
    auto found = connectivity->boundary_anchors.find(macros[idx].name);
    if (found == connectivity->boundary_anchors.end()) {
      continue;
    }
    for (auto& anchor : found->second) {
      if (!anchor.name.empty() && seen.insert(anchor.key()).second) {
        result.push_back(anchor);
      }
    }
  }
  return result;
}

Ids clusterByAncestor(const Groups& groups, const std::map<int, double>& widths)
{
  std::map<std::pair<std::string, double>, Ids> clusters;
  std::vector<std::pair<std::string, double>> order;
  for (auto [idx, extent] : widths) {
    auto ancestor = groups[idx].module;
    for (int level = 0; level < 2; ++level) {
      auto pos = ancestor.rfind('.');
      ancestor = pos == std::string::npos ? "" : ancestor.substr(0, pos);
    }
    if (ancestor.empty()) {
      continue;
    }
    auto key = std::pair{ancestor, extent};
    if (!clusters.contains(key)) {
      order.push_back(key);
    }
    clusters[key].push_back(idx);
  }
  Ids chosen;
  std::pair<size_t, double> best{};
  for (auto& key : order) {
    double area = 0;
    for (int idx : clusters[key]) {
      area += groups[idx].area;
    }
    auto score = std::pair{clusters[key].size(), area};
    if (score > best) {
      best = score;
      chosen = clusters[key];
    }
  }
  return chosen;
}
}  // namespace

Point ArrayPerimeter::preference(const Ids& ids, bool horizontal) const
{
  double low = horizontal ? xl : yl, high = horizontal ? xh : yh, mid = horizontal ? (yl + yh) / 2 : (xl + xh) / 2;
  double first = 0, second = 0;
  for (auto& anchor : uniqueAnchors(ids, original, opts.connectivity)) {
    auto [coord, cross] = anchor.xy_um;
    if (!horizontal) {
      std::swap(coord, cross);
    }
    first += anchor.weight * std::hypot(low - coord, mid - cross);
    second += anchor.weight * std::hypot(high - coord, mid - cross);
  }
  if (std::abs(first - second) > 1e-3) {
    return {first, second};
  }
  auto point = center(original, ids);
  double coord = horizontal ? point.first : point.second;
  return {std::abs(coord - low), std::abs(coord - high)};
}

std::array<double, 3> ArrayPerimeter::gravity(const Ids& ids) const
{
  double sum_x = 0, sum_y = 0, total = 0;
  auto pull = [&](double horizontal, double vertical, double strength) {
    sum_x += horizontal * strength;
    sum_y += vertical * strength;
    total += strength;
  };
  for (int idx : ids) {
    for (int other : placed) {
      if (std::find(ids.begin(), ids.end(), other) == ids.end()) {
        auto& target = items[other];
        double strength = coupling(shared, items[idx].name, target.name);
        if (strength > 0) {
          pull(target.cx(), target.cy(), strength);
        }
      }
    }
  }
  for (auto& anchor : uniqueAnchors(ids, items, opts.connectivity)) {
    pull(anchor.xy_um.first, anchor.xy_um.second, anchor.weight);
  }
  if (total <= kEps) {
    return {};
  }
  return {sum_x / total, sum_y / total, total};
}

Blocks ArrayPerimeter::buildBlocks(int group, const Ids& ids, int parent, bool inward) const
{
  std::map<Point, Ids> buckets;
  std::vector<Point> sizes;
  for (int idx : ids) {
    Point key{sizeKey(items[idx].w, opts), sizeKey(items[idx].h, opts)};
    if (!buckets.contains(key)) {
      sizes.push_back(key);
    }
    buckets[key].push_back(idx);
  }
  sortBy(sizes, [](Point size) { return -size.first * size.second; });
  using Pairs = std::vector<std::pair<int, int>>;
  Pairs pairs;
  Ids singles;
  for (auto size : sizes) {
    auto pool = buckets[size];
    std::sort(pool.begin(), pool.end());
    if (pool.size() > 8) {
      while (pool.size() >= 2) {
        int first = pool.front();
        pool.erase(pool.begin());
        int partner = minimumBy(pool, [&](int second) { return -coupling(shared, items[first].name, items[second].name); });
        pairs.emplace_back(first, partner);
        std::erase(pool, partner);
      }
      if (!pool.empty()) {
        singles.push_back(pool.front());
      }
      continue;
    }
    std::optional<std::tuple<size_t, double, Ids>> best;
    Ids leftover;
    Pairs chosen, current;
    auto search = [&](auto&& self, Ids remaining, double total) -> void {
      if (remaining.size() < 2) {
        Ids tie;
        for (auto [first, second] : current) {
          tie.push_back(-first - second);
        }
        auto score = std::tuple{current.size(), rounded(total, 1000), tie};
        if (!best || score > *best) {
          best = score;
          chosen = current;
          leftover = remaining;
        }
        return;
      }
      int first = remaining.front();
      remaining.erase(remaining.begin());
      for (int partner : remaining) {
        auto rest = remaining;
        std::erase(rest, partner);
        current.emplace_back(first, partner);
        self(self, rest, total + coupling(shared, items[first].name, items[partner].name));
        current.pop_back();
      }
      if (remaining.size() % 2 == 0) {
        self(self, remaining, total);
      }
    };
    search(search, pool, 0.);
    pairs.insert(pairs.end(), chosen.begin(), chosen.end());
    singles.insert(singles.end(), leftover.begin(), leftover.end());
    if (pool.size() % 2 && leftover.empty()) {
      for (int idx : pool) {
        if (std::none_of(chosen.begin(), chosen.end(), [&](auto pair) { return pair.first == idx || pair.second == idx; })) {
          singles.push_back(idx);
        }
      }
    }
  }
  sortBy(pairs, [](auto pair) { return std::pair{-std::min(pair.first, pair.second), -std::max(pair.first, pair.second)}; });
  Blocks blocks;
  auto order = [&](int idx) { return std::tuple{rounded(items[idx].y), rounded(items[idx].x), idx}; };
  for (auto [first, second] : pairs) {
    if (order(first) > order(second)) {
      std::swap(first, second);
    }
    Block block{group, first, second, {}, parent == 0 ? !inward : inward};
    if (parent >= 0) {
      std::erase_if(singles, [&](int idx) {
        if (items[idx].w >= items[first].w - 1e-3) {
          return false;
        }
        block.attached.push_back(idx);
        return true;
      });
    }
    blocks.push_back(block);
  }
  for (int idx : singles) {
    blocks.push_back({group, idx, -1, {}});
  }
  return blocks;
}

void ArrayPerimeter::trimWalls(double max_wall_w)
{
  if (max_wall_w <= 0) {
    return;
  }
  for (int side : {0, 1}) {
    auto& wall = walls[side];
    const double low = wall.low + (wall.open_bottom ? 0 : spacing);
    const double high = wall.high - (wall.open_top ? 0 : spacing);
    const auto [a, b] = largestFreeSpan(keepouts, 1, low, high, side ? xh - max_wall_w : xl, side ? xh : xl + max_wall_w);
    // Keepouts supply the spacing at trimmed bay ends.
    if (a > low + kEps) {
      wall.low = a;
      wall.open_bottom = true;
    }
    if (b < high - kEps) {
      wall.high = b;
      wall.open_top = true;
    }
  }
}

bool ArrayPerimeter::placeBlocks(const Blocks& blocks, int side)
{
  if (blocks.empty()) {
    return true;
  }
  auto wall = walls[side];
  int count = blocks.size();
  double remaining = 0;
  for (auto& block : blocks) {
    remaining += blockHeight(block);
  }
  double inner = wall.available(spacing);
  if (inner < remaining + (count - 1) * spacing - kEps) {
    return false;
  }
  double low = wall.low + (wall.open_bottom ? 0 : spacing), high = wall.high - (wall.open_top ? 0 : spacing);
  const int ends = 2 - wall.open_top - wall.open_bottom;
  double slack = inner - remaining + ends * spacing;
  double gap = slack / std::max(1., count - 1 + 1.4 * ends), end_gap = gap * 1.4;
  if (gap < spacing - kEps) {
    gap = end_gap = slack / std::max(1, count - 1 + ends);
  }
  double cursor = wall.open_bottom ? low : wall.low + end_gap;
  if (!ends && count == 1) {
    cursor += (inner - remaining) / 2;
  }
  const double row = opts.row_height_um;
  auto place = [&](int idx, double coord, std::optional<bool> face_down = {}) {
    auto& item = items[idx];
    item.x = side ? xh - item.w : xl;
    item.y = coord;
    item.orient = orientMacroInward(item, opts.core_um, face_down, side == 1);
  };
  for (int pos = 0; pos < count; ++pos) {
    auto& block = blocks[pos];
    double extent = blockHeight(block);
    double upper = high - remaining - (count - 1 - pos) * spacing;
    if (low > upper + kEps) {
      return false;
    }
    int bottom = block.bottom, top = block.top;
    if (top >= 0) {
      double bias = 0;
      if (pos + 1 < count && blocks[pos + 1].group == block.group) {
        bias += 0.5 * row;
      }
      if (pos && blocks[pos - 1].group == block.group) {
        bias -= 0.5 * row;
      }
      const double coord = snapRowNear(cursor + bias, yl, low, upper, row);
      const double next = coord + items[bottom].h + spacing;
      const double aligned = snapRowUp(next, yl, row);
      const double limit = high - (remaining - extent) - (count - 1 - pos) * spacing;
      place(bottom, coord, true);
      place(top, aligned + items[top].h <= limit + kEps ? aligned : next, false);
      const auto& anchor = items[block.attach_top ? top : bottom];
      double offset = side ? anchor.x : anchor.x + anchor.w;
      for (int idx : block.attached) {
        auto& item = items[idx];
        item.x = side ? offset - spacing - item.w : offset + spacing;
        item.y = anchor.y;
        item.orient = orientMacroInward(item, opts.core_um, !block.attach_top, side == 1);
        offset = side ? item.x : item.x + item.w;
      }
      low = items[top].y + items[top].h + spacing;
    } else {
      place(bottom, snapRowNear(cursor, yl, low, upper, row));
      low = items[bottom].y + extent + spacing;
    }
    remaining -= extent;
    cursor += extent + gap;
  }
  return true;
}

bool ArrayPerimeter::placeWallArray(int group, int side)
{
  auto& wall = walls[side];
  auto& ids = banks[group];
  const auto& bank = items[ids.front()];
  const int count = ids.size();
  const double low = wall.low + (wall.open_bottom ? 0 : spacing);
  const double high = wall.high - (wall.open_top ? 0 : spacing);
  int columns = 1, rows = 0;
  for (; columns <= count; ++columns) {
    if (columns * bank.w + (columns - 1) * spacing > 0.48 * width + kEps) {
      return false;
    }
    rows = (count + columns - 1) / columns;
    if (rows * bank.h + (rows - 1) * spacing <= high - low + kEps) {
      break;
    }
  }
  if (columns > count) {
    return false;
  }
  auto ordered = orderArrayIntoRows(group, columns, false);
  const double row_h = opts.row_height_um;
  double pitch = std::ceil((bank.h + spacing - 1e-9) / row_h) * row_h;
  if (bank.h + (rows - 1) * pitch > high - low + kEps) {
    pitch = bank.h + spacing;
  }
  const double total_h = bank.h + (rows - 1) * pitch;
  const double start = (low + high - total_h) / 2;
  const double y0 = snapRowNear(start, yl, low, high - total_h, row_h);
  std::vector<double> xs{side ? xh - bank.w : xl};
  while (int(xs.size()) < columns) {
    xs.push_back(side ? xs.back() - spacing - bank.w : xs.back() + bank.w + spacing);
  }
  if (side) {
    std::reverse(xs.begin(), xs.end());
  }
  for (int row = 0; row < rows; ++row) {
    int col = 0;
    for (int idx : ordered[row]) {
      auto& item = items[idx];
      item.x = xs[col++];
      item.y = y0 + row * pitch;
      item.orient = orientMacroInward(item, opts.core_um, {}, side == 1);
    }
  }
  auto box = bounds(items, ids);
  if (box[1] - wall.low >= wall.high - box[3]) {
    wall.high = box[1];
    wall.open_top = false;
  } else {
    wall.low = box[3];
    wall.open_bottom = false;
  }
  placed.insert(placed.end(), ids.begin(), ids.end());
  return true;
}

bool ArrayPerimeter::distribute(const Sides& edges)
{
  double mid_x = (xl + xh) / 2, mid_y = (yl + yh) / 2, tolerance = width * 0.05;
  std::array<double, 2> available{walls[0].available(spacing), walls[1].available(spacing)};
  Sides assigned;
  Ids neutral;
  if (available[0] > 0 && available[1] > 0) {
    for (int idx : others) {
      auto [horizontal, vertical, total] = gravity(groups[idx].indices);
      if (total > kEps && std::abs(horizontal - mid_x) > tolerance) {
        assigned[horizontal > mid_x].push_back(idx);
      } else {
        neutral.push_back(idx);
      }
    }
  }
  if (!assigned[0].empty() || !assigned[1].empty()) {
    while (!neutral.empty()) {
      std::tuple<double, double, int> best{INFINITY, 0, 0};
      int side = 0;
      for (int idx : neutral) {
        double lhs = weight(groups[idx].indices, collect(assigned[0])), rhs = weight(groups[idx].indices, collect(assigned[1]));
        auto score = std::tuple{-rounded(std::max(lhs, rhs), 1000), -groups[idx].area, idx};
        if (score < best) {
          best = score;
          side = std::abs(lhs - rhs) > kEps ? rhs > lhs : assigned[0].size() > assigned[1].size();
        }
      }
      int idx = std::get<2>(best);
      assigned[side].push_back(idx);
      std::erase(neutral, idx);
    }
  } else {
    assigned[1] = others;
    if (available[0] > 0 && available[1] > 0 && !others.empty()) {
      std::map<int, double> widths;
      for (int idx : others) {
        for (int mid : groups[idx].indices) {
          widths[idx] = std::max(widths[idx], items[mid].w);
        }
      }
      auto related = clusterByAncestor(groups, widths);
      if (related.size() < others.size() || !subs.empty()) {
        assigned[0] = related;
        for (int idx : related) {
          std::erase(assigned[1], idx);
        }
      }
    }
  }

  struct Entry
  {
    int group, parent;
    bool sub;
    double target;
    Ids ids;
  };

  std::array<std::vector<Entry>, 2> entries;
  auto add = [&](int idx, int side, bool sub) {
    auto& ids = sub ? extras[idx] : groups[idx].indices;
    auto [horizontal, vertical, total] = gravity(ids);
    auto affinity = [&](int edge) {
      int best = 0;
      for (int other : edges[edge]) {
        best = std::max(best, prefixDepth(idx, other));
      }
      return best;
    };
    int parent;
    if (total > kEps) {
      parent = vertical > mid_y;
    } else if (affinity(0) != affinity(1)) {
      parent = affinity(1) > affinity(0);
    } else {
      parent = edges[0].empty() || !edges[1].empty();
    }
    if (sub) {
      for (int edge : {0, 1}) {
        if (std::find(edges[edge].begin(), edges[edge].end(), idx) != edges[edge].end()) {
          parent = edge;
        }
      }
      if (total > kEps && horizontal < mid_x - tolerance && available[0] > 0) {
        side = 0;
      }
    }
    entries[side].push_back({idx, parent, sub, total > kEps ? vertical : (parent ? yh : yl), ids});
  };
  for (int idx : assigned[0]) {
    add(idx, 0, false);
  }
  for (int idx : subs) {
    add(idx, 1, true);
  }
  for (int idx : assigned[1]) {
    add(idx, 1, false);
  }
  auto orderEntries = [&](int side) {
    const auto& list = entries[side];
    const int count = list.size();
    Ids order = sequence(count);
    sortBy(order, [&](int idx) {
      auto& entry = list[idx];
      return std::tuple{rounded(entry.target, 10), groups[entry.group].area, groups[entry.group].module};
    });
    if (count <= 1 || shared.empty()) {
      return order;
    }
    std::vector<std::vector<double>> peer(count, std::vector<double>(count));
    std::vector<std::vector<Point>> pulls(count);
    std::vector<double> heights(count);
    double total = 0, extent = 0;
    for (int idx = 0; idx < count; ++idx) {
      auto& entry = list[idx];
      for (int other = idx + 1; other < count; ++other) {
        double strength = weight(entry.ids, list[other].ids);
        if (strength > kEps) {
          peer[idx][other] = peer[other][idx] = strength;
          total += strength;
        }
      }
      for (int mid : entry.ids) {
        for (int target : placed) {
          double strength = coupling(shared, items[mid].name, items[target].name);
          if (strength > kEps) {
            pulls[idx].emplace_back(items[target].cy(), strength);
          }
        }
      }
      auto blocks = buildBlocks(entry.group, entry.ids, entry.parent);
      for (auto& block : blocks) {
        heights[idx] += blockHeight(block) + spacing;
      }
      heights[idx] -= spacing;
      extent += heights[idx];
    }
    if (total <= kEps) {
      return order;
    }
    double gap = std::max(spacing, (walls[side].high - walls[side].low - extent) / (count - 1 + 2.8));
    auto cost = [&](const Ids& ids) {
      double cursor = walls[side].low + 1.4 * gap, value = 0;
      std::vector<double> positions(count);
      for (int idx : ids) {
        positions[idx] = cursor + heights[idx] / 2;
        cursor += heights[idx] + gap;
      }
      for (int idx = 0; idx < count; ++idx) {
        for (int other = idx + 1; other < count; ++other) {
          value += peer[idx][other] * std::abs(positions[idx] - positions[other]);
        }
        for (auto [coord, strength] : pulls[idx]) {
          value += strength * std::abs(positions[idx] - coord);
        }
        value += std::max(1e-3, 0.01 * total / count) * std::abs(positions[idx] - list[idx].target);
      }
      return value;
    };
    if (count <= 7) {
      Ids perm = sequence(count);
      std::pair<double, Ids> best{INFINITY, {}};
      do {
        Ids groups_order;
        for (int idx : perm) {
          groups_order.push_back(list[idx].group);
        }
        auto score = std::pair{rounded(cost(perm), 1000), groups_order};
        if (score < best) {
          best = score;
          order = perm;
        }
      } while (std::next_permutation(perm.begin(), perm.end()));
      return order;
    }
    Rows seeds{order};
    if (priors) {
      seeds.push_back(order);
      sortBy(seeds.back(), [&](int idx) {
        int group = list[idx].group;
        return std::pair{rounded(priors.raw[group].second, 1e4), group};
      });
    }
    for (int start : {order.front(), order.back()}) {
      Ids path{start}, remaining = sequence(count);
      std::erase(remaining, start);
      while (!remaining.empty()) {
        int last = path.back();
        int next
            = minimumBy(remaining, [&](int idx) { return std::tuple{-rounded(peer[last][idx], 1000), std::abs(list[idx].target - list[last].target), idx}; });
        path.push_back(next);
        std::erase(remaining, next);
      }
      seeds.push_back(path);
      seeds.emplace_back(path.rbegin(), path.rend());
    }
    double best = INFINITY;
    for (auto seed : seeds) {
      double current = cost(seed);
      auto improve = [&](Ids trial) {
        double value = cost(trial);
        if (value >= current - kEps) {
          return false;
        }
        current = value;
        seed = std::move(trial);
        return true;
      };
      bool changed = true;
      while (changed) {
        changed = false;
        for (int first = 0; first < count; ++first) {
          for (int second = first + 1; second < count; ++second) {
            Ids trial = seed;
            std::swap(trial[first], trial[second]);
            changed |= improve(trial);
          }
        }
        for (int length = 1; length <= count / 2; ++length) {
          for (int pos = 0; pos <= count - length; ++pos) {
            Ids block(seed.begin() + pos, seed.begin() + pos + length), rest = seed;
            rest.erase(rest.begin() + pos, rest.begin() + pos + length);
            for (int dest = 0; dest <= count - length; ++dest) {
              if (dest != pos) {
                Ids trial = rest;
                trial.insert(trial.begin() + dest, block.begin(), block.end());
                if (improve(trial)) {
                  changed = true;
                  break;
                }
              }
            }
            if (changed) {
              break;
            }
          }
          if (changed) {
            break;
          }
        }
        changed |= improve(Ids(seed.rbegin(), seed.rend()));
      }
      if (current < best - kEps) {
        best = current;
        order = seed;
      }
    }
    return order;
  };
  std::array<Blocks, 2> blocks;
  std::array<double, 2> used{};
  for (int side : {0, 1}) {
    auto order = orderEntries(side);
    for (int pos : sequence(order.size())) {
      auto& entry = entries[side][order[pos]];
      bool inward = entry.sub && (entry.parent ? pos > 0 : pos + 1 < int(order.size()));
      for (auto& block : buildBlocks(entry.group, entry.ids, entry.parent, inward)) {
        used[side] += blockHeight(block) + (blocks[side].empty() ? 0 : spacing);
        blocks[side].push_back(block);
      }
    }
  }
  if (used[0] > available[0] + kEps || used[1] > available[1] + kEps) {
    auto pool = blocks;
    blocks = {};
    used = {};
    for (auto& list : pool) {
      for (auto& block : list) {
        auto slack = [&](int side) { return available[side] - used[side] - blockHeight(block) - (blocks[side].empty() ? 0 : spacing); };
        int side = slack(1) > slack(0);
        if (slack(side) < -kEps) {
          return false;
        }
        used[side] = available[side] - slack(side);
        blocks[side].push_back(block);
      }
    }
  }
  return placeBlocks(blocks[0], 0) && placeBlocks(blocks[1], 1);
}
int ArrayPerimeter::prefixDepth(int first, int second) const
{
  std::istringstream lhs(groups[first].module), rhs(groups[second].module);
  int count = 0;
  std::string part, other;
  while (std::getline(lhs, part, '.') && std::getline(rhs, other, '.') && part == other) {
    ++count;
  }
  return count;
}

std::vector<ChannelCandidate> ArrayPerimeter::channelCandidates() const
{
  if (others.size() < 3 || spacing <= 0) {
    return {};
  }
  std::vector<Layout> layouts;
  std::map<int, double> widths;
  for (int idx : sequence(groups.size())) {
    auto variants = groupLayout(groups[idx], original, width, height, spacing);
    if (variants.empty()) {
      return {};
    }
    if (banks[idx].empty()) {
      layouts.push_back(minimumBy(variants, shapeScore));
      widths[idx] = layouts.back().width;
    } else {
      layouts.push_back(minimumBy(variants, [&](auto& layout) { return std::pair{escapeScore(layout, original).rank(), shapeScore(layout)}; }));
    }
  }
  Ids stack = clusterByAncestor(groups, widths), companions = others;
  for (int idx : stack) {
    std::erase(companions, idx);
  }
  if (stack.size() < 2 || companions.empty()) {
    return {};
  }
  auto key = [&](int idx) { return std::pair{groups[idx].area, groups[idx].module}; };
  sortBy(stack, key);
  sortBy(companions, key);
  auto order = arrays;
  sortBy(order, [&](int idx) { return std::pair{-groups[idx].area, groups[idx].module}; });
  std::vector<ChannelCandidate> candidates;
  for (int reverse : {0, 1}) {
    if (reverse) {
      std::reverse(order.begin(), order.end());
    }
    size_t before = candidates.size();
    for (bool diagonal : {false, true}) {
      for (double offset : {0., spacing}) {
        auto trial = original;
        auto place = [&](int idx, bool on_right, double bottom, bool up) {
          auto& layout = layouts[idx];
          double start = on_right ? xh - layout.width : xl;
          for (auto [mid, xy] : layout.positions) {
            auto& item = trial[mid];
            item.x = start + (on_right ? layout.width - xy.first - item.w : xy.first);
            item.y = bottom + (up ? layout.height - xy.second - item.h : xy.second);
            item.orient = orientMacroInward(item, opts.core_um, up, on_right);
          }
        };
        place(order[0], diagonal, yl, false);
        place(order[1], !diagonal, yh - layouts[order[1]].height, true);
        for (auto* list : {&stack, &companions}) {
          double extent = -spacing;
          for (int idx : *list) {
            extent += layouts[idx].height + spacing;
          }
          double bottom = (yl + yh - extent) / 2 + offset;
          for (int idx : *list) {
            place(idx, list == &stack ? diagonal : !diagonal, bottom, list == &stack || prefixDepth(idx, order[0]) >= prefixDepth(idx, order[1]));
            bottom += layouts[idx].height + spacing;
          }
        }
        if (checkGeometry(trial, opts.core_um, spacing, keepouts)) {
          candidates.push_back({std::move(trial), order, diagonal});
        }
      }
    }
    if (before == candidates.size()) {
      return {};
    }
  }
  return candidates;
}

std::optional<ChannelCandidate> ArrayPerimeter::selectChannelCandidate() const
{
  auto candidates = channelCandidates();
  if (candidates.empty()) {
    return {};
  }
  auto& connectivity = *opts.connectivity;
  auto source = connectivity.boundary_die_um;
  auto target = opts.has_die ? opts.die_um : Box{0, 0, xh + xl, yh + yl};
  std::vector<std::map<AnchorKey, BoundaryAnchor>> anchors(groups.size());
  std::map<AnchorKey, size_t> frequency;
  auto order = sequence(groups.size());
  for (int idx : order) {
    for (int mid : groups[idx].indices) {
      auto entry = connectivity.boundary_anchors.find(original[mid].name);
      if (entry == connectivity.boundary_anchors.end()) {
        continue;
      }
      for (auto& anchor : entry->second) {
        if (anchor.weight > 0) {
          auto [it, added] = anchors[idx].try_emplace(anchor.key(), anchor);
          if (!added && it->second.weight < anchor.weight) {
            it->second = anchor;
          }
        }
      }
    }
    for (auto& [name, anchor] : anchors[idx]) {
      ++frequency[name];
    }
  }
  sortBy(order, [&](int idx) { return std::pair{-groups[idx].area, groups[idx].module}; });
  auto rank = [&](const ChannelCandidate& candidate) {
    auto& trial = candidate.items;
    double minimum = INFINITY;
    for (int side : {0, 1}) {
      Ids ids;
      for (int idx : others) {
        if ((center(trial, groups[idx].indices).first >= (xl + xh) / 2) == side) {
          ids.insert(ids.end(), groups[idx].indices.begin(), groups[idx].indices.end());
        }
      }
      if (ids.empty()) {
        continue;
      }
      auto box = bounds(trial, ids);
      double below = yl, above = yh;
      for (int idx : arrays) {
        for (int mid : groups[idx].indices) {
          auto& item = trial[mid];
          if (std::max(item.x - box[2], box[0] - item.x - item.w) >= spacing - kEps) {
            continue;
          }
          if (item.y + item.h <= box[1] + kEps) {
            below = std::max(below, item.y + item.h);
          } else if (item.y >= box[3] - kEps) {
            above = std::min(above, item.y);
          } else {
            below = box[1];
            above = box[3];
          }
        }
      }
      minimum = std::min(minimum, std::max(0., std::min(box[1] - below, above - box[3]) - 2 * halo));
    }
    double cost = 0, total = 0;
    if (source[2] > source[0] && source[3] > source[1]) {
      for (int idx : sequence(groups.size())) {
        auto point = center(trial, groups[idx].indices);
        double value = 0, strength = 0;
        for (auto& [name, anchor] : anchors[idx]) {
          if (frequency[name] != groups.size()) {
            double horizontal = target[0] + (anchor.xy_um.first - source[0]) * (target[2] - target[0]) / (source[2] - source[0]);
            double vertical = target[1] + (anchor.xy_um.second - source[1]) * (target[3] - target[1]) / (source[3] - source[1]);
            value += anchor.weight * (std::abs(point.first - horizontal) + std::abs(point.second - vertical));
            strength += anchor.weight;
          }
        }
        if (strength) {
          double scale = std::sqrt(groups[idx].area);
          total += scale;
          cost += value / strength * scale;
        }
      }
    }
    std::vector<Box> canonical;
    for (int idx : order) {
      auto box = bounds(trial, groups[idx].indices);
      for (auto& coord : box) {
        coord = rounded(coord, 1e6);
      }
      canonical.push_back(box);
    }
    return std::tuple{rounded(std::max(0., 2 * spacing - minimum), 1e6), total ? cost / total : 0., -rounded(minimum, 1e6), canonical};
  };
  auto chosen = minimumBy(candidates, rank);
  for (int idx : arrays) {
    const auto& ids = banks[idx];
    if (ids.size() > 8) {
      return {};
    }
    std::vector<Point> slots;
    double extent = 0;
    for (int mid : ids) {
      auto& item = chosen.items[mid];
      slots.emplace_back(item.x, item.y);
      extent += item.h;
    }
    sortBy(slots, [](Point point) { return Point{point.second, point.first}; });
    double factor = std::max(1., std::nearbyint(1 + extent / ids.size() / spacing));
    auto indices = sequence(ids.size()), perm = indices, best = indices;
    std::vector<std::tuple<int, int, double>> pairs;
    for (int first : indices) {
      for (int second : indices) {
        if (first < second) {
          pairs.emplace_back(first, second, coupling(connectivity.shared, original[ids[first]].name, original[ids[second]].name));
        }
      }
    }
    double minimum = INFINITY;
    do {
      double cost = 0;
      for (auto [first, second, strength] : pairs) {
        auto lhs = slots[perm[first]], rhs = slots[perm[second]];
        cost += strength * (std::abs(lhs.first - rhs.first) + factor * std::abs(lhs.second - rhs.second));
      }
      if (cost < minimum - kEps) {
        minimum = cost;
        best = perm;
      }
    } while (std::next_permutation(perm.begin(), perm.end()));
    for (int pos : indices) {
      auto& item = chosen.items[ids[pos]];
      std::tie(item.x, item.y) = slots[best[pos]];
    }
  }
  for (const auto& group : groups) {
    for (int idx : group.indices) {
      chosen.items[idx].orient = orientMacroInward(chosen.items[idx], opts.core_um);
    }
  }
  return chosen;
}

bool ArrayPerimeter::selectDrcAwareDualArray()
{
  auto candidate = selectChannelCandidate();
  if (!candidate) {
    return false;
  }
  items = std::move(candidate->items);
  auto& order = candidate->order;
  std::array<Rows, 2> rows;
  for (int edge : {0, 1}) {
    std::map<int, Ids> by_row;
    for (int idx : banks[order[edge]]) {
      int key = std::nearbyint((items[idx].y - yl) / opts.row_height_um);
      for (auto& [coord, ids] : by_row) {
        if (std::abs(key - coord) <= 1) {
          key = coord;
          break;
        }
      }
      by_row[key].push_back(idx);
    }
    for (auto& [coord, ids] : by_row) {
      sortBy(ids, [&](int idx) { return items[idx].x; });
      if (ids.size() != by_row.begin()->second.size()) {
        return false;
      }
      rows[edge].push_back(ids);
    }
    if (edge) {
      std::reverse(rows[edge].begin(), rows[edge].end());
    }
  }
  const auto& bank = items[rows[0][0][0]];
  int cols = rows[0][0].size(), other = rows[1][0].size();
  const auto& upper_bank = items[rows[1][0][0]];
  const bool split = cols == other && cols >= 4 && cols % 2 == 0 && width - cols * std::max(bank.w, upper_bank.w) - (cols - 2) * spacing >= avenue - kEps;
  const auto lower = pickEdgeArrayYs(rows[0].size(), bank.h, false, spacing);
  const auto upper = pickEdgeArrayYs(rows[1].size(), upper_bank.h, true, spacing);
  placeHorizontalBay(rows[0], lower, false, false, split, false);
  placeHorizontalBay(rows[1], upper, true, true, split, false);
  walls.fill({lower.back() + bank.h, upper.back()});
  auto aligned = extractPlacementPriors(original, groups, opts.core_um, {{order[0], lower.front()}, {order[1], upper.front()}});
  placed = banks[order[0]];
  placed.insert(placed.end(), banks[order[1]].begin(), banks[order[1]].end());
  std::map<int, double> widths;
  for (int idx : others) {
    for (int mid : groups[idx].indices) {
      widths[idx] = std::max(widths[idx], items[mid].w);
    }
  }
  auto stack = clusterByAncestor(groups, widths);
  Sides companions;
  std::map<int, double> targets;
  for (int idx : others) {
    auto& ids = groups[idx].indices;
    double bottom = weight(ids, banks[order[0]]), top = weight(ids, banks[order[1]]), sum = bottom + top;
    bool biased = sum > kEps && std::abs(top - bottom) > 0.05 * sum;
    double target = aligned ? aligned.raw[idx].second : 0.5;
    if (biased) {
      target = aligned ? 0.75 * top / sum + 0.25 * target : top / sum;
    } else if (!aligned) {
      auto [horizontal, vertical, total] = gravity(ids);
      if (total > kEps) {
        target = (vertical - yl) / std::max(kEps, height);
      }
    }
    targets[idx] = rounded(target, 1e4);
    if (std::find(stack.begin(), stack.end(), idx) != stack.end()) {
      continue;
    }
    int diff = prefixDepth(idx, order[1]) - prefixDepth(idx, order[0]);
    bool upper_side = biased ? top > bottom : (diff ? diff > 0 : aligned && aligned.raw[idx].second > 0.5);
    companions[upper_side].push_back(idx);
  }
  auto key = [&](int idx) { return std::tuple{targets[idx], groups[idx].area, groups[idx].module}; };
  sortBy(stack, key);
  for (auto& ids : companions) {
    sortBy(ids, key);
  }
  Blocks primary, secondary;
  auto add = [&](Blocks& blocks, Blocks additions) { blocks.insert(blocks.end(), additions.begin(), additions.end()); };
  for (int idx : stack) {
    add(primary, buildBlocks(idx, groups[idx].indices));
  }
  add(secondary, buildBlocks(order[0], extras[order[0]], 0, !companions[0].empty()));
  for (int edge : {0, 1}) {
    for (int idx : companions[edge]) {
      add(secondary, buildBlocks(idx, groups[idx].indices, edge));
    }
  }
  add(secondary, buildBlocks(order[1], extras[order[1]], 1));
  if (!placeBlocks(primary, candidate->reversed) || !placeBlocks(secondary, !candidate->reversed)) {
    return false;
  }
  optimizeIntraGroupSlots(items, groups, opts, aligned);
  result.strategy = "k_array_dual_edge";
  result.array_count = 2;
  return checkGeometry(items, opts.core_um, spacing, keepouts);
}

}  // namespace ifp::mp
