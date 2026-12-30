// SPDX-License-Identifier: MulanPSL-2.0
#include "LayoutMetal.hpp"
#include "ircx/process/Evaluator.hpp"

#include <algorithm>
#include <boost/icl/interval_set.hpp>
#include <cmath>
#include <deque>
#include <limits>
#include <map>
#include <set>

namespace ircx {
namespace {
using Rectangle = gtl::rectangle_data<double>;
using Mask = gtl::polygon_90_set_data<double>;
using Point = gtl::point_data<double>;
using Range = std::pair<double, double>;

struct WallRun
{
  double start, end, moved;
};
using WallMap = std::map<double, std::vector<WallRun>>;

using Section = boost::icl::interval_set<double>;
using Interval = Section::interval_type;

// Only the changed metal bands and their immediate neighbors can acquire a
// different width or clearance. Keep each other wall open across this event.
void markSection(const Section& section, const Interval& change, std::set<double>& walls)
{
  auto it = section.lower_bound(change);
  if (it != section.begin()) --it;
  for (; it != section.end(); ++it) {
    walls.insert(it->lower());
    walls.insert(it->upper());
    if (it->lower() > change.upper()) break;
  }
}

process::Result<WallMap> measureWalls(const std::vector<Rectangle>& tiles, bool horizontal, const itf::Table2D& table)
{
  struct Event { Interval band; bool begin; };
  std::map<double, std::vector<Event>> events;
  for (const auto& rect : tiles) {
    const Range x{gtl::xl(rect), gtl::xh(rect)}, y{gtl::yl(rect), gtl::yh(rect)};
    const auto [lo, hi] = horizontal ? x : y;
    const auto [bottom, top] = horizontal ? y : x;
    const auto band = Interval::right_open(bottom, top);
    events[lo].push_back({band, true});
    events[hi].push_back({band, false});
  }

  WallMap walls;
  Section section;
  const double open = std::numeric_limits<double>::infinity();
  for (const auto& [position, changes] : events) {
    std::set<double> affected;
    for (const auto& change : changes) markSection(section, change.band, affected);
    for (const auto& change : changes)
      if (!change.begin) section -= change.band;
    for (const auto& change : changes)
      if (change.begin) section += change.band;
    for (const auto& change : changes) markSection(section, change.band, affected);
    for (double coordinate : affected) {
      auto& runs = walls[coordinate];
      if (!runs.empty() && runs.back().end == open) runs.back().end = position;
      auto band = section.lower_bound(Interval::closed(coordinate, coordinate));
      const bool lower = band != section.end() && band->lower() == coordinate;
      if (!lower) {
        if (band == section.begin()) continue;
        --band;
        if (band->upper() != coordinate) continue;
      }
      const double width = band->upper() - band->lower();
      const double left_gap = band == section.begin() ? open : band->lower() - std::prev(band)->upper();
      const auto right = std::next(band);
      const double right_gap = right == section.end() ? open : right->lower() - band->upper();
      const auto left_etch = table.query(width, left_gap), right_etch = table.query(width, right_gap);
      if (!left_etch || !right_etch) return std::string("invalid etch table for metal density");
      const double low = band->lower() + *left_etch, high = band->upper() - *right_etch;
      if (!std::isfinite(low) || !std::isfinite(high) || low >= high)
        return std::string("collapsed fabricated metal in density geometry");
      const double moved = lower ? low : high;
      if (!runs.empty() && runs.back().end == position && runs.back().moved == moved)
        runs.back().end = open;
      else
        runs.push_back({position, open, moved});
    }
  }
  return walls;
}

struct MovedEdge
{
  bool horizontal;
  double start, fixed;
};

template <class Ring>
process::Result<void, std::string> moveContour(const Ring& ring, bool hole, const WallMap& horizontal, const WallMap& vertical, Mask& result)
{
  std::vector<Point> original(gtl::begin_points(ring), gtl::end_points(ring));
  if (original.size() > 1 && original.back() == original.front()) original.pop_back();
  std::vector<MovedEdge> edges;
  for (std::size_t i = 0; i < original.size(); ++i) {
    const auto a = original[i], b = original[(i + 1) % original.size()];
    if (a == b) continue;
    const bool h = a.y() == b.y();
    const double start = h ? a.x() : a.y(), end = h ? b.x() : b.y();
    const auto& walls = h ? horizontal : vertical;
    const auto side = walls.find(h ? a.y() : a.x());
    if (side == walls.end()) return std::string("missing metal density contour");
    const auto& runs = side->second;
    const auto [lo, hi] = std::minmax(start, end);
    const auto first = std::lower_bound(runs.begin(), runs.end(), lo, [](const WallRun& run, double point) { return run.end <= point; });
    const auto before = edges.size();
    double covered = lo;
    for (auto it = first; it != runs.end() && it->start < hi; ++it) {
      const double left = std::max(it->start, lo), right = std::min(it->end, hi);
      if (left != covered) return std::string("noncontiguous metal density contour");
      edges.push_back({h, start < end ? left : right, it->moved});
      covered = right;
    }
    if (covered != hi) return std::string("incomplete metal density contour");
    if (start > end) std::reverse(edges.begin() + before, edges.end());
  }
  // A compact Manhattan polygon alternates horizontal and vertical edges.
  // Two facing steps can move onto the same line, including across closure.
  auto collinear = [](const Point& a, const Point& b, const Point& c) {
    return (a.x() == b.x() && b.x() == c.x()) || (a.y() == b.y() && b.y() == c.y());
  };
  std::deque<Point> points;
  auto corner = [&](double x, double y) {
    const Point p{x, y};
    if (!points.empty() && points.back() == p) return;
    while (points.size() >= 2 && collinear(points[points.size() - 2], points.back(), p)) points.pop_back();
    if (points.empty() || points.back() != p) points.push_back(p);
  };
  for (std::size_t i = 0; i < edges.size(); ++i) {
    const auto& edge = edges[i];
    const auto& previous = edges[(i + edges.size() - 1) % edges.size()];
    if (edge.horizontal != previous.horizontal) {
      // Join the two displaced walls at their rectangular corner.
      corner(edge.horizontal ? previous.fixed : edge.fixed, edge.horizontal ? edge.fixed : previous.fixed);
    } else if (edge.fixed != previous.fixed) {
      // The neighboring width or gap changed part-way along the wall.
      corner(edge.horizontal ? edge.start : previous.fixed, edge.horizontal ? previous.fixed : edge.start);
      corner(edge.horizontal ? edge.start : edge.fixed, edge.horizontal ? edge.fixed : edge.start);
    }
  }
  while (points.size() >= 3) {
    if (collinear(points.back(), points.front(), points[1])) points.pop_front();
    else if (collinear(points[points.size() - 2], points.back(), points.front())) points.pop_back();
    else break;
  }
  if (points.size() < 4) return std::string("invalid fabricated metal contour");
  gtl::polygon_90_data<double> polygon;
  gtl::set_points(polygon, points.begin(), points.end());
  result.insert(polygon, hole);
  return {};
}

process::Result<Mask> etchMask(const Mask& mask, const itf::Table2D& table)
{
  std::vector<Rectangle> tiles;
  mask.get_rectangles(tiles);
  const auto horizontal = measureWalls(tiles, true, table);
  if (!horizontal) return horizontal.error;
  const auto vertical = measureWalls(tiles, false, table);
  if (!vertical) return vertical.error;
  std::vector<gtl::polygon_90_with_holes_data<double>> polygons;
  mask.get(polygons);
  // Density is the union of the displaced contours. Facing walls can cross
  // without making their shared area invalid or changing electrical connectivity.
  Mask result;
  for (const auto& polygon : polygons) {
    auto moved = moveContour(polygon, false, *horizontal, *vertical, result);
    if (!moved) return moved.error;
    for (auto hole = gtl::begin_holes(polygon); hole != gtl::end_holes(polygon); ++hole) {
      moved = moveContour(*hole, true, *horizontal, *vertical, result);
      if (!moved) return moved.error;
    }
  }
  return result;
}
}  // namespace

process::Result<MetalDensity> buildFabricatedMetalDensity(std::span<const DensityRect> metal, const itf::Conductor& conductor, itf::EffectDomain effect)
{
  if (effect != itf::EffectDomain::kResistance && effect != itf::EffectDomain::kCapacitance)
    return std::string("fabricated metal density requires one process domain");
  if (const auto* issue = process::findEvaluationIssue(conductor.evaluation_issues, effect))
    return "cannot evaluate density on " + conductor.name + ": " + issue->field + ": " + issue->message;
  const double scalar = conductor.etch + (effect == itf::EffectDomain::kResistance ? conductor.resistive_only_etch
                                                                                         : conductor.capacitive_only_etch);
  const auto& tables = conductor.etch_tables;
  if (metal.empty() || (scalar == 0 && tables.empty())) return MetalDensity::build(metal);
  Mask mask;
  for (const auto& r : metal) {
    if (!std::isfinite(r.x_min) || !std::isfinite(r.y_min) || !std::isfinite(r.x_max) || !std::isfinite(r.y_max)
        || r.x_min >= r.x_max || r.y_min >= r.y_max)
      return std::string("invalid drawn metal density rectangle");
    mask.insert(Rectangle(r.x_min, r.y_min, r.x_max, r.y_max));
  }
  for (const auto& table : tables) {
    if (table.effect != itf::EffectDomain::kBoth && table.effect != effect) continue;
    auto next = etchMask(mask, table.table);
    if (!next) return next.error;
    mask = std::move(*next);
  }
  if (!std::isfinite(scalar)) return std::string("invalid scalar etch for metal density");
  if (scalar > 0) mask.shrink(scalar, scalar, scalar, scalar);
  if (scalar < 0) mask.bloat(-scalar, -scalar, -scalar, -scalar);
  std::vector<Rectangle> tiles;
  mask.get_rectangles(tiles);
  std::vector<DensityRect> fabricated;
  fabricated.reserve(tiles.size());
  for (const auto& r : tiles) fabricated.push_back({gtl::xl(r), gtl::yl(r), gtl::xh(r), gtl::yh(r)});
  return MetalDensity::build(fabricated);
}
}  // namespace ircx
