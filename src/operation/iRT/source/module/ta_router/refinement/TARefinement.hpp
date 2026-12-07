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
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <boost/container/small_vector.hpp>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include "Utility.hpp"
#include "refinement/RefinementToolkit.hpp"

namespace irt {

class TARouter;

void runTARefinement(TARouter& router);

struct TATrackInterval
{
  int32_t begin = 0;
  int32_t end = 0;
  int32_t net_idx = -1;
};

struct TAFlatTrackConflicts
{
  std::vector<int32_t> nets;
  std::vector<std::pair<int32_t, int32_t>> regions;
};

TAFlatTrackConflicts findTAFlatTrackConflicts(const std::vector<TATrackInterval>& intervals);

class TASpatialHistory
{
 public:
  // The overflow sweep supplies sorted, disjoint half-open regions.
  void add(const std::vector<std::pair<int32_t, int32_t>>& regions, double penalty)
  {
    if (regions.empty()) {
      return;
    }
    if (penalties_.size() == kMaskBits) {
      if (!later_) {
        later_ = std::make_unique<TASpatialHistory>();
      }
      later_->add(regions, penalty);
      return;
    }

    const uint64_t bit = uint64_t{1} << penalties_.size();
    std::vector<TaggedRegion> merged;
    merged.reserve(regions_.size() + regions.size());
    // Merge the two boundary streams and coalesce adjacent equal masks.
    size_t old = 0;
    size_t added = 0;
    uint64_t old_mask = 0;
    uint64_t added_mask = 0;
    constexpr int64_t kEnd = std::numeric_limits<int64_t>::max();
    int64_t begin = 0;
    while (old < regions_.size() || added < regions.size()) {
      const int64_t old_boundary = old == regions_.size() ? kEnd : (old_mask ? regions_[old].end : regions_[old].begin);
      const int64_t added_boundary = added == regions.size() ? kEnd : (added_mask ? regions[added].second : regions[added].first);
      const int64_t end = std::min(old_boundary, added_boundary);
      const uint64_t mask = old_mask | added_mask;
      if (mask && begin < end) {
        if (!merged.empty() && merged.back().end == begin && merged.back().mask == mask) {
          merged.back().end = static_cast<int32_t>(end);
        } else {
          merged.push_back({static_cast<int32_t>(begin), static_cast<int32_t>(end), mask});
        }
      }
      if (old_boundary == end) {
        if (old_mask) {
          old_mask = 0;
          ++old;
        } else {
          old_mask = regions_[old].mask;
        }
      }
      if (added_boundary == end) {
        if (added_mask) {
          ++added;
        }
        added_mask ^= bit;
      }
      begin = end;
    }
    penalties_.push_back(penalty);
    regions_.swap(merged);
  }

  double cost(int32_t begin, int32_t end) const
  {
    const std::pair<int32_t, int32_t> span{begin, end};
    double result = 0.0;
    accumulate(std::span(&span, 1), result);
    return result;
  }

  double cost(const std::vector<std::pair<int32_t, int32_t>>& spans) const
  {
    double result = 0.0;
    accumulate(spans, result);
    return result;
  }

 private:
  static constexpr size_t kMaskBits = std::numeric_limits<uint64_t>::digits;
  struct TaggedRegion
  {
    int32_t begin;
    int32_t end;
    uint64_t mask;
  };

  void accumulate(std::span<const std::pair<int32_t, int32_t>> spans, double& result) const
  {
    const uint64_t all = penalties_.size() == kMaskBits ? ~uint64_t{0} : (uint64_t{1} << penalties_.size()) - 1;
    uint64_t hits = 0;
    for (const auto& [begin, end] : spans) {
      if (begin >= end) {
        continue;
      }
      auto region = std::lower_bound(regions_.begin(), regions_.end(), begin, [](const TaggedRegion& r, int32_t x) { return r.end <= x; });
      for (; region != regions_.end() && region->begin < end && hits != all; ++region) {
        hits |= region->mask;
      }
      if (hits == all) {
        break;
      }
    }
    // Charge once per track and replay additions in scan order to preserve rounding.
    while (hits) {
      result += penalties_[std::countr_zero(hits)];
      hits &= hits - 1;
    }
    if (later_) {
      later_->accumulate(spans, result);
    }
  }

  std::vector<TaggedRegion> regions_;
  std::vector<double> penalties_;
  std::unique_ptr<TASpatialHistory> later_;
};

using TAConflictRect = std::array<int32_t, 4>;
struct TARegionMeasure
{
  int64_t area = 0;
  size_t components = 0;
};

TARegionMeasure measureConflictRegions(std::span<const TAConflictRect> input);
bool taConflictRegionsContained(std::span<const TAConflictRect> outer, std::span<const TAConflictRect> inner);

struct TAPlanShape
{
  bool routing;
  int layer;
  PlanarRect rect;
};

class TAPlanIndex
{
  using Value = std::pair<BGRectInt, std::pair<int, size_t>>;
  using Tree = bgi::rtree<Value, bgi::quadratic<16>>;

 public:
  std::map<int, std::vector<TAPlanShape>> shapes;
  void build();

  template <typename Callback>
  void visit(bool routing, int layer, int net, const PlanarRect& rect, Callback callback) const
  {
    auto found = trees.find({routing, layer});
    if (found == trees.end()) {
      return;
    }
    for (auto it = found->second.qbegin(bgi::intersects(RTUTIL.convertToBGRectInt(rect))); it != found->second.qend(); ++it) {
      const auto& [other, index] = it->second;
      if (other == net) {
        continue;
      }
      const auto& other_rect = shapes.at(other)[index].rect;
      if (!RTUTIL.isOpenOverlap(rect, other_rect)) {
        continue;
      }
      callback(other, index);
    }
  }

 private:
  std::map<std::pair<bool, int>, Tree> trees;
};

struct TALocalCostTerm
{
  double equivalent_length = 0;
  size_t components = 0;
  double cost() const { return 1000.0 * components + 20.0 * equivalent_length; }
};

template <typename Key, typename Value>
class TASmallMap
{
  using Storage = boost::container::small_vector<std::pair<Key, Value>, 1>;

 public:
  auto begin() const { return entries_.begin(); }
  auto end() const { return entries_.end(); }
  bool empty() const { return entries_.empty(); }
  size_t size() const { return entries_.size(); }
  void clear() { entries_.clear(); }

  auto find(const Key& key) const
  {
    auto it = lowerBound(entries_, key);
    return it != end() && it->first == key ? it : end();
  }
  bool contains(const Key& key) const { return find(key) != end(); }

  Value& operator[](const Key& key)
  {
    auto it = lowerBound(entries_, key);
    if (it == entries_.end() || it->first != key) {
      it = entries_.emplace(it, key, Value{});
    }
    return it->second;
  }
  void erase(const Key& key)
  {
    auto it = find(key);
    if (it != end()) {
      entries_.erase(it);
    }
  }

 private:
  static auto lowerBound(auto& entries, const Key& key)
  {
    return std::lower_bound(entries.begin(), entries.end(), key, [](const auto& entry, const Key& k) { return entry.first < k; });
  }

  Storage entries_;
};

struct TALocalCost
{
  std::array<TALocalCostTerm, 4> terms;
  // Store symmetric pair contributions so a net's move can update its neighbors' costs.
  TASmallMap<int, std::array<TALocalCostTerm, 2>> dynamic_pairs;
  TASmallMap<std::pair<bool, int>, std::vector<TAConflictRect>> hard_contacts;
  bool outside_die = false;
  double cost() const { return 2 * (terms[0].cost() + terms[2].cost()) + terms[1].cost() + terms[3].cost(); }
  double costReplacingDynamicPair(int net, const std::array<TALocalCostTerm, 2>& replacement) const;
  bool preservesHardObstacles(const TALocalCost& before) const;
  std::array<TALocalCostTerm, 2> getDynamicPair(int net) const;
  void replaceDynamicPair(int net, const std::array<TALocalCostTerm, 2>& replacement);
};

// Results are merged by job index after all readers have finished.
template <typename Fn>
void runDynamicWorkers(RoutingSearchWorkers& workers, size_t count, Fn&& work)
{
  std::atomic<size_t> next{0};
  workers.run(std::min(workers.size(), count), [&](size_t) {
    for (size_t i; (i = next.fetch_add(1, std::memory_order_relaxed)) < count;) {
      work(i);
    }
  });
}

}
