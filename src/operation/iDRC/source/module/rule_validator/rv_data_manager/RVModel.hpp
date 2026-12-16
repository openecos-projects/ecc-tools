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
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>

#include "DRCShape.hpp"
#include "RVCluster.hpp"
#include "RVComParam.hpp"

namespace idrc {

class RVModel
{
 public:
  RVModel() = default;
  RVModel(std::vector<DRCShape> drc_env_shape_list, std::vector<DRCShape> drc_result_shape_list, std::set<ViolationType> drc_check_type_set,
          std::vector<DRCShape> drc_check_region_list, std::shared_ptr<std::vector<DRCShape>> shared_env_shapes = {})
      : _shared_env_shapes(std::move(shared_env_shapes)),
        _drc_env_shape_list(std::move(drc_env_shape_list)),
        _drc_result_shape_list(std::move(drc_result_shape_list)),
        _drc_check_type_set(std::move(drc_check_type_set)),
        _drc_check_region_list(std::move(drc_check_region_list))
  {
  }
  RVModel(RVModel&&) = default;
  ~RVModel() = default;
  // getter
  std::vector<DRCShape>& get_drc_env_shape_list() { return _shared_env_shapes ? *_shared_env_shapes : _drc_env_shape_list; }
  uint64_t get_env_cache_key() const { return _env_cache_key; }
  uint64_t get_database_revision() const { return _database_revision; }
  const auto& get_shared_env_shapes() const { return _shared_env_shapes; }
  PlanarRect& get_env_bounds() { return _env_bounds; }
  PlanarRect& get_cluster_bounds() { return _cluster_bounds; }
  const PlanarRect& get_env_bounds() const { return _env_bounds; }
  const PlanarRect& get_cluster_bounds() const { return _cluster_bounds; }
  std::vector<DRCShape>& get_drc_result_shape_list() { return _drc_result_shape_list; }
  std::set<ViolationType>& get_drc_check_type_set() { return _drc_check_type_set; }
  const std::set<ViolationType>& get_drc_check_type_set() const { return _drc_check_type_set; }
  std::vector<DRCShape>& get_drc_check_region_list() { return _drc_check_region_list; }
  RVComParam& get_rv_com_param() { return _rv_com_param; }
  const RVComParam& get_rv_com_param() const { return _rv_com_param; }
  bool hasCheckRegions() const { return !_drc_check_region_list.empty(); }
  std::vector<RVCluster>& get_rv_cluster_list() { return _rv_cluster_list; }
  const std::vector<RVCluster>& get_rv_cluster_list() const { return _rv_cluster_list; }
  std::vector<Violation>& get_violation_list() { return _violation_list; }
  // setter
  void set_rv_com_param(const RVComParam& rv_com_param) { _rv_com_param = rv_com_param; }
  void set_rv_cluster_list(const std::vector<RVCluster>& rv_cluster_list) { _rv_cluster_list = rv_cluster_list; }
  void set_violation_list(const std::vector<Violation>& violation_list) { _violation_list = violation_list; }

  void setActiveClusterRange(int32_t lx, int32_t ly, int32_t ux, int32_t uy)
  {
    _active_cluster_lx = lx;
    _active_cluster_ly = ly;
    _active_cluster_ux = ux;
    _active_cluster_uy = uy;
  }
  void clearActiveClusterRange() { setActiveClusterRange(0, 0, -1, -1); }
  bool hasActiveClusterRange() const { return _active_cluster_lx <= _active_cluster_ux && _active_cluster_ly <= _active_cluster_uy; }
  int32_t getActiveClusterXSize() const { return _active_cluster_ux - _active_cluster_lx + 1; }
  int32_t getActiveClusterYSize() const { return _active_cluster_uy - _active_cluster_ly + 1; }

  bool containsClusterRange(int32_t lx, int32_t ly, int32_t ux, int32_t uy) const
  {
    return hasActiveClusterRange() && _active_cluster_lx <= lx && ux <= _active_cluster_ux && _active_cluster_ly <= ly
           && uy <= _active_cluster_uy;
  }

  std::pair<int32_t, int32_t> getClusterGridCoord(size_t local_idx) const
  {
    const size_t x_size = static_cast<size_t>(getActiveClusterXSize());
    return {_active_cluster_lx + static_cast<int32_t>(local_idx % x_size), _active_cluster_ly + static_cast<int32_t>(local_idx / x_size)};
  }

  const RVCluster* findCluster(int32_t grid_x, int32_t grid_y) const
  {
    if (!containsClusterRange(grid_x, grid_y, grid_x, grid_y)) {
      return nullptr;
    }
    const size_t local_idx = static_cast<size_t>(grid_x - _active_cluster_lx)
                             + static_cast<size_t>(grid_y - _active_cluster_ly) * static_cast<size_t>(getActiveClusterXSize());
    return local_idx < _rv_cluster_list.size() ? &_rv_cluster_list[local_idx] : nullptr;
  }

  void recordVerificationContext(uint64_t database_revision, const ids::VerificationOptions& options, bool retain_environment)
  {
    _database_revision = database_revision;
    _env_cache_key = retain_environment ? options.env_cache_key : 0;
    if (_env_cache_key != 0 && !_shared_env_shapes) {
      _shared_env_shapes = std::make_shared<std::vector<DRCShape>>(std::move(_drc_env_shape_list));
    }
    if (_drc_check_type_set.size() == 1 && _drc_check_type_set.contains(ViolationType::kMinimumArea)) {
      _minimum_area_net = options.minimum_area_net;
      if (options.minimum_area_layers) {
        _minimum_area_layers = *options.minimum_area_layers;
      }
    }
  }

  bool hasSameVerificationContext(const RVModel& other) const
  {
    return _database_revision == other._database_revision && _minimum_area_net == other._minimum_area_net
           && _minimum_area_layers == other._minimum_area_layers && hasSameRegionFilter(other);
  }

  bool hasSameRegionFilter(const RVModel& other) const
  {
    return std::ranges::equal(_drc_check_region_list, other._drc_check_region_list, [](const auto& lhs, const auto& rhs) {
      return lhs.get_rect() == rhs.get_rect() && lhs.get_layer_idx() == rhs.get_layer_idx() && lhs.get_is_routing() == rhs.get_is_routing();
    });
  }

 private:
  uint64_t _database_revision = 0;
  uint64_t _env_cache_key = 0;
  std::shared_ptr<std::vector<DRCShape>> _shared_env_shapes;
  PlanarRect _env_bounds;
  PlanarRect _cluster_bounds;
  int32_t _active_cluster_lx = 0;
  int32_t _active_cluster_ly = 0;
  int32_t _active_cluster_ux = -1;
  int32_t _active_cluster_uy = -1;
  int32_t _minimum_area_net = -1;
  std::optional<std::set<int32_t>> _minimum_area_layers;
  std::vector<DRCShape> _drc_env_shape_list;
  std::vector<DRCShape> _drc_result_shape_list;
  std::set<ViolationType> _drc_check_type_set;
  std::vector<DRCShape> _drc_check_region_list;
  RVComParam _rv_com_param;
  std::vector<RVCluster> _rv_cluster_list;
  std::vector<Violation> _violation_list;
};

}  // namespace idrc
