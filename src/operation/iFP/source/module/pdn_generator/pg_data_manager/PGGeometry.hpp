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
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <numeric>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "DataManager.hpp"
#include "Database.hpp"
#include "FPInterface.hpp"
#include "InstancePinShape.hpp"
#include "PGModel.hpp"
#include "PGSegment.hpp"
#include "PlanarRect.hpp"
#include "Row.hpp"
#include "Utility.hpp"

namespace ifp {

inline bool rectsTouchOrOverlap(const PlanarRect& a, const PlanarRect& b)
{
  return a.get_ll_x() <= b.get_ur_x() && b.get_ll_x() <= a.get_ur_x() && a.get_ll_y() <= b.get_ur_y() && b.get_ll_y() <= a.get_ur_y();
}

inline bool rectsPositiveOverlap(const PlanarRect& a, const PlanarRect& b)
{
  return a.get_ll_x() < b.get_ur_x() && b.get_ll_x() < a.get_ur_x() && a.get_ll_y() < b.get_ur_y() && b.get_ll_y() < a.get_ur_y();
}

inline int32_t rectParallelRunLength(const PlanarRect& a, const PlanarRect& b)
{
  const int32_t ox = std::min(a.get_ur_x(), b.get_ur_x()) - std::max(a.get_ll_x(), b.get_ll_x());
  const int32_t oy = std::min(a.get_ur_y(), b.get_ur_y()) - std::max(a.get_ll_y(), b.get_ll_y());
  if (ox > 0 && oy > 0) {
    return std::max(ox, oy);
  }
  return std::max({0, ox, oy});
}

inline bool rectsConflictWithSpacing(const PlanarRect& a, const PlanarRect& b, int32_t spacing)
{
  if (spacing <= 0) {
    return rectsTouchOrOverlap(a, b);
  }
  return a.get_ll_x() - spacing < b.get_ur_x() && b.get_ll_x() < a.get_ur_x() + spacing && a.get_ll_y() - spacing < b.get_ur_y()
         && b.get_ll_y() < a.get_ur_y() + spacing;
}

inline std::vector<PlanarRect> subtractRectFromList(const std::vector<PlanarRect>& pieces, const PlanarRect& cutout);

inline bool clearsPinAperture(const PlanarRect& rect, const PlanarRect& pin, const PlanarRect& obs, int32_t req, bool reject_touch_at_zero = false)
{
  if (!rectsPositiveOverlap(rect, pin) || rectsPositiveOverlap(rect, obs)) {
    return false;
  }
  // In a pre-carved notch only metal extending beyond the existing pin adds a spacing boundary.
  const auto outside = subtractRectFromList({rect}, pin);
  if (std::none_of(outside.begin(), outside.end(), [&](const PlanarRect& piece) {
        return (req > 0 || reject_touch_at_zero) ? rectsConflictWithSpacing(piece, obs, req) : rectsPositiveOverlap(piece, obs);
      })) {
    return true;
  }
  // At a shared cutout edge allow a straight exit only if the wall ends at the pin.
  if (!rectsTouchOrOverlap(pin, obs) || rectParallelRunLength(pin, obs) == 0) {
    return false;
  }
  const bool inside_x = pin.get_ll_x() <= rect.get_ll_x() && rect.get_ur_x() <= pin.get_ur_x();
  const bool inside_y = pin.get_ll_y() <= rect.get_ll_y() && rect.get_ur_y() <= pin.get_ur_y();
  const bool clear_y = (rect.get_ll_y() >= pin.get_ll_y() || obs.get_ll_y() >= pin.get_ll_y())
                       && (rect.get_ur_y() <= pin.get_ur_y() || obs.get_ur_y() <= pin.get_ur_y());
  const bool clear_x = (rect.get_ll_x() >= pin.get_ll_x() || obs.get_ll_x() >= pin.get_ll_x())
                       && (rect.get_ur_x() <= pin.get_ur_x() || obs.get_ur_x() <= pin.get_ur_x());
  return (inside_x && clear_y) || (inside_y && clear_x);
}

// A small per-layer spatial index keeps pin-access checks independent of mesh size.
class PGGeometryIndex
{
 public:
  struct Obstacle
  {
    PlanarRect rect;
    int32_t net;
    int32_t owner = -1;
    int32_t group_id = -1;
    int32_t required_spacing = 0;
  };

  explicit PGGeometryIndex(int32_t bin_size) : _bin_size(std::max(1, bin_size)) {}

  void add(const std::string& layer, const PlanarRect& rect, int32_t net, int32_t owner = -1, int32_t group_id = -1)
  {
    visit(rect, [&](int32_t x, int32_t y) { _layers[layer][key(x, y)].push_back({rect, net, owner, group_id, 0}); });
  }

  void addSpaced(const std::string& layer, const PlanarRect& rect, int32_t net, int32_t owner, int32_t required_spacing)
  {
    const int32_t clamped_spacing = std::max(0, required_spacing);
    auto& max_spacing = _max_obstacle_spacing[layer];
    max_spacing = std::max(max_spacing, clamped_spacing);
    visit(rect, [&](int32_t x, int32_t y) { _layers[layer][key(x, y)].push_back({rect, net, owner, -1, clamped_spacing}); });
  }

  void retireGroup(int32_t group_id)
  {
    if (group_id >= 0)
      _retired.insert(group_id);
  }

  int32_t maxObstacleSpacing(const std::string& layer) const
  {
    const auto it = _max_obstacle_spacing.find(layer);
    return it == _max_obstacle_spacing.end() ? 0 : it->second;
  }

  template <typename Fn>
  void visitNearby(const std::string& layer, const PlanarRect& rect, int32_t query_spacing, Fn&& fn) const
  {
    auto layer_it = _layers.find(layer);
    if (layer_it == _layers.end()) {
      return;
    }
    const int32_t bound = std::max(std::max(0, query_spacing), maxObstacleSpacing(layer));
    const PlanarRect query(rect.get_ll_x() - bound, rect.get_ll_y() - bound, rect.get_ur_x() + bound, rect.get_ur_y() + bound);
    bool keep_going = true;
    visit(query, [&](int32_t x, int32_t y) {
      if (!keep_going) {
        return;
      }
      auto bin = layer_it->second.find(key(x, y));
      if (bin == layer_it->second.end()) {
        return;
      }
      for (const auto& obstacle : bin->second) {
        if (obstacle.group_id >= 0 && _retired.contains(obstacle.group_id)) {
          continue;
        }
        if (!fn(obstacle)) {
          keep_going = false;
          return;
        }
      }
    });
  }

  std::set<int32_t> touching(const std::string& layer, const PlanarRect& rect) const { return contacts(layer, rect, std::nullopt); }

  std::set<int32_t> touchingOwners(const std::string& layer, const PlanarRect& rect, int32_t net) const { return contacts(layer, rect, net); }

  bool clear(const std::string& layer, const PlanarRect& rect, int32_t net, int32_t spacing, const PlanarRect* shared_contact = nullptr,
             int32_t pin_owner = -1, int32_t* blocking_net = nullptr, bool reject_touch_at_zero = false,
             const PlanarRect* pin = nullptr) const
  {
    auto layer_it = _layers.find(layer);
    if (layer_it == _layers.end()) {
      return true;
    }
    const int32_t query_bound = std::max(std::max(0, spacing), maxObstacleSpacing(layer));
    const PlanarRect query(rect.get_ll_x() - query_bound, rect.get_ll_y() - query_bound, rect.get_ur_x() + query_bound, rect.get_ur_y() + query_bound);
    bool clear = true;
    visit(query, [&](int32_t x, int32_t y) {
      if (!clear) {
        return;
      }
      auto bin = layer_it->second.find(key(x, y));
      if (bin == layer_it->second.end()) {
        return;
      }
      for (const auto& obstacle : bin->second) {
        if (obstacle.group_id >= 0 && _retired.contains(obstacle.group_id))
          continue;
        const auto& box = obstacle.rect;
        const int32_t req = std::max(spacing, obstacle.required_spacing);
        const auto conflicts = [&](const PlanarRect& a, const PlanarRect& b) {
          return (req > 0 || reject_touch_at_zero) ? rectsConflictWithSpacing(a, b, req) : rectsPositiveOverlap(a, b);
        };
        if (obstacle.net != net && conflicts(rect, box)) {
          if (pin && pin_owner >= 0 && obstacle.owner == pin_owner && obstacle.net < 0 && clearsPinAperture(rect, *pin, box, req, reject_touch_at_zero)) {
            continue;
          }
          // Independent IO paths may meet inside their destination stripe.
          // An overlapping trunk outside that stripe is still rejected.
          if (shared_contact) {
            auto outside_contact = [&](const PlanarRect& r) {
              const int32_t lx = std::max(r.get_ll_x(), shared_contact->get_ll_x());
              const int32_t ly = std::max(r.get_ll_y(), shared_contact->get_ll_y());
              const int32_t ux = std::min(r.get_ur_x(), shared_contact->get_ur_x());
              const int32_t uy = std::min(r.get_ur_y(), shared_contact->get_ur_y());
              if (lx >= ux || ly >= uy)
                return std::vector<PlanarRect>{r};
              std::vector<PlanarRect> pieces;
              if (r.get_ll_x() < lx)
                pieces.emplace_back(r.get_ll_x(), r.get_ll_y(), lx, r.get_ur_y());
              if (ux < r.get_ur_x())
                pieces.emplace_back(ux, r.get_ll_y(), r.get_ur_x(), r.get_ur_y());
              if (r.get_ll_y() < ly)
                pieces.emplace_back(lx, r.get_ll_y(), ux, ly);
              if (uy < r.get_ur_y())
                pieces.emplace_back(lx, uy, ux, r.get_ur_y());
              return pieces;
            };
            bool separated = true;
            for (const auto& a : outside_contact(rect)) {
              for (const auto& b : outside_contact(box)) {
                if (conflicts(a, b))
                  separated = false;
              }
            }
            if (separated)
              continue;
          }
          if (blocking_net != nullptr) {
            *blocking_net = obstacle.net;
          }
          clear = false;
          break;
        }
      }
    });
    return clear;
  }

 private:
  std::set<int32_t> contacts(const std::string& layer, const PlanarRect& rect, std::optional<int32_t> net) const
  {
    std::set<int32_t> result;
    auto layer_it = _layers.find(layer);
    if (layer_it == _layers.end()) {
      return result;
    }
    visit(rect, [&](int32_t x, int32_t y) {
      auto bin = layer_it->second.find(key(x, y));
      if (bin == layer_it->second.end()) {
        return;
      }
      for (const auto& obstacle : bin->second) {
        if ((net && obstacle.net != *net) || (obstacle.group_id >= 0 && _retired.contains(obstacle.group_id))) {
          continue;
        }
        const auto& box = obstacle.rect;
        const int32_t dx = std::min(rect.get_ur_x(), box.get_ur_x()) - std::max(rect.get_ll_x(), box.get_ll_x());
        const int32_t dy = std::min(rect.get_ur_y(), box.get_ur_y()) - std::max(rect.get_ll_y(), box.get_ll_y());
        if (dx >= 0 && dy >= 0 && (dx > 0 || dy > 0)) {
          result.insert(net ? obstacle.owner : obstacle.net);
        }
      }
    });
    return result;
  }

  static uint64_t key(int32_t x, int32_t y) { return (uint64_t(uint32_t(x)) << 32) | uint32_t(y); }
  int32_t bin(int32_t coord) const { return coord >= 0 ? coord / _bin_size : (coord + 1) / _bin_size - 1; }
  template <typename Fn>
  void visit(const PlanarRect& rect, Fn fn) const
  {
    for (int32_t x = bin(rect.get_ll_x()); x <= bin(rect.get_ur_x()); ++x) {
      for (int32_t y = bin(rect.get_ll_y()); y <= bin(rect.get_ur_y()); ++y) {
        fn(x, y);
      }
    }
  }
  int32_t _bin_size;
  std::map<std::string, std::unordered_map<uint64_t, std::vector<Obstacle>>> _layers;
  std::unordered_set<int32_t> _retired;
  std::map<std::string, int32_t> _max_obstacle_spacing;
};

// Cut OBS have no owner exemption. A group identifies one replaceable via
// stack, including every cut on every transition in that stack.
class PGCutGeometryIndex
{
 public:
  explicit PGCutGeometryIndex(int32_t bin_size) : _bin_size(std::max(1, bin_size)) {}
  explicit PGCutGeometryIndex(const Database& database) : PGCutGeometryIndex(5 * std::max(1, database.get_micron_dbu())) {}

  void add(const std::string& layer, const PlanarRect& rect, int32_t net, int32_t obs_spacing = 0, int32_t group_id = -1)
  {
    auto [it, inserted] = _layers.try_emplace(layer);
    auto& data = it->second;
    if (inserted)
      data.rule = FPI.getCutLayerSpacingRule(layer);
    data.max_obs_spacing = std::max(data.max_obs_spacing, obs_spacing);
    for (int64_t x = bin(rect.get_ll_x()); x <= bin(rect.get_ur_x()); ++x) {
      for (int64_t y = bin(rect.get_ll_y()); y <= bin(rect.get_ur_y()); ++y) {
        data.bins[key(x, y)].push_back({rect, net, obs_spacing, net < 0 ? -1 : group_id});
      }
    }
  }

  void retireGroup(int32_t group_id)
  {
    if (group_id >= 0)
      _retired.insert(group_id);
  }

  bool clear(const std::string& layer, const PlanarRect& rect, int32_t net, int32_t ignore_group_a = -1, int32_t ignore_group_b = -1) const
  {
    const auto it = _layers.find(layer);
    if (it == _layers.end())
      return true;
    const auto& data = it->second;
    const auto& rule = data.rule;
    return visit(data, rect, [&](const Entry& entry) {
      if (entry.group_id >= 0 && (entry.group_id == ignore_group_a || entry.group_id == ignore_group_b))
        return true;
      const auto& box = entry.rect;
      const bool same = entry.net >= 0 && entry.net == net;
      // Signed separation preserves the parallel overlap for positive PRL.
      const int64_t sx = std::max(int64_t(rect.get_ll_x()) - box.get_ur_x(), int64_t(box.get_ll_x()) - rect.get_ur_x());
      const int64_t sy = std::max(int64_t(rect.get_ll_y()) - box.get_ur_y(), int64_t(box.get_ll_y()) - rect.get_ur_y());
      // CutShort includes edge and corner contact, even at zero spacing.
      if (sx <= 0 && sy <= 0)
        return same && rect == box;
      // Open overlap with either of iDRC's two LEF58 checking regions.
      const int64_t perpendicular = -int64_t(rule.prl);
      if ((same ? rule.sameNetUsesPrl() : rule.prl_spacing >= 0)
          && ((sx < rule.prl_spacing && sy < perpendicular) || (sy < rule.prl_spacing && sx < perpendicular)))
        return false;
      const int64_t dx = std::max<int64_t>(0, sx), dy = std::max<int64_t>(0, sy);
      const int64_t req = entry.net < 0 ? std::max(rule.diff_net, entry.obs_spacing) : (same ? rule.same_net : rule.diff_net);
      return dx >= req || dy >= req || dx * dx + dy * dy >= req * req;
    });
  }

  bool coversLanding(const std::string& layer, const PlanarRect& region, int32_t net) const
  {
    const auto it = _layers.find(layer);
    return it != _layers.end() && !visit(it->second, region, [&](const Entry& entry) {
      const auto& box = entry.rect;
      return (entry.net >= 0 && entry.net == net) || box.get_ll_x() > region.get_ll_x() || box.get_ll_y() > region.get_ll_y()
             || box.get_ur_x() < region.get_ur_x() || box.get_ur_y() < region.get_ur_y();
    });
  }

  // These projections suggest landing edges. Only clear() decides legality.
  std::vector<PlanarRect> queryBlockingRects(const std::string& layer, const PlanarRect& region, int32_t net) const
  {
    std::vector<PlanarRect> result;
    const auto it = _layers.find(layer);
    if (it == _layers.end())
      return result;
    const auto& data = it->second;
    const auto& rule = data.rule;
    auto append = [&](const PlanarRect& box) {
      if (box.get_ll_x() <= region.get_ur_x() && region.get_ll_x() <= box.get_ur_x() && box.get_ll_y() <= region.get_ur_y()
          && region.get_ll_y() <= box.get_ur_y())
        result.push_back(box);
    };
    visit(data, region, [&](const Entry& entry) {
      const bool same = entry.net >= 0 && entry.net == net;
      const int32_t spacing = entry.net < 0 ? std::max(rule.diff_net, entry.obs_spacing) : (same ? rule.same_net : rule.diff_net);
      append(inflate(entry.rect, spacing, spacing));
      if (same ? rule.sameNetUsesPrl() : rule.prl_spacing >= 0) {
        append(inflate(entry.rect, rule.prl_spacing, -int64_t(rule.prl)));
        append(inflate(entry.rect, -int64_t(rule.prl), rule.prl_spacing));
      }
      return true;
    });
    return result;
  }

 private:
  struct Entry
  {
    PlanarRect rect;
    int32_t net;
    int32_t obs_spacing;
    int32_t group_id;
  };
  struct Layer
  {
    std::unordered_map<uint64_t, std::vector<Entry>> bins;
    int32_t max_obs_spacing = 0;
    PGCutSpacingRule rule;
  };

  static PlanarRect inflate(const PlanarRect& rect, int64_t x, int64_t y)
  {
    auto coord = [](int64_t value) { return static_cast<int32_t>(std::clamp<int64_t>(value, INT32_MIN, INT32_MAX)); };
    return {coord(rect.get_ll_x() - x), coord(rect.get_ll_y() - y), coord(rect.get_ur_x() + x), coord(rect.get_ur_y() + y)};
  }
  static uint64_t key(int32_t x, int32_t y) { return (uint64_t(uint32_t(x)) << 32) | uint32_t(y); }
  int32_t bin(int32_t coord) const { return coord >= 0 ? coord / _bin_size : (coord + 1) / _bin_size - 1; }

  template <typename Fn>
  bool visit(const Layer& data, const PlanarRect& rect, Fn fn) const
  {
    const auto& rule = data.rule;
    const auto radius = std::max<int64_t>({rule.diff_net, rule.same_net, rule.prl_spacing, -int64_t(rule.prl), data.max_obs_spacing});
    const auto query = inflate(rect, radius, radius);
    const int32_t x0 = bin(query.get_ll_x()), y0 = bin(query.get_ll_y());
    for (int64_t x = x0; x <= bin(query.get_ur_x()); ++x) {
      for (int64_t y = y0; y <= bin(query.get_ur_y()); ++y) {
        auto found = data.bins.find(key(x, y));
        if (found == data.bins.end())
          continue;
        for (const auto& entry : found->second) {
          // Visit a multi-bin rectangle only in its first shared bin.
          if ((x != x0 && x != bin(entry.rect.get_ll_x())) || (y != y0 && y != bin(entry.rect.get_ll_y()))
              || (entry.group_id >= 0 && _retired.contains(entry.group_id)))
            continue;
          if (!fn(entry))
            return false;
        }
      }
    }
    return true;
  }
  int32_t _bin_size;
  std::map<std::string, Layer> _layers;
  std::unordered_set<int32_t> _retired;
};

inline void addPGSegmentCutGeometry(PGCutGeometryIndex& cut_geometry, const Database& database, PGSegment& segment, bool /*technology_rules*/,
                                    int32_t group_id = -1)
{
  if (segment.get_type() != PGSegmentType::kVia)
    return;
  const auto& nets = database.get_pg_net_name_to_idx_map();
  const auto net = nets.find(segment.get_net_name());
  // No synthetic cut footprint for rule-free fixtures.
  for (const auto& cut : FPI.getPGViaCutShapes(segment))
    cut_geometry.add(cut.get_layer_name(), cut, net == nets.end() ? -1 : net->second, 0, group_id);
}

inline bool viaCutsClear(const std::vector<InstancePinShape>& cuts, const PGCutGeometryIndex& cut_geometry, int32_t net, bool technology_rules,
                         int32_t ignore_group_a = -1, int32_t ignore_group_b = -1)
{
  if (cuts.empty())
    return !technology_rules;
  for (const auto& cut : cuts) {
    if (!cut_geometry.clear(cut.get_layer_name(), cut, net, ignore_group_a, ignore_group_b))
      return false;
  }
  return true;
}

inline bool viaCutsClear(PGSegment& via, const PGCutGeometryIndex& cut_geometry, int32_t net, bool technology_rules, int32_t ignore_group_a = -1,
                         int32_t ignore_group_b = -1)
{
  return viaCutsClear(FPI.getPGViaCutShapes(via), cut_geometry, net, technology_rules, ignore_group_a, ignore_group_b);
}

inline PlanarRect segmentRect(const PGSegment& segment)
{
  return {segment.get_ll_x(), segment.get_ll_y(), segment.get_ur_x(), segment.get_ur_y()};
}

inline PlanarRect wireRect(const PGSegment& segment)
{
  if (segment.is_horizontal()) {
    return {std::min(segment.get_start_x(), segment.get_end_x()), segment.get_start_y() - segment.get_width() / 2,
            std::max(segment.get_start_x(), segment.get_end_x()), segment.get_start_y() + segment.get_width() / 2};
  }
  if (segment.is_vertical()) {
    return {segment.get_start_x() - segment.get_width() / 2, std::min(segment.get_start_y(), segment.get_end_y()),
            segment.get_start_x() + segment.get_width() / 2, std::max(segment.get_start_y(), segment.get_end_y())};
  }
  return segmentRect(segment);
}

inline bool hasTechnologyViaRules()
{
  const auto& pairs = FPDM.getConfig().pg_layer_pair_list;
  return std::any_of(pairs.begin(), pairs.end(), [](const PGLayerPair& pair) {
    return FPI.getPGViaMinSize(pair.get_first_layer_name(), pair.get_second_layer_name()) != std::make_pair(0, 0);
  });
}

inline PlanarRect viaFootprint(const PGSegment& via)
{
  const int32_t x = via.get_start_x();
  const int32_t y = via.get_start_y();
  const int32_t width = via.get_via_width();
  const int32_t height = via.get_via_height();
  return {x - width / 2, y - height / 2, x + (width - width / 2), y + (height - height / 2)};
}

inline std::vector<InstancePinShape> viaLayerShapes(PGSegment& via, bool technology_rules)
{
  auto shapes = FPI.getPGViaShapes(via);
  if (shapes.empty() && !technology_rules && via.get_via_width() > 0 && via.get_via_height() > 0
      && FPI.getPGViaMinSize(via.get_bottom_layer_name(), via.get_top_layer_name()) == std::make_pair(0, 0)) {
    const auto footprint = viaFootprint(via);
    for (const auto& layer : {via.get_bottom_layer_name(), via.get_top_layer_name(), via.get_cut_layer_name()}) {
      if (!layer.empty()) {
        InstancePinShape& shape = shapes.emplace_back();
        shape.set_layer_name(layer);
        shape.set_rect(footprint.get_ll_x(), footprint.get_ll_y(), footprint.get_ur_x(), footprint.get_ur_y());
      }
    }
  }
  return shapes;
}

using PGPinBindings = std::map<std::pair<std::string, std::string>, int32_t>;

inline PGPinBindings pgPinBindings(const Database& database)
{
  PGPinBindings bindings;
  for (const auto& net : database.get_pg_net_list()) {
    const auto net_id = database.get_pg_net_name_to_idx_map().at(net.get_name());
    for (const auto& terminal : net.get_instance_pins()) {
      bindings[terminal] = net_id;
    }
  }
  return bindings;
}

inline int32_t pinNet(const PGPinBindings& bindings, const Instance& instance, const InstancePinShape& shape)
{
  const auto binding = bindings.find({instance.get_name(), shape.get_pin_name()});
  return binding == bindings.end() ? -1 : binding->second;
}

inline std::set<std::string> replacedPGSpecialNetNames(const Database& database, const Config& config, const PGModel* pg_model = nullptr)
{
  std::set<std::string> replaced;
  auto add = [&](const std::string& name) {
    if (!name.empty()) {
      replaced.insert(name);
    }
  };
  if (pg_model != nullptr) {
    add(pg_model->get_default_power_net_name());
    add(pg_model->get_default_ground_net_name());
    for (const auto& req : pg_model->get_dedicated_pg_connections()) {
      add(req.net_name);
    }
    for (const auto& group : pg_model->get_ring_groups()) {
      for (const auto& net : group.nets) {
        add(net);
      }
    }
  } else {
    add(config.core_power_net);
    add(config.core_ground_net);
  }
  for (const auto& ring : config.pg_ring_list) {
    for (const auto& net : ring.get_nets()) {
      add(net);
    }
  }
  if (config.pg_io_core_connect.enabled) {
    for (const auto& net : config.pg_io_core_connect.nets) {
      add(net);
    }
  }
  for (const auto& seg : database.get_pg_segment_list()) {
    add(seg.get_net_name());
  }
  return replaced;
}

inline void indexPlacedInstanceCutGeometry(PGCutGeometryIndex& cut_geometry, const Database& database,
                                           const std::set<std::string>* replaced_special_nets_override = nullptr)
{
  auto net_ids = database.get_pg_net_name_to_idx_map();
  const std::set<std::string> fallback_replaced = replaced_special_nets_override == nullptr
                                                      ? replacedPGSpecialNetNames(database, FPDM.getConfig())
                                                      : std::set<std::string>{};
  const auto& replaced_special_nets = replaced_special_nets_override != nullptr ? *replaced_special_nets_override : fallback_replaced;
  for (const auto& obstacle : FPI.getDesignCutObstacles(replaced_special_nets)) {
    // Retained wire vias have real net IDs. Only blockages use OBS spacing.
    const int32_t net = obstacle.net_name.empty() ? -1 : net_ids.try_emplace(obstacle.net_name, net_ids.size()).first->second;
    cut_geometry.add(obstacle.layer_name, obstacle.rect, net, obstacle.obs_spacing);
  }

  const auto bindings = pgPinBindings(database);
  for (const auto& instance : database.get_instance_list()) {
    if (!instance.get_placed() || instance.is_delete_instance())
      continue;
    const auto master = database.get_cell_master_map().find(instance.get_master_name());
    if (master == database.get_cell_master_map().end())
      continue;
    const auto& cell = master->second;
    if (!cell.get_cut_obstruction_shapes().empty())
      for (const auto& shape : FPI.getPlacedShapes(instance, cell.get_cut_obstruction_shapes()))
        cut_geometry.add(shape.get_layer_name(), shape, -1, shape.get_obs_spacing());
    if (!cell.get_pin_cut_shapes().empty() || !cell.get_pin_via_cuts().empty())
      for (const auto& shape : FPI.getPlacedPinCutShapes(instance, cell))
        cut_geometry.add(shape.get_layer_name(), shape, pinNet(bindings, instance, shape));
  }
}

inline std::vector<PlanarRect> subtractRectFromList(const std::vector<PlanarRect>& pieces, const PlanarRect& cutout)
{
  std::vector<PlanarRect> result;
  result.reserve(pieces.size());
  for (const PlanarRect& r : pieces) {
    const int32_t lx = std::max(r.get_ll_x(), cutout.get_ll_x());
    const int32_t ly = std::max(r.get_ll_y(), cutout.get_ll_y());
    const int32_t ux = std::min(r.get_ur_x(), cutout.get_ur_x());
    const int32_t uy = std::min(r.get_ur_y(), cutout.get_ur_y());
    if (lx >= ux || ly >= uy) {
      result.push_back(r);
      continue;
    }
    if (r.get_ll_x() < lx)
      result.emplace_back(r.get_ll_x(), r.get_ll_y(), lx, r.get_ur_y());
    if (ux < r.get_ur_x())
      result.emplace_back(ux, r.get_ll_y(), r.get_ur_x(), r.get_ur_y());
    if (r.get_ll_y() < ly)
      result.emplace_back(lx, r.get_ll_y(), ux, ly);
    if (uy < r.get_ur_y())
      result.emplace_back(lx, uy, ux, r.get_ur_y());
  }
  return result;
}

inline std::vector<PlanarRect> subtractPinsFromObstruction(const PlanarRect& obs, const std::vector<PlanarRect>& pins)
{
  std::vector<PlanarRect> pieces{obs};
  for (const auto& pin : pins) {
    pieces = subtractRectFromList(pieces, pin);
    if (pieces.empty()) {
      break;
    }
  }
  return pieces;
}

inline int32_t macroTopRoutingOrder(const Database& database, const Instance& instance)
{
  int32_t top = -1;
  auto include_layers = [&](const auto& shapes) {
    for (const auto& shape : shapes) {
      const auto it = database.get_routing_layer_name_to_idx_map().find(shape.get_layer_name());
      if (it != database.get_routing_layer_name_to_idx_map().end()) {
        top = std::max(top, database.get_routing_layer_list()[it->second].get_order());
      }
    }
  };
  include_layers(instance.get_pin_shape_list());
  const auto master = database.get_cell_master_map().find(instance.get_master_name());
  if (master != database.get_cell_master_map().end()) {
    include_layers(master->second.get_pg_pin_shapes());
    include_layers(master->second.get_obstruction_shapes());
    include_layers(master->second.get_obs_only_shapes());
    include_layers(master->second.get_signal_pin_shapes());
  }
  return top;
}

inline void indexPlacedInstanceGeometry(PGGeometryIndex& geometry, const Database& database, bool macro_shorts_only = false)
{
  const auto bindings = pgPinBindings(database);
  int32_t owner = -1;
  for (const auto& instance : database.get_instance_list()) {
    ++owner;
    if ((macro_shorts_only && !instance.get_macro()) || !instance.get_placed() || instance.is_delete_instance()) {
      continue;
    }
    std::map<std::string, std::vector<PlanarRect>> pins_by_layer;
    auto add_pin_shape = [&](const InstancePinShape& shape) {
      const int32_t net = pinNet(bindings, instance, shape);
      if (!macro_shorts_only && shape.get_obs_spacing() > 0) {
        geometry.addSpaced(shape.get_layer_name(), shape, net, -1, shape.get_obs_spacing());
      } else {
        geometry.add(shape.get_layer_name(), shape, net);
      }
      pins_by_layer[shape.get_layer_name()].push_back(shape);
    };
    const auto master = database.get_cell_master_map().find(instance.get_master_name());
    if (master == database.get_cell_master_map().end() || instance.get_macro()) {
      for (const auto& shape : instance.get_pin_shape_list()) {
        add_pin_shape(shape);
      }
    }
    if (master != database.get_cell_master_map().end()) {
      for (const auto& shape : FPI.getPlacedShapes(instance, master->second.get_pg_pin_shapes())) {
        add_pin_shape(shape);
      }
      const auto& cell = master->second;
      for (const auto& shape : FPI.getPlacedShapes(instance, cell.get_signal_pin_shapes())) {
        add_pin_shape(shape);
      }
      // Some in-memory masters only provide the combined pin/OBS list.
      const auto& obs = cell.get_obs_only_shapes().empty() ? cell.get_obstruction_shapes() : cell.get_obs_only_shapes();
      for (const auto& shape : FPI.getPlacedShapes(instance, obs)) {
        if (!shape.get_pin_name().empty()) {
          add_pin_shape(shape);
          continue;
        }
        const int32_t spacing = macro_shorts_only ? 0 : std::max(0, shape.get_obs_spacing());
        for (const auto& piece : subtractPinsFromObstruction(shape, pins_by_layer[shape.get_layer_name()])) {
          geometry.addSpaced(shape.get_layer_name(), piece, -1, owner, spacing);
        }
      }
    }
  }
}

// Shared by the macro and IO-core geometry indexes: a line uses the real wire
// body, a via contributes every layer shape of its stack.
inline int32_t addPGSegmentGeometry(PGGeometryIndex& geometry, const Database& database, PGSegment& segment, bool technology_rules, int32_t group_id = -1)
{
  auto net_iter = database.get_pg_net_name_to_idx_map().find(segment.get_net_name());
  if (net_iter == database.get_pg_net_name_to_idx_map().end()) {
    return -1;
  }
  const int32_t net = net_iter->second;
  if (segment.is_line()) {
    geometry.add(segment.get_layer_name(), wireRect(segment), net);
  } else if (segment.get_type() == PGSegmentType::kVia) {
    for (const auto& shape : viaLayerShapes(segment, technology_rules)) {
      geometry.add(shape.get_layer_name(), shape, net, -1, group_id);
    }
  }
  return net;
}

inline PlanarRect viaFeasibleCenters(const std::string& bottom_layer, const PlanarRect& bottom_rect, const std::string& top_layer, const PlanarRect& top_rect,
                                     const PlanarRect& overlap, const std::vector<InstancePinShape>& via_shapes)
{
  PlanarRect centers = overlap;
  for (const auto& shape : via_shapes) {
    const auto& layer = shape.get_layer_name();
    if (layer == bottom_layer || layer == top_layer) {
      const PlanarRect& landing = layer == top_layer ? top_rect : bottom_rect;
      centers = {std::max(centers.get_ll_x(), landing.get_ll_x() - shape.get_ll_x()), std::max(centers.get_ll_y(), landing.get_ll_y() - shape.get_ll_y()),
                 std::min(centers.get_ur_x(), landing.get_ur_x() - shape.get_ur_x()), std::min(centers.get_ur_y(), landing.get_ur_y() - shape.get_ur_y())};
    }
  }
  return centers;
}

struct ContainedViaLanding
{
  int32_t x = 0;
  int32_t y = 0;
  int32_t width = 0;
  int32_t height = 0;
};

inline std::optional<int32_t> gridCoordinateInside(int32_t target, int32_t low, int32_t high, int32_t grid)
{
  grid = std::max(1, grid);
  const int32_t min_grid = FPUTIL.alignUp(low, grid);
  const int32_t max_grid = FPUTIL.alignDown(high, grid);
  if (min_grid > max_grid) {
    return std::nullopt;
  }
  return std::clamp(FPUTIL.alignDown(target, grid), min_grid, max_grid);
}

inline std::optional<ContainedViaLanding> fitLayerCrossingVia(const std::string& bottom_layer, const PlanarRect& bottom_rect, const std::string& top_layer,
                                                              const PlanarRect& top_rect, const PlanarRect& overlap, int32_t min_width, int32_t min_height,
                                                              int32_t grid, bool is_followpin_via = false)
{
  const int32_t overlap_width = overlap.get_width();
  const int32_t overlap_height = overlap.get_height();
  const int32_t center_x0 = (overlap.get_ll_x() + overlap.get_ur_x()) / 2;
  const int32_t center_y0 = (overlap.get_ll_y() + overlap.get_ur_y()) / 2;

  PGSegment probe;
  probe.set_bottom_layer_name(bottom_layer);
  probe.set_top_layer_name(top_layer);
  probe.set_start_coord(0, 0);
  if (is_followpin_via) {
    probe.mark_followpin_via();
  }

  struct ScoredLanding
  {
    ContainedViaLanding landing;
    int64_t shift = INT64_MAX;
    int32_t margin = INT32_MIN;
  };
  auto evaluate = [&](int32_t width, int32_t height) -> std::optional<ScoredLanding> {
    if (width <= 0 || height <= 0) {
      return std::nullopt;
    }
    probe.set_via_width(width);
    probe.set_via_height(height);
    const auto shapes = FPI.getPGViaShapes(probe);
    if (shapes.empty()) {
      return std::nullopt;
    }
    const PlanarRect centers = viaFeasibleCenters(bottom_layer, bottom_rect, top_layer, top_rect, overlap, shapes);
    if (centers.get_ll_x() > centers.get_ur_x() || centers.get_ll_y() > centers.get_ur_y()) {
      return std::nullopt;
    }
    const auto x_grid = gridCoordinateInside(center_x0, centers.get_ll_x(), centers.get_ur_x(), grid);
    const auto y_grid = gridCoordinateInside(center_y0, centers.get_ll_y(), centers.get_ur_y(), grid);
    if (!x_grid || !y_grid) {
      return std::nullopt;
    }
    const int32_t x = *x_grid;
    const int32_t y = *y_grid;
    const int64_t shift = std::abs(int64_t(x) - center_x0) + std::abs(int64_t(y) - center_y0);
    const int32_t margin = std::min({x - centers.get_ll_x(), centers.get_ur_x() - x, y - centers.get_ll_y(), centers.get_ur_y() - y});
    return ScoredLanding{{x, y, width, height}, shift, margin};
  };

  // Prefer the exact overlap footprint whenever it produces a contained via.
  if (const auto exact = evaluate(overlap_width, overlap_height)) {
    return exact->landing;
  }

  auto pick_best = [&](const std::array<std::pair<int32_t, int32_t>, 2>& candidates) -> std::optional<ContainedViaLanding> {
    std::optional<ScoredLanding> best;
    for (size_t idx = 0; idx < candidates.size(); ++idx) {
      const auto [width, height] = candidates[idx];
      if ((width == overlap_width && height == overlap_height) || (idx == 1 && candidates[1] == candidates[0])) {
        continue;
      }
      const auto scored = evaluate(width, height);
      if (!scored) {
        continue;
      }
      if (!best || scored->shift < best->shift || (scored->shift == best->shift && scored->margin > best->margin)) {
        best = scored;
      }
    }
    return best ? std::optional<ContainedViaLanding>(best->landing) : std::nullopt;
  };

  if (const auto grown = pick_best({{{std::max(overlap_width, min_width), std::max(overlap_height, min_height)},
                                     {std::max(overlap_width, min_height), std::max(overlap_height, min_width)}}})) {
    return grown;
  }
  return pick_best({{{min_width, min_height}, {min_height, min_width}}});
}

inline bool fitVia(PGSegment& via, int32_t width, int32_t height)
{
  if (width <= 0 || height <= 0) {
    return false;
  }
  const auto [min_width, min_height] = FPI.getPGViaMinSize(via.get_bottom_layer_name(), via.get_top_layer_name());
  via.set_via_width(width);
  via.set_via_height(height);
  if (!FPI.getPGViaShapes(via).empty()) {
    return true;
  }
  if (min_width == 0 || min_height == 0) {
    return !hasTechnologyViaRules();
  }
  const int32_t grown_width = std::max(width, min_width);
  const int32_t grown_height = std::max(height, min_height);
  if (grown_width == width && grown_height == height) {
    return false;
  }
  via.set_via_width(grown_width);
  via.set_via_height(grown_height);
  return !FPI.getPGViaShapes(via).empty();
}

// A retry can change the center and array size, never the crossing wires.
// Seed both minimum orientations before exploring larger arrays so even a
// large, mostly blocked crossing has a bounded path to a single-cut landing.
template <typename Legal>
bool retryCrossingVia(PGSegment& via, const PlanarRect& bottom, const PlanarRect& top, const PlanarRect& overlap, int32_t min_w, int32_t min_h,
                      int32_t grid, const PGCutGeometryIndex& cut_geometry, int32_t net, Legal legal, const PGGeometryIndex* metal = nullptr)
{
  constexpr size_t kMaxSizes = 64;
  constexpr size_t kMaxCentersPerAxis = 10;
  std::map<std::string, std::vector<PlanarRect>> blockers;
  for (const auto& layer : FPI.getPGViaCutLayerNames(via.get_bottom_layer_name(), via.get_top_layer_name())) {
    if (cut_geometry.coversLanding(layer, overlap, net))
      return false;
    auto boxes = cut_geometry.queryBlockingRects(layer, overlap, net);
    if (!boxes.empty())
      blockers.emplace(layer, std::move(boxes));
  }
  std::priority_queue<std::tuple<size_t, int32_t, int32_t>> sizes;
  std::set<std::pair<int32_t, int32_t>> seen;
  auto enqueue = [&](int32_t w, int32_t h) {
    if (w <= 0 || h <= 0 || seen.size() >= kMaxSizes || !seen.emplace(w, h).second)
      return;
    via.set_via_width(w);
    via.set_via_height(h);
    if (const size_t count = FPI.getPGViaCutCount(via))
      sizes.emplace(count, w, h);
  };
  const int32_t first_x = via.get_start_x(), first_y = via.get_start_y();
  const int32_t width = via.get_via_width(), height = via.get_via_height();
  enqueue(width, height);
  for (auto [w, h] : {std::pair{min_w, min_h}, std::pair{min_h, min_w}}) {
    enqueue(w, h);
    enqueue(w, height);
    enqueue(width, h);
  }
  // Coarse reductions keep both axes available when dropping individual
  // rows or columns would exhaust the budget before a narrow slot fits.
  for (int divisor : {2, 4, 8}) {
    const int32_t w = FPUTIL.alignDown(width / divisor, grid);
    const int32_t h = FPUTIL.alignDown(height / divisor, grid);
    enqueue(w, height);
    enqueue(width, h);
    enqueue(w, h);
  }

  while (!sizes.empty()) {
    const auto [capacity, w, h] = sizes.top();
    sizes.pop();
    via.set_via_width(w);
    via.set_via_height(h);
    via.set_start_coord(0, 0);
    const auto shapes = FPI.getPGViaShapes(via);
    if (shapes.empty())
      continue;
    const auto centers = viaFeasibleCenters(via.get_bottom_layer_name(), bottom, via.get_top_layer_name(), top, overlap, shapes);
    // Use actual cut offsets (including sparse patterns) for each transition.
    std::map<std::string, PlanarRect> bounds;
    if (!blockers.empty()) {
      for (const auto& cut : FPI.getPGViaCutShapes(via)) {
        auto [it, inserted] = bounds.try_emplace(cut.get_layer_name(), cut);
        auto& box = it->second;
        if (!inserted)
          box.set_rect(std::min(box.get_ll_x(), cut.get_ll_x()), std::min(box.get_ll_y(), cut.get_ll_y()),
                       std::max(box.get_ur_x(), cut.get_ur_x()), std::max(box.get_ur_y(), cut.get_ur_y()));
      }
    }
    auto positions = [&](bool x_axis) {
      auto low = [=](const PlanarRect& r) { return x_axis ? r.get_ll_x() : r.get_ll_y(); };
      auto high = [=](const PlanarRect& r) { return x_axis ? r.get_ur_x() : r.get_ur_y(); };
      const int32_t lo = FPUTIL.alignUp(low(centers), grid), hi = FPUTIL.alignDown(high(centers), grid);
      std::vector<int32_t> coords;
      auto add = [&](int64_t value) {
        if (lo <= value && value <= hi && coords.size() < kMaxCentersPerAxis && std::find(coords.begin(), coords.end(), value) == coords.end())
          coords.push_back(static_cast<int32_t>(value));
      };
      if (lo > hi)
        return coords;
      add(std::clamp(FPUTIL.alignDown(std::midpoint(low(overlap), high(overlap)), grid), lo, hi));
      add(lo);
      add(hi);
      // A narrow rail can have a single clean window between physical cells.
      // Sample the actual enclosure clearance boundaries on every stack layer.
      if (metal) {
        const auto& database = FPDM.getDatabase();
        for (const auto& shape : shapes) {
          const auto& layer = shape.get_layer_name();
          const auto it = database.get_routing_layer_name_to_idx_map().find(layer);
          if (it == database.get_routing_layer_name_to_idx_map().end()) continue;
          const auto& routing = database.get_routing_layer_list()[it->second];
          const int32_t spacing = std::max(routing.get_spacing(), FPI.getRoutingLayerSpacing(layer, std::min(shape.get_width(), shape.get_height()),
                                                                                           std::max(shape.get_width(), shape.get_height())));
          const PlanarRect sweep(centers.get_ll_x() + shape.get_ll_x(), centers.get_ll_y() + shape.get_ll_y(),
                                 centers.get_ur_x() + shape.get_ur_x(), centers.get_ur_y() + shape.get_ur_y());
          metal->visitNearby(layer, sweep, spacing, [&](const PGGeometryIndex::Obstacle& obs) {
            const int32_t req = std::max(spacing, obs.required_spacing);
            if (obs.net != net && rectsConflictWithSpacing(sweep, obs.rect, req)) {
              add(FPUTIL.alignDown(low(obs.rect) - req - high(shape), grid));
              add(FPUTIL.alignUp(high(obs.rect) + req - low(shape), grid));
            }
            return coords.size() < kMaxCentersPerAxis;
          });
        }
      }
      for (const auto& [layer, boxes] : blockers) {
        auto it = bounds.find(layer);
        if (it == bounds.end())
          continue;
        for (const auto& box : boxes) {
          // Align the array just outside either forbidden edge. One extra
          // grid step handles closed contact when the spacing is zero.
          const int64_t left = int64_t(low(box)) - high(it->second);
          const int64_t right = int64_t(high(box)) - low(it->second);
          if (lo <= left && left <= hi) {
            const int32_t edge = FPUTIL.alignDown(left, grid);
            add(edge);
            add(int64_t(edge) - grid);
          }
          if (lo <= right && right <= hi) {
            const int32_t edge = FPUTIL.alignUp(right, grid);
            add(edge);
            add(int64_t(edge) + grid);
          }
          if (coords.size() == kMaxCentersPerAxis)
            return coords;
        }
      }
      return coords;
    };
    const auto xs = positions(true), ys = positions(false);
    for (int32_t x : xs) {
      for (int32_t y : ys) {
        if (x == first_x && y == first_y && w == width && h == height)
          continue;
        via.set_start_coord(x, y);
        via.set_end_coord(x, y);
        if (legal())
          return true;
      }
    }
    int32_t span_x = 0, span_y = 0;
    for (const auto& shape : shapes) {
      span_x = std::max(span_x, shape.get_width());
      span_y = std::max(span_y, shape.get_height());
    }
    const int32_t smallest = std::min(min_w, min_h);
    if (w > smallest)
      enqueue(std::max(smallest, FPUTIL.alignDown(std::min(span_x, w) - 1, grid)), h);
    if (h > smallest)
      enqueue(w, std::max(smallest, FPUTIL.alignDown(std::min(span_y, h) - 1, grid)));
  }
  return false;
}

// Repair must probe the same positioned crossing that buildLayerConnect
// will emit, including follow-pin growth and any contained retries.
template <typename Legal>
std::optional<ContainedViaLanding> legalLayerCrossing(const std::string& bottom, const PlanarRect& bottom_rect, const std::string& top,
                                                       const PlanarRect& top_rect, const PlanarRect& overlap, int32_t grid, bool followpin,
                                                       const PGCutGeometryIndex& cuts, int32_t net, Legal legal, const PGGeometryIndex* metal = nullptr)
{
  if (overlap.get_width() <= 0 || overlap.get_height() <= 0)
    return std::nullopt;
  const auto [min_w, min_h] = FPI.getPGViaMinSize(bottom, top);
  std::optional<ContainedViaLanding> landing;
  if (min_w > 0 && min_h > 0) {
    landing = fitLayerCrossingVia(bottom, bottom_rect, top, top_rect, overlap, min_w, min_h, grid, followpin);
    if (!landing && !followpin)
      return std::nullopt;
  }
  PGSegment via;
  via.set_type(PGSegmentType::kVia);
  via.set_bottom_layer_name(bottom);
  via.set_top_layer_name(top);
  if (followpin)
    via.mark_followpin_via();
  if (landing) {
    via.set_via_width(landing->width);
    via.set_via_height(landing->height);
  } else {
    const auto x = gridCoordinateInside(std::midpoint(overlap.get_ll_x(), overlap.get_ur_x()), overlap.get_ll_x(), overlap.get_ur_x(), grid);
    const auto y = gridCoordinateInside(std::midpoint(overlap.get_ll_y(), overlap.get_ur_y()), overlap.get_ll_y(), overlap.get_ur_y(), grid);
    if (!x || !y || !fitVia(via, overlap.get_width(), overlap.get_height()))
      return std::nullopt;
    landing = ContainedViaLanding{*x, *y, overlap.get_width(), overlap.get_height()};
  }
  via.set_start_coord(landing->x, landing->y);
  via.set_end_coord(landing->x, landing->y);
  if (legal(via))
    return landing;
  if (min_w > 0 && min_h > 0 && retryCrossingVia(via, bottom_rect, top_rect, overlap, min_w, min_h, grid, cuts, net, [&] { return legal(via); }, followpin ? metal : nullptr))
    return ContainedViaLanding{via.get_start_x(), via.get_start_y(), via.get_via_width(), via.get_via_height()};
  return std::nullopt;
}

inline bool viaFits(const std::string& bottom, const std::string& top, int32_t width, int32_t height)
{
  if (width <= 0 || height <= 0) {
    return false;
  }
  PGSegment via;
  via.set_bottom_layer_name(bottom);
  via.set_top_layer_name(top);
  return fitVia(via, width, height);
}

using PGIntervals = std::vector<std::pair<int32_t, int32_t>>;

inline void mergePGIntervals(PGIntervals& intervals)
{
  std::sort(intervals.begin(), intervals.end());
  size_t count = 0;
  for (const auto& [low, high] : intervals) {
    if (count > 0 && low <= intervals[count - 1].second) {
      intervals[count - 1].second = std::max(high, intervals[count - 1].second);
    } else {
      intervals[count++] = {low, high};
    }
  }
  intervals.resize(count);
}

inline auto firstOverlappingInterval(const PGIntervals& intervals, int32_t low)
{
  return std::upper_bound(intervals.begin(), intervals.end(), low, [](int32_t x, const auto& span) { return x < span.second; });
}

inline const std::string& rowRailNet(const PGModel& model, const Row& row, bool top)
{
  const bool flat = row.get_orient() == PlacementOrientation::kN || row.get_orient() == PlacementOrientation::kFN;
  return flat == top ? model.get_default_power_net_name() : model.get_default_ground_net_name();
}

inline bool rectContains(const PlanarRect& outer, const PlanarRect& inner)
{
  return outer.get_ll_x() <= inner.get_ll_x() && outer.get_ll_y() <= inner.get_ll_y() && inner.get_ur_x() <= outer.get_ur_x()
         && inner.get_ur_y() <= outer.get_ur_y();
}

struct PlacedIOPinPort
{
  std::string pin_name;
  std::string layer_name;
  PlanarRect rect;
};

inline std::vector<PlacedIOPinPort> collectSurvivingIOPinPorts(const Database& database)
{
  std::vector<PlacedIOPinPort> result;
  for (const IOPin& pin : database.get_io_pin_list()) {
    if (!pin.get_placed() || pin.get_special_net()) {
      continue;
    }
    if (pin.is_updated()) {
      for (const auto& port : pin.get_new_port_list()) {
        const int32_t x = port.get_placed() ? port.get_x() : pin.get_x();
        const int32_t y = port.get_placed() ? port.get_y() : pin.get_y();
        const PlanarRect rect(port.get_ll_x() + x, port.get_ll_y() + y, port.get_ur_x() + x, port.get_ur_y() + y);
        if (rect.get_ll_x() < rect.get_ur_x() && rect.get_ll_y() < rect.get_ur_y()) {
          result.push_back({pin.get_name(), port.get_layer_name(), rect});
        }
      }
    } else {
      for (const auto& port : pin.get_port_list()) {
        if (port.get_ll_x() < port.get_ur_x() && port.get_ll_y() < port.get_ur_y()) {
          result.push_back({pin.get_name(), port.get_layer_name(), port});
        }
      }
    }
  }
  return result;
}

inline void indexRetainedRoutingGeometry(PGGeometryIndex& geometry, const Database& database, const std::set<std::string>& replaced)
{
  const auto& nets = database.get_pg_net_name_to_idx_map();
  std::map<std::string, int32_t> io_nets;
  for (const auto& net : database.get_pg_net_list()) {
    for (const auto& [pin, direction] : net.get_io_pin_name_to_direction_map()) {
      io_nets.emplace(pin, nets.at(net.get_name()));
    }
  }
  for (const auto& port : collectSurvivingIOPinPorts(database)) {
    const auto it = io_nets.find(port.pin_name);
    geometry.add(port.layer_name, port.rect, it == io_nets.end() ? -1 : it->second);
  }
  for (const auto& obs : FPI.getRetainedRoutingObstacles(replaced)) {
    if (obs.is_cut) {
      continue;
    }
    const auto it = nets.find(obs.net_name);
    const int32_t net = obs.net_name.empty() || it == nets.end() ? -1 : it->second;
    geometry.addSpaced(obs.layer_name, {obs.ll_x, obs.ll_y, obs.ur_x, obs.ur_y}, net, -1, obs.min_spacing);
  }
}

struct ViaLandingCandidate
{
  int32_t x = 0;
  int32_t y = 0;
  int32_t width = 0;
  int32_t height = 0;
  int32_t cut_count = 0;
  int64_t shift = 0;
  int32_t margin = 0;
};

inline std::vector<ViaLandingCandidate> enumerateContainedViaLandings(const std::string& bottom_layer, const PlanarRect& bottom_rect,
                                                                      const std::string& top_layer, const PlanarRect& top_rect, const PlanarRect& overlap,
                                                                      int32_t grid, int32_t min_cuts = 2)
{
  std::vector<ViaLandingCandidate> results;
  const int32_t overlap_w = overlap.get_width();
  const int32_t overlap_h = overlap.get_height();
  if (overlap_w <= 0 || overlap_h <= 0) {
    return results;
  }
  const auto [min_w, min_h] = FPI.getPGViaMinSize(bottom_layer, top_layer);
  const auto cut_layers = FPI.getPGViaCutLayerNames(bottom_layer, top_layer);
  int32_t step_x = std::max(2 * std::max(1, grid), 1);
  int32_t step_y = std::max(2 * std::max(1, grid), 1);
  for (const auto& cut_layer : cut_layers) {
    const auto [px, py] = FPI.getPGViaCutPitch(cut_layer);
    if (px > 0) {
      step_x = std::max(step_x, px);
    }
    if (py > 0) {
      step_y = std::max(step_y, py);
    }
  }
  const int32_t min_dim = std::min(min_w > 0 ? min_w : 1, min_h > 0 ? min_h : 1);
  const int32_t center_x0 = (overlap.get_ll_x() + overlap.get_ur_x()) / 2;
  const int32_t center_y0 = (overlap.get_ll_y() + overlap.get_ur_y()) / 2;

  std::vector<std::pair<int32_t, int32_t>> sizes;
  auto add_size = [&](int32_t w, int32_t h) {
    if (w < min_dim || h < min_dim) {
      return;
    }
    if (std::find(sizes.begin(), sizes.end(), std::pair{w, h}) == sizes.end()) {
      sizes.emplace_back(w, h);
    }
  };
  constexpr int32_t kMaxStepDowns = 4;
  for (int32_t dx = 0; dx <= kMaxStepDowns; ++dx) {
    const int32_t w = overlap_w - dx * step_x;
    if (w < min_dim) {
      break;
    }
    for (int32_t dy = 0; dy <= kMaxStepDowns; ++dy) {
      const int32_t h = overlap_h - dy * step_y;
      if (h < min_dim) {
        break;
      }
      add_size(w, h);
    }
  }
  if (min_w > 0 && min_h > 0) {
    add_size(min_w, min_h);
    add_size(min_h, min_w);
    add_size(std::max(overlap_w, min_w), std::max(overlap_h, min_h));
    add_size(std::max(overlap_w, min_h), std::max(overlap_h, min_w));
  }

  PGSegment probe;
  probe.set_bottom_layer_name(bottom_layer);
  probe.set_top_layer_name(top_layer);
  probe.set_start_coord(0, 0);
  const bool tech_rules = min_w > 0 && min_h > 0;
  for (const auto& [w, h] : sizes) {
    probe.set_via_width(w);
    probe.set_via_height(h);
    const auto shapes = FPI.getPGViaShapes(probe);
    if (shapes.empty()) {
      continue;
    }
    const auto cuts = FPI.getPGViaCutShapes(probe);
    const int32_t realized_cuts = static_cast<int32_t>(cuts.size());
    if (tech_rules) {
      // Enforce per-cut-layer minimum cut count when multi-cut is required.
      std::map<std::string, int32_t> cuts_per_layer;
      for (const auto& c : cuts) {
        ++cuts_per_layer[c.get_layer_name()];
      }
      bool enough_cuts = !cut_layers.empty();
      for (const auto& cl : cut_layers) {
        if (cuts_per_layer[cl] < min_cuts) {
          enough_cuts = false;
          break;
        }
      }
      if (!enough_cuts) {
        continue;
      }
    }
    const PlanarRect centers = viaFeasibleCenters(bottom_layer, bottom_rect, top_layer, top_rect, overlap, shapes);
    if (centers.get_ll_x() > centers.get_ur_x() || centers.get_ll_y() > centers.get_ur_y()) {
      continue;
    }
    const auto x_grid = gridCoordinateInside(center_x0, centers.get_ll_x(), centers.get_ur_x(), grid);
    const auto y_grid = gridCoordinateInside(center_y0, centers.get_ll_y(), centers.get_ur_y(), grid);
    if (!x_grid || !y_grid) {
      continue;
    }
    const int32_t x = *x_grid;
    const int32_t y = *y_grid;
    const int64_t shift = std::abs(int64_t(x) - center_x0) + std::abs(int64_t(y) - center_y0);
    const int32_t margin = std::min({x - centers.get_ll_x(), centers.get_ur_x() - x, y - centers.get_ll_y(), centers.get_ur_y() - y});
    results.push_back({x, y, w, h, realized_cuts, shift, margin});
  }
  std::sort(results.begin(), results.end(), [](const ViaLandingCandidate& a, const ViaLandingCandidate& b) {
    if (a.cut_count != b.cut_count) {
      return a.cut_count > b.cut_count;
    }
    if (a.margin != b.margin) {
      return a.margin > b.margin;
    }
    if (a.shift != b.shift) {
      return a.shift < b.shift;
    }
    return std::tuple{a.width, a.height, a.x, a.y} < std::tuple{b.width, b.height, b.x, b.y};
  });
  return results;
}

}  // namespace ifp
