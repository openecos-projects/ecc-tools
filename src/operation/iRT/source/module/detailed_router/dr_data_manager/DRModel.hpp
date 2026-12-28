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

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include "DRBox.hpp"
#include "DRBoxId.hpp"
#include "DRIterParam.hpp"
#include "DRModelResult.hpp"
#include "DRNet.hpp"
#include "GridMap.hpp"

namespace irt {

struct DRModelDRCCache
{
  struct ShapeFingerprint
  {
    size_t count = 0;
    uint64_t h1 = 0;
    uint64_t h2 = 0;
    uint64_t h3 = 0;
    bool operator==(const ShapeFingerprint&) const = default;
  };

  using ShapeTable = std::map<int32_t, std::pair<ShapeFingerprint, std::vector<ids::Shape>>>;

  bool initialized = false;
  uint64_t env_cache_key = 0;
  std::vector<ids::Shape> env_ids_shapes;
  std::set<int32_t> checked_net_set;
  ShapeTable net_result_cache;
  ShapeTable net_patch_cache;
  ids::RVClusterCache cluster_cache;

  static auto segmentFields(const Segment<LayerCoord>& segment)
  {
    const auto& a = segment.get_first();
    const auto& b = segment.get_second();
    const auto& via = segment.get_via_master_idx();
    return std::array{a.get_x(), a.get_y(), a.get_layer_idx(), b.get_x(), b.get_y(), b.get_layer_idx(), via.get_below_layer_idx(), via.get_via_idx()};
  }

  static auto patchFields(const EXTLayerRect& patch)
  {
    const auto& rect = patch.get_real_rect();
    return std::array{rect.get_ll_x(), rect.get_ll_y(), rect.get_ur_x(), rect.get_ur_y(), patch.get_layer_idx()};
  }

  static ShapeFingerprint fingerprintSegments(const std::vector<Segment<LayerCoord>>& segments) { return fingerprint(segments, segmentFields); }
  static ShapeFingerprint fingerprintPatches(const std::vector<EXTLayerRect>& patches) { return fingerprint(patches, patchFields); }

  void clear() { *this = DRModelDRCCache{}; }

 private:
  template <typename Geometry, typename Fields>
  static ShapeFingerprint fingerprint(const std::vector<Geometry>& geometry, Fields fields)
  {
    ShapeFingerprint result{geometry.size(), 0x243f6a8885a308d3ULL, 0x13198a2e03707344ULL, 0xa4093822299f31d0ULL};
    for (const auto& item : geometry) {
      for (int32_t value : fields(item)) {
        const uint64_t bits = static_cast<uint32_t>(value);
        uint64_t a = (result.h1 ^ bits) + 0x9e3779b97f4a7c15ULL;
        a = (a ^ (a >> 30)) * 0xbf58476d1ce4e5b9ULL;
        a = (a ^ (a >> 27)) * 0x94d049bb133111ebULL;
        result.h1 = a ^ (a >> 31);

        uint64_t b = (result.h2 + bits) ^ 0x517cc1b727220a95ULL;
        b = (b ^ (b >> 33)) * 0xff51afd7ed558ccdULL;
        b = (b ^ (b >> 33)) * 0xc4ceb9fe1a85ec53ULL;
        result.h2 = b ^ (b >> 33);

        const uint64_t c = std::rotl(result.h3 + bits * 0xc2b2ae3d27d4eb4fULL, 31);
        result.h3 = c * 0x9e3779b185ebca87ULL + 0x85ebca77c2b2ae63ULL;
      }
    }
    return result;
  }
};

class DRModel
{
 public:
  DRModel() = default;
  ~DRModel() = default;
  // getter
  DRModelDRCCache& get_drc_cache() { return _drc_cache; }
  const DRModelResult& get_curr_result() const { return _curr_result; }
  DRModelResult& get_curr_result() { return _curr_result; }
  DRModelResult& get_previous_result() { return _previous_result; }
  DRModelResult& get_best_result() { return _best_result; }
  std::vector<DRNet>& get_dr_net_list() { return _dr_net_list; }
  bool get_initial_routing() const { return _initial_routing; }
  const auto& get_combined_candidates() const { return _combined_candidates; }
  const auto& get_unlocked_conflict_pins() const { return _unlocked_conflict_pins; }
  bool get_clean_multi_ap_active() const { return _clean_multi_ap_active; }
  int32_t get_iter() const { return _iter; }
  DRIterParam& get_dr_iter_param() { return _dr_iter_param; }
  const DRIterParam& get_dr_iter_param() const { return _dr_iter_param; }
  GridMap<DRBox>& get_dr_box_map() { return _dr_box_map; }
  std::vector<std::vector<DRBoxId>>& get_dr_box_id_list_list() { return _dr_box_id_list_list; }
  std::vector<int32_t>& get_gcell_x_box_idx_list() { return _gcell_x_box_idx_list; }
  std::vector<int32_t>& get_gcell_y_box_idx_list() { return _gcell_y_box_idx_list; }
  // setter
  void set_dr_net_list(const std::vector<DRNet>& dr_net_list) { _dr_net_list = dr_net_list; }
  void set_dr_net_list(std::vector<DRNet>&& dr_net_list) { _dr_net_list = std::move(dr_net_list); }
  void set_initial_routing(const bool initial_routing) { _initial_routing = initial_routing; }
  void set_clean_multi_ap_active(const bool active) { _clean_multi_ap_active = active; }
  void set_iter(const int32_t iter) { _iter = iter; }
  void set_dr_iter_param(const DRIterParam& dr_iter_param) { _dr_iter_param = dr_iter_param; }
  void set_dr_box_map(const GridMap<DRBox>& dr_box_map) { _dr_box_map = dr_box_map; }
  void set_dr_box_id_list_list(const std::vector<std::vector<DRBoxId>>& dr_box_id_list_list) { _dr_box_id_list_list = dr_box_id_list_list; }
  void set_gcell_x_box_idx_list(const std::vector<int32_t>& gcell_x_box_idx_list) { _gcell_x_box_idx_list = gcell_x_box_idx_list; }
  void set_gcell_y_box_idx_list(const std::vector<int32_t>& gcell_y_box_idx_list) { _gcell_y_box_idx_list = gcell_y_box_idx_list; }
  // function
  void unlockConflictPin(int32_t net_idx, int32_t pin_idx);
  bool isConflictPinUnlocked(int32_t net_idx, int32_t pin_idx) const { return _unlocked_conflict_pins.contains({net_idx, pin_idx}); }
  bool isNetDisconnected(DRNet& net, const DRModelResult& result) const;
  void unlockViolationPins();

 private:
  DRModelDRCCache _drc_cache;
  DRModelResult _curr_result;
  DRModelResult _previous_result;
  DRModelResult _best_result;
  std::vector<DRNet> _dr_net_list;
  bool _initial_routing = true;
  std::set<std::pair<int32_t, int32_t>> _unlocked_conflict_pins;
  // Only needed when an already connected normal terminal lies outside
  // the bounded set of via-certified alternatives.
  std::map<std::pair<int32_t, int32_t>, std::vector<AccessPoint>> _combined_candidates;
  bool _clean_multi_ap_active = false;
  int32_t _iter = -1;
  DRIterParam _dr_iter_param;
  GridMap<DRBox> _dr_box_map;
  std::vector<std::vector<DRBoxId>> _dr_box_id_list_list;
  std::vector<int32_t> _gcell_x_box_idx_list;
  std::vector<int32_t> _gcell_y_box_idx_list;
};

inline std::span<const AccessPoint> getActivePinCandidates(const DRModel& model, int32_t net, const DRPin& pin)
{
  const auto& conflict = pin.get_conflict_candidate_access_point_list();
  if (!conflict.empty() && model.isConflictPinUnlocked(net, pin.get_pin_idx())) {
    const auto& combined = model.get_combined_candidates();
    auto it = combined.find({net, pin.get_pin_idx()});
    return it == combined.end() ? conflict : it->second;
  }
  const auto& all = pin.get_candidate_access_point_list();
  const size_t count = model.get_clean_multi_ap_active() ? all.size() : std::min(all.size(), pin.get_early_candidate_access_point_count());
  if (count >= 2)
    return {all.data(), count};
  return {&pin.get_access_point(), 1};
}

// Borrow the existing span for ordinary pins. Only committed pins need storage
// to reinstate an inactive coordinate or narrow its via choice.
inline std::span<const AccessPoint> getResultPinCandidates(const DRModel& model, const DRModelResult& result, int32_t net, const DRPin& pin,
                                                           std::vector<AccessPoint>& storage)
{
  auto active = getActivePinCandidates(model, net, pin);
  const auto* prior = result.findPinOverride(net, pin.get_pin_idx());
  if (!prior)
    return active;
  storage.assign(active.begin(), active.end());
  const auto matches = [&](const AccessPoint& ap) { return ap.getRealLayerCoord() == prior->coord; };
  auto it = std::ranges::find_if(storage, matches);
  if (it == storage.end()) {
    for (const auto* list : {&pin.get_candidate_access_point_list(), &pin.get_conflict_candidate_access_point_list()}) {
      auto found = std::ranges::find_if(*list, matches);
      if (found != list->end()) {
        storage.push_back(*found);
        break;
      }
    }
    if (storage.size() == active.size()) {
      auto& ap = storage.emplace_back(pin.get_pin_idx(), prior->coord);
      ap.set_grid_coord(pin.get_access_point().get_grid_coord());
      ap.set_landing_tier(PALandingTier::kUncertifiedFallback);
    }
    it = std::prev(storage.end());
  }
  if (prior->via_master_idx.isValid())
    it->set_candidate_via_list({prior->via_master_idx});
  return storage;
}
}  // namespace irt
