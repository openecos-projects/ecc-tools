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

#include <cstdint>
#include <memory>

#include "DRCShape.hpp"
#include "RVComParam.hpp"
#include "RVLayerData.hpp"
#include "Violation.hpp"

namespace idrc {

inline uint64_t layerBit(int32_t layer_idx)
{
  return 0 <= layer_idx && layer_idx < 64 ? uint64_t{1} << layer_idx : 0;
}

struct RVLayerSelection
{
  uint64_t routing = 0;
  uint64_t cut = 0;
  uint64_t cut_with_routing = 0;
  uint64_t prepare_routing = 0;
  uint64_t prepare_cut = 0;
};

struct CachedViolations
{
  std::map<int32_t, std::vector<Violation>> routing;
  std::map<std::pair<int32_t, bool>, std::vector<Violation>> cut;
  std::vector<Violation> diff_layer_cut;
  std::vector<Violation> max_via_stack;
};

class RVCluster
{
 public:
  RVCluster() = default;
  ~RVCluster() = default;
  // getter
  int32_t get_cluster_idx() const { return _cluster_idx; }
  std::vector<PlanarRect>& get_cluster_rect_list() { return _cluster_rect_list; }
  const std::vector<PlanarRect>& get_cluster_rect_list() const { return _cluster_rect_list; }
  RVComParam* get_rv_com_param() { return _rv_com_param; }
  const std::vector<DRCShape*>& get_drc_env_shape_list() const { return _shared_env_shapes ? *_shared_env_shapes : _drc_env_shape_list; }
  std::vector<DRCShape*>& get_mutable_env_shape_list() { return _drc_env_shape_list; }
  const auto& get_shared_env_shapes() const { return _shared_env_shapes; }
  void set_shared_env_shapes(const std::shared_ptr<const std::vector<DRCShape*>>& shapes) { _shared_env_shapes = shapes; }
  void shareEnvironment() { _shared_env_shapes = std::make_shared<const std::vector<DRCShape*>>(std::move(_drc_env_shape_list)); }
  std::vector<DRCShape*>& get_drc_result_shape_list() { return _drc_result_shape_list; }
  const std::vector<DRCShape*>& get_drc_result_shape_list() const { return _drc_result_shape_list; }
  std::set<ViolationType>* get_drc_check_type_set() { return _drc_check_type_set; }
  std::vector<DRCShape>* get_drc_check_region_list() { return _drc_check_region_list; }
  std::vector<Violation>& get_violation_list() { return _violation_list; }
  const std::vector<Violation>& get_violation_list() const { return _violation_list; }
  std::map<int32_t, RVLayerData>& get_layer_data() { return _layer_data; }
  const auto& getCachedViolations() const { return _cached_violations; }
  void shareCachedViolations(const RVCluster& other) { _cached_violations = other._cached_violations; }
  CachedViolations& createCachedViolations()
  {
    _cached_violations = std::make_shared<CachedViolations>();
    return *_cached_violations;
  }
  void setLayerSelection(const RVLayerSelection* selection) { _selection = selection; }
  bool checksRoutingLayer(int32_t layer_idx) const { return !_selection || (_selection->routing & layerBit(layer_idx)); }
  bool checksCutLayer(int32_t layer_idx, bool with_routing) const
  {
    return !_selection || ((with_routing ? _selection->cut_with_routing : _selection->cut) & layerBit(layer_idx));
  }
  std::vector<Violation>& cutViolations(int32_t layer_idx, bool with_routing)
  {
    return _cached_violations ? _cached_violations->cut[{layer_idx, with_routing}] : _violation_list;
  }
  // setter
  void set_cluster_idx(const int32_t cluster_idx) { _cluster_idx = cluster_idx; }
  void set_cluster_rect_list(const std::vector<PlanarRect>& cluster_rect_list) { _cluster_rect_list = cluster_rect_list; }
  void set_rv_com_param(RVComParam* rv_com_param) { _rv_com_param = rv_com_param; }
  void set_drc_env_shape_list(const std::vector<DRCShape*>& drc_env_shape_list) { _drc_env_shape_list = drc_env_shape_list; }
  void set_drc_result_shape_list(const std::vector<DRCShape*>& drc_result_shape_list) { _drc_result_shape_list = drc_result_shape_list; }
  void set_drc_check_type_set(std::set<ViolationType>* drc_check_type_set) { _drc_check_type_set = drc_check_type_set; }
  void set_drc_check_region_list(std::vector<DRCShape>* drc_check_region_list) { _drc_check_region_list = drc_check_region_list; }
  void set_violation_list(const std::vector<Violation>& violation_list) { _violation_list = violation_list; }
  void set_layer_data(std::map<int32_t, RVLayerData>& layer_data) { _layer_data = layer_data; }
  // function
 private:
  int32_t _cluster_idx = -1;
  std::vector<PlanarRect> _cluster_rect_list;
  RVComParam* _rv_com_param = nullptr;
  std::vector<DRCShape*> _drc_env_shape_list;
  std::shared_ptr<const std::vector<DRCShape*>> _shared_env_shapes;
  std::vector<DRCShape*> _drc_result_shape_list;
  std::set<ViolationType>* _drc_check_type_set = nullptr;
  std::vector<DRCShape>* _drc_check_region_list = nullptr;
  std::vector<Violation> _violation_list;
  std::shared_ptr<CachedViolations> _cached_violations;
  const RVLayerSelection* _selection = nullptr;
  std::map<int32_t, RVLayerData> _layer_data;
};

}  // namespace idrc
