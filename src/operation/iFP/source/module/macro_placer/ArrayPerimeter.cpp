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
#include <bit>

#include "Logger.hpp"
#include "MPPlacementUtil.hpp"

namespace ifp::mp {
namespace {
int ceilDiv(int count, int size)
{
  return (count + size - 1) / size;
}

double span(int count, double dimension, double gap)
{
  return count * dimension + (count - 1) * gap;
}

double bufferBandWidth(double row_height_um, double bank_height)
{
  return std::max(16.0 * row_height_um, std::min(30.0 * row_height_um, 0.85 * bank_height));
}

double bayVerticalEscapeRatio(const Rows& rows, const Macros& items, double bay_width, std::optional<double> v_tracks)
{
  if (rows.size() < 2 || !v_tracks || *v_tracks <= kEps) {
    return 0.0;
  }
  const double v_cap = *v_tracks;
  double buried_pins = 0.0;
  double worst = 0.0;
  for (size_t r = 1; r < rows.size(); ++r) {
    for (int mid : rows[r - 1]) {
      buried_pins += items[mid].pin_count;
    }
    if (buried_pins <= kEps) {
      continue;
    }
    double blocked_w = 0.0;
    double over_v = 0.0;
    bool unknown_v = false;
    for (int mid : rows[r]) {
      blocked_w += items[mid].w;
      over_v += items[mid].w * std::min(v_cap, items[mid].over_v_tracks_per_um);
      unknown_v |= items[mid].unknown_over_v;
    }
    if (unknown_v) {
      continue;
    }
    const double free_w = std::max(0.0, bay_width - blocked_w);
    const double supply_v = kUsableTrackFraction * (free_w * v_cap + over_v);
    if (supply_v <= kEps) {
      return INFINITY;
    }
    worst = std::max(worst, buried_pins / supply_v);
  }
  return worst;
}
}  // namespace

// Pack the same shelves used by die sizing and the dense-array placement fallback.
// The limit is the usable length along a shelf, excluding core-edge clearance.
Layout macroShelf(const std::vector<Point>& sizes, double limit, bool vertical, double spacing, const ArrayChannels& channels)
{
  auto along = [&](int i) { return vertical ? sizes[i].second : sizes[i].first; };
  auto across = [&](int i) { return vertical ? sizes[i].first : sizes[i].second; };
  auto order = sequence(sizes.size());
  sortBy(order, [&](int i) { return Point{-across(i), -along(i)}; });
  Layout layout;
  if (order.empty()) {
    return layout;
  }
  double widest = 0;
  for (int i : order) {
    widest = std::max(widest, along(i));
  }
  const auto row_pitch = channels.pitch(widest, spacing, vertical);
  const auto stack_pitch = channels.pitch(across(order.front()), spacing, !vertical);
  Rows shelves;
  double used = 0;
  for (int i : order) {
    const double w = along(i);
    if (w > limit + kEps) {
      layout.width = layout.height = INFINITY;
      return layout;
    }
    const int n = shelves.empty() ? 0 : shelves.back().size();
    if (n == 0 || used + w + row_pitch.gaps(n, n + 1) > limit + kEps) {
      shelves.emplace_back();
      used = 0;
    }
    shelves.back().push_back(i);
    used += w;
  }
  double depth = 0;
  for (int row : sequence(shelves.size())) {
    const auto& shelf = shelves[row];
    const double y = depth + stack_pitch.gaps(row, shelves.size());
    double length = 0;
    for (int col : sequence(shelf.size())) {
      const int i = shelf[col];
      const double x = length + row_pitch.gaps(col, shelf.size());
      layout.positions.emplace(i, vertical ? Point{y, x} : Point{x, y});
      length += along(i);
      layout.width = std::max(layout.width, x + along(i));
    }
    depth += across(shelf.front());
    layout.height = y + across(shelf.front());
  }
  if (vertical) {
    std::swap(layout.width, layout.height);
  }
  return layout;
}

ArrayPerimeter::ArrayPerimeter(const Macros& macros, const DrcAwareOptions& options)
    : original(macros),
      opts(options),
      spacing(opts.spacing_um),
      halo(opts.halo_um),
      xl(opts.core_um[0]),
      yl(opts.core_um[1]),
      xh(opts.core_um[2]),
      yh(opts.core_um[3]),
      width(xh - xl),
      height(yh - yl),
      avenue(2 * halo + 56.0 * opts.row_height_um),
      channels(macros.size() <= 4 && std::ranges::all_of(macros, [&](const auto& item) {
                 return std::max(item.w, item.h) <= options.buffer_reach_um.value_or(0);
               }) ? ArrayChannels{} : arrayChannels(options)),
      keepouts(obstacleKeepouts(options)),
      groups(buildMacroGroups(macros, opts.connectivity)),
      shared(effectiveShared(opts.connectivity)),
      priors(extractPlacementPriors(macros, groups, opts.core_um)),
      banks(groups.size()),
      extras(groups.size())
{
  for (int idx : sequence(groups.size())) {
    banks[idx] = independentArray(groups[idx], macros);
    if (banks[idx].empty()) {
      others.push_back(idx);
      continue;
    }
    arrays.push_back(idx);
    std::set<int> members(banks[idx].begin(), banks[idx].end());
    for (int mid : groups[idx].indices) {
      if (!members.contains(mid)) {
        extras[idx].push_back(mid);
      }
    }
  }
  sortBy(arrays, [&](int idx) {
    double area = 0;
    for (int mid : banks[idx]) {
      area += macros[mid].area();
    }
    return std::pair{-area, groups[idx].module};
  });
  for (int idx : arrays) {
    if (!extras[idx].empty()) {
      subs.push_back(idx);
    }
  }
}

double ArrayPerimeter::weight(const Ids& first, const Ids& second) const
{
  double total = 0;
  for (int lhs : first) {
    for (int rhs : second) {
      total += coupling(shared, original[lhs].name, original[rhs].name);
    }
  }
  return total;
}

Ids ArrayPerimeter::collect(const Ids& gids) const
{
  Ids result_ids;
  for (int idx : gids) {
    result_ids.insert(result_ids.end(), groups[idx].indices.begin(), groups[idx].indices.end());
  }
  return result_ids;
}

Ids ArrayPerimeter::chain(Ids ids) const
{
  sortBy(ids, [&](int idx) { return std::pair{original[idx].name, idx}; });
  if (shared.empty() || ids.size() <= 2) {
    return ids;
  }
  Ids ordered;
  while (!ids.empty()) {
    int next = minimumBy(ids, [&](int idx) {
      double score = 0;
      if (ordered.empty()) {
        for (int other : ids) {
          if (other != idx) {
            score += coupling(shared, original[idx].name, original[other].name);
          }
        }
      } else {
        score = coupling(shared, original[ordered.back()].name, original[idx].name);
      }
      return std::pair{-rounded(score, 1000), idx};
    });
    ordered.push_back(next);
    std::erase(ids, next);
  }
  return ordered;
}

Rows ArrayPerimeter::orderArrayIntoRows(const Ids& ids, int cols, bool split) const
{
  auto ordered = chain(ids);
  Ids sizes;
  int half = 0;
  for (int remaining = ordered.size(); remaining > 0; remaining -= cols) {
    sizes.push_back(std::min(cols, remaining));
    half += sizes.back() / 2;
  }
  Rows rows;
  auto first = ordered.begin(), second = first + half;
  for (int count : sizes) {
    if (split && sizes.size() >= 2) {
      rows.emplace_back(first, first + count / 2);
      first += count / 2;
      rows.back().insert(rows.back().end(), second, second + (count - count / 2));
      second += count - count / 2;
    } else {
      rows.emplace_back(first, first + count);
      first += count;
    }
  }
  return rows;
}

double ArrayPerimeter::deepArrayRowGap(int count, double bank_height, bool opposite_free) const
{
  // pickEdgeArrayYs adds the required live bands independently of the depth cap.
  if (count <= 1 || count > channels.pitch(bank_height, spacing, true).edge_limit) {
    return spacing;
  }
  // Single-edge arrays with an open opposite edge can use a deeper span while leaving ~2/3 core height open.
  constexpr double kDualEdgeRowBudget = 0.24;
  constexpr double kSingleEdgeRowBudget = 0.36;
  const double max_span = (opposite_free ? kSingleEdgeRowBudget : kDualEdgeRowBudget) * height;
  double maximum = (max_span - count * bank_height) / (count - 1);
  const double live_band = bufferBandWidth(opts.row_height_um, bank_height);
  const double desired = halo + std::max(halo, opts.pin_halo_um) + live_band;
  double target = std::min(maximum, desired);
  if (target <= spacing + kEps) {
    return spacing;
  }
  const double pitch = opts.row_height_um;
  double gap = std::ceil((bank_height + target - 1e-9) / pitch) * pitch - bank_height;
  if (span(count, bank_height, gap) > max_span + kEps) {
    gap = std::floor((bank_height + maximum + 1e-9) / pitch) * pitch - bank_height;
  }
  return gap >= spacing - kEps ? gap : target;
}

std::vector<double> ArrayPerimeter::pickEdgeArrayYs(int count, double bank_height, bool top, double gap) const
{
  const double row = opts.row_height_um;
  const auto pitch = channels.pitch(bank_height, gap, true);
  std::vector<double> coords(count);
  for (bool aligned : {true, false}) {
    const double outer = top ? (aligned ? snapRowDown(yh - bank_height, yl, row) : yh - bank_height) : yl;
    const auto grid = aligned ? pitch.aligned(row) : pitch;
    for (int r = 0; r < count; ++r) {
      coords[r] = outer + (top ? -1 : 1) * grid.offset(r, count);
    }
    if (std::min(coords.front(), coords.back()) >= yl - kEps && std::max(coords.front(), coords.back()) + bank_height <= yh + kEps) {
      return coords;
    }
  }
  throw InfeasiblePlacement("Array rows exceed the core");
}

Point ArrayPerimeter::edgeXSpan(double band_lo, double band_hi) const
{
  if (keepouts.empty()) {
    return {xl, xh};
  }
  return largestFreeSpan(keepouts, 0, xl, xh, band_lo, band_hi);
}

void ArrayPerimeter::placeHorizontalBay(const Rows& rows, const std::vector<double>& coords, bool top, bool align_right, bool split, bool spread)
{
  const auto& bank = items[rows.front().front()];
  const double bank_width = bank.w;
  const auto [low, high] = std::minmax_element(coords.begin(), coords.end());
  const auto [exl, exh] = edgeXSpan(*low, *high + bank.h);
  int cols = rows.front().size();
  const auto pitch = channels.pitch(bank_width, spacing, false);
  const double extra = pitch.span(cols) - span(cols, bank_width, spacing);
  double gap = spacing, slack = exh - exl - cols * bank_width - extra;
  if (slack < (cols - 1) * spacing - kEps) {
    throw InfeasiblePlacement("Array bay exceeds the free edge span");
  }
  if (spread && slack > (cols - 1) * spacing) {
    if (split) {
      gap = std::max(spacing, std::min({2.5 * spacing, slack / cols, (slack - spacing) / (cols - 2)}));
    } else if (cols > 1) {
      double max_gap = 2.0 * halo + bufferBandWidth(opts.row_height_um, bank.h);
      if (opts.v_tracks_per_um && *opts.v_tracks_per_um > kEps) {
        const double v_cap = *opts.v_tracks_per_um;
        int outer_col_pins = 0;
        for (size_t r = 0; r + 1 < rows.size(); ++r) {
          int row_max = 0;
          for (int mid : rows[r]) {
            row_max = std::max(row_max, items[mid].pin_count);
          }
          outer_col_pins += row_max;
        }
        const double over_v = bank.unknown_over_v ? 0.0 : std::min(v_cap, bank.over_v_tracks_per_um);
        const double net_pins = std::max(0.0, outer_col_pins - kUsableTrackFraction * bank.w * over_v);
        max_gap = std::max(max_gap, net_pins / (kUsableTrackFraction * v_cap));
      }
      max_gap = std::max(spacing, std::min(2.5 * spacing, max_gap));
      gap = std::clamp(slack / (cols - 1), spacing, max_gap);
    }
  }
  std::vector<double> positions(cols);
  int left_cols = split ? cols / 2 : (align_right ? 0 : cols);
  for (int col = 0; col < left_cols; ++col) {
    positions[col] = col ? positions[col - 1] + bank_width + std::max(gap, pitch.gapBefore(col)) : exl;
  }
  for (int col = cols - 1; col >= left_cols; --col) {
    positions[col] = (col == cols - 1 ? exh : positions[col + 1] - std::max(gap, pitch.gapBefore(col + 1))) - bank_width;
  }
  for (double& pos : positions) {
    pos = std::clamp(pos, exl, std::max(exl, exh - bank_width));
  }
  for (int row : sequence(rows.size())) {
    int count = rows[row].size();
    for (int pos = 0; pos < count; ++pos) {
      int col = pos + (align_right ? cols - count : 0);
      if (split) {
        bool inner = spread && count / 2 < cols / 2 && count - count / 2 < cols / 2;
        col = inner ? cols / 2 - count / 2 + pos : pos + (pos < count / 2 ? 0 : cols - count);
      }
      auto& item = items[rows[row][pos]];
      item.x = positions[col];
      item.y = coords[row];
      item.orient = orientMacroInward(item, opts.core_um, top);
    }
  }
}

bool ArrayPerimeter::chooseShapes(const ArrayPlan& plan, std::array<std::vector<BayShape>, 2>& shapes)
{
  auto depthOf = [&](int rows, double h) { return channels.pitch(h, spacing, true).span(rows); };
  auto widthOf = [&](int cols, double w) { return channels.pitch(w, spacing, false).span(cols); };
  const auto& bays = plan.bays;
  double max_height = (height - 2 * spacing) * (!bays[0].empty() && !bays[1].empty() ? 0.45 : 0.55);
  for (int top : {0, 1}) {
    const auto& edge = bays[top];
    shapes[top].assign(edge.size(), BayShape{});
    if (edge.empty()) {
      continue;
    }
    auto edgeWidth = [&](double depth) {
      auto [exl, exh] = edgeXSpan(top ? yh - depth : yl, top ? yh : yl + depth);
      return exh - exl;
    };
    auto choose = [&](const Ids& ids, double reserved, double other_depth) {
      int count = ids.size();
      const auto& bank = items[ids.front()];
      for (int rows = 1; rows <= count; ++rows) {
        int cols = ceilDiv(count, rows);
        const double depth = depthOf(rows, bank.h);
        if (depth > max_height + kEps) {
          break;
        }
        if (widthOf(cols, bank.w) + reserved <= edgeWidth(std::max(depth, other_depth)) + kEps) {
          return BayShape{rows, cols};
        }
      }
      return BayShape{};
    };
    const auto& first_ids = edge.front().ids;
    const auto& bank = items[first_ids.front()];
    double bank_width = bank.w;
    if (edge.size() == 1) {
      auto& shape = shapes[top][0];
      shape = choose(first_ids, 0, 0);
      if (!shape.rows) {
        return false;
      }
      const double available = edgeWidth(depthOf(shape.rows, bank.h));
      shape.split
          = shape.rows >= 2 && shape.cols >= 4 && shape.cols % 2 == 0 && available - widthOf(shape.cols, bank_width) + spacing >= avenue - kEps;
    } else {
      const auto& second_ids = edge.back().ids;
      std::optional<std::tuple<int, int, double>> best;
      for (int rows = 1; rows <= int(first_ids.size()); ++rows) {
        BayShape lhs{rows, ceilDiv(first_ids.size(), rows)};
        const double depth = depthOf(rows, bank.h);
        if (depth > max_height + kEps) {
          break;
        }
        const double used = widthOf(lhs.cols, bank_width);
        auto rhs = choose(second_ids, used + spacing, depth);
        if (!rhs.rows) {
          continue;
        }
        const auto& other = items[second_ids.front()];
        const double available = edgeWidth(std::max(depth, depthOf(rhs.rows, other.h)));
        double gap = available - used - widthOf(rhs.cols, other.w);
        if (gap < spacing - kEps) {
          continue;
        }
        auto score = std::tuple{std::max(lhs.rows, rhs.rows), lhs.rows + rhs.rows, -rounded(std::min(gap, avenue), 10)};
        if (!best || score < *best) {
          best = score;
          shapes[top][0] = lhs;
          shapes[top][1] = rhs;
        }
      }
      if (!best) {
        return false;
      }
    }
  }
  return true;
}

bool ArrayPerimeter::promoteWide(const Ids& targets, bool top, const Ids& opposing, Ids& spill, int& side)
{
  Sides wings;
  const int count = targets.size();
  int total = 0, tolerance = 2;
  for (int idx : targets) {
    int size = groups[idx].indices.size();
    total += size;
    tolerance = std::max(tolerance, size);
  }
  if (count == 1) {
    wings[0] = targets;
  } else if (count <= 12) {
    std::optional<std::tuple<int, int, double, int, Ids>> best;
    for (int mask = 1; mask < (1 << count); ++mask) {
      int size = std::popcount(unsigned(mask));
      if (size * 2 > count || (size * 2 == count && !(mask & 1))) {
        continue;
      }
      Sides trial;
      Ids indices;
      for (int pos = 0; pos < count; ++pos) {
        bool chosen = mask & (1 << pos);
        trial[!chosen].push_back(targets[pos]);
        if (chosen) {
          indices.push_back(pos);
        }
      }
      auto first = collect(trial[0]);
      int diff = std::abs(2 * int(first.size()) - total);
      auto score = std::tuple{std::max(0, diff - tolerance), diff > 2 ? diff : 0, rounded(weight(first, collect(trial[1]))), diff, indices};
      if (!best || score < *best) {
        best = score;
        wings = trial;
      }
    }
  } else {
    auto order = targets;
    sortBy(order, [&](int idx) { return -int(groups[idx].indices.size()); });
    std::set<int> first;
    int balance = 0;
    for (int idx : order) {
      double lhs = 0, rhs = 0;
      for (int other : targets) {
        if (other != idx) {
          (first.contains(other) ? lhs : rhs) += weight(groups[idx].indices, groups[other].indices);
        }
      }
      int size = groups[idx].indices.size();
      if ((balance <= 0 && lhs >= rhs) || -balance > tolerance) {
        first.insert(idx);
        balance += size;
      } else {
        balance -= size;
      }
    }
    for (int idx : targets) {
      wings[!first.contains(idx)].push_back(idx);
    }
  }
  auto pull = [&](const Ids& wing) {
    if (priors) {
      double sum = 0;
      for (int idx : wing) {
        sum += priors.raw[idx].first * groups[idx].indices.size();
      }
      return sum / std::max<size_t>(1, collect(wing).size());
    }
    auto [lhs, rhs] = preference(collect(wing), true);
    return lhs / std::max(kEps, lhs + rhs);
  };
  if (!wings[1].empty() && pull(wings[0]) > pull(wings[1])) {
    std::swap(wings[0], wings[1]);
  }
  const double bound = top ? walls[0].low : walls[0].high;

  struct Column
  {
    int group;
    Ids ids;
    double width, height, center;
    std::vector<double> coords;
  };

  auto pack = [&](int rows) {
    std::vector<Column> columns;
    Sides orders;
    double band_lo = yh, band_hi = yl, used_width = 0;
    for (int wing : {0, 1}) {
      for (int idx : wings[wing]) {
        auto ids = chain(groups[idx].indices);
        int pos = 0;
        for (int remaining = ceilDiv(ids.size(), rows); remaining > 0; --remaining) {
          int take = ceilDiv(int(ids.size()) - pos, remaining);
          Ids chunk(ids.begin() + pos, ids.begin() + pos + take);
          pos += take;
          auto& bank = items[chunk.front()];
          for (int mid : chunk) {
            if (std::abs(items[mid].w - bank.w) > 1e-3 || std::abs(items[mid].h - bank.h) > 1e-3) {
              return false;
            }
          }
          auto coords = pickEdgeArrayYs(take, bank.h, top, deepArrayRowGap(take, bank.h));
          if ((top ? coords.back() - bound : bound - (coords.back() + bank.h)) < spacing - kEps) {
            return false;
          }
          orders[wing].push_back(columns.size());
          used_width += bank.w;
          band_lo = std::min(band_lo, std::min(coords.front(), coords.back()));
          band_hi = std::max(band_hi, std::max(coords.front(), coords.back()) + bank.h);
          double center_y = std::accumulate(coords.begin(), coords.end(), 0.) / take + bank.h / 2;
          columns.push_back({idx, chunk, bank.w, bank.h, center_y, coords});
        }
      }
    }
    const auto [exl, exh] = edgeXSpan(band_lo, band_hi);
    int size = columns.size();
    double widest = 0;
    for (const auto& column : columns) {
      widest = std::max(widest, column.width);
    }
    const auto pitch = channels.pitch(widest, spacing, false);
    const double slack = exh - exl - used_width - (pitch.span(size) - span(size, widest, spacing));
    if (!size || slack < (size - 1) * spacing - kEps) {
      return false;
    }
    bool both = !orders[0].empty() && !orders[1].empty();
    double gap = spacing;
    if (both && size > 2) {
      gap = std::max(spacing, std::min({2.5 * spacing, slack / size, (slack - spacing) / (size - 2)}));
    } else if (size > 1) {
      gap = std::clamp(slack / (size - 1), spacing, 2.5 * spacing);
    }
    auto spill_ids = collect(spill);
    const double spill_width = std::accumulate(spill_ids.begin(), spill_ids.end(), 0., [&](double sum, int idx) { return sum + items[idx].w; });
    const double spill_offset
        = std::clamp(spill_ids.empty() ? 0.08 * width : spill_width / (2 * spill_ids.size()), std::min(spacing, 0.15 * width), 0.15 * width);
    std::vector<double> best_x;
    Point best{INFINITY, INFINITY};
    Ids lhs = orders[0];
    do {
      Ids rhs = orders[1];
      do {
        std::vector<double> xs(size);
        double cursor = exl;
        int index = 0;
        for (int pos : lhs) {
          xs[pos] = cursor;
          cursor += columns[pos].width + std::max(gap, pitch.gapBefore(++index));
        }
        cursor = exh;
        index = size;
        for (auto iter = rhs.rbegin(); iter != rhs.rend(); ++iter) {
          xs[*iter] = cursor - columns[*iter].width;
          cursor = xs[*iter] - std::max(gap, pitch.gapBefore(--index));
        }
        if (both && xs[rhs.front()] - xs[lhs.back()] - columns[lhs.back()].width < pitch.gapBefore(lhs.size()) - kEps) {
          continue;
        }
        double cost = 0, tie = 0;
        for (int pos = 0; pos < size; ++pos) {
          auto& col = columns[pos];
          double coord = xs[pos] + col.width / 2;
          auto connect = [&](double horizontal, double vertical, double strength) {
            cost += strength * (std::abs(coord - horizontal) + std::abs(col.center - vertical));
          };
          for (int other = pos + 1; other < size; ++other) {
            connect(xs[other] + columns[other].width / 2, columns[other].center, weight(col.ids, columns[other].ids));
          }
          for (int mid : col.ids) {
            for (int target : opposing) {
              connect(items[target].cx(), items[target].cy(), coupling(shared, items[mid].name, items[target].name));
            }
          }
          if (!spill.empty()) {
            connect(side ? xh - spill_offset : xl + spill_offset, (bound + (top ? yh : yl)) / 2, weight(col.ids, spill_ids));
          }
          if (priors) {
            tie += std::abs((coord - xl) / std::max(kEps, width) - priors.raw[col.group].first);
          }
        }
        Point score{rounded(cost, 10), rounded(tie, 1e4)};
        if (score < best) {
          best = score;
          best_x = xs;
        }
      } while (rhs.size() <= 4 && std::next_permutation(rhs.begin(), rhs.end()));
    } while (lhs.size() <= 4 && std::next_permutation(lhs.begin(), lhs.end()));
    if (best_x.empty()) {
      return false;
    }
    double inner = top ? yh : yl;
    for (int pos = 0; pos < size; ++pos) {
      auto& col = columns[pos];
      for (int row : sequence(col.ids.size())) {
        auto& item = items[col.ids[row]];
        item.x = best_x[pos];
        item.y = col.coords[row];
        item.orient = orientMacroInward(item, opts.core_um, top);
        inner = top ? std::min(inner, item.y) : std::max(inner, item.y + col.height);
      }
    }
    for (auto& wall : walls) {
      (top ? wall.high : wall.low) = inner;
    }
    return true;
  };
  if (pack(1) || pack(2)) {
    return true;
  }
  if (wings[0].empty() || wings[1].empty()) {
    return false;
  }
  double diff = weight(collect(wings[1]), opposing) - weight(collect(wings[0]), opposing);
  side = diff > 1e-3 || (std::abs(diff) <= 1e-3 && wings[1].size() >= wings[0].size());
  auto& donor = wings[side];
  auto keeper = collect(wings[1 - side]);
  sortBy(donor, [&](int idx) {
    auto& ids = groups[idx].indices;
    return std::tuple{-rounded(weight(ids, opposing)), rounded(weight(ids, keeper)), idx};
  });
  while (donor.size() > 1) {
    spill.push_back(donor.front());
    donor.erase(donor.begin());
    if (pack(2)) {
      return true;
    }
  }
  return false;
}

bool ArrayPerimeter::tryBays(const ArrayPlan& plan, BayEval* eval)
{
  const auto& bays = plan.bays;
  Sides edges;
  for (int edge : {0, 1}) {
    for (const auto& bay : bays[edge]) {
      edges[edge].push_back(bay.group);
    }
  }
  BayEval local_eval;
  result = {};
  items = original;
  placed.clear();
  walls.fill({yl, yh});
  result.strategy = plan.strategy;
  result.array_count = arrays.size();
  std::array<std::vector<BayShape>, 2> shapes;
  if (!chooseShapes(plan, shapes)) {
    return false;
  }
  // Wide peripherals can exceed side-wall clearance and need a horizontal bay.
  constexpr double kWidePeripheralSpanFactor = 11.25;
  const double width_limit = kWidePeripheralSpanFactor * (halo + 3.0 * opts.row_height_um);
  int wide = 0, promo = -1;
  for (int idx : collect(others)) {
    auto& item = items[idx];
    wide += item.w > width_limit && (item.pin_side.empty() || item.pin_side == "bottom" || item.pin_side == "top");
  }
  if (wide >= 4 && plan.overflow.empty() && subs.empty()) {
    for (int edge : {0, 1}) {
      if (bays[1 - edge].size() != 1) {
        continue;
      }
      if (bays[edge].empty() || (bays[edge].size() == 1 && shapes[edge][0].rows == 1 && shapes[1 - edge][0].rows >= 2)) {
        promo = edge;
      }
    }
  }
  const bool split_opposing = bays[0].size() == 1 && bays[1].size() == 1 && bays[0][0].group == bays[1][0].group;
  auto primary = [&](int edge) {
    bool single = bays[edge].size() == 1;
    bool opposite_free = bays[1 - edge].empty() && promo != (1 - edge);
    for (int pos : sequence(bays[edge].size())) {
      const auto& bay = bays[edge][pos];
      auto shape = shapes[edge][pos];
      auto rows = orderArrayIntoRows(bay.ids, shape.cols, shape.split);
      bool deep = single && rows.size() >= 3 && plan.overflow.empty();
      bool spread = deep || (split_opposing && rows.size() >= 2 && !shape.split && plan.overflow.empty());
      double bank_height = items[bay.ids.front()].h;
      auto coords = pickEdgeArrayYs(rows.size(), bank_height, edge, deep ? deepArrayRowGap(rows.size(), bank_height, opposite_free) : spacing);
      placeHorizontalBay(rows, coords, edge, single ? edge : pos, shape.split, spread);
      const auto [low_y, high_y] = std::minmax_element(coords.begin(), coords.end());
      const auto [exl, exh] = edgeXSpan(*low_y, *high_y + bank_height);
      const double ratio = bayVerticalEscapeRatio(rows, items, exh - exl, opts.v_tracks_per_um);
      local_eval.escape_ratio = std::max(local_eval.escape_ratio, ratio);
      if (single && opposite_free && plan.overflow.empty() && rows.size() >= 3 && bay.ids.size() >= 4 && ratio > 1.0 + kEps) {
        local_eval.split_eligible = true;
      }
      for (int side : {0, 1}) {
        if (single || side == pos) {
          if (edge) {
            walls[side].high = coords.back();
          } else {
            walls[side].low = coords.back() + bank_height;
          }
        }
      }
    }
  };
  for (int edge : {0, 1}) {
    if (edge != promo) {
      primary(edge);
    }
  }
  int spill_side = 0;
  Ids spill, targets;
  if (promo >= 0) {
    targets = edges[promo];
    targets.insert(targets.end(), others.begin(), others.end());
    if (!promoteWide(targets, promo, bays[1 - promo].front().ids, spill, spill_side)) {
      primary(promo);
      promo = -1;
    }
  }
  double bottom = std::max(walls[0].low, walls[1].low), top = std::min(walls[0].high, walls[1].high);
  if (top - bottom < spacing - kEps) {
    return false;
  }
  for (auto& wall : walls) {
    wall.open_bottom = bays[0].empty() && promo != 0;
    wall.open_top = bays[1].empty() && promo != 1;
  }
  for (int edge : {0, 1}) {
    for (const auto& bay : bays[edge]) {
      placed.insert(placed.end(), bay.ids.begin(), bay.ids.end());
    }
  }
  if (!keepouts.empty()) {
    double max_wall_w = 0;
    auto include = [&](const Ids& ids) {
      for (int idx : ids) {
        max_wall_w = std::max(max_wall_w, items[idx].w);
      }
    };
    include(collect(promo < 0 ? others : spill));
    for (int idx : subs) {
      include(extras[idx]);
    }
    for (int idx : plan.overflow) {
      include(banks[idx]);
    }
    trimWalls(max_wall_w);
  }
  std::array<int, 2> used{};
  for (int idx : plan.overflow) {
    auto [horizontal, vertical, total] = gravity(banks[idx]);
    double mid = (xl + xh) / 2;
    auto [lhs, rhs] = preference(banks[idx], true);
    int side = total > kEps && std::abs(horizontal - mid) > width * 0.03 ? horizontal > mid : (std::abs(lhs - rhs) > 1e-3 ? lhs > rhs : used[0] > used[1]);
    if (!placeWallArray(idx, side)) {
      side = 1 - side;
      if (!placeWallArray(idx, side)) {
        return false;
      }
    }
    ++used[side];
  }
  bool ok = true;
  if (promo < 0) {
    ok = distribute(edges);
  } else if (!spill.empty()) {
    for (int idx : spill) {
      std::erase(targets, idx);
    }
    auto horizontal = collect(targets);
    sortBy(spill, [&](int idx) {
      auto& ids = groups[idx].indices;
      double score = weight(ids, placed) - weight(ids, horizontal);
      return std::pair{rounded(promo ? -score : score), idx};
    });
    Blocks blocks;
    for (int idx : spill) {
      for (auto& block : buildBlocks(idx, groups[idx].indices, promo)) {
        blocks.push_back(block);
      }
    }
    double extent = (blocks.size() + 1) * 5 * spacing;
    for (auto& block : blocks) {
      extent += blockHeight(block);
    }
    auto& wall = walls[spill_side];
    if (wall.high - wall.low > extent + spacing) {
      if (promo) {
        wall.low = wall.high - extent;
      } else {
        wall.high = wall.low + extent;
      }
    }
    ok = placeBlocks(blocks, spill_side);
  }
  if (!ok && (edges[0].empty() || edges[1].empty()) && plan.overflow.empty()) {
    Ids remaining = collect(others);
    for (int idx : subs) {
      remaining.insert(remaining.end(), extras[idx].begin(), extras[idx].end());
    }
    auto sub = opts;
    sub.core_um[1] = edges[0].empty() ? yl : snapRowUp(bottom + spacing, yl, opts.row_height_um);
    sub.core_um[3] = edges[1].empty() ? yh : top - spacing;
    if (remaining.empty() || sub.core_um[3] - sub.core_um[1] <= 2 * spacing) {
      return false;
    }
    Macros subset;
    for (int idx : remaining) {
      subset.push_back(items[idx]);
    }
    auto hybrid = placeDrcAwareCornerGroups(subset, sub);
    for (int pos : sequence(remaining.size())) {
      auto& item = items[remaining[pos]];
      auto& slot = hybrid.macros[pos];
      item.copySlot(slot);
    }
    result.strategy = "k_array_subframe_hybrid";
  } else if (!ok) {
    return false;
  }
  optimizeIntraGroupSlots(items, groups, opts, priors);
  if (!checkGeometry(items, opts.core_um, spacing, keepouts)) {
    return false;
  }
  if (eval) {
    *eval = local_eval;
  }
  return true;
}

bool ArrayPerimeter::tryShelf(const Layout& layout, double x, double y)
{
  result = {};
  result.strategy = "buffered_shelf";
  result.array_count = arrays.size();
  items = original;
  for (const auto& [idx, pos] : layout.positions) {
    auto& item = items[idx];
    item.x = x + pos.first;
    item.y = y + pos.second;
    item.orient = orientMacroInward(item, opts.core_um);
  }
  return checkGeometry(items, opts.core_um, spacing, keepouts);
}

DrcAwareResult ArrayPerimeter::place(bool allow_unbuffered)
{
  if (arrays.empty()) {
    return placeDrcAwareCornerGroups(original, opts);
  }
  auto finish = [&]() {
    for (auto& group : groups) {
      for (int idx : group.indices) {
        items[idx].group_hint = group.module;
      }
    }
    finishPlacement(result, opts);
    return true;
  };
  auto feasible = [&](auto&& attempt) {
    try {
      return attempt() && finish();
    } catch (const InfeasiblePlacement&) {
      return false;
    }
  };
  if (arrays.size() == 2 && opts.connectivity && feasible([&] { return selectDrcAwareDualArray(); })) {
    return result;
  }
  std::vector<ArrayPlan> plans;
  auto makeBays = [&](const Ids& gids) {
    std::vector<ArrayPlan::Bay> out;
    out.reserve(gids.size());
    for (int idx : gids) {
      out.push_back({idx, banks[idx]});
    }
    return out;
  };
  auto add = [&](Ids bottom, Ids top, const std::string& strategy, Ids overflow = Ids{}) {
    plans.push_back({{makeBays(bottom), makeBays(top)}, overflow, strategy});
  };
  auto pref = [&](int idx, bool horizontal = false) { return preference(banks[idx], horizontal); };
  auto ordered = [&](int first, int second, bool horizontal) {
    auto lhs = pref(first, horizontal), rhs = pref(second, horizontal);
    return lhs.first + rhs.second <= rhs.first + lhs.second;
  };
  int primary = arrays[0];
  auto [low, high] = pref(primary);
  if (arrays.size() == 1) {
    Ids bottom, top;
    (high <= low ? top : bottom).push_back(primary);
    add(bottom, top, "k_array_single_edge");
    add(top, bottom, "k_array_single_edge");
  } else {
    int second = arrays[1];
    if (arrays.size() == 3) {
      Ids pair{second, arrays[2]}, single{primary};
      if (!ordered(pair[0], pair[1], true)) {
        std::reverse(pair.begin(), pair.end());
      }
      if (low > high) {
        std::swap(single, pair);
      }
      add(single, pair, "k_array_shared_horizontal");
      add(pair, single, "k_array_shared_horizontal");
    } else if (arrays.size() == 4) {
      Ids perm = arrays;
      std::sort(perm.begin(), perm.end());
      std::tuple<double, double, Ids> best{INFINITY, 0, {}};
      do {
        double vertical = weight(banks[perm[0]], banks[perm[2]]) + weight(banks[perm[1]], banks[perm[3]]);
        double cost = pref(perm[0]).first + pref(perm[1]).first + pref(perm[2]).second + pref(perm[3]).second;
        best = std::min(best, std::tuple{-vertical, rounded(cost, 10), perm});
      } while (std::next_permutation(perm.begin(), perm.end()));
      auto& chosen = std::get<2>(best);
      add({chosen[0], chosen[1]}, {chosen[2], chosen[3]}, "k_array_shared_horizontal");
    }
    if (!ordered(primary, second, false)) {
      std::swap(primary, second);
    }
    if (arrays.size() == 2) {
      add({primary}, {second}, "k_array_dual_edge");
      add({second}, {primary}, "k_array_dual_edge");
    } else {
      add({primary}, {second}, "k_array_wall_overflow", Ids(arrays.begin() + 2, arrays.end()));
    }
  }
  for (auto& plan : plans) {
    BayEval eval;
    if (feasible([&] { return tryBays(plan, &eval); })) {
      if (arrays.size() == 1 && eval.split_eligible) {
        auto single_result = result;
        auto ordered = chain(banks[primary]);
        const int bottom_count = low < high ? (int(ordered.size()) + 1) / 2 : int(ordered.size()) / 2;
        ArrayPlan split_plan{
            {{
                {ArrayPlan::Bay{primary, Ids(ordered.begin(), ordered.begin() + bottom_count)}},
                {ArrayPlan::Bay{primary, Ids(ordered.begin() + bottom_count, ordered.end())}},
            }},
            {},
            "k_array_split_opposing",
        };
        BayEval split_eval;
        if (feasible([&] { return tryBays(split_plan, &split_eval); }) && split_eval.escape_ratio < eval.escape_ratio - kEps) {
          bool access_ok = true;
          if (opts.buffer_access && opts.buffer_reach_um && *opts.buffer_reach_um > kEps) {
            const auto single_access = evaluateBufferAccess(single_result.macros, *opts.buffer_access, *opts.buffer_reach_um, true);
            const auto split_access = evaluateBufferAccess(result.macros, *opts.buffer_access, *opts.buffer_reach_um, true);
            access_ok = (split_access.has_capacity || !single_access.has_capacity) && split_access.excess <= single_access.excess + kEps;
          }
          if (access_ok) {
            return result;
          }
        }
        result = std::move(single_result);
      }
      return result;
    }
  }
  // Dense arrays can occupy more than the perimeter depth budget. Try the same
  // two buffered shelf directions used to size the core before relaxing the bays.
  if (channels.reach > 0) {
    // Multi-group designs prefer hierarchy- and connectivity-aware corner packing when buffer access holds.
    std::optional<DrcAwareResult> corner_fallback;
    if (groups.size() > 1) {
      try {
        auto candidate = placeDrcAwareCornerGroups(original, opts);
        candidate.array_count = arrays.size();
        const auto access = opts.buffer_access ? evaluateBufferAccess(candidate.macros, *opts.buffer_access, channels.reach, true) : BufferAccessMetrics{};
        if (!opts.buffer_access || (access.has_capacity && access.violating_count == 0)) {
          return candidate;
        }
        corner_fallback = std::move(candidate);
      } catch (const InfeasiblePlacement&) {
      }
    }
    std::vector<Point> sizes;
    for (const auto& item : original) {
      sizes.emplace_back(item.w, item.h);
    }
    for (bool vertical : {false, true}) {
      const auto layout = macroShelf(sizes, vertical ? height : width, vertical, spacing, channels);
      if (layout.width > width + kEps || layout.height > height + kEps) {
        continue;
      }
      for (int corner = 0; corner < (keepouts.empty() ? 1 : 4); ++corner) {
        const double x = corner % 2 ? xh - layout.width : xl;
        const double y = corner >= 2 ? yh - layout.height : yl;
        if (feasible([&] { return tryShelf(layout, x, y); })) {
          return result;
        }
      }
    }
    if (!allow_unbuffered) {
      throw InfeasiblePlacement("Buffered arrays exceed the inset core");
    }
    if (groups.size() > 1) {
      if (corner_fallback) {
        return *corner_fallback;
      }
      throw InfeasiblePlacement("No feasible corner-group or buffered-shelf placement");
    }
  }
  auto fallback = placeDrcAwareCornerGroups(original, opts);
  fallback.array_count = arrays.size();
  return fallback;
}

DrcAwareResult placeDrcAware(const Macros& macros, const DrcAwareOptions& opts)
{
  validatePlacementInputs(macros, opts);
  const bool protect_pins = !opts.spacing_explicit && opts.pin_halo_um > kEps;
  const double min_spacing_floor = protect_pins ? std::max(opts.pin_halo_um, 2.0 * std::max(0.0, opts.halo_um)) : 0.0;
  std::vector<double> spacings{std::max(opts.spacing_um, min_spacing_floor)};
  if (!opts.spacing_explicit) {
    for (double next : {0.75 * opts.spacing_um, 2 * opts.halo_um, opts.halo_um, min_spacing_floor}) {
      if (next >= min_spacing_floor && next < spacings.back()) {
        spacings.push_back(next);
      }
    }
  }
  std::optional<DrcAwareOptions> inset_trial;
  Macros clamped_macros;
  if (opts.edge_inset_um > kEps) {
    // Snap the edge inset to whole sites and rows to preserve core grid alignment.
    auto inset = [&](double pitch) { return std::floor((opts.edge_inset_um + 1e-9) / pitch) * pitch; };
    const double inset_x = inset(opts.site_width_um), inset_y = inset(opts.row_height_um);
    const auto [xl, yl, xh, yh] = opts.core_um;
    auto shift = [&](double edge, double inset_um) {
      const double dbu = opts.grid.dbu_per_um;
      // Compute whole-row/site insets in integer DBU.
      return (edge * dbu + std::round(inset_um * dbu)) / dbu;
    };
    const Box inset_core{shift(xl, inset_x), shift(yl, inset_y), shift(xh, -inset_x), shift(yh, -inset_y)};
    const auto [left, bottom, right, top] = inset_core;
    auto fits = [&](const MPMacro& macro) { return macro.w <= right - left && macro.h <= top - bottom; };
    if ((inset_x > kEps || inset_y > kEps) && std::all_of(macros.begin(), macros.end(), fits)) {
      inset_trial = opts;
      inset_trial->core_um = inset_core;
      clamped_macros = macros;
      for (auto& macro : clamped_macros) {
        macro.x = std::clamp(macro.x, left, std::max(left, right - macro.w));
        macro.y = std::clamp(macro.y, bottom, std::max(bottom, top - macro.h));
      }
    }
  }

  auto trySpacings = [&](const std::vector<double>& candidates) -> std::optional<DrcAwareResult> {
    auto trial = opts;
    // Prefer perimeter or corner layouts at any permitted spacing over shelf placement.
    for (bool shelf : {false, true}) {
      for (double spacing : candidates) {
        if (!shelf && inset_trial) {
          inset_trial->spacing_um = spacing;
          try {
            return ArrayPerimeter(clamped_macros, *inset_trial).place(/*allow_unbuffered=*/false);
          } catch (const InfeasiblePlacement&) {
          }
        }
        trial.spacing_um = spacing;
        try {
          return shelf ? placeShelf(macros, trial) : ArrayPerimeter(macros, trial).place();
        } catch (const InfeasiblePlacement&) {
          continue;
        }
      }
    }
    return std::nullopt;
  };
  if (auto result = trySpacings(spacings)) {
    return std::move(*result);
  }
  if (protect_pins) {
    const double fallback = std::max(opts.halo_um, opts.row_height_um);
    FPLOG.warn(Loc::current(), "Core is too tight for the pin-escape spacing floor of ", min_spacing_floor,
               " um. Minimum fallback spacing is ", fallback, " um.");
    if (fallback < min_spacing_floor) {
      if (auto result = trySpacings({fallback})) {
        return std::move(*result);
      }
    }
  }
  throw InfeasiblePlacement("No feasible perimeter, corner or shelf placement at the permitted spacings");
}
}  // namespace ifp::mp
