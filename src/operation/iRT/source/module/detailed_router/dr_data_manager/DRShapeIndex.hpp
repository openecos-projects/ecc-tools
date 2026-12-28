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
#include <boost/iterator/function_output_iterator.hpp>
#include <optional>
#include <unordered_map>

#include "../../../../../../database/interaction/RT_DRC/ids.hpp"
#include "DataManager.hpp"
#include "EXTLayerRect.hpp"
#include "NetShape.hpp"
#include "RoutingLayer.hpp"
#include "Segment.hpp"
#include "Utility.hpp"

namespace irt {

class DRShapeIndex
{
  using ShapeRTree = bgi::rtree<std::pair<BGRectInt, std::pair<int32_t, size_t>>, bgi::quadratic<16>>;
  using NetRect = std::pair<int32_t, PlanarRect>;
  using HaloRTree = bgi::rtree<std::pair<BGRectInt, int32_t>, bgi::quadratic<16>>;

 public:
  struct Shape
  {
    int32_t net_idx = -1;
    Segment<LayerCoord>* segment = nullptr;
    EXTLayerRect* patch = nullptr;
    std::vector<LayerRect> rect_list;
    // Box-local conversions expire with the borrowed geometry on removeNet/clear.
    mutable std::vector<ids::Shape> ids_shapes;
  };

  bool isBuilt() const { return _built; }

  void addFixedRect(int32_t net_idx, EXTLayerRect* fixed_rect, bool is_routing)
  {
    if (_built) {
      RTLOG.error(Loc::current(), "Cannot collect a fixed DR halo rect after the shape index has been built!");
      return;
    }
    addRoutingShape(net_idx, NetShape(net_idx, fixed_rect->getRealLayerRect(), is_routing));
  }

  void addSegment(int32_t net_idx, Segment<LayerCoord>* segment, const std::vector<NetShape>& net_shape_list)
  {
    if (_immutable) {
      RTLOG.error(Loc::current(), "Cannot add a segment to an immutable DR shape index!");
      return;
    }
    Shape shape;
    shape.net_idx = net_idx;
    shape.segment = segment;
    shape.rect_list.reserve(net_shape_list.size());
    for (const NetShape& net_shape : net_shape_list) {
      shape.rect_list.push_back(net_shape);
      addRoutingShape(net_idx, net_shape);
    }
    addShape(std::move(shape));
  }

  void addPatch(int32_t net_idx, EXTLayerRect* patch)
  {
    if (_immutable) {
      RTLOG.error(Loc::current(), "Cannot add a patch to an immutable DR shape index!");
      return;
    }
    const LayerRect rect = patch->getRealLayerRect();
    addRoutingShape(net_idx, NetShape(net_idx, rect, true));
    addShape({net_idx, nullptr, patch, {rect}, {}});
  }

  void build(bool immutable = false)
  {
    if (_built) {
      RTLOG.error(Loc::current(), "The DR shape index has already been built!");
      return;
    }
    _immutable = immutable;
    std::vector<std::vector<ShapeRTree::value_type>> layer_values;
    for (const auto& [net_idx, shape_list] : _net_shape_list_map) {
      for (size_t i = 0; i < shape_list.size(); ++i) {
        for (const LayerRect& rect : shape_list[i].rect_list) {
          layerEntry(layer_values, rect.get_layer_idx()).emplace_back(Utility::convertToBGRectInt(rect), std::make_pair(net_idx, i));
        }
      }
    }
    _layer_shape_rtrees.resize(layer_values.size());
    for (size_t layer = 0; layer < layer_values.size(); ++layer) {
      const auto& values = layer_values[layer];
      _layer_shape_rtrees[layer] = ShapeRTree(values.begin(), values.end());
    }

    if (!immutable) {
      for (size_t layer = 0; layer < _pending_halos.size(); ++layer) {
        for (const auto& [net_idx, rect] : _pending_halos[layer]) {
          _net_halo_rect_set_map[net_idx].emplace(rect, static_cast<int32_t>(layer));
        }
      }
      _halo_layer_count = _pending_halos.size();
      decltype(_pending_halos){}.swap(_pending_halos);
    }
    _built = true;
  }

  void removeNet(int32_t net_idx)
  {
    if (_immutable) {
      RTLOG.error(Loc::current(), "Cannot remove a net from an immutable DR shape index!");
      return;
    }
    if (!_built) {
      for (auto& pending : _pending_halos) {
        std::erase_if(pending, [net_idx](const auto& entry) { return entry.first == net_idx; });
      }
    }
    for (auto& deferred : _deferred_halos) {
      if (deferred.shapes_by_net.erase(net_idx) != 0) {
        deferred.tree.reset();
      }
    }
    auto net_iter = _net_shape_list_map.find(net_idx);
    if (net_iter != _net_shape_list_map.end()) {
      if (_built) {
        for (size_t i = 0; i < net_iter->second.size(); i++) {
          for (const LayerRect& rect : net_iter->second[i].rect_list) {
            if (_layer_shape_rtrees.at(rect.get_layer_idx()).remove({Utility::convertToBGRectInt(rect), {net_idx, i}}) != 1) {
              RTLOG.error(Loc::current(), "The DR shape index disagrees with its net geometry!");
            }
          }
        }
      }
      _net_shape_list_map.erase(net_iter);
    }
    auto halo_iter = _net_halo_rect_set_map.find(net_idx);
    if (halo_iter != _net_halo_rect_set_map.end()) {
      if (_halos_built) {
        for (const LayerRect& halo_rect : halo_iter->second) {
          if (_layer_halo_rtrees.at(halo_rect.get_layer_idx()).remove({Utility::convertToBGRectInt(halo_rect), net_idx}) != 1) {
            RTLOG.error(Loc::current(), "The DR halo index disagrees with its net geometry!");
          }
        }
      }
      _net_halo_rect_set_map.erase(halo_iter);
    }
  }

  std::vector<const Shape*> query(const std::vector<LayerRect>& check_region_list) const
  {
    if (!_built) {
      RTLOG.error(Loc::current(), "The DR shape index has not been built!");
    }
    std::vector<const Shape*> shape_list;
    if (check_region_list.empty()) {
      for (const auto& [net_idx, net_shape_list] : _net_shape_list_map) {
        for (const Shape& shape : net_shape_list) {
          shape_list.push_back(&shape);
        }
      }
      return shape_list;
    }
    std::vector<std::pair<int32_t, size_t>> shape_id_list;
    for (const LayerRect& check_region : check_region_list) {
      const int32_t layer = check_region.get_layer_idx();
      if (layer < 0 || static_cast<size_t>(layer) >= _layer_shape_rtrees.size()) {
        continue;
      }
      const ShapeRTree& rtree = _layer_shape_rtrees[layer];
      rtree.query(bgi::intersects(Utility::convertToBGRectInt(check_region)),
                  boost::make_function_output_iterator([&](const ShapeRTree::value_type& hit) { shape_id_list.push_back(hit.second); }));
    }
    // A via or overlapping check regions can hit an object more than once. Preserve input order within each net.
    std::ranges::sort(shape_id_list);
    shape_id_list.erase(std::unique(shape_id_list.begin(), shape_id_list.end()), shape_id_list.end());
    shape_list.reserve(shape_id_list.size());
    for (const auto& [net_idx, shape_idx] : shape_id_list) {
      shape_list.push_back(&_net_shape_list_map.at(net_idx)[shape_idx]);
    }
    return shape_list;
  }

  double getOverlapCost(int32_t net_idx, int32_t layer_idx, const PlanarRect& rect, double unit) const
  {
    if (!_built) {
      RTLOG.error(Loc::current(), "The DR shape index has not been built!");
    }
    const HaloRTree* halo_rtree = getHaloRTree(layer_idx);
    if (!halo_rtree || halo_rtree->empty()) {
      return 0;
    }
    double cost = 0;
    const BGRectInt query_rect = Utility::convertToBGRectInt(rect);
    halo_rtree->query(bgi::intersects(query_rect), boost::make_function_output_iterator([&](const HaloRTree::value_type& hit) {
      const BGRectInt& halo = hit.first;
      if (hit.second != net_idx && halo.min_corner().x() < query_rect.max_corner().x() && query_rect.min_corner().x() < halo.max_corner().x()
          && halo.min_corner().y() < query_rect.max_corner().y() && query_rect.min_corner().y() < halo.max_corner().y()) {
        cost += unit;
      }
    }));
    return cost;
  }

  void clear()
  {
    _layer_shape_rtrees.clear();
    _layer_halo_rtrees.clear();
    _net_shape_list_map.clear();
    _net_halo_rect_set_map.clear();
    _deferred_halos.clear();
    decltype(_pending_halos){}.swap(_pending_halos);
    _built = false;
    _immutable = false;
    _halos_built = false;
    _halo_layer_count = 0;
  }
  // debug
  const std::vector<HaloRTree>& get_layer_halo_rtrees() const
  {
    ensureHaloRTrees();
    return _layer_halo_rtrees;
  }

 private:
  bool _built = false;
  bool _immutable = false;
  std::vector<ShapeRTree> _layer_shape_rtrees;
  mutable bool _halos_built = false;
  size_t _halo_layer_count = 0;
  mutable std::vector<HaloRTree> _layer_halo_rtrees;
  std::map<int32_t, std::vector<Shape>> _net_shape_list_map;
  std::map<int32_t, std::set<LayerRect, CmpLayerRectByXASC>> _net_halo_rect_set_map;
  mutable std::vector<std::vector<NetRect>> _pending_halos;

  struct DeferredHalos
  {
    std::unordered_map<int32_t, std::vector<PlanarRect>> shapes_by_net;
    mutable std::optional<HaloRTree> tree;
  };
  std::vector<DeferredHalos> _deferred_halos;

  template <typename T>
  static T& layerEntry(std::vector<T>& entries, int32_t layer_idx)
  {
    if (layer_idx < 0) {
      RTLOG.error(Loc::current(), "Invalid layer index for DR shape geometry: ", layer_idx);
    }
    const size_t layer = static_cast<size_t>(layer_idx);
    if (layer >= entries.size()) {
      entries.resize(layer + 1);
    }
    return entries[layer];
  }

  static HaloRTree buildHaloRTree(std::vector<NetRect>& halos)
  {
    std::ranges::sort(halos, [](const NetRect& a, const NetRect& b) {
      return a.first == b.first ? CmpPlanarRectByXASC{}(a.second, b.second) : a.first < b.first;
    });
    halos.erase(std::unique(halos.begin(), halos.end()), halos.end());
    std::vector<HaloRTree::value_type> values;
    values.reserve(halos.size());
    for (const auto& [net_idx, rect] : halos) {
      values.emplace_back(Utility::convertToBGRectInt(rect), net_idx);
    }
    return HaloRTree(values.begin(), values.end());
  }

  void ensureHaloRTrees() const
  {
    if (!_built || _halos_built) {
      return;
    }
    if (_immutable) {
      _layer_halo_rtrees.resize(_pending_halos.size());
      for (size_t layer = 0; layer < _pending_halos.size(); ++layer) {
        _layer_halo_rtrees[layer] = buildHaloRTree(_pending_halos[layer]);
      }
      decltype(_pending_halos){}.swap(_pending_halos);
    } else {
      std::vector<std::vector<HaloRTree::value_type>> layer_halos(_halo_layer_count);
      for (const auto& [net_idx, rects] : _net_halo_rect_set_map) {
        for (const LayerRect& rect : rects) {
          layer_halos[rect.get_layer_idx()].emplace_back(Utility::convertToBGRectInt(rect), net_idx);
        }
      }
      _layer_halo_rtrees.resize(layer_halos.size());
      for (size_t layer = 0; layer < layer_halos.size(); ++layer) {
        const auto& values = layer_halos[layer];
        _layer_halo_rtrees[layer] = HaloRTree(values.begin(), values.end());
      }
    }
    _halos_built = true;
  }

  const HaloRTree* getHaloRTree(int32_t layer) const
  {
    if (layer < 0) {
      return nullptr;
    }
    if (static_cast<size_t>(layer) < _deferred_halos.size() && !_deferred_halos[layer].shapes_by_net.empty()) {
      const auto& deferred = _deferred_halos[layer];
      if (!deferred.tree) {
        // A patch can land on a pin-access or via-only routing layer.
        std::vector<NetRect> halos;
        for (const auto& [net, rects] : deferred.shapes_by_net) {
          for (const PlanarRect& rect : rects) {
            for (const auto& shadow : getRoutingShadowShapeList(NetShape(net, LayerRect(rect, layer), true))) {
              halos.emplace_back(net, shadow);
            }
          }
        }
        deferred.tree.emplace(buildHaloRTree(halos));
      }
      return &*deferred.tree;
    }
    ensureHaloRTrees();
    return static_cast<size_t>(layer) < _layer_halo_rtrees.size() ? &_layer_halo_rtrees[layer] : nullptr;
  }

  void addRoutingShape(int32_t net, const NetShape& shape)
  {
    if (!shape.get_is_routing()) {
      return;
    }
    const int32_t layer = shape.get_layer_idx();
    const auto& config = RTDM.getConfig();
    if (layer < config.bottom_routing_layer_idx || layer > config.top_routing_layer_idx) {
      auto& deferred = layerEntry(_deferred_halos, layer);
      deferred.shapes_by_net[net].push_back(shape.get_rect());
      deferred.tree.reset();
      return;
    }
    for (const PlanarRect& rect : getRoutingShadowShapeList(shape)) {
      if (!_built) {
        layerEntry(_pending_halos, layer).emplace_back(net, rect);
      } else if (_net_halo_rect_set_map[net].emplace(rect, layer).second) {
        _halo_layer_count = std::max(_halo_layer_count, static_cast<size_t>(layer) + 1);
        if (_halos_built) {
          layerEntry(_layer_halo_rtrees, layer).insert({Utility::convertToBGRectInt(rect), net});
        }
      }
    }
  }

  void addShape(Shape shape)
  {
    std::vector<Shape>& shape_list = _net_shape_list_map[shape.net_idx];
    if (_built) {
      for (const LayerRect& rect : shape.rect_list) {
        layerEntry(_layer_shape_rtrees, rect.get_layer_idx()).insert({Utility::convertToBGRectInt(rect), {shape.net_idx, shape_list.size()}});
      }
    }
    shape_list.push_back(std::move(shape));
  }

  static std::array<PlanarRect, 2> getRoutingShadowShapeList(const NetShape& net_shape)
  {
    const auto spacing_pairs = getRoutingSpacingPairList(net_shape);
    std::array<PlanarRect, 2> shadows;
    for (size_t i = 0; i < spacing_pairs.size(); ++i) {
      const auto [x_spacing, y_spacing] = spacing_pairs[i];
      const int32_t x = std::max(x_spacing - 1, 0);
      const int32_t y = std::max(y_spacing - 1, 0);
      shadows[i] = RTUTIL.getEnlargedRect(net_shape.get_rect(), x, y, x, y);
    }
    return shadows;
  }

  static std::array<std::pair<int32_t, int32_t>, 2> getRoutingSpacingPairList(const NetShape& net_shape)
  {
    RoutingLayer& routing_layer = RTDM.getDatabase().get_routing_layer_list()[net_shape.get_layer_idx()];
    int32_t prl_spacing = routing_layer.getPRLSpacing(net_shape.get_rect());
    int32_t max_eol_spacing = std::max(routing_layer.get_eol_spacing(), routing_layer.get_eol_ete());
    std::pair<int32_t, int32_t> eol_spacing = {max_eol_spacing, routing_layer.get_eol_within()};
    if (!routing_layer.isPreferH()) {
      std::swap(eol_spacing.first, eol_spacing.second);
    }
    return {std::make_pair(prl_spacing, prl_spacing), eol_spacing};
  }
};

}  // namespace irt
