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
Box bounds(const Macros& macros, const Ids& ids)
{
  Box box{INFINITY, INFINITY, -INFINITY, -INFINITY};
  for (int idx : ids) {
    const auto& item = macros[idx];
    box = {std::min(box[0], item.x), std::min(box[1], item.y), std::max(box[2], item.x + item.w), std::max(box[3], item.y + item.h)};
  }
  return box;
}

Point center(const Macros& macros, const Ids& ids)
{
  double area = 0, horizontal = 0, vertical = 0;
  for (int idx : ids) {
    const auto& item = macros[idx];
    area += item.area();
    horizontal += item.cx() * item.area();
    vertical += item.cy() * item.area();
  }
  return {horizontal / area, vertical / area};
}

namespace {
using Path = std::vector<std::string>;

std::optional<std::string_view> indexedPrefix(std::string_view token)
{
  const auto last = token.find_last_not_of("0123456789");
  if (last == std::string_view::npos || last + 1 == token.size()) {
    return std::nullopt;
  }
  return token.substr(0, last + 1);
}

std::optional<Path> wrapperKey(const Path& parent)
{
  const auto prefix = indexedPrefix(parent.back());
  if (!prefix) {
    return std::nullopt;
  }
  Path key(parent.begin(), parent.end() - 1);
  key.emplace_back(*prefix);
  return key;
}

std::vector<Path> memoryPaths(const Macros& macros)
{
  const char separator = std::any_of(macros.begin(), macros.end(), [](const auto& item) { return item.name.find('.') != std::string::npos; }) ? '.' : '/';
  std::vector<Path> paths(macros.size());
  std::map<Path, Ids> children;
  for (int idx : sequence(macros.size())) {
    std::istringstream stream(macros[idx].name);
    auto& path = paths[idx];
    for (std::string part; std::getline(stream, part, separator);) {
      path.push_back(part);
    }
    if (path.empty()) {
      path.emplace_back();
    }
    if (path.size() > 1) {
      children[Path(path.begin(), path.end() - 1)].push_back(idx);
    }
  }

  std::map<Path, size_t> wrapper_counts;
  for (const auto& [parent, ids] : children) {
    if (auto key = wrapperKey(parent)) {
      ++wrapper_counts[*key];
    }
  }
  for (const auto& [parent, ids] : children) {
    if (ids.size() < 2) {
      continue;
    }
    // Preserve independent arrays unless their wrapper repeats.
    if (ids.size() >= 4) {
      const auto key = wrapperKey(parent);
      if (!key || wrapper_counts.at(*key) < 2) {
        continue;
      }
    }
    const auto prefix = indexedPrefix(paths[ids.front()].back());
    if (prefix && std::all_of(ids.begin(), ids.end(), [&](int idx) { return indexedPrefix(paths[idx].back()) == prefix; })) {
      for (int idx : ids) {
        paths[idx].pop_back();
      }
    }
  }
  return paths;
}
}  // namespace

Groups hierarchyGroups(const Macros& macros)
{
  const auto macro_paths = memoryPaths(macros);
  std::map<Path, Ids> memories;
  std::vector<Path> paths;
  for (int idx : sequence(macros.size())) {
    const auto& path = macro_paths[idx];
    if (!memories.contains(path)) {
      paths.push_back(path);
    }
    memories[path].push_back(idx);
  }
  Groups groups;
  auto visit = [&](auto&& self, const Ids& keys, size_t depth) -> void {
    std::map<std::string, Ids> children;
    if (keys.size() > 1) {
      for (int key : keys) {
        if (paths[key].size() <= depth) {
          throw std::invalid_argument("Ambiguous macro hierarchy");
        }
        children[paths[key][depth]].push_back(key);
      }
      if (!depth || children.size() != keys.size()) {
        for (const auto& [part, subset] : children) {
          self(self, subset, depth + 1);
        }
        return;
      }
    }
    auto& group = groups.emplace_back();
    const auto& path = paths[keys.front()];
    if (keys.size() == 1) {
      depth = std::max<size_t>(1, path.size() - 1);
    }
    for (size_t pos = 0; pos < depth; ++pos) {
      if (pos) {
        group.module += '.';
      }
      group.module += path[pos];
    }
    for (int key : keys) {
      const auto& ids = memories.at(paths[key]);
      group.memories.push_back(ids);
      for (int idx : ids) {
        group.indices.push_back(idx);
        group.area += macros[idx].area();
      }
    }
    group.bounds = bounds(macros, group.indices);
    group.center = center(macros, group.indices);
  };
  if (!paths.empty()) {
    visit(visit, sequence(paths.size()), 0);
  }
  return groups;
}

namespace {
std::vector<Ids> separatedQuadrants(const Macros& macros, const Ids& ids)
{
  // Separate arrays require bank centers outside the middle half of both axes.
  const auto [xl, yl, xh, yh] = bounds(macros, ids);
  const double cx = (xl + xh) / 2, cy = (yl + yh) / 2;
  std::vector<Ids> quadrants(4);
  for (int idx : ids) {
    const auto& item = macros[idx];
    if (std::abs(item.cx() - cx) < (xh - xl) / 4 || std::abs(item.cy() - cy) < (yh - yl) / 4) {
      return {};
    }
    quadrants[2 * (item.cy() > cy) + (item.cx() > cx)].push_back(idx);
  }
  if (std::any_of(quadrants.begin(), quadrants.end(), [](const Ids& quadrant) { return quadrant.size() < 2; })) {
    return {};
  }
  return quadrants;
}
}  // namespace

Groups buildMacroGroups(const Macros& macros, const MacroConnectivity* connectivity)
{
  auto groups = hierarchyGroups(macros);
  const bool singletons = groups.size() == macros.size();
  if (groups.size() != 1 && (!singletons || macros.size() < 6)) {
    return groups;
  }
  std::map<std::string, Ids> buckets;
  for (int idx : sequence(macros.size())) {
    buckets[macros[idx].master_name].push_back(idx);
  }
  // Equal dimensions do not imply a common master.
  const bool mixed_masters = buckets.size() - buckets.count("") >= 2;
  if (groups.size() == 1 && !mixed_masters && (macros.size() < 6 || !independentArray(groups.front(), macros).empty())) {
    return groups;
  }
  const auto shared = effectiveShared(connectivity);
  if (singletons && buckets.size() == macros.size()
      && std::none_of(shared.begin(), shared.end(), [](const auto& edge) { return edge.first.first != edge.first.second && edge.second > 0; })) {
    return groups;
  }
  groups.clear();
  std::vector<bool> visited(macros.size());
  for (auto& [master, ids] : buckets) {
    sortBy(ids, [&](int idx) { return macros[idx].name; });
    std::vector<Ids> components;
    if (ids.size() > 3 && !shared.empty()) {
      for (int root : ids) {
        if (visited[root]) {
          continue;
        }
        visited[root] = true;
        auto& component = components.emplace_back(1, root);
        for (size_t pos = 0; pos < component.size(); ++pos) {
          for (int next : ids) {
            if (!visited[next] && coupling(shared, macros[component[pos]].name, macros[next].name) > 0) {
              visited[next] = true;
              component.push_back(next);
            }
          }
        }
      }
    }
    if (ids.size() >= 8 && (components.empty() || components.size() == ids.size())) {
      components = separatedQuadrants(macros, ids);
    }
    if (components.size() <= 1 || components.size() == ids.size()) {
      components = {ids};
    }
    int number = 0;
    for (auto& component : components) {
      auto& group = groups.emplace_back();
      group.module = "cluster_" + master + "_" + std::to_string(number++);
      group.clustered = true;
      group.indices = std::move(component);
      group.memories = {group.indices};
      for (int idx : group.indices) {
        group.area += macros[idx].area();
      }
      group.bounds = bounds(macros, group.indices);
      group.center = center(macros, group.indices);
    }
  }
  return groups;
}

Ids independentArray(const HierarchyGroup& group, const Macros& macros)
{
  struct Bucket
  {
    Ids ids;
    int memories = 0;
    double area = 0;
  };

  std::map<Point, size_t> lookup;
  std::vector<Bucket> buckets;
  for (const auto& memory : group.memories) {
    std::set<size_t> seen;
    for (int idx : memory) {
      const auto& item = macros[idx];
      auto [entry, added] = lookup.emplace(Point{rounded(item.w, 1e6), rounded(item.h, 1e6)}, buckets.size());
      if (added) {
        buckets.emplace_back();
      }
      auto& bucket = buckets[entry->second];
      bucket.ids.push_back(idx);
      bucket.area += item.area();
      bucket.memories += seen.insert(entry->second).second;
    }
  }
  sortBy(buckets, [](const auto& bucket) { return -bucket.area; });
  for (auto& bucket : buckets) {
    if ((bucket.memories >= 4 || (group.clustered && bucket.ids.size() >= 4)) && bucket.area >= group.area / 2) {
      return bucket.ids;
    }
  }
  return {};
}

std::vector<Layout> shelfLayouts(std::vector<Layout> blocks, double spacing)
{
  std::vector<Layout> result;
  std::set<std::map<int, Point>> seen;
  for (bool wide : {false, true}) {
    sortBy(blocks, [&](const Layout& block) { return wide ? Point{-block.width, -block.height} : Point{-block.height, -block.width}; });
    for (bool transpose : {false, true}) {
      for (size_t count = 1; count <= blocks.size(); ++count) {
        Layout layout;
        double across = 0, extent = 0;
        for (size_t start = 0; start < blocks.size(); start += count) {
          double along = 0, thickness = 0;
          for (size_t pos = start; pos < std::min(start + count, blocks.size()); ++pos) {
            const auto& block = blocks[pos];
            for (auto [idx, xy] : block.positions) {
              layout.positions[idx] = {xy.first + (transpose ? across : along), xy.second + (transpose ? along : across)};
            }
            along += (transpose ? block.height : block.width) + spacing;
            thickness = std::max(thickness, transpose ? block.width : block.height);
          }
          extent = std::max(extent, along - spacing);
          across += thickness + spacing;
        }
        layout.width = transpose ? across - spacing : extent;
        layout.height = transpose ? extent : across - spacing;
        auto key = layout.positions;
        for (auto& [idx, xy] : key) {
          xy = {rounded(xy.first, 1e6), rounded(xy.second, 1e6)};
        }
        if (seen.insert(std::move(key)).second) {
          result.push_back(std::move(layout));
        }
      }
    }
  }
  return result;
}

bool checkGeometry(const Macros& macros, const Box& core, double spacing, const std::vector<Box>& keepouts)
{
  for (size_t idx = 0; idx < macros.size(); ++idx) {
    const auto& item = macros[idx];
    if ((item.orient != PlacementOrientation::kN && item.orient != PlacementOrientation::kFS && item.orient != PlacementOrientation::kFN
         && item.orient != PlacementOrientation::kS)
        || item.x < core[0] - kEps || item.y < core[1] - kEps || item.x + item.w > core[2] + kEps || item.y + item.h > core[3] + kEps) {
      return false;
    }
    const Box body{item.x, item.y, item.x + item.w, item.y + item.h};
    for (const auto& keepout : keepouts) {
      if (boxesOverlap(body, keepout)) {
        return false;
      }
    }
    for (size_t prev = 0; prev < idx; ++prev) {
      const auto& other = macros[prev];
      if (std::max({item.x - other.x - other.w, other.x - item.x - item.w, item.y - other.y - other.h, other.y - item.y - item.h}) < spacing - kEps) {
        return false;
      }
    }
  }
  return true;
}

void orientCrossingGroups(Macros& macros, const Groups& groups, const Box& core)
{
  for (const auto& group : groups) {
    for (int idx : group.indices) {
      macros[idx].orient = orientMacroInward(macros[idx], core);
    }
  }
}

namespace {
void snapMacrosToGrid(Macros& placed, const DrcAwareOptions& opts, const std::vector<Box>& keepouts)
{
  const auto [xl, yl, xh, yh] = opts.core_um;
  const double spacing = opts.spacing_um;
  auto constrain = [&](const MPMacro& item, int axis, double& lo, double& hi) {
    const Box b{item.x, item.y, item.x + item.w, item.y + item.h};
    const int cross = 1 - axis;
    for (const auto& k : keepouts) {
      if (b[cross] >= k[cross + 2] - kEps || k[cross] >= b[cross + 2] - kEps) {
        continue;
      }
      if (k[axis + 2] <= b[axis] + kEps) {
        lo = std::max(lo, k[axis + 2]);
      } else {
        hi = std::min(hi, k[axis] - (axis ? item.h : item.w));
      }
    }
  };
  auto candidate = placed;
  for (auto& item : candidate) {
    double lo = xl, hi = xh - item.w;
    constrain(item, 0, lo, hi);
    item.x = snapSiteNear(item.x, xl, lo, hi, opts.site_width_um);
  }
  if (checkGeometry(candidate, opts.core_um, spacing, keepouts)) {
    placed.swap(candidate);
  } else {
    // Propagate spacing from either end when independent site snapping narrows a gap.
    auto columns = sequence(placed.size());
    sortBy(columns, [&](int idx) { return placed[idx].x; });
    for (bool right : {false, true}) {
      if (right) {
        std::reverse(columns.begin(), columns.end());
      }
      candidate = placed;
      for (int idx : columns) {
        auto& item = candidate[idx];
        double lo = xl, hi = xh - item.w;
        for (int prev : columns) {
          if (prev == idx) {
            break;
          }
          const auto& neighbor = candidate[prev];
          if (std::max(item.y - neighbor.y - neighbor.h, neighbor.y - item.y - item.h) >= spacing - kEps) {
            continue;
          }
          if (right) {
            hi = std::min(hi, neighbor.x - spacing - item.w);
          } else {
            lo = std::max(lo, neighbor.x + neighbor.w + spacing);
          }
        }
        constrain(item, 0, lo, hi);
        item.x = snapSiteNear(item.x, xl, lo, hi, opts.site_width_um);
      }
      if (checkGeometry(candidate, opts.core_um, spacing, keepouts)) {
        placed.swap(candidate);
        break;
      }
    }
  }

  // Only banks without horizontal clearance constrain vertical spacing.
  candidate = placed;
  const double mid_y = (yl + yh) / 2;
  Ids bot_idx, top_idx;
  for (int idx : sequence(placed.size())) {
    (placed[idx].cy() < mid_y ? bot_idx : top_idx).push_back(idx);
  }
  sortBy(bot_idx, [&](int idx) { return placed[idx].y; });
  sortBy(top_idx, [&](int idx) { return -(placed[idx].y + placed[idx].h); });
  auto x_conflict = [spacing](const MPMacro& item, const MPMacro& neighbor) {
    return std::max(item.x - neighbor.x - neighbor.w, neighbor.x - item.x - item.w) < spacing - kEps;
  };
  Ids done_bot, done_top;
  auto lower_bound = [&](const MPMacro& item) {
    double lo = yl;
    for (int other : done_bot) {
      const auto& neighbor = candidate[other];
      if (x_conflict(item, neighbor)) {
        lo = std::max(lo, neighbor.y + neighbor.h + spacing);
      }
    }
    return lo;
  };
  for (int idx : bot_idx) {
    auto& item = candidate[idx];
    double lo = lower_bound(item), hi = yh - item.h;
    constrain(item, 1, lo, hi);
    const double y_new = snapRowUp(std::max(item.y, lo), yl, opts.row_height_um);
    if (y_new <= hi + kEps) {
      item.y = y_new;
    } else if (!keepouts.empty()) {
      item.y = snapRowNear(item.y, yl, lo, hi, opts.row_height_um);
    }
    done_bot.push_back(idx);
  }
  for (int idx : top_idx) {
    auto& item = candidate[idx];
    double lo = lower_bound(item), hi = yh - item.h;
    constrain(item, 1, lo, hi);
    for (int other : done_top) {
      const auto& neighbor = candidate[other];
      if (x_conflict(item, neighbor)) {
        hi = std::min(hi, neighbor.y - spacing - item.h);
      }
    }
    double y_new = snapRowDown(std::min(item.y, hi), yl, opts.row_height_um);
    if (y_new < lo - kEps) {
      const double first = snapRowUp(lo, yl, opts.row_height_um);
      y_new = first <= hi + kEps ? first : std::clamp(item.y, lo, std::max(lo, hi));
    }
    item.y = y_new;
    done_top.push_back(idx);
  }
  if (checkGeometry(candidate, opts.core_um, spacing, keepouts)) {
    placed.swap(candidate);
    return;
  }

  for (auto& item : placed) {
    double lo = yl, hi = yh - item.h;
    constrain(item, 1, lo, hi);
    for (const auto& neighbor : placed) {
      if (&neighbor == &item || !x_conflict(item, neighbor)) {
        continue;
      }
      if (neighbor.y < item.y) {
        lo = std::max(lo, neighbor.y + neighbor.h + spacing);
      } else {
        hi = std::min(hi, neighbor.y - spacing - item.h);
      }
    }
    const double y_new = snapRowNear(item.y, yl, lo, hi, opts.row_height_um);
    if (y_new >= lo && y_new <= hi) {
      item.y = y_new;
    }
  }
}
}  // namespace

void finishPlacement(DrcAwareResult& result, const DrcAwareOptions& opts)
{
  const auto keepouts = obstacleKeepouts(opts);
  snapMacrosToGrid(result.macros, opts, keepouts);
  if (!checkGeometry(result.macros, opts.core_um, opts.spacing_um, keepouts)) {
    throw InfeasiblePlacement("Illegal macro placement geometry");
  }
  result.used_spacing_um = opts.spacing_um;
  result.row_aligned_count = std::count_if(result.macros.begin(), result.macros.end(), [&](const auto& item) {
    const double row = (item.y - opts.core_um[1]) / opts.row_height_um;
    return std::abs(row - std::round(row)) < 1e-3;
  });
}

using Layouts = std::vector<Layout>;

std::array<double, 3> escapeScore(const Layout& layout, const Macros& macros)
{
  double worst = 0, blocked = 0, area = 0;
  for (auto [idx, pos] : layout.positions) {
    const auto& item = macros[idx];
    double obstruction = 0;
    for (auto [other, xy] : layout.positions) {
      if (idx != other && xy.second >= pos.second + item.h - kEps) {
        obstruction += std::max(0., std::min(pos.first + item.w, xy.first + macros[other].w) - std::max(pos.first, xy.first)) / item.w;
      }
    }
    worst = std::max(worst, obstruction);
    blocked += item.area() * obstruction;
    area += item.area();
  }
  return {worst, area ? blocked / area : 0, layout.height};
}

Layouts shapeCandidates(const Layouts& layouts, const Macros& macros)
{
  std::set<Point> seen;
  Ids unique, frontier, chosen;
  for (int idx : sequence(layouts.size())) {
    if (seen.emplace(rounded(layouts[idx].width, 1e6), rounded(layouts[idx].height, 1e6)).second) {
      unique.push_back(idx);
    }
  }
  for (int idx : unique) {
    const auto& item = layouts[idx];
    if (std::none_of(unique.begin(), unique.end(), [&](int other) {
          const auto& alt = layouts[other];
          return alt.width <= item.width + kEps && alt.height <= item.height + kEps && (alt.width < item.width - kEps || alt.height < item.height - kEps);
        })) {
      frontier.push_back(idx);
    }
  }
  if (frontier.empty()) {
    return {};
  }
  auto add = [&](int idx) {
    if (std::find(chosen.begin(), chosen.end(), idx) == chosen.end()) {
      chosen.push_back(idx);
    }
  };
  add(minimumBy(frontier, [&](int idx) { return shapeScore(layouts[idx]); }));
  add(minimumBy(frontier, [&](int idx) {
    auto score = shapeScore(layouts[idx]);
    return Point{score.second, score.first};
  }));
  add(minimumBy(frontier, [&](int idx) { return Point{layouts[idx].width, layouts[idx].height}; }));
  add(minimumBy(frontier, [&](int idx) { return Point{layouts[idx].height, layouts[idx].width}; }));
  sortBy(frontier, [&](int idx) { return std::pair{escapeScore(layouts[idx], macros), shapeScore(layouts[idx])}; });
  for (int idx : frontier) {
    add(idx);
  }
  Layouts result;
  for (int idx : chosen) {
    result.push_back(layouts[idx]);
  }
  return result;
}

Layouts groupLayout(const HierarchyGroup& group, const Macros& macros, double width, double height, double spacing)
{
  std::array<Layouts, 3> choices;
  for (const auto& memory : group.memories) {
    Layouts blocks;
    for (int idx : memory) {
      blocks.push_back({macros[idx].w, macros[idx].h, {{idx, {0, 0}}}});
    }
    auto options = shelfLayouts(blocks, spacing);
    choices[0].push_back(minimumBy(options, shapeScore));
    choices[1].push_back(minimumBy(options, [](auto& layout) { return layout.height; }));
    choices[2].push_back(minimumBy(options, [](auto& layout) { return layout.width; }));
  }
  Layouts variants;
  for (auto& blocks : choices) {
    for (auto& layout : shelfLayouts(blocks, spacing)) {
      if (layout.width <= width && layout.height <= height) {
        variants.push_back(std::move(layout));
      }
    }
  }
  return shapeCandidates(variants, macros);
}

namespace {
Point regionBias(const HierarchyGroup& group, const Macros& macros, const Box& core)
{
  const auto [xl, yl, xh, yh] = core;
  double mid_x = (xl + xh) / 2, mid_y = (yl + yh) / 2, left = 0, right = 0, bottom = 0, top = 0;
  for (int idx : group.indices) {
    const auto& item = macros[idx];
    double x0 = std::max(xl, item.x), x1 = std::min(xh, item.x + item.w), y0 = std::max(yl, item.y), y1 = std::min(yh, item.y + item.h);
    double width = std::max(0., x1 - x0), height = std::max(0., y1 - y0);
    left += std::max(0., std::min(x1, mid_x) - x0) * height;
    right += std::max(0., x1 - std::max(x0, mid_x)) * height;
    bottom += std::max(0., std::min(y1, mid_y) - y0) * width;
    top += std::max(0., y1 - std::max(y0, mid_y)) * width;
  }
  return left + right ? Point{(right - left) / (left + right), (top - bottom) / (left + right)} : Point{};
}

std::vector<Ids> assignments(const Groups& groups, const Macros& macros, const std::vector<Point>& biases, const MacroConnectivity* connectivity,
                             bool allow_empty_corners)
{
  const int count = groups.size();
  Ids order = sequence(count);
  double smallest = INFINITY, largest = 0, total = 0;
  for (auto& group : groups) {
    smallest = std::min(smallest, group.area);
    largest = std::max(largest, group.area);
    total += group.area;
  }
  auto spread = [&](const Ids& corners) {
    Box loads{};
    for (int idx : order) {
      loads[corners[idx]] += groups[idx].area;
    }
    auto [low, high] = std::minmax_element(loads.begin(), loads.end());
    return *high - *low;
  };
  std::vector<Ids> seeds;
  if (count <= 10) {
    double best = INFINITY;
    Ids corners(count);
    auto visit = [&](auto&& self, int pos, int mask) -> void {
      if (pos == count) {
        double imbalance = spread(corners);
        if (imbalance < best) {
          best = imbalance;
          std::erase_if(seeds, [&](auto& seed) { return spread(seed) > best + smallest + kEps; });
        }
        if (count <= 4 || imbalance <= best + smallest + kEps) {
          seeds.push_back(corners);
        }
        return;
      }
      for (int corner = 0; corner < 4; ++corner) {
        if (!allow_empty_corners && count <= 4 && (mask & (1 << corner))) {
          continue;
        }
        corners[pos] = corner;
        self(self, pos + 1, mask | (1 << corner));
      }
    };
    visit(visit, 0, 0);
    return seeds;
  }
  auto add = [&](const Ids& seed) {
    if (std::find(seeds.begin(), seeds.end(), seed) == seeds.end()) {
      seeds.push_back(seed);
    }
  };
  auto preference = [&](int idx, int corner) {
    auto [horizontal, vertical] = biases[idx];
    return rounded((corner % 2 ? horizontal : -horizontal) + (corner >= 2 ? vertical : -vertical), 1e4);
  };
  Ids seed(count);
  Box loads{};
  const Ids corners{0, 1, 2, 3};
  sortBy(order, [&](int idx) { return std::pair{-groups[idx].area, groups[idx].module}; });
  for (int idx : order) {
    seed[idx] = minimumBy(corners, [&](int corner) { return Point{rounded(loads[corner] + groups[idx].area), -preference(idx, corner)}; });
    loads[seed[idx]] += groups[idx].area;
  }
  add(seed);
  sortBy(order, [&](int idx) { return std::pair{groups[idx].center.first, idx}; });
  for (int side : {0, 1}) {
    Ids half(order.begin() + (side ? count / 2 : 0), order.begin() + (side ? count : count / 2));
    sortBy(half, [&](int idx) { return std::pair{groups[idx].center.second, idx}; });
    for (size_t pos = 0; pos < half.size(); ++pos) {
      seed[half[pos]] = side + (pos < half.size() / 2 ? 0 : 2);
    }
  }
  add(seed);
  auto shared = effectiveShared(connectivity);
  if (!shared.empty()) {
    std::map<std::string, int> owner;
    for (int idx : order) {
      for (int mid : groups[idx].indices) {
        owner[macros[mid].name] = idx;
      }
    }
    std::vector<std::vector<double>> adj(count, std::vector<double>(count));
    for (auto& [names, weight] : shared) {
      if (owner.contains(names.first) && owner.contains(names.second)) {
        int first = owner[names.first], second = owner[names.second];
        if (first != second) {
          adj[first][second] += weight;
          adj[second][first] += weight;
        }
      }
    }
    sortBy(order, [&](int idx) { return std::tuple{-std::accumulate(adj[idx].begin(), adj[idx].end(), 0.), -groups[idx].area, idx}; });
    seed.assign(count, -1);
    loads.fill(0);
    for (int idx : order) {
      seed[idx] = minimumBy(corners, [&](int corner) {
        double weight = 0;
        for (int other = 0; other < count; ++other) {
          if (seed[other] == corner) {
            weight += adj[idx][other];
          }
        }
        return std::tuple{loads[corner] + groups[idx].area > total / 4 + largest + kEps, -rounded(weight), rounded(loads[corner]), -preference(idx, corner)};
      });
      loads[seed[idx]] += groups[idx].area;
    }
    add(seed);
  }
  const auto bases = seeds;
  for (auto& base : bases) {
    double limit = spread(base) + smallest + kEps;
    for (int idx = 0; idx < count; ++idx) {
      for (int corner : corners) {
        seed = base;
        seed[idx] = corner;
        if (spread(seed) <= limit) {
          add(seed);
        }
        if (seeds.size() >= 48) {
          return seeds;
        }
      }
    }
  }
  return seeds;
}

Layouts cornerOptions(Ids ids, const Groups& groups, const Macros& macros, const std::vector<Layouts>& options, double width, double height, double spacing)
{
  if (ids.empty()) {
    return {Layout{}};
  }
  sortBy(ids, [&](int idx) { return -groups[idx].area; });
  Layouts variants;
  if (ids.size() <= 4) {
    Layouts blocks;
    auto visit = [&](auto&& self) -> void {
      if (blocks.size() < ids.size()) {
        for (auto& block : options[ids[blocks.size()]]) {
          blocks.push_back(block);
          self(self);
          blocks.pop_back();
        }
        return;
      }
      for (auto& layout : shelfLayouts(blocks, spacing)) {
        if (layout.width <= width && layout.height <= height) {
          bool left = false, bottom = false;
          for (int mid : groups[ids.front()].indices) {
            auto xy = layout.positions.at(mid);
            left |= xy.first < kEps;
            bottom |= xy.second < kEps;
          }
          if (left && bottom) {
            variants.push_back(std::move(layout));
          }
        }
      }
    };
    visit(visit);
  } else {
    for (double ratio : {0.45, 0.65, 1.}) {
      Layouts columns;
      for (int idx : ids) {
        auto& block = minimumBy(options[idx], [](auto& layout) { return Point{rounded(layout.height), rounded(layout.width)}; });
        auto col = std::find_if(columns.begin(), columns.end(), [&](auto& column) { return column.height + spacing + block.height <= height * ratio + kEps; });
        if (col == columns.end()) {
          columns.push_back(block);
          continue;
        }
        for (auto [mid, xy] : block.positions) {
          col->positions[mid] = {xy.first, xy.second + col->height + spacing};
        }
        col->height += spacing + block.height;
        col->width = std::max(col->width, block.width);
      }
      Layout layout;
      for (auto& col : columns) {
        for (auto [mid, xy] : col.positions) {
          layout.positions[mid] = {layout.width + xy.first, xy.second};
        }
        layout.width += col.width + spacing;
        layout.height = std::max(layout.height, col.height);
      }
      layout.width -= spacing;
      if (layout.width <= width + kEps && layout.height <= height + kEps) {
        variants.push_back(std::move(layout));
      }
    }
  }
  return shapeCandidates(variants, macros);
}

struct Solution
{
  double distance, shape;
  Ids assignment;
  std::array<const Layout*, 4> layouts;
  std::array<Box, 4> boxes;
};

bool solveFrame(const Macros& macros, const Groups& groups, const std::vector<Ids>& seeds, const std::vector<Point>& biases, const DrcAwareOptions& opts,
                double center_gap, Macros& result, Ids& assignment)
{
  auto [xl, yl, xh, yh] = opts.core_um;
  const double spacing = opts.spacing_um, width = xh - xl, height = yh - yl;
  const auto keepouts = obstacleKeepouts(opts);
  std::vector<Layouts> options;
  std::vector<double> weights;
  for (auto& group : groups) {
    options.push_back(groupLayout(group, macros, width, height, spacing));
    if (options.back().empty()) {
      return false;
    }
    weights.push_back(std::sqrt(group.area));
  }
  double total = std::accumulate(weights.begin(), weights.end(), 0.), tol = *std::min_element(weights.begin(), weights.end()) / total + 1e-9;
  std::map<Ids, Layouts> cache;
  std::map<Point, Solution> solutions;
  double best_region = INFINITY;
  const auto indices = sequence(groups.size());
  std::vector<std::array<int, 3>> relations;
  for (int first : indices) {
    for (int second = first + 1; second < int(groups.size()); ++second) {
      for (int axis : {0, 1}) {
        const auto& lhs = groups[first].bounds;
        const auto& rhs = groups[second].bounds;
        if (lhs[axis + 2] <= rhs[axis]) {
          relations.push_back({first, second, axis});
        } else if (rhs[axis + 2] <= lhs[axis]) {
          relations.push_back({second, first, axis});
        }
      }
    }
  }
  std::vector<std::array<double, 2>> centers(groups.size());
  // Per-depth anchor scratch space.
  std::array<std::vector<Box>, 4> anchors;
  for (const auto& seed : seeds) {
    std::array<Ids, 4> subsets;
    double region = 0;
    for (int idx : indices) {
      int corner = seed[idx];
      subsets[corner].push_back(idx);
      auto [horizontal, vertical] = biases[idx];
      region += weights[idx] * (std::max(0., corner % 2 ? -horizontal : horizontal) + std::max(0., corner >= 2 ? -vertical : vertical));
    }
    region /= total;
    if (region > best_region + tol) {
      continue;
    }
    std::array<const Layouts*, 4> choices{};
    std::array<const Layout*, 4> layouts{};
    std::array<Box, 4> boxes;
    for (int corner = 0; corner < 4; ++corner) {
      auto [entry, added] = cache.try_emplace(subsets[corner]);
      if (added) {
        entry->second = cornerOptions(subsets[corner], groups, macros, options, width, height, spacing);
      }
      choices[corner] = &entry->second;
    }
    auto visit = [&](auto&& self, int corner, double shape) -> void {
      if (corner == 4) {
        double relation = 0, distance = 0;
        for (auto [first, second, axis] : relations) {
          if (centers[first][axis] > centers[second][axis] + kEps) {
            relation += std::min(weights[first], weights[second]);
          }
        }
        for (int idx : indices) {
          distance += weights[idx] * std::hypot(centers[idx][0] - groups[idx].center.first, centers[idx][1] - groups[idx].center.second);
        }
        best_region = std::min(best_region, region);
        const Point penalties{region, relation / total};
        distance /= total;
        const auto found = solutions.find(penalties);
        if (found == solutions.end() || std::tie(distance, shape) < std::tie(found->second.distance, found->second.shape)) {
          solutions.insert_or_assign(penalties, Solution{distance, shape, seed, layouts, boxes});
        }
        return;
      }
      for (const auto& layout : *choices[corner]) {
        double left = corner % 2 ? xh - layout.width : xl, bottom = corner >= 2 ? yh - layout.height : yl;
        const Box base{left, bottom, left + layout.width, bottom + layout.height};
        auto& candidates = anchors[corner];
        candidates.clear();
        candidates.push_back(base);
        auto add = [&](double x, double y) {
          Box box{x, y, x + layout.width, y + layout.height};
          if (x >= xl - kEps && y >= yl - kEps && box[2] <= xh + kEps && box[3] <= yh + kEps
              && std::find(candidates.begin(), candidates.end(), box) == candidates.end()) {
            candidates.push_back(box);
          }
        };
        if (!subsets[corner].empty()) {
          for (const auto& k : keepouts) {
            if (boxesOverlap(base, k)) {
              add(corner % 2 ? snapDn(k[0] - layout.width) : snapUp(k[2]), bottom);
              add(left, corner >= 2 ? snapDn(k[1] - layout.height) : snapUp(k[3]));
            }
          }
        }
        for (const auto& box : candidates) {
          if (!subsets[corner].empty() && std::any_of(keepouts.begin(), keepouts.end(), [&](const Box& k) { return boxesOverlap(box, k); })) {
            continue;
          }
          bool legal = true;
          for (int prev = 0; prev < corner; ++prev) {
            if (!subsets[corner].empty() && !subsets[prev].empty()) {
              auto& other = boxes[prev];
              double dx = std::max(box[0] - other[2], other[0] - box[2]), dy = std::max(box[1] - other[3], other[1] - box[3]);
              if (std::max(dx, dy) < spacing - kEps || (corner / 2 == prev / 2 && dx < center_gap - kEps)
                  || (corner % 2 == prev % 2 && dy < center_gap - kEps)) {
                legal = false;
                break;
              }
            }
          }
          if (!legal) {
            continue;
          }
          for (int idx : subsets[corner]) {
            double sum_x = 0, sum_y = 0;
            for (int mid : groups[idx].indices) {
              auto [offset_x, offset_y] = layout.positions.at(mid);
              const auto& item = macros[mid];
              sum_x += ((corner % 2 ? box[2] - offset_x - item.w : box[0] + offset_x) + item.w / 2) * item.area();
              sum_y += ((corner >= 2 ? box[3] - offset_y - item.h : box[1] + offset_y) + item.h / 2) * item.area();
            }
            centers[idx] = {sum_x / groups[idx].area, sum_y / groups[idx].area};
          }
          boxes[corner] = box;
          layouts[corner] = &layout;
          self(self, corner + 1, shape + shapeScore(layout).first);
        }
      }
    };
    visit(visit, 0, 0);
  }
  if (solutions.empty()) {
    return false;
  }
  std::erase_if(solutions, [&](auto& entry) { return entry.first.first > best_region + tol; });
  double best_relation = minimumBy(solutions, [](auto& entry) { return entry.first.second; }).first.second;
  std::erase_if(solutions, [&](auto& entry) { return entry.first.second > best_relation + tol; });
  const auto& best = minimumBy(solutions, [](const auto& entry) {
                       const auto& [penalty, solution] = entry;
                       return std::tie(solution.distance, penalty.second, penalty.first, solution.shape);
                     }).second;
  assignment = best.assignment;
  result = macros;
  for (int idx : indices) {
    int corner = assignment[idx];
    for (int mid : groups[idx].indices) {
      auto& item = result[mid];
      auto xy = best.layouts[corner]->positions.at(mid);
      const auto& box = best.boxes[corner];
      item.x = corner % 2 ? snapDn(box[2] - xy.first - item.w) : snap(box[0] + xy.first);
      item.y = corner >= 2 ? snapDn(box[3] - xy.second - item.h) : snap(box[1] + xy.second);
      item.orient = orientMacroInward(item, opts.core_um, corner >= 2, corner % 2 == 1);
      item.group_hint = groups[idx].module;
    }
  }
  return checkGeometry(result, opts.core_um, spacing, keepouts);
}

}  // namespace

DrcAwareResult placeDrcAwareCornerGroups(const Macros& macros, const DrcAwareOptions& opts)
{
  if (macros.empty()) {
    throw std::invalid_argument("No macros");
  }
  auto groups = buildMacroGroups(macros, opts.connectivity);
  const auto [xl, yl, xh, yh] = opts.core_um;
  sortBy(groups, [&](const auto& group) {
    auto box = group.bounds;
    return std::tuple{std::min({box[0] - xl, box[1] - yl, xh - box[2], yh - box[3]}), -group.area, group.module};
  });
  std::vector<Point> biases;
  for (auto& group : groups) {
    biases.push_back(regionBias(group, macros, opts.core_um));
  }
  auto seeds = assignments(groups, macros, biases, opts.connectivity, !opts.fixed_obstacles.empty());
  DrcAwareResult result;
  result.strategy = "corner_groups";
  Ids assignment;
  auto& placed = result.macros;
  const double pin_gap = std::max(opts.spacing_um, 2 * std::max(opts.halo_um, opts.pin_halo_um) + 40.0 * opts.row_height_um);
  const double core_gap = std::max(pin_gap, 0.10 * std::min(xh - xl, yh - yl));
  std::array center_gaps{core_gap, pin_gap, opts.spacing_um};
  const auto end = std::unique(center_gaps.begin(), center_gaps.end());
  bool solved = false;
  for (auto gap = center_gaps.begin(); gap != end; ++gap) {
    if (solveFrame(macros, groups, seeds, biases, opts, *gap, placed, assignment)) {
      solved = true;
      break;
    }
  }
  if (!solved) {
    throw InfeasiblePlacement("No feasible corner placement");
  }
  auto priors = extractPlacementPriors(macros, groups, opts.core_um);
  optimizeCornerGroupSlots(placed, groups, assignment, opts, priors);
  optimizeIntraGroupSlots(placed, groups, opts.connectivity, priors);
  finishPlacement(result, opts);
  return result;
}

DrcAwareResult placeShelf(const Macros& macros, const DrcAwareOptions& opts)
{
  const auto [xl, yl, xh, yh] = opts.core_um;
  DrcAwareResult result;
  auto& placed = result.macros;
  const auto groups = buildMacroGroups(macros, opts.connectivity);
  result.strategy = "shelf_fallback";
  const auto keepouts = obstacleKeepouts(opts);
  if (!keepouts.empty()) {
    Point best{INFINITY, INFINITY};
    for (bool widest : {true, false}) {
      auto order = sequence(macros.size());
      sortBy(order, [&](int idx) {
        const auto& item = macros[idx];
        return widest ? Point{-item.w, -item.h} : Point{-item.h, -item.w};
      });
      auto trial = macros;
      auto blocked = keepouts;
      auto pack = [&](MPMacro& item) {
        for (bool aligned : {true, false}) {
          std::set<double> levels{yl};
          for (const auto& r : blocked) {
            if (r[3] > yl) {
              levels.insert(aligned ? snapRowUp(r[3], yl, opts.row_height_um) : snapUp(r[3]));
            }
          }
          for (double y : levels) {
            if (y + item.h > yh + kEps) {
              break;
            }
            for (auto [ax, bx] : freeSpans(blocked, 0, xl, xh, y, y + item.h)) {
              if (bx - ax >= item.w - kEps) {
                item.x = snapSiteNear(ax, xl, ax, bx - item.w, opts.site_width_um);
                item.y = y;
                item.orient = orientMacroInward(item, opts.core_um);
                const double gap = opts.spacing_um;
                blocked.push_back({item.x - gap, y - gap, item.x + item.w + gap, y + item.h + gap});
                return true;
              }
            }
          }
        }
        return false;
      };
      bool feasible = true;
      for (int idx : order) {
        if (!pack(trial[idx])) {
          feasible = false;
          break;
        }
      }
      if (!feasible || !checkGeometry(trial, opts.core_um, opts.spacing_um, keepouts)) {
        continue;
      }
      const auto b = bounds(trial, order);
      const Point score = shapeScore({b[2] - b[0], b[3] - b[1], {}});
      if (score < best) {
        placed = std::move(trial);
        best = score;
      }
    }
    if (placed.empty()) {
      throw InfeasiblePlacement("No feasible shelf placement around fixed obstacles");
    }
    for (const auto& group : groups) {
      for (int idx : group.indices) {
        placed[idx].group_hint = group.module;
      }
    }
    finishPlacement(result, opts);
    return result;
  }
  Layouts blocks;
  for (int idx : sequence(macros.size())) {
    blocks.push_back({macros[idx].w, macros[idx].h, {{idx, {0, 0}}}});
  }
  auto shelves = shelfLayouts(blocks, opts.spacing_um);
  std::erase_if(shelves, [&](const Layout& layout) { return layout.width > xh - xl + kEps || layout.height > yh - yl + kEps; });
  if (shelves.empty()) {
    throw InfeasiblePlacement("No feasible corner or shelf placement under core and spacing constraints");
  }
  const auto& shelf = minimumBy(shelves, shapeScore);
  placed = macros;
  for (const auto& group : groups) {
    for (int idx : group.indices) {
      auto& item = placed[idx];
      auto [horizontal, vertical] = shelf.positions.at(idx);
      item.x = snap(xl + horizontal);
      item.y = snap(yl + vertical);
      item.group_hint = group.module;
      item.orient = orientMacroInward(item, opts.core_um);
    }
  }
  finishPlacement(result, opts);
  return result;
}
}  // namespace ifp::mp
