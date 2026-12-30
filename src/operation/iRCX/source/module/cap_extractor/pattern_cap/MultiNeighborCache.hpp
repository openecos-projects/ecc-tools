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
#include <array>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "CapResponseEvaluator.hpp"
#include "FiniteNeighbors.hpp"
#include "RankedNeighbors.hpp"
#include "TopoPool.hpp"

namespace ircx::pattern_cap {

class MultiNeighborCache
{
  struct Entry
  {
    const TopoEdge* edge;
    std::size_t owner;
    std::int64_t x0;
    std::int64_t x1;
    std::int64_t lo;
    std::int64_t hi;
    double coord;
  };
  struct BucketItem
  {
    double coord;
    std::int32_t x0;
    std::int32_t x1;
    std::int32_t lo;
    std::int32_t hi;
    std::uint32_t id;
  };
  struct Bucket
  {
    std::vector<BucketItem> items;
    double max_half_width = 0.0;
  };
  struct LayerIndex
  {
    std::vector<Bucket> buckets;
    std::vector<BucketItem> long_items;
    double long_max_half_width = 0.0;
    std::int64_t min_s = 0;
    std::int64_t max_s = -1;
    std::int64_t bucket_w = 8000;

    std::size_t bucketIdx(std::int64_t s) const
    {
      if (s <= min_s) return 0;
      const std::size_t b = static_cast<std::size_t>((s - min_s) / bucket_w);
      return b < buckets.size() ? b : (buckets.size() - 1);
    }
    std::int64_t bucketStart(std::size_t b) const { return min_s + static_cast<std::int64_t>(b) * bucket_w; }
  };

  static constexpr std::size_t kMaxSpanBuckets = 64;

  std::vector<Entry> entries_;
  std::unordered_map<const TopoEdge*, std::size_t> entry_ids_;
  std::map<std::pair<int32_t, bool>, LayerIndex> index_;
  std::unordered_map<int32_t, int> design_ordinals_;
  std::unordered_map<int, int32_t> ordinal_to_design_;
  static std::size_t ownerId(const TopoEdge& e)
  {
    return e.get_is_special_net() ? std::numeric_limits<std::size_t>::max() : static_cast<std::size_t>(e.get_net_idx());
  }

  int designOrdinal(int32_t lid) const
  {
    const auto it = design_ordinals_.find(lid);
    return it == design_ordinals_.end() ? 0 : it->second;
  }

  template <typename Fn>
  void forEachInWindow(const LayerIndex& lidx, double c_center, double c_half_span, std::int64_t s_lo,
                       std::int64_t s_hi, Fn&& fn) const
  {
    auto scan = [&](const std::vector<BucketItem>& items, double max_hw, bool dedup, std::int64_t b_start) {
      if (items.empty()) return;
      const double rad = c_half_span + max_hw;
      const double c_min = c_center - rad;
      const double c_max = c_center + rad;
      auto it = std::lower_bound(items.begin(), items.end(), c_min,
                                 [](const BucketItem& item, double x) { return item.coord < x; });
      for (; it != items.end() && it->coord <= c_max; ++it) {
        if (dedup && static_cast<std::int64_t>(it->lo) < b_start) continue;
        fn(*it);
      }
    };

    scan(lidx.long_items, lidx.long_max_half_width, false, 0);
    if (lidx.buckets.empty() || s_hi < lidx.min_s || s_lo > lidx.max_s) return;
    const std::size_t b0 = lidx.bucketIdx(s_lo);
    const std::size_t b1 = lidx.bucketIdx(s_hi);
    for (std::size_t b = b0; b <= b1; ++b) {
      scan(lidx.buckets[b].items, lidx.buckets[b].max_half_width, b > b0, lidx.bucketStart(b));
    }
  }

 public:
  enum class PieceKind : std::uint8_t
  {
    kNormal = 0,
    kZero = 1,
    kFallback = 2,
  };

  struct Piece
  {
    std::int64_t lo, hi;
    PieceKind kind = PieceKind::kNormal;
    const TopoEdge* left = nullptr;
    const TopoEdge* right = nullptr;
    const TopoEdge* finite = nullptr;
    CapResponseEvaluator::PieceGeometry geom{};
  };

  struct CrossPartner
  {
    const TopoEdge* edge;
    std::int64_t lo, hi;
    double gap_um;
    double abs_offset_um;
    int span;
    int signed_span = 0;
    double unshielded = 1.0;
  };

  explicit MultiNeighborCache(TopoPool& pool)
  {
    namespace gtl = boost::polygon;
    const std::size_t total_est = pool.get_edge_pool().size() + pool.get_special_edge_pool().size();
    entries_.reserve(total_est);
    entry_ids_.reserve(total_est);

    std::map<std::pair<int32_t, bool>, std::vector<std::size_t>> raw_ids;
    auto add = [&](const TopoEdge& edge) {
      if (!edge.get_is_wire()) return;
      const auto& r = edge.get_shape();
      const auto& seg = edge.get_line_segment();
      const bool horz = seg.get_is_horizontal();
      const std::int64_t a = horz ? gtl::yl(r) : gtl::xl(r);
      const std::int64_t b = horz ? gtl::yh(r) : gtl::xh(r);
      const std::size_t id = entries_.size();
      entry_ids_[&edge] = id;
      entries_.push_back(
          {&edge, ownerId(edge), a, b, seg.get_lower(), seg.get_upper(), static_cast<double>(seg.get_coord())});
      raw_ids[{edge.get_layer_idx(), horz}].push_back(id);
    };
    for (const auto& e : pool.get_edge_pool()) add(e);
    for (const auto& e : pool.get_special_edge_pool()) add(e);

    for (const auto& [key, ids] : raw_ids) {
      LayerIndex lidx;
      if (!ids.empty()) {
        std::int64_t min_s = std::numeric_limits<std::int64_t>::max();
        std::int64_t max_s = std::numeric_limits<std::int64_t>::min();
        for (std::size_t id : ids) {
          if (entries_[id].lo < min_s) min_s = entries_[id].lo;
          if (entries_[id].hi > max_s) max_s = entries_[id].hi;
        }
        lidx.min_s = min_s;
        lidx.max_s = max_s;
        const std::int64_t span = std::max<std::int64_t>(1, max_s - min_s + 1);
        const std::size_t target = std::clamp<std::size_t>(ids.size() / 512, 1, 512);
        lidx.bucket_w = std::max<std::int64_t>(
            4000, (span + static_cast<std::int64_t>(target) - 1) / static_cast<std::int64_t>(target));
        const std::size_t nb =
            std::max<std::size_t>(1, static_cast<std::size_t>((span + lidx.bucket_w - 1) / lidx.bucket_w));
        lidx.buckets.resize(nb);

        for (std::size_t id : ids) {
          const auto& e = entries_[id];
          const double hw = static_cast<double>(e.x1 - e.x0) * 0.5;
          const BucketItem item{e.coord,
                                static_cast<std::int32_t>(e.x0),
                                static_cast<std::int32_t>(e.x1),
                                static_cast<std::int32_t>(e.lo),
                                static_cast<std::int32_t>(e.hi),
                                static_cast<std::uint32_t>(id)};
          const std::size_t b0 = lidx.bucketIdx(e.lo);
          const std::size_t b1 = lidx.bucketIdx(e.hi);
          if (b1 - b0 + 1 > kMaxSpanBuckets) {
            lidx.long_items.push_back(item);
            if (hw > lidx.long_max_half_width) lidx.long_max_half_width = hw;
          } else {
            for (std::size_t b = b0; b <= b1; ++b) {
              auto& bk = lidx.buckets[b];
              bk.items.push_back(item);
              if (hw > bk.max_half_width) bk.max_half_width = hw;
            }
          }
        }
        auto by_coord = [](const BucketItem& a, const BucketItem& b) { return a.coord < b.coord; };
        std::sort(lidx.long_items.begin(), lidx.long_items.end(), by_coord);
        for (auto& bk : lidx.buckets) {
          std::sort(bk.items.begin(), bk.items.end(), by_coord);
        }
      }
      index_.emplace(key, std::move(lidx));
    }
  }

  // Assign physical bottom-to-top 1-based ordinals from FieldStack z-order (works cleanly
  // for non-numeric or aliased layer names such as TM, T4M2, RDL, ALPA).
  void setLayerOrder(const std::vector<int32_t>& ordered_design_lids)
  {
    design_ordinals_.clear();
    ordinal_to_design_.clear();
    int ord = 1;
    for (int32_t lid : ordered_design_lids) {
      if (lid <= 0 || design_ordinals_.count(lid)) continue;
      design_ordinals_[lid] = ord;
      ordinal_to_design_[ord] = lid;
      ++ord;
    }
  }

  int32_t layerAtSpan(int32_t base_lid, int signed_span) const
  {
    const int mo = designOrdinal(base_lid);
    if (mo == 0) return -1;
    const auto it = ordinal_to_design_.find(mo + signed_span);
    return it == ordinal_to_design_.end() ? -1 : it->second;
  }

  std::vector<CrossPartner> crossLayerPartners(const TopoEdge& master, std::int64_t lo, std::int64_t hi,
                                               double micron_per_dbu, int min_span, int max_span,
                                               double max_gap) const
  {
    namespace gtl = boost::polygon;
    std::vector<CrossPartner> out;
    if (micron_per_dbu <= 0.0) return out;

    const int mo = designOrdinal(master.get_layer_idx());
    if (mo == 0) return out;

    const bool m_horz = master.get_line_segment().get_is_horizontal();
    const auto found = index_.find({master.get_layer_idx(), m_horz});
    if (found == index_.end()) return out;
    const auto& m_idx = found->second;
    const auto& r = master.get_shape();
    const std::int64_t mx0 = m_horz ? gtl::yl(r) : gtl::xl(r);
    const std::int64_t mx1 = m_horz ? gtl::yh(r) : gtl::xh(r);
    const double center = static_cast<double>(master.get_line_segment().get_coord());

    auto sameLayerClear = [&](const LayerIndex& lidx, std::int64_t xlo, std::int64_t xhi, std::int64_t alo,
                              std::int64_t ahi, const TopoEdge* skip1, const TopoEdge* skip2) -> double {
      if (xhi <= xlo || ahi <= alo) return 1.0;
      const double mid = 0.5 * (static_cast<double>(xlo) + static_cast<double>(xhi));
      const double hspan = 0.5 * (static_cast<double>(xhi) - static_cast<double>(xlo));
      std::vector<std::pair<std::int64_t, std::int64_t>> blk;
      forEachInWindow(lidx, mid, hspan, alo, ahi, [&](const BucketItem& s) {
        if (s.x1 <= xlo || s.x0 >= xhi) return;
        const auto b0 = std::max<std::int64_t>(alo, s.lo);
        const auto b1 = std::min<std::int64_t>(ahi, s.hi);
        if (b1 <= b0) return;
        const TopoEdge* se = entries_[s.id].edge;
        if (se == skip1 || se == skip2) return;
        blk.emplace_back(b0, b1);
      });
      if (blk.empty()) return 1.0;
      std::sort(blk.begin(), blk.end());
      std::int64_t cov = 0, cs = blk[0].first, ce = blk[0].second;
      for (std::size_t i = 1; i < blk.size(); ++i) {
        if (blk[i].first > ce) {
          cov += ce - cs;
          cs = blk[i].first;
          ce = blk[i].second;
        } else {
          ce = std::max(ce, blk[i].second);
        }
      }
      cov += ce - cs;
      return std::max(0.0, 1.0 - static_cast<double>(cov) / static_cast<double>(ahi - alo));
    };

    const std::size_t m_owner = ownerId(master);
    const double c_hspan = max_gap / micron_per_dbu + static_cast<double>(mx1 - mx0) * 0.5;
    for (const auto& [key, idx] : index_) {
      if (key.second != m_horz) continue;
      const int oo = designOrdinal(key.first);
      if (oo == 0) continue;
      const int d = (oo > mo) ? (oo - mo) : (mo - oo);
      if (d < min_span || d > max_span) continue;

      forEachInWindow(idx, center, c_hspan, lo, hi, [&](const BucketItem& item) {
        if (item.lo >= hi || item.hi <= lo) return;
        const double gap = std::max({0.0, static_cast<double>(mx0 - item.x1) * micron_per_dbu,
                                     static_cast<double>(item.x0 - mx1) * micron_per_dbu});
        if (gap > max_gap) return;
        const std::int64_t a = std::max<std::int64_t>(lo, item.lo);
        const std::int64_t b = std::min<std::int64_t>(hi, item.hi);
        if (b <= a) return;
        const auto& e = entries_[item.id];
        if (e.edge == &master || e.owner == m_owner) return;
        double unsh = 1.0;
        if (gap > 0.0) {
          const std::int64_t m_lo = (item.x1 <= mx0) ? item.x0 : mx1;
          const std::int64_t m_hi = (item.x1 <= mx0) ? mx0 : item.x1;
          const std::int64_t o_lo = (item.x1 <= mx0) ? item.x1 : mx0;
          const std::int64_t o_hi = (item.x1 <= mx0) ? mx1 : item.x0;
          const double c_m = sameLayerClear(m_idx, m_lo, m_hi, a, b, &master, e.edge);
          const double c_o = sameLayerClear(idx, o_lo, o_hi, a, b, &master, e.edge);
          unsh = c_m * c_o;
          if (unsh <= 0.0) return;
        }
        const double abs_off =
            0.5 * std::abs(static_cast<double>((std::int64_t(item.x0) + std::int64_t(item.x1)) - (mx0 + mx1))) *
            micron_per_dbu;
        out.push_back({e.edge, a, b, gap, abs_off, d, oo - mo, unsh});
      });
    }
    return out;
  }

  double corridorCoverage(const TopoEdge& master, const TopoEdge& partner, std::int64_t lo, std::int64_t hi,
                          double micron_per_dbu, int span,
                          const std::unordered_map<int32_t, std::int64_t>* etch_delta_dbu = nullptr) const
  {
    namespace gtl = boost::polygon;
    if (micron_per_dbu <= 0.0 || hi <= lo) return 0.0;
    const int mo = designOrdinal(master.get_layer_idx());
    if (mo == 0) return 0.0;
    const int target = mo + span;
    if (target < 1) return 0.0;
    const auto it_tid = ordinal_to_design_.find(target);
    if (it_tid == ordinal_to_design_.end()) return 0.0;
    const int32_t tid = it_tid->second;

    const bool m_horz = master.get_line_segment().get_is_horizontal();
    const auto found = index_.find({tid, !m_horz});
    if (found == index_.end()) return 0.0;

    const auto& mr = master.get_shape();
    const auto& pr = partner.get_shape();
    const std::int64_t lo_c = std::min(m_horz ? gtl::yl(mr) : gtl::xl(mr), m_horz ? gtl::yl(pr) : gtl::xl(pr));
    const std::int64_t hi_c = std::max(m_horz ? gtl::yh(mr) : gtl::xh(mr), m_horz ? gtl::yh(pr) : gtl::xh(pr));
    const double corridor = static_cast<double>(hi_c - lo_c);
    if (corridor <= 0.0) return 0.0;

    std::int64_t d_etch = 0;
    if (etch_delta_dbu) {
      if (auto it_e = etch_delta_dbu->find(tid); it_e != etch_delta_dbu->end()) d_etch = it_e->second;
    }

    const auto& idx = found->second;
    const double c_mid = 0.5 * (static_cast<double>(lo) + static_cast<double>(hi));
    const double c_half = 0.5 * (static_cast<double>(hi) - static_cast<double>(lo)) +
                          static_cast<double>(std::max<std::int64_t>(0, d_etch));
    std::vector<std::tuple<std::int64_t, std::int64_t, double>> bands;
    forEachInWindow(idx, c_mid, c_half, lo_c, hi_c, [&](const BucketItem& e) {
      if (e.coord < static_cast<double>(lo) || e.coord > static_cast<double>(hi)) return;
      const double ov = static_cast<double>(std::min<std::int64_t>(hi_c, e.hi)) -
                        static_cast<double>(std::max<std::int64_t>(lo_c, e.lo));
      if (ov <= 0.0) return;
      const auto half = std::max<std::int64_t>(1, (std::int64_t(e.x1) - std::int64_t(e.x0)) / 2 + d_etch);
      const std::int64_t c = static_cast<std::int64_t>(e.coord);
      bands.emplace_back(c - half, c + half, std::min(1.0, ov / corridor));
    });
    if (bands.empty()) return 0.0;
    std::sort(bands.begin(), bands.end());
    double cov = 0.0;
    std::int64_t cs = std::get<0>(bands[0]), ce = std::get<1>(bands[0]);
    double cw = std::get<2>(bands[0]);
    for (std::size_t i = 1; i < bands.size(); ++i) {
      const auto s0 = std::get<0>(bands[i]);
      if (s0 > ce) {
        cov += static_cast<double>(ce - cs) * cw;
        cs = s0;
        ce = std::get<1>(bands[i]);
        cw = std::get<2>(bands[i]);
      } else {
        ce = std::max(ce, std::get<1>(bands[i]));
        cw = std::max(cw, std::get<2>(bands[i]));
      }
    }
    cov += static_cast<double>(ce - cs) * cw;
    return std::min(1.0, cov / static_cast<double>(hi - lo));
  }

  std::vector<Piece> pieces(const TopoEdge& master, std::int64_t lo, std::int64_t hi, double micron_per_dbu,
                            int32_t below_lid, int32_t above_lid, const CapResponseEvaluator& evaluator) const
  {
    namespace gtl = boost::polygon;
    const auto& r = master.get_shape();
    const bool m_horz = master.get_line_segment().get_is_horizontal();
    const std::int64_t mx0 = m_horz ? gtl::yl(r) : gtl::xl(r);
    const std::int64_t mx1 = m_horz ? gtl::yh(r) : gtl::xh(r);
    const auto& idx = index_.at({master.get_layer_idx(), m_horz});
    const double win_um = evaluator.lateralWindowUm();
    const double range = win_um / micron_per_dbu;
    const double center = static_cast<double>(master.get_line_segment().get_coord());
    const double c_hspan = range + static_cast<double>(mx1 - mx0) * 0.5;

    std::vector<RankedItem> sides[2];
    std::vector<std::pair<std::int64_t, std::int64_t>> masks;
    const auto master_id = entry_ids_.at(&master);
    const auto master_owner = ownerId(master);
    bool overlap = false;

    auto collect_within = [&](double r_limit, int side_mask, bool check_overlap) {
      if (side_mask & 1) sides[0].clear();
      if (side_mask & 2) sides[1].clear();
      if (check_overlap) {
        masks.clear();
        overlap = false;
      }
      const double hspan = r_limit + static_cast<double>(mx1 - mx0) * 0.5;
      forEachInWindow(idx, center, hspan, lo, hi, [&](const BucketItem& item) {
        if (item.lo >= hi || item.hi <= lo || item.id == master_id) return;
        const int side = item.x1 <= mx0 ? 0 : (item.x0 >= mx1 ? 1 : -1);
        if (side < 0) {
          if (!check_overlap) return;
          const auto& e = entries_[item.id];
          if (e.owner == master_owner && item.x0 == mx0 && item.x1 == mx1) {
            if (item.id < master_id) {
              masks.emplace_back(std::max<std::int64_t>(lo, item.lo), std::min<std::int64_t>(hi, item.hi));
            }
          } else {
            overlap = true;
          }
          return;
        }
        if (!(side_mask & (1 << side))) return;
        const double gap = static_cast<double>(side == 0 ? mx0 - item.x1 : item.x0 - mx1);
        if (gap > r_limit) return;
        sides[side].push_back({item.lo, item.hi, item.id, item.x0, item.x1});
      });
      if (const auto p_it = index_.find({master.get_layer_idx(), !m_horz}); p_it != index_.end()) {
        const double lon_mid = 0.5 * static_cast<double>(lo + hi);
        const double lon_half = 0.5 * static_cast<double>(hi - lo);
        const std::int64_t t_lo = mx0 - static_cast<std::int64_t>(std::ceil(r_limit));
        const std::int64_t t_hi = mx1 + static_cast<std::int64_t>(std::ceil(r_limit));
        forEachInWindow(p_it->second, lon_mid, lon_half, t_lo, t_hi, [&](const BucketItem& item) {
          if (item.id == master_id) return;
          const std::int64_t p_lo = item.x0;
          const std::int64_t p_hi = item.x1;
          if (p_lo >= hi || p_hi <= lo) return;
          const std::int64_t p_x0 = item.lo;
          const std::int64_t p_x1 = item.hi;
          // Strictly non-touching perpendicular segments act as lateral shields and sidewall targets.
          const int side = p_x1 < mx0 ? 0 : (p_x0 > mx1 ? 1 : -1);
          if (side < 0 || !(side_mask & (1 << side))) return;
          const double gap = static_cast<double>(side == 0 ? mx0 - p_x1 : p_x0 - mx1);
          if (gap > r_limit) return;
          sides[side].push_back({p_lo, p_hi, item.id, p_x0, p_x1});
        });
      }
    };

    auto build_side = [&](int s) -> std::vector<RankedRun> {
      if (s == 0) {
        std::sort(sides[0].begin(), sides[0].end(), [](const auto& a, const auto& b) {
          return a.x1 != b.x1 ? a.x1 > b.x1 : a.id < b.id;
        });
      } else {
        std::sort(sides[1].begin(), sides[1].end(), [](const auto& a, const auto& b) {
          return a.x0 != b.x0 ? a.x0 < b.x0 : a.id < b.id;
        });
      }
      return rankedRuns(lo, hi, sides[s]);
    };

    const double fast_range = std::min(range, 1.0 / micron_per_dbu);
    collect_within(fast_range, 3, true);
    std::vector<RankedRun> left = build_side(0);
    std::vector<RankedRun> right = build_side(1);
    auto fully_covered = [](const std::vector<RankedRun>& runs) {
      for (const auto& rr : runs) {
        if (rr.id == kNoNeighbor) return false;
      }
      return !runs.empty();
    };
    const int missing = (!fully_covered(left) ? 1 : 0) | (!fully_covered(right) ? 2 : 0);
    if (missing != 0) {
      collect_within(range, missing, false);
      if (missing & 1) left = build_side(0);
      if (missing & 2) right = build_side(1);
    }

    std::vector<Piece> out;
    out.reserve(left.size() + right.size());
    std::size_t i = 0, j = 0;
    while (i < left.size() && j < right.size()) {
      const auto a = std::max(left[i].lo, right[j].lo);
      const auto b = std::min(left[i].hi, right[j].hi);
      if (a < b) {
        Piece piece{a, b};
        piece.kind = overlap ? PieceKind::kFallback : PieceKind::kNormal;
        piece.geom.master_lid = master.get_layer_idx();
        piece.geom.below_lid = below_lid;
        piece.geom.above_lid = above_lid;
        piece.geom.master_width_um = static_cast<double>(mx1 - mx0) * micron_per_dbu;
        auto bind = [&](std::size_t id, bool low) {
          if (id == kNoNeighbor) return;
          const auto& entry = entries_[id];
          (low ? piece.left : piece.right) = entry.edge;
          const bool parallel = entry.edge->get_line_segment().get_is_horizontal() == m_horz;
          const auto x0 = parallel ? entry.x0 : entry.lo;
          const auto x1 = parallel ? entry.x1 : entry.hi;
          (low ? piece.geom.left : piece.geom.right) = signoff::LateralNeighbor{
              static_cast<double>(x1 - x0) * micron_per_dbu, static_cast<double>(low ? mx0 - x1 : x0 - mx1) * micron_per_dbu};
        };
        bind(left[i].id, true);
        bind(right[j].id, false);
        out.push_back(std::move(piece));
      }
      const auto end = std::min(left[i].hi, right[j].hi);
      if (left[i].hi == end) ++i;
      if (right[j].hi == end) ++j;
    }

    if (!masks.empty()) {
      std::sort(masks.begin(), masks.end());
      std::vector<std::pair<std::int64_t, std::int64_t>> merged;
      for (auto m : masks) {
        if (!merged.empty() && m.first <= merged.back().second) {
          merged.back().second = std::max(merged.back().second, m.second);
        } else {
          merged.push_back(m);
        }
      }
      std::vector<Piece> owned;
      for (const auto& part : out) {
        auto cursor = part.lo;
        for (auto m : merged) {
          const auto a = std::max(cursor, m.first);
          const auto b = std::min(part.hi, m.second);
          if (a >= b) continue;
          if (cursor < a) {
            auto copy = part;
            copy.lo = cursor;
            copy.hi = a;
            owned.push_back(std::move(copy));
          }
          owned.push_back({a, b, PieceKind::kZero});
          cursor = b;
        }
        if (cursor < part.hi) {
          auto copy = part;
          copy.lo = cursor;
          copy.hi = part.hi;
          owned.push_back(std::move(copy));
        }
      }
      out = std::move(owned);
    }

    std::vector<FiniteItem> candidates;
    const auto adj_layers = evaluator.adjacentFiniteLayers(master.get_layer_idx(), below_lid, above_lid);
    for (const auto& [layer_id, height] : adj_layers) {
      const auto found = index_.find({layer_id, m_horz});
      if (found == index_.end()) continue;
      forEachInWindow(found->second, center, c_hspan, lo, hi, [&](const BucketItem& item) {
        if (item.lo >= hi || item.hi <= lo) return;
        const double gap = static_cast<double>(std::max({std::int64_t(0), mx0 - item.x1, item.x0 - mx1}));
        if (gap > range) return;
        candidates.push_back({item.lo, item.hi, item.id, entries_[item.id].owner, static_cast<std::size_t>(layer_id),
                              item.x0, item.x1, gap, height});
      });
    }
    const auto runs = finiteRuns(lo, hi, candidates);
    std::vector<Piece> split;
    std::size_t pi = 0, rj = 0;
    while (pi < out.size() && rj < runs.size()) {
      const auto& rn = runs[rj];
      const auto a = std::max(out[pi].lo, rn.lo);
      const auto b = std::min(out[pi].hi, rn.hi);
      if (a < b) {
        auto part = out[pi];
        part.lo = a;
        part.hi = b;
        if (rn.id != kNoFiniteNeighbor && part.kind == PieceKind::kNormal) {
          const auto& e = entries_[rn.id];
          part.finite = e.edge;
          part.geom.finite_lid = e.edge->get_layer_idx();
          part.geom.finite_width_um = static_cast<double>(e.x1 - e.x0) * micron_per_dbu;
          part.geom.finite_offset_um =
              0.5 * static_cast<double>((e.x0 + e.x1) - (mx0 + mx1)) * micron_per_dbu;
        }
        split.push_back(std::move(part));
      }
      const auto end = std::min(out[pi].hi, rn.hi);
      if (out[pi].hi == end) ++pi;
      if (rn.hi == end) ++rj;
    }
    out = std::move(split);
    return out;
  }
};

}  // namespace ircx::pattern_cap
