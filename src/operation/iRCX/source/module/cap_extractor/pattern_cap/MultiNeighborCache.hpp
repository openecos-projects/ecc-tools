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
#include <atomic>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "FiniteNeighbors.hpp"
#include "FinitePatternTable.hpp"
#include "LayerTable.hpp"
#include "PatternCapConfig.hpp"
#include "PatternCapacitanceTable.hpp"
#include "ProcessBinding.hpp"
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
  std::atomic<std::int64_t> spans_{0}, total_dbu_{0}, duplicate_dbu_{0}, overlap_spans_{0}, overlap_dbu_{0},
      field_fallback_spans_{0}, field_fallback_dbu_{0};
  std::map<std::pair<int32_t, bool>, LayerIndex> index_;
  std::unordered_map<int32_t, std::string> design_names_;
  std::unordered_map<int32_t, int> design_ordinals_;
  std::unordered_map<int, int32_t> ordinal_to_design_;
  int rank_ = 1;
  bool shielded_xlayer_ = true;
  bool full_shield_xlayer_ = true;
  std::shared_ptr<const PatternCapLibrary> library_;
  std::shared_ptr<const FinitePatternLibrary> finite_library_;
  LayerTable* layers_ = nullptr;
  std::atomic<std::int64_t> finite_dbu_{0}, multiple_finite_dbu_{0};
  mutable std::array<std::atomic<std::int64_t>, 3> finite_queries_{}, finite_query_dbu_{};
  mutable std::array<std::atomic<std::int64_t>, 3> library_queries_{};
  mutable std::array<std::atomic<std::int64_t>, 3> library_dbu_{};

  static std::size_t ownerId(const TopoEdge& e)
  {
    return e.get_is_special_net() ? std::numeric_limits<std::size_t>::max() : static_cast<std::size_t>(e.get_net_idx());
  }

  std::string designName(int32_t lid) const
  {
    const auto it = design_names_.find(lid);
    return it == design_names_.end() ? std::string{} : it->second;
  }

  int designOrdinal(int32_t lid) const
  {
    const auto it = design_ordinals_.find(lid);
    return it == design_ordinals_.end() ? 0 : it->second;
  }

  std::string processNameForDesign(int32_t lid) const
  {
    if (!layers_) return {};
    const auto* p = findProcessLayerName(*layers_, lid);
    return p ? *p : std::string{};
  }

  int32_t processNameToDesignId(const std::string& proc_name) const
  {
    if (!layers_) return -1;
    const auto& p2d = layers_->get_process_name_to_design_name_map();
    const auto it_d = p2d.find(proc_name);
    if (it_d == p2d.end()) return -1;
    const auto& d2i = layers_->get_design_name_to_idx_map();
    const auto it_i = d2i.find(it_d->second);
    return it_i == d2i.end() ? -1 : it_i->second;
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
  struct Piece
  {
    std::int64_t lo, hi;
    std::vector<const TopoEdge*> neighbors;
    std::string key;
    std::size_t nleft = 0;
    const TopoEdge* finite = nullptr;
    std::string finite_key;
  };

  struct CrossPartner
  {
    const TopoEdge* edge;
    std::int64_t lo, hi;
    double gap_um;
    std::string pair;
    int span;
    int signed_span = 0;
    double unshielded = 1.0;
  };

  MultiNeighborCache(TopoPool& pool, LayerTable* layers) : layers_(layers)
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

    if (layers_) {
      std::vector<int32_t> sorted_lids;
      for (const auto& [lid, nm] : layers_->get_design_idx_to_name_map()) {
        design_names_[lid] = nm;
        if (lid > 0) sorted_lids.push_back(lid);
      }
      std::sort(sorted_lids.begin(), sorted_lids.end());
      setLayerOrder(sorted_lids);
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

  void bindCorner(const PatternCapConfig& cfg, std::shared_ptr<const PatternCapLibrary> base_lib,
                  std::shared_ptr<const FinitePatternLibrary> finite_lib)
  {
    if (!base_lib) {
      throw std::runtime_error("missing base PatternCapLibrary");
    }
    if (cfg.multi_rank < 1 || cfg.multi_rank > 3) {
      throw std::runtime_error("invalid multi_rank: must be in [1, 3]");
    }
    if (finite_lib && base_lib->separatedCrossing() != finite_lib->separatedCrossing()) {
      throw std::runtime_error("base and finite tables use different crossing-component formats");
    }
    rank_ = cfg.multi_rank;
    shielded_xlayer_ = cfg.xlayer_shielded;
    full_shield_xlayer_ = (cfg.xlayer_shield_mode == "full");
    library_ = std::move(base_lib);
    finite_library_ = std::move(finite_lib);
  }

  void recordFieldFallback(std::int64_t length)
  {
    ++field_fallback_spans_;
    field_fallback_dbu_ += length;
  }

  bool separatedCrossing() const { return library_ && library_->separatedCrossing(); }

  std::vector<CrossPartner> crossLayerPartners(const TopoEdge& master, std::int64_t lo, std::int64_t hi,
                                               double micron_per_dbu, int min_span, int max_span,
                                               double max_gap) const
  {
    namespace gtl = boost::polygon;
    std::vector<CrossPartner> out;
    if (!layers_ || micron_per_dbu <= 0.0) return out;
    const bool shielded = shielded_xlayer_;

    const std::string mname = designName(master.get_layer_idx());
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
      const std::string oname = designName(key.first);
      const std::string pair = (oo > mo) ? (mname + "-" + oname) : (oname + "-" + mname);

      forEachInWindow(idx, center, c_hspan, lo, hi, [&](const BucketItem& item) {
        if (item.lo >= hi || item.hi <= lo) return;
        const double gap = std::max({0.0, static_cast<double>(mx0 - item.x1) * micron_per_dbu,
                                     static_cast<double>(item.x0 - mx1) * micron_per_dbu});
        if (gap > max_gap) return;
        if (shielded && gap <= 0.0) return;
        const std::int64_t a = std::max<std::int64_t>(lo, item.lo);
        const std::int64_t b = std::min<std::int64_t>(hi, item.hi);
        if (b <= a) return;
        const auto& e = entries_[item.id];
        if (e.edge == &master || e.owner == m_owner) return;
        double unsh = 1.0;
        if (shielded) {
          if (full_shield_xlayer_) {
            const std::int64_t m_lo = (item.x1 <= mx0) ? item.x0 : mx1;
            const std::int64_t m_hi = (item.x1 <= mx0) ? mx0 : item.x1;
            const std::int64_t o_lo = (item.x1 <= mx0) ? item.x1 : mx0;
            const std::int64_t o_hi = (item.x1 <= mx0) ? mx1 : item.x0;
            const double c_m = sameLayerClear(m_idx, m_lo, m_hi, a, b, &master, e.edge);
            const double c_o = sameLayerClear(idx, o_lo, o_hi, a, b, &master, e.edge);
            unsh = c_m * c_o;
          } else {
            const std::int64_t gx0 = (item.x1 <= mx0) ? item.x1 : mx1;
            const std::int64_t gx1 = (item.x1 <= mx0) ? mx0 : item.x0;
            const double c_m = sameLayerClear(m_idx, gx0, gx1, a, b, &master, e.edge);
            const double c_o = sameLayerClear(idx, gx0, gx1, a, b, &master, e.edge);
            unsh = c_m * c_o;
          }
          if (unsh <= 0.0) return;
        }
        out.push_back({e.edge, a, b, gap, pair, d, oo - mo, unsh});
      });
    }
    return out;
  }

  double corridorCoverage(const TopoEdge& master, const TopoEdge& partner, std::int64_t lo, std::int64_t hi,
                          double micron_per_dbu, int span,
                          const std::unordered_map<int32_t, std::int64_t>* etch_delta_dbu = nullptr) const
  {
    if (!layers_ || micron_per_dbu <= 0.0 || hi <= lo) return 0.0;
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

    const std::int64_t lo_c = std::min(master.get_line_segment().get_coord(), partner.get_line_segment().get_coord());
    const std::int64_t hi_c = std::max(master.get_line_segment().get_coord(), partner.get_line_segment().get_coord());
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

  double layerCoverage(const TopoEdge& master, std::int64_t lo, std::int64_t hi, double micron_per_dbu, int span,
                       const std::unordered_map<int32_t, std::int64_t>* etch_delta_dbu = nullptr) const
  {
    if (!layers_ || micron_per_dbu <= 0.0 || hi <= lo) return 0.0;
    const int mo = designOrdinal(master.get_layer_idx());
    if (mo == 0) return 0.0;
    const int target = mo + span;
    if (target < 1) return 0.0;
    const auto it_tid = ordinal_to_design_.find(target);
    if (it_tid == ordinal_to_design_.end()) return 0.0;
    return layerCoverageForDesignId(master, lo, hi, micron_per_dbu, it_tid->second, etch_delta_dbu);
  }

  double layerCoverageForDesignId(const TopoEdge& master, std::int64_t lo, std::int64_t hi, double micron_per_dbu,
                                  int32_t tid,
                                  const std::unordered_map<int32_t, std::int64_t>* etch_delta_dbu = nullptr) const
  {
    namespace gtl = boost::polygon;
    if (!layers_ || micron_per_dbu <= 0.0 || hi <= lo || tid <= 0) return 0.0;

    std::int64_t d_etch = 0;
    if (etch_delta_dbu) {
      if (auto it_e = etch_delta_dbu->find(tid); it_e != etch_delta_dbu->end()) d_etch = it_e->second;
    }

    const bool m_horz = master.get_line_segment().get_is_horizontal();
    const double my = static_cast<double>(master.get_line_segment().get_coord());
    const auto& mr = master.get_shape();
    const std::int64_t mx0 = m_horz ? gtl::yl(mr) : gtl::xl(mr);
    const std::int64_t mx1 = m_horz ? gtl::yh(mr) : gtl::xh(mr);
    std::vector<std::pair<std::int64_t, std::int64_t>> bands;

    if (const auto found = index_.find({tid, !m_horz}); found != index_.end()) {
      const double c_mid = 0.5 * (static_cast<double>(lo) + static_cast<double>(hi));
      const double c_half = 0.5 * (static_cast<double>(hi) - static_cast<double>(lo)) +
                            static_cast<double>(std::max<std::int64_t>(0, d_etch));
      forEachInWindow(found->second, c_mid, c_half, mx0, mx1, [&](const BucketItem& e) {
        if (!(e.lo <= mx1 && mx0 <= e.hi)) return;
        const auto half = std::max<std::int64_t>(1, (std::int64_t(e.x1) - std::int64_t(e.x0)) / 2 + d_etch);
        const std::int64_t c = static_cast<std::int64_t>(e.coord);
        const auto a = std::max<std::int64_t>(lo, c - half);
        const auto b = std::min<std::int64_t>(hi, c + half);
        if (b > a) bands.emplace_back(a, b);
      });
    }
    if (const auto found = index_.find({tid, m_horz}); found != index_.end()) {
      const double half_m = static_cast<double>(mx1 - mx0) * 0.5 +
                            static_cast<double>(std::max<std::int64_t>(0, d_etch));
      forEachInWindow(found->second, my, half_m, lo, hi, [&](const BucketItem& e) {
        std::int64_t ex0 = std::int64_t(e.x0) - d_etch;
        std::int64_t ex1 = std::int64_t(e.x1) + d_etch;
        if (ex1 <= ex0) {
          const std::int64_t mid = (std::int64_t(e.x0) + std::int64_t(e.x1)) / 2;
          ex0 = mid;
          ex1 = mid + 1;
        }
        if (ex1 < mx0 || ex0 > mx1) return;
        const auto a = std::max<std::int64_t>(lo, e.lo);
        const auto b = std::min<std::int64_t>(hi, e.hi);
        if (b > a) bands.emplace_back(a, b);
      });
    }
    if (bands.empty()) return 0.0;
    std::sort(bands.begin(), bands.end());
    std::int64_t cov = 0, cs = bands[0].first, ce = bands[0].second;
    for (std::size_t i = 1; i < bands.size(); ++i) {
      if (bands[i].first > ce) {
        cov += ce - cs;
        cs = bands[i].first;
        ce = bands[i].second;
      } else {
        ce = std::max(ce, bands[i].second);
      }
    }
    cov += ce - cs;
    return std::min(1.0, static_cast<double>(cov) / static_cast<double>(hi - lo));
  }

  std::vector<double> caps(const std::string& key, std::int64_t length = 0) const
  {
    static const std::vector<double> zero{0.0}, fallback{};
    if (key == "__ZERO") return zero;
    if (key == "__FALLBACK") return fallback;
    if (library_) {
      auto result = library_->query(key);
      const auto status = static_cast<std::size_t>(result.status);
      library_queries_[status].fetch_add(1, std::memory_order_relaxed);
      library_dbu_[status].fetch_add(length, std::memory_order_relaxed);
      return std::move(result.caps);
    }
    throw std::runtime_error("capacitance table not initialized");
  }

  std::vector<double> caps(const Piece& part) const
  {
    auto result = caps(part.key, part.hi - part.lo);
    if (result.empty() || !part.finite) return result;
    auto correction = finite_library_->query(part.finite_key);
    const auto status = static_cast<std::size_t>(correction.status);
    finite_queries_[status].fetch_add(1, std::memory_order_relaxed);
    finite_query_dbu_[status].fetch_add(part.hi - part.lo, std::memory_order_relaxed);
    if (correction.status != TableStatus::ok) {
      result.push_back(0.0);
      return result;
    }
    if (correction.caps.size() != result.size() + 1) {
      throw std::runtime_error("finite correction count mismatch");
    }
    for (std::size_t i = 0; i < result.size(); ++i) result[i] *= correction.caps[i];
    result.push_back(correction.caps.back());
    return result;
  }

  std::vector<Piece> pieces(const TopoEdge& master, std::int64_t lo, std::int64_t hi, double micron_per_dbu,
                            const std::string& layer, const std::string& below, const std::string& above)
  {
    namespace gtl = boost::polygon;
    spans_.fetch_add(1, std::memory_order_relaxed);
    total_dbu_.fetch_add(hi - lo, std::memory_order_relaxed);
    const auto& r = master.get_shape();
    const bool m_horz = master.get_line_segment().get_is_horizontal();
    const std::int64_t mx0 = m_horz ? gtl::yl(r) : gtl::xl(r);
    const std::int64_t mx1 = m_horz ? gtl::yh(r) : gtl::xh(r);
    const auto& idx = index_.at({master.get_layer_idx(), m_horz});
    const double range = 8.0 / micron_per_dbu;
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
        sides[side].push_back({item.lo, item.hi, item.id, entries_[item.id].owner, item.x0, item.x1});
      });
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
      return rankedRuns(lo, hi, sides[s], static_cast<std::size_t>(rank_));
    };

    std::vector<RankedRun> left, right;
    if (rank_ == 1) {
      const double fast_range = std::min(range, 1.0 / micron_per_dbu);
      collect_within(fast_range, 3, true);
      left = build_side(0);
      right = build_side(1);
      auto fully_covered = [](const std::vector<RankedRun>& runs) {
        for (const auto& rr : runs) {
          if (rr.ids.empty()) return false;
        }
        return !runs.empty();
      };
      const int missing = (!fully_covered(left) ? 1 : 0) | (!fully_covered(right) ? 2 : 0);
      if (missing != 0) {
        collect_within(range, missing, false);
        if (missing & 1) left = build_side(0);
        if (missing & 2) right = build_side(1);
      }
    } else {
      collect_within(range, 3, true);
      left = build_side(0);
      right = build_side(1);
    }

    if (overlap) {
      overlap_spans_.fetch_add(1, std::memory_order_relaxed);
      overlap_dbu_.fetch_add(hi - lo, std::memory_order_relaxed);
    }

    auto append_int = [](std::string& dst, std::int64_t v) {
      char buf[32];
      auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), v);
      (void) ec;
      dst.push_back(' ');
      dst.append(buf, ptr);
    };

    const std::int64_t inv_scale_2x = 2 * std::llround(1.0 / micron_per_dbu);
    const std::string_view abv_sv = above.empty() ? std::string_view("-") : std::string_view(above);
    std::string prefix;
    prefix.reserve(layer.size() + below.size() + abv_sv.size() + 48);
    prefix.append(layer);
    prefix.push_back(' ');
    prefix.append(below);
    prefix.push_back(' ');
    prefix.append(abv_sv);
    append_int(prefix, inv_scale_2x);
    append_int(prefix, 2 * (mx1 - mx0));

    std::vector<Piece> out;
    out.reserve(left.size() + right.size());
    std::size_t i = 0, j = 0;
    while (i < left.size() && j < right.size()) {
      const auto a = std::max(left[i].lo, right[j].lo);
      const auto b = std::min(left[i].hi, right[j].hi);
      if (a < b) {
        Piece piece{a, b, {}, {}, 0, nullptr, {}};
        piece.nleft = left[i].ids.size();
        piece.neighbors.reserve(left[i].ids.size() + right[j].ids.size());
        if (overlap) {
          for (auto id : left[i].ids) piece.neighbors.push_back(entries_[id].edge);
          for (auto id : right[j].ids) piece.neighbors.push_back(entries_[id].edge);
          piece.key = "__FALLBACK";
        } else {
          std::string key;
          key.reserve(prefix.size() + 64);
          key.append(prefix);
          append_int(key, static_cast<std::int64_t>(left[i].ids.size()));
          append_int(key, static_cast<std::int64_t>(right[j].ids.size()));
          for (auto id : left[i].ids) {
            const auto& e = entries_[id];
            append_int(key, 2 * e.x0 - (mx0 + mx1));
            append_int(key, 2 * e.x1 - (mx0 + mx1));
            piece.neighbors.push_back(e.edge);
          }
          for (auto id : right[j].ids) {
            const auto& e = entries_[id];
            append_int(key, 2 * e.x0 - (mx0 + mx1));
            append_int(key, 2 * e.x1 - (mx0 + mx1));
            piece.neighbors.push_back(e.edge);
          }
          piece.key = std::move(key);
        }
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
      for (auto m : merged) duplicate_dbu_.fetch_add(m.second - m.first, std::memory_order_relaxed);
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
          owned.push_back({a, b, {}, "__ZERO", 0, nullptr, {}});
          cursor = b;
        }
        if (cursor < part.hi) {
          auto copy = part;
          copy.lo = cursor;
          owned.push_back(std::move(copy));
        }
      }
      out = std::move(owned);
    }

    if (finite_library_) {
      std::vector<FiniteItem> candidates;
      for (const auto& [name, height] : finite_library_->adjacent(layer, below, above)) {
        const int32_t layer_id = processNameToDesignId(name);
        if (layer_id <= 0) continue;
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
          if (rn.id != kNoFiniteNeighbor && part.key != "__ZERO" && part.key != "__FALLBACK") {
            const auto& e = entries_[rn.id];
            part.finite = e.edge;
            const std::string fname = processNameForDesign(e.edge->get_layer_idx());
            std::string fkey;
            fkey.reserve(part.key.size() + fname.size() + 48);
            fkey.append(part.key);
            fkey.append(" | ");
            fkey.append(fname);
            append_int(fkey, inv_scale_2x);
            append_int(fkey, 2 * e.x0 - (mx0 + mx1));
            append_int(fkey, 2 * e.x1 - (mx0 + mx1));
            part.finite_key = std::move(fkey);
            finite_dbu_.fetch_add(b - a, std::memory_order_relaxed);
            if (rn.count > 1) multiple_finite_dbu_.fetch_add(b - a, std::memory_order_relaxed);
          }
          split.push_back(std::move(part));
        }
        const auto end = std::min(out[pi].hi, rn.hi);
        if (out[pi].hi == end) ++pi;
        if (rn.hi == end) ++rj;
      }
      out = std::move(split);
    }
    return out;
  }
};

}  // namespace ircx::pattern_cap
