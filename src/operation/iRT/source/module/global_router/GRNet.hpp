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
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include "BoundingBox.hpp"
#include "GRGridGraph.hpp"
#include "LayerCoord.hpp"

namespace irt {

class GRDemandOverride;
class GRReadRecorder;
class Net;
class Pin;

struct GRPin
{
  Pin* pin = nullptr;
  PlanarCoord grid_coord;
  int32_t layer_idx = -1;
  PlanarCoord real_coord;
};

struct GRWireSegment
{
  LayerCoord first;
  LayerCoord second;
};

struct GRViaStack
{
  PlanarCoord coord;
  int32_t bottom_layer_idx = -1;
  int32_t top_layer_idx = -1;
};

struct GRTree
{
  std::vector<GRWireSegment> wire_list;
  std::vector<GRViaStack> via_list;
};

inline bool grCanPackCoord(int32_t x, int32_t y, int32_t layer)
{
  return uint32_t(x) < (1U << 24) && uint32_t(y) < (1U << 24) && uint32_t(layer) < (1U << 15);
}

inline uint64_t grPackCoord(int32_t x, int32_t y, int32_t layer)
{
  return (uint64_t(layer) << 48) | (uint64_t(x) << 24) | uint64_t(y);
}

inline bool grSameEdge(const GRWireEdgeId& a, const GRWireEdgeId& b)
{
  return a.x == b.x && a.y == b.y && a.layer_idx == b.layer_idx;
}

class GRNet
{
 public:
  GRNet() = default;

  void init(Net& net, const GRGridGraph& grid);
  void initFromPins(Net* origin_net, bool is_clock, std::vector<GRPin> pins, const GRGridGraph& grid);

  Net* get_origin_net() const { return origin_net_; }
  const BoundingBox& get_bbox() const { return bbox_; }
  const std::vector<GRPin>& get_pin_list() const { return pin_list_; }
  GRNet localTerminals(std::vector<GRPin> terminals) const
  {
    GRNet net = *this;
    net.pin_list_ = std::move(terminals);
    net.tree_ = GRTree{};
    return net;
  }
  bool isClock() const { return is_clock_; }
  const GRTree& get_tree() const { return tree_; }
  void set_tree(GRTree tree) { tree_ = std::move(tree); }
  // 取走已提交结果, 供单网协议在 ripup 之后暂存; 取走后 tree_ 为空
  GRTree release_tree() { return std::move(tree_); }

  bool isExempt(const GRWireEdgeId& edge_id) const
  {
    if (exempt_edges_.size() <= 16)
      return std::any_of(exempt_edges_.begin(), exempt_edges_.end(), [&](const auto& id) { return grSameEdge(id, edge_id); });
    return std::binary_search(exempt_edges_.begin(), exempt_edges_.end(), edge_id);
  }
  const std::vector<GRWireEdgeId>& getExemptEdges() const { return exempt_edges_; }
  bool isAPViaSide(const PlanarCoord& coord, int32_t layer_idx) const;

  void commitUsage(GRGridGraph& grid, const GRParams& params, const GRTree& tree, std::span<uint16_t> edge_epochs = {},
                   uint16_t epoch = 0) const;
  void markUsageEpochs(const GRGridGraph& grid, const GRTree& tree, std::span<uint16_t> edge_epochs, uint16_t epoch) const;
  void ripupUsage(GRGridGraph& grid, const GRParams& params, const GRTree& tree) const;
  template <class Wire, class Via>
  void visitUsage(const GRGridGraph& grid, const GRTree& tree, Wire wire, Via via) const
  {
    visitUsage(grid, tree, wire, via, [](const GRWireEdgeId&) {});
  }

  template <class Wire, class Via, class Exempt>
  void visitUsage(const GRGridGraph& grid, const GRTree& tree, Wire&& wire, Via&& via, Exempt&& exempt,
                  std::span<const GRPin> pins_override = {}) const
  {
    auto& scratch = usageScratch();
    UsageScratch nested;
    auto& work = scratch.in_use ? nested : scratch;
    struct Restore
    {
      UsageScratch& work;
      ~Restore() { work.in_use = false; }
    } restore{work};
    work.in_use = true;
    buildWireEdges(grid, tree, work.wires);
    const bool has_vias = !tree.via_list.empty();
    if (has_vias)
      buildViaEdges(grid, tree, pins_override.empty() ? std::span<const GRPin>(pin_list_) : pins_override, work);
    for (const auto& edge : work.wires) {
      if (isExempt(edge))
        exempt(edge);
      else
        wire(edge);
    }
    if (has_vias)
      for (const auto& edge : work.vias)
        via(edge);
  }
  void refreshExemptEdgeSet(const GRGridGraph& grid);
  bool hasOverflow(const GRGridGraph& grid) const;
  double getOverflow(const GRGridGraph& grid, const GRTree& tree, const GRDemandOverride* demand_override = nullptr,
                     GRReadRecorder* read_recorder = nullptr) const;

 private:
  void buildExemptEdgeSet(const GRGridGraph& grid);
  void addPinEscapeCorridor(const GRGridGraph& grid, const GRPin& gr_pin, bool is_horizontal, int32_t direction);
  GRWireEdgeId getEscapeEdgeId(int32_t x, int32_t y, bool is_horizontal, int32_t direction, int32_t layer_idx) const;

  void updateUsage(GRGridGraph& grid, const GRParams& params, const GRTree& tree, double sign, std::span<uint16_t> edge_epochs = {},
                   uint16_t epoch = 0) const;
  struct UsageScratch
  {
    bool in_use = false;
    std::vector<GRWireEdgeId> wires, vias, wide_occupied;
    std::vector<uint64_t> occupied;
    std::vector<size_t> via_order;
  };
  static UsageScratch& usageScratch();
  static void buildWireEdges(const GRGridGraph& grid, const GRTree& tree, std::vector<GRWireEdgeId>& wires);
  void buildViaEdges(const GRGridGraph& grid, const GRTree& tree, std::span<const GRPin> pins, UsageScratch& work) const;

  Net* origin_net_ = nullptr;
  BoundingBox bbox_;
  std::vector<GRPin> pin_list_;
  bool is_clock_ = false;
  std::vector<GRWireEdgeId> exempt_edges_;
  GRTree tree_;
};

inline double grMazeEstimatedWork(const GRNet& net)
{
  const auto& box = net.get_bbox().get_grid_rect();
  const size_t pins = net.get_pin_list().size();
  return (1.0 + box.getXSpan()) * (1.0 + box.getYSpan()) * (std::max<size_t>(2, pins) - 1);
}

// 线网调度顺序, 只读 GRNet 自己保存的字段
struct CmpGRNet
{
  bool operator()(const GRNet& first, const GRNet& second) const
  {
    // 时钟线网优先
    if (first.isClock() != second.isClock()) {
      return first.isClock();
    }
    const BoundingBox& first_bbox = first.get_bbox();
    const BoundingBox& second_bbox = second.get_bbox();
    // BoundingBox 大小升序
    double first_total_size = first_bbox.getTotalSize();
    double second_total_size = second_bbox.getTotalSize();
    if (first_total_size != second_total_size) {
      return first_total_size < second_total_size;
    }
    // 长宽比降序
    double first_length_width_ratio = first_bbox.getXSize() / std::max(1.0, static_cast<double>(first_bbox.getYSize()));
    if (first_length_width_ratio < 1.0) {
      first_length_width_ratio = 1.0 / first_length_width_ratio;
    }
    double second_length_width_ratio = second_bbox.getXSize() / std::max(1.0, static_cast<double>(second_bbox.getYSize()));
    if (second_length_width_ratio < 1.0) {
      second_length_width_ratio = 1.0 / second_length_width_ratio;
    }
    if (first_length_width_ratio != second_length_width_ratio) {
      return first_length_width_ratio > second_length_width_ratio;
    }
    // Pin 数降序
    return first.get_pin_list().size() > second.get_pin_list().size();
  }
};

}  // namespace irt
