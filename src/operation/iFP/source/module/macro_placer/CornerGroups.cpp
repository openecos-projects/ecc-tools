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
#include <mutex>

#include "Logger.hpp"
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
  bool ambiguous = false;
  auto visit = [&](auto&& self, const Ids& keys, size_t depth) -> void {
    std::map<std::string, Ids> children;
    if (keys.size() > 1) {
      for (int key : keys) {
        if (paths[key].size() <= depth) {
          ambiguous = true;
          return;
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
        group.pins += std::max(0, macros[idx].pin_count);
      }
    }
    group.bounds = bounds(macros, group.indices);
    group.center = center(macros, group.indices);
  };
  if (!paths.empty()) {
    visit(visit, sequence(paths.size()), 0);
    if (ambiguous) {
      return {};  // Discard all partial hierarchy hints.
    }
  }
  return groups;
}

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
  if (!groups.empty() && groups.size() != 1 && (!singletons || macros.size() < 6)) {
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
        group.pins += std::max(0, macros[idx].pin_count);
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

namespace {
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
}  // namespace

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

namespace {
using DbuBox = std::array<int64_t, 4>;

struct Lattice
{
  int64_t origin, step;

  int64_t down(int64_t value) const { return value - ((value - origin) % step + step) % step; }
  int64_t up(int64_t value) const { return down(value - 1) + step; }

  int64_t nearest(double target, int64_t lo, int64_t hi) const
  {
    const auto first = up(lo), last = down(hi);
    if (first > last) {
      throw InfeasiblePlacement("Empty manufacturing grid interval");
    }
    return first + step * std::llround((std::clamp(target, double(first), double(last)) - first) / step);
  }
};

// Solve grid * n = origin (mod pitch) using the extended Euclidean algorithm.
Lattice alignedGrid(int64_t grid, int64_t origin, int64_t pitch)
{
  int64_t a = grid, b = pitch, x = 1, y = 0;
  while (b) {
    const auto q = a / b;
    std::tie(a, b) = std::pair{b, a % b};
    std::tie(x, y) = std::pair{y, x - q * y};
  }
  if (origin % a) {
    return {0, grid};
  }
  const int64_t mod = pitch / a;
  return {grid * ((((origin / a) % mod) * (x % mod)) % mod), grid * mod};
}

struct AxisWindow
{
  int64_t lo, hi, size;
  double target;
  Ids successors;
  Ids predecessors;
};

// Legalize inward from both core edges while reserving pairwise separation intervals.
void placeAxis(const std::vector<AxisWindow>& windows, Lattice aligned, Lattice hard, int64_t spacing, double mid, std::vector<DbuBox>& bodies, int axis)
{
  auto order = sequence(windows.size());
  sortBy(order, [&](int i) { return windows[i].target; });
  const size_t split = std::find_if(order.begin(), order.end(), [&](int i) { return windows[i].target >= mid; }) - order.begin();
  std::vector<int64_t> upper(windows.size()), lower(windows.size());
  for (auto lattice : {aligned, hard}) {
    bool feasible = true;
    for (int i : order) {
      const auto& w = windows[i];
      int64_t lo = w.lo;
      for (int p : w.predecessors) {
        lo = std::max(lo, lower[p] + windows[p].size + spacing);
      }
      lower[i] = lattice.up(lo);
    }
    for (auto it = order.rbegin(); it != order.rend(); ++it) {
      const auto i = *it;
      const auto& w = windows[i];
      int64_t hi = w.hi;
      for (int j : w.successors) {
        hi = std::min(hi, upper[j] - spacing - w.size);
      }
      upper[i] = lattice.down(hi);
      if (upper[i] < lower[i]) {
        feasible = false;
        break;
      }
    }
    if (!feasible) {
      continue;
    }
    for (size_t k = order.size(); k-- > split;) {
      const int i = order[k];
      const auto& w = windows[i];
      const auto preferred = aligned.up(lower[i]) <= upper[i] ? aligned : hard;
      const auto coord = preferred.nearest(w.target, lower[i], upper[i]);
      bodies[i][axis] = coord;
      bodies[i][axis + 2] = coord + w.size;
      upper[i] = coord;
      for (int p : w.predecessors) {
        upper[p] = std::min(upper[p], lattice.down(coord - spacing - windows[p].size));
      }
    }
    // Propagate tightened upper bounds transitively across the lower/left half.
    for (size_t k = split; k-- > 0;) {
      const int i = order[k];
      const auto& w = windows[i];
      int64_t hi = upper[i];
      for (int j : w.successors) {
        hi = std::min(hi, upper[j] - spacing - w.size);
      }
      upper[i] = lattice.down(hi);
    }
    for (size_t k = 0; k < split; ++k) {
      const int i = order[k];
      const auto& w = windows[i];
      const auto preferred = aligned.up(lower[i]) <= upper[i] ? aligned : hard;
      const auto coord = preferred.nearest(w.target, lower[i], upper[i]);
      bodies[i][axis] = coord;
      bodies[i][axis + 2] = coord + w.size;
      for (int j : w.successors) {
        lower[j] = std::max(lower[j], lattice.up(coord + w.size + spacing));
      }
    }
    return;
  }
  throw InfeasiblePlacement("No manufacturing grid solution for macro order");
}

void legalizeDbu(DrcAwareResult& result, const DrcAwareOptions& opts)
{
  const auto [dbu, grid] = opts.grid;
  auto scaled = [dbu](double um) {
    const double value = um * dbu;
    if (!std::isfinite(value) || std::abs(value) > UINT32_MAX) {
      throw InfeasiblePlacement("Macro geometry outside DBU range");
    }
    // Recover integer DBU values that have made a round trip through microns.
    const double integer = std::round(value);
    return integer / dbu == um ? integer : value;
  };
  auto up = [&](double um) { return static_cast<int64_t>(std::ceil(scaled(um))); };
  auto down = [&](double um) { return static_cast<int64_t>(std::floor(scaled(um))); };
  const auto spacing = up(opts.spacing_um);
  const auto margin = up(std::min(opts.spacing_um, std::max(opts.halo_um, opts.pin_halo_um)));
  const auto& c = opts.core_um;
  DbuBox core{up(c[0]), up(c[1]), down(c[2]), down(c[3])};
  std::vector<DbuBox> obstacles;
  for (const auto& obs : opts.fixed_obstacles) {
    const auto& b = obs.body_um;
    DbuBox box{down(b[0]) - spacing, down(b[1]) - spacing, up(b[2]) + spacing, up(b[3]) + spacing};
    if (obs.has_halo) {
      for (int axis : {0, 1}) {
        box[axis] = std::min(box[axis], down(obs.halo_um[axis]) - margin);
        box[axis + 2] = std::max(box[axis + 2], up(obs.halo_um[axis + 2]) + margin);
      }
    }
    obstacles.push_back(box);
  }

  auto& macros = result.macros;
  const auto ids = sequence(macros.size());
  std::array<std::vector<AxisWindow>, 2> axes;
  std::vector<Box> targets;
  for (const auto& m : macros) {
    const double x = m.x * dbu, y = m.y * dbu;
    if (!std::isfinite(x) || !std::isfinite(y)) {
      throw InfeasiblePlacement("Non-finite macro placement candidate");
    }
    targets.push_back({x, y, x + scaled(m.w), y + scaled(m.h)});
    for (int axis : {0, 1}) {
      const double size = scaled(axis ? m.h : m.w);
      if (size <= 0 || size != std::round(size)) {
        throw std::invalid_argument("Macro dimensions must be positive integer DBU");
      }
      auto length = static_cast<int64_t>(size);
      axes[axis].push_back({core[axis], core[axis + 2] - length, length, targets.back()[axis], {}, {}});
    }
  }
  // Preserve one separating axis for every pair, including diagonal neighbors.
  auto separation = [](const auto& a, const auto& b) {
    const Box gaps{b[0] - a[2], b[1] - a[3], a[0] - b[2], a[1] - b[3]};
    return std::max_element(gaps.begin(), gaps.end()) - gaps.begin();
  };
  for (int i : ids) {
    for (const auto& box : obstacles) {
      const int side = separation(targets[i], box);
      auto& w = axes[side % 2][i];
      if (side < 2) {
        w.hi = std::min(w.hi, box[side] - w.size);
      } else {
        w.lo = std::max(w.lo, box[side]);
      }
    }
    for (int j = 0; j < i; ++j) {
      const int side = separation(targets[i], targets[j]);
      const int axis = side % 2;
      const int u = side < 2 ? i : j, v = side < 2 ? j : i;
      if (targets[u][axis] >= targets[v][axis]) {
        throw InfeasiblePlacement("Overlapping macro targets");
      }
      axes[axis][u].successors.push_back(v);
      axes[axis][v].predecessors.push_back(u);
    }
  }
  std::vector<DbuBox> bodies(macros.size());
  auto pitchDbu = [&](double um) {
    const double pitch = scaled(um);
    if (pitch != std::round(pitch) || pitch <= 0 || pitch > INT32_MAX) {
      throw std::invalid_argument("Site and row pitches must be positive integer DBU");
    }
    return static_cast<int64_t>(pitch);
  };
  const int64_t row = pitchDbu(opts.row_height_um);
  for (int axis : {0, 1}) {
    const int64_t pitch = axis ? row : pitchDbu(opts.site_width_um);
    const auto aligned = alignedGrid(grid, core[axis], pitch);
    const double mid = 0.5 * (core[axis] + core[axis + 2]);
    placeAxis(axes[axis], aligned, {0, grid}, spacing, mid, bodies, axis);
  }

  auto clear
      = [](const DbuBox& a, const DbuBox& b, int64_t gap) { return a[2] + gap <= b[0] || b[2] + gap <= a[0] || a[3] + gap <= b[1] || b[3] + gap <= a[1]; };
  result.coordinates_dbu.clear();
  result.row_aligned_count = 0;
  for (int i : ids) {
    const auto& b = bodies[i];
    if (b[0] % grid || b[1] % grid || b[0] < core[0] || b[1] < core[1] || b[2] > core[2] || b[3] > core[3] || b[0] < INT32_MIN || b[1] < INT32_MIN
        || b[2] > INT32_MAX || b[3] > INT32_MAX || std::any_of(obstacles.begin(), obstacles.end(), [&](const auto& k) { return !clear(b, k, 0); })
        || std::any_of(bodies.begin(), bodies.begin() + i, [&](const auto& other) { return !clear(b, other, spacing); })) {
      throw InfeasiblePlacement("Illegal integer DBU macro geometry");
    }
    result.coordinates_dbu.push_back({static_cast<int32_t>(b[0]), static_cast<int32_t>(b[1])});
    result.row_aligned_count += (b[1] - core[1]) % row == 0;
    macros[i].x = static_cast<double>(b[0]) / dbu;
    macros[i].y = static_cast<double>(b[1]) / dbu;
  }
}
}  // namespace

void validatePlacementInputs(const Macros& macros, const DrcAwareOptions& opts)
{
  auto valid = [](double x) { return std::isfinite(x) && x >= 0; };
  auto validBox = [](const Box& b) { return std::all_of(b.begin(), b.end(), [](double x) { return std::isfinite(x); }) && b[2] > b[0] && b[3] > b[1]; };
  if (macros.empty() || !validBox(opts.core_um) || (opts.has_die && !validBox(opts.die_um)) || !valid(opts.row_height_um) || !opts.row_height_um
      || !valid(opts.site_width_um) || !opts.site_width_um || !valid(opts.spacing_um) || !valid(opts.halo_um) || !valid(opts.pin_halo_um)
      || !valid(opts.edge_inset_um) || !valid(opts.h_tracks_per_um.value_or(0)) || !valid(opts.v_tracks_per_um.value_or(0)) || opts.grid.dbu_per_um <= 0
      || opts.grid.manufacturing_grid_dbu <= 0) {
    throw std::invalid_argument("Invalid macro placement inputs");
  }
  for (const auto& m : macros) {
    if (!std::isfinite(m.x) || !std::isfinite(m.y) || !valid(m.w) || !m.w || !valid(m.h) || !m.h || !valid(m.over_h_tracks_per_um)
        || !valid(m.over_v_tracks_per_um)) {
      throw std::invalid_argument("Invalid macro dimensions, coordinates or capacity");
    }
  }
  for (const auto& obs : opts.fixed_obstacles) {
    if (!validBox(obs.body_um) || (obs.has_halo && !validBox(obs.halo_um))) {
      throw std::invalid_argument("Invalid fixed macro bounds");
    }
  }
}

void finishPlacement(DrcAwareResult& result, const DrcAwareOptions& opts)
{
  result.used_spacing_um = opts.spacing_um;
  legalizeDbu(result, opts);
}

using Layouts = std::vector<Layout>;

namespace {
template <typename Fn>
void forEachBlockingOverlap(const Layout& layout, const Macros& macros, int idx, Point pos, bool along_x, Fn&& fn)
{
  const auto& item = macros[idx];
  const double face = along_x ? pos.first + item.w : pos.second + item.h;
  const double start = along_x ? pos.second : pos.first;
  const double length = along_x ? item.h : item.w;
  const double end = start + length;
  if (length <= kEps) {
    return;
  }
  for (const auto& [other, xy] : layout.positions) {
    if (idx == other || (along_x ? xy.first : xy.second) < face - kEps) {
      continue;
    }
    const double other_start = along_x ? xy.second : xy.first;
    const double other_end = other_start + (along_x ? macros[other].h : macros[other].w);
    const double overlap = std::min(end, other_end) - std::max(start, other_start);
    if (overlap > 0.0) {
      fn(other, overlap / length);
    }
  }
}
}  // namespace

EscapeMetrics escapeScore(const Layout& layout, const Macros& macros)
{
  const bool has_pins = std::any_of(layout.positions.begin(), layout.positions.end(), [&](const auto& entry) { return macros[entry.first].pin_count > 0; });
  EscapeMetrics score;
  score.height = layout.height;
  double weighted = 0, weight_sum = 0;
  for (const auto& [idx, pos] : layout.positions) {
    const auto& item = macros[idx];
    const bool along_x = item.pin_side == "left" || item.pin_side == "right";
    double obstruction = 0;
    forEachBlockingOverlap(layout, macros, idx, pos, along_x, [&](int, double frac) { obstruction += frac; });
    const double weight = has_pins ? static_cast<double>(std::max(0, item.pin_count)) : item.area();
    score.worst_obs = std::max(score.worst_obs, obstruction);
    weighted += weight * obstruction;
    weight_sum += weight;
  }
  score.weighted_obs = weight_sum > 0 ? weighted / weight_sum : 0;
  return score;
}

namespace {
double cornerEscapeExcess(const Layout& layout, const Macros& macros, std::optional<double> h_tracks, std::optional<double> v_tracks)
{
  if (!h_tracks && !v_tracks) {
    static std::once_flag warning;
    std::call_once(warning, [] { FPLOG.warn(Loc::current(), "Unknown routing capacities. Skipping corner escape penalty."); });
    return 0.0;
  }
  if (layout.positions.size() < 2 || layout.width <= kEps || layout.height <= kEps) {
    return 0.0;
  }
  double crossing_h = 0.0, crossing_v = 0.0;
  for (const auto& [idx, pos] : layout.positions) {
    const auto& item = macros[idx];
    if (item.pin_count <= 0) {
      continue;
    }
    const bool along_x = item.pin_side == "left" || item.pin_side == "right";
    const auto capacity = along_x ? h_tracks : v_tracks;
    if (!capacity) {
      continue;
    }
    const double axis_cap = *capacity;
    double blocked_layers = 0.0;
    forEachBlockingOverlap(layout, macros, idx, pos, along_x, [&](int other, double frac) {
      const double over_cap = along_x ? macros[other].over_h_tracks_per_um : macros[other].over_v_tracks_per_um;
      const double block_frac = axis_cap > kEps ? std::clamp(1.0 - over_cap / axis_cap, 0.0, 1.0) : 1.0;
      blocked_layers += frac * block_frac;
    });
    if (along_x) {
      crossing_h += item.pin_count * blocked_layers;
    } else {
      crossing_v += item.pin_count * blocked_layers;
    }
  }
  // Reserve half of gross directional tracks for PG, standard cells, and through-routing.
  constexpr double kUsableTrackFraction = 0.50;
  const double supply_h = kUsableTrackFraction * layout.height * h_tracks.value_or(0.0);
  const double supply_v = kUsableTrackFraction * layout.width * v_tracks.value_or(0.0);
  const double excess_h = crossing_h > supply_h ? (crossing_h - supply_h) / crossing_h : 0.0;
  const double excess_v = crossing_v > supply_v ? (crossing_v - supply_v) / crossing_v : 0.0;
  return excess_h + excess_v;
}

Layouts shapeCandidates(Layouts& layouts, const Macros& macros)
{
  std::map<Point, int> shapes;
  std::vector<std::array<double, 3>> scores;
  scores.reserve(layouts.size());
  for (int idx : sequence(layouts.size())) {
    const auto& layout = layouts[idx];
    scores.push_back(escapeScore(layout, macros).rank());
    const Point size{rounded(layout.width, 1e6), rounded(layout.height, 1e6)};
    auto [entry, added] = shapes.try_emplace(size, idx);
    if (!added && scores[idx] < scores[entry->second]) {
      entry->second = idx;
    }
  }
  Ids unique, frontier, chosen;
  double min_height = INFINITY;
  for (const auto& [size, idx] : shapes) {
    unique.push_back(idx);
    if (size.second < min_height - kEps) {
      frontier.push_back(idx);
      min_height = size.second;
    }
  }
  if (frontier.empty()) {
    return {};
  }
  auto add = [&](int idx) {
    if (chosen.size() < 16 && std::find(chosen.begin(), chosen.end(), idx) == chosen.end()) {
      chosen.push_back(idx);
    }
  };
  add(minimumBy(frontier, [&](int idx) { return shapeScore(layouts[idx]); }));
  add(frontier.front());
  add(frontier.back());
  auto rank = [&](int idx) { return std::pair{scores[idx], shapeScore(layouts[idx])}; };
  sortBy(unique, rank);
  for (size_t i = 0; i < std::min<size_t>(2, unique.size()); ++i) {
    add(unique[i]);
  }
  sortBy(frontier, rank);
  for (int idx : frontier) {
    add(idx);
  }
  Layouts result;
  for (int idx : chosen) {
    result.push_back(std::move(layouts[idx]));
  }
  return result;
}
}  // namespace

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
  double smallest = INFINITY, largest = 0, total = 0, total_pins = 0;
  for (auto& group : groups) {
    smallest = std::min(smallest, group.area);
    largest = std::max(largest, group.area);
    total += group.area;
    total_pins += group.pins;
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
  auto add = [&](const Ids& seed) {
    if (std::find(seeds.begin(), seeds.end(), seed) == seeds.end()) {
      seeds.push_back(seed);
    }
  };
  auto preference = [&](int idx, int corner) {
    auto [horizontal, vertical] = biases[idx];
    return rounded((corner % 2 ? horizontal : -horizontal) + (corner >= 2 ? vertical : -vertical), 1e4);
  };
  const Ids corners{0, 1, 2, 3};
  Ids seed(count);
  Box loads{};
  auto addGreedy = [&](auto weight_of) {
    loads.fill(0);
    sortBy(order, [&](int idx) { return std::tuple{-weight_of(idx), -groups[idx].area, groups[idx].module}; });
    for (int idx : order) {
      seed[idx] = minimumBy(corners, [&](int corner) { return Point{rounded(loads[corner] + weight_of(idx)), -preference(idx, corner)}; });
      loads[seed[idx]] += weight_of(idx);
    }
    add(seed);
  };
  auto addPinOffloads = [&](const std::vector<Ids>& bases, size_t max_seeds) {
    if (count <= 4 || total_pins <= 0) {
      return;
    }
    sortBy(order, [&](int idx) { return std::tuple{-groups[idx].pins, -groups[idx].area, idx}; });
    for (const auto& base : bases) {
      if (seeds.size() >= max_seeds) {
        return;
      }
      Box pin_loads{};
      for (int idx : order) {
        pin_loads[base[idx]] += groups[idx].pins;
      }
      const int busiest = std::max_element(pin_loads.begin(), pin_loads.end()) - pin_loads.begin();
      const double peak = pin_loads[busiest];
      size_t added = 0;
      for (int idx : order) {
        if (base[idx] != busiest || groups[idx].pins <= 0) {
          continue;
        }
        for (int corner : corners) {
          if (corner != busiest && pin_loads[corner] + groups[idx].pins < peak - kEps) {
            seed = base;
            seed[idx] = corner;
            const size_t before = seeds.size();
            add(seed);
            added += seeds.size() - before;
            if (added >= 6 || seeds.size() >= max_seeds) {
              break;
            }
          }
        }
        if (added >= 6 || seeds.size() >= max_seeds) {
          break;
        }
      }
    }
  };
  if (count <= 10) {
    double best = INFINITY;
    Ids assignment(count);
    auto visit = [&](auto&& self, int pos, int mask) -> void {
      if (pos == count) {
        double imbalance = spread(assignment);
        if (imbalance < best) {
          best = imbalance;
          std::erase_if(seeds, [&](auto& item) { return spread(item) > best + smallest + kEps; });
        }
        if (count <= 4 || imbalance <= best + smallest + kEps) {
          seeds.push_back(assignment);
        }
        return;
      }
      for (int corner = 0; corner < 4; ++corner) {
        if (!allow_empty_corners && count <= 4 && (mask & (1 << corner))) {
          continue;
        }
        assignment[pos] = corner;
        self(self, pos + 1, mask | (1 << corner));
      }
    };
    visit(visit, 0, 0);
    if (seeds.size() < 64) {
      const auto bases = seeds;
      if (count > 4 && total_pins > 0) {
        addGreedy([&](int idx) { return groups[idx].pins; });
      }
      addPinOffloads(bases, 64);
    }
    return seeds;
  }
  addGreedy([&](int idx) { return groups[idx].area; });
  if (total_pins > 0) {
    addGreedy([&](int idx) { return groups[idx].pins; });
  }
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
  for (const auto& base : bases) {
    const double limit = spread(base) + smallest + kEps;
    for (int idx = 0; idx < count && seeds.size() < 48; ++idx) {
      for (int corner : corners) {
        seed = base;
        seed[idx] = corner;
        if (spread(seed) <= limit) {
          add(seed);
        }
        if (seeds.size() >= 48) {
          break;
        }
      }
    }
  }
  addPinOffloads(bases, 64);
  return seeds;
}

double span(const Layout& layout, bool vertical)
{
  return vertical ? layout.height : layout.width;
}

void appendBlock(Layout& layout, const Layout& block, bool vertical, double gap)
{
  const double offset = layout.positions.empty() ? 0 : span(layout, vertical) + gap;
  const double x = vertical ? 0 : offset, y = vertical ? offset : 0;
  for (const auto& [idx, xy] : block.positions) {
    layout.positions.emplace(idx, Point{x + xy.first, y + xy.second});
  }
  layout.width = std::max(layout.width, x + block.width);
  layout.height = std::max(layout.height, y + block.height);
}

using GroupShapes = std::vector<const Layout*>;

GroupShapes fitBlocks(const Ids& ids, const std::vector<Layouts>& options, const Macros& macros, bool vertical, double limit, bool prefer_escape)
{
  GroupShapes blocks;
  blocks.reserve(ids.size());
  for (int idx : ids) {
    const Layout* best = nullptr;
    std::array<double, 3> best_score{};
    for (const auto& block : options[idx]) {
      if (span(block, vertical) > limit + kEps) {
        continue;
      }
      const auto score = prefer_escape ? escapeScore(block, macros).rank() : std::array{span(block, !vertical), span(block, vertical), 0.0};
      if (!best || score < best_score) {
        best = &block;
        best_score = score;
      }
    }
    if (!best) {
      return {};
    }
    blocks.push_back(best);
  }
  return blocks;
}

Layouts packStrips(const GroupShapes& blocks, bool vertical, double limit, double gap, const Macros& macros)
{
  Layouts strips;
  for (const auto* block : blocks) {
    if (span(*block, vertical) > limit + kEps) {
      return {};
    }
    auto strip
        = std::find_if(strips.begin(), strips.end(), [&](const Layout& item) { return span(item, vertical) + gap + span(*block, vertical) <= limit + kEps; });
    auto& target = strip == strips.end() ? strips.emplace_back() : *strip;
    appendBlock(target, *block, vertical, gap);
  }
  Layouts variants;
  auto stack = [&](const Ids& order) {
    auto& layout = variants.emplace_back();
    for (int idx : order) {
      appendBlock(layout, strips[idx], !vertical, gap);
    }
  };
  auto order = sequence(strips.size());
  if (vertical || strips.size() < 2) {
    stack(order);
    return variants;
  }
  std::vector<double> density(strips.size());
  for (int idx : order) {
    double pins = 0, area = 0;
    for (const auto& [mid, xy] : strips[idx].positions) {
      pins += std::max(0, macros[mid].pin_count);
      area += macros[mid].area();
    }
    density[idx] = pins / std::max(kEps, area);
  }
  sortBy(order, [&](int idx) { return Point{density[idx], -strips[idx].width}; });
  auto pyramid = order;
  sortBy(pyramid, [&](int idx) { return -strips[idx].width; });
  stack(order);
  if (pyramid != order) {
    stack(pyramid);
  }
  return variants;
}

Layouts cornerOptions(Ids ids, const Groups& groups, const Macros& macros, const std::vector<Layouts>& options, double width, double height, double spacing)
{
  if (ids.empty()) {
    return {Layout{}};
  }
  sortBy(ids, [&](int idx) { return -groups[idx].area; });
  Layouts variants;
  auto accept = [&](Layout&& layout) {
    if (!layout.positions.empty() && layout.width <= width + kEps && layout.height <= height + kEps) {
      variants.push_back(std::move(layout));
    }
  };
  if (ids.size() <= 4) {
    Layouts blocks;
    auto visit = [&](auto&& self) -> void {
      if (blocks.size() < ids.size()) {
        for (const auto& block : options[ids[blocks.size()]]) {
          blocks.push_back(block);
          self(self);
          blocks.pop_back();
        }
        return;
      }
      for (auto& layout : shelfLayouts(blocks, spacing)) {
        bool left = false, bottom = false;
        for (int mid : groups[ids.front()].indices) {
          auto xy = layout.positions.at(mid);
          left |= xy.first < kEps;
          bottom |= xy.second < kEps;
        }
        if (left && bottom) {
          accept(std::move(layout));
        }
      }
    };
    visit(visit);
  } else {
    for (bool vertical : {false, true}) {
      const double axis_limit = vertical ? height : width;
      for (double ratio : {0.35, 0.50, 0.70, 1.0}) {
        const double limit = axis_limit * ratio;
        const auto geom = fitBlocks(ids, options, macros, vertical, limit, false);
        const auto open = fitBlocks(ids, options, macros, vertical, limit, true);
        auto pack = [&](const GroupShapes& blocks) {
          for (auto& layout : packStrips(blocks, vertical, limit, spacing, macros)) {
            accept(std::move(layout));
          }
        };
        pack(geom);
        if (open != geom) {
          pack(open);
        }
      }
    }
  }
  return shapeCandidates(variants, macros);
}

struct CornerOption
{
  Layout layout;
  double escape_excess;
};

struct Solution
{
  double objective, relation, region, shape;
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
  for (const auto& group : groups) {
    options.push_back(groupLayout(group, macros, width, height, spacing));
    if (options.back().empty()) {
      return false;
    }
    weights.push_back(std::sqrt(group.area));
  }
  const double total = std::accumulate(weights.begin(), weights.end(), 0.);
  const double diag = std::max(kEps, std::hypot(width, height));
  std::map<Ids, std::vector<CornerOption>> cache;
  bool has_best = false;
  Solution best{};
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
    const double seed_cost = 0.35 * region;
    if (has_best && seed_cost >= best.objective + kEps) {
      continue;
    }
    std::array<const std::vector<CornerOption>*, 4> choices{};
    std::array<const Layout*, 4> layouts{};
    std::array<Box, 4> boxes;
    for (int corner = 0; corner < 4; ++corner) {
      auto [entry, added] = cache.try_emplace(subsets[corner]);
      if (added) {
        for (auto& layout : cornerOptions(subsets[corner], groups, macros, options, width, height, spacing)) {
          const double excess = cornerEscapeExcess(layout, macros, opts.h_tracks_per_um, opts.v_tracks_per_um);
          entry->second.push_back({std::move(layout), excess});
        }
      }
      choices[corner] = &entry->second;
    }
    auto visit = [&](auto&& self, int corner, double shape, double escape_excess) -> void {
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
        const double norm_dist = (distance / total) / diag;
        const double norm_rel = relation / total;
        const double objective = norm_dist + seed_cost + 0.15 * norm_rel + escape_excess;
        const auto rank = std::tuple{objective, norm_rel, region, shape};
        const auto best_rank = std::tuple{best.objective, best.relation, best.region, best.shape};
        if (!has_best || rank < best_rank) {
          has_best = true;
          best = Solution{objective, norm_rel, region, shape, seed, layouts, boxes};
        }
        return;
      }
      for (const auto& [layout, excess] : *choices[corner]) {
        if (has_best && seed_cost + escape_excess + excess >= best.objective + kEps) {
          continue;
        }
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
              add(corner % 2 ? k[0] - layout.width : k[2], bottom);
              add(left, corner >= 2 ? k[1] - layout.height : k[3]);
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
          self(self, corner + 1, shape + shapeScore(layout).first, escape_excess + excess);
        }
      }
    };
    visit(visit, 0, 0, 0);
  }
  if (!has_best) {
    return false;
  }
  assignment = best.assignment;
  result = macros;
  for (int idx : indices) {
    int corner = assignment[idx];
    for (int mid : groups[idx].indices) {
      auto& item = result[mid];
      auto xy = best.layouts[corner]->positions.at(mid);
      const auto& box = best.boxes[corner];
      item.x = corner % 2 ? box[2] - xy.first - item.w : box[0] + xy.first;
      item.y = corner >= 2 ? box[3] - xy.second - item.h : box[1] + xy.second;
      item.orient = orientMacroInward(item, opts.core_um, corner >= 2, corner % 2 == 1);
      item.group_hint = groups[idx].module;
    }
  }
  return checkGeometry(result, opts.core_um, spacing, keepouts);
}

}  // namespace

DrcAwareResult placeDrcAwareCornerGroups(const Macros& macros, const DrcAwareOptions& opts)
{
  validatePlacementInputs(macros, opts);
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
  const auto priors = extractPlacementPriors(macros, groups, opts.core_um);
  for (auto gap = center_gaps.begin(); gap != end; ++gap) {
    try {
      if (!solveFrame(macros, groups, seeds, biases, opts, *gap, placed, assignment)) {
        continue;
      }
      optimizeCornerGroupSlots(placed, groups, assignment, opts, priors);
      optimizeIntraGroupSlots(placed, groups, opts, priors);
      finishPlacement(result, opts);
      return result;
    } catch (const InfeasiblePlacement&) {
      continue;
    }
  }
  throw InfeasiblePlacement("No feasible corner placement");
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
              levels.insert(aligned ? snapRowUp(r[3], yl, opts.row_height_um) : r[3]);
            }
          }
          for (double y : levels) {
            if (y + item.h > yh + kEps) {
              break;
            }
            for (auto [ax, bx] : freeSpans(blocked, 0, xl, xh, y, y + item.h)) {
              if (bx - ax >= item.w - kEps) {
                item.x = snapRowNear(ax, xl, ax, bx - item.w, opts.site_width_um);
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
      item.x = xl + horizontal;
      item.y = yl + vertical;
      item.group_hint = group.module;
      item.orient = orientMacroInward(item, opts.core_um);
    }
  }
  finishPlacement(result, opts);
  return result;
}
}  // namespace ifp::mp
