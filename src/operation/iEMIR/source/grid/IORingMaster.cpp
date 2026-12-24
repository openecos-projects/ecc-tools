// SPDX-License-Identifier: MulanPSL-2.0
#include "IORingInternal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <numeric>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace iemir::io_detail {
namespace {

bool isRectOnFace(const Rect& box, LocalSide face, int32_t width, int32_t height)
{
  switch (face) {
    case LocalSide::kLeft:
      return box.low_x == 0;
    case LocalSide::kRight:
      return box.high_x == width;
    case LocalSide::kBottom:
      return box.low_y == 0;
    case LocalSide::kTop:
      return box.high_y == height;
  }
  return false;
}

double unionIntervalLength(std::vector<std::pair<int32_t, int32_t>> intervals)
{
  if (intervals.empty()) {
    return 0.0;
  }
  std::sort(intervals.begin(), intervals.end());
  int64_t total = 0;
  int64_t cur_lo = intervals.front().first;
  int64_t cur_hi = intervals.front().second;
  for (std::size_t i = 1; i < intervals.size(); ++i) {
    if (intervals[i].first <= cur_hi) {
      cur_hi = std::max<int64_t>(cur_hi, intervals[i].second);
    } else {
      total += cur_hi - cur_lo;
      cur_lo = intervals[i].first;
      cur_hi = intervals[i].second;
    }
  }
  total += cur_hi - cur_lo;
  return static_cast<double>(total);
}

using LayerScoreMap = std::map<int32_t, std::pair<double, std::string>>;

void collectPinBoundaryIntervals(MasterPinModel& pin, int32_t width, int32_t height, LayerScoreMap& out_layer_area)
{
  struct RawSpan
  {
    int32_t lo = 0;
    int32_t hi = 0;
    std::string layer_name;
  };
  std::map<std::pair<LocalSide, int32_t>, std::vector<RawSpan>> grouped;

  for (const auto& r : pin.rects) {
    const double area = static_cast<double>(static_cast<int64_t>(r.box.high_x) - r.box.low_x)
                        * static_cast<double>(static_cast<int64_t>(r.box.high_y) - r.box.low_y);
    auto& la = out_layer_area[r.layer_id];
    la.first += area;
    if (la.second.empty()) {
      la.second = r.layer_name;
    }
    if (r.box.low_x == 0 && r.box.high_y > r.box.low_y) {
      grouped[{LocalSide::kLeft, r.layer_id}].push_back(RawSpan{r.box.low_y, r.box.high_y, r.layer_name});
    }
    if (r.box.high_x == width && r.box.high_y > r.box.low_y) {
      grouped[{LocalSide::kRight, r.layer_id}].push_back(RawSpan{r.box.low_y, r.box.high_y, r.layer_name});
    }
    if (r.box.low_y == 0 && r.box.high_x > r.box.low_x) {
      grouped[{LocalSide::kBottom, r.layer_id}].push_back(RawSpan{r.box.low_x, r.box.high_x, r.layer_name});
    }
    if (r.box.high_y == height && r.box.high_x > r.box.low_x) {
      grouped[{LocalSide::kTop, r.layer_id}].push_back(RawSpan{r.box.low_x, r.box.high_x, r.layer_name});
    }
  }

  for (auto& [key, spans] : grouped) {
    std::sort(spans.begin(), spans.end(), [](const RawSpan& a, const RawSpan& b) {
      return a.lo != b.lo ? a.lo < b.lo : a.hi < b.hi;
    });
    int32_t cur_lo = spans.front().lo;
    int32_t cur_hi = spans.front().hi;
    const std::string& lname = spans.front().layer_name;
    for (std::size_t i = 1; i < spans.size(); ++i) {
      if (spans[i].lo <= cur_hi) {
        cur_hi = std::max(cur_hi, spans[i].hi);
      } else {
        pin.boundary_intervals.push_back(BoundaryInterval{key.first, key.second, lname, cur_lo, cur_hi});
        cur_lo = spans[i].lo;
        cur_hi = spans[i].hi;
      }
    }
    pin.boundary_intervals.push_back(BoundaryInterval{key.first, key.second, lname, cur_lo, cur_hi});
    pin.has_side_port[static_cast<std::size_t>(key.first)] = true;
  }
}

void mirrorSingleSidedSpacer(MasterPinModel& pin, bool master_vertical_ring_axis)
{
  // Narrow foundry PAD SPACER LEFs occasionally omit the opposite-side pin stub
  // (e.g. a 2 um spacer carrying only x=[0,1] stubs). Mirror strictly along the
  // master's consistent ring axis when exactly one ring face is present.
  const LocalSide ring_a = master_vertical_ring_axis ? LocalSide::kBottom : LocalSide::kLeft;
  const LocalSide ring_b = oppositeSide(ring_a);
  const bool has_a = pin.has_side_port[static_cast<std::size_t>(ring_a)];
  const bool has_b = pin.has_side_port[static_cast<std::size_t>(ring_b)];
  if (has_a == has_b) {
    return;
  }
  const LocalSide from_side = has_a ? ring_a : ring_b;
  const LocalSide to_side = has_a ? ring_b : ring_a;
  std::vector<BoundaryInterval> mirrored;
  for (const auto& iv : pin.boundary_intervals) {
    if (iv.side == from_side) {
      mirrored.push_back(BoundaryInterval{to_side, iv.layer_id, iv.layer_name, iv.lo, iv.hi});
    }
  }
  pin.boundary_intervals.insert(pin.boundary_intervals.end(), mirrored.begin(), mirrored.end());
  pin.has_side_port[static_cast<std::size_t>(to_side)] = true;
}

void computePrimaryLayerAndCenter(MasterPinModel& pin, IOMasterRole role, int32_t width, int32_t height,
                                  const LayerScoreMap& layer_area)
{
  LayerScoreMap ring_width_by_layer;
  LayerScoreMap all_boundary_by_layer;
  double w_sum = 0.0;
  double c_sum = 0.0;

  for (const auto& iv : pin.boundary_intervals) {
    const double w = static_cast<double>(static_cast<int64_t>(iv.hi) - iv.lo);
    all_boundary_by_layer[iv.layer_id].first += w;
    all_boundary_by_layer[iv.layer_id].second = iv.layer_name;

    const bool is_ring_face = pin.vertical_ring_axis ? (iv.side == LocalSide::kBottom || iv.side == LocalSide::kTop)
                                                     : (iv.side == LocalSide::kLeft || iv.side == LocalSide::kRight);
    if (role == IOMasterRole::kCorner || is_ring_face) {
      ring_width_by_layer[iv.layer_id].first += w;
      ring_width_by_layer[iv.layer_id].second = iv.layer_name;
    }
    if (is_ring_face) {
      const double mid = 0.5 * (static_cast<double>(iv.lo) + static_cast<double>(iv.hi));
      w_sum += w;
      c_sum += w * mid;
    }
  }

  const LayerScoreMap& metric = !ring_width_by_layer.empty()
                                    ? ring_width_by_layer
                                    : (!all_boundary_by_layer.empty() ? all_boundary_by_layer : layer_area);
  double best_score = -1.0;
  for (const auto& [lid, score_name] : metric) {
    if (score_name.first > best_score) {
      best_score = score_name.first;
      pin.primary_layer_id = lid;
      pin.primary_layer_name = score_name.second;
    }
  }

  if (w_sum > 0.0) {
    if (pin.vertical_ring_axis) {
      pin.ring_center_x = c_sum / w_sum;
      pin.ring_center_y = 0.5 * static_cast<double>(height);
    } else {
      pin.ring_center_x = 0.5 * static_cast<double>(width);
      pin.ring_center_y = c_sum / w_sum;
    }
    return;
  }

  double area_sum = 0.0;
  double cx_sum = 0.0;
  double cy_sum = 0.0;
  for (const auto& r : pin.rects) {
    const double a = static_cast<double>(static_cast<int64_t>(r.box.high_x) - r.box.low_x)
                     * static_cast<double>(static_cast<int64_t>(r.box.high_y) - r.box.low_y);
    area_sum += a;
    cx_sum += a * 0.5 * (static_cast<double>(r.box.low_x) + static_cast<double>(r.box.high_x));
    cy_sum += a * 0.5 * (static_cast<double>(r.box.low_y) + static_cast<double>(r.box.high_y));
  }
  pin.ring_center_x = area_sum > 0.0 ? cx_sum / area_sum : 0.5 * static_cast<double>(width);
  pin.ring_center_y = area_sum > 0.0 ? cy_sum / area_sum : 0.5 * static_cast<double>(height);
}

void extractCorePorts(MasterPinModel& pin, int32_t width, int32_t height)
{
  const std::array<LocalSide, 2> core_faces = pin.vertical_ring_axis
                                                  ? std::array<LocalSide, 2>{LocalSide::kLeft, LocalSide::kRight}
                                                  : std::array<LocalSide, 2>{LocalSide::kBottom, LocalSide::kTop};
  for (LocalSide face : core_faces) {
    std::vector<bool> in_port(pin.rects.size(), false);
    bool any_seed = false;
    for (std::size_t idx = 0; idx < pin.rects.size(); ++idx) {
      if (pin.rect_core_port_idx[idx] != kNoCorePort) {
        continue;
      }
      const auto& b = pin.rects[idx].box;
      if (!isRectOnRingFace(b, width, height, pin.vertical_ring_axis) && isRectOnFace(b, face, width, height)) {
        in_port[idx] = true;
        any_seed = true;
      }
    }
    if (!any_seed) {
      continue;
    }

    // Transitively include shorter connected fingers sharing port_index and layer_id
    // without pulling in ring-face rails.
    bool changed = true;
    while (changed) {
      changed = false;
      for (std::size_t j = 0; j < pin.rects.size(); ++j) {
        if (in_port[j] || pin.rect_core_port_idx[j] != kNoCorePort
            || isRectOnRingFace(pin.rects[j].box, width, height, pin.vertical_ring_axis)) {
          continue;
        }
        for (std::size_t i = 0; i < pin.rects.size(); ++i) {
          if (in_port[i] && pin.rects[j].port_index == pin.rects[i].port_index
              && pin.rects[j].layer_id == pin.rects[i].layer_id
              && rectsOverlapOrTouch(pin.rects[j].box, pin.rects[i].box)) {
            in_port[j] = true;
            changed = true;
            break;
          }
        }
      }
    }

    const std::size_t port_id = pin.core_ports.size();
    std::vector<std::pair<int32_t, int32_t>> face_intervals;
    int32_t span_min = std::numeric_limits<int32_t>::max();
    int32_t span_max = std::numeric_limits<int32_t>::min();
    double best_near_dist = std::numeric_limits<double>::max();
    int32_t anchor_normal = (face == LocalSide::kTop) ? height : (face == LocalSide::kRight ? width : 0);

    for (std::size_t idx = 0; idx < pin.rects.size(); ++idx) {
      if (!in_port[idx]) {
        continue;
      }
      pin.rect_core_port_idx[idx] = port_id;
      const auto& b = pin.rects[idx].box;
      if (!isRectOnFace(b, face, width, height)) {
        continue;
      }
      if (face == LocalSide::kTop || face == LocalSide::kBottom) {
        face_intervals.emplace_back(b.low_x, b.high_x);
        span_min = std::min(span_min, b.low_x);
        span_max = std::max(span_max, b.high_x);
        if (face == LocalSide::kTop && static_cast<double>(b.low_y) > pin.ring_center_y) {
          const double d = static_cast<double>(b.low_y) - pin.ring_center_y;
          if (d < best_near_dist) {
            best_near_dist = d;
            anchor_normal = b.low_y;
          }
        } else if (face == LocalSide::kBottom && static_cast<double>(b.high_y) < pin.ring_center_y) {
          const double d = pin.ring_center_y - static_cast<double>(b.high_y);
          if (d < best_near_dist) {
            best_near_dist = d;
            anchor_normal = b.high_y;
          }
        }
      } else {
        face_intervals.emplace_back(b.low_y, b.high_y);
        span_min = std::min(span_min, b.low_y);
        span_max = std::max(span_max, b.high_y);
        if (face == LocalSide::kRight && static_cast<double>(b.low_x) > pin.ring_center_x) {
          const double d = static_cast<double>(b.low_x) - pin.ring_center_x;
          if (d < best_near_dist) {
            best_near_dist = d;
            anchor_normal = b.low_x;
          }
        } else if (face == LocalSide::kLeft && static_cast<double>(b.high_x) < pin.ring_center_x) {
          const double d = pin.ring_center_x - static_cast<double>(b.high_x);
          if (d < best_near_dist) {
            best_near_dist = d;
            anchor_normal = b.high_x;
          }
        }
      }
    }

    const double union_w = unionIntervalLength(std::move(face_intervals));
    if (union_w > 0.0 && span_max > span_min) {
      CorePortModel cp;
      cp.face = face;
      cp.width_dbu = union_w;
      if (best_near_dist < std::numeric_limits<double>::max()) {
        cp.near_dist_dbu = best_near_dist;
      } else {
        const double face_coord = (face == LocalSide::kTop)
                                      ? static_cast<double>(height)
                                      : (face == LocalSide::kRight ? static_cast<double>(width) : 0.0);
        const double ring_coord
            = (face == LocalSide::kTop || face == LocalSide::kBottom) ? pin.ring_center_y : pin.ring_center_x;
        cp.near_dist_dbu = std::max(0.25 * union_w, std::abs(face_coord - ring_coord));
      }
      const int32_t span_mid = std::midpoint(span_min, span_max);
      cp.local_anchor = (face == LocalSide::kTop || face == LocalSide::kBottom) ? Point{span_mid, anchor_normal}
                                                                                : Point{anchor_normal, span_mid};
      pin.core_ports.push_back(cp);
    }
  }
}

}  // namespace

LocalSide oppositeSide(LocalSide side)
{
  switch (side) {
    case LocalSide::kLeft:
      return LocalSide::kRight;
    case LocalSide::kRight:
      return LocalSide::kLeft;
    case LocalSide::kBottom:
      return LocalSide::kTop;
    case LocalSide::kTop:
      return LocalSide::kBottom;
  }
  return LocalSide::kRight;
}

bool isSideAdjacent(LocalSide a, LocalSide b)
{
  const bool a_lr = (a == LocalSide::kLeft || a == LocalSide::kRight);
  const bool b_lr = (b == LocalSide::kLeft || b == LocalSide::kRight);
  return a_lr != b_lr;
}

bool findAdjacentSidePair(const std::vector<LocalSide>& sides, LocalSide& out_a, LocalSide& out_b)
{
  for (std::size_t i = 0; i < sides.size(); ++i) {
    for (std::size_t j = i + 1; j < sides.size(); ++j) {
      if (isSideAdjacent(sides[i], sides[j])) {
        out_a = sides[i];
        out_b = sides[j];
        return true;
      }
    }
  }
  return false;
}

int32_t narrowToInt32(int64_t value, const char* context)
{
  if (value < std::numeric_limits<int32_t>::min() || value > std::numeric_limits<int32_t>::max()) {
    throw std::overflow_error(std::string("Coordinate overflows int32_t DBU range in ") + context);
  }
  return static_cast<int32_t>(value);
}

Point roundPointD(PointD pt)
{
  return Point{narrowToInt32(std::llround(pt.x), "roundPointD.x"), narrowToInt32(std::llround(pt.y), "roundPointD.y")};
}

PointD inverseTransformLocalPointD(PointD chip_pt, const PlacedIOInstance& inst)
{
  const double tx = chip_pt.x - static_cast<double>(inst.origin.x);
  const double ty = chip_pt.y - static_cast<double>(inst.origin.y);
  const double w = static_cast<double>(inst.master_width);
  const double h = static_cast<double>(inst.master_height);
  switch (inst.orient) {
    case Orient::kN:
      return PointD{tx, ty};
    case Orient::kW:
      return PointD{ty, h - tx};
    case Orient::kS:
      return PointD{w - tx, h - ty};
    case Orient::kE:
      return PointD{w - ty, tx};
    case Orient::kFN:
      return PointD{w - tx, ty};
    case Orient::kFS:
      return PointD{tx, h - ty};
    case Orient::kFW:
      return PointD{ty, tx};
    case Orient::kFE:
      return PointD{w - ty, h - tx};
  }
  return PointD{tx, ty};
}

Box2x64 rectToBox2x64(const Rect& r)
{
  return Box2x64{
      static_cast<int64_t>(r.low_x) * 2,
      static_cast<int64_t>(r.low_y) * 2,
      static_cast<int64_t>(r.high_x) * 2,
      static_cast<int64_t>(r.high_y) * 2,
  };
}

Box2x64 wireSegmentBox2x64(const WireSegment& seg)
{
  const int64_t w = static_cast<int64_t>(seg.width);
  const int64_t min_x2 = static_cast<int64_t>(std::min(seg.start.x, seg.end.x)) * 2;
  const int64_t max_x2 = static_cast<int64_t>(std::max(seg.start.x, seg.end.x)) * 2;
  const int64_t min_y2 = static_cast<int64_t>(std::min(seg.start.y, seg.end.y)) * 2;
  const int64_t max_y2 = static_cast<int64_t>(std::max(seg.start.y, seg.end.y)) * 2;
  if (seg.start.y == seg.end.y) {
    return Box2x64{min_x2, min_y2 - w, max_x2, max_y2 + w};
  }
  return Box2x64{min_x2 - w, min_y2, max_x2 + w, max_y2};
}

bool rectsOverlapPositiveArea(const Rect& a, const Rect& b)
{
  return std::min<int64_t>(a.high_x, b.high_x) > std::max<int64_t>(a.low_x, b.low_x)
         && std::min<int64_t>(a.high_y, b.high_y) > std::max<int64_t>(a.low_y, b.low_y);
}

bool rectsOverlapOrTouch(const Rect& a, const Rect& b)
{
  return std::min<int64_t>(a.high_x, b.high_x) >= std::max<int64_t>(a.low_x, b.low_x)
         && std::min<int64_t>(a.high_y, b.high_y) >= std::max<int64_t>(a.low_y, b.low_y);
}

bool rectContainsPoint(const Rect& box, Point pt)
{
  return pt.x >= box.low_x && pt.x <= box.high_x && pt.y >= box.low_y && pt.y <= box.high_y;
}

bool rectStrictlyContainsPoint(const Rect& box, Point pt)
{
  return pt.x > box.low_x && pt.x < box.high_x && pt.y > box.low_y && pt.y < box.high_y;
}

bool isRectOnRingFace(const Rect& box, int32_t width, int32_t height, bool vertical_ring_axis)
{
  return vertical_ring_axis ? (box.low_y == 0 || box.high_y == height) : (box.low_x == 0 || box.high_x == width);
}

bool wireOverlapsRect(const WireSegment& seg, const Rect& chip_rect, WireRectOverlap* out)
{
  if (seg.width <= 0) {
    return false;
  }
  const Box2x64 wb = wireSegmentBox2x64(seg);
  const Box2x64 rb = rectToBox2x64(chip_rect);
  const int64_t ov_lo_x2 = std::max(wb.min_x, rb.min_x);
  const int64_t ov_hi_x2 = std::min(wb.max_x, rb.max_x);
  const int64_t ov_lo_y2 = std::max(wb.min_y, rb.min_y);
  const int64_t ov_hi_y2 = std::min(wb.max_y, rb.max_y);
  if (ov_hi_x2 <= ov_lo_x2 || ov_hi_y2 <= ov_lo_y2) {
    return false;
  }
  if (out != nullptr) {
    const int64_t mid_x = std::llround(0.25 * (static_cast<double>(ov_lo_x2) + static_cast<double>(ov_hi_x2)));
    const int64_t mid_y = std::llround(0.25 * (static_cast<double>(ov_lo_y2) + static_cast<double>(ov_hi_y2)));
    out->midpoint = Point{narrowToInt32(mid_x, "wireOverlapsRect.x"), narrowToInt32(mid_y, "wireOverlapsRect.y")};
    const int64_t trans2 = (seg.start.y == seg.end.y) ? (ov_hi_y2 - ov_lo_y2) : (ov_hi_x2 - ov_lo_x2);
    out->transverse_width_dbu = std::max(1.0, 0.5 * static_cast<double>(trans2));
  }
  return true;
}

bool viaSideOverlapsRect(const PhysicalVia& via, bool is_top, const Rect& chip_rect,
                         std::vector<detail::Box64>& scratch_boxes, double* out_contact_width)
{
  if (!via.has_explicit_landing_geometry) {
    if (!rectContainsPoint(chip_rect, via.location)) {
      return false;
    }
    if (out_contact_width != nullptr) {
      const int64_t cut_w = static_cast<int64_t>(via.cut_box.high_x) - static_cast<int64_t>(via.cut_box.low_x);
      const int64_t cut_h = static_cast<int64_t>(via.cut_box.high_y) - static_cast<int64_t>(via.cut_box.low_y);
      const int64_t cut_dim = (cut_w > 0 && cut_h > 0) ? std::min(cut_w, cut_h) : 1;
      *out_contact_width = static_cast<double>(std::max<int64_t>(1, cut_dim));
    }
    return true;
  }

  scratch_boxes.clear();
  detail::collectViaLandingBoxes(via, is_top, scratch_boxes);
  for (const auto& vb : scratch_boxes) {
    const int64_t ov_x = std::min<int64_t>(vb.max_x, chip_rect.high_x) - std::max<int64_t>(vb.min_x, chip_rect.low_x);
    const int64_t ov_y = std::min<int64_t>(vb.max_y, chip_rect.high_y) - std::max<int64_t>(vb.min_y, chip_rect.low_y);
    if (ov_x > 0 && ov_y > 0) {
      if (out_contact_width != nullptr) {
        *out_contact_width = static_cast<double>(std::max<int64_t>(1, std::min(ov_x, ov_y)));
      }
      return true;
    }
  }
  return false;
}

MasterModel buildMasterModel(const std::string& master_name, IOMasterRole role, int32_t width, int32_t height,
                             const std::vector<LocalPinRect>& raw_rects)
{
  MasterModel model;
  model.master_name = master_name;
  model.width = width;
  model.height = height;

  for (const auto& r : raw_rects) {
    if (r.box.high_x <= r.box.low_x || r.box.high_y <= r.box.low_y) {
      continue;
    }
    auto& pin = model.pins[r.pin_name];
    if (pin.pin_name.empty()) {
      pin.pin_name = r.pin_name;
      pin.pin_type = r.pin_type;
    }
    pin.rects.push_back(r);
  }

  std::size_t lr_pin_count = 0;
  std::size_t bt_only_pin_count = 0;
  std::map<std::string, LayerScoreMap> pin_layer_area;

  for (auto& [pin_name, pin] : model.pins) {
    collectPinBoundaryIntervals(pin, width, height, pin_layer_area[pin_name]);
    const bool has_lr = pin.has_side_port[static_cast<std::size_t>(LocalSide::kLeft)]
                        || pin.has_side_port[static_cast<std::size_t>(LocalSide::kRight)];
    const bool has_bt = pin.has_side_port[static_cast<std::size_t>(LocalSide::kBottom)]
                        || pin.has_side_port[static_cast<std::size_t>(LocalSide::kTop)];
    if (has_lr) {
      ++lr_pin_count;
    } else if (has_bt) {
      ++bt_only_pin_count;
    }
  }

  model.master_vertical_ring_axis = (lr_pin_count == 0 && bt_only_pin_count > 0);

  for (auto& [pin_name, pin] : model.pins) {
    if (role == IOMasterRole::kSpacer) {
      mirrorSingleSidedSpacer(pin, model.master_vertical_ring_axis);
    }
    const bool has_lr = pin.has_side_port[static_cast<std::size_t>(LocalSide::kLeft)]
                        || pin.has_side_port[static_cast<std::size_t>(LocalSide::kRight)];
    const bool has_bt = pin.has_side_port[static_cast<std::size_t>(LocalSide::kBottom)]
                        || pin.has_side_port[static_cast<std::size_t>(LocalSide::kTop)];
    pin.vertical_ring_axis = (role == IOMasterRole::kSpacer) ? model.master_vertical_ring_axis : (!has_lr && has_bt);

    computePrimaryLayerAndCenter(pin, role, width, height, pin_layer_area[pin_name]);

    pin.rect_core_port_idx.assign(pin.rects.size(), kNoCorePort);
    if (role != IOMasterRole::kCorner) {
      extractCorePorts(pin, width, height);
    }
  }

  return model;
}

void localSideToChipFace(LocalSide side, const PlacedIOInstance& inst, int32_t local_lo, int32_t local_hi,
                         bool& out_is_vertical, int64_t& out_coord, int& out_normal_sign, int64_t& out_lo,
                         int64_t& out_hi)
{
  Point lp0{};
  Point lp1{};
  int lnx = 0;
  int lny = 0;
  switch (side) {
    case LocalSide::kLeft:
      lp0 = {0, local_lo};
      lp1 = {0, local_hi};
      lnx = -1;
      break;
    case LocalSide::kRight:
      lp0 = {inst.master_width, local_lo};
      lp1 = {inst.master_width, local_hi};
      lnx = 1;
      break;
    case LocalSide::kBottom:
      lp0 = {local_lo, 0};
      lp1 = {local_hi, 0};
      lny = -1;
      break;
    case LocalSide::kTop:
      lp0 = {local_lo, inst.master_height};
      lp1 = {local_hi, inst.master_height};
      lny = 1;
      break;
  }
  const Point cp0 = transformLocalPoint(lp0, inst);
  const Point cp1 = transformLocalPoint(lp1, inst);
  const auto [nx, ny] = transformLocalNormal(lnx, lny, inst.orient);
  if (nx != 0) {
    out_is_vertical = true;
    out_coord = cp0.x;
    out_normal_sign = nx;
    out_lo = std::min<int64_t>(cp0.y, cp1.y);
    out_hi = std::max<int64_t>(cp0.y, cp1.y);
  } else {
    out_is_vertical = false;
    out_coord = cp0.y;
    out_normal_sign = ny;
    out_lo = std::min<int64_t>(cp0.x, cp1.x);
    out_hi = std::max<int64_t>(cp0.x, cp1.x);
  }
}

std::pair<double, double> chipOverlapToLocalInterval(const PlacedIOInstance& inst, LocalSide side, bool is_vertical,
                                                     int64_t coord, int64_t ov_lo, int64_t ov_hi)
{
  const PointD c0 = is_vertical ? PointD{static_cast<double>(coord), static_cast<double>(ov_lo)}
                                : PointD{static_cast<double>(ov_lo), static_cast<double>(coord)};
  const PointD c1 = is_vertical ? PointD{static_cast<double>(coord), static_cast<double>(ov_hi)}
                                : PointD{static_cast<double>(ov_hi), static_cast<double>(coord)};
  const PointD l0 = inverseTransformLocalPointD(c0, inst);
  const PointD l1 = inverseTransformLocalPointD(c1, inst);
  if (side == LocalSide::kLeft || side == LocalSide::kRight) {
    return {std::min(l0.y, l1.y), std::max(l0.y, l1.y)};
  }
  return {std::min(l0.x, l1.x), std::max(l0.x, l1.x)};
}

double distanceFromSharedCorner(LocalSide side, double local_mid, int32_t width, int32_t height, LocalSide other_side)
{
  const double corner_x
      = (side == LocalSide::kRight || other_side == LocalSide::kRight) ? static_cast<double>(width) : 0.0;
  const double corner_y
      = (side == LocalSide::kTop || other_side == LocalSide::kTop) ? static_cast<double>(height) : 0.0;
  return (side == LocalSide::kLeft || side == LocalSide::kRight) ? std::abs(local_mid - corner_y)
                                                                 : std::abs(local_mid - corner_x);
}

std::vector<std::pair<std::size_t, std::size_t>> pairSpacerLanes(const std::vector<SpacerLane>& side_a,
                                                                 const std::vector<SpacerLane>& side_b)
{
  std::vector<std::pair<std::size_t, std::size_t>> pairs;
  if (side_a.empty() || side_b.empty()) {
    return pairs;
  }

  auto laneOverlap = [](const SpacerLane& x, const SpacerLane& y) -> double {
    return std::min(x.local_hi, y.local_hi) - std::max(x.local_lo, y.local_lo);
  };
  auto laneMidDiff = [](const SpacerLane& x, const SpacerLane& y) -> double {
    return std::abs(0.5 * (x.local_lo + x.local_hi) - 0.5 * (y.local_lo + y.local_hi));
  };

  auto findBestPartner = [&](const SpacerLane& src, const std::vector<SpacerLane>& pool) -> std::size_t {
    std::size_t best = pool.size();
    double best_ov = 0.0;
    double best_diff = std::numeric_limits<double>::max();
    for (std::size_t idx = 0; idx < pool.size(); ++idx) {
      if (pool[idx].layer_id != src.layer_id) {
        continue;
      }
      const double ov = laneOverlap(src, pool[idx]);
      if (ov <= 0.0) {
        continue;
      }
      const double diff = laneMidDiff(src, pool[idx]);
      if (ov > best_ov + 1e-6 || (std::abs(ov - best_ov) <= 1e-6 && diff < best_diff)) {
        best_ov = ov;
        best_diff = diff;
        best = idx;
      }
    }
    return best;
  };

  std::vector<bool> b_matched(side_b.size(), false);
  for (std::size_t i = 0; i < side_a.size(); ++i) {
    const std::size_t best_j = findBestPartner(side_a[i], side_b);
    if (best_j < side_b.size()) {
      b_matched[best_j] = true;
      pairs.emplace_back(i, best_j);
    }
  }
  for (std::size_t j = 0; j < side_b.size(); ++j) {
    if (b_matched[j]) {
      continue;
    }
    const std::size_t best_i = findBestPartner(side_b[j], side_a);
    if (best_i < side_a.size()) {
      pairs.emplace_back(best_i, j);
    }
  }
  return pairs;
}

}  // namespace iemir::io_detail
