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

#include <omp.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <map>
#include <utility>
#include <vector>

#include "EXTLayerRect.hpp"
#include "LayerCoord.hpp"
#include "Segment.hpp"
#include "Violation.hpp"

namespace irt {

struct DRPinAccessOverride
{
  int32_t pin_idx = -1;
  LayerCoord coord;
  ViaMasterIdx via_master_idx;
  bool operator==(const DRPinAccessOverride&) const = default;
};

class DRModelResult
{
 public:
  DRModelResult() = default;
  DRModelResult(const DRModelResult&) = default;
  DRModelResult(DRModelResult&& other) noexcept { *this = std::move(other); }
  DRModelResult& operator=(const DRModelResult& other);
  DRModelResult& operator=(DRModelResult&& other) noexcept
  {
    if (this != &other) {
      _valid = other._valid;
      _full_violations_fresh = other._full_violations_fresh;
      _net_detailed_result_map = std::move(other._net_detailed_result_map);
      _net_detailed_patch_map = std::move(other._net_detailed_patch_map);
      _net_pin_access_override_map = std::move(other._net_pin_access_override_map);
      _route_violation_list = std::move(other._route_violation_list);
      _geometry_version = std::exchange(other._geometry_version, 0);
    }
    return *this;
  }

  bool get_valid() const { return _valid; }
  // Call bumpGeometryVersion before editing any geometry map or its vectors.
  auto& get_net_pin_access_override_map() { return _net_pin_access_override_map; }
  const auto& get_net_pin_access_override_map() const { return _net_pin_access_override_map; }
  const DRPinAccessOverride* findPinOverride(int32_t net_idx, int32_t pin_idx) const
  {
    auto it = _net_pin_access_override_map.find(net_idx);
    if (it == _net_pin_access_override_map.end()) {
      return nullptr;
    }
    const auto& list = it->second;
    auto entry = std::ranges::lower_bound(list, pin_idx, {}, &DRPinAccessOverride::pin_idx);
    return entry != list.end() && entry->pin_idx == pin_idx ? &*entry : nullptr;
  }
  std::map<int32_t, std::vector<Segment<LayerCoord>>>& get_net_detailed_result_map() { return _net_detailed_result_map; }
  std::map<int32_t, std::vector<EXTLayerRect>>& get_net_detailed_patch_map() { return _net_detailed_patch_map; }
  std::vector<Violation>& get_route_violation_list() { return _route_violation_list; }
  const std::map<int32_t, std::vector<Segment<LayerCoord>>>& get_net_detailed_result_map() const { return _net_detailed_result_map; }
  const std::map<int32_t, std::vector<EXTLayerRect>>& get_net_detailed_patch_map() const { return _net_detailed_patch_map; }
  const std::vector<Violation>& get_route_violation_list() const { return _route_violation_list; }
  bool get_full_violations_fresh() const { return _full_violations_fresh; }
  uint64_t get_geometry_version() const { return _geometry_version; }
  void bumpGeometryVersion()
  {
    // Use a shared counter so independent edits of identical snapshots get distinct geometry versions.
    static std::atomic<uint64_t> next{1};
    _geometry_version = next.fetch_add(1, std::memory_order_relaxed);
  }
  void set_valid(bool valid) { _valid = valid; }
  void set_full_route_violation_list(std::vector<Violation> violations)
  {
    _route_violation_list = std::move(violations);
    _full_violations_fresh = true;
  }
  // Geometry edits and incremental checks invalidate the full DRC result.
  void invalidateFullRouteViolations() { _full_violations_fresh = false; }

 private:
  friend void assignResultParallel(DRModelResult& dst, const DRModelResult& src);

  template <typename Map>
  static void assignGeometryMap(Map& dst, const Map& src)
  {
    using List = typename Map::mapped_type;
    std::vector<std::pair<List*, const List*>> pairs;
    const bool parallel = !omp_in_parallel() && src.size() >= 1024;
    if (parallel) {
      pairs.reserve(src.size());
    }
    auto dest = dst.begin();
    for (const auto& [net, list] : src) {
      while (dest != dst.end() && dest->first < net) {
        dest = dst.erase(dest);
      }
      if (dest == dst.end() || dest->first != net) {
        dest = dst.try_emplace(dest, net);
      }
      if (list.empty()) {
        dest->second.clear();
      } else if (parallel) {
        pairs.emplace_back(&dest->second, &list);
      } else {
        dest->second.assign(list.begin(), list.end());
      }
      ++dest;
    }
    dst.erase(dest, dst.end());
    if (parallel) {
      std::exception_ptr error;
#pragma omp parallel for if (pairs.size() >= 1024) schedule(static)
      for (std::size_t i = 0; i < pairs.size(); ++i) {
        try {
          const auto [target, source] = pairs[i];
          target->assign(source->begin(), source->end());
        } catch (...) {
#pragma omp critical(irt_dr_result_copy)
          {
            if (!error) {
              error = std::current_exception();
            }
          }
        }
      }
      if (error) {
        std::rethrow_exception(error);
      }
    }
  }

  bool _valid = false;
  bool _full_violations_fresh = false;
  std::map<int32_t, std::vector<Segment<LayerCoord>>> _net_detailed_result_map;
  std::map<int32_t, std::vector<EXTLayerRect>> _net_detailed_patch_map;
  std::map<int32_t, std::vector<DRPinAccessOverride>> _net_pin_access_override_map;
  std::vector<Violation> _route_violation_list;
  uint64_t _geometry_version = 0;
};

inline void assignResultParallel(DRModelResult& dst, const DRModelResult& src)
{
  if (&dst == &src) {
    return;
  }
  dst._full_violations_fresh = false;
  if (dst._geometry_version == 0 || dst._geometry_version != src._geometry_version) {
    dst._valid = false;
    dst._geometry_version = 0;
    DRModelResult::assignGeometryMap(dst._net_detailed_result_map, src._net_detailed_result_map);
    DRModelResult::assignGeometryMap(dst._net_detailed_patch_map, src._net_detailed_patch_map);
    DRModelResult::assignGeometryMap(dst._net_pin_access_override_map, src._net_pin_access_override_map);
    dst._geometry_version = src._geometry_version;
  }
  dst._route_violation_list = src._route_violation_list;
  dst._full_violations_fresh = src._full_violations_fresh;
  dst._valid = src._valid;
}

inline DRModelResult& DRModelResult::operator=(const DRModelResult& other)
{
  assignResultParallel(*this, other);
  return *this;
}

}  // namespace irt
