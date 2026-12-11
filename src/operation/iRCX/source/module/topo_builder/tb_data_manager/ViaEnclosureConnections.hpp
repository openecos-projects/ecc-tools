// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <algorithm>
#include <compare>
#include <cstdint>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include "Net.hpp"

namespace ircx {
namespace via_enclosure {

using Interval = std::pair<int32_t, int32_t>;

struct Track
{
  int32_t layer;
  bool horizontal;
  int32_t transverse;

  auto operator<=>(const Track&) const = default;
};

struct WiderSpan
{
  bool operator()(const Interval& a, const Interval& b) const
  {
    const auto width_a = static_cast<int64_t>(a.second) - a.first;
    const auto width_b = static_cast<int64_t>(b.second) - b.first;
    return width_a == width_b ? a < b : width_a < width_b;
  }
};

struct Event
{
  int drawn_change = 0;
  std::vector<Interval> bridge_starts;
  std::vector<Interval> bridge_ends;
};

using ViaCenters = std::map<int32_t, Interval>;
using WidthGroups = std::map<Interval, ViaCenters>;
using TrackEvents = std::map<int32_t, Event>;

inline void collectEnclosure(std::map<Track, WidthGroups>& tracks, const GTLPointInt& center, const LayerShape& enclosure)
{
  namespace gtl = boost::polygon;
  if (enclosure.get_layer_idx() < 0) return;
  const auto& rect = enclosure.get_shape();
  const Interval x{gtl::xl(rect), gtl::xh(rect)}, y{gtl::yl(rect), gtl::yh(rect)};
  const int32_t cx = gtl::x(center), cy = gtl::y(center);
  if (cx <= x.first || cx >= x.second || cy <= y.first || cy >= y.second) return;

  for (bool horizontal : {false, true}) {
    const auto& axial = horizontal ? x : y;
    const auto& transverse = horizontal ? y : x;
    auto& centers = tracks[{enclosure.get_layer_idx(), horizontal, horizontal ? cy : cx}][transverse];
    const auto [it, inserted] = centers.emplace(horizontal ? cx : cy, axial);
    if (!inserted) {
      // Enclosures with the same transverse span and center already meet.
      it->second.first = std::min(it->second.first, axial.first);
      it->second.second = std::max(it->second.second, axial.second);
    }
  }
}

inline void collectBridges(TrackEvents& events, const Interval& transverse, const ViaCenters& centers)
{
  // Form connected components of the actual enclosures first. Enclosures in
  // this group have the same transverse span, so equal axial boundaries
  // share a conducting face. An enclosure may also reach past the next center.
  std::vector<std::pair<Interval, int32_t>> enclosures;
  enclosures.reserve(centers.size());
  for (const auto& [center, axial] : centers) enclosures.emplace_back(axial, center);
  std::sort(enclosures.begin(), enclosures.end());

  std::vector<int32_t> connected;
  auto addConnections = [&] {
    std::sort(connected.begin(), connected.end());
    for (std::size_t i = 1; i < connected.size(); ++i) {
      events[connected[i - 1]].bridge_starts.push_back(transverse);
      events[connected[i]].bridge_ends.push_back(transverse);
    }
    connected.clear();
  };
  int32_t covered_end = 0;
  for (const auto& [axial, center] : enclosures) {
    if (!connected.empty() && axial.first > covered_end) addConnections();
    covered_end = connected.empty() ? axial.second : std::max(covered_end, axial.second);
    connected.push_back(center);
  }
  addConnections();
}

inline Segment makeBridge(const Track& track, int32_t start, int32_t end, const Interval& transverse)
{
  Segment result;
  result.set_layer_idx(track.layer);
  if (track.horizontal) {
    result.set_start_point(GTLPointInt(start, track.transverse));
    result.set_end_point(GTLPointInt(end, track.transverse));
    result.set_shape(GTLRectInt(start, transverse.first, end, transverse.second));
  } else {
    result.set_start_point(GTLPointInt(track.transverse, start));
    result.set_end_point(GTLPointInt(track.transverse, end));
    result.set_shape(GTLRectInt(transverse.first, start, transverse.second, end));
  }
  return result;
}

}  // namespace via_enclosure

// The routing-layer enclosures of separate cuts can provide a conducting path
// even when there is no explicit wire between their centers.
inline std::vector<Segment> buildViaEnclosureConnections(Net& net)
{
  using namespace via_enclosure;
  namespace gtl = boost::polygon;
  std::map<Track, WidthGroups> tracks;
  for (auto& via : net.get_via_list()) {
    collectEnclosure(tracks, via.get_point(), via.get_bottom_layer_shape());
    collectEnclosure(tracks, via.get_point(), via.get_top_layer_shape());
  }

  std::map<Track, TrackEvents> bridge_tracks;
  for (const auto& [track, groups] : tracks) {
    TrackEvents events;
    for (const auto& [transverse, centers] : groups) {
      if (centers.size() > 1) collectBridges(events, transverse, centers);
    }
    if (!events.empty()) bridge_tracks.emplace(track, std::move(events));
  }
  if (bridge_tracks.empty()) return {};

  for (auto& segment : net.get_segment_list()) {
    const auto& start = segment.get_start_point();
    const auto& end = segment.get_end_point();
    const bool horizontal = gtl::y(start) == gtl::y(end);
    if (!horizontal && gtl::x(start) != gtl::x(end)) continue;
    const int32_t a = horizontal ? gtl::x(start) : gtl::y(start);
    const int32_t b = horizontal ? gtl::x(end) : gtl::y(end);
    if (a == b) continue;
    const auto found = bridge_tracks.find({segment.get_layer_idx(), horizontal, horizontal ? gtl::y(start) : gtl::x(start)});
    if (found == bridge_tracks.end()) continue;
    ++found->second[std::min(a, b)].drawn_change;
    --found->second[std::max(a, b)].drawn_change;
  }

  // Emit only the uncovered runs. Several overlapping enclosure pairs can
  // describe the same metal, so choose one supported span for each run.
  std::vector<Segment> result;
  for (const auto& [track, events] : bridge_tracks) {
    std::multiset<Interval, WiderSpan> active_bridges;
    int drawn = 0;
    std::optional<int32_t> previous;
    for (const auto& [coord, event] : events) {
      if (previous && drawn == 0 && !active_bridges.empty()) result.push_back(makeBridge(track, *previous, coord, *active_bridges.rbegin()));
      for (const auto& span : event.bridge_ends) active_bridges.erase(active_bridges.find(span));
      active_bridges.insert(event.bridge_starts.begin(), event.bridge_starts.end());
      drawn += event.drawn_change;
      previous = coord;
    }
  }
  return result;
}

}  // namespace ircx
