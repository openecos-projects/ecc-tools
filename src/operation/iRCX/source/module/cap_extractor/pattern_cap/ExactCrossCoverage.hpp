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
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace ircx::pattern_cap {

// Rectangles are expressed in query-axis coordinates, without a raster origin.
// 2D strip-bucketed by the orthogonal (fixed) coordinate with short/long split
// so queries only inspect local geometry (exact bit-for-bit match to flat scan).
class ExactCrossCoverage
{
 public:
  using Coordinate = std::int64_t;
  using Span = std::pair<Coordinate, Coordinate>;

 private:
  struct Rect
  {
    Coordinate lo, hi, flo, fhi;
  };
  struct Strip
  {
    std::vector<Rect> short_rects;
    std::vector<Rect> long_rects;
    Coordinate short_max_w = 0;
    Coordinate long_max_w = 0;
  };

  static constexpr Coordinate kLongLenThreshold = 8000;
  static constexpr std::size_t kMaxWideStrips = 16;

  std::vector<Rect> rectangles_;
  std::vector<Strip> strips_;
  std::vector<Rect> wide_rects_;
  Coordinate wide_max_w_ = 0;
  Coordinate min_f_ = 0;
  Coordinate max_f_ = -1;
  Coordinate strip_w_ = 4000;
  bool built_ = false;

  std::size_t stripIdx(Coordinate f) const
  {
    if (f <= min_f_) return 0;
    const std::size_t idx = static_cast<std::size_t>((f - min_f_) / strip_w_);
    return idx < strips_.size() ? idx : (strips_.size() - 1);
  }

  static void collectFromVec(const std::vector<Rect>& vec, Coordinate max_w, Coordinate lo, Coordinate hi,
                             Coordinate fixed, Coordinate extension, std::vector<Span>& spans)
  {
    if (vec.empty()) return;
    auto first = std::lower_bound(vec.begin(), vec.end(), lo - max_w - extension,
                                  [](const Rect& r, Coordinate x) { return r.lo < x; });
    for (auto it = first; it != vec.end() && it->lo < hi + extension; ++it) {
      if (it->hi + extension <= lo || fixed < it->flo || fixed > it->fhi) continue;
      spans.emplace_back(std::max(lo, it->lo - extension), std::min(hi, it->hi + extension));
    }
  }

  static void collectPhysicalFromVec(const std::vector<Rect>& vec, Coordinate max_w, Coordinate lo, Coordinate hi,
                                     Coordinate fixed, Coordinate reach, std::vector<Span>& raw)
  {
    if (vec.empty()) return;
    auto first = std::lower_bound(vec.begin(), vec.end(), lo - max_w - reach,
                                  [](const Rect& r, Coordinate x) { return r.lo < x; });
    for (auto it = first; it != vec.end() && it->lo < hi + reach; ++it) {
      if (it->hi <= lo - reach || fixed < it->flo || fixed > it->fhi) continue;
      raw.emplace_back(it->lo, it->hi);
    }
  }

 public:
  void add(Coordinate lo, Coordinate hi, Coordinate flo, Coordinate fhi)
  {
    if (hi <= lo || fhi <= flo) return;
    rectangles_.push_back({lo, hi, flo, fhi});
    built_ = false;
  }

  void build()
  {
    strips_.clear();
    wide_rects_.clear();
    wide_max_w_ = 0;
    if (rectangles_.empty()) {
      min_f_ = 0;
      max_f_ = -1;
      built_ = true;
      return;
    }

    min_f_ = std::numeric_limits<Coordinate>::max();
    max_f_ = std::numeric_limits<Coordinate>::min();
    for (const auto& r : rectangles_) {
      if (r.flo < min_f_) min_f_ = r.flo;
      if (r.fhi > max_f_) max_f_ = r.fhi;
    }

    const Coordinate span_f = std::max<Coordinate>(1, max_f_ - min_f_ + 1);
    const std::size_t target_strips = std::clamp<std::size_t>(rectangles_.size() / 256, 1, 1024);
    strip_w_ = std::max<Coordinate>(2000, (span_f + static_cast<Coordinate>(target_strips) - 1)
                                              / static_cast<Coordinate>(target_strips));
    const std::size_t num_strips = static_cast<std::size_t>((span_f + strip_w_ - 1) / strip_w_);
    strips_.resize(std::max<std::size_t>(1, num_strips));

    for (const auto& r : rectangles_) {
      const std::size_t s0 = stripIdx(r.flo);
      const std::size_t s1 = stripIdx(r.fhi);
      const Coordinate w = r.hi - r.lo;
      if (s1 - s0 + 1 > kMaxWideStrips) {
        wide_rects_.push_back(r);
        if (w > wide_max_w_) wide_max_w_ = w;
      } else {
        const bool is_long = (w > kLongLenThreshold);
        for (std::size_t s = s0; s <= s1; ++s) {
          auto& st = strips_[s];
          if (is_long) {
            st.long_rects.push_back(r);
            if (w > st.long_max_w) st.long_max_w = w;
          } else {
            st.short_rects.push_back(r);
            if (w > st.short_max_w) st.short_max_w = w;
          }
        }
      }
    }

    auto by_lo = [](const Rect& a, const Rect& b) { return a.lo < b.lo; };
    std::sort(wide_rects_.begin(), wide_rects_.end(), by_lo);
    for (auto& st : strips_) {
      std::sort(st.short_rects.begin(), st.short_rects.end(), by_lo);
      std::sort(st.long_rects.begin(), st.long_rects.end(), by_lo);
    }

    std::vector<Rect>().swap(rectangles_);
    built_ = true;
  }

  std::vector<Span> query(Coordinate lo, Coordinate hi, Coordinate fixed, Coordinate extension = 0) const
  {
    if (!built_) throw std::logic_error("exact crossing index not built");
    if (extension < 0) throw std::invalid_argument("negative crossing extension");
    if (hi <= lo || strips_.empty() || fixed < min_f_ || fixed > max_f_) return {};

    std::vector<Span> spans;
    const auto& st = strips_[stripIdx(fixed)];
    collectFromVec(st.short_rects, st.short_max_w, lo, hi, fixed, extension, spans);
    collectFromVec(st.long_rects, st.long_max_w, lo, hi, fixed, extension, spans);
    collectFromVec(wide_rects_, wide_max_w_, lo, hi, fixed, extension, spans);
    if (spans.empty()) return {};

    std::sort(spans.begin(), spans.end(), [](const Span& a, const Span& b) { return a.first < b.first; });
    std::vector<Span> merged;
    merged.reserve(spans.size());
    for (const auto& span : spans) {
      if (merged.empty() || merged.back().second < span.first) {
        merged.push_back(span);
      } else {
        merged.back().second = std::max(merged.back().second, span.second);
      }
    }
    return merged;
  }

  std::vector<Span> queryFringe(Coordinate lo, Coordinate hi, Coordinate fixed, Coordinate extension) const
  {
    if (!built_) throw std::logic_error("exact crossing index not built");
    if (extension < 0 || extension > std::numeric_limits<std::int32_t>::max())
      throw std::invalid_argument("fringe extension outside DBU range");
    if (extension == 0) return query(lo, hi, fixed);
    if (hi <= lo || strips_.empty() || fixed < min_f_ || fixed > max_f_) return {};

    const Coordinate reach = 4 * extension;
    std::vector<Span> raw;
    const auto& st = strips_[stripIdx(fixed)];
    collectPhysicalFromVec(st.short_rects, st.short_max_w, lo, hi, fixed, reach, raw);
    collectPhysicalFromVec(st.long_rects, st.long_max_w, lo, hi, fixed, reach, raw);
    collectPhysicalFromVec(wide_rects_, wide_max_w_, lo, hi, fixed, reach, raw);
    if (raw.empty()) return {};

    std::sort(raw.begin(), raw.end(), [](const Span& a, const Span& b) { return a.first < b.first; });
    std::vector<Span> physical;
    physical.reserve(raw.size());
    for (const auto& iv : raw) {
      if (physical.empty() || physical.back().second < iv.first) {
        physical.push_back(iv);
      } else {
        physical.back().second = std::max(physical.back().second, iv.second);
      }
    }

    auto margin = [&](Coordinate gap) -> Coordinate {
      if (gap >= reach) return extension;
      const long double g = static_cast<long double>(gap);
      return std::llround(g * 0.5L - g * g / (16.0L * static_cast<long double>(extension)));
    };
    std::vector<Span> out;
    out.reserve(physical.size());
    for (std::size_t i = 0; i < physical.size(); ++i) {
      const auto& interval = physical[i];
      const Coordinate left = i ? margin(interval.first - physical[i - 1].second) : extension;
      const Coordinate right = i + 1 < physical.size() ? margin(physical[i + 1].first - interval.second) : extension;
      const Coordinate a = std::max(lo, interval.first - left);
      const Coordinate b = std::min(hi, interval.second + right);
      if (a < b) out.emplace_back(a, b);
    }
    return out;
  }
};

}  // namespace ircx::pattern_cap
