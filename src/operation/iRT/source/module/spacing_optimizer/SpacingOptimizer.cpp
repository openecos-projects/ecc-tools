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
#include "SpacingOptimizer.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <exception>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <tuple>

#include <boost/geometry.hpp>
#include <boost/geometry/index/rtree.hpp>

#include "DRCEngine.hpp"
#include "DataManager.hpp"
#include "Monitor.hpp"
#include "RTInterface.hpp"
#include "Utility.hpp"
#include "../../../../../database/interaction/RT_DRC/ids.hpp"

namespace irt {
namespace {

using ViolationKey = std::tuple<ViolationType, bool, int32_t, int32_t, int32_t, int32_t, int32_t, std::set<int32_t>>;
using Violations = std::set<ViolationKey>;
using ViolationSignature = std::tuple<ViolationType, bool, int32_t, std::set<int32_t>>;

bool shouldSkipScopedPrecheck(size_t total_nets, size_t modified_nets)
{
  return total_nets > Database::kMegaScaleNetThreshold && modified_nets >= 1024;
}

ViolationSignature violationSignature(const ViolationKey& violation)
{
  const auto& [type, is_routing, layer, ll_x, ll_y, ur_x, ur_y, nets] = violation;
  return {type, is_routing, layer, nets};
}

std::set<ViolationSignature> frozenJitterSignatures(const Violations& after, const Violations& before)
{
  if (after.size() > before.size()) {
    return {};
  }

  std::map<ViolationSignature, size_t> before_sig_counts;
  std::map<ViolationSignature, size_t> after_sig_counts;
  for (const auto& violation : before) {
    ++before_sig_counts[violationSignature(violation)];
  }
  for (const auto& violation : after) {
    ++after_sig_counts[violationSignature(violation)];
  }

  std::set<ViolationSignature> signatures;
  for (const auto& [signature, after_count] : after_sig_counts) {
    const auto before_count = before_sig_counts.find(signature);
    if (before_count != before_sig_counts.end() && after_count <= before_count->second) {
      signatures.insert(signature);
    }
  }
  return signatures;
}

using Dbu = int64_t;
using Wire = Segment<LayerCoord>;
using Routes = std::map<int32_t, std::vector<Wire>>;
namespace bg = boost::geometry;
namespace bgi = boost::geometry::index;
// Keep geometry in integer DBU and use double for R-tree area calculations across the DBU range.
using Point = bg::model::point<double, 2, bg::cs::cartesian>;
using Box = bg::model::box<Point>;

struct Span
{
  Dbu lo;
  Dbu hi;
};

struct AxesRect
{
  Span parallel;
  Span cross;
};

struct LayerWire
{
  int32_t net;
  size_t index;
  const Wire* wire;
};

struct ViaAnchor
{
  int32_t net;
  Dbu track;
  Dbu pos;

  auto operator<=>(const ViaAnchor&) const = default;
};

struct LayerInput
{
  std::vector<LayerWire> wires;
  std::vector<ViaAnchor> via_anchors;
};

struct Metal
{
  AxesRect rect;
  int32_t net;
  Dbu spacing;
  bool couples;
  std::optional<Dbu> track;
  bool anchors;
  bool live = true;
};

struct Shift
{
  Span span;
  Dbu delta;
  double score;
};

struct Trunk
{
  int32_t net;
  Dbu track;
  Span span;
  std::vector<size_t> source_indices;
  std::vector<Dbu> vertices;
  bool has_overlap = false;
  std::vector<Span> stretches;
  std::vector<Shift> shifts;
  std::vector<size_t> live_stubs;
};

struct Prl
{
  Dbu one_pitch = 0;
  Dbu one_and_half = 0;
  Dbu long_ten = 0;
  Dbu long_twenty = 0;
};

template <typename Function>
void parallelFor(size_t count, const Function& function, int chunk = 256)
{
  std::exception_ptr error;
  std::mutex error_mutex;
#pragma omp parallel for schedule(dynamic, chunk) if (count > 1 && !omp_in_parallel())
  for (size_t i = 0; i < count; ++i) {
    try {
      function(i);
    } catch (...) {
      std::lock_guard lock(error_mutex);
      if (!error) {
        error = std::current_exception();
      }
    }
  }
  if (error) {
    std::rethrow_exception(error);
  }
}

struct Edit
{
  int32_t net;
  std::vector<size_t> source_indices;
  std::vector<Wire> replacement;
  std::vector<Shift> shifts;
};

Box box(const AxesRect& rect)
{
  return Box(Point(rect.parallel.lo, rect.cross.lo), Point(rect.parallel.hi, rect.cross.hi));
}

AxesRect grow(AxesRect rect, Dbu margin)
{
  return {{rect.parallel.lo - margin, rect.parallel.hi + margin}, {rect.cross.lo - margin, rect.cross.hi + margin}};
}

Span ordered(Dbu lhs, Dbu rhs)
{
  return {std::min(lhs, rhs), std::max(lhs, rhs)};
}

Span intersection(Span lhs, Span rhs)
{
  return {std::max(lhs.lo, rhs.lo), std::min(lhs.hi, rhs.hi)};
}

Dbu gap(Span lhs, Span rhs)
{
  return std::max(lhs.lo - rhs.hi, rhs.lo - lhs.hi);
}

bool clears(const AxesRect& lhs, const AxesRect& rhs, Dbu spacing)
{
  const Dbu separation = std::max(gap(lhs.parallel, rhs.parallel), gap(lhs.cross, rhs.cross));
  return separation >= spacing && (spacing > 0 || separation > 0);
}

std::vector<Span> subtract(Span span, std::vector<Span> blocked)
{
  std::ranges::sort(blocked, {}, &Span::lo);
  std::vector<Span> free;
  Dbu cursor = span.lo;
  for (Span cut : blocked) {
    if (cut.hi <= cursor || cut.lo >= span.hi) {
      continue;
    }
    if (cursor < cut.lo) {
      free.push_back({cursor, cut.lo});
    }
    cursor = std::max(cursor, cut.hi);
  }
  if (cursor < span.hi) {
    free.push_back({cursor, span.hi});
  }
  return free;
}

Dbu floorToGrid(Dbu value, Dbu grid)
{
  return value - (value % grid + grid) % grid;
}

struct CouplingEvent
{
  Dbu p;
  double gap;
  int profile;
  int side;
  bool begin;
};

struct Gain
{
  Span span;
  double reduction;
};

class LayerOptimizer
{
 public:
  LayerOptimizer(const SpacingLayerRule& rule, const SpacingOptimizerConfig& config, const LayerInput& input,
                 const std::vector<SpacingStaticObstacle>& obstacles)
      : _rule(rule),
        _config(config),
        _half_width((Dbu{rule.min_width} + 1) / 2),
        _spacing(std::max<Dbu>({0, rule.min_prl_spacing, rule.prl_spacing_for_width ? rule.prl_spacing_for_width(rule.min_width) : 0})),
        _corner(std::max<Dbu>({_spacing, rule.eol_spacing, rule.notch_spacing})),
        _keepout(std::max(Dbu{config.via_keepout_pitches} * rule.pitch, Dbu{2} * std::max(0, rule.eol_spacing) + rule.min_width)),
        _min_span(std::max<Dbu>(1, Dbu{config.min_shift_span_pitches} * rule.pitch)),
        _jog_gap(std::max(Dbu{config.min_jog_gap_pitches} * rule.pitch, 2 * _half_width + _corner)),
        _die(axes(rule.die_rect)),
        _query_spacing(_corner)
  {
    _metal.reserve(obstacles.size() + input.via_anchors.size());
    for (const auto& obstacle : obstacles) {
      const auto rect = axes(obstacle.rect);
      appendMetal({rect, obstacle.net_idx, std::max<Dbu>(_spacing, obstacle.required_spacing), obstacle.net_idx == -1, {}, true});
    }

    // Without enclosure rectangles, treat a via center as a keepout for other nets.
    for (const auto& [net, track, pos] : input.via_anchors) {
      appendMetal({grow({{pos, pos}, {track, track}}, _half_width), net, _spacing, false, {}, false});
    }

    buildTrunks(input.wires);
    _metal.reserve(_metal.size() + _trunks.size());
    for (auto& trunk : _trunks) {
      std::ranges::sort(trunk.source_indices);
      std::ranges::sort(trunk.vertices);
      trunk.vertices.erase(std::unique(trunk.vertices.begin(), trunk.vertices.end()), trunk.vertices.end());
      trunk.live_stubs.push_back(appendMetal(trackMetal(trunk.net, trunk.span, trunk.track)));
    }
    {
      std::vector<IndexValue> entries;
      entries.reserve(_metal.size());
      for (size_t id = 0; id < _metal.size(); ++id) {
        entries.emplace_back(box(_metal[id].rect), id);
      }
      _tree = decltype(_tree)(entries.begin(), entries.end());
    }
    parallelFor(_trunks.size(), [&](size_t i) {
      auto& trunk = _trunks[i];
      if (!trunk.has_overlap) {
        findStretches(trunk, input.via_anchors);
      }
    });
  }

  std::vector<Edit> optimize(const std::set<int32_t>& frozen, bool mega_scale, Dbu detection_distance)
  {
    if (!mega_scale || !optimizeStrips(frozen, detection_distance)) {
      optimizePasses(frozen);
    }

    std::vector<Edit> edits;
    for (auto& trunk : _trunks) {
      if (!trunk.shifts.empty()) {
        edits.push_back({trunk.net, std::move(trunk.source_indices), replacement(trunk), std::move(trunk.shifts)});
      }
    }
    return edits;
  }

  Prl measurePrl() const
  {
    const Dbu limit = Dbu{3} * _rule.pitch / 2;
    // Measure overlap on centerlines so wire endcaps affect clearance only.
    Dbu one_pitch = 0;
    Dbu one_and_half = 0;
    Dbu long_ten = 0;
    Dbu long_twenty = 0;
    std::exception_ptr error;
    std::mutex error_mutex;
#pragma omp parallel for schedule(dynamic, 256) reduction(+ : one_pitch, one_and_half, long_ten, long_twenty)
    for (size_t id = 0; id < _metal.size(); ++id) {
      const auto& wire = _metal[id];
      if (!wire.live || !wire.track) {
        continue;
      }
      const Dbu track = *wire.track;
      const Span span = centerSpan(wire);
      try {
        for (size_t other_id : query({span, {track, track + limit}})) {
          const auto& other = _metal[other_id];
          if (!other.track || other.net == wire.net || *other.track < track || (*other.track == track && other_id <= id)) {
            continue;
          }
          const Dbu distance = *other.track - track;
          const Span overlap = intersection(span, centerSpan(other));
          const Dbu length = overlap.hi - overlap.lo;
          if (length <= 0 || distance > limit) {
            continue;
          }
          one_and_half += length;
          if (distance <= _rule.pitch) {
            one_pitch += length;
            if (length >= Dbu{10} * _rule.pitch) {
              long_ten += length;
            }
            if (length >= Dbu{20} * _rule.pitch) {
              long_twenty += length;
            }
          }
        }
      } catch (...) {
        std::lock_guard lock(error_mutex);
        if (!error) {
          error = std::current_exception();
        }
      }
    }
    if (error) {
      std::rethrow_exception(error);
    }
    return {one_pitch, one_and_half, long_ten, long_twenty};
  }

 private:
  const SpacingLayerRule& _rule;
  const SpacingOptimizerConfig& _config;
  Dbu _half_width;
  Dbu _spacing;
  Dbu _corner;
  Dbu _keepout;
  Dbu _min_span;
  Dbu _jog_gap;
  AxesRect _die;
  Dbu _query_spacing;
  using IndexValue = std::pair<Box, size_t>;
  bgi::rtree<IndexValue, bgi::quadratic<16>> _tree;
  std::vector<Metal> _metal;
  std::vector<Trunk> _trunks;

  void optimizePasses(const std::set<int32_t>& frozen)
  {
    for (int32_t pass = 0; pass < _config.max_passes; ++pass) {
      std::vector<std::pair<Dbu, size_t>> order;
      {
        const Dbu limit = pass == 0 ? _rule.pitch : Dbu{3} * _rule.pitch / 2;
        std::vector<Dbu> lengths(_trunks.size(), 0);
        parallelFor(_trunks.size(), [&](size_t idx) {
          const auto& trunk = _trunks[idx];
          if (trunk.stretches.empty() || frozen.contains(trunk.net) || trunk.track % _rule.manufacture_grid != 0) {
            return;
          }
          Dbu length = 0;
          for (size_t stub : trunk.live_stubs) {
            length += coupledLength(centerSpan(_metal[stub]), trunk.track, trunk.net, limit);
          }
          lengths[idx] = length;
        });
        for (size_t idx = 0; idx < lengths.size(); ++idx) {
          if (lengths[idx] > 0) {
            order.emplace_back(-lengths[idx], idx);
          }
        }
      }
      std::ranges::sort(order);
      bool changed = false;
      for (const auto& [length, idx] : order) {
        changed |= shiftTrunk(_trunks[idx], pass > 0);
      }
      if (!changed && pass > 0) {
        break;
      }
    }
  }

  LayerOptimizer(const LayerOptimizer& source, AxesRect bounds, const std::vector<size_t>& owned)
      : _rule(source._rule),
        _config(source._config),
        _half_width(source._half_width),
        _spacing(source._spacing),
        _corner(source._corner),
        _keepout(source._keepout),
        _min_span(source._min_span),
        _jog_gap(source._jog_gap),
        _die(source._die),
        _query_spacing(source._query_spacing)
  {
    auto ids = source.query(bounds);
    std::ranges::sort(ids);
    _metal.reserve(ids.size());
    std::vector<IndexValue> entries;
    entries.reserve(ids.size());
    for (size_t id : ids) {
      const auto& metal = source._metal[id];
      entries.emplace_back(box(metal.rect), _metal.size());
      _metal.push_back(metal);
    }
    _tree = decltype(_tree)(entries.begin(), entries.end());

    // Only owned trunks can mutate this index. Other strips contribute read-only metal.
    _trunks.reserve(owned.size());
    for (size_t idx : owned) {
      auto& trunk = _trunks.emplace_back(source._trunks[idx]);
      for (size_t& stub : trunk.live_stubs) {
        const auto it = std::ranges::lower_bound(ids, stub);
        if (it == ids.end() || *it != stub) {
          throw std::logic_error("Spacing strip is missing an owned trunk");
        }
        stub = it - ids.begin();
      }
    }
  }

  bool optimizeStrips(const std::set<int32_t>& frozen, Dbu detection_distance)
  {
    const int threads = omp_get_max_threads();
    const auto cross = _die.cross;
    const Dbu span = cross.hi - cross.lo;
    const Dbu shift = (_config.enable_double_track ? 2 : 1) * Dbu{_rule.pitch};
    const Dbu coupling = std::max<Dbu>(2, _config.max_coupling_search_pitches) * _rule.pitch;
    // Cover both wire shifts, both wire half-widths, and the largest query radius.
    const Dbu halo = 1 + 2 * shift + 2 * _half_width + std::max(_query_spacing, coupling) + std::max<Dbu>(0, detection_distance);
    const Dbu width = std::max(4 * halo, span / (2 * Dbu{threads}));
    if (threads < 2 || span < width || _trunks.empty()) {
      return false;
    }
    const size_t count = (span + width - 1) / width;
    if (count < 2) {
      return false;
    }
    std::vector<std::vector<size_t>> owned(count);
    for (size_t i = 0; i < _trunks.size(); ++i) {
      const auto& trunk = _trunks[i];
      if (!trunk.stretches.empty() && !frozen.contains(trunk.net) && trunk.track % _rule.manufacture_grid == 0) {
        const size_t strip = std::clamp<Dbu>((trunk.track - cross.lo) / width, 0, count - 1);
        owned[strip].push_back(i);
      }
    }
    for (size_t color : {0, 1}) {
      std::vector<std::vector<std::pair<size_t, std::vector<Shift>>>> shifts(count);
      parallelFor((count + 1 - color) / 2,
                  [&](size_t i) {
                    const size_t strip = 2 * i + color;
                    if (owned[strip].empty()) {
                      return;
                    }
                    const Dbu lo = cross.lo + Dbu(strip) * width;
                    constexpr Dbu lower = std::numeric_limits<int32_t>::min();
                    constexpr Dbu upper = std::numeric_limits<int32_t>::max();
                    const Dbu bound_lo = strip == 0 ? std::min(lower, lo - halo) : lo - halo;
                    const Dbu bound_hi = strip + 1 == count ? std::max(upper, lo + width + halo) : lo + width + halo;
                    LayerOptimizer local(*this, {{lower - 2 * _half_width, upper + 2 * _half_width}, {bound_lo, bound_hi}}, owned[strip]);
                    local.optimizePasses(frozen);
                    for (size_t j = 0; j < local._trunks.size(); ++j) {
                      if (!local._trunks[j].shifts.empty()) {
                        shifts[strip].emplace_back(owned[strip][j], std::move(local._trunks[j].shifts));
                      }
                    }
                  },
                  1);

      // Publish edits after all readers finish so the next color indexes the updated geometry.
      for (auto& strip : shifts) {
        for (auto& [idx, changes] : strip) {
          auto& trunk = _trunks[idx];
          trunk.shifts = std::move(changes);
          for (const auto& shift : trunk.shifts) {
            addShiftMetal(trunk, shift);
          }
          replaceStubs(trunk);
        }
      }
    }
    return true;
  }

  std::pair<Dbu, Dbu> point(const LayerCoord& coord) const
  {
    return _rule.is_prefer_h ? std::pair<Dbu, Dbu>{coord.get_x(), coord.get_y()} : std::pair<Dbu, Dbu>{coord.get_y(), coord.get_x()};
  }

  LayerCoord coord(Dbu p, Dbu c) const { return _rule.is_prefer_h ? LayerCoord(p, c, _rule.layer_idx) : LayerCoord(c, p, _rule.layer_idx); }

  AxesRect axes(const PlanarRect& rect) const
  {
    const Span x{rect.get_ll_x(), rect.get_ur_x()};
    const Span y{rect.get_ll_y(), rect.get_ur_y()};
    return _rule.is_prefer_h ? AxesRect{x, y} : AxesRect{y, x};
  }

  void buildTrunks(const std::vector<LayerWire>& wires)
  {
    struct PreferredWire
    {
      int32_t net;
      Dbu track;
      Span span;
      size_t index;
    };
    std::vector<PreferredWire> preferred;
    preferred.reserve(wires.size());
    for (const auto& entry : wires) {
      const auto first = point(entry.wire->get_first());
      const auto second = point(entry.wire->get_second());
      const auto parallel = ordered(first.first, second.first);
      const auto cross = ordered(first.second, second.second);
      if (cross.lo == cross.hi && parallel.lo != parallel.hi) {
        preferred.push_back({entry.net, cross.lo, parallel, entry.index});
      } else {
        appendMetal({grow({parallel, cross}, _half_width), entry.net, _spacing, false, {}, true});
      }
    }

    std::vector<size_t> boundaries{0};
    for (size_t i = 1; i < preferred.size(); ++i) {
      if (i - boundaries.back() >= 16384 && preferred[i - 1].net != preferred[i].net) {
        boundaries.push_back(i);
      }
    }
    boundaries.push_back(preferred.size());
    parallelFor(
        boundaries.size() - 1,
        [&](size_t i) {
          std::sort(preferred.begin() + boundaries[i], preferred.begin() + boundaries[i + 1], [](const auto& lhs, const auto& rhs) {
            return std::tie(lhs.net, lhs.track, lhs.span.lo, lhs.span.hi, lhs.index) < std::tie(rhs.net, rhs.track, rhs.span.lo, rhs.span.hi, rhs.index);
          });
        },
        1);
    for (const auto& [net, track, span, index] : preferred) {
      if (_trunks.empty() || _trunks.back().net != net || _trunks.back().track != track || _trunks.back().span.hi < span.lo) {
        auto& trunk = _trunks.emplace_back();
        trunk.net = net;
        trunk.track = track;
        trunk.span = span;
      }
      auto& trunk = _trunks.back();
      trunk.has_overlap |= !trunk.source_indices.empty() && span.lo < trunk.span.hi;
      trunk.span.hi = std::max(trunk.span.hi, span.hi);
      trunk.source_indices.push_back(index);
      trunk.vertices.push_back(span.lo);
      trunk.vertices.push_back(span.hi);
    }
  }

  size_t appendMetal(Metal metal)
  {
    const size_t id = _metal.size();
    _query_spacing = std::max(_query_spacing, metal.spacing);
    _metal.push_back(metal);
    return id;
  }

  size_t addMetal(Metal metal)
  {
    const size_t id = appendMetal(metal);
    _tree.insert({box(metal.rect), id});
    return id;
  }

  Metal trackMetal(int32_t net, Span span, Dbu track) const { return {grow({span, {track, track}}, _half_width), net, _spacing, true, track, false}; }

  size_t addTrack(int32_t net, Span span, Dbu track) { return addMetal(trackMetal(net, span, track)); }

  Span centerSpan(const Metal& wire) const { return {wire.rect.parallel.lo + _half_width, wire.rect.parallel.hi - _half_width}; }

  std::vector<size_t> query(AxesRect rect) const
  {
    std::vector<size_t> ids;
    const auto bounds = box(rect);
    const auto end = _tree.qend();
    for (auto it = _tree.qbegin(bgi::intersects(bounds)); it != end; ++it) {
      ids.push_back(it->second);
    }
    return ids;
  }

  void findStretches(Trunk& trunk, const std::vector<ViaAnchor>& via_anchors) const
  {
    const Dbu c = trunk.track;
    const Span interior{trunk.span.lo + _keepout, trunk.span.hi - _keepout};
    if (interior.hi - interior.lo < _min_span) {
      return;
    }
    std::vector<Span> blocked;
    const auto end = via_anchors.end();
    auto it = std::lower_bound(via_anchors.begin(), end, ViaAnchor{trunk.net, c - _half_width, trunk.span.lo});
    while (it != end && it->net == trunk.net && it->track <= c + _half_width) {
      if (it->pos < trunk.span.lo) {
        it = std::lower_bound(it, end, ViaAnchor{trunk.net, it->track, trunk.span.lo});
      } else if (it->pos > trunk.span.hi) {
        it = std::lower_bound(it, end, ViaAnchor{trunk.net, it->track + 1, trunk.span.lo});
      } else {
        blocked.push_back({it->pos - _keepout, it->pos + _keepout});
        if (it->track == c) {
          trunk.vertices.push_back(it->pos);
        }
        ++it;
      }
    }
    for (size_t id : query(grow({trunk.span, {c, c}}, _half_width))) {
      const auto& metal = _metal[id];
      if (metal.net != trunk.net || (!metal.anchors && !metal.track) || ownStub(trunk, id)) {
        continue;
      }
      // Keep the whole contact footprint, including off-center pins and crossings.
      const Span contact = intersection(trunk.span, {metal.rect.parallel.lo - _half_width, metal.rect.parallel.hi + _half_width});
      blocked.push_back({contact.lo - _keepout, contact.hi + _keepout});
    }
    std::ranges::sort(trunk.vertices);
    trunk.vertices.erase(std::unique(trunk.vertices.begin(), trunk.vertices.end()), trunk.vertices.end());
    trunk.stretches = subtract(interior, std::move(blocked));
  }

  Dbu coupledLength(Span span, Dbu track, int32_t net, Dbu limit) const
  {
    std::vector<Span> overlaps;
    for (size_t id : query({span, {track - limit, track + limit}})) {
      const auto& metal = _metal[id];
      if (metal.net == net || !metal.couples) {
        continue;
      }
      const Span cross = metal.track ? Span{*metal.track, *metal.track} : metal.rect.cross;
      if (gap({track, track}, cross) > limit) {
        continue;
      }
      const Span overlap = intersection(span, metal.track ? centerSpan(metal) : metal.rect.parallel);
      if (overlap.lo < overlap.hi) {
        overlaps.push_back(overlap);
      }
    }
    std::ranges::sort(overlaps, {}, &Span::lo);
    Dbu length = 0;
    Dbu end = span.lo;
    for (Span span : overlaps) {
      length += std::max<Dbu>(0, span.hi - std::max(end, span.lo));
      end = std::max(end, span.hi);
    }
    return length;
  }

  void couplingEvents(std::vector<CouplingEvent>& events, Span span, Dbu track, int32_t net, int profile) const
  {
    const Dbu limit = Dbu{_config.max_coupling_search_pitches} * _rule.pitch;
    for (size_t id : query({span, {track - limit, track + limit}})) {
      const auto& metal = _metal[id];
      if (!metal.couples || metal.net == net) {
        continue;
      }
      const Span cross = metal.track ? Span{*metal.track, *metal.track} : metal.rect.cross;
      const Dbu distance = gap({track, track}, cross);
      const Span overlap = intersection(span, metal.track ? centerSpan(metal) : metal.rect.parallel);
      if (distance > limit || overlap.lo >= overlap.hi) {
        continue;
      }
      const double edge_gap = std::max<double>(_spacing, distance - _rule.min_width * (metal.track ? 1.0 : 0.5));
      // A stripe covering the centerline contributes on both sides.
      if (cross.lo <= track) {
        events.push_back({overlap.lo, edge_gap, profile, 0, true});
        events.push_back({overlap.hi, edge_gap, profile, 0, false});
      }
      if (cross.hi >= track) {
        events.push_back({overlap.lo, edge_gap, profile, 1, true});
        events.push_back({overlap.hi, edge_gap, profile, 1, false});
      }
    }
  }

  std::vector<Gain> couplingGain(Span span, Dbu track, Dbu delta, int32_t net) const
  {
    if (_spacing <= 0 || _config.max_coupling_search_pitches <= 0) {
      return {};
    }
    std::vector<CouplingEvent> events;
    couplingEvents(events, span, track, net, 0);
    couplingEvents(events, span, track + delta, net, 1);
    std::ranges::sort(events, {}, &CouplingEvent::p);
    std::multiset<double> active[2][2];
    const auto energy = [&](int profile) {
      double value = 0;
      for (const auto& side : active[profile]) {
        if (!side.empty()) {
          value += _spacing / *side.begin();
        }
      }
      return value;
    };
    std::vector<Gain> gain;
    Dbu cursor = span.lo;
    for (const auto& event : events) {
      if (cursor < event.p) {
        gain.push_back({{cursor, event.p}, energy(0) - energy(1)});
        cursor = event.p;
      }
      auto& side = active[event.profile][event.side];
      if (event.begin) {
        side.insert(event.gap);
      } else {
        side.erase(side.find(event.gap));
      }
    }
    return gain;
  }

  bool ownStub(const Trunk& trunk, size_t id) const { return std::binary_search(trunk.live_stubs.begin(), trunk.live_stubs.end(), id); }

  std::vector<Span> carve(const Trunk& trunk, Span span, Dbu delta) const
  {
    const Dbu c = trunk.track;
    const Dbu shifted = c + delta;
    const Span corridor = ordered(c, shifted);
    std::vector<Span> blocked;
    for (size_t id : query(grow({span, corridor}, _half_width + _query_spacing))) {
      if (ownStub(trunk, id)) {
        continue;
      }
      const auto& metal = _metal[id];
      const Dbu corner = std::max(_corner, metal.spacing);
      const Dbu cross_gap = gap(corridor, metal.rect.cross) - _half_width;
      if (cross_gap < corner || (corner == 0 && cross_gap == 0)) {
        const Dbu margin = _half_width + std::max<Dbu>(1, corner);
        blocked.push_back({metal.rect.parallel.lo - margin, metal.rect.parallel.hi + margin});
      }
    }
    return subtract(span, std::move(blocked));
  }

  bool clearPath(const Trunk& trunk, const Shift& shift) const
  {
    const Span s = shift.span;
    const Dbu c = trunk.track + shift.delta;
    const Span corridor = ordered(trunk.track, c);
    const AxesRect path[] = {grow({s, {c, c}}, _half_width), grow({{s.lo, s.lo}, corridor}, _half_width), grow({{s.hi, s.hi}, corridor}, _half_width)};
    for (size_t i = 0; i < std::size(path); ++i) {
      for (size_t id : query(grow(path[i], _query_spacing))) {
        if (ownStub(trunk, id)) {
          continue;
        }
        const auto& other = _metal[id];
        const Dbu spacing = i == 0 && other.net != trunk.net ? _spacing : _corner;
        if (!clears(path[i], other.rect, std::max(spacing, other.spacing))) {
          return false;
        }
      }
    }
    return true;
  }

  void addCandidates(std::vector<Shift>& candidates, const std::vector<Gain>& gain, Span free, Dbu delta) const
  {
    const Dbu grid = _rule.manufacture_grid;
    const auto first = std::partition_point(gain.begin(), gain.end(), [free](const Gain& piece) { return piece.span.hi <= free.lo; });
    std::vector<Span> coupled;
    for (auto it = first; it != gain.end() && it->span.lo < free.hi; ++it) {
      if (it->reduction <= 0) {
        continue;
      }
      const Span overlap = intersection(it->span, free);
      if (!coupled.empty() && overlap.lo == coupled.back().hi) {
        coupled.back().hi = overlap.hi;
      } else {
        coupled.push_back(overlap);
      }
    }

    const auto scoreSpan = [&](Span span) {
      span = {-floorToGrid(-span.lo, grid), floorToGrid(span.hi, grid)};
      if (span.hi - span.lo < _min_span) {
        return;
      }
      const auto start = std::partition_point(first, gain.end(), [span](const Gain& piece) { return piece.span.hi <= span.lo; });
      double score = -std::max(0.0, _config.jog_penalty_weight) * 2 * std::abs(delta);
      for (auto it = start; it != gain.end() && it->span.lo < span.hi; ++it) {
        const Span overlap = intersection(span, it->span);
        score += (overlap.hi - overlap.lo) * it->reduction;
      }
      if (score > 0) {
        candidates.push_back({span, delta, score});
      }
    };

    // Score bridge gaps as well as individual spans because gaps may trade coupling benefit for fewer jogs.
    for (size_t i = 0; i < coupled.size();) {
      const size_t start = i;
      scoreSpan(coupled[i++]);
      while (i < coupled.size() && coupled[i].lo - coupled[i - 1].hi < _jog_gap) {
        scoreSpan(coupled[i++]);
      }
      if (i > start + 1) {
        scoreSpan({coupled[start].lo, coupled[i - 1].hi});
      }
    }
  }

  bool shiftTrunk(Trunk& trunk, bool ripple)
  {
    const Dbu pitch = _rule.pitch;
    const Dbu grid = _rule.manufacture_grid;
    const Dbu half = floorToGrid(pitch / 2, grid);
    std::vector<Dbu> steps{pitch};
    if (_config.enable_half_track && half >= grid && ((2 * half == pitch) || half >= _rule.min_width)) {
      steps.push_back(half);
    }
    if (ripple && _config.enable_double_track) {
      steps.push_back(2 * pitch);
    }

    std::vector<Span> used;
    for (const auto& previous : trunk.shifts) {
      used.push_back({previous.span.lo - _jog_gap, previous.span.hi + _jog_gap});
    }
    std::vector<Shift> candidates;
    for (Dbu step : steps) {
      for (Dbu delta : {-step, step}) {
        const Dbu c = trunk.track + delta;
        const Dbu margin = _half_width + _spacing;
        if (c % grid != 0 || c <= _die.cross.lo + margin || c >= _die.cross.hi - margin) {
          continue;
        }
        for (Span stretch : trunk.stretches) {
          stretch = intersection(stretch, {_die.parallel.lo + margin, _die.parallel.hi - margin});
          for (Span unused : subtract(stretch, used)) {
            if (unused.hi - unused.lo < _min_span) {
              continue;
            }
            const auto gain = couplingGain(unused, trunk.track, delta, trunk.net);
            for (Span free : carve(trunk, unused, delta)) {
              addCandidates(candidates, gain, free, delta);
            }
          }
        }
      }
    }
    std::ranges::sort(candidates, [](const Shift& lhs, const Shift& rhs) {
      return std::tuple{-lhs.score, std::abs(lhs.delta), lhs.span.lo, lhs.span.hi, lhs.delta}
             < std::tuple{-rhs.score, std::abs(rhs.delta), rhs.span.lo, rhs.span.hi, rhs.delta};
    });

    std::map<Dbu, Dbu> occupied;
    for (const auto& shift : trunk.shifts) {
      occupied.emplace(shift.span.lo, shift.span.hi);
    }
    const size_t previous_count = trunk.shifts.size();
    for (const auto& candidate : candidates) {
      const Span span = candidate.span;
      const auto next = occupied.lower_bound(span.lo);
      if ((next != occupied.end() && span.hi + _jog_gap > next->first) || (next != occupied.begin() && std::prev(next)->second + _jog_gap > span.lo)
          || !clearPath(trunk, candidate)) {
        continue;
      }

      occupied.emplace(span.lo, span.hi);
      trunk.shifts.push_back(candidate);
      addShiftMetal(trunk, candidate);
    }
    if (previous_count == trunk.shifts.size()) {
      return false;
    }
    std::ranges::sort(trunk.shifts, {}, [](const Shift& shift) { return shift.span.lo; });
    replaceStubs(trunk);
    return true;
  }

  void addShiftMetal(const Trunk& trunk, const Shift& shift)
  {
    const Dbu c = trunk.track + shift.delta;
    addTrack(trunk.net, shift.span, c);
    for (Dbu p : {shift.span.lo, shift.span.hi}) {
      addMetal({grow({{p, p}, ordered(trunk.track, c)}, _half_width), trunk.net, _spacing, false, {}, false});
    }
  }

  void replaceStubs(Trunk& trunk)
  {
    // Keep existing stubs visible to other trunks until their replacements are committed.
    for (size_t id : trunk.live_stubs) {
      _tree.remove({box(_metal[id].rect), id});
      _metal[id].live = false;
    }
    trunk.live_stubs.clear();
    Dbu start = trunk.span.lo;
    for (const auto& shift : trunk.shifts) {
      trunk.live_stubs.push_back(addTrack(trunk.net, {start, shift.span.lo}, trunk.track));
      start = shift.span.hi;
    }
    trunk.live_stubs.push_back(addTrack(trunk.net, {start, trunk.span.hi}, trunk.track));
  }

  std::vector<Wire> replacement(const Trunk& trunk) const
  {
    std::vector<Wire> wires;
    const auto append_stub = [&](Dbu lo, Dbu hi) {
      for (auto it = std::upper_bound(trunk.vertices.begin(), trunk.vertices.end(), lo); it != trunk.vertices.end() && *it < hi; ++it) {
        wires.emplace_back(coord(lo, trunk.track), coord(*it, trunk.track));
        lo = *it;
      }
      if (lo < hi) {
        wires.emplace_back(coord(lo, trunk.track), coord(hi, trunk.track));
      }
    };
    Dbu start = trunk.span.lo;
    for (const auto& shift : trunk.shifts) {
      const auto [lo, hi] = shift.span;
      const Dbu shifted = trunk.track + shift.delta;
      append_stub(start, lo);
      wires.emplace_back(coord(lo, trunk.track), coord(lo, shifted));
      wires.emplace_back(coord(lo, shifted), coord(hi, shifted));
      wires.emplace_back(coord(hi, shifted), coord(hi, trunk.track));
      start = hi;
    }
    append_stub(start, trunk.span.hi);
    return wires;
  }
};

bool valid(const SpacingLayerRule& rule)
{
  return rule.pitch > 0 && rule.min_width > 0 && rule.manufacture_grid > 0;
}

template <typename Map>
auto routeBlocks(const Map& routes)
{
  constexpr size_t block_size = 2048;
  std::vector<typename Map::const_iterator> blocks;
  blocks.reserve(routes.size() / block_size + 2);
  size_t count = 0;
  for (auto it = routes.begin(); it != routes.end(); ++it) {
    if (count++ % block_size == 0) {
      blocks.push_back(it);
    }
  }
  blocks.push_back(routes.end());
  return blocks;
}

std::vector<LayerInput> collectInputs(const std::vector<SpacingLayerRule>& rules, const Routes& routes)
{
  std::map<int32_t, size_t> layer_indices;
  for (size_t i = 0; i < rules.size(); ++i) {
    if (!layer_indices.emplace(rules[i].layer_idx, i).second) {
      throw std::invalid_argument("Duplicate spacing optimizer layer rule");
    }
  }

  const auto blocks = routeBlocks(routes);
  const size_t block_count = blocks.size() - 1;
  using Counts = std::pair<size_t, size_t>;
  std::vector<std::vector<Counts>> offsets(block_count, std::vector<Counts>(rules.size()));
  const auto visit = [&](size_t block, const auto& add_wire, const auto& add_anchor) {
    for (auto it = blocks[block]; it != blocks[block + 1]; ++it) {
      const auto& [net, wires] = *it;
      for (size_t i = 0; i < wires.size(); ++i) {
        const auto& wire = wires[i];
        const auto& first = wire.get_first();
        const auto& second = wire.get_second();
        const int32_t layer = first.get_layer_idx();
        if (layer == second.get_layer_idx()) {
          if (const auto index = layer_indices.find(layer); index != layer_indices.end()) {
            add_wire(index->second, LayerWire{net, i, &wire});
          }
        } else {
          const auto layers = ordered(layer, second.get_layer_idx());
          for (auto index = layer_indices.lower_bound(layers.lo); index != layer_indices.end() && index->first <= layers.hi; ++index) {
            const bool horizontal = rules[index->second].is_prefer_h;
            for (const auto* endpoint : {&first, &second}) {
              if (endpoint == &second && first.get_x() == second.get_x() && first.get_y() == second.get_y()) {
                continue;
              }
              const Dbu p = horizontal ? endpoint->get_x() : endpoint->get_y();
              const Dbu c = horizontal ? endpoint->get_y() : endpoint->get_x();
              add_anchor(index->second, ViaAnchor{net, c, p});
            }
          }
        }
      }
    }
  };

  parallelFor(
      block_count,
      [&](size_t block) {
        visit(block, [&](size_t layer, LayerWire) { ++offsets[block][layer].first; }, [&](size_t layer, ViaAnchor) { ++offsets[block][layer].second; });
      },
      1);
  std::vector<LayerInput> inputs(rules.size());
  parallelFor(
      rules.size(),
      [&](size_t layer) {
        size_t wires = 0;
        size_t anchors = 0;
        for (auto& block : offsets) {
          const auto [wire_count, anchor_count] = block[layer];
          block[layer] = {wires, anchors};
          wires += wire_count;
          anchors += anchor_count;
        }
        inputs[layer].wires.resize(wires);
        inputs[layer].via_anchors.resize(anchors);
      },
      1);
  parallelFor(
      block_count,
      [&](size_t block) {
        visit(
            block, [&](size_t layer, LayerWire wire) { inputs[layer].wires[offsets[block][layer].first++] = wire; },
            [&](size_t layer, ViaAnchor anchor) { inputs[layer].via_anchors[offsets[block][layer].second++] = anchor; });
      },
      1);
  parallelFor(
      inputs.size(),
      [&](size_t layer) {
        auto& anchors = inputs[layer].via_anchors;
        std::ranges::sort(anchors);
        anchors.erase(std::unique(anchors.begin(), anchors.end()), anchors.end());
      },
      1);
  return inputs;
}

void measureRoutes(const Routes& routes, Dbu& wire_length, Dbu& vias)
{
  for (const auto& [net, wires] : routes) {
    for (const auto& wire : wires) {
      const auto& a = wire.get_first();
      const auto& b = wire.get_second();
      if (a.get_layer_idx() == b.get_layer_idx()) {
        wire_length += std::abs(Dbu{a.get_x()} - b.get_x()) + std::abs(Dbu{a.get_y()} - b.get_y());
      } else {
        ++vias;
      }
    }
  }
}

std::atomic<bool> initialized = false;
std::mutex database_mutex;

using ViolationRectKey = std::tuple<ViolationType, bool, int32_t, int32_t, int32_t, int32_t, int32_t>;
using Tile = std::tuple<int32_t, Dbu, Dbu>;

ViolationRectKey violationRectKey(const ViolationKey& violation)
{
  const auto& [type, is_routing, layer, ll_x, ll_y, ur_x, ur_y, nets] = violation;
  return {type, is_routing, layer, ll_x, ll_y, ur_x, ur_y};
}

auto wireKey(const Wire& wire)
{
  const auto endpoint = [](const LayerCoord& p) { return std::tuple{p.get_layer_idx(), p.get_x(), p.get_y()}; };
  const auto& via = wire.get_via_master_idx();
  auto a = endpoint(wire.get_first());
  auto b = endpoint(wire.get_second());
  if (b < a) {
    std::swap(a, b);
  }
  return std::tuple{a, b, via.get_below_layer_idx(), via.get_via_idx()};
}

class RouteVerifier
{
 public:
  RouteVerifier(Database& db, const Routes& original, int32_t max_pitch)
      : _database(db),
        _original(original),
        _die(db.get_die().get_real_rect()),
        _tile_size(Dbu{80} * max_pitch),
        _halo(std::max(Dbu{6} * max_pitch, Dbu{db.get_detection_distance()}))
  {
    for (const auto& net : db.get_net_list()) {
      _nets.emplace_hint(_nets.end(), net.get_net_idx());
    }
    for (const auto& [net, patches] : db.get_net_detailed_patch_map()) {
      if (!patches.empty()) {
        _nets.insert(net);
      }
    }
    for (const auto& [net, wires] : original) {
      if (net < 0 || static_cast<size_t>(net) >= db.get_net_list().size() || db.get_net_list()[net].get_net_idx() != net) {
        _nets.emplace_hint(_nets.end(), net);
      }
    }
  }

  Violations check(const Routes& routes, const std::vector<LayerRect>& regions = {}, const Routes& overlay = {})
  {
    using RegionIndex = bgi::rtree<Box, bgi::quadratic<16>>;
    RegionIndex scope;
    RegionIndex macro_scope;
    if (!regions.empty()) {
      const Dbu halo = std::max<Dbu>(_database.get_detection_distance(), Dbu{ids::kRuleClusterHaloPitchCount} * RTI.getDRCClusterPitch());
      for (const auto& rect : regions) {
        scope.insert(box(grow({{rect.get_ll_x(), rect.get_ur_x()}, {rect.get_ll_y(), rect.get_ur_y()}}, halo)));
      }
      // Macro checks use the entire window of a macro touched by a region.
      for (const auto& macro : _database.get_macro_obs_list()) {
        for (const auto& layer : macro.obs_layer_list) {
          const auto& rect = layer.bounding_box;
          const auto expanded = box(grow({{rect.get_ll_x(), rect.get_ur_x()}, {rect.get_ll_y(), rect.get_ur_y()}}, layer.min_spacing));
          if (std::ranges::any_of(regions, [&](const auto& region) {
                return bg::intersects(expanded, box({{region.get_ll_x(), region.get_ur_x()}, {region.get_ll_y(), region.get_ur_y()}}));
              })) {
            macro_scope.insert(expanded);
          }
        }
      }
    }

    std::vector<ids::Shape> env_shapes;
    std::vector<ids::Shape> result_shapes;
    const auto in_scope = [](const RegionIndex& index, const Box& bounds) { return !index.empty() && index.qbegin(bgi::intersects(bounds)) != index.qend(); };
    const auto add_result = [&](int32_t net, const LayerRect& rect, bool routing) {
      const auto bounds = box({{rect.get_ll_x(), rect.get_ur_x()}, {rect.get_ll_y(), rect.get_ur_y()}});
      if (regions.empty() || in_scope(scope, bounds) || in_scope(macro_scope, bounds)) {
        result_shapes.push_back(RTI.getIDSShape(net, rect, routing));
      }
    };
    auto& trees = _database.get_type_layer_fixed_rect_rtree_map();
    auto scope_bounds = RTUTIL.convertToBGRectInt(PlanarRect(0, 0, 0, 0));
    if (regions.empty()) {
      size_t fixed_count = 0;
      for (const auto& layer_trees : trees) {
        for (const auto& [layer, tree] : layer_trees) {
          fixed_count += tree.size();
        }
      }
      env_shapes.reserve(fixed_count);
    } else {
      const auto bounds = scope.bounds();
      const auto clamp = [](double coord) { return static_cast<int32_t>(std::clamp<double>(coord, INT32_MIN, INT32_MAX)); };
      scope_bounds = RTUTIL.convertToBGRectInt(PlanarRect(clamp(bg::get<bg::min_corner, 0>(bounds)), clamp(bg::get<bg::min_corner, 1>(bounds)),
                                                          clamp(bg::get<bg::max_corner, 0>(bounds)), clamp(bg::get<bg::max_corner, 1>(bounds))));
    }
    for (bool routing : {false, true}) {
      for (const auto& [layer, tree] : trees[routing]) {
        if (regions.empty()) {
          for (const auto& [bounds, fixed] : tree) {
            env_shapes.push_back(RTI.getIDSShape(fixed.first, fixed.second->getRealLayerRect(), routing));
          }
        } else {
          for (auto it = tree.qbegin(bgi::intersects(scope_bounds)); it != tree.qend(); ++it) {
            const auto& [net, fixed] = it->second;
            const auto& rect = fixed->get_real_rect();
            if (in_scope(scope, box({{rect.get_ll_x(), rect.get_ur_x()}, {rect.get_ll_y(), rect.get_ur_y()}}))) {
              env_shapes.push_back(RTI.getIDSShape(net, fixed->getRealLayerRect(), routing));
            }
          }
        }
      }
    }
    if (_database.get_net_list().size() <= Database::kMegaScaleNetThreshold) {
      std::ranges::stable_sort(env_shapes, {}, &ids::Shape::net_idx);
    }

    const auto visit_wires = [&](const auto& visit) {
      auto delta = overlay.begin();
      for (const auto& [net, wires] : routes) {
        if (delta != overlay.end() && delta->first == net) {
          visit(net, delta++->second);
        } else {
          visit(net, wires);
        }
      }
    };
    if (regions.empty()) {
      size_t count = 0;
      visit_wires([&](int32_t, const auto& wires) {
        for (const auto& wire : wires) {
          count += RTDM.getNetDetailedShapeCount(wire);
        }
      });
      for (const auto& [net, patches] : _database.get_net_detailed_patch_map()) {
        count += patches.size();
      }
      result_shapes.reserve(count);
    }
    std::vector<NetShape> shapes;
    visit_wires([&](int32_t net, const auto& wires) {
      for (const auto& wire : wires) {
        RTDM.getNetDetailedShapeList(net, wire, shapes);
        for (const auto& shape : shapes) {
          add_result(net, LayerRect(shape), shape.get_is_routing());
        }
      }
    });
    for (const auto& [net, patches] : _database.get_net_detailed_patch_map()) {
      for (auto& patch : patches) {
        add_result(net, LayerRect(patch.get_real_rect(), patch.get_layer_idx()), true);
      }
    }

    Violations keys;
    for (const auto& violation : RTDE.getViolationList(env_shapes, result_shapes, _nets, {}, regions, DEProcType::kGet, DENetType::kPatchHybrid)) {
      const auto& shape = violation.get_violation_shape();
      const auto& rect = shape.get_real_rect();
      keys.emplace(violation.get_violation_type(), violation.get_is_routing(), shape.get_layer_idx(), rect.get_ll_x(), rect.get_ll_y(), rect.get_ur_x(),
                   rect.get_ur_y(), violation.get_violation_net_set());
    }
    return keys;
  }

  void establishBaseline()
  {
    _baseline = check(_original);
    _after = _baseline.size();
  }

  const Violations& baseline() const { return _baseline; }
  Dbu after() const { return _after; }

  std::vector<std::set<int32_t>> verify(const Routes& routes, const std::set<int32_t>& modified)
  {
    const bool mega_scale = _database.get_net_list().size() > Database::kMegaScaleNetThreshold;
    const bool skip_scoped = shouldSkipScopedPrecheck(_database.get_net_list().size(), modified.size());
    std::optional<Monitor> verification_monitor;
    if (mega_scale) {
      verification_monitor.emplace();
    }
    const auto log_verification = [&](const char* mode, size_t violation_count, size_t affected_count) {
      if (verification_monitor) {
        RTLOG.info(Loc::current(), "SpacingOptimizer ", mode, " verification of ", modified.size(), " modified nets found ", violation_count,
                   " DRC violations and ", affected_count, " affected net groups (elapsed = ", verification_monitor->getElapsedTime(), ")");
      }
    };

    if (!skip_scoped) {
      std::set<Tile> dirty;
      if (_tiles_by_net.empty()) {
        for (int32_t net : modified) {
          auto& tiles = _tiles_by_net[net];
          collectTiles(tiles, _changed_boxes_by_net[net], _original.at(net), routes.at(net));
          dirty.insert(tiles.begin(), tiles.end());
        }
      } else {
        for (int32_t net : _previous_modified) {
          if (!modified.contains(net)) {
            const auto& tiles = _tiles_by_net.at(net);
            dirty.insert(tiles.begin(), tiles.end());
          }
        }
      }
      _previous_modified = modified;

      if (!dirty.empty()) {
        const auto regions = makeRegions(dirty);
        if (!_scoped_baseline) {
          // _scoped_baseline keeps the initial scoped violations for reuse after rollback.
          _scoped_baseline = check(_original, regions);
        }
        const auto scoped_after = check(_original, regions, routes);
        auto new_local = differences(scoped_after, *_scoped_baseline, modified, false);
        log_verification("scoped", scoped_after.size(), new_local.size());
        if (!new_local.empty()) {
          return new_local;
        }
      }
    } else {
      _previous_modified = modified;
    }

    // Check the full die because violations can extend beyond the halo or omit the edited net.
    const auto after = check(_original, {}, routes);
    _after = after.size();
    auto affected = differences(after, _baseline, modified, true, skip_scoped ? &routes : nullptr);
    log_verification("full-die", after.size(), affected.size());
    return affected;
  }

 private:
  Database& _database;
  const Routes& _original;
  PlanarRect _die;
  Dbu _tile_size;
  Dbu _halo;
  std::set<int32_t> _nets;
  Violations _baseline;
  Dbu _after = 0;
  std::optional<Violations> _scoped_baseline;
  std::map<int32_t, std::set<Tile>> _tiles_by_net;
  // Keep the initial geometry differences throughout the rollback passes.
  std::map<int32_t, std::vector<LayerRect>> _changed_boxes_by_net;
  std::set<int32_t> _previous_modified;

  void collectChangedBoxes(std::vector<LayerRect>& changed_boxes, const std::vector<Wire>& before, const std::vector<Wire>& after) const
  {
    using WireKey = decltype(wireKey(std::declval<Wire>()));
    std::map<WireKey, int64_t> changed;
    for (const auto& wire : before) {
      ++changed[wireKey(wire)];
    }
    for (const auto& wire : after) {
      --changed[wireKey(wire)];
    }
    changed_boxes.clear();
    for (const auto& [key, count] : changed) {
      const auto& [a, b, below, via] = key;
      const auto [layer, x1, y1] = a;
      const auto [other_layer, x2, y2] = b;
      if (count == 0 || layer != other_layer) {
        continue;
      }
      const PlanarRect rect(std::min(x1, x2), std::min(y1, y2), std::max(x1, x2), std::max(y1, y2));
      changed_boxes.emplace_back(rect, layer);
    }
  }

  void collectTiles(std::set<Tile>& tiles, std::vector<LayerRect>& changed_boxes, const std::vector<Wire>& before, const std::vector<Wire>& after) const
  {
    collectChangedBoxes(changed_boxes, before, after);
    for (const auto& rect : changed_boxes) {
      const Dbu left = std::max<Dbu>(_die.get_ll_x(), Dbu{rect.get_ll_x()} - _halo);
      const Dbu right = std::min<Dbu>(_die.get_ur_x(), Dbu{rect.get_ur_x()} + _halo);
      const Dbu bottom = std::max<Dbu>(_die.get_ll_y(), Dbu{rect.get_ll_y()} - _halo);
      const Dbu top = std::min<Dbu>(_die.get_ur_y(), Dbu{rect.get_ur_y()} + _halo);
      for (Dbu x = left; x < right;) {
        const Dbu ix = (x - _die.get_ll_x()) / _tile_size;
        for (Dbu y = bottom; y < top;) {
          const Dbu iy = (y - _die.get_ll_y()) / _tile_size;
          tiles.emplace(rect.get_layer_idx(), ix, iy);
          y = _die.get_ll_y() + (iy + 1) * _tile_size;
        }
        x = _die.get_ll_x() + (ix + 1) * _tile_size;
      }
    }
  }

  std::vector<LayerRect> makeRegions(const std::set<Tile>& tiles) const
  {
    std::vector<LayerRect> regions;
    for (const auto& [layer, ix, iy] : tiles) {
      const Dbu x = _die.get_ll_x() + ix * _tile_size;
      const Dbu y = _die.get_ll_y() + iy * _tile_size;
      regions.emplace_back(PlanarRect(x, y, std::min<Dbu>(x + _tile_size, _die.get_ur_x()), std::min<Dbu>(y + _tile_size, _die.get_ur_y())), layer);
    }
    return regions;
  }

  std::vector<std::set<int32_t>> differences(const Violations& after, const Violations& before, const std::set<int32_t>& modified, bool fail_closed,
                                             const Routes* staged = nullptr)
  {
    using ChangedEntry = std::pair<Box, int32_t>;
    using ChangedTree = bgi::rtree<ChangedEntry, bgi::quadratic<16>>;
    std::optional<std::map<int32_t, ChangedTree>> changed_trees;
    std::set<std::set<int32_t>> affected;
    const auto jitter_signatures = fail_closed ? frozenJitterSignatures(after, before) : std::set<ViolationSignature>{};
    std::map<ViolationRectKey, size_t> before_rect_counts;
    std::map<ViolationRectKey, size_t> after_rect_counts;
    const bool allow_frozen_jitter = fail_closed && after.size() <= before.size();
    if (allow_frozen_jitter) {
      for (const auto& violation : before) {
        ++before_rect_counts[violationRectKey(violation)];
      }
      for (const auto& violation : after) {
        ++after_rect_counts[violationRectKey(violation)];
      }
    }
    size_t direct_count = 0;
    size_t localized_count = 0;
    size_t fail_closed_count = 0;
    size_t ignored_frozen_jitter_count = 0;
    const ViolationKey* first_indirect = nullptr;
    size_t first_nearby_count = 0;
    for (const auto& violation : after) {
      if (before.contains(violation)) {
        continue;
      }
      const auto& [type, is_routing, v_layer, ll_x, ll_y, ur_x, ur_y, nets] = violation;
      if (std::ranges::any_of(nets, [&](int32_t net) { return modified.contains(net); })) {
        affected.insert(nets);
        ++direct_count;
        continue;
      }

      if (!changed_trees) {
        if (staged != nullptr) {
          for (int32_t net : modified) {
            if (_changed_boxes_by_net.contains(net)) {
              continue;
            }
            const auto staged_it = staged->find(net);
            const auto orig_it = _original.find(net);
            if (staged_it != staged->end() && orig_it != _original.end()) {
              collectChangedBoxes(_changed_boxes_by_net[net], orig_it->second, staged_it->second);
            }
          }
        }
        std::map<int32_t, std::vector<ChangedEntry>> entries;
        for (int32_t net : modified) {
          const auto changed = _changed_boxes_by_net.find(net);
          if (changed == _changed_boxes_by_net.end()) {
            continue;
          }
          for (const auto& rect : changed->second) {
            entries[rect.get_layer_idx()].emplace_back(box({{rect.get_ll_x(), rect.get_ur_x()}, {rect.get_ll_y(), rect.get_ur_y()}}), net);
          }
        }
        changed_trees.emplace();
        for (const auto& [layer, boxes] : entries) {
          changed_trees->try_emplace(layer, boxes.begin(), boxes.end());
        }
      }
      const auto findNearby = [&](Dbu halo) {
        std::set<int32_t> nearby;
        const auto exact_bounds = grow({{ll_x, ur_x}, {ll_y, ur_y}}, halo);
        // The expanded query endpoints are exactly representable in double.
        static_assert(std::numeric_limits<double>::digits >= std::numeric_limits<int32_t>::digits + 4);
        const auto bounds = box(exact_bounds);
        const auto queryLayer = [&](int32_t layer) {
          if (const auto tree = changed_trees->find(layer); tree != changed_trees->end()) {
            for (auto it = tree->second.qbegin(bgi::intersects(bounds)); it != tree->second.qend(); ++it) {
              const auto& candidate = it->first;
              if (static_cast<Dbu>(bg::get<bg::min_corner, 0>(candidate)) <= exact_bounds.parallel.hi
                  && static_cast<Dbu>(bg::get<bg::max_corner, 0>(candidate)) >= exact_bounds.parallel.lo
                  && static_cast<Dbu>(bg::get<bg::min_corner, 1>(candidate)) <= exact_bounds.cross.hi
                  && static_cast<Dbu>(bg::get<bg::max_corner, 1>(candidate)) >= exact_bounds.cross.lo) {
                nearby.insert(it->second);
              }
            }
          }
        };
        queryLayer(v_layer);
        if (!is_routing && v_layer < std::numeric_limits<int32_t>::max()) {
          queryLayer(v_layer + 1);
        }
        return nearby;
      };
      auto nearby = findNearby(_halo);
      if (nearby.empty()) {
        nearby = findNearby(2 * _halo);
      }
      if (nearby.empty() && allow_frozen_jitter) {
        // A frozen multi-net short can report a different pair at the same rectangle.
        const auto rect_key = violationRectKey(violation);
        const auto before_rect_count = before_rect_counts.find(rect_key);
        if (jitter_signatures.contains(violationSignature(violation))
            || (before_rect_count != before_rect_counts.end() && after_rect_counts.at(rect_key) <= before_rect_count->second)) {
          ++ignored_frozen_jitter_count;
          continue;
        }
      }
      if (!first_indirect) {
        first_indirect = &violation;
        first_nearby_count = nearby.size();
      }
      if (!nearby.empty()) {
        affected.insert(std::move(nearby));
        ++localized_count;
      } else if (fail_closed) {
        affected.insert(modified);
        ++fail_closed_count;
      }
    }
    if (ignored_frozen_jitter_count > 0) {
      RTLOG.info(Loc::current(), "SpacingOptimizer ignored ", ignored_frozen_jitter_count, " pre-existing frozen DRC reporting changes");
    }
    if (localized_count || fail_closed_count) {
      const auto& [type, is_routing, layer, ll_x, ll_y, ur_x, ur_y, nets] = *first_indirect;
      RTLOG.info(Loc::current(), "SpacingOptimizer new DRC violations: direct=", direct_count, ", localized indirect=", localized_count,
                 ", fail-closed=", fail_closed_count, ". First indirect: type=", GetViolationTypeName()(type), ", layer=", layer,
                 is_routing ? " (routing)" : " (cut)", ", rect=(", ll_x, ", ", ll_y, ", ", ur_x, ", ", ur_y, "), net_set size=", nets.size(),
                 ", nearby=", first_nearby_count);
    }
    return {affected.begin(), affected.end()};
  }
};

}

void SpacingOptimizer::initInst()
{
  initialized.store(true);
}

SpacingOptimizer& SpacingOptimizer::getInst()
{
  if (!initialized.load()) {
    throw std::logic_error("SpacingOptimizer is not initialized");
  }
  static SpacingOptimizer instance;
  return instance;
}

void SpacingOptimizer::destroyInst()
{
  initialized.store(false);
}

namespace {

void swapRouteOverlay(Routes& routes, Routes& overlay)
{
  for (auto& [net, wires] : overlay) {
    routes.at(net).swap(wires);
  }
}

using OverlayCheckFn = std::function<std::vector<std::set<int32_t>>(Routes&, const std::set<int32_t>&)>;

SpacingOptimizerStats optimizeRoutes(const std::vector<SpacingLayerRule>& layer_rules,
                                     const std::map<int32_t, std::vector<SpacingStaticObstacle>>& layer_obstacles, const std::set<int32_t>& frozen_nets,
                                     Routes& net_result_map, const SpacingOptimizerConfig& config, const OverlayCheckFn& check, size_t net_count,
                                     Dbu detection_distance)
{
  const bool mega_scale = net_count > Database::kMegaScaleNetThreshold;
  struct LayerResult
  {
    std::vector<Edit> edits;
    Prl before;
    Prl after;
  };

  auto inputs = collectInputs(layer_rules, net_result_map);
  const std::vector<SpacingStaticObstacle> no_obstacles;
  const auto obstaclesFor = [&](int32_t layer) -> const std::vector<SpacingStaticObstacle>& {
    const auto it = layer_obstacles.find(layer);
    return it == layer_obstacles.end() ? no_obstacles : it->second;
  };
  std::vector<LayerResult> results(layer_rules.size());
  for (size_t i = 0; i < layer_rules.size(); ++i) {
    std::optional<Monitor> layer_monitor;
    if (mega_scale) {
      layer_monitor.emplace();
    }
    auto input = std::move(inputs[i]);
    const auto& rule = layer_rules[i];
    if (valid(rule)) {
      LayerOptimizer layer(rule, config, input, obstaclesFor(rule.layer_idx));
      input = {};
      results[i].before = layer.measurePrl();
      results[i].edits = layer.optimize(frozen_nets, mega_scale, detection_distance);
      results[i].after = results[i].edits.empty() ? results[i].before : layer.measurePrl();
    }
    if (layer_monitor) {
      RTLOG.info(Loc::current(), "SpacingOptimizer layer ", rule.layer_idx, " generated ", results[i].edits.size(),
                 " edits (elapsed = ", layer_monitor->getElapsedTime(), ")");
    }
  }

  inputs.clear();

  std::map<int32_t, std::map<size_t, const Edit*>> edits_by_net;
  for (const auto& result : results) {
    for (const auto& edit : result.edits) {
      for (size_t source : edit.source_indices) {
        edits_by_net[edit.net].emplace(source, &edit);
      }
    }
  }

  SpacingOptimizerStats stats;
  measureRoutes(net_result_map, stats.wire_length_before_dbu, stats.via_count_before);
  std::set<int32_t> modified;
  Routes staged;
  if (!edits_by_net.empty()) {
    for (const auto& [net, edits] : edits_by_net) {
      modified.insert(net);
      auto& replacement = staged[net];
      const auto& wires = net_result_map.at(net);
      for (size_t i = 0; i < wires.size(); ++i) {
        const auto it = edits.find(i);
        if (it == edits.end()) {
          replacement.push_back(wires[i]);
        } else if (i == it->second->source_indices.front()) {
          const auto& path = it->second->replacement;
          replacement.insert(replacement.end(), path.begin(), path.end());
        }
      }
    }
  }

  const auto rollback = [&](int32_t net) {
    staged.erase(net);
    ++stats.drc_rollback_nets;
  };
  if (config.enable_drc_rollback && check) {
    for (int iteration = 0; iteration < 4 && !modified.empty(); ++iteration) {
      const auto violations = check(staged, modified);
      if (violations.empty()) {
        break;
      }
      const auto count = modified.size();
      for (const auto& nets : violations) {
        for (int32_t net : nets) {
          if (modified.erase(net)) {
            rollback(net);
          }
        }
      }
      if (iteration == 3 || modified.size() == count) {
        // Roll back every remaining staged route if verification cannot clear the batch.
        for (int32_t net : modified) {
          rollback(net);
        }
        modified.clear();
      }
    }
  }

  if (stats.drc_rollback_nets > 0) {
    if (modified.empty()) {
      for (auto& result : results) {
        result.after = result.before;
      }
    } else if (mega_scale) {
      stats.prl_after_exact = false;
    } else {
      swapRouteOverlay(net_result_map, staged);
      try {
        auto final_inputs = collectInputs(layer_rules, net_result_map);
        for (size_t i = 0; i < layer_rules.size(); ++i) {
          auto input = std::move(final_inputs[i]);
          const auto& rule = layer_rules[i];
          if (valid(rule) && !results[i].edits.empty()) {
            LayerOptimizer layer(rule, config, input, obstaclesFor(rule.layer_idx));
            input = {};
            results[i].after = layer.measurePrl();
          }
        }
      } catch (...) {
        swapRouteOverlay(net_result_map, staged);
        throw;
      }
      swapRouteOverlay(net_result_map, staged);
    }
  }

  for (size_t i = 0; i < results.size(); ++i) {
    const auto& result = results[i];
    stats.prl_1p_before_dbu += result.before.one_pitch;
    stats.prl_1p_after_dbu += result.after.one_pitch;
    stats.prl_1p5_after_dbu += result.after.one_and_half;
    stats.prl_1p_long10_before_dbu += result.before.long_ten;
    stats.prl_1p_long10_after_dbu += result.after.long_ten;
    stats.prl_1p_long20_before_dbu += result.before.long_twenty;
    stats.prl_1p_long20_after_dbu += result.after.long_twenty;
    for (const auto& edit : result.edits) {
      if (!modified.contains(edit.net)) {
        continue;
      }
      ++stats.shifted_trunks;
      for (const auto& shift : edit.shifts) {
        ++stats.shifted_subintervals;
        stats.jogs_added += 2;
        const Dbu delta = std::abs(shift.delta);
        stats.half_pitch_shifts += delta < layer_rules[i].pitch;
        stats.full_pitch_shifts += delta == layer_rules[i].pitch;
        stats.double_pitch_shifts += delta > layer_rules[i].pitch;
      }
    }
  }

  stats.modified_nets = modified.size();
  if (!stats.prl_after_exact) {
    stats.prl_1p_after_dbu = stats.prl_1p5_after_dbu = stats.prl_1p_long10_after_dbu = stats.prl_1p_long20_after_dbu = -1;
  }
  swapRouteOverlay(net_result_map, staged);
  measureRoutes(net_result_map, stats.wire_length_after_dbu, stats.via_count_after);
  return stats;
}

}

SpacingOptimizerStats SpacingOptimizer::optimizeDetailedRoutes(const std::vector<SpacingLayerRule>& layer_rules,
                                                               const std::map<int32_t, std::vector<SpacingStaticObstacle>>& layer_obstacles,
                                                               const std::set<int32_t>& frozen_nets, Routes& net_result_map,
                                                               const SpacingOptimizerConfig& config, const SpacingDRCCheckFn& drc_check_fn)
{
  OverlayCheckFn check;
  if (drc_check_fn) {
    check = [&](Routes& overlay, const std::set<int32_t>& modified) {
      // The public callback sees the full route map without copying unedited nets.
      swapRouteOverlay(net_result_map, overlay);
      try {
        auto violations = drc_check_fn(net_result_map, modified);
        swapRouteOverlay(net_result_map, overlay);
        return violations;
      } catch (...) {
        swapRouteOverlay(net_result_map, overlay);
        throw;
      }
    };
  }
  return optimizeRoutes(layer_rules, layer_obstacles, frozen_nets, net_result_map, config, check, net_result_map.size(), 0);
}

SpacingOptimizerStats SpacingOptimizer::optimize(const SpacingOptimizerConfig& config)
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");
  const std::lock_guard lock(database_mutex);
  auto& db = RTDM.getDatabase();
  const auto& cfg = RTDM.getConfig();
  const bool mega_scale = db.get_net_list().size() > Database::kMegaScaleNetThreshold;

  std::vector<SpacingLayerRule> rules;
  std::map<int32_t, std::vector<SpacingStaticObstacle>> obstacles;
  auto& layers = db.get_routing_layer_list();
  int32_t max_pitch = 1;
  for (auto& layer : layers) {
    const int32_t idx = layer.get_layer_idx();
    if (idx < cfg.bottom_routing_layer_idx || idx > cfg.top_routing_layer_idx) {
      continue;
    }
    auto& grids = layer.getPreferTrackGridList();
    const auto grid = std::ranges::max_element(grids, {}, &ScaleGrid::get_step_num);
    const auto width = layer.get_min_width();
    const int32_t pitch = grid != grids.end() && grid->get_step_length() > 0 ? grid->get_step_length() : RTDM.getOnlyPitch();
    max_pitch = std::max(max_pitch, pitch);
    rules.push_back({idx, layer.isPreferH(), pitch, width, layer.getPRLSpacing(width), layer.get_eol_spacing(), layer.get_notch_spacing(),
                     db.get_manufacture_grid(), db.get_die().get_real_rect(), [&layer](int32_t w) { return layer.getPRLSpacing(w); }});
    obstacles.try_emplace(idx);
  }

  auto& routes = db.get_net_detailed_result_map();
  std::set<int32_t> frozen;
  const auto& region_route = db.get_region_route();
  if (region_route.get_enable()) {
    for (const auto& [net, wires] : routes) {
      if (!region_route.isActiveNet(net)) {
        frozen.insert(net);
      }
    }
  }
  if (config.skip_existing_violation_nets) {
    for (const auto& violation : RTDM.getViolationList(db.get_die())) {
      const auto& nets = violation.get_violation_net_set();
      frozen.insert(nets.begin(), nets.end());
    }
  }

  RouteVerifier verifier(db, routes, max_pitch);
  if (config.enable_drc_rollback || config.skip_existing_violation_nets) {
    std::optional<Monitor> baseline_monitor;
    if (mega_scale) {
      baseline_monitor.emplace();
    }
    verifier.establishBaseline();
    if (baseline_monitor) {
      RTLOG.info(Loc::current(), "SpacingOptimizer baseline DRC violations = ", verifier.baseline().size(), baseline_monitor->getStatsInfo());
    }
    if (config.skip_existing_violation_nets) {
      for (const auto& violation : verifier.baseline()) {
        const auto& nets = std::get<7>(violation);
        frozen.insert(nets.begin(), nets.end());
      }
    }
  }
  const auto add_obstacle = [&](int32_t layer, int32_t net, const PlanarRect& rect, int32_t spacing = 0) {
    if (auto it = obstacles.find(layer); it != obstacles.end()) {
      it->second.push_back({net, rect, std::max(spacing, layers.at(layer).getPRLSpacing(rect))});
    }
  };
  for (const auto& [layer, tree] : db.get_type_layer_fixed_rect_rtree_map()[true]) {
    for (const auto& [box, entry] : tree) {
      add_obstacle(layer, entry.first, entry.second->get_real_rect());
    }
  }
  for (auto& macro : db.get_macro_obs_list()) {
    for (auto& layer : macro.obs_layer_list) {
      if (layer.is_routing) {
        for (const auto& rect : layer.obs_rect_list) {
          add_obstacle(layer.layer_idx, -1, rect, layer.min_spacing);
        }
      }
    }
  }
  const auto patch_blocks = routeBlocks(db.get_net_detailed_patch_map());
  const auto route_blocks = routeBlocks(routes);
  const size_t patch_count = patch_blocks.size() - 1;
  std::vector<std::vector<size_t>> obstacle_offsets(patch_count + route_blocks.size() - 1, std::vector<size_t>(layers.size(), 0));
  std::vector<std::vector<SpacingStaticObstacle>*> obstacles_by_layer(layers.size(), nullptr);
  for (auto& [layer, values] : obstacles) {
    obstacles_by_layer.at(layer) = &values;
  }
  const auto visit_obstacles = [&](size_t block, const auto& visit) {
    if (block < patch_count) {
      for (auto it = patch_blocks[block]; it != patch_blocks[block + 1]; ++it) {
        for (const auto& patch : it->second) {
          const auto layer = patch.get_layer_idx();
          if (layer >= 0 && static_cast<size_t>(layer) < obstacles_by_layer.size() && obstacles_by_layer[layer]) {
            visit(layer, it->first, patch.get_real_rect());
          }
        }
      }
      return;
    }
    block -= patch_count;
    std::vector<NetShape> shapes;
    for (auto it = route_blocks[block]; it != route_blocks[block + 1]; ++it) {
      const auto& [net, wires] = *it;
      for (const auto& wire : wires) {
        if (wire.get_first().get_layer_idx() == wire.get_second().get_layer_idx()) {
          continue;
        }
        RTDM.getNetDetailedShapeList(net, wire, shapes);
        for (const auto& shape : shapes) {
          if (shape.get_is_routing() && obstacles_by_layer[shape.get_layer_idx()]) {
            visit(shape.get_layer_idx(), net, shape);
          }
        }
      }
    }
  };
  parallelFor(
      obstacle_offsets.size(),
      [&](size_t block) { visit_obstacles(block, [&](int32_t layer, int32_t, const PlanarRect&) { ++obstacle_offsets[block][layer]; }); }, 1);
  parallelFor(
      rules.size(),
      [&](size_t i) {
        const int32_t layer = rules[i].layer_idx;
        auto& values = *obstacles_by_layer[layer];
        size_t count = values.size();
        for (auto& offsets : obstacle_offsets) {
          const size_t block_count = offsets[layer];
          offsets[layer] = count;
          count += block_count;
        }
        values.resize(count);
      },
      1);
  parallelFor(
      obstacle_offsets.size(),
      [&](size_t block) {
        visit_obstacles(block, [&](int32_t layer, int32_t net, const PlanarRect& shape) {
          (*obstacles_by_layer[layer])[obstacle_offsets[block][layer]++] = {net, shape, layers[layer].getPRLSpacing(shape)};
        });
      },
      1);

  const auto stats_callback = [&](const Routes& staged, const std::set<int32_t>& modified) {
    if (mega_scale) {
      obstacles.clear();
    }
    return verifier.verify(staged, modified);
  };
  auto stats = optimizeRoutes(rules, obstacles, frozen, routes, config, stats_callback, db.get_net_list().size(), db.get_detection_distance());
  stats.drc_before = verifier.baseline().size();
  stats.drc_after = stats.modified_nets == 0 ? stats.drc_before : verifier.after();
  if (!config.enable_drc_rollback && config.skip_existing_violation_nets && stats.modified_nets > 0) {
    obstacles.clear();
    stats.drc_after = verifier.check(routes).size();
  }
  if (stats.prl_after_exact) {
    RTLOG.info(Loc::current(), "SpacingOptimizer modified ", stats.modified_nets, " nets, shifted ", stats.shifted_subintervals, " intervals, rolled back ",
               stats.drc_rollback_nets, " nets. PRL within one pitch ", stats.prl_1p_before_dbu, " -> ", stats.prl_1p_after_dbu, " DBU. DRC ", stats.drc_before,
               " -> ", stats.drc_after);
  } else {
    RTLOG.info(Loc::current(), "SpacingOptimizer modified ", stats.modified_nets, " nets, shifted ", stats.shifted_subintervals, " intervals, rolled back ",
               stats.drc_rollback_nets, " nets. Final PRL measurement skipped after partial rollback. DRC ", stats.drc_before, " -> ", stats.drc_after);
  }
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
  return stats;
}

}
