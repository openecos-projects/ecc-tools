// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// ***************************************************************************************
/** @file FastSTALaunchDag.cc @brief Launch-DAG correction cache implementation. */
#include <algorithm>
#include <atomic>
#include <cmath>
#include <functional>
#include <limits>

#include "FastSTALogicAnalysis.hh"

namespace icts::fast_sta {

LaunchDag::LaunchDag(std::span<const CompactLaunchMerge> merges) : _merges(merges), _raw(merges.size(), std::numeric_limits<double>::quiet_NaN())
{
  _zero.reserve(merges.size());
  for (const auto& m : merges)
    _zero.push_back(std::min(zero(m.left_ref) + m.left_offset_ns, zero(m.right_ref) + m.right_offset_ns));
}

auto LaunchDag::zero(Ref ref) const -> double
{
  constexpr auto tag = CompactLaunchMerge::kMerge;
  return (ref & tag) ? _zero.at(ref ^ tag) : 0.0;
}

auto LaunchDag::correctedWithWinner(Ref root, double best, Scratch& scratch, const std::function<double(Ref)>& insertion,
                                    const std::function<double(Ref)>& common) -> CorrectedResult
{
  constexpr auto tag = CompactLaunchMerge::kMerge;
  CorrectedResult result{.bound_ns = best};
  auto& [work, seen, queue] = scratch;
  if (seen.empty())
    seen.resize(_merges.size());
  const auto raw = [&](Ref ref) { return (ref & tag) ? std::atomic_ref<double>(_raw[ref ^ tag]).load(std::memory_order_relaxed) : insertion(ref); };
  const auto need = [&](Ref ref) {
    if (!(ref & tag) || !std::isnan(raw(ref)))
      return false;
    work.push_back(ref ^ tag);
    return true;
  };
  need(root);
  while (!work.empty()) {
    const auto id = work.back();
    const auto& m = _merges[id];
    if (need(m.left_ref) || need(m.right_ref))
      continue;
    const auto bound = std::min(raw(m.left_ref) + m.left_offset_ns, raw(m.right_ref) + m.right_offset_ns);
    if (!std::isfinite(bound)) {
      work.clear();
      return {.bound_ns = std::numeric_limits<double>::quiet_NaN()};
    }
    std::atomic_ref<double>(_raw[id]).store(bound, std::memory_order_relaxed);
    work.pop_back();
  }
  const auto push = [&](Ref ref, double offset) {
    const auto bound = raw(ref) + offset;
    if (bound < best) {
      queue.push_back({bound, offset, ref});
      std::push_heap(queue.begin(), queue.end());
    }
  };
  push(root, 0.0);
  while (!queue.empty() && queue.front().bound < best) {
    std::pop_heap(queue.begin(), queue.end());
    const auto item = queue.back();
    queue.pop_back();
    if (!(item.ref & tag)) {
      const auto crpr = common(item.ref);
      const auto candidate = item.bound + crpr;
      if (candidate < best) {
        best = candidate;
        result = {.bound_ns = candidate, .offset_ns = item.offset, .insertion_ns = item.bound - item.offset, .crpr_ns = crpr, .leaf_ref = item.ref};
      }
      continue;
    }
    const auto id = item.ref ^ tag;
    if (!seen[id]) {
      seen[id] = true;
      work.push_back(id);
      const auto& m = _merges[id];
      push(m.left_ref, item.offset + m.left_offset_ns);
      push(m.right_ref, item.offset + m.right_offset_ns);
    }
  }
  for (auto id : work)
    seen[id] = false;
  work.clear();
  queue.clear();
  return result;
}

auto LaunchDag::corrected(Ref root, double best, Scratch& scratch, const std::function<double(Ref)>& insertion, const std::function<double(Ref)>& common)
    -> double
{
  return correctedWithWinner(root, best, scratch, insertion, common).bound_ns;
}

}  // namespace icts::fast_sta
