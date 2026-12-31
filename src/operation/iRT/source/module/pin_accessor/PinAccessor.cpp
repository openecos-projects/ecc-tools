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
#include "PinAccessor.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <tuple>
#include <utility>
#include <vector>

#include "DRCEngine.hpp"
#include "GDSPlotter.hpp"
#include "Monitor.hpp"
#include "PABox.hpp"
#include "PABoxId.hpp"
#include "PAComParam.hpp"
#include "PAIterParam.hpp"
#include "PANet.hpp"
#include "PANode.hpp"
#include "PatchGeometry.hpp"
#include "PlanarCoord.hpp"
#include "RTHeader.hpp"
#include "RTInterface.hpp"
#include "Utility.hpp"

namespace irt {

namespace {
uint64_t nextPADRCEnvironmentKey()
{
  static std::atomic<uint64_t> next{1};
  return next.fetch_add(1, std::memory_order_relaxed);
}

constexpr size_t kMaxRetainedScratchVectorBytes = 256 * 1024;

template <typename T>
void clearPAScratchVector(std::vector<T>& values)
{
  if (values.capacity() > kMaxRetainedScratchVectorBytes / sizeof(T)) {
    std::vector<T>().swap(values);
  } else {
    values.clear();
  }
}

LayerRect toPALayerRect(const ids::Shape& shape)
{
  return LayerRect(PlanarRect(shape.ll_x, shape.ll_y, shape.ur_x, shape.ur_y), shape.layer_idx);
}

// Subtract open obstacles from closed center domains, retaining legal lines
// and points even when a pin or a gap is exactly the size of the landing.
void clipLandingRegions(std::vector<PlanarRect>& regions, const std::vector<PlanarRect>& obstacles)
{
  std::vector<PlanarRect> next;
  for (const auto& o : obstacles) {
    next.clear();
    for (const auto& r : regions) {
      if (!RTUTIL.isOpenOverlap(r, o)) {
        next.push_back(r);
        continue;
      }
      const auto l = r.get_ll_x(), b = r.get_ll_y(), u = r.get_ur_x(), t = r.get_ur_y();
      if (l <= o.get_ll_x())
        next.emplace_back(l, b, o.get_ll_x(), t);
      if (u >= o.get_ur_x())
        next.emplace_back(o.get_ur_x(), b, u, t);
      const auto x1 = std::max(l, o.get_ll_x()), x2 = std::min(u, o.get_ur_x());
      if (b <= o.get_ll_y())
        next.emplace_back(x1, b, x2, o.get_ll_y());
      if (t >= o.get_ur_y())
        next.emplace_back(x1, o.get_ur_y(), x2, t);
    }
    regions.swap(next);
    if (regions.empty())
      break;
  }
}

double getMinInitCost(const PAPin& pin)
{
  double min_cost = std::numeric_limits<double>::max();
  for (const AccessPoint& point : pin.get_access_point_list()) {
    min_cost = std::min(min_cost, point.get_init_cost());
  }
  return min_cost;
}

bool needsBoundaryRecovery(const PAPin& pin, const AccessPoint& selected, const PlanarRect& box_rect)
{
  const double min_init_cost = getMinInitCost(pin);
  if (selected.get_init_cost() <= min_init_cost) {
    return false;
  }
  const auto& die_rect = RTDM.getDatabase().get_die().get_real_rect();
  const int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
  const int32_t x = selected.get_real_x();
  const int32_t y = selected.get_real_y();
  if ((box_rect.get_ll_x() > die_rect.get_ll_x() && x - box_rect.get_ll_x() < detection_distance)
      || (box_rect.get_ur_x() < die_rect.get_ur_x() && box_rect.get_ur_x() - x < detection_distance)
      || (box_rect.get_ll_y() > die_rect.get_ll_y() && y - box_rect.get_ll_y() < detection_distance)
      || (box_rect.get_ur_y() < die_rect.get_ur_y() && box_rect.get_ur_y() - y < detection_distance)) {
    return true;
  }
  return std::ranges::any_of(pin.get_access_point_list(),
                             [&](const AccessPoint& ap) { return ap.get_init_cost() == min_init_cost && !RTUTIL.isInside(box_rect, ap.get_real_coord()); });
}

}  // namespace

class PANodeNetOverflowPool
{
 public:
  void reset(size_t node_count)
  {
    if (node_count > std::numeric_limits<uint32_t>::max()) {
      throw std::length_error("PA node count exceeds the overflow pool node ID range");
    }
    _node_count = node_count;
    _fixed.reset();
    _routed.reset();
  }

 private:
  friend class PABox;

  static constexpr uint32_t kNoSlot = std::numeric_limits<uint32_t>::max();

  struct Entry
  {
    int32_t net_idx;
    uint32_t next;
    uint64_t count;
  };

  class Slab
  {
   public:
    void reset()
    {
      for (uint32_t node_id : _dirty_nodes) {
        _heads[node_id] = {};
      }
      _dirty_nodes.clear();
      _entries.clear();
      _free_head = kNoSlot;
    }

    uint32_t& touchHead(size_t node_count, uint32_t node_id, size_t orient_idx)
    {
      if (_heads.size() < node_count) {
        _heads.resize(node_count);
      }
      Heads& heads = _heads[node_id];
      if (!heads.dirty) {
        _dirty_nodes.push_back(node_id);
        heads.dirty = true;
      }
      return heads.slots[orient_idx];
    }

    uint32_t& head(uint32_t node_id, size_t orient_idx) { return _heads[node_id].slots[orient_idx]; }
    uint32_t head(uint32_t node_id, size_t orient_idx) const { return _heads[node_id].slots[orient_idx]; }
    const Entry& entry(uint32_t slot) const { return _entries[slot]; }

    void spill(uint32_t& head, int32_t old_net, uint16_t old_count, int32_t added_net)
    {
      if (added_net == old_net) {
        head = push({old_net, kNoSlot, uint64_t{old_count} + 1});
        return;
      }
      const uint32_t old_slot = push({old_net, kNoSlot, old_count});
      try {
        head = push({added_net, old_slot, 1});
      } catch (...) {
        recycle(old_slot);
        throw;
      }
    }

    void add(uint32_t& head, int32_t net_idx, bool count_duplicates)
    {
      for (uint32_t slot = head; slot != kNoSlot; slot = _entries[slot].next) {
        Entry& member = _entries[slot];
        if (member.net_idx == net_idx) {
          member.count += count_duplicates;
          return;
        }
      }
      head = push({net_idx, head, 1});
    }

    bool remove(uint32_t& head, int32_t net_idx)
    {
      for (uint32_t* link = &head; *link != kNoSlot; link = &_entries[*link].next) {
        const uint32_t slot = *link;
        Entry& member = _entries[slot];
        if (member.net_idx == net_idx) {
          if (--member.count == 0) {
            *link = member.next;
            recycle(slot);
          }
          return true;
        }
      }
      return false;
    }

    void clearSingle(uint32_t& head)
    {
      recycle(head);
      head = kNoSlot;
    }

   private:
    struct Heads
    {
      std::array<uint32_t, 6> slots = {kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot, kNoSlot};
      bool dirty = false;
    };

    uint32_t push(Entry entry)
    {
      if (_free_head != kNoSlot) {
        const uint32_t slot = _free_head;
        _free_head = _entries[slot].next;
        _entries[slot] = entry;
        return slot;
      }
      if (_entries.size() == kNoSlot) {
        throw std::length_error("PA overflow pool exceeds the slot ID range");
      }
      const auto slot = static_cast<uint32_t>(_entries.size());
      _entries.push_back(entry);
      return slot;
    }

    void recycle(uint32_t slot)
    {
      _entries[slot].next = _free_head;
      _free_head = slot;
    }

    std::vector<Heads> _heads;
    std::vector<uint32_t> _dirty_nodes;
    std::vector<Entry> _entries;
    uint32_t _free_head = kNoSlot;
  };

  size_t _node_count = 0;
  Slab _fixed;
  Slab _routed;
};

void PABox::attachNodeStorage(PANode* base, ptrdiff_t ny, ptrdiff_t nodes_per_layer, size_t node_count, PANodeNetOverflowPool& overflow_pool)
{
  overflow_pool.reset(node_count);
  _node_storage_base = base;
  _neighbor_strides[PANode::getOrientationIdx(Orientation::kEast)] = ny;
  _neighbor_strides[PANode::getOrientationIdx(Orientation::kWest)] = -ny;
  _neighbor_strides[PANode::getOrientationIdx(Orientation::kSouth)] = -1;
  _neighbor_strides[PANode::getOrientationIdx(Orientation::kNorth)] = 1;
  _neighbor_strides[PANode::getOrientationIdx(Orientation::kAbove)] = nodes_per_layer;
  _neighbor_strides[PANode::getOrientationIdx(Orientation::kBelow)] = -nodes_per_layer;
  _node_net_overflow_pool = &overflow_pool;
}

void PABox::detachNodeStorage()
{
  _node_storage_base = nullptr;
  _neighbor_strides.fill(0);
  _node_net_overflow_pool = nullptr;
}

void PABox::addFixedOverflow(PANode& node, size_t orient_idx, int32_t net_idx)
{
  int32_t& state = node._fixed_rect_net_state[orient_idx];
  auto& slab = _node_net_overflow_pool->_fixed;
  const uint32_t node_id = getNodeId(node);
  if (state == PANode::kManyOrientNetIdx) {
    slab.add(slab.head(node_id, orient_idx), net_idx, false);
  } else {
    auto& head = slab.touchHead(_node_net_overflow_pool->_node_count, node_id, orient_idx);
    slab.spill(head, state, 1, net_idx);
    state = PANode::kManyOrientNetIdx;
  }
}

void PABox::delFixedOverflow(PANode& node, size_t orient_idx, int32_t net_idx)
{
  auto& slab = _node_net_overflow_pool->_fixed;
  auto& head = slab.head(getNodeId(node), orient_idx);
  if (slab.remove(head, net_idx) && slab.entry(head).next == PANodeNetOverflowPool::kNoSlot) {
    node._fixed_rect_net_state[orient_idx] = slab.entry(head).net_idx;
    slab.clearSingle(head);
  }
}

void PABox::addRoutedOverflow(PANode& node, size_t orient_idx, int32_t net_idx)
{
  int32_t& state = node._routed_rect_net_state[orient_idx];
  uint16_t& count = node._routed_rect_single_count[orient_idx];
  auto& slab = _node_net_overflow_pool->_routed;
  const uint32_t node_id = getNodeId(node);
  if (count == 0) {
    slab.add(slab.head(node_id, orient_idx), net_idx, true);
  } else {
    auto& head = slab.touchHead(_node_net_overflow_pool->_node_count, node_id, orient_idx);
    slab.spill(head, state, count, net_idx);
    count = 0;
  }
  if (state != net_idx) {
    state = PANode::kManyOrientNetIdx;
  }
}

void PABox::delRoutedOverflow(PANode& node, size_t orient_idx, int32_t net_idx)
{
  int32_t& state = node._routed_rect_net_state[orient_idx];
  uint16_t& count = node._routed_rect_single_count[orient_idx];
  if (state != PANode::kNoOrientNetIdx && count == 0) {
    auto& slab = _node_net_overflow_pool->_routed;
    auto& head = slab.head(getNodeId(node), orient_idx);
    if (slab.remove(head, net_idx)) {
      if (head == PANodeNetOverflowPool::kNoSlot) {
        state = PANode::kNoOrientNetIdx;
      } else if (const auto& member = slab.entry(head); member.next == PANodeNetOverflowPool::kNoSlot) {
        state = member.net_idx;
        if (member.count <= std::numeric_limits<uint16_t>::max()) {
          count = static_cast<uint16_t>(member.count);
          slab.clearSingle(head);
        }
      }
      return;
    }
  }
  RTLOG.error(Loc::current(), "The PA node has no routed contribution to remove!");
}

std::vector<std::pair<Orientation, int32_t>> PABox::getOrientFixedRectSet(const PANode& node) const
{
  std::vector<std::pair<Orientation, int32_t>> result;
  for (Orientation orientation : PANode::kOrientationList) {
    const size_t orient_idx = PANode::getOrientationIdx(orientation);
    const int32_t state = node._fixed_rect_net_state[orient_idx];
    if (state == PANode::kManyOrientNetIdx) {
      const auto& slab = _node_net_overflow_pool->_fixed;
      for (uint32_t slot = slab.head(getNodeId(node), orient_idx); slot != PANodeNetOverflowPool::kNoSlot; slot = slab.entry(slot).next) {
        result.emplace_back(orientation, slab.entry(slot).net_idx);
      }
    } else if (state != PANode::kNoOrientNetIdx) {
      result.emplace_back(orientation, state);
    }
  }
  std::ranges::sort(result);
  return result;
}

std::vector<std::pair<std::pair<Orientation, int32_t>, uint64_t>> PABox::getOrientRoutedRectMap(const PANode& node) const
{
  std::vector<std::pair<std::pair<Orientation, int32_t>, uint64_t>> result;
  for (Orientation orientation : PANode::kOrientationList) {
    const size_t orient_idx = PANode::getOrientationIdx(orientation);
    const int32_t state = node._routed_rect_net_state[orient_idx];
    if (state == PANode::kNoOrientNetIdx) {
      continue;
    }
    const uint16_t count = node._routed_rect_single_count[orient_idx];
    if (count == 0) {
      const auto& slab = _node_net_overflow_pool->_routed;
      for (uint32_t slot = slab.head(getNodeId(node), orient_idx); slot != PANodeNetOverflowPool::kNoSlot; slot = slab.entry(slot).next) {
        const auto& member = slab.entry(slot);
        result.emplace_back(std::pair{orientation, member.net_idx}, member.count);
      }
    } else {
      result.emplace_back(std::pair{orientation, state}, count);
    }
  }
  std::ranges::sort(result);
  return result;
}

struct PASegmentShapes
{
  std::vector<ids::Shape> shapes;
  std::vector<size_t> ends;

  void clear()
  {
    shapes.clear();
    ends.clear();
  }

  std::span<const ids::Shape> getSegment(size_t index) const
  {
    const size_t first = index == 0 ? 0 : ends[index - 1];
    return std::span<const ids::Shape>(shapes).subspan(first, ends[index] - first);
  }

  void append(int32_t net, const Segment<LayerCoord>& segment, std::vector<NetShape>& detailed);
};

struct PABoxDRCCache
{
  using ShapesByNet = std::map<int32_t, std::vector<ids::Shape>>;
  bool initialized = false;
  uint64_t env_cache_key = 0;
  std::vector<ids::Shape> env_ids_shapes;
  std::map<int32_t, PASegmentShapes> env_result_ids_by_net;
  ShapesByNet env_patch_ids_by_net;
  std::set<int32_t> checked_net_set;
  std::set<int32_t> ap_via_checked_net_set;
  ids::RVClusterCache route_cluster_cache;
  ids::RVClusterCache ap_via_cluster_cache;

  void clear();
};

struct PATaskDRCShapes
{
  uint64_t result_version = 0;
  std::optional<uint64_t> expanded_version;
  std::optional<uint64_t> ap_via_version;
  LayerCoord ap_via_coord;
  PASegmentShapes segments;
  std::vector<ids::Shape> patch_shapes;
  std::vector<ids::Shape> ap_via_shapes;
};

struct PANodeStorage
{
  std::unique_ptr<PANode[]> nodes;
  std::unique_ptr<PANode*[]> rows;
  size_t node_capacity = 0;
  size_t row_capacity = 0;

  void allocate(size_t node_count, size_t row_count)
  {
    if (node_count > node_capacity) {
      nodes.reset();
      node_capacity = 0;
      const size_t target = node_count + node_count / 4;
      nodes = std::make_unique<PANode[]>(target);
      node_capacity = target;
    }
    if (row_count > row_capacity) {
      rows.reset();
      row_capacity = 0;
      const size_t target = row_count + row_count / 4;
      rows = std::make_unique_for_overwrite<PANode*[]>(target);
      row_capacity = target;
    }
  }
};

struct PinAccessor::PAWorkerScratch
{
  ViaCostScratch via_cost;
  PANodeStorage nodes;
  PANodeNetOverflowPool node_net_overflow_pool;
  PABoxDRCCache drc;
  std::vector<PATaskDRCShapes> task_shapes;
  std::vector<ids::Shape> route_result_shapes;
  std::vector<ids::Shape> ap_via_result_shapes;
  std::vector<ids::Shape> patch_env_shapes;
  std::vector<ids::Shape> patch_result_shapes;
  std::vector<NetShape> detailed_shapes;
  std::vector<PAFixedShape> fixed_shapes;
  std::vector<bool> drc_routing_mask;
  std::vector<std::pair<int32_t, size_t>> fixed_pin_order;

  void releaseBox();
};

void PASegmentShapes::append(int32_t net, const Segment<LayerCoord>& segment, std::vector<NetShape>& detailed)
{
  RTDM.getNetDetailedShapeList(net, segment, detailed);
  for (const NetShape& shape : detailed) {
    shapes.push_back(RTI.getIDSShape(net, LayerRect(shape), shape.get_is_routing()));
  }
  ends.push_back(shapes.size());
}

void PABoxDRCCache::clear()
{
  initialized = false;
  route_cluster_cache.reset();
  ap_via_cluster_cache.reset();
  env_result_ids_by_net.clear();
  env_patch_ids_by_net.clear();
  checked_net_set.clear();
  ap_via_checked_net_set.clear();
  clearPAScratchVector(env_ids_shapes);
}

void PinAccessor::PAWorkerScratch::releaseBox()
{
  node_net_overflow_pool.reset(0);
  drc.clear();
  clearPAScratchVector(via_cost.candidate);
  clearPAScratchVector(via_cost.result);
  clearPAScratchVector(via_cost.fixed_hits);
  clearPAScratchVector(task_shapes);
  clearPAScratchVector(route_result_shapes);
  clearPAScratchVector(ap_via_result_shapes);
  clearPAScratchVector(patch_env_shapes);
  clearPAScratchVector(patch_result_shapes);
  clearPAScratchVector(detailed_shapes);
  clearPAScratchVector(fixed_shapes);
  clearPAScratchVector(fixed_pin_order);
}

// public

void PinAccessor::initInst()
{
  if (_pa_instance == nullptr) {
    _pa_instance = new PinAccessor();
  }
}

PinAccessor& PinAccessor::getInst()
{
  if (_pa_instance == nullptr) {
    RTLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_pa_instance;
}

void PinAccessor::destroyInst()
{
  if (_pa_instance != nullptr) {
    delete _pa_instance;
    _pa_instance = nullptr;
  }
}

// function

void PinAccessor::access()
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");
  PAModel pa_model = initPAModel();
  setPAComParam(pa_model);
  initRoutingLayerCosts();
  initCutLayerInteractions();
  initSelectedViaMasters(pa_model);
  initCutLayerSpacingTable();
  initAccessPointList(pa_model);
  buildAccessPointGrid(pa_model);
  // debugPlotPAModel(pa_model, "init");
  routePAModel(pa_model);
  uploadAccessPoint(pa_model);
  // uploadAccessResult(pa_model);
  // uploadAccessPatch(pa_model);
  // uploadViolation(pa_model);
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

// private

PinAccessor* PinAccessor::_pa_instance = nullptr;

// Model, stage, box and task flow.

void PinAccessor::routePAModel(PAModel& pa_model)
{
  int32_t cost_unit = RTDM.getReferencePitch();
  double prefer_wire_unit = 1;
  double non_prefer_wire_unit = 2.5 * prefer_wire_unit;
  double via_unit = 2 * non_prefer_wire_unit * cost_unit;
  double fixed_rect_unit = 4 * non_prefer_wire_unit * cost_unit;
  double routed_rect_unit = 2 * non_prefer_wire_unit * cost_unit;
  double violation_unit = 4 * non_prefer_wire_unit * cost_unit;
  std::vector<PAIterParam> pa_iter_param_list;
  pa_iter_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, via_unit, 3, 0, 3, fixed_rect_unit, routed_rect_unit, violation_unit, 20, 20);
  pa_iter_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, via_unit, 3, 1, 3, fixed_rect_unit, routed_rect_unit, violation_unit, 80, 20);
  pa_iter_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, via_unit, 3, 2, 3, fixed_rect_unit, routed_rect_unit, violation_unit, 80, 20);
  pa_iter_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, via_unit, 3, 0, 3, 2 * fixed_rect_unit, 2 * routed_rect_unit, 2 * violation_unit, 100,
                                  20);
  pa_iter_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, via_unit, 3, 1, 3, 2 * fixed_rect_unit, 2 * routed_rect_unit, 2 * violation_unit, 100,
                                  20);
  pa_iter_param_list.emplace_back(prefer_wire_unit, non_prefer_wire_unit, via_unit, 3, 2, 3, 2 * fixed_rect_unit, 2 * routed_rect_unit, 2 * violation_unit, 100,
                                  20);

  pa_model.set_initial_routing(true);

  for (int32_t i = 0, iter = 1; i < static_cast<int32_t>(pa_iter_param_list.size()); i++, iter++) {
    Monitor iter_monitor;
    RTLOG.info(Loc::current(), "***** Begin iteration ", iter, "/", pa_iter_param_list.size(), "(", RTUTIL.getPercentage(iter, pa_iter_param_list.size()),
               ") *****");
    // debugPlotPAModel(pa_model, "before");
    setPAIterParam(pa_model, iter, pa_iter_param_list[i]);
    initPABoxMap(pa_model);
    buildPinOwner(pa_model);
    // Boxes capture the initial-routing flag before subsequent iterations clear it.
    pa_model.set_initial_routing(false);
    buildBoxSchedule(pa_model);
    splitPAResult(pa_model);
    // debugPlotPAModel(pa_model, "middle");
    routePABoxMap(pa_model);
    updateViolation(pa_model);
    updatePAModel(pa_model);
    freePABoxMap(pa_model);
    updateBestResult(pa_model);
    // debugPlotPAModel(pa_model, "after");
    updateSummary(pa_model);
    printSummary(pa_model);
    outputNetCSV(pa_model);
    outputViolationCSV(pa_model);
    RTLOG.info(Loc::current(), "***** End Iteration ", iter, "/", pa_iter_param_list.size(), "(", RTUTIL.getPercentage(iter, pa_iter_param_list.size()), ")",
               iter_monitor.getStatsInfo(), "*****");
    if (stopIteration(pa_model, pa_iter_param_list)) {
      break;
    }
  }
  selectBestResult(pa_model);
}

void PinAccessor::routePABoxMap(PAModel& pa_model)
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  std::vector<PAWorkerScratch> worker_scratch(omp_get_max_threads());
  size_t total_box_num = 0;
  for (const std::vector<PABoxId>& pa_box_id_list : pa_model.get_pa_box_id_list_list()) {
    total_box_num += pa_box_id_list.size();
  }

  size_t routed_box_num = 0;
  for (const std::vector<PABoxId>& pa_box_id_list : pa_model.get_pa_box_id_list_list()) {
    Monitor stage_monitor;
    routePABoxList(pa_model, pa_box_id_list, worker_scratch);
    routed_box_num += pa_box_id_list.size();
    RTLOG.info(Loc::current(), "Routed ", routed_box_num, "/", total_box_num, "(", RTUTIL.getPercentage(routed_box_num, total_box_num), ") boxes with ",
               static_cast<int32_t>(pa_model.get_route_violation_list().size()), " violations", stage_monitor.getStatsInfo());
  }

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void PinAccessor::routePABoxList(PAModel& pa_model, const std::vector<PABoxId>& pa_box_id_list, std::vector<PAWorkerScratch>& worker_scratch)
{
  if (pa_box_id_list.empty()) {
    return;
  }
  GridMap<PABox>& pa_box_map = pa_model.get_pa_box_map();
  const bool initial_routing = pa_box_map[pa_box_id_list.front().get_x()][pa_box_id_list.front().get_y()].get_initial_routing();
  std::vector<PABoxId> boxes_to_route;
  std::vector<PABoxId> boxes_to_import;
  const std::vector<PABoxId>* target_box_id_list = &pa_box_id_list;

  if (!initial_routing) {
    buildRouteViolation(pa_model, pa_box_id_list);
    std::vector<PABoxId> boxes_to_expand;
    for (const PABoxId& pa_box_id : pa_box_id_list) {
      PABox& pa_box = pa_box_map[pa_box_id.get_x()][pa_box_id.get_y()];
      const bool has_violations = !pa_box.get_curr_result().get_route_violation_list().empty();
      const bool has_recovery = pa_box.has_boundary_recovery();
      if (has_violations) {
        boxes_to_expand.push_back(pa_box_id);
      }
      if (has_violations || has_recovery) {
        boxes_to_route.push_back(pa_box_id);
      }
      if (has_violations || has_recovery || pa_box.has_missing_owner_entries()) {
        boxes_to_import.push_back(pa_box_id);
      }
    }
    expandDirtyBoxAccessPoints(pa_model, boxes_to_expand);
    target_box_id_list = &boxes_to_import;
    buildPAEnvironment(pa_model, boxes_to_route, pa_box_id_list);
  } else {
    buildPAEnvironment(pa_model, pa_box_id_list, pa_box_id_list);
    buildRouteViolation(pa_model, pa_box_id_list);
  }

  const std::vector<PABoxId>& active_box_id_list = *target_box_id_list;
#pragma omp parallel for schedule(dynamic, 16)
  for (size_t box_idx = 0; box_idx < active_box_id_list.size(); box_idx++) {
    const PABoxId& pa_box_id = active_box_id_list[box_idx];
    PABox& pa_box = pa_box_map[pa_box_id.get_x()][pa_box_id.get_y()];
    buildAccessPoint(pa_model, pa_box);
    initPATaskList(pa_model, pa_box);
    initPATaskResult(pa_box);
  }

#pragma omp parallel for schedule(dynamic, 1)
  for (size_t box_idx = 0; box_idx < active_box_id_list.size(); box_idx++) {
    const PABoxId& pa_box_id = active_box_id_list[box_idx];
    PABox& pa_box = pa_box_map[pa_box_id.get_x()][pa_box_id.get_y()];
    routePABox(pa_model, pa_box, worker_scratch[omp_get_thread_num()]);
  }

  updatePAEnvironmentIndex(pa_model, active_box_id_list);
  updateRouteViolation(pa_model, pa_box_id_list);
}

void PinAccessor::routePABox(PAModel& pa_model, PABox& pa_box, PAWorkerScratch& scratch)
{
  bool need_route = needRouting(pa_box);
  if (need_route || !pa_box.get_curr_result().get_route_violation_list().empty()) {
    pa_box.set_dirty(true);
  }
  if (need_route) {
    initActiveLayers(pa_box);
    buildFixedRect(pa_box, scratch);
    buildBoxTrackAxis(pa_box);
    buildLayerNodeMap(pa_box, scratch);
    pa_box.get_layer_shadow_map().resize(RTDM.getDatabase().get_routing_layer_list().size());
    buildPANodeNeighbor(pa_box);
    buildBoxEnvironment(pa_box);
    exemptPinShape(pa_model, pa_box);
    // debugPlotPABox(pa_box, "before");
    scratch.task_shapes.resize(pa_box.get_pa_task_list().size());
    routePABox(pa_box, scratch);
    // debugPlotPABox(pa_box, "after");
  }
  uploadPABoxResult(pa_model, pa_box);
  if (need_route) {
    pa_box.get_fixed_geometry().swapShapes(scratch.fixed_shapes);
  }
  freePABox(pa_box);
  if (need_route) {
    scratch.releaseBox();
  }
}

void PinAccessor::routePABox(PABox& pa_box, PAWorkerScratch& scratch)
{
  std::vector<int32_t> routing_task_list = initTaskSchedule(pa_box);
  if (!pa_box.get_initial_routing() && !routing_task_list.empty() && pa_box.get_curr_result().get_route_violation_list().empty()) {
    pa_box.get_best_result() = pa_box.get_curr_result();
    pa_box.get_best_result().set_valid(true);
  }
  int32_t routing_rounds = 0;
  while (!routing_task_list.empty()) {
    for (int32_t task_idx : routing_task_list) {
      PATask* routing_task = &pa_box.get_pa_task_list()[task_idx];
      removeTaskResult(pa_box, routing_task);
      if (!routePATask(pa_box, routing_task, scratch)) {
        RTLOG.error(Loc::current(), "No PA path in box (", pa_box.get_pa_box_id().get_x(), ",", pa_box.get_pa_box_id().get_y(), "), net ",
                    routing_task->get_net_idx(), ", pin ", routing_task->get_pa_pin()->get_pin_idx(), ", task ", task_idx, "!");
      }
      patchPATask(pa_box, routing_task, scratch);
      routing_task->addRoutedTimes();
    }
    updateRouteViolationList(pa_box, scratch);
    updateAccessPoint(pa_box, pa_box.get_task_order_list());
    updateBestResult(pa_box);
    updateTaskSchedule(pa_box, routing_task_list, routing_rounds);
    routing_rounds++;
  }
  if (routing_rounds > 0) {
    if (!pa_box.get_best_result().get_route_violation_list().empty())
      repairAccessConflicts(pa_box);
    selectBestResult(pa_box);
  }
}

std::vector<std::vector<AccessPoint>> PinAccessor::getJointAccessCombinations(PABox& box, const std::vector<int32_t>& cluster)
{
  struct Option
  {
    AccessPoint ap;
    std::vector<NetShape> shapes;
    ViaConflictCost cost;
  };
  std::vector<std::vector<Option>> options(cluster.size());
  ViaCostScratch scratch;
  for (size_t i = 0; i < cluster.size(); ++i) {
    auto& task = box.get_pa_task_list()[cluster[i]];
    auto& choices = options[i];
    for (const auto* source : task.get_source_access_points()) {
      if (source->get_landing_tier() == PALandingTier::kUncertifiedFallback)
        continue;
      for (auto via : source->get_candidate_via_list()) {
        const auto below = via.get_below_layer_idx();
        const auto& pt = source->get_real_coord();
        Segment<LayerCoord> segment({pt, below}, {pt, below + 1}, via);
        const ViaConflictCost cost = getViaMasterCost(box, task.get_net_idx(), segment, scratch);
        auto& choice = choices.emplace_back(*source, scratch.candidate, cost);
        choice.ap.set_candidate_via_list({via});
      }
    }
    if (choices.empty())
      return {};
    std::ranges::sort(choices, [](const Option& a, const Option& b) {
      const auto key = [](const Option& o) {
        return std::tuple{o.cost,
                          o.ap.get_init_cost(),
                          o.ap.get_landing_tier(),
                          o.ap.get_layer_idx(),
                          o.ap.get_real_x(),
                          o.ap.get_real_y(),
                          candidateViaRank(o.ap.get_candidate_via_list().front())};
      };
      return key(a) < key(b);
    });
    // Keep spatial alternatives before filling the remaining slots with other masters.
    std::set<LayerCoord, CmpLayerCoordByXASC> coords;
    std::vector<Option> unique, extra;
    for (auto& choice : choices)
      (coords.insert(choice.ap.getRealLayerCoord()).second ? unique : extra).push_back(std::move(choice));
    for (auto& choice : extra)
      unique.push_back(std::move(choice));
    choices = std::move(unique);
    if (choices.size() > 8)
      choices.resize(8);
  }
  struct Trial
  {
    std::vector<AccessPoint> points;
    ViaConflictCost pair_cost;
    ViaConflictCost env_cost;
    double init_cost;
  };
  std::vector<Trial> trials;
  std::vector<const Option*> selected;
  const auto enumerate = [&](auto&& self, ViaConflictCost pairs, ViaConflictCost env, double init) -> void {
    if (selected.size() == options.size()) {
      auto& trial = trials.emplace_back();
      trial.pair_cost = pairs;
      trial.env_cost = env;
      trial.init_cost = init;
      for (const auto* option : selected)
        trial.points.push_back(option->ap);
      return;
    }
    for (const auto& option : options[selected.size()]) {
      ViaConflictCost cost = pairs;
      for (const auto* prior : selected) {
        for (const auto& shape : prior->shapes)
          cost += getViaShapeCost(option.shapes, shape.get_is_routing(), shape.get_layer_idx(), shape);
      }
      ViaConflictCost next_env = env;
      next_env += option.cost;
      selected.push_back(&option);
      self(self, cost, next_env, init + option.ap.get_init_cost());
      selected.pop_back();
    }
  };
  enumerate(enumerate, {}, {}, 0.0);
  std::stable_sort(trials.begin(), trials.end(), [](const Trial& a, const Trial& b) {
    return std::tie(a.pair_cost, a.env_cost, a.init_cost) < std::tie(b.pair_cost, b.env_cost, b.init_cost);
  });
  std::vector<std::vector<AccessPoint>> combinations;
  for (auto& trial : trials) {
    combinations.push_back(std::move(trial.points));
    if (combinations.size() == 64)
      break;
  }
  return combinations;
}

void PinAccessor::repairAccessConflicts(PABox& box)
{
  auto& best = box.get_best_result();
  auto& current = box.get_curr_result();
  auto& tasks = box.get_pa_task_list();
  std::set<std::vector<int32_t>> clusters;
  for (const auto& violation : best.get_route_violation_list()) {
    if (!isPinAccessViolation(violation.get_violation_type()))
      continue;
    const auto pitch = RTDM.getViolationPitch(violation);
    std::vector<int32_t> nearby;
    for (const auto& task : tasks) {
      if ((!task.get_pa_pin()->get_is_core() && !task.get_pa_pin()->get_is_macro()) || !violation.get_violation_net_set().contains(task.get_net_idx()))
        continue;
      const auto& coord = best.get_task_result_list()[task.get_task_idx()].get_access_point().get_real_coord();
      if (nearPinAccess(violation.get_violation_shape().get_real_rect(), {coord, coord}, pitch))
        nearby.push_back(task.get_task_idx());
    }
    if (nearby.size() >= 2 && nearby.size() <= 3)
      clusters.insert(nearby);
  }
  if (clusters.empty())
    return;
  // Two markers sharing one terminal can require a simultaneous three-pin move.
  std::map<int32_t, std::set<int32_t>> neighbors;
  for (const auto& group : clusters) {
    if (group.size() != 2)
      continue;
    neighbors[group[0]].insert(group[1]);
    neighbors[group[1]].insert(group[0]);
  }
  for (const auto& [id, adjacent] : neighbors) {
    if (adjacent.size() != 2)
      continue;
    std::vector<int32_t> triple{id, *adjacent.begin(), *adjacent.rbegin()};
    std::ranges::sort(triple);
    clusters.insert(std::move(triple));
  }
  // The graph still represents the last round. Rebase it once on the saved best.
  const auto restore = [&](PATask& task) {
    const int id = task.get_task_idx();
    auto& result = current.get_task_result_list()[id];
    result = best.get_task_result_list()[id];
    task.set_selected_access_point(&result.get_access_point());
    for (auto& segment : result.get_segment_list())
      updateRectToEnvironment(box, ChangeType::kAdd, task.get_net_idx(), segment, false);
    for (auto& patch : result.get_patch_list())
      updateRectToEnvironment(box, ChangeType::kAdd, task.get_net_idx(), patch, true, false);
  };
  for (auto& task : tasks)
    removeTaskResult(box, &task);
  for (auto& task : tasks)
    restore(task);
  current.get_route_violation_list() = best.get_route_violation_list();
  for (const auto& cluster : clusters) {
    if (best.get_route_violation_list().empty())
      break;
    const auto rip_up = [&]() {
      for (int id : cluster) {
        removeTaskResult(box, &tasks[id]);
        current.get_task_result_list()[id] = PATaskResult{};
      }
    };
    rip_up();
    auto combinations = getJointAccessCombinations(box, cluster);
    PAWorkerScratch trial;
    for (auto& combination : combinations) {
      // Isolate DRC shape versions and cluster caches. Never add trial violations
      // to the persistent history costs on the graph.
      trial.drc.clear();
      trial.task_shapes.clear();
      trial.task_shapes.resize(tasks.size());
      bool complete = true;
      for (size_t i = 0; i < cluster.size(); ++i) {
        auto& task = tasks[cluster[i]];
        auto groups = task.get_pa_group_list();
        auto sources = task.get_source_access_points();
        auto pinned = groups;
        pinned.front().set_coord_list({combination[i].getRealLayerCoord()});
        task.set_pa_group_list(std::move(pinned));
        task.get_source_access_points() = {&combination[i]};
        complete = routePATask(box, &task, trial);
        if (complete)
          patchPATask(box, &task, trial);
        task.set_pa_group_list(std::move(groups));
        task.get_source_access_points() = std::move(sources);
        if (!complete)
          break;
      }
      if (complete) {
        updateAccessPoint(box, cluster);
        updateRouteViolationList(box, trial, false);
        updateBestResult(box, /*require_improvement=*/true);
      }
      rip_up();
      for (int id : cluster)
        tasks[id].set_selected_access_point(nullptr);
      current.get_route_violation_list() = best.get_route_violation_list();
      if (best.get_route_violation_list().empty())
        break;
    }
    for (int id : cluster)
      restore(tasks[id]);
  }
}

bool PinAccessor::routePATask(PABox& pa_box, PATask* pa_task, PAWorkerScratch& scratch)
{
  if (pa_box.get_initial_routing() && pa_task->get_routed_times() == 0 && tryDirectVerticalRoute(pa_box, pa_task, scratch)) {
    return true;
  }
  initSingleRouteTask(pa_box, pa_task);
  if (!routeSinglePath(pa_box, scratch)) {
    pa_box.get_route_state().resetPath();
    pa_box.get_route_state().resetTask();
    return false;
  }
  pa_box.get_route_state().get_routing_segment_list() = getRoutingSegmentListByNode(pa_box.get_route_state().get_path_head_node());
  selectAccessPoint(pa_box);
  pa_box.get_route_state().resetPath();
  updateTaskResult(pa_box, scratch, getRoutingSegmentList(pa_box));
  pa_box.get_route_state().resetTask();
  return true;
}

void PinAccessor::patchPATask(PABox& pa_box, PATask* pa_task, PAWorkerScratch& scratch)
{
  if (pa_box.get_initial_routing() && pa_task->get_routed_times() == 0 && tryFastPatchPATask(pa_box, pa_task, scratch)) {
    return;
  }
  initSinglePatchTask(pa_box, pa_task, scratch);
  GTLPolyInt patch_poly;
  while (searchViolation(pa_box, patch_poly)) {
    patchSingleViolation(pa_box, patch_poly, scratch);
    pa_box.get_patch_state().set_curr_patch_violation(Violation());
  }
  updateTaskPatch(pa_box, scratch);
  pa_box.get_patch_state().resetTask();
}

// Model and candidate preparation.

PAModel PinAccessor::initPAModel()
{
  std::vector<Net>& net_list = RTDM.getDatabase().get_net_list();

  PAModel pa_model;
  pa_model.set_pa_net_list(convertToPANetList(net_list));
  return pa_model;
}

std::vector<PANet> PinAccessor::convertToPANetList(std::vector<Net>& net_list)
{
  std::vector<PANet> pa_net_list;
  pa_net_list.reserve(net_list.size());
  for (Net& net : net_list) {
    convertToPANet(net, pa_net_list.emplace_back());
  }
  return pa_net_list;
}

void PinAccessor::convertToPANet(Net& net, PANet& pa_net)
{
  pa_net.set_origin_net(&net);
  pa_net.set_net_idx(net.get_net_idx());
  pa_net.set_connect_type(net.get_connect_type());
  auto& pa_pin_list = pa_net.get_pa_pin_list();
  pa_pin_list.reserve(net.get_pin_list().size());
  for (Pin& pin : net.get_pin_list()) {
    pa_pin_list.emplace_back(&pin);
  }
  pa_net.set_bounding_box(net.get_bounding_box());
}

void PinAccessor::setPAComParam(PAModel& pa_model)
{
  // Keep the front via master plus two deterministic alternatives.
  PAComParam pa_com_param(20, 2, 8);
  RTLOG.info(Loc::current(), "max_candidate_point_num: ", pa_com_param.get_max_candidate_point_num());
  RTLOG.info(Loc::current(), "extra_via_master_num: ", pa_com_param.get_extra_via_master_num());
  RTLOG.info(Loc::current(), "ap_per_via_master: ", pa_com_param.get_ap_per_via_master());
  pa_model.set_pa_com_param(pa_com_param);
}

void PinAccessor::initSelectedViaMasters(PAModel& pa_model)
{
  _macro_obs_trees = buildMacroObsRTreeList();
  _selected_via_master_list_map.clear();
  for (const RoutingLayer& layer : RTDM.getDatabase().get_routing_layer_list()) {
    _selected_via_master_list_map.emplace(layer.get_layer_idx(), getSelectedViaMasterList(pa_model, layer.get_layer_idx()));
  }
}

void PinAccessor::initAccessPointList(PAModel& pa_model)
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  auto& pa_net_list = pa_model.get_pa_net_list();
  size_t pin_count = 0;
  for (PANet& pa_net : pa_net_list) {
    pin_count += pa_net.get_pa_pin_list().size();
  }
  std::vector<std::pair<int32_t, PAPin*>> net_pin_pair_list;
  net_pin_pair_list.reserve(pin_count);
  for (PANet& pa_net : pa_net_list) {
    for (PAPin& pa_pin : pa_net.get_pa_pin_list()) {
      net_pin_pair_list.emplace_back(pa_net.get_net_idx(), &pa_pin);
    }
  }
#pragma omp parallel for schedule(dynamic, 256)
  for (auto& [net_idx, pin] : net_pin_pair_list) {
    pin->get_access_point_list() = buildPinAccessPoints(pa_model, net_idx, *pin, false);
  }
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

struct PinAccessor::APGeometryCache
{
  using FixedHits = std::vector<std::pair<int32_t, const EXTLayerRect*>>;
  std::map<std::array<int32_t, 4>, std::vector<PlanarRect>> shrink_by_enclosure;
  std::map<LayerRect, FixedHits, CmpLayerRectByXASC> fixed_by_window;
};

namespace {
using PinLayerShapes = std::pair<int32_t, std::vector<EXTLayerRect>>;

std::vector<PinLayerShapes> orderedPinLayers(const PAPin& pin)
{
  std::vector<PinLayerShapes> layers;
  for (const auto& shape : pin.get_routing_shape_list()) {
    const int32_t idx = shape.get_layer_idx();
    auto it = std::ranges::find(layers, idx, &PinLayerShapes::first);
    if (it == layers.end())
      layers.emplace_back(idx, std::vector<EXTLayerRect>{shape});
    else
      it->second.push_back(shape);
  }
  if (pin.get_is_core()) {
    std::ranges::sort(layers, std::greater<>(), &PinLayerShapes::first);
    return layers;
  }

  const auto& routing = RTDM.getDatabase().get_routing_layer_list();
  const auto& config = RTDM.getConfig();
  const auto direction = pin.get_preferred_escape_direction();
  const auto rank = [&](const PinLayerShapes& layer) {
    const int32_t idx = layer.first;
    const bool in_range = idx >= config.bottom_routing_layer_idx && idx <= config.top_routing_layer_idx;
    const bool matches = direction != Direction::kNone && routing.at(idx).get_prefer_direction() == direction;
    const bool preferred = idx == pin.get_preferred_conn_layer_idx() && (in_range || matches);
    return std::tuple{preferred, in_range, matches, idx};
  };
  std::ranges::sort(layers, std::greater<>(), rank);
  return layers;
}

bool inPrimaryGCell(const PlanarCoord& coord, const ScaleAxis& axis, const BoundingBox& bounds, const PlanarCoord& grid, int32_t lb_x, int32_t lb_y)
{
  return RTUTIL.getGCellGridLB(coord.get_x(), axis.get_x_grid_list()) == lb_x && RTUTIL.getGCellGridLB(coord.get_y(), axis.get_y_grid_list()) == lb_y
         && RTUTIL.getGCellGridCoordByBBox(coord, axis, bounds) == grid;
}
}  // namespace

std::vector<AccessPoint> PinAccessor::buildPinAccessPoints(PAModel& pa_model, int32_t net_idx, PAPin& pin, bool expand_vias)
{
  const auto layers = orderedPinLayers(pin);
  auto& db = RTDM.getDatabase();
  const auto& config = RTDM.getConfig();
  const int32_t bottom = config.bottom_routing_layer_idx;
  const int32_t top = config.top_routing_layer_idx;
  const PlanarRect* core_cell_bbox = pin.get_is_core() ? &pin.get_inst_bbox() : nullptr;
  const auto generate = [&](bool use_selected_vias, PALandingTier tier, bool allow_cut_micro_shift = false) -> std::vector<AccessPoint> {
    for (const auto& [layer, shapes] : layers) {
      std::vector<PALegalShape> legal;
      auto mode = PALandingMode::kViaMaster;
      if (!use_selected_vias || _selected_via_master_list_map.empty()) {
        const auto plan = selectPinEscapePlan(pin.get_is_core(), layer, bottom, top, db.get_routing_layer_list().size());
        ViaMaster* master = nullptr;
        if (plan.isPlanar()) {
          mode = PALandingMode::kPlanarWire;
        } else {
          const auto below = *plan.first_via_below_layer_idx;
          auto& vias = db.get_layer_via_master_list();
          if (size_t(below) >= vias.size() || vias[below].empty())
            continue;
          master = &vias[below].front();
        }
        legal = getPlanarLegalShapeList(net_idx, shapes, master, mode, nullptr, tier, core_cell_bbox, allow_cut_micro_shift);
      } else {
        auto iter = _selected_via_master_list_map.find(layer);
        if (iter == _selected_via_master_list_map.end())
          continue;
        APGeometryCache geometry_cache;
        APGeometryCache* cache = iter->second.size() > 1 ? &geometry_cache : nullptr;
        for (ViaMaster* master : iter->second) {
          const int other = master->get_below_enclosure().get_layer_idx() == layer ? master->get_above_enclosure().get_layer_idx()
                                                                                   : master->get_below_enclosure().get_layer_idx();
          if ((layer <= bottom && other < layer) || (layer >= top && other > layer))
            continue;
          auto regions = getPlanarLegalShapeList(net_idx, shapes, master, mode, cache, tier, core_cell_bbox, allow_cut_micro_shift);
          legal.insert(legal.end(), regions.begin(), regions.end());
        }
      }
      auto points = getAccessPointList(pa_model, net_idx, pin.get_pin_idx(), legal, mode);
      if (!points.empty())
        return points;
    }
    return {};
  };
  std::vector<AccessPoint> points;
  if (!expand_vias || !pin.get_is_core()) {
    points = generate(false, PALandingTier::kEnclosureInPin);
  }
  const bool need_via_search
      = pin.get_is_core()
            ? (expand_vias || std::ranges::count_if(points, [](const AccessPoint& ap) { return ap.get_init_cost() == 0; }) < 2)
            : (pin.get_is_macro() && (points.empty() || (expand_vias && std::ranges::none_of(points, [](const AccessPoint& ap) { return ap.get_init_cost() == 0; }))));
  if (need_via_search) {
    auto strict = generate(true, PALandingTier::kEnclosureInPin);
    auto extended = generate(true, PALandingTier::kCutInPin);
    // A given coordinate has one source node. Keep only the best tier's masters.
    std::map<LayerCoord, AccessPoint, CmpLayerCoordByXASC> merged;
    for (auto* list : {&strict, &points, &extended}) {
      for (auto& ap : *list)
        merged.try_emplace(ap.getRealLayerCoord(), std::move(ap));
    }
    points.clear();
    for (auto& [coord, ap] : merged)
      points.push_back(std::move(ap));
    pin.set_via_candidates_expanded(true);
    if (points.empty() && pin.get_is_core()) {
      // Before dropping to uncertified landings, allow bounded manufacturing-grid
      // micro-shifts inside the pin span with full obstacle/cut-spacing certification.
      points = generate(true, PALandingTier::kCutInPin, /*allow_cut_micro_shift=*/true);
    }
    if (points.empty() && pin.get_is_core()) {
      // Only a full-enclosure landing can be retained after failed clipping.
      points = generate(true, PALandingTier::kUncertifiedFallback);
    }
  }
  AccessPoint& selected = pin.get_access_point();
  if (expand_vias && selected.get_layer_idx() >= 0 && selected.get_real_coord() != PlanarCoord(-1, -1)
      && std::ranges::none_of(points, [&](AccessPoint& point) { return point.getRealLayerCoord() == selected.getRealLayerCoord(); })) {
    points.push_back(selected);
  }
  // Exhaust inset landings on every layer before allowing a raw pin boundary.
  for (bool inset : {true, false}) {
    if (!points.empty())
      break;
    for (const auto& [layer, shapes] : layers) {
      std::vector<PALegalShape> legal;
      if (inset) {
        legal = getPlanarLegalShapeList(net_idx, shapes, nullptr, PALandingMode::kPlanarWire, nullptr, PALandingTier::kUncertifiedFallback);
      } else {
        for (const auto& shape : shapes)
          legal.push_back({LayerRect(shape.get_real_rect(), layer), ViaMasterIdx(), PALandingTier::kUncertifiedFallback});
      }
      points = getAccessPointList(pa_model, net_idx, pin.get_pin_idx(), legal, PALandingMode::kPlanarWire);
      if (!points.empty())
        break;
    }
  }
  // When an IO pad pin lies on an active routing layer surrounded by macro/pad
  // OBS (often falling through to kUncertifiedFallback planar landings), prefer
  // on-track points whose pin metal strictly contains at least one active
  // adjacent-layer via enclosure (checking upward escape first) so DR can drop
  // a via without overhanging into surrounding OBS.
  if ((pin.get_is_pad() || (pin.get_is_macro() && points.front().get_landing_tier() == PALandingTier::kUncertifiedFallback)) && !points.empty()) {
    const int32_t layer = points.front().get_layer_idx();
    if (layer >= bottom && layer <= top) {
      const auto layer_it = std::ranges::find(layers, layer, &PinLayerShapes::first);
      if (layer_it != layers.end()) {
        std::vector<PlanarRect> origin_pin_shapes;
        origin_pin_shapes.reserve(layer_it->second.size());
        for (const auto& shape : layer_it->second) {
          origin_pin_shapes.push_back(shape.get_real_rect());
        }
        const int32_t half_min_width = db.get_routing_layer_list()[layer].get_min_width() / 2;
        auto& layer_vias = db.get_layer_via_master_list();
        auto filterByViaContainment = [&](int32_t below) -> std::vector<AccessPoint> {
          if (below < 0 || static_cast<size_t>(below) >= layer_vias.size())
            return {};
          const int32_t other = (below == layer) ? layer + 1 : layer - 1;
          if (other < bottom || other > top)
            return {};
          std::vector<std::pair<PlanarRect, const ViaMaster*>> via_safe_rects;
          for (ViaMaster& via : layer_vias[below]) {
            if (via.get_cut_shape_list().empty() || !via.get_via_master_idx().isValid())
              continue;
            const PlanarRect enc = getViaEnclosure(via, layer);
            std::array insets{std::max(half_min_width, -enc.get_ll_x()), std::max(half_min_width, -enc.get_ll_y()),
                              std::max(half_min_width, enc.get_ur_x()), std::max(half_min_width, enc.get_ur_y())};
            for (const auto& cut : via.get_cut_shape_list()) {
              insets[0] = std::max(insets[0], -cut.get_ll_x());
              insets[1] = std::max(insets[1], -cut.get_ll_y());
              insets[2] = std::max(insets[2], cut.get_ur_x());
              insets[3] = std::max(insets[3], cut.get_ur_y());
            }
            for (const PlanarRect& shrunk : RTUTIL.getClosedShrinkedRectListByBoost(origin_pin_shapes, insets[0], insets[1], insets[2], insets[3])) {
              via_safe_rects.emplace_back(shrunk, &via);
            }
          }
          if (via_safe_rects.empty())
            return {};
          std::vector<AccessPoint> kept;
          kept.reserve(points.size());
          for (const AccessPoint& ap : points) {
            if (ap.get_init_cost() > 0.0)
              continue;
            const bool fits = std::ranges::any_of(via_safe_rects, [&](const auto& entry) {
              return RTUTIL.isInside(entry.first, ap.get_real_coord()) && entry.second->fitsInDie(ap.get_real_coord())
                     && !RTDM.hasEscapeCutObstacleConflict(net_idx, ap.getRealLayerCoord(), *entry.second);
            });
            if (fits) {
              kept.push_back(ap);
            }
          }
          return kept;
        };
        std::vector<AccessPoint> via_safe = filterByViaContainment(layer);
        if (via_safe.empty()) {
          via_safe = filterByViaContainment(layer - 1);
        }
        if (!via_safe.empty()) {
          points = std::move(via_safe);
        }
      }
    }
  }
  if (points.empty()) {
    RTLOG.error(Loc::current(), "No in-die access coordinate for net ", net_idx, ", pin ", pin.get_pin_idx(), "!");
  }
  std::ranges::sort(points, CmpLayerCoordByXASC(), [](AccessPoint& point) { return point.getRealLayerCoord(); });
  return points;
}

std::vector<PALegalShape> PinAccessor::getPlanarLegalShapeList(int32_t curr_net_idx, const std::vector<EXTLayerRect>& pin_shape_list, ViaMaster* via_master,
                                                               PALandingMode mode, APGeometryCache* cache, PALandingTier tier,
                                                               const PlanarRect* core_cell_bbox, bool allow_cut_micro_shift)
{
  if (pin_shape_list.empty()) {
    RTLOG.error(Loc::current(), "The pin_shape_list is empty!");
    return {};
  }
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();

  int32_t curr_layer_idx = pin_shape_list.front().get_layer_idx();
  if (curr_layer_idx < 0 || curr_layer_idx >= static_cast<int32_t>(routing_layer_list.size())) {
    RTLOG.error(Loc::current(), "The pin layer index is out of range: ", curr_layer_idx);
    return {};
  }
  const PlanarRect enclosure = getAccessEnclosure(curr_layer_idx, curr_layer_idx, via_master, mode);
  const int32_t half_min_width = routing_layer_list[curr_layer_idx].get_min_width() / 2;
  std::array insets{std::max(half_min_width, -enclosure.get_ll_x()), std::max(half_min_width, -enclosure.get_ll_y()),
                    std::max(half_min_width, enclosure.get_ur_x()), std::max(half_min_width, enclosure.get_ur_y())};
  const bool cut_only = tier == PALandingTier::kCutInPin;
  if (cut_only && !via_master)
    return {};
  if (via_master) {
    if (via_master->get_cut_shape_list().empty() || !via_master->get_via_master_idx().isValid())
      return {};
    if (cut_only)
      insets.fill(0);
    // Keep cuts inside the pin even if a master's cuts extend past its enclosure.
    for (const auto& cut : via_master->get_cut_shape_list()) {
      insets[0] = std::max(insets[0], -cut.get_ll_x());
      insets[1] = std::max(insets[1], -cut.get_ll_y());
      insets[2] = std::max(insets[2], cut.get_ur_x());
      insets[3] = std::max(insets[3], cut.get_ur_y());
    }
    if (cut_only && allow_cut_micro_shift) {
      insets = computeCutMicroShiftInsets(insets, enclosure, RTDM.getDatabase().get_manufacture_grid());
    }
  }
  const bool enclosure_contained_in_pin = !cut_only;
  const auto shrink = [&] {
    std::vector<PlanarRect> origin_pin_shapes;
    origin_pin_shapes.reserve(pin_shape_list.size());
    for (const auto& shape : pin_shape_list) {
      if (curr_layer_idx != shape.get_layer_idx()) {
        RTLOG.error(Loc::current(), "The pin_shape_list is not on the same layer!");
      }
      origin_pin_shapes.push_back(shape.get_real_rect());
    }
    auto shrunk = RTUTIL.getClosedShrinkedRectListByBoost(origin_pin_shapes, insets[0], insets[1], insets[2], insets[3]);
    for (const PlanarRect& rect : shrunk) {
      RTUTIL.getClosedGCellGridRect(rect, gcell_axis);
    }
    return shrunk;
  };
  std::vector<PlanarRect> local_shrunk;
  const std::vector<PlanarRect>* shrunk = &local_shrunk;
  if (cache) {
    auto [iter, inserted] = cache->shrink_by_enclosure.try_emplace(insets);
    if (inserted) {
      iter->second = shrink();
    }
    shrunk = &iter->second;
  } else {
    local_shrunk = shrink();
  }
  if (shrunk->empty()) {
    return {};
  }
  const auto obs_layer_idx_list = getAccessObstacleLayerList(curr_layer_idx, via_master, mode);
  std::vector<PlanarRect> legal_rect_list = *shrunk;
  if (via_master) {
    const PlanarRect& die_valid = via_master->get_die_valid_rect();
    for (auto& r : legal_rect_list) {
      r.set_ll(std::max(r.get_ll_x(), die_valid.get_ll_x()), std::max(r.get_ll_y(), die_valid.get_ll_y()));
      r.set_ur(std::min(r.get_ur_x(), die_valid.get_ur_x()), std::min(r.get_ur_y(), die_valid.get_ur_y()));
    }
    if (cut_only && core_cell_bbox != nullptr && curr_layer_idx < RTDM.getConfig().bottom_routing_layer_idx
        && core_cell_bbox->get_ll_x() < core_cell_bbox->get_ur_x()) {
      const int32_t half_spacing = (routing_layer_list[curr_layer_idx].getPRLSpacing(enclosure) + 1) / 2;
      int32_t pin_ll_x = pin_shape_list.front().get_real_ll_x();
      int32_t pin_ur_x = pin_shape_list.front().get_real_ur_x();
      for (const auto& shape : pin_shape_list) {
        pin_ll_x = std::min(pin_ll_x, shape.get_real_ll_x());
        pin_ur_x = std::max(pin_ur_x, shape.get_real_ur_x());
      }
      // Keep cut-in-pin overhang within the standard cell's horizontal abutment
      // margin so post-route decap/filler insertion cannot introduce spacing DRCs.
      const int32_t safe_ll_x = std::min(core_cell_bbox->get_ll_x() + half_spacing, pin_ll_x);
      const int32_t safe_ur_x = std::max(core_cell_bbox->get_ur_x() - half_spacing, pin_ur_x);
      const int32_t min_center_x = safe_ll_x - enclosure.get_ll_x();
      const int32_t max_center_x = safe_ur_x - enclosure.get_ur_x();
      for (auto& r : legal_rect_list) {
        r.set_ll_x(std::max(r.get_ll_x(), min_center_x));
        r.set_ur_x(std::min(r.get_ur_x(), max_center_x));
      }
    }
    std::erase_if(legal_rect_list, [](auto& rect) { return rect.isIncorrect(); });
    if (legal_rect_list.empty()) {
      return {};
    }
  }
  for (int32_t layer : obs_layer_idx_list) {
    if (tier == PALandingTier::kUncertifiedFallback) {
      continue;
    }
    auto obstacles = getAccessObstacleList(curr_net_idx, curr_layer_idx, layer, pin_shape_list, enclosure_contained_in_pin, *shrunk, via_master, mode, cache);
    clipLandingRegions(legal_rect_list, obstacles);
    if (legal_rect_list.empty())
      return {};
  }
  if (legal_rect_list.size() > 1) {
    auto vertical = RTUTIL.mergeRectListByBoost(legal_rect_list, Direction::kVertical);
    auto horizontal = RTUTIL.mergeRectListByBoost(legal_rect_list, Direction::kHorizontal);
    legal_rect_list = std::move(vertical);
    legal_rect_list.insert(legal_rect_list.end(), horizontal.begin(), horizontal.end());
  }
  std::vector<PALegalShape> legal_shape_list;
  for (const auto& r : legal_rect_list)
    legal_shape_list.push_back({LayerRect(r, curr_layer_idx), via_master ? via_master->get_via_master_idx() : ViaMasterIdx(), tier});
  return legal_shape_list;
}

PlanarRect PinAccessor::getAccessEnclosure(int32_t curr_layer_idx, int32_t target_layer_idx, ViaMaster* via_master, PALandingMode mode)
{
  auto& database = RTDM.getDatabase();
  if (mode == PALandingMode::kPlanarWire) {
    const int32_t h = database.get_routing_layer_list()[curr_layer_idx].get_min_width() / 2;
    return PlanarRect(-h, -h, h, h);
  }
  if (via_master)
    return getViaEnclosure(*via_master, target_layer_idx);

  const auto& layer_enclosure_map = database.get_layer_enclosure_map();
  const auto& config = RTDM.getConfig();
  const int32_t layer_num = static_cast<int32_t>(database.get_routing_layer_list().size());
  const int32_t escape_target = selectDefaultEscapeTargetLayer(curr_layer_idx, config.bottom_routing_layer_idx, config.top_routing_layer_idx, layer_num);
  if (escape_target == curr_layer_idx) {
    return layer_enclosure_map.at(target_layer_idx);
  }
  const int32_t escape_below = std::min(curr_layer_idx, escape_target);
  const auto& layer_via_master_list = database.get_layer_via_master_list();
  if (escape_below >= 0 && static_cast<size_t>(escape_below) < layer_via_master_list.size()) {
    const auto& via_masters = layer_via_master_list[static_cast<size_t>(escape_below)];
    if (!via_masters.empty()) {
      const ViaMaster& escape_via = via_masters.front();
      if (escape_via.get_below_enclosure().get_layer_idx() == target_layer_idx) {
        return escape_via.get_below_enclosure();
      }
      if (escape_via.get_above_enclosure().get_layer_idx() == target_layer_idx) {
        return escape_via.get_above_enclosure();
      }
    }
  }
  return layer_enclosure_map.at(target_layer_idx);
}

std::vector<int32_t> PinAccessor::getAccessObstacleLayerList(int32_t curr_layer_idx, ViaMaster* via_master, PALandingMode mode)
{
  if (mode == PALandingMode::kPlanarWire)
    return {curr_layer_idx};
  int32_t layer_num = static_cast<int32_t>(RTDM.getDatabase().get_routing_layer_list().size());
  std::vector<int32_t> obs_layer_idx_list;
  if (via_master != nullptr) {
    int32_t below_layer_idx = via_master->get_below_enclosure().get_layer_idx();
    int32_t above_layer_idx = via_master->get_above_enclosure().get_layer_idx();
    if (curr_layer_idx == below_layer_idx) {
      obs_layer_idx_list = {curr_layer_idx, above_layer_idx};
    } else if (curr_layer_idx == above_layer_idx) {
      obs_layer_idx_list = {below_layer_idx, curr_layer_idx};
    } else {
      RTLOG.error(Loc::current(), "The via master is not adjacent to the pin layer!");
      return {};
    }
  } else {
    const auto& config = RTDM.getConfig();
    obs_layer_idx_list
        = {curr_layer_idx, selectDefaultEscapeTargetLayer(curr_layer_idx, config.bottom_routing_layer_idx, config.top_routing_layer_idx, layer_num)};
  }
  for (int32_t obs_layer_idx : obs_layer_idx_list) {
    if (obs_layer_idx < 0 || obs_layer_idx >= layer_num) {
      RTLOG.error(Loc::current(), "The obstacle layer index is out of range: ", obs_layer_idx);
      return {};
    }
  }
  return obs_layer_idx_list;
}

std::vector<PlanarRect> PinAccessor::getAccessObstacleList(int32_t curr_net_idx, int32_t curr_layer_idx, int32_t obs_layer_idx,
                                                           const std::vector<EXTLayerRect>& pin_shape_list, bool enclosure_contained_in_pin,
                                                           const std::vector<PlanarRect>& shrinked_rect_list, ViaMaster* via_master, PALandingMode mode,
                                                           APGeometryCache* cache)
{
  const RoutingLayer& routing_layer = RTDM.getDatabase().get_routing_layer_list()[obs_layer_idx];
  const PlanarRect enclosure = getAccessEnclosure(curr_layer_idx, obs_layer_idx, via_master, mode);
  std::pair<int32_t, int32_t> eol_spacing(routing_layer.get_eol_spacing(), routing_layer.get_eol_within());
  if (!routing_layer.isPreferH()) {
    std::swap(eol_spacing.first, eol_spacing.second);
  }
  std::vector<PlanarRect> obs_shape_list;
  const auto skip_contained_same_layer_obs = [&](const PlanarRect& obs_rect, bool allow_abutting_instance_obs) {
    if (obs_layer_idx != curr_layer_idx || !enclosure_contained_in_pin) {
      return false;
    }
    return std::ranges::none_of(pin_shape_list, [&](const EXTLayerRect& pin_shape) {
      return allow_abutting_instance_obs ? RTUTIL.isOpenOverlap(obs_rect, pin_shape.get_real_rect())
                                         : RTUTIL.isClosedOverlap(obs_rect, pin_shape.get_real_rect());
    });
  };
  const auto expand_blocked = [&](const PlanarRect& obs, int32_t sx, int32_t sy) {
    PlanarRect blocked(obs.get_ll_x() - sx - enclosure.get_ur_x(), obs.get_ll_y() - sy - enclosure.get_ur_y(), obs.get_ur_x() + sx - enclosure.get_ll_x(),
                       obs.get_ur_y() + sy - enclosure.get_ll_y());
    if (std::ranges::any_of(shrinked_rect_list, [&](const auto& r) { return RTUTIL.isOpenOverlap(r, blocked); }))
      obs_shape_list.push_back(blocked);
  };
  const auto add_obstacle = [&](const PlanarRect& obs, int32_t min_spacing, bool is_instance_obs) {
    if (skip_contained_same_layer_obs(obs, is_instance_obs))
      return;
    const auto prl = std::max({0, min_spacing, routing_layer.getPRLSpacing(obs), routing_layer.getPRLSpacing(enclosure)});
    expand_blocked(obs, prl, prl);
    if ((obs_layer_idx != curr_layer_idx || !enclosure_contained_in_pin) && (eol_spacing.first > prl || eol_spacing.second > prl))
      expand_blocked(obs, std::max(0, eol_spacing.first), std::max(0, eol_spacing.second));
  };
  const auto add_keepout_obstacle = [&](const PlanarRect& obs, const Obstacle& keepout) {
    int32_t sp = 0;
    if (keepout.get_min_spacing() > 0) {
      sp = keepout.get_min_spacing();
    } else if (keepout.get_effective_width() > 0) {
      sp = routing_layer.getPRLSpacing(std::max(keepout.get_effective_width(), enclosure.getWidth()));
    }
    expand_blocked(obs, sp, sp);
  };
  const auto& table = routing_layer.get_prl_spacing_table();
  int32_t margin = std::max({0, eol_spacing.first, eol_spacing.second});
  for (size_t i = 0; i < table.get_width_list().size(); ++i)
    margin = std::max(margin, table.get_width_parallel_length_map()[i].back());
  const auto search_window = [&](const PlanarRect& r) {
    return LayerRect(r.get_ll_x() + enclosure.get_ll_x() - margin, r.get_ll_y() + enclosure.get_ll_y() - margin, r.get_ur_x() + enclosure.get_ur_x() + margin,
                     r.get_ur_y() + enclosure.get_ur_y() + margin, obs_layer_idx);
  };
  if (size_t(obs_layer_idx) < _macro_obs_trees.size() && !_macro_obs_trees[obs_layer_idx].empty()) {
    const auto& tree = _macro_obs_trees[obs_layer_idx];
    auto query = RTUTIL.convertToBGRectInt(search_window(RTUTIL.getBoundingBox(shrinked_rect_list)));
    for (auto it = tree.qbegin(bgi::intersects(query)); it != tree.qend(); ++it) {
      const auto* macro = it->second.first;
      for (const auto& r : macro->obs_rect_list)
        add_obstacle(r, macro->min_spacing, true);
    }
  }
  APGeometryCache::FixedHits local_hits;
  const auto query_hits = [&](const LayerRect& window, APGeometryCache::FixedHits& hits) {
    RTDM.forEachFixedRect(true, window, [&](int32_t net_idx, const EXTLayerRect* rect) { hits.emplace_back(net_idx, rect); });
  };
  for (const PlanarRect& shrinked_rect : shrinked_rect_list) {
    const LayerRect window = search_window(shrinked_rect);
    const auto* hits = &local_hits;
    if (cache) {
      auto [iter, inserted] = cache->fixed_by_window.try_emplace(window);
      if (inserted) {
        query_hits(window, iter->second);
      }
      hits = &iter->second;
    } else {
      local_hits.clear();
      query_hits(window, local_hits);
    }
    for (const auto& [net_idx, fixed_rect] : *hits) {
      if (net_idx == curr_net_idx) {
        continue;
      }
      const Obstacle* obs_meta = net_idx == -1 ? RTDM.findObstacle(fixed_rect, true) : nullptr;
      if (obs_meta != nullptr && obs_meta->is_keepout_blockage()) {
        add_keepout_obstacle(fixed_rect->get_real_rect(), *obs_meta);
      } else {
        add_obstacle(fixed_rect->get_real_rect(), 0, obs_meta != nullptr && obs_meta->is_instance_obs());
      }
    }
  }
  std::ranges::sort(obs_shape_list, CmpPlanarRectByXASC());
  obs_shape_list.erase(std::unique(obs_shape_list.begin(), obs_shape_list.end()), obs_shape_list.end());
  return obs_shape_list;
}

std::vector<AccessPoint> PinAccessor::getAccessPointList(PAModel& pa_model, int32_t net_idx, int32_t pin_idx, const std::vector<PALegalShape>& legal_shape_list,
                                                         PALandingMode mode, bool all_tracks)
{
  if (legal_shape_list.empty()) {
    return {};
  }
  Die& die = RTDM.getDatabase().get_die();
  int32_t manufacture_grid = RTDM.getDatabase().get_manufacture_grid();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  if (manufacture_grid <= 0) {
    RTLOG.error(Loc::current(), "The manufacture grid is invalid: ", manufacture_grid);
    return {};
  }
  int32_t ap_per_via_master = std::max(1, pa_model.get_pa_com_param().get_ap_per_via_master());
  if (all_tracks)
    ap_per_via_master = INT32_MAX;
  const double violation_unit = all_tracks ? 0.0 : 4 * 2.5 * RTDM.getReferencePitch();

  PlanarRect die_valid_rect = die.get_real_rect();
  int32_t shrinked_size = INT32_MAX;
  for (const PALegalShape& legal_shape : legal_shape_list) {
    int32_t layer_idx = legal_shape.shape.get_layer_idx();
    if (layer_idx < 0 || layer_idx >= static_cast<int32_t>(routing_layer_list.size())) {
      RTLOG.error(Loc::current(), "The legal shape layer index is out of range: ", layer_idx);
      return {};
    }
    shrinked_size = std::min(shrinked_size, routing_layer_list[layer_idx].get_min_width() / 2);
  }
  if (shrinked_size != INT32_MAX && RTUTIL.hasShrinkedRect(die_valid_rect, shrinked_size)) {
    die_valid_rect = RTUTIL.getShrinkedRect(die_valid_rect, shrinked_size);
  }

  const bool via_mode = mode == PALandingMode::kViaMaster;
  if (via_mode && std::ranges::any_of(legal_shape_list, [](const PALegalShape& s) { return !s.via_master_idx.isValid(); })) {
    RTLOG.error(Loc::current(), "The via-mode legal shape is missing a via master index!");
    return {};
  }
  std::map<LayerCoord, int32_t, CmpLayerCoordByXASC> coord_track_num_map;
  std::map<std::pair<int32_t, int32_t>, std::map<LayerCoord, int32_t, CmpLayerCoordByXASC>> via_coord_track_num_map;
  for (const PALegalShape& legal_shape : legal_shape_list) {
    const LayerRect& shape = legal_shape.shape;
    int32_t ll_x = shape.get_ll_x();
    int32_t ll_y = shape.get_ll_y();
    int32_t ur_x = shape.get_ur_x();
    int32_t ur_y = shape.get_ur_y();
    int32_t curr_layer_idx = shape.get_layer_idx();
    while (ll_x % manufacture_grid != 0) {
      ll_x++;
    }
    while (ll_y % manufacture_grid != 0) {
      ll_y++;
    }
    while (ur_x % manufacture_grid != 0) {
      ur_x--;
    }
    while (ur_y % manufacture_grid != 0) {
      ur_y--;
    }
    if (ll_x > ur_x || ll_y > ur_y) {
      continue;
    }
    const auto x_track_list = RTDM.getLandingTracks(curr_layer_idx, true, ll_x, ur_x);
    const auto y_track_list = RTDM.getLandingTracks(curr_layer_idx, false, ll_y, ur_y);
    std::vector<int32_t> x_candidate_list = all_tracks ? x_track_list : getCandidateAxisCoordList(ll_x, ur_x, manufacture_grid, x_track_list);
    std::vector<int32_t> y_candidate_list = all_tracks ? y_track_list : getCandidateAxisCoordList(ll_y, ur_y, manufacture_grid, y_track_list);

    std::map<LayerCoord, int32_t, CmpLayerCoordByXASC>* via_coord_track_map = nullptr;
    if (via_mode) {
      std::pair<int32_t, int32_t> via_key(legal_shape.via_master_idx.get_below_layer_idx(), legal_shape.via_master_idx.get_via_idx());
      if (via_key.first < 0 || via_key.first >= static_cast<int32_t>(RTDM.getDatabase().get_layer_via_master_list().size()) || via_key.second < 0
          || via_key.second >= static_cast<int32_t>(RTDM.getDatabase().get_layer_via_master_list()[via_key.first].size())) {
        RTLOG.error(Loc::current(), "The legal shape via master index is out of range!");
        return {};
      }
      via_coord_track_map = &via_coord_track_num_map[via_key];
    }
    for (int32_t x : x_candidate_list) {
      for (int32_t y : y_candidate_list) {
        LayerCoord layer_coord(x, y, curr_layer_idx);
        if (!RTUTIL.isInside(die_valid_rect, layer_coord)) {
          continue;
        }
        if (x % manufacture_grid != 0 || y % manufacture_grid != 0) {
          RTLOG.error(Loc::current(), "The coord is off_grid!");
        }
        int32_t track_num = std::binary_search(x_track_list.begin(), x_track_list.end(), x) + std::binary_search(y_track_list.begin(), y_track_list.end(), y);
        if (via_mode) {
          via_coord_track_map->try_emplace(layer_coord, track_num);
        } else {
          auto [iter, inserted] = coord_track_num_map.emplace(layer_coord, track_num);
          if (!inserted) {
            iter->second = std::max(iter->second, track_num);
          }
        }
      }
    }
  }

  const auto tier = legal_shape_list.front().tier;
  if (via_mode && RTDM.hasFixedCuts() && tier != PALandingTier::kUncertifiedFallback) {
    const auto& masters = RTDM.getDatabase().get_layer_via_master_list();
    for (auto& [key, coords] : via_coord_track_num_map) {
      const auto& via = masters[key.first][key.second];
      std::erase_if(coords, [&](const auto& entry) { return RTDM.hasEscapeCutObstacleConflict(net_idx, entry.first, via); });
    }
  }
  // Raw fallback still needs one landing even if planar sampling has no budget.
  const int32_t budget = pa_model.get_pa_com_param().get_max_candidate_point_num();
  const int32_t planar_limit = tier == PALandingTier::kUncertifiedFallback ? std::max(1, budget) : budget;
  auto points = via_mode ? selectViaAccessPointList(pin_idx, ap_per_via_master, violation_unit, via_coord_track_num_map)
                         : selectPlanarAccessPointList(pin_idx, planar_limit, violation_unit, coord_track_num_map);
  for (auto& point : points)
    point.set_landing_tier(tier);
  return points;
}

std::vector<int32_t> PinAccessor::getCandidateAxisCoordList(int32_t ll, int32_t ur, int32_t manufacture_grid, const std::vector<int32_t>& track_list)
{
  std::vector<int32_t> coord_list;
  coord_list.reserve(track_list.size() + 4);
  coord_list.insert(coord_list.end(), track_list.begin(), track_list.end());
  coord_list.push_back(ll);
  if ((ur - ll) / manufacture_grid % 2 == 0) {
    coord_list.push_back((ll + ur) / 2);
  } else {
    coord_list.push_back((ll + ur - manufacture_grid) / 2);
    coord_list.push_back((ll + ur + manufacture_grid) / 2);
  }
  coord_list.push_back(ur);
  std::ranges::sort(coord_list);
  coord_list.erase(std::unique(coord_list.begin(), coord_list.end()), coord_list.end());
  return coord_list;
}

std::vector<AccessPoint> PinAccessor::selectViaAccessPointList(
    int32_t pin_idx, int32_t ap_per_via_master, double violation_unit,
    const std::map<std::pair<int32_t, int32_t>, std::map<LayerCoord, int32_t, CmpLayerCoordByXASC>>& via_coord_track_num_map)
{
  struct Candidate
  {
    LayerCoord coord;
    int32_t track_num;
  };
  std::vector<AccessPoint> access_point_list;
  if (ap_per_via_master != INT32_MAX)
    access_point_list.reserve(via_coord_track_num_map.size() * ap_per_via_master);
  std::map<LayerCoord, size_t, CmpLayerCoordByXASC> coord_access_point_map;
  for (const auto& [via_key, coord_track_num_map] : via_coord_track_num_map) {
    ViaMasterIdx via_master_idx(via_key.first, via_key.second);
    std::vector<Candidate> candidate_list;
    candidate_list.reserve(coord_track_num_map.size());
    for (const auto& [coord, track_num] : coord_track_num_map) {
      candidate_list.push_back({coord, track_num});
    }
    std::ranges::sort(candidate_list, [](const Candidate& a, const Candidate& b) {
      return a.track_num != b.track_num ? a.track_num > b.track_num : CmpLayerCoordByXASC()(a.coord, b.coord);
    });
    size_t selected_num = std::min(static_cast<size_t>(ap_per_via_master), candidate_list.size());
    for (size_t i = 0; i < selected_num; i++) {
      const Candidate& candidate = candidate_list[i];
      auto [iter, inserted] = coord_access_point_map.emplace(candidate.coord, access_point_list.size());
      double init_cost = getAccessPointInitCost(candidate.track_num, violation_unit);
      if (inserted) {
        access_point_list.emplace_back(pin_idx, candidate.coord);
        access_point_list.back().set_init_cost(init_cost);
      } else if (init_cost < access_point_list[iter->second].get_init_cost()) {
        access_point_list[iter->second].set_init_cost(init_cost);
      }
      AccessPoint& access_point = access_point_list[iter->second];
      access_point.get_candidate_via_list().push_back(via_master_idx);
    }
  }
  return access_point_list;
}

std::vector<AccessPoint> PinAccessor::selectPlanarAccessPointList(int32_t pin_idx, int32_t max_candidate_point_num, double violation_unit,
                                                                  const std::map<LayerCoord, int32_t, CmpLayerCoordByXASC>& coord_track_num_map)
{
  std::vector<StratifiedPlanarCoord> ranked_coords;
  ranked_coords.reserve(coord_track_num_map.size());
  for (const auto& [coord, track_num] : coord_track_num_map) {
    ranked_coords.push_back({coord, track_num});
  }
  auto layer_coord_list = sampleStratifiedPlanarCoords(ranked_coords, max_candidate_point_num);
  std::vector<AccessPoint> access_point_list;
  access_point_list.reserve(layer_coord_list.size());
  for (LayerCoord& layer_coord : layer_coord_list) {
    access_point_list.emplace_back(pin_idx, layer_coord);
    access_point_list.back().set_init_cost(getAccessPointInitCost(coord_track_num_map.at(layer_coord), violation_unit));
  }
  return access_point_list;
}

double PinAccessor::getAccessPointInitCost(int32_t track_num, double violation_unit)
{
  return track_num == 2 ? 0 : (track_num == 1 ? violation_unit / 4.0 : violation_unit / 2.0);
}

int32_t PinAccessor::getTargetLayerIdx(bool is_core, int32_t curr_layer_idx)
{
  const auto& config = RTDM.getConfig();
  return selectPinEscapePlan(is_core, curr_layer_idx, config.bottom_routing_layer_idx, config.top_routing_layer_idx,
                             RTDM.getDatabase().get_routing_layer_list().size())
      .target_layer_idx;
}

void PinAccessor::buildPinTargetCoordList(const PAPin& pa_pin, const PlanarRect& box_rect, std::vector<LayerCoord>& target_coord_list)
{
  int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
  auto& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  std::map<int32_t, std::vector<PlanarRect>> layer_region_map;
  // Include every candidate AP, even when its center lies outside this box.
  for (const AccessPoint& access_point : pa_pin.get_access_point_list()) {
    int32_t curr_layer_idx = access_point.get_layer_idx();
    if (curr_layer_idx < 0 || curr_layer_idx >= static_cast<int32_t>(routing_layer_list.size())) {
      RTLOG.error(Loc::current(), "Invalid PA source layer ", curr_layer_idx, " for pin ", pa_pin.get_pin_idx());
    }
    PlanarRect region = RTUTIL.getEnlargedRect(access_point.get_real_coord(), detection_distance);
    // Normalize the bounds because clamping to zero can invert a range.
    if (region.isIncorrect()) {
      region = PlanarRect(std::min(region.get_ll_x(), region.get_ur_x()), std::min(region.get_ll_y(), region.get_ur_y()),
                          std::max(region.get_ll_x(), region.get_ur_x()), std::max(region.get_ll_y(), region.get_ur_y()));
    }
    if (RTUTIL.hasRegularRect(region, box_rect)) {
      layer_region_map[curr_layer_idx].push_back(RTUTIL.getRegularRect(region, box_rect));
    }
  }
  for (const auto& [source_layer_idx, region_list] : layer_region_map) {
    int32_t target_layer_idx = getTargetLayerIdx(pa_pin.get_is_core(), source_layer_idx);
    if (target_layer_idx < 0 || target_layer_idx >= static_cast<int32_t>(routing_layer_list.size())) {
      RTLOG.error(Loc::current(), "Invalid PA target layer ", target_layer_idx, " for pin ", pa_pin.get_pin_idx());
    }
    buildLayerTargetCoordList(routing_layer_list[source_layer_idx], target_layer_idx, region_list, target_coord_list);
  }
  // Each source layer is ordered and unique; different source layers may share a target layer.
  if (layer_region_map.size() > 1) {
    std::ranges::sort(target_coord_list, CmpLayerCoordByXASC());
    target_coord_list.erase(std::unique(target_coord_list.begin(), target_coord_list.end()), target_coord_list.end());
  }
}

void PinAccessor::buildLayerTargetCoordList(RoutingLayer& source_layer, int32_t target_layer_idx, const std::vector<PlanarRect>& region_list,
                                            std::vector<LayerCoord>& target_coord_list)
{
  auto& target = RTDM.getDatabase().get_routing_layer_list()[target_layer_idx];
  const auto tracks = [&](bool x, int32_t lo, int32_t hi) {
    if (source_layer.isPreferH() != target.isPreferH() && source_layer.isPreferH() != x)
      return RTUTIL.getScaleList(lo, hi, source_layer.getPreferTrackGridList());
    return RTDM.getLandingTracks(target_layer_idx, x, lo, hi);
  };
  // Union overlapping AP windows before expanding their Cartesian products.
  std::map<int32_t, std::vector<std::pair<int32_t, int32_t>>> x_y_range_map;
  for (const PlanarRect& region : region_list) {
    int32_t ll_y = region.get_ll_y();
    int32_t ur_y = region.get_ur_y();
    RTUTIL.swapByASC(ll_y, ur_y);
    for (int32_t x : tracks(true, region.get_ll_x(), region.get_ur_x())) {
      x_y_range_map[x].emplace_back(ll_y, ur_y);
    }
  }
  for (auto& [x, y_range_list] : x_y_range_map) {
    std::ranges::sort(y_range_list);
    for (size_t i = 0; i < y_range_list.size();) {
      auto [ll_y, ur_y] = y_range_list[i++];
      while (i < y_range_list.size() && y_range_list[i].first <= ur_y) {
        ur_y = std::max(ur_y, y_range_list[i++].second);
      }
      for (int32_t y : tracks(false, ll_y, ur_y)) {
        target_coord_list.emplace_back(x, y, target_layer_idx);
      }
    }
  }
}

std::vector<ViaMaster*> PinAccessor::getSelectedViaMasterList(PAModel& pa_model, int32_t routing_layer_idx)
{
  struct CmpViaMasterByPA
  {
    int64_t getSymmetry(const LayerRect& rect) const
    {
      return std::abs(static_cast<int64_t>(rect.get_ll_x()) + rect.get_ur_x()) + std::abs(static_cast<int64_t>(rect.get_ll_y()) + rect.get_ur_y());
    }
    int64_t getArea(const LayerRect& rect) const { return static_cast<int64_t>(rect.getXSpan()) * rect.getYSpan(); }
    bool operator()(ViaMaster* a, ViaMaster* b) const
    {
      int64_t a_symmetry = getSymmetry(a->get_below_enclosure()) + getSymmetry(a->get_above_enclosure());
      int64_t b_symmetry = getSymmetry(b->get_below_enclosure()) + getSymmetry(b->get_above_enclosure());
      if (a_symmetry != b_symmetry) {
        return a_symmetry < b_symmetry;
      }
      int64_t a_below_area = getArea(a->get_below_enclosure());
      int64_t b_below_area = getArea(b->get_below_enclosure());
      if (a_below_area != b_below_area) {
        return a_below_area < b_below_area;
      }
      int64_t a_above_area = getArea(a->get_above_enclosure());
      int64_t b_above_area = getArea(b->get_above_enclosure());
      if (a_above_area != b_above_area) {
        return a_above_area < b_above_area;
      }
      return a->get_via_master_idx().get_via_idx() < b->get_via_master_idx().get_via_idx();
    }
  };

  int32_t extra_via_master_num = pa_model.get_pa_com_param().get_extra_via_master_num();
  std::vector<std::vector<ViaMaster>>& layer_via_master_list = RTDM.getDatabase().get_layer_via_master_list();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  std::vector<ViaMaster*> selected_via_master_list;
  if (routing_layer_idx < 0 || routing_layer_idx >= static_cast<int32_t>(routing_layer_list.size())) {
    RTLOG.error(Loc::current(), "The routing layer index is out of range: ", routing_layer_idx);
    return selected_via_master_list;
  }
  for (std::vector<ViaMaster>& via_master_list : layer_via_master_list) {
    if (via_master_list.empty()) {
      continue;
    }
    ViaMaster& front_via_master = via_master_list.front();
    if (front_via_master.get_below_enclosure().get_layer_idx() != routing_layer_idx
        && front_via_master.get_above_enclosure().get_layer_idx() != routing_layer_idx) {
      continue;
    }
    selected_via_master_list.push_back(&front_via_master);
    if (extra_via_master_num <= 0) {
      continue;
    }
    std::vector<ViaMaster*> extra_via_master_list;
    for (ViaMaster& via_master : via_master_list) {
      if (&via_master != &front_via_master) {
        extra_via_master_list.push_back(&via_master);
      }
    }
    std::sort(extra_via_master_list.begin(), extra_via_master_list.end(), CmpViaMasterByPA());
    int32_t extra_num = std::min(extra_via_master_num, static_cast<int32_t>(extra_via_master_list.size()));
    selected_via_master_list.insert(selected_via_master_list.end(), extra_via_master_list.begin(), extra_via_master_list.begin() + extra_num);
  }
  return selected_via_master_list;
}

PlanarRect PinAccessor::getViaEnclosure(ViaMaster& via_master, int32_t routing_layer_idx)
{
  if (via_master.get_below_enclosure().get_layer_idx() == routing_layer_idx) {
    return via_master.get_below_enclosure();
  }
  if (via_master.get_above_enclosure().get_layer_idx() == routing_layer_idx) {
    return via_master.get_above_enclosure();
  }
  RTLOG.error(Loc::current(), "The routing layer does not belong to the via master!");
  return PlanarRect();
}

bool PAAccessPointGrid::remove(int32_t net_idx, AccessPoint* point)
{
  if (_size == 0) {
    return false;
  }
  const size_t tile = tileOf(*point);
  const Entry entry{net_idx, point};
  if (!_tile_end.empty()) {
    for (size_t i = _tile_begin[tile]; i < _tile_end[tile]; ++i) {
      if (_entries[i] == entry) {
        _entries[i] = _entries[--_tile_end[tile]];
        --_size;
        return true;
      }
    }
  }
  if (auto spill = _overflow.find(tile); spill != _overflow.end()) {
    auto& entries = spill->second;
    auto found = std::find(entries.begin(), entries.end(), entry);
    if (found != entries.end()) {
      *found = entries.back();
      entries.pop_back();
      if (entries.empty()) {
        _overflow.erase(spill);
      }
      --_size;
      return true;
    }
  }
  return false;
}

void PAAccessPointGrid::insert(int32_t net_idx, AccessPoint* point)
{
  const size_t tile = tileOf(*point);
  if (!_tile_end.empty() && _tile_end[tile] < _tile_begin[tile + 1]) {
    _entries[_tile_end[tile]++] = {net_idx, point};
  } else {
    _overflow[tile].push_back({net_idx, point});
  }
  ++_size;
}

void PAAccessPointGrid::clear()
{
  std::vector<size_t>().swap(_tile_begin);
  std::vector<size_t>().swap(_tile_end);
  std::vector<Entry>().swap(_entries);
  decltype(_overflow)().swap(_overflow);
  _size = 0;
}

void PinAccessor::buildAccessPointGrid(PAModel& pa_model)
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  auto& database = RTDM.getDatabase();
  auto& gcell_axis = database.get_gcell_axis();
  const auto count_gcells = [](const auto& grids) {
    return std::accumulate(grids.begin(), grids.end(), 0, [](int32_t count, const ScaleGrid& grid) { return count + grid.get_step_num(); });
  };
  auto& nets = pa_model.get_pa_net_list();
  pa_model.get_access_point_grid().build(
      database.get_die().get_real_rect(), count_gcells(gcell_axis.get_x_grid_list()), count_gcells(gcell_axis.get_y_grid_list()),
      [&](auto count) {
#pragma omp parallel
        {
          std::vector<PlanarCoord> coords;
          std::vector<PlanarCoord> owner_grids;
#pragma omp for schedule(dynamic, 256)
          for (size_t net_idx = 0; net_idx < nets.size(); ++net_idx) {
            PANet& net = nets[net_idx];
            updateNetAccessPointGrid(net, coords);
            for (PAPin& pin : net.get_pa_pin_list()) {
              updatePinKeyGrid(pin, owner_grids);
              for (AccessPoint& point : pin.get_access_point_list()) {
                count(&point);
              }
            }
          }
        }
      },
      [&](auto scatter) {
#pragma omp parallel for schedule(dynamic, 256)
        for (size_t net_idx = 0; net_idx < nets.size(); ++net_idx) {
          PANet& net = nets[net_idx];
          for (PAPin& pin : net.get_pa_pin_list()) {
            for (AccessPoint& point : pin.get_access_point_list()) {
              scatter(net.get_net_idx(), &point);
            }
          }
        }
      });
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void PinAccessor::updateNetAccessPointGrid(PANet& net, std::vector<PlanarCoord>& coords)
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  coords.clear();
  for (PAPin& pin : net.get_pa_pin_list()) {
    for (AccessPoint& point : pin.get_access_point_list()) {
      coords.push_back(point.get_real_coord());
    }
  }
  BoundingBox& box = net.get_bounding_box();
  box.set_real_rect(RTUTIL.getBoundingBox(coords));
  box.set_grid_rect(RTUTIL.getOpenGCellGridRect(box.get_real_rect(), gcell_axis));
  for (PAPin& pin : net.get_pa_pin_list()) {
    for (AccessPoint& point : pin.get_access_point_list()) {
      point.set_grid_coord(RTUTIL.getGCellGridCoordByBBox(point.get_real_coord(), gcell_axis, box));
    }
  }
}

void PinAccessor::updatePinKeyGrid(PAPin& pin, std::vector<PlanarCoord>& owner_grids)
{
  ScaleAxis& axis = RTDM.getDatabase().get_gcell_axis();
  const auto to_grid = [&](const AccessPoint& point) {
    return PlanarCoord(RTUTIL.getGCellGridLB(point.get_real_x(), axis.get_x_grid_list()), RTUTIL.getGCellGridLB(point.get_real_y(), axis.get_y_grid_list()));
  };
  owner_grids.clear();
  const auto& points = pin.get_access_point_list();
  if (points.empty()) {
    RTLOG.error(Loc::current(), "The pin has no access point when assigning the owner box!");
  }
  const AccessPoint& selected = pin.get_access_point();
  if (selected.get_real_coord() != PlanarCoord(-1, -1)) {
    const PlanarCoord grid = to_grid(selected);
    if (std::ranges::find(points, grid, to_grid) == points.end()) {
      RTLOG.error(Loc::current(), "The selected access point is outside the candidate owner grids!");
    }
    pin.set_key_grid_coord(grid);
    return;
  }
  const double min_init_cost = getMinInitCost(pin);
  for (const AccessPoint& point : points) {
    if (point.get_init_cost() == min_init_cost) {
      owner_grids.push_back(to_grid(point));
    }
  }
  std::ranges::sort(owner_grids, CmpPlanarCoordByXASC());
  size_t max_count = 0;
  for (size_t begin = 0; begin < owner_grids.size();) {
    size_t end = begin + 1;
    while (end < owner_grids.size() && owner_grids[end] == owner_grids[begin]) {
      ++end;
    }
    if (end - begin > max_count) {
      max_count = end - begin;
      pin.set_key_grid_coord(owner_grids[begin]);
    }
    begin = end;
  }
}

void PinAccessor::expandDirtyBoxAccessPoints(PAModel& pa_model, const std::vector<PABoxId>& dirty_boxes)
{
  if (dirty_boxes.empty()) {
    return;
  }
  const std::set<PABoxId, CmpPABoxId> dirty_set(dirty_boxes.begin(), dirty_boxes.end());
  auto& boxes = pa_model.get_pa_box_map();
  auto& nets = pa_model.get_pa_net_list();
  auto& grid = pa_model.get_access_point_grid();
  std::vector<std::pair<int32_t, int32_t>> pins;
  for (const PABoxId& id : dirty_boxes) {
    const auto& rect = boxes[id.get_x()][id.get_y()].get_box_rect().get_real_rect();
    grid.forEachInRect(rect, [&](int32_t net_idx, AccessPoint* point) {
      const int32_t pin_idx = point->get_pin_idx();
      PAPin& pin = nets[net_idx].get_pa_pin_list()[pin_idx];
      if ((pin.get_is_core() || pin.get_is_macro()) && !pin.get_via_candidates_expanded() && dirty_set.contains(pin.get_owner_pa_box_id())) {
        pins.emplace_back(net_idx, pin_idx);
      }
    });
  }
  std::ranges::sort(pins);
  pins.erase(std::ranges::unique(pins).begin(), pins.end());
  if (pins.empty()) {
    return;
  }

  std::vector<std::vector<AccessPoint>> new_points(pins.size());
#pragma omp parallel for if (pins.size() >= 64) schedule(dynamic, 16)
  for (size_t i = 0; i < pins.size(); ++i) {
    const auto [net_idx, pin_idx] = pins[i];
    new_points[i] = buildPinAccessPoints(pa_model, net_idx, nets[net_idx].get_pa_pin_list()[pin_idx], true);
  }

  for (const auto& [net_idx, pin_idx] : pins) {
    for (AccessPoint& point : nets[net_idx].get_pa_pin_list()[pin_idx].get_access_point_list()) {
      if (!grid.remove(net_idx, &point)) {
        RTLOG.error(Loc::current(), "The PA candidate is missing from the spatial index!");
      }
    }
  }
  for (size_t i = 0; i < pins.size(); ++i) {
    const auto [net_idx, pin_idx] = pins[i];
    nets[net_idx].get_pa_pin_list()[pin_idx].get_access_point_list() = std::move(new_points[i]);
  }

  std::vector<PlanarCoord> coords;
  std::vector<PlanarCoord> owner_grids;
  int32_t previous_net = -1;
  for (const auto& [net_idx, pin_idx] : pins) {
    if (net_idx != previous_net) {
      updateNetAccessPointGrid(nets[net_idx], coords);
      previous_net = net_idx;
    }
    updatePinKeyGrid(nets[net_idx].get_pa_pin_list()[pin_idx], owner_grids);
  }
  for (const auto& [net_idx, pin_idx] : pins) {
    for (AccessPoint& point : nets[net_idx].get_pa_pin_list()[pin_idx].get_access_point_list()) {
      grid.insert(net_idx, &point);
    }
  }
}

void PinAccessor::setPAIterParam(PAModel& pa_model, int32_t iter, PAIterParam& pa_iter_param)
{
  pa_model.set_iter(iter);
  RTLOG.info(Loc::current(), "prefer_wire_unit: ", pa_iter_param.get_prefer_wire_unit());
  RTLOG.info(Loc::current(), "non_prefer_wire_unit: ", pa_iter_param.get_non_prefer_wire_unit());
  RTLOG.info(Loc::current(), "via_unit: ", pa_iter_param.get_via_unit());
  RTLOG.info(Loc::current(), "size: ", pa_iter_param.get_size());
  RTLOG.info(Loc::current(), "offset: ", pa_iter_param.get_offset());
  RTLOG.info(Loc::current(), "schedule_interval: ", pa_iter_param.get_schedule_interval());
  RTLOG.info(Loc::current(), "fixed_rect_unit: ", pa_iter_param.get_fixed_rect_unit());
  RTLOG.info(Loc::current(), "routed_rect_unit: ", pa_iter_param.get_routed_rect_unit());
  RTLOG.info(Loc::current(), "violation_unit: ", pa_iter_param.get_violation_unit());
  RTLOG.info(Loc::current(), "max_routed_times: ", pa_iter_param.get_max_routed_times());
  RTLOG.info(Loc::current(), "max_candidate_patch_num: ", pa_iter_param.get_max_candidate_patch_num());
  pa_model.set_pa_iter_param(pa_iter_param);
}

void PinAccessor::initPABoxMap(PAModel& pa_model)
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  PAIterParam& pa_iter_param = pa_model.get_pa_iter_param();

  int32_t size = pa_iter_param.get_size();
  int32_t offset = pa_iter_param.get_offset();
  while (offset >= size) {
    offset -= size;
  }
  std::vector<int32_t> x_scale_list;
  {
    int32_t x_gcell_num = 0;
    for (ScaleGrid& x_grid : gcell_axis.get_x_grid_list()) {
      x_gcell_num += x_grid.get_step_num();
    }
    x_scale_list.push_back(0);
    for (int32_t x_scale = offset; x_scale <= x_gcell_num; x_scale += size) {
      x_scale_list.push_back(x_scale);
    }
    x_scale_list.push_back(x_gcell_num);
    std::ranges::sort(x_scale_list);
    x_scale_list.erase(std::ranges::unique(x_scale_list).begin(), x_scale_list.end());
  }
  std::vector<int32_t> y_scale_list;
  {
    int32_t y_gcell_num = 0;
    for (ScaleGrid& y_grid : gcell_axis.get_y_grid_list()) {
      y_gcell_num += y_grid.get_step_num();
    }
    y_scale_list.push_back(0);
    for (int32_t y_scale = offset; y_scale <= y_gcell_num; y_scale += size) {
      y_scale_list.push_back(y_scale);
    }
    y_scale_list.push_back(y_gcell_num);
    std::ranges::sort(y_scale_list);
    y_scale_list.erase(std::ranges::unique(y_scale_list).begin(), y_scale_list.end());
  }
  GridMap<PABox>& pa_box_map = pa_model.get_pa_box_map();
  {
    int32_t x_box_num = static_cast<int32_t>(x_scale_list.size()) - 1;
    int32_t y_box_num = static_cast<int32_t>(y_scale_list.size()) - 1;
    pa_box_map.init(x_box_num, y_box_num);
  }
#pragma omp parallel for collapse(2) schedule(static)
  for (int32_t x = 0; x < pa_box_map.get_x_size(); x++) {
    for (int32_t y = 0; y < pa_box_map.get_y_size(); y++) {
      int32_t grid_ll_x = x_scale_list[x];
      int32_t grid_ll_y = y_scale_list[y];
      int32_t grid_ur_x = x_scale_list[x + 1] - 1;
      int32_t grid_ur_y = y_scale_list[y + 1] - 1;

      PlanarRect ll_gcell_rect = RTUTIL.getRealRectByGCell(PlanarCoord(grid_ll_x, grid_ll_y), gcell_axis);
      PlanarRect ur_gcell_rect = RTUTIL.getRealRectByGCell(PlanarCoord(grid_ur_x, grid_ur_y), gcell_axis);
      PlanarRect box_real_rect(ll_gcell_rect.get_ll(), ur_gcell_rect.get_ur());

      PABox& pa_box = pa_box_map[x][y];

      EXTPlanarRect pa_box_rect;
      pa_box_rect.set_real_rect(box_real_rect);
      pa_box_rect.set_grid_rect(RTUTIL.getOpenGCellGridRect(box_real_rect, gcell_axis));
      pa_box.set_box_rect(pa_box_rect);
      PABoxId pa_box_id;
      pa_box_id.set_x(x);
      pa_box_id.set_y(y);
      pa_box.set_pa_box_id(pa_box_id);
      pa_box.set_pa_iter_param(&pa_iter_param);
      pa_box.set_initial_routing(pa_model.get_initial_routing());
      pa_box.set_dirty(false);
    }
  }

  GridMap<PlanarRect>& gcell_map = RTDM.getDatabase().get_gcell_map();
  std::vector<int32_t> gcell_x_box_idx_list(gcell_map.get_x_size(), -1);
  std::vector<int32_t> gcell_y_box_idx_list(gcell_map.get_y_size(), -1);
  for (int32_t x = 0; x < pa_box_map.get_x_size(); x++) {
    for (int32_t grid_x = pa_box_map[x][0].get_box_rect().get_grid_ll_x(); grid_x <= pa_box_map[x][0].get_box_rect().get_grid_ur_x(); grid_x++) {
      gcell_x_box_idx_list[grid_x] = x;
    }
  }
  for (int32_t y = 0; y < pa_box_map.get_y_size(); y++) {
    for (int32_t grid_y = pa_box_map[0][y].get_box_rect().get_grid_ll_y(); grid_y <= pa_box_map[0][y].get_box_rect().get_grid_ur_y(); grid_y++) {
      gcell_y_box_idx_list[grid_y] = y;
    }
  }
  pa_model.set_gcell_x_box_idx_list(gcell_x_box_idx_list);
  pa_model.set_gcell_y_box_idx_list(gcell_y_box_idx_list);
}

void PinAccessor::buildPinOwner(PAModel& pa_model)
{
  // no AP selected before iter1.
  auto& pa_net_list = pa_model.get_pa_net_list();
#pragma omp parallel for schedule(dynamic, 256)
  for (PANet& pa_net : pa_net_list) {
    for (PAPin& pa_pin : pa_net.get_pa_pin_list()) {
      PABoxId owner_pa_box_id;
      if (pa_pin.get_access_point().get_real_coord() != PlanarCoord(-1, -1)) {
        owner_pa_box_id = getPABoxId(pa_model, pa_pin.get_access_point().get_real_coord());
      } else {
        PlanarCoord& key_grid_coord = pa_pin.get_key_grid_coord();
        owner_pa_box_id.set_x(pa_model.get_gcell_x_box_idx_list()[key_grid_coord.get_x()]);
        owner_pa_box_id.set_y(pa_model.get_gcell_y_box_idx_list()[key_grid_coord.get_y()]);
      }
      pa_pin.set_owner_pa_box_id(owner_pa_box_id);
    }
  }
}

PABoxId PinAccessor::getPABoxId(PAModel& pa_model, const PlanarCoord& coord)
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  int32_t grid_x = RTUTIL.getGCellGridLB(coord.get_x(), gcell_axis.get_x_grid_list());
  int32_t grid_y = RTUTIL.getGCellGridLB(coord.get_y(), gcell_axis.get_y_grid_list());
  return {pa_model.get_gcell_x_box_idx_list()[grid_x], pa_model.get_gcell_y_box_idx_list()[grid_y]};
}

std::optional<PlanarRect> PinAccessor::getPABoxIndexRect(PAModel& pa_model, const PlanarRect& real_rect)
{
  Die& die = RTDM.getDatabase().get_die();
  if (!RTUTIL.hasRegularRect(real_rect, die.get_real_rect())) {
    return std::nullopt;
  }
  PlanarRect clipped_rect = RTUTIL.getRegularRect(real_rect, die.get_real_rect());
  PlanarRect grid_rect = RTUTIL.getClosedGCellGridRect(clipped_rect, RTDM.getDatabase().get_gcell_axis());
  const auto& x_box_idx_list = pa_model.get_gcell_x_box_idx_list();
  const auto& y_box_idx_list = pa_model.get_gcell_y_box_idx_list();
  return PlanarRect(x_box_idx_list[grid_rect.get_ll_x()], y_box_idx_list[grid_rect.get_ll_y()], x_box_idx_list[grid_rect.get_ur_x()],
                    y_box_idx_list[grid_rect.get_ur_y()]);
}

void PinAccessor::buildBoxSchedule(PAModel& pa_model)
{
  GridMap<PABox>& pa_box_map = pa_model.get_pa_box_map();
  int32_t schedule_interval = pa_model.get_pa_iter_param().get_schedule_interval();

  std::vector<std::vector<PABoxId>> pa_box_id_list_list;
  for (int32_t start_x = 0; start_x < schedule_interval; start_x++) {
    for (int32_t start_y = 0; start_y < schedule_interval; start_y++) {
      std::vector<PABoxId> pa_box_id_list;
      for (int32_t x = start_x; x < pa_box_map.get_x_size(); x += schedule_interval) {
        for (int32_t y = start_y; y < pa_box_map.get_y_size(); y += schedule_interval) {
          pa_box_id_list.emplace_back(x, y);
        }
      }
      if (!pa_box_id_list.empty()) {
        pa_box_id_list_list.push_back(pa_box_id_list);
      }
    }
  }
  pa_model.set_pa_box_id_list_list(pa_box_id_list_list);
}

void PinAccessor::splitPAResult(PAModel& pa_model)
{
  auto& boxes = pa_model.get_pa_box_map();
  auto& nets = pa_model.get_pa_net_list();
  auto& results = pa_model.get_net_pin_access_results();
  auto& patches = pa_model.get_net_pin_access_patches();
  const int32_t x_size = boxes.get_x_size();
  const int32_t y_size = boxes.get_y_size();
  const bool check_missing = pa_model.get_iter() > 1;
  if (boxes.empty()) {
    pa_model.get_environment_grid().clear();
    return;
  }

  struct PinRef
  {
    int32_t net_idx;
    int32_t pin_idx;
  };
  const int32_t slice_count = nets.size() < 256 ? 1 : std::max(1, omp_get_max_threads());
  std::vector<size_t> cursors(size_t(slice_count) * x_size);
  std::vector<size_t> column_begin(x_size + 1);
  const auto visit_pins = [&](int32_t slice, auto visit) {
    const size_t net_end = nets.size() * (slice + 1) / slice_count;
    for (size_t net_idx = nets.size() * slice / slice_count; net_idx < net_end; ++net_idx) {
      auto& pins = nets[net_idx].get_pa_pin_list();
      for (size_t pin_idx = 0; pin_idx < pins.size(); ++pin_idx) {
        auto& pin = pins[pin_idx];
        if (check_missing || !results[net_idx][pin_idx].empty() || pin.has_empty_access_result() || pin.has_access_patch_entry()) {
          visit(pin.get_owner_pa_box_id().get_x(), PinRef{static_cast<int32_t>(net_idx), static_cast<int32_t>(pin_idx)});
        }
      }
    }
  };

#pragma omp parallel for if (slice_count > 1) schedule(static)
  for (int32_t slice = 0; slice < slice_count; ++slice) {
    visit_pins(slice, [&](int32_t x, PinRef) { ++cursors[size_t(slice) * x_size + x]; });
  }
  for (int32_t x = 0; x < x_size; ++x) {
    size_t count = column_begin[x];
    for (int32_t slice = 0; slice < slice_count; ++slice) {
      auto& cursor = cursors[size_t(slice) * x_size + x];
      count += std::exchange(cursor, count);
    }
    column_begin[x + 1] = count;
  }
  if (column_begin.back() == 0) {
    pa_model.get_environment_grid().init(x_size, y_size);
    return;
  }
  {
    std::vector<PinRef> column_pins(column_begin.back());
#pragma omp parallel for if (slice_count > 1) schedule(static)
    for (int32_t slice = 0; slice < slice_count; ++slice) {
      visit_pins(slice, [&](int32_t x, PinRef pin) { column_pins[cursors[size_t(slice) * x_size + x]++] = pin; });
    }
#pragma omp parallel if (slice_count > 1)
    {
      std::vector<NetShape> shapes;
#pragma omp for schedule(dynamic, 4)
      for (int32_t x = 0; x < x_size; ++x) {
        for (size_t i = column_begin[x]; i < column_begin[x + 1]; ++i) {
          auto [net_idx, pin_idx] = column_pins[i];
          auto& pin = nets[net_idx].get_pa_pin_list()[pin_idx];
          auto& box = boxes[x][pin.get_owner_pa_box_id().get_y()];
          auto& segments = results[net_idx][pin_idx];
          const bool has_result = !segments.empty() || pin.has_empty_access_result();
          const bool has_patch = pin.has_access_patch_entry();
          if (check_missing && (!has_result || !has_patch)) {
            box.set_missing_owner_entries();
          }
          if (check_missing && pin.needs_boundary_recovery()) {
            box.set_has_boundary_recovery();
          }
          if (has_result) {
            box.get_own_results().appendSorted(net_idx, pin_idx, std::move(segments));
            segments.clear();
            pin.set_has_empty_access_result(false);
          }
          if (has_patch) {
            auto& pin_patches = patches[net_idx][pin_idx];
            box.get_own_patches().appendSorted(net_idx, pin_idx, std::move(pin_patches));
            pin_patches.clear();
            pin.set_has_access_patch_entry(false);
          }
        }
        for (int32_t y = 0; y < y_size; ++y) {
          auto& box = boxes[x][y];
          box.get_environment_index_rect() = projectPAEnvironment(pa_model, box, shapes);
        }
      }
    }
  }
  pa_model.get_environment_grid().build(boxes);
}

std::optional<PlanarRect> PinAccessor::projectPAEnvironment(PAModel& pa_model, PABox& owner_box, std::vector<NetShape>& shapes)
{
  auto& projection = owner_box.get_environment_projection();
  if (projection) {
    projection->routes.clear();
    projection->route_ranges.clear();
    projection->patches.clear();
  }
  const auto prepare_projection = [&]() -> PAEnvironmentProjection& {
    if (!projection) {
      projection = std::make_unique<PAEnvironmentProjection>();
    }
    return *projection;
  };
  const int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
  std::optional<PlanarRect> bounds;
  const auto project = [&](const PlanarRect& rect) {
    if (bounds) {
      bounds->set_ll(std::min(bounds->get_ll_x(), rect.get_ll_x()), std::min(bounds->get_ll_y(), rect.get_ll_y()));
      bounds->set_ur(std::max(bounds->get_ur_x(), rect.get_ur_x()), std::max(bounds->get_ur_y(), rect.get_ur_y()));
    } else {
      bounds = rect;
    }
    return getPABoxIndexRect(pa_model, RTUTIL.getEnlargedRect(rect, detection_distance));
  };
  for (auto& [net_idx, pin_idx, segments] : owner_box.get_own_results()) {
    for (auto& segment : segments) {
      RTDM.getNetDetailedShapeList(net_idx, segment, shapes);
      const size_t first_range = projection ? projection->route_ranges.size() : 0;
      for (const NetShape& shape : shapes) {
        if (auto range = project(shape.get_rect())) {
          prepare_projection().route_ranges.push_back(*range);
        }
      }
      if (projection && first_range != projection->route_ranges.size()) {
        projection->routes.push_back({net_idx, pin_idx, &segment, first_range, projection->route_ranges.size()});
      }
    }
  }
  for (auto& [net_idx, pin_idx, patches] : owner_box.get_own_patches()) {
    for (auto& patch : patches) {
      if (auto range = project(patch.get_real_rect())) {
        prepare_projection().patches.push_back({net_idx, pin_idx, &patch, *range});
      }
    }
  }
  if (projection && projection->routes.empty() && projection->patches.empty()) {
    projection.reset();
  }
  return bounds ? getPABoxIndexRect(pa_model, RTUTIL.getEnlargedRect(*bounds, detection_distance)) : std::nullopt;
}

void PAEnvironmentGrid::build(GridMap<PABox>& boxes)
{
  const int32_t x_size = boxes.get_x_size();
  const int32_t y_size = boxes.get_y_size();
  init(x_size, y_size);
  if (boxes.empty()) {
    return;
  }

  const int32_t slice_count = std::min(x_size, omp_get_max_threads());
  std::vector<size_t> cursors(size_t(slice_count) * x_size);
  std::vector<std::vector<std::pair<PlanarRect, PABox*>>> large_by_slice(slice_count);
  const auto visit_boxes = [&](int32_t slice, auto visit_normal, auto visit_large) {
    const int32_t end = int64_t(x_size) * (slice + 1) / slice_count;
    for (int32_t x = int64_t(x_size) * slice / slice_count; x < end; ++x) {
      for (int32_t y = 0; y < y_size; ++y) {
        PABox& box = boxes[x][y];
        if (const auto& rect = box.get_environment_index_rect()) {
          if (isLarge(*rect)) {
            visit_large(*rect, &box);
          } else {
            for (int32_t gx = rect->get_ll_x(); gx <= rect->get_ur_x(); ++gx) {
              visit_normal(gx, &box);
            }
          }
        }
      }
    }
  };
#pragma omp parallel for schedule(static)
  for (int32_t slice = 0; slice < slice_count; ++slice) {
    visit_boxes(
        slice, [&](int32_t gx, PABox*) { ++cursors[size_t(slice) * x_size + gx]; },
        [&](const PlanarRect& rect, PABox* box) { large_by_slice[slice].emplace_back(rect, box); });
  }

  std::vector<size_t> column_begin(x_size + 1);
  for (int32_t gx = 0; gx < x_size; ++gx) {
    size_t count = column_begin[gx];
    for (int32_t slice = 0; slice < slice_count; ++slice) {
      auto& cursor = cursors[size_t(slice) * x_size + gx];
      count += std::exchange(cursor, count);
    }
    column_begin[gx + 1] = count;
  }
  for (const auto& large : large_by_slice) {
    _large_entries.insert(_large_entries.end(), large.begin(), large.end());
  }
  if (column_begin.back() == 0) {
    return;
  }

  std::vector<PABox*> column_boxes(column_begin.back());
#pragma omp parallel for schedule(static)
  for (int32_t slice = 0; slice < slice_count; ++slice) {
    visit_boxes(slice, [&](int32_t gx, PABox* box) { column_boxes[cursors[size_t(slice) * x_size + gx]++] = box; }, [](const PlanarRect&, PABox*) {});
  }
#pragma omp parallel
  {
    std::vector<size_t> row_counts(y_size);
#pragma omp for schedule(dynamic, 4)
    for (int32_t gx = 0; gx < x_size; ++gx) {
      std::fill(row_counts.begin(), row_counts.end(), 0);
      const auto visit_rows = [&](auto visit) {
        for (size_t i = column_begin[gx]; i < column_begin[gx + 1]; ++i) {
          PABox* box = column_boxes[i];
          const auto& rect = *box->get_environment_index_rect();
          for (int32_t gy = rect.get_ll_y(); gy <= rect.get_ur_y(); ++gy) {
            visit(gy, box);
          }
        }
      };
      visit_rows([&](int32_t gy, PABox*) { ++row_counts[gy]; });
      for (int32_t gy = 0; gy < y_size; ++gy) {
        _grid[gx][gy].reserve(row_counts[gy]);
      }
      visit_rows([&](int32_t gy, PABox* box) { _grid[gx][gy].push_back(box); });
    }
  }
}

void PAEnvironmentGrid::update(PABox* box, const std::optional<PlanarRect>& old_rect, const std::optional<PlanarRect>& new_rect)
{
  if (old_rect == new_rect) {
    return;
  }
  const auto visit_cells = [&](const PlanarRect& rect, auto visit) {
    for (int32_t x = rect.get_ll_x(); x <= rect.get_ur_x(); ++x) {
      for (int32_t y = rect.get_ll_y(); y <= rect.get_ur_y(); ++y) {
        visit(_grid[x][y]);
      }
    }
  };
  if (old_rect) {
    if (isLarge(*old_rect)) {
      std::erase_if(_large_entries, [&](const auto& entry) { return entry.second == box; });
    } else {
      visit_cells(*old_rect, [&](auto& cell) {
        auto found = std::find(cell.begin(), cell.end(), box);
        if (found != cell.end()) {
          *found = cell.back();
          cell.pop_back();
        }
      });
    }
  }
  if (new_rect) {
    if (isLarge(*new_rect)) {
      _large_entries.emplace_back(*new_rect, box);
    } else {
      visit_cells(*new_rect, [&](auto& cell) { cell.push_back(box); });
    }
  }
}

void PAEnvironmentGrid::clear()
{
  const int32_t x_size = _grid.get_x_size();
  const int32_t y_size = _grid.get_y_size();
#pragma omp parallel for if (x_size >= omp_get_max_threads() && y_size > 0) schedule(static)
  for (int32_t x = 0; x < x_size; ++x) {
    for (int32_t y = 0; y < y_size; ++y) {
      std::vector<PABox*>().swap(_grid[x][y]);
    }
  }
  _grid.free();
  decltype(_large_entries)().swap(_large_entries);
}

void PinAccessor::updatePAEnvironmentIndex(PAModel& pa_model, const std::vector<PABoxId>& pa_box_id_list)
{
  auto& pa_box_map = pa_model.get_pa_box_map();
  std::vector<std::optional<PlanarRect>> bounds_list(pa_box_id_list.size());
#pragma omp parallel
  {
    std::vector<NetShape> shapes;
#pragma omp for schedule(dynamic, 16)
    for (size_t i = 0; i < pa_box_id_list.size(); ++i) {
      const PABoxId& id = pa_box_id_list[i];
      PABox& box = pa_box_map[id.get_x()][id.get_y()];
      if (box.get_dirty()) {
        bounds_list[i] = projectPAEnvironment(pa_model, box, shapes);
      }
    }
  }
  auto& grid = pa_model.get_environment_grid();
  for (size_t i = 0; i < pa_box_id_list.size(); ++i) {
    const PABoxId& id = pa_box_id_list[i];
    PABox& box = pa_box_map[id.get_x()][id.get_y()];
    auto& previous = box.get_environment_index_rect();
    if (!box.get_dirty() || previous == bounds_list[i]) {
      continue;
    }
    grid.update(&box, previous, bounds_list[i]);
    previous = bounds_list[i];
  }
}

void PinAccessor::buildPAEnvironment(PAModel& pa_model, const std::vector<PABoxId>& destination_box_ids, const std::vector<PABoxId>& excluded_owner_box_ids)
{
  if (destination_box_ids.empty()) {
    return;
  }
  auto& pa_box_map = pa_model.get_pa_box_map();
  for (const PABoxId& id : excluded_owner_box_ids) {
    pa_box_map[id.get_x()][id.get_y()].set_stage_active(true);
  }
  const auto& grid = pa_model.get_environment_grid();
#pragma omp parallel for schedule(dynamic, 16)
  for (size_t i = 0; i < destination_box_ids.size(); ++i) {
    const PABoxId& id = destination_box_ids[i];
    PABox& box = pa_box_map[id.get_x()][id.get_y()];
    box.get_net_pin_env_result_map().clear();
    box.get_net_pin_env_patch_map().clear();
    const PlanarCoord box_index(id.get_x(), id.get_y());
    const auto reaches_box = [&](const PlanarRect& range) { return RTUTIL.isInside(range, box_index); };
    grid.forEachAt(box_index, [&](PABox* owner_box) {
      const auto& projection = owner_box->get_environment_projection();
      if (owner_box->get_stage_active() || !projection) {
        return;
      }
      for (const auto& route : projection->routes) {
        const auto first = projection->route_ranges.begin() + route.first_range;
        const auto last = projection->route_ranges.begin() + route.end_range;
        if (std::any_of(first, last, reaches_box)) {
          box.get_net_pin_env_result_map()[route.net_idx][route.pin_idx].insert(route.segment);
        }
      }
      for (const auto& patch : projection->patches) {
        if (reaches_box(patch.range)) {
          box.get_net_pin_env_patch_map()[patch.net_idx][patch.pin_idx].insert(patch.patch);
        }
      }
    });
  }
  for (const PABoxId& id : excluded_owner_box_ids) {
    pa_box_map[id.get_x()][id.get_y()].set_stage_active(false);
  }
}

void PinAccessor::freePABoxMap(PAModel& pa_model)
{
  pa_model.get_environment_grid().clear();
  auto& boxes = pa_model.get_pa_box_map();
#pragma omp parallel for collapse(2) schedule(static)
  for (int32_t x = 0; x < boxes.get_x_size(); ++x) {
    for (int32_t y = 0; y < boxes.get_y_size(); ++y) {
      boxes[x][y] = PABox();
    }
  }
  boxes.free();
  std::vector<std::vector<PABoxId>>().swap(pa_model.get_pa_box_id_list_list());
}

namespace {

std::vector<bool> getPAWindowCutMask(const auto& layers, PALayerWindow window)
{
  std::vector<bool> used(layers.size());
  for (size_t cut = 0; cut < layers.size(); ++cut) {
    used[cut]
        = std::ranges::any_of(layers[cut].via_routing_pairs, [&](const auto& pair) { return window.contains(pair.first) && window.contains(pair.second); });
  }
  return used;
}

std::vector<bool> getPANeededCutMask(const auto& layers, PALayerWindow stack_range, const std::vector<bool>& used_cuts, const std::vector<bool>& used_routing)
{
  std::vector<bool> needed = used_cuts;
  for (size_t cut = 0; cut < layers.size(); ++cut) {
    const auto& layer = layers[cut];
    if (cut > 0 && layer.has_diff_spacing_below) {
      needed[cut - 1] = needed[cut - 1] || used_cuts[cut];
      needed[cut] = needed[cut] || used_cuts[cut - 1];
    }
    if ((layer.has_enclosure_edge || (layer.has_enclosure_parallel && layer.has_fixed_pin))
        && std::ranges::any_of(layer.adjacent_routing_layers, [&](int32_t routing) { return used_routing[routing]; })) {
      needed[cut] = true;
    }
    if (layer.has_cut_eol_context && layer.has_fixed_pin && !layer.adjacent_routing_layers.empty() && used_routing[layer.adjacent_routing_layers.back()]) {
      needed[cut] = true;
    }
  }
  if (stack_range.max >= stack_range.min) {
    for (int32_t cut = stack_range.min; cut <= stack_range.max; ++cut) {
      if (used_cuts[cut] || layers[cut].has_fixed_pin) {
        std::fill(needed.begin() + stack_range.min, needed.begin() + stack_range.max + 1, true);
        break;
      }
    }
  }
  return needed;
}

}  // namespace

void PinAccessor::initCutLayerInteractions()
{
  auto& database = RTDM.getDatabase();
  const auto& cut_layers = database.get_cut_layer_list();
  const auto& routing_layers = database.get_routing_layer_list();
  _cut_layer_interactions.assign(cut_layers.size(), {});

  std::vector<std::tuple<int32_t, bool, int32_t>> stack;
  for (const RoutingLayer& routing : routing_layers) {
    stack.emplace_back(routing.get_layer_order(), true, routing.get_layer_idx());
  }
  for (const CutLayer& cut : cut_layers) {
    stack.emplace_back(cut.get_layer_order(), false, cut.get_layer_idx());
  }
  std::ranges::sort(stack);
  _routing_adjacent_cuts.assign(routing_layers.size(), {});
  for (size_t i = 1; i < stack.size(); ++i) {
    const auto [lower_order, lower_is_routing, lower] = stack[i - 1];
    const auto [upper_order, upper_is_routing, upper] = stack[i];
    if (lower_is_routing != upper_is_routing) {
      const int32_t cut = lower_is_routing ? upper : lower;
      const int32_t routing = lower_is_routing ? lower : upper;
      _cut_layer_interactions[cut].adjacent_routing_layers.push_back(routing);
      _routing_adjacent_cuts[routing].push_back(cut);
    }
  }
  for (const auto& masters : database.get_layer_via_master_list()) {
    for (const ViaMaster& via : masters) {
      _cut_layer_interactions[via.get_cut_layer_idx()].via_routing_pairs.emplace_back(via.get_below_enclosure().get_layer_idx(),
                                                                                      via.get_above_enclosure().get_layer_idx());
    }
  }

  const bool has_cut_eol
      = std::ranges::any_of(cut_layers, [](const CutLayer& cut) { return cut.get_curr_eol_spacing() > 0 || cut.get_curr_eol_prl_spacing() > 0; });
  for (size_t cut = 0; cut < cut_layers.size(); ++cut) {
    const CutLayer& layer = cut_layers[cut];
    auto& interaction = _cut_layer_interactions[cut];
    auto& pairs = interaction.via_routing_pairs;
    std::ranges::sort(pairs);
    pairs.erase(std::ranges::unique(pairs).begin(), pairs.end());
    auto& adjacent = interaction.adjacent_routing_layers;
    std::ranges::sort(adjacent);
    interaction.has_fixed_pin = database.get_cut_layer_has_fixed_pin()[cut];
    interaction.has_enclosure_edge = adjacent.size() >= 2 && layer.get_has_enclosure_edge();
    interaction.has_enclosure_parallel = adjacent.size() >= 2 && layer.get_has_enclosure_parallel();
    if (cut > 0) {
      const CutLayer& below = cut_layers[cut - 1];
      interaction.has_diff_spacing_below
          = layer.get_below_spacing() > 0 || layer.get_below_prl_spacing() > 0 || below.get_above_spacing() > 0 || below.get_above_prl_spacing() > 0;
    }
    if (has_cut_eol && !adjacent.empty()) {
      interaction.has_cut_eol_context = layer.get_curr_eol_spacing() > 0 || layer.get_curr_eol_prl_spacing() > 0
                                        || std::ranges::any_of(_routing_adjacent_cuts[adjacent.back()], [&](int32_t other) {
                                             const auto& other_adjacent = _cut_layer_interactions[other].adjacent_routing_layers;
                                             return static_cast<size_t>(other) > cut && std::ranges::max(other_adjacent) == adjacent.back();
                                           });
    }
  }

  _max_via_stack_cut_range = {};
  if (const auto& range = database.get_max_via_stack_routing_range()) {
    const auto& bottom = _routing_adjacent_cuts[range->first];
    const auto& top = _routing_adjacent_cuts[range->second];
    if (!bottom.empty() && !top.empty()) {
      _max_via_stack_cut_range = {std::ranges::max(bottom), std::ranges::min(top)};
    }
  }
}

void PinAccessor::initActiveLayers(PABox& pa_box)
{
  int32_t min_layer = std::numeric_limits<int32_t>::max();
  int32_t max_layer = -1;
  const auto add_layer = [&](int32_t layer) {
    min_layer = std::min(min_layer, layer);
    max_layer = std::max(max_layer, layer);
  };
  for (PATask& task : pa_box.get_pa_task_list()) {
    for (const PAGroup& group : task.get_pa_group_list()) {
      for (const LayerCoord& coord : group.get_coord_list()) {
        add_layer(coord.get_layer_idx());
      }
    }
  }
  for (PATaskResult& result : pa_box.get_curr_result().get_task_result_list()) {
    for (const auto& segment : result.get_segment_list()) {
      add_layer(segment.get_first().get_layer_idx());
      add_layer(segment.get_second().get_layer_idx());
    }
    for (const EXTLayerRect& patch : result.get_patch_list()) {
      add_layer(patch.get_layer_idx());
    }
  }
  for (Violation& violation : pa_box.get_curr_result().get_route_violation_list()) {
    add_layer(violation.get_violation_shape().get_layer_idx());
  }
  const auto& config = RTDM.getConfig();
  const int32_t layer_count = static_cast<int32_t>(_routing_layer_costs.size());
  if (min_layer > max_layer || layer_count <= 0) {
    pa_box.get_active_layers() = {};
  } else {
    const int32_t lower = pa_box.get_initial_routing() ? std::max(config.bottom_routing_layer_idx, min_layer - 1) : config.bottom_routing_layer_idx;
    const int32_t upper = pa_box.get_initial_routing() ? std::min(config.top_routing_layer_idx, max_layer + 1) : config.top_routing_layer_idx;
    pa_box.get_active_layers() = {std::max(0, std::min(min_layer, lower)), std::min(layer_count - 1, std::max(max_layer, upper))};
  }
}

void PinAccessor::markSegmentLayers(const Segment<LayerCoord>& segment, std::vector<bool>& cut_mask, std::vector<bool>& routing_mask,
                                    std::vector<NetShape>& shapes)
{
  const int32_t first = segment.get_first().get_layer_idx();
  const int32_t second = segment.get_second().get_layer_idx();
  if (first == second) {
    routing_mask[first] = true;
    return;
  }
  RTDM.getNetDetailedShapeList(-1, segment, shapes);
  for (const NetShape& shape : shapes) {
    (shape.get_is_routing() ? routing_mask : cut_mask)[shape.get_layer_idx()] = true;
  }
}

void PinAccessor::buildFixedRect(PABox& pa_box, PAWorkerScratch& scratch)
{
  const PALayerWindow window = pa_box.get_active_layers();
  auto used_cuts = getPAWindowCutMask(_cut_layer_interactions, window);
  auto& drc_routing = scratch.drc_routing_mask;
  drc_routing.assign(_routing_layer_costs.size(), false);
  std::fill(drc_routing.begin() + window.min, drc_routing.begin() + window.max + 1, true);
  for (const auto& [net, pins] : pa_box.get_net_pin_env_result_map()) {
    for (const auto& [pin, segments] : pins) {
      for (const auto* segment : segments) {
        markSegmentLayers(*segment, used_cuts, drc_routing, scratch.detailed_shapes);
      }
    }
  }
  for (const auto& [net, pins] : pa_box.get_net_pin_env_patch_map()) {
    for (const auto& [pin, patches] : pins) {
      for (const auto* patch : patches) {
        drc_routing[patch->get_layer_idx()] = true;
      }
    }
  }
  const auto needed_cuts = getPANeededCutMask(_cut_layer_interactions, _max_via_stack_cut_range, used_cuts, drc_routing);
  const auto& rect = pa_box.get_box_rect().get_real_rect();
  auto& shapes = scratch.fixed_shapes;
  const auto query = [&](bool is_routing, int32_t layer_idx) {
    RTDM.forEachFixedRect(is_routing, LayerRect(rect, layer_idx), [&](int32_t net_idx, EXTLayerRect* fixed_rect) {
      if (fixed_rect == nullptr || fixed_rect->get_layer_idx() != layer_idx || fixed_rect->get_real_rect().isIncorrect()) {
        RTLOG.error(Loc::current(), "Invalid fixed PA geometry on layer ", layer_idx);
      }
      shapes.push_back({net_idx, fixed_rect, is_routing});
    });
  };
  for (int32_t layer = window.min; layer <= window.max; ++layer) {
    query(true, layer);
  }
  for (size_t cut = 0; cut < needed_cuts.size(); ++cut) {
    if (needed_cuts[cut]) {
      query(false, cut);
      for (int32_t routing : _cut_layer_interactions[cut].adjacent_routing_layers) {
        drc_routing[routing] = true;
      }
    }
  }
  pa_box.get_fixed_geometry().build(std::move(shapes));
}

void PAFixedGeometry::build(std::vector<PAFixedShape> shapes)
{
  if (_built) {
    RTLOG.error(Loc::current(), "The fixed PA geometry has already been built!");
  }
  std::ranges::sort(shapes, [](const PAFixedShape& lhs, const PAFixedShape& rhs) {
    const auto key = [](const PAFixedShape& shape) { return std::tuple{shape.is_routing, shape.rect->get_layer_idx(), shape.net_idx}; };
    if (key(lhs) != key(rhs)) {
      return key(lhs) < key(rhs);
    }
    return std::less<EXTLayerRect*>{}(lhs.rect, rhs.rect);
  });
  shapes.erase(std::unique(shapes.begin(), shapes.end()), shapes.end());
  _shape_list = std::move(shapes);
  for (size_t idx = 0; idx < _shape_list.size(); ++idx) {
    const int32_t net_idx = _shape_list[idx].net_idx;
    if (net_idx != -1) {
      _net_idx_list.push_back(net_idx);
      if (net_idx >= 0) {
        _net_shape_idx_map[net_idx].push_back(idx);
      }
    }
  }
  std::ranges::sort(_net_idx_list);
  _net_idx_list.erase(std::unique(_net_idx_list.begin(), _net_idx_list.end()), _net_idx_list.end());
  _built = true;
}

void PAFixedGeometry::ensureIndex(bool include_cut)
{
  const bool build_routing = !_routing_index_built;
  const bool build_cut = include_cut && !_cut_index_built;
  if (!build_routing && !build_cut) {
    return;
  }
  std::map<int32_t, std::vector<RectRTree::value_type>> routing_layer_values;
  std::map<int32_t, std::vector<RectRTree::value_type>> cut_layer_values;
  for (size_t i = 0; i < _shape_list.size(); ++i) {
    const PAFixedShape& shape = _shape_list[i];
    if (shape.is_routing ? build_routing : build_cut) {
      auto& target_map = shape.is_routing ? routing_layer_values : cut_layer_values;
      target_map[shape.rect->get_layer_idx()].emplace_back(Utility::convertToBGRectInt(shape.rect->get_real_rect()), i);
    }
  }
  const auto pack = [](const auto& layers) {
    std::map<int32_t, RectRTree> trees;
    for (const auto& [layer, values] : layers) {
      trees.emplace(layer, RectRTree(values.begin(), values.end()));
    }
    return trees;
  };
  if (build_routing) {
    _routing_rect_rtree_map = pack(routing_layer_values);
    _routing_index_built = true;
  }
  if (build_cut) {
    _cut_rect_rtree_map = pack(cut_layer_values);
    _cut_index_built = true;
  }
}

void PAFixedGeometry::appendLayerHits(bool is_routing, int32_t layer_idx, const PlanarRect& region, std::vector<size_t>& hits) const
{
  assert(is_routing ? _routing_index_built : _cut_index_built);
  const auto& trees = is_routing ? _routing_rect_rtree_map : _cut_rect_rtree_map;
  if (auto it = trees.find(layer_idx); it != trees.end()) {
    const RectRTree& tree = it->second;
    const BGRectInt query_rect = Utility::convertToBGRectInt(region);
    for (auto iter = tree.qbegin(bgi::intersects(query_rect)); iter != tree.qend(); ++iter) {
      hits.push_back(iter->second);
    }
  }
}

std::vector<size_t> PAFixedGeometry::query(const std::vector<LayerRect>& region_list, bool include_cut,
                                           const std::vector<std::vector<int32_t>>* routing_adjacent_cuts) const
{
  if (!_built) {
    RTLOG.error(Loc::current(), "The fixed PA geometry has not been built!");
  }
  assert(!include_cut || routing_adjacent_cuts != nullptr);
  std::vector<size_t> shape_idx_list;
  if (region_list.empty()) {
    for (size_t i = 0; i < _shape_list.size(); ++i) {
      if (include_cut || _shape_list[i].is_routing) {
        shape_idx_list.push_back(i);
      }
    }
    return shape_idx_list;
  }
  if (!_routing_index_built || (include_cut && !_cut_index_built)) {
    RTLOG.error(Loc::current(), "The fixed PA geometry index has not been prepared!");
  }
  for (const LayerRect& region : region_list) {
    if (region.isIncorrect()) {
      RTLOG.error(Loc::current(), "Invalid fixed PA geometry query region!");
    }
    const int32_t layer_idx = region.get_layer_idx();
    appendLayerHits(true, layer_idx, region, shape_idx_list);
    if (include_cut && 0 <= layer_idx && static_cast<size_t>(layer_idx) < routing_adjacent_cuts->size()) {
      for (int32_t cut : (*routing_adjacent_cuts)[layer_idx]) {
        appendLayerHits(false, cut, region, shape_idx_list);
      }
    }
  }
  // A region union must not duplicate shapes or expose R-tree traversal order to DRC.
  std::ranges::sort(shape_idx_list);
  shape_idx_list.erase(std::unique(shape_idx_list.begin(), shape_idx_list.end()), shape_idx_list.end());
  return shape_idx_list;
}

void PinAccessor::buildAccessPoint(PAModel& pa_model, PABox& pa_box)
{
  PlanarRect query_rect = RTUTIL.getEnlargedRect(pa_box.get_box_rect().get_real_rect(), RTDM.getDatabase().get_detection_distance());
  pa_model.get_access_point_grid().forEachInRect(query_rect,
                                                 [&](int32_t net_idx, AccessPoint* point) { pa_box.get_net_access_point_map()[net_idx].insert(point); });
}

void PinAccessor::initPATaskList(PAModel& pa_model, PABox& pa_box)
{
  std::vector<PANet>& pa_net_list = pa_model.get_pa_net_list();
  std::vector<PATask>& pa_task_list = pa_box.get_pa_task_list();
  std::vector<int32_t>& task_order_list = pa_box.get_task_order_list();
  std::vector<PATaskResult>& task_result_list = pa_box.get_curr_result().get_task_result_list();
  if (!pa_task_list.empty() || !task_order_list.empty() || !task_result_list.empty()) {
    RTLOG.error(Loc::current(), "The PA task table must be empty before initialization!");
  }

  EXTPlanarRect& box_rect = pa_box.get_box_rect();
  PlanarRect& box_real_rect = box_rect.get_real_rect();
  std::map<int32_t, std::map<int32_t, std::set<AccessPoint*>>> net_pin_access_point_map;
  {
    for (auto& [net_idx, access_point_set] : pa_box.get_net_access_point_map()) {
      for (AccessPoint* access_point : access_point_set) {
        if (!RTUTIL.isInside(box_real_rect, access_point->get_real_coord())) {
          continue;
        }
        PABoxId& owner_box_id = pa_net_list[net_idx].get_pa_pin_list()[access_point->get_pin_idx()].get_owner_pa_box_id();
        if (owner_box_id != pa_box.get_pa_box_id()) {
          continue;
        }
        net_pin_access_point_map[net_idx][access_point->get_pin_idx()].insert(access_point);
      }
    }
  }
  size_t task_num = 0;
  for (const auto& [net_idx, pin_access_point_map] : net_pin_access_point_map) {
    task_num += pin_access_point_map.size();
  }
  pa_task_list.reserve(task_num);
  task_order_list.reserve(task_num);
  // Canonical task order is net/pin order; only task_order_list is reordered by the scheduler.
  for (auto& [net_idx, pin_access_point_map] : net_pin_access_point_map) {
    PANet& pa_net = pa_net_list[net_idx];
    for (auto& [pin_idx, access_point_set] : pin_access_point_map) {
      PAPin* pa_pin = &pa_net.get_pa_pin_list()[pin_idx];
      std::vector<PAGroup> pa_group_list(2);
      {
        pa_group_list.front().set_is_target(false);
        for (AccessPoint* access_point : access_point_set) {
          pa_group_list.front().get_coord_list().push_back(access_point->getRealLayerCoord());
        }
        pa_group_list.back().set_is_target(true);
        buildPinTargetCoordList(*pa_pin, box_real_rect, pa_group_list.back().get_coord_list());
      }
      if (pa_group_list.front().get_coord_list().empty() || pa_group_list.back().get_coord_list().empty()) {
        continue;
      }
      int32_t task_idx = static_cast<int32_t>(pa_task_list.size());
      PATask* pa_task = &pa_task_list.emplace_back();
      pa_task->set_net_idx(net_idx);
      pa_task->set_task_idx(task_idx);
      pa_task->set_pa_pin(pa_pin);
      if (pa_pin->get_access_point().get_real_coord() != PlanarCoord(-1, -1)) {
        pa_task->set_selected_access_point(&pa_pin->get_access_point());
      }
      pa_task->set_connect_type(pa_net.get_connect_type());
      std::map<LayerCoord, AccessPoint*, CmpLayerCoordByXASC> source_by_coord;
      for (AccessPoint* ap : access_point_set) {
        auto [iter, inserted] = source_by_coord.try_emplace(ap->getRealLayerCoord(), ap);
        if (!inserted && CmpAccessPoint()(ap, iter->second)) {
          iter->second = ap;
        }
      }
      auto& source_aps = pa_task->get_source_access_points();
      source_aps.reserve(access_point_set.size());
      for (const LayerCoord& coord : pa_group_list.front().get_coord_list()) {
        source_aps.push_back(source_by_coord.at(coord));
      }
      pa_task->set_pa_group_list(std::move(pa_group_list));
      {
        std::vector<PlanarCoord> coord_list;
        for (const PAGroup& pa_group : pa_task->get_pa_group_list()) {
          for (const LayerCoord& coord : pa_group.get_coord_list()) {
            coord_list.push_back(coord);
          }
        }
        pa_task->set_bounding_box(RTUTIL.getBoundingBox(coord_list));
      }
      pa_task->set_routed_times(0);
      task_order_list.push_back(task_idx);
    }
  }
  std::ranges::sort(task_order_list, [&pa_task_list](int32_t a, int32_t b) { return CmpPATask()(&pa_task_list[a], &pa_task_list[b]); });
}

void PinAccessor::initPATaskResult(PABox& pa_box)
{
  auto& tasks = pa_box.get_pa_task_list();
  auto& task_results = pa_box.get_curr_result().get_task_result_list();
  if (!task_results.empty()) {
    RTLOG.error(Loc::current(), "The PA task results must be empty before import!");
  }
  task_results.resize(tasks.size());
  for (auto& task : tasks) {
    task_results[task.get_task_idx()].set_access_point(task.get_pa_pin()->get_access_point());
  }

  auto& results = pa_box.get_own_results();
  auto& patches = pa_box.get_own_patches();
  results.extractTasks(tasks, task_results, [](PATaskResult& result) -> auto& { return result.get_segment_list(); });
  patches.extractTasks(tasks, task_results, [](PATaskResult& result) -> auto& { return result.get_patch_list(); });
  for (auto& [net_idx, pin_idx, segments] : results) {
    for (auto& segment : segments) {
      pa_box.get_net_pin_env_result_map()[net_idx][pin_idx].insert(&segment);
    }
  }
  for (auto& [net_idx, pin_idx, pin_patches] : patches) {
    for (auto& patch : pin_patches) {
      pa_box.get_net_pin_env_patch_map()[net_idx][pin_idx].insert(&patch);
    }
  }
}

void PinAccessor::buildRouteViolation(PAModel& pa_model, const std::vector<PABoxId>& pa_box_id_list)
{
  if (pa_model.get_route_violation_list().empty()) {
    return;
  }
  GridMap<PABox>& pa_box_map = pa_model.get_pa_box_map();
  std::set<PABoxId, CmpPABoxId> active_box_id_set(pa_box_id_list.begin(), pa_box_id_list.end());

  std::vector<Violation>& route_violation_list = pa_model.get_route_violation_list();
  std::vector<Violation> remaining_violation_list;
  remaining_violation_list.reserve(route_violation_list.size());
  for (Violation& violation : route_violation_list) {
    PABoxId owner_box_id = getPABoxId(pa_model, violation.get_violation_shape().get_real_rect().getMidPoint());
    if (!RTUTIL.exist(active_box_id_set, owner_box_id)) {
      remaining_violation_list.push_back(std::move(violation));
      continue;
    }
    pa_box_map[owner_box_id.get_x()][owner_box_id.get_y()].get_curr_result().get_route_violation_list().push_back(std::move(violation));
  }
  route_violation_list = std::move(remaining_violation_list);
}

void PinAccessor::updateRouteViolation(PAModel& pa_model, const std::vector<PABoxId>& pa_box_id_list)
{
  GridMap<PABox>& pa_box_map = pa_model.get_pa_box_map();
  std::set<Violation, CmpViolation> route_violation_set(pa_model.get_route_violation_list().begin(), pa_model.get_route_violation_list().end());
  for (const PABoxId& pa_box_id : pa_box_id_list) {
    std::vector<Violation>& violation_list = pa_box_map[pa_box_id.get_x()][pa_box_id.get_y()].get_route_violation_list();
    route_violation_set.insert(violation_list.begin(), violation_list.end());
    std::vector<Violation>().swap(violation_list);
  }
  pa_model.get_route_violation_list().assign(route_violation_set.begin(), route_violation_set.end());
}

bool PinAccessor::needRouting(PABox& pa_box)
{
  if (pa_box.get_pa_task_list().empty()) {
    return false;
  }
  return pa_box.get_initial_routing() || pa_box.has_boundary_recovery() || !pa_box.get_curr_result().get_route_violation_list().empty();
}

void PinAccessor::buildBoxTrackAxis(PABox& pa_box)
{
  int32_t manufacture_grid = RTDM.getDatabase().get_manufacture_grid();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();

  std::vector<int32_t> x_scale_list;
  std::vector<int32_t> y_scale_list;

  PlanarRect& box_real_rect = pa_box.get_box_rect().get_real_rect();
  int32_t ll_x = box_real_rect.get_ll_x();
  int32_t ll_y = box_real_rect.get_ll_y();
  int32_t ur_x = box_real_rect.get_ur_x();
  int32_t ur_y = box_real_rect.get_ur_y();
  // 避免 off_grid
  while (ll_x % manufacture_grid != 0) {
    ll_x++;
  }
  while (ll_y % manufacture_grid != 0) {
    ll_y++;
  }
  while (ur_x % manufacture_grid != 0) {
    ur_x--;
  }
  while (ur_y % manufacture_grid != 0) {
    ur_y--;
  }
  auto& layer_axis_list = pa_box.get_layer_axis_list();
  layer_axis_list.assign(routing_layer_list.size(), {});
  const PALayerWindow window = pa_box.get_active_layers();
  for (int32_t layer_idx = window.min; layer_idx <= window.max; ++layer_idx) {
    auto& [layer_x_list, layer_y_list] = layer_axis_list[layer_idx];
    for (int32_t x_scale : RTDM.getLandingTracks(layer_idx, true, ll_x, ur_x, window.min, window.max)) {
      x_scale_list.push_back(x_scale);
      layer_x_list.push_back(x_scale);
    }
    for (int32_t y_scale : RTDM.getLandingTracks(layer_idx, false, ll_y, ur_y, window.min, window.max)) {
      y_scale_list.push_back(y_scale);
      layer_y_list.push_back(y_scale);
    }
  }
  for (int32_t task_idx : pa_box.get_task_order_list()) {
    PATask* pa_task = &pa_box.get_pa_task_list()[task_idx];
    for (const PAGroup& pa_group : pa_task->get_pa_group_list()) {
      for (const LayerCoord& coord : pa_group.get_coord_list()) {
        int32_t layer_idx = coord.get_layer_idx();
        layer_axis_list[layer_idx].first.push_back(coord.get_x());
        layer_axis_list[layer_idx].second.push_back(coord.get_y());
        x_scale_list.push_back(coord.get_x());
        y_scale_list.push_back(coord.get_y());
      }
    }
  }
  for (auto& [layer_x_list, layer_y_list] : layer_axis_list) {
    std::ranges::sort(layer_x_list);
    layer_x_list.erase(std::ranges::unique(layer_x_list).begin(), layer_x_list.end());
    std::ranges::sort(layer_y_list);
    layer_y_list.erase(std::ranges::unique(layer_y_list).begin(), layer_y_list.end());
  }

  ScaleAxis& box_track_axis = pa_box.get_box_track_axis();
  std::ranges::sort(x_scale_list);
  x_scale_list.erase(std::ranges::unique(x_scale_list).begin(), x_scale_list.end());
  box_track_axis.set_x_grid_list(RTUTIL.makeScaleGridList(x_scale_list));
  std::ranges::sort(y_scale_list);
  y_scale_list.erase(std::ranges::unique(y_scale_list).begin(), y_scale_list.end());
  box_track_axis.set_y_grid_list(RTUTIL.makeScaleGridList(y_scale_list));
}

void PinAccessor::buildLayerNodeMap(PABox& pa_box, PAWorkerScratch& scratch)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();

  PlanarCoord& real_ll = pa_box.get_box_rect().get_real_ll();
  PlanarCoord& real_ur = pa_box.get_box_rect().get_real_ur();
  ScaleAxis& box_track_axis = pa_box.get_box_track_axis();
  std::vector<int32_t> x_list = RTUTIL.getScaleList(real_ll.get_x(), real_ur.get_x(), box_track_axis.get_x_grid_list());
  std::vector<int32_t> y_list = RTUTIL.getScaleList(real_ll.get_y(), real_ur.get_y(), box_track_axis.get_y_grid_list());

  const PALayerWindow window = pa_box.get_active_layers();
  const size_t layer_count = window.max - window.min + 1;
  if (layer_count != 0 && x_list.size() > std::numeric_limits<size_t>::max() / layer_count / sizeof(PANode*)) {
    throw std::length_error("PA row buffer exceeds addressable storage");
  }
  const size_t row_count = layer_count * x_list.size();
  if (row_count != 0 && y_list.size() > std::numeric_limits<size_t>::max() / row_count / sizeof(PANode)) {
    throw std::length_error("PA node slab exceeds addressable storage");
  }
  const size_t node_count = row_count * y_list.size();
  PANodeStorage& storage = scratch.nodes;
  const bool reuse_nodes = node_count <= storage.node_capacity;
  storage.allocate(node_count, row_count);

  auto& layer_node_map = pa_box.get_layer_node_map();
  layer_node_map.clear();
  layer_node_map.resize(routing_layer_list.size());
  if (node_count == 0) {
    pa_box.detachNodeStorage();
    scratch.node_net_overflow_pool.reset(0);
    return;
  }
  const size_t nodes_per_layer = x_list.size() * y_list.size();
  pa_box.attachNodeStorage(storage.nodes.get(), static_cast<ptrdiff_t>(y_list.size()), static_cast<ptrdiff_t>(nodes_per_layer), node_count,
                           scratch.node_net_overflow_pool);
  for (int32_t layer_idx = window.min; layer_idx <= window.max; ++layer_idx) {
    const size_t offset = layer_idx - window.min;
    auto& pa_node_map = layer_node_map[layer_idx];
    pa_node_map.attachExternal(x_list.size(), y_list.size(), storage.nodes.get() + offset * nodes_per_layer, storage.rows.get() + offset * x_list.size());
    for (size_t x = 0; x < x_list.size(); x++) {
      for (size_t y = 0; y < y_list.size(); y++) {
        auto& node = pa_node_map[x][y];
        if (reuse_nodes) {
          node.reset(x_list[x], y_list[y], layer_idx);
        } else {
          node.set_x(x_list[x]);
          node.set_y(y_list[y]);
          node.set_layer_idx(layer_idx);
        }
      }
    }
  }
}

void PinAccessor::buildPANodeNeighbor(PABox& pa_box)
{
  const int32_t bottom_routing_layer_idx = RTDM.getConfig().bottom_routing_layer_idx;
  const int32_t top_routing_layer_idx = RTDM.getConfig().top_routing_layer_idx;
  constexpr uint8_t east = PANode::getOrientationBit(Orientation::kEast);
  constexpr uint8_t west = PANode::getOrientationBit(Orientation::kWest);
  constexpr uint8_t south = PANode::getOrientationBit(Orientation::kSouth);
  constexpr uint8_t north = PANode::getOrientationBit(Orientation::kNorth);
  constexpr uint8_t above = PANode::getOrientationBit(Orientation::kAbove);
  constexpr uint8_t below = PANode::getOrientationBit(Orientation::kBelow);

  auto& layer_node_map = pa_box.get_layer_node_map();
  const auto& layer_axis_list = pa_box.get_layer_axis_list();
  const auto has_val = [](const std::vector<int32_t>& vec, int32_t v) { return std::binary_search(vec.begin(), vec.end(), v); };
  for (int32_t layer_idx = 0; layer_idx < static_cast<int32_t>(layer_node_map.size()); layer_idx++) {
    auto& node_map = layer_node_map[layer_idx];
    const int32_t nx = node_map.get_x_size();
    const int32_t ny = node_map.get_y_size();
    if (nx == 0 || ny == 0) {
      continue;
    }
    const bool has_below = pa_box.hasRoutingNodes(layer_idx - 1);
    const bool has_above = pa_box.hasRoutingNodes(layer_idx + 1);
    const uint8_t z_mask = (has_below ? below : 0) | (has_above ? above : 0);
    if (layer_idx < bottom_routing_layer_idx || top_routing_layer_idx < layer_idx) {
      for (int32_t x = 0; x < nx; ++x) {
        for (int32_t y = 0; y < ny; ++y) {
          node_map[x][y].set_neighbor_mask(z_mask);
        }
      }
      continue;
    }

    const auto& [curr_x_axis, curr_y_axis] = layer_axis_list[layer_idx];
    std::vector<uint8_t> x_masks(nx);
    std::vector<uint8_t> y_masks(ny);
    for (int32_t x = 0; x < nx; ++x) {
      const int32_t real_x = node_map[x][0].get_x();
      const bool vertical_at_x = (has_below && has_val(layer_axis_list[layer_idx - 1].first, real_x))
                                 || (has_above && has_val(layer_axis_list[layer_idx + 1].first, real_x)) || has_val(curr_x_axis, real_x);
      x_masks[x] = (x > 0 ? west : 0) | (x + 1 < nx ? east : 0) | (vertical_at_x ? south | north : 0);
    }
    for (int32_t y = 0; y < ny; ++y) {
      const int32_t real_y = node_map[0][y].get_y();
      const bool horizontal_at_y = (has_below && has_val(layer_axis_list[layer_idx - 1].second, real_y))
                                   || (has_above && has_val(layer_axis_list[layer_idx + 1].second, real_y)) || has_val(curr_y_axis, real_y);
      y_masks[y] = (y > 0 ? south : 0) | (y + 1 < ny ? north : 0) | (horizontal_at_y ? west | east : 0);
    }
    for (int32_t x = 0; x < nx; ++x) {
      auto row = node_map[x];
      const uint8_t x_mask = x_masks[x];
      for (int32_t y = 0; y < ny; ++y) {
        row[y].set_neighbor_mask((x_mask & y_masks[y]) | z_mask);
      }
    }
  }
}

void PinAccessor::buildBoxEnvironment(PABox& pa_box)
{
  for (const PAFixedShape& shape : pa_box.get_fixed_geometry().get_shape_list()) {
    updateRectToEnvironment(pa_box, ChangeType::kAdd, shape.net_idx, *shape.rect, shape.is_routing, /*is_fixed=*/true);
  }
  for (auto& [net_idx, pin_access_result_map] : pa_box.get_net_pin_env_result_map()) {
    for (auto& [pin_idx, segment_set] : pin_access_result_map) {
      for (Segment<LayerCoord>* segment : segment_set) {
        updateRectToEnvironment(pa_box, ChangeType::kAdd, net_idx, *segment, /*is_fixed=*/true);
      }
    }
  }
  for (PATask& pa_task : pa_box.get_pa_task_list()) {
    for (Segment<LayerCoord>& segment : pa_box.get_curr_result().get_task_result_list()[pa_task.get_task_idx()].get_segment_list()) {
      updateRectToEnvironment(pa_box, ChangeType::kAdd, pa_task.get_net_idx(), segment, /*is_fixed=*/false);
    }
  }
  for (auto& [net_idx, pin_access_patch_map] : pa_box.get_net_pin_env_patch_map()) {
    for (auto& [pin_idx, patch_set] : pin_access_patch_map) {
      for (EXTLayerRect* patch : patch_set) {
        updateRectToEnvironment(pa_box, ChangeType::kAdd, net_idx, *patch, /*is_routing=*/true, /*is_fixed=*/true);
      }
    }
  }
  for (PATask& pa_task : pa_box.get_pa_task_list()) {
    for (EXTLayerRect& patch : pa_box.get_curr_result().get_task_result_list()[pa_task.get_task_idx()].get_patch_list()) {
      updateRectToEnvironment(pa_box, ChangeType::kAdd, pa_task.get_net_idx(), patch, /*is_routing=*/true, /*is_fixed=*/false);
    }
  }
  for (Violation& violation : pa_box.get_curr_result().get_route_violation_list()) {
    addRouteViolationToGraph(pa_box, violation);
  }
  const PALayerWindow window = pa_box.get_active_layers();
  for (int32_t layer = window.min; layer <= window.max; ++layer) {
    pa_box.get_layer_shadow_map()[layer].buildFixedRectRTree();
  }
}

void PinAccessor::exemptPinShape(PAModel& pa_model, PABox& pa_box)
{
  int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  std::vector<PANet>& pa_net_list = pa_model.get_pa_net_list();
  ScaleAxis& box_track_axis = pa_box.get_box_track_axis();
  std::vector<GridMap<PANode>>& layer_node_map = pa_box.get_layer_node_map();
  const auto& routing_fixed_rect_rtree_map = RTDM.getDatabase().get_type_layer_fixed_rect_rtree_map()[true];
  struct BoxLayerObstacle
  {
    int32_t net_idx;
    int32_t lx;
    int32_t ly;
    int32_t ux;
    int32_t uy;
  };
  std::vector<std::optional<std::vector<BoxLayerObstacle>>> layer_obstacles(layer_node_map.size());
  std::vector<uint8_t> blocked_grid;
  const auto get_layer_obstacles = [&](int32_t layer_idx) -> const std::vector<BoxLayerObstacle>& {
    auto& cached = layer_obstacles[layer_idx];
    if (cached.has_value()) {
      return *cached;
    }
    auto& obstacles = cached.emplace();
    auto rtree_iter = routing_fixed_rect_rtree_map.find(layer_idx);
    if (rtree_iter == routing_fixed_rect_rtree_map.end()) {
      return obstacles;
    }
    auto& node_map = layer_node_map[layer_idx];
    const int32_t nx = node_map.get_x_size();
    const int32_t ny = node_map.get_y_size();
    if (nx == 0 || ny == 0) {
      return obstacles;
    }
    std::vector<int32_t> x_coords(nx);
    for (int32_t x = 0; x < nx; ++x) {
      x_coords[x] = node_map[x][0].get_x();
    }
    std::vector<int32_t> y_coords(ny);
    for (int32_t y = 0; y < ny; ++y) {
      y_coords[y] = node_map[0][y].get_y();
    }
    const PlanarRect box_window(PlanarCoord(x_coords.front(), y_coords.front()), PlanarCoord(x_coords.back(), y_coords.back()));
    const auto query = bgi::intersects(RTUTIL.convertToBGRectInt(box_window));
    for (auto it = rtree_iter->second.qbegin(query); it != rtree_iter->second.qend(); ++it) {
      const auto& rect = it->first;
      const auto lx_it = std::lower_bound(x_coords.begin(), x_coords.end(), rect.min_corner().x());
      const auto ux_it = std::upper_bound(lx_it, x_coords.end(), rect.max_corner().x());
      if (lx_it == ux_it) {
        continue;
      }
      const auto ly_it = std::lower_bound(y_coords.begin(), y_coords.end(), rect.min_corner().y());
      const auto uy_it = std::upper_bound(ly_it, y_coords.end(), rect.max_corner().y());
      if (ly_it == uy_it) {
        continue;
      }
      obstacles.push_back({it->second.first, static_cast<int32_t>(lx_it - x_coords.begin()), static_cast<int32_t>(ly_it - y_coords.begin()),
                           static_cast<int32_t>(ux_it - x_coords.begin()) - 1, static_cast<int32_t>(uy_it - y_coords.begin()) - 1});
    }
    return obstacles;
  };

  for (auto& [pa_net_idx, access_point_set] : pa_box.get_net_access_point_map()) {
    std::vector<PAPin>& pa_pin_list = pa_net_list[pa_net_idx].get_pa_pin_list();
    for (AccessPoint* access_point : access_point_set) {
      if (!pa_box.hasRoutingNodes(access_point->get_layer_idx())) {
        continue;
      }
      PAPin& pa_pin = pa_pin_list[access_point->get_pin_idx()];
      if (pa_pin.get_is_core()) {
        if (!RTUTIL.existTrackGrid(access_point->get_real_coord(), box_track_axis)) {
          continue;
        }
        PlanarCoord grid_coord = RTUTIL.getTrackGrid(access_point->get_real_coord(), box_track_axis);
        PANode& pa_node = layer_node_map[access_point->get_layer_idx()][grid_coord.get_x()][grid_coord.get_y()];
        for (Orientation orient : {Orientation::kAbove, Orientation::kBelow}) {
          if (pa_node.hasFixedRectOrient(orient)) {
            pa_box.delFixedRectNet(pa_node, orient, -1);
            PANode* neighbor_node = pa_box.getNeighborNode(pa_node, orient);
            if (neighbor_node == nullptr) {
              continue;
            }
            Orientation oppo_orientation = RTUTIL.getOppositeOrientation(orient);
            pa_box.delFixedRectNet(*neighbor_node, oppo_orientation, -1);
          }
        }
      } else {
        const int32_t layer_idx = access_point->get_layer_idx();
        if (!access_point->get_candidate_via_list().empty() && RTUTIL.existTrackGrid(access_point->get_real_coord(), box_track_axis)) {
          PlanarCoord grid_coord = RTUTIL.getTrackGrid(access_point->get_real_coord(), box_track_axis);
          PANode& pa_node = layer_node_map[layer_idx][grid_coord.get_x()][grid_coord.get_y()];
          for (const ViaMasterIdx& via_idx : access_point->get_candidate_via_list()) {
            const Orientation orient = via_idx.get_below_layer_idx() == layer_idx ? Orientation::kAbove : Orientation::kBelow;
            if (pa_node.hasFixedRectOrient(orient)) {
              pa_box.delFixedRectNet(pa_node, orient, -1);
              if (PANode* neighbor_node = pa_box.getNeighborNode(pa_node, orient)) {
                pa_box.delFixedRectNet(*neighbor_node, RTUTIL.getOppositeOrientation(orient), -1);
              }
            }
          }
        }
        std::vector<Orientation> exempt_orientation_list = getExemptOrientationList(pa_pin, routing_layer_list[layer_idx].isPreferH());
        PlanarRect real_rect = RTUTIL.getEnlargedRect(access_point->get_real_coord(), detection_distance);
        if (!RTUTIL.existTrackGrid(real_rect, box_track_axis)) {
          continue;
        }
        PlanarRect grid_rect = RTUTIL.getTrackGrid(real_rect, box_track_axis);
        auto& node_map = layer_node_map[layer_idx];
        const int32_t gx0 = grid_rect.get_ll_x();
        const int32_t gy0 = grid_rect.get_ll_y();
        const int32_t gx1 = grid_rect.get_ur_x();
        const int32_t gy1 = grid_rect.get_ur_y();
        const int32_t span_x = gx1 - gx0 + 1;
        const int32_t span_y = gy1 - gy0 + 1;
        blocked_grid.assign(static_cast<size_t>(span_x) * span_y, 0);
        for (const BoxLayerObstacle& obs : get_layer_obstacles(layer_idx)) {
          if (obs.net_idx == pa_net_idx || obs.ux < gx0 || obs.lx > gx1 || obs.uy < gy0 || obs.ly > gy1) {
            continue;
          }
          const int32_t rx0 = std::max(obs.lx, gx0) - gx0;
          const int32_t rx1 = std::min(obs.ux, gx1) - gx0;
          const int32_t ry0 = std::max(obs.ly, gy0) - gy0;
          const int32_t ry1 = std::min(obs.uy, gy1) - gy0;
          const size_t y_len = static_cast<size_t>(ry1 - ry0 + 1);
          for (int32_t rx = rx0; rx <= rx1; ++rx) {
            std::fill_n(blocked_grid.data() + static_cast<size_t>(rx) * span_y + ry0, y_len, uint8_t{1});
          }
        }
        for (int32_t x = gx0; x <= gx1; x++) {
          const uint8_t* col = blocked_grid.data() + static_cast<size_t>(x - gx0) * span_y;
          for (int32_t y = gy0; y <= gy1; y++) {
            if (col[y - gy0]) {
              continue;
            }
            PANode& pa_node = node_map[x][y];
            for (Orientation orientation : exempt_orientation_list) {
              pa_box.delFixedRectNet(pa_node, orientation, -1);
              if (PANode* neighbor_node = pa_box.getNeighborNode(pa_node, orientation)) {
                pa_box.delFixedRectNet(*neighbor_node, RTUTIL.getOppositeOrientation(orientation), -1);
              }
            }
          }
        }
      }
    }
  }
}

std::vector<Orientation> PinAccessor::getExemptOrientationList(PAPin& pa_pin, bool prefer_horizontal)
{
  if (pa_pin.get_is_macro()) {
    switch (pa_pin.get_macro_pin_edge()) {
      case MacroPinEdge::kNorth:
        return {Orientation::kNorth};
      case MacroPinEdge::kSouth:
        return {Orientation::kSouth};
      case MacroPinEdge::kEast:
        return {Orientation::kEast};
      case MacroPinEdge::kWest:
        return {Orientation::kWest};
      default:
        break;
    }
  }
  if (prefer_horizontal) {
    return {Orientation::kEast, Orientation::kWest};
  }
  return {Orientation::kSouth, Orientation::kNorth};
}

std::vector<int32_t> PinAccessor::initTaskSchedule(PABox& pa_box)
{
  bool initial_routing = pa_box.get_initial_routing();

  std::vector<int32_t> routing_task_list;
  if (initial_routing) {
    routing_task_list = pa_box.get_task_order_list();
  } else {
    updateTaskSchedule(pa_box, routing_task_list, 0);
    if (pa_box.has_boundary_recovery()) {
      std::vector<bool> scheduled(pa_box.get_pa_task_list().size(), false);
      for (int32_t task_idx : routing_task_list) {
        scheduled[task_idx] = true;
      }
      for (int32_t task_idx : pa_box.get_task_order_list()) {
        if (!scheduled[task_idx] && pa_box.get_pa_task_list()[task_idx].get_pa_pin()->needs_boundary_recovery()) {
          routing_task_list.push_back(task_idx);
        }
      }
    }
  }
  return routing_task_list;
}

void PinAccessor::removeTaskResult(PABox& pa_box, PATask* pa_task)
{
  int32_t curr_net_idx = pa_task->get_net_idx();
  int32_t curr_task_idx = pa_task->get_task_idx();
  std::vector<Segment<LayerCoord>>& routing_segment_list = pa_box.get_curr_result().get_task_result_list()[curr_task_idx].get_segment_list();
  std::vector<EXTLayerRect>& routing_patch_list = pa_box.get_curr_result().get_task_result_list()[curr_task_idx].get_patch_list();

  for (Segment<LayerCoord>& routing_segment : routing_segment_list) {
    updateRectToEnvironment(pa_box, ChangeType::kDel, curr_net_idx, routing_segment, /*is_fixed=*/false);
  }
  for (EXTLayerRect& routing_patch : routing_patch_list) {
    updateRectToEnvironment(pa_box, ChangeType::kDel, curr_net_idx, routing_patch, /*is_routing=*/true, /*is_fixed=*/false);
  }
}

bool PinAccessor::tryDirectVerticalRoute(PABox& pa_box, PATask* pa_task, PAWorkerScratch& scratch)
{
  const auto& groups = pa_task->get_pa_group_list();
  if (groups.size() != 2 || groups.front().get_is_target() || !groups.back().get_is_target() || groups.front().get_coord_list().empty()
      || groups.back().get_coord_list().empty()) {
    return false;
  }
  const auto& source_coords = groups.front().get_coord_list();
  const auto& source_aps = pa_task->get_source_access_points();
  const auto& target_coords = groups.back().get_coord_list();
  if (source_coords.size() != source_aps.size() || !std::ranges::is_sorted(target_coords, CmpLayerCoordByXASC())) {
    return false;
  }

  const int32_t layer_count = static_cast<int32_t>(RTDM.getDatabase().get_routing_layer_list().size());
  std::vector<bool> source_layers(layer_count), target_layers(layer_count);
  double min_init_cost = DBL_MAX;
  for (size_t i = 0; i < source_coords.size(); ++i) {
    const int32_t layer = source_coords[i].get_layer_idx();
    if (!pa_box.hasRoutingNodes(layer) || source_aps[i] == nullptr) {
      return false;
    }
    source_layers[layer] = true;
    min_init_cost = std::min(min_init_cost, source_aps[i]->get_init_cost());
  }
  for (const LayerCoord& target : target_coords) {
    const int32_t layer = target.get_layer_idx();
    if (!pa_box.hasRoutingNodes(layer)) {
      return false;
    }
    target_layers[layer] = true;
  }
  int32_t min_layer_diff = layer_count;
  int32_t last_source = -1;
  int32_t last_target = -1;
  for (int32_t layer = 0; layer < layer_count; ++layer) {
    if (source_layers[layer]) {
      last_source = layer;
    }
    if (target_layers[layer]) {
      last_target = layer;
    }
    if (last_source >= 0 && last_target >= 0) {
      min_layer_diff = std::min(min_layer_diff, std::abs(last_source - last_target));
    }
  }

  auto& route_state = pa_box.get_route_state();
  route_state.set_curr_route_task(pa_task);
  auto& axis = pa_box.get_box_track_axis();
  auto& layer_node_map = pa_box.get_layer_node_map();
  auto& layer_via_masters = RTDM.getDatabase().get_layer_via_master_list();
  std::vector<Segment<LayerCoord>> next_segments;
  for (size_t i = 0; i < source_coords.size(); ++i) {
    AccessPoint* ap = source_aps[i];
    const LayerCoord& source = source_coords[i];
    if (ap->get_init_cost() != min_init_cost || !RTUTIL.existTrackGrid(source, axis)) {
      continue;
    }
    const int32_t source_layer = source.get_layer_idx();
    const PlanarCoord& planar = source.get_planar_coord();
    const PlanarCoord grid = RTUTIL.getTrackGrid(source, axis);
    for (int32_t offset : {min_layer_diff, -min_layer_diff}) {
      const int32_t target_layer = source_layer + offset;
      if (!pa_box.hasRoutingNodes(target_layer) || !std::ranges::binary_search(target_coords, LayerCoord(planar, target_layer), CmpLayerCoordByXASC())) {
        if (offset == 0) {
          break;
        }
        continue;
      }
      const Orientation orient = offset >= 0 ? Orientation::kAbove : Orientation::kBelow;
      const Orientation opposite = RTUTIL.getOppositeOrientation(orient);
      PANode* curr = &layer_node_map[source_layer][grid.get_x()][grid.get_y()];
      next_segments.clear();
      for (int32_t step = 0; step < min_layer_diff; ++step) {
        PANode* next = pa_box.getNeighborNode(*curr, orient);
        if (next == nullptr || getNodeCost(pa_box, curr, orient) != 0.0 || getNodeCost(pa_box, next, opposite) != 0.0) {
          break;
        }
        const int32_t below = std::min(curr->get_layer_idx(), next->get_layer_idx());
        ViaMasterIdx via;
        if (step == 0 && !ap->get_candidate_via_list().empty()) {
          via = getSelectedViaMasterIdx(pa_box, *ap, LayerCoord(planar, below), scratch.via_cost);
        } else if (below >= 0 && below < static_cast<int32_t>(layer_via_masters.size())) {
          for (const ViaMaster& master : layer_via_masters[below]) {
            if (master.fitsInDie(planar)) {
              via = master.get_via_master_idx();
              break;
            }
          }
        }
        if (!via.isValid()) {
          break;
        }
        auto& segment = next_segments.emplace_back(LayerCoord(planar, below), LayerCoord(planar, below + 1), via);
        updateSegmentViaMaster(segment);
        curr = next;
      }
      if (curr->get_layer_idx() == target_layer && next_segments.size() == static_cast<size_t>(min_layer_diff)) {
        if (offset < 0) {
          std::ranges::reverse(next_segments);
        }
        pa_task->set_selected_access_point(ap);
        updateTaskResult(pa_box, scratch, std::move(next_segments));
        route_state.resetTask();
        return true;
      }
    }
  }
  route_state.resetTask();
  return false;
}

void PinAccessor::initSingleRouteTask(PABox& pa_box, PATask* pa_task)
{
  const std::vector<PAGroup>& pa_group_list = pa_task->get_pa_group_list();
  if (pa_group_list.size() != 2 || pa_group_list.front().get_is_target() || !pa_group_list.back().get_is_target()
      || pa_group_list.front().get_coord_list().empty() || pa_group_list.back().get_coord_list().empty()) {
    RTLOG.error(Loc::current(), "The PA task must contain one nonempty source group and one nonempty target group!");
  }
  ScaleAxis& box_track_axis = pa_box.get_box_track_axis();
  std::vector<GridMap<PANode>>& layer_node_map = pa_box.get_layer_node_map();
  // single task
  PARouteState& route_state = pa_box.get_route_state();
  route_state.set_curr_route_task(pa_task);
  pa_task->set_selected_access_point(nullptr);
  route_state.get_source_node_access_point_map().clear();
  const auto& source_aps = pa_task->get_source_access_points();
  for (const PAGroup& pa_group : pa_group_list) {
    auto& node_list = pa_group.get_is_target() ? route_state.get_target_node_list() : route_state.get_source_node_list();
    node_list.clear();
    node_list.reserve(pa_group.get_coord_list().size());
    const auto& coords = pa_group.get_coord_list();
    for (size_t i = 0; i < coords.size(); ++i) {
      const LayerCoord& coord = coords[i];
      const int32_t layer_idx = coord.get_layer_idx();
      if (!pa_box.hasRoutingNodes(layer_idx)) {
        RTLOG.error(Loc::current(), "No routing nodes on PA task layer ", layer_idx);
      }
      if (!RTUTIL.existTrackGrid(coord, box_track_axis)) {
        RTLOG.error(Loc::current(), "The coord can not find grid!");
      }
      PlanarCoord grid_coord = RTUTIL.getTrackGrid(coord, box_track_axis);
      PANode& pa_node = layer_node_map[layer_idx][grid_coord.get_x()][grid_coord.get_y()];
      node_list.push_back(&pa_node);
      if (pa_group.get_is_target()) {
        pa_node.set_is_target(true);
      } else {
        route_state.get_source_node_access_point_map().emplace(&pa_node, source_aps[i]);
      }
    }
  }
  route_state.get_routing_segment_list().clear();
}

bool PinAccessor::routeSinglePath(PABox& pa_box, PAWorkerScratch& scratch)
{
  auto& route_state = pa_box.get_route_state();
  const auto& source_access_point_map = route_state.get_source_node_access_point_map();
  for (PANode* source_node : route_state.get_source_node_list()) {
    auto access_point_iter = source_access_point_map.find(source_node);
    source_node->set_known_cost(access_point_iter == source_access_point_map.end() ? 0 : access_point_iter->second->get_init_cost());
    source_node->set_estimated_cost(getEstimateCostToEnd(pa_box, source_node));
    pushToOpenList(pa_box, source_node);
  }
  while (PANode* node = route_state.get_open_queue().pop()) {
    node->set_state(PANodeState::kClose);
    route_state.set_path_head_node(node);
    if (node->get_is_target()) {
      return true;
    }
    expandSearching(pa_box, scratch);
  }
  route_state.set_path_head_node(nullptr);
  return false;
}

void PinAccessor::expandSearching(PABox& pa_box, PAWorkerScratch& scratch)
{
  OpenQueue<PANode>& open_queue = pa_box.get_route_state().get_open_queue();
  PANode* path_head_node = pa_box.get_route_state().get_path_head_node();
  AccessPoint* source_access_point = nullptr;
  auto source_iter = pa_box.get_route_state().get_source_node_access_point_map().find(path_head_node);
  if (source_iter != pa_box.get_route_state().get_source_node_access_point_map().end()) {
    source_access_point = source_iter->second;
  }

  for (Orientation orientation : PANode::kOrientationList) {
    PANode* neighbor_node = pa_box.getNeighborNode(*path_head_node, orientation);
    if (neighbor_node == nullptr) {
      continue;
    }
    if (neighbor_node->isClose()) {
      continue;
    }
    ViaMasterIdx parent_via_master_idx;
    if (path_head_node->get_layer_idx() != neighbor_node->get_layer_idx()) {
      int32_t below_layer_idx = std::min(path_head_node->get_layer_idx(), neighbor_node->get_layer_idx());
      if (source_access_point == nullptr || source_access_point->get_candidate_via_list().empty()) {
        std::vector<std::vector<ViaMaster>>& layer_via_master_list = RTDM.getDatabase().get_layer_via_master_list();
        if (below_layer_idx < 0 || below_layer_idx >= static_cast<int32_t>(layer_via_master_list.size()) || layer_via_master_list[below_layer_idx].empty()) {
          RTLOG.error(Loc::current(), "No via master is available for layer ", below_layer_idx);
          return;
        }
        const PlanarCoord via_planar = path_head_node->get_planar_coord();
        for (const ViaMaster& master : layer_via_master_list[below_layer_idx]) {
          if (master.fitsInDie(via_planar)) {
            parent_via_master_idx = master.get_via_master_idx();
            break;
          }
        }
        if (!parent_via_master_idx.isValid()) {
          continue;
        }
      } else {
        LayerCoord via_coord = path_head_node->get_layer_idx() < neighbor_node->get_layer_idx() ? *path_head_node : *neighbor_node;
        parent_via_master_idx = getSelectedViaMasterIdx(pa_box, *source_access_point, via_coord, scratch.via_cost);
        if (!parent_via_master_idx.isValid()) {
          continue;
        }
      }
    }
    double known_cost = getKnownCost(pa_box, path_head_node, neighbor_node, orientation);
    if (neighbor_node->isOpen() && known_cost < neighbor_node->get_known_cost()) {
      neighbor_node->set_known_cost(known_cost);
      neighbor_node->set_parent_node(path_head_node);
      neighbor_node->set_parent_via_master_idx(parent_via_master_idx);
      open_queue.push(neighbor_node);
    } else if (neighbor_node->isNone()) {
      neighbor_node->set_known_cost(known_cost);
      neighbor_node->set_parent_node(path_head_node);
      neighbor_node->set_parent_via_master_idx(parent_via_master_idx);
      neighbor_node->set_estimated_cost(getEstimateCostToEnd(pa_box, neighbor_node));
      pushToOpenList(pa_box, neighbor_node);
    }
  }
}

std::vector<Segment<LayerCoord>> PinAccessor::getRoutingSegmentListByNode(PANode* node)
{
  std::vector<Segment<LayerCoord>> routing_segment_list;

  PANode* curr_node = node;
  PANode* pre_node = curr_node->get_parent_node();

  if (pre_node == nullptr) {
    // 起点和终点重合
    return routing_segment_list;
  }
  PANode* planar_first_node = nullptr;
  PANode* planar_second_node = nullptr;
  Orientation planar_orientation = Orientation::kNone;
  while (pre_node != nullptr) {
    Orientation orientation = RTUTIL.getOrientation(*curr_node, *pre_node);
    if (curr_node->get_layer_idx() != pre_node->get_layer_idx()) {
      if (planar_first_node != nullptr) {
        Segment<LayerCoord> planar_segment(*planar_first_node, *planar_second_node);
        updateSegmentViaMaster(planar_segment);
        routing_segment_list.push_back(planar_segment);
        planar_first_node = nullptr;
      }
      Segment<LayerCoord> via_segment(*curr_node, *pre_node, curr_node->get_parent_via_master_idx());
      updateSegmentViaMaster(via_segment);
      routing_segment_list.push_back(via_segment);
    } else if (planar_first_node != nullptr && orientation == planar_orientation) {
      planar_second_node = pre_node;
    } else {
      if (planar_first_node != nullptr) {
        Segment<LayerCoord> planar_segment(*planar_first_node, *planar_second_node);
        updateSegmentViaMaster(planar_segment);
        routing_segment_list.push_back(planar_segment);
      }
      planar_first_node = curr_node;
      planar_second_node = pre_node;
      planar_orientation = orientation;
    }
    curr_node = pre_node;
    pre_node = pre_node->get_parent_node();
  }
  if (planar_first_node != nullptr) {
    Segment<LayerCoord> planar_segment(*planar_first_node, *planar_second_node);
    updateSegmentViaMaster(planar_segment);
    routing_segment_list.push_back(planar_segment);
  }
  return routing_segment_list;
}

void PinAccessor::updateSegmentViaMaster(Segment<LayerCoord>& segment)
{
  if (segment.hasValidViaMaster()) {
    const ViaMasterIdx& via_master_idx = segment.get_via_master_idx();
    const std::vector<std::vector<ViaMaster>>& layer_via_master_list = RTDM.getDatabase().get_layer_via_master_list();
    int32_t below_layer_idx = via_master_idx.get_below_layer_idx();
    int32_t via_idx = via_master_idx.get_via_idx();
    if (below_layer_idx < 0 || below_layer_idx >= static_cast<int32_t>(layer_via_master_list.size()) || via_idx < 0
        || via_idx >= static_cast<int32_t>(layer_via_master_list[below_layer_idx].size())) {
      RTLOG.error(Loc::current(), "The segment contains an out-of-range via master index!");
      return;
    }
    const ViaMaster& via_master = layer_via_master_list[below_layer_idx][via_idx];
    int32_t first_layer_idx = std::min(segment.get_first().get_layer_idx(), segment.get_second().get_layer_idx());
    int32_t second_layer_idx = std::max(segment.get_first().get_layer_idx(), segment.get_second().get_layer_idx());
    if (via_master.get_below_enclosure().get_layer_idx() != first_layer_idx || via_master.get_above_enclosure().get_layer_idx() != second_layer_idx) {
      RTLOG.error(Loc::current(), "The segment via master does not match its layer transition!");
    }
    return;
  }
  LayerCoord& first_coord = segment.get_first();
  LayerCoord& second_coord = segment.get_second();
  if (first_coord.get_layer_idx() == second_coord.get_layer_idx()) {
    return;
  }
  if (first_coord.get_planar_coord() != second_coord.get_planar_coord() || std::abs(first_coord.get_layer_idx() - second_coord.get_layer_idx()) != 1) {
    RTLOG.error(Loc::current(), "The segment is not a unit via segment!");
    return;
  }
  RTLOG.error(Loc::current(), "The via segment has no via master index!");
}

void PinAccessor::selectAccessPoint(PABox& pa_box)
{
  PARouteState& route_state = pa_box.get_route_state();
  PANode* source_node = route_state.get_path_head_node();
  while (source_node->get_parent_node() != nullptr) {
    source_node = source_node->get_parent_node();
  }
  auto access_point_iter = route_state.get_source_node_access_point_map().find(source_node);
  if (access_point_iter == route_state.get_source_node_access_point_map().end()) {
    RTLOG.error(Loc::current(), "The PA path does not start from an access point!");
    return;
  }
  route_state.get_curr_route_task()->set_selected_access_point(access_point_iter->second);
}

void PinAccessor::updateTaskResult(PABox& pa_box, PAWorkerScratch& scratch, std::vector<Segment<LayerCoord>> next_segments)
{
  int32_t curr_net_idx = pa_box.get_route_state().get_curr_route_task()->get_net_idx();
  int32_t curr_task_idx = pa_box.get_route_state().get_curr_route_task()->get_task_idx();
  std::vector<Segment<LayerCoord>>& routing_segment_list = pa_box.get_curr_result().get_task_result_list()[curr_task_idx].get_segment_list();
  if (!std::ranges::equal(routing_segment_list, next_segments, [](const auto& a, const auto& b) {
        return a.get_first() == b.get_first() && a.get_second() == b.get_second() && a.get_via_master_idx() == b.get_via_master_idx();
      })) {
    ++scratch.task_shapes[curr_task_idx].result_version;
  }
  routing_segment_list = std::move(next_segments);
  // 新结果添加到graph
  for (Segment<LayerCoord>& routing_segment : routing_segment_list) {
    updateRectToEnvironment(pa_box, ChangeType::kAdd, curr_net_idx, routing_segment, /*is_fixed=*/false);
  }
}

std::vector<Segment<LayerCoord>> PinAccessor::getRoutingSegmentList(PABox& pa_box)
{
  PATask* curr_route_task = pa_box.get_route_state().get_curr_route_task();

  // getTreeByFullFlow rewrites the segment list without preserving via master indexes.
  std::map<LayerCoord, ViaMasterIdx, CmpLayerCoordByXASC> via_master_idx_map;
  for (const Segment<LayerCoord>& routing_segment : pa_box.get_route_state().get_routing_segment_list()) {
    const LayerCoord& first_coord = routing_segment.get_first();
    const LayerCoord& second_coord = routing_segment.get_second();
    if (first_coord.get_layer_idx() == second_coord.get_layer_idx()) {
      continue;
    }
    if (first_coord.get_planar_coord() != second_coord.get_planar_coord() || std::abs(first_coord.get_layer_idx() - second_coord.get_layer_idx()) != 1) {
      RTLOG.error(Loc::current(), "The routed segment is not a unit via segment!");
    }
    if (!routing_segment.hasValidViaMaster()) {
      RTLOG.error(Loc::current(), "The routed via segment has no via master index!");
    }
    int32_t below_layer_idx = std::min(first_coord.get_layer_idx(), second_coord.get_layer_idx());
    LayerCoord via_below_coord(first_coord.get_planar_coord(), below_layer_idx);
    auto [via_iter, inserted] = via_master_idx_map.emplace(via_below_coord, routing_segment.get_via_master_idx());
    if (!inserted && via_iter->second != routing_segment.get_via_master_idx()) {
      RTLOG.error(Loc::current(), "Conflicting via masters on the same routed via segment!");
    }
  }

  std::vector<LayerCoord> candidate_root_coord_list;
  std::map<LayerCoord, std::set<int32_t>, CmpLayerCoordByXASC> key_coord_pin_map;
  const std::vector<PAGroup>& pa_group_list = curr_route_task->get_pa_group_list();
  for (size_t i = 0; i < pa_group_list.size(); i++) {
    for (const LayerCoord& coord : pa_group_list[i].get_coord_list()) {
      candidate_root_coord_list.push_back(coord);
      key_coord_pin_map[coord].insert(static_cast<int32_t>(i));
    }
  }
  MTree<LayerCoord> coord_tree = RTUTIL.getTreeByFullFlow(candidate_root_coord_list, pa_box.get_route_state().get_routing_segment_list(), key_coord_pin_map);

  std::vector<Segment<LayerCoord>> routing_segment_list;
  for (Segment<TNode<LayerCoord>*>& coord_segment : RTUTIL.getSegListByTree(coord_tree)) {
    Segment<LayerCoord> segment(coord_segment.get_first()->value(), coord_segment.get_second()->value());
    if (segment.get_first().get_layer_idx() == segment.get_second().get_layer_idx()) {
      updateSegmentViaMaster(segment);
      routing_segment_list.push_back(segment);
      continue;
    }
    if (segment.get_first().get_planar_coord() != segment.get_second().get_planar_coord()) {
      RTLOG.error(Loc::current(), "The reconstructed segment has an oblique layer transition!");
    }
    int32_t below_layer_idx = std::min(segment.get_first().get_layer_idx(), segment.get_second().get_layer_idx());
    int32_t above_layer_idx = std::max(segment.get_first().get_layer_idx(), segment.get_second().get_layer_idx());
    for (int32_t layer_idx = below_layer_idx; layer_idx < above_layer_idx; layer_idx++) {
      LayerCoord first_coord(segment.get_first().get_planar_coord(), layer_idx);
      LayerCoord second_coord(segment.get_first().get_planar_coord(), layer_idx + 1);
      LayerCoord via_below_coord(first_coord.get_planar_coord(), layer_idx);
      auto via_iter = via_master_idx_map.find(via_below_coord);
      if (via_iter == via_master_idx_map.end()) {
        RTLOG.error(Loc::current(), "The reconstructed via segment has no routed via master index!");
      }
      Segment<LayerCoord> unit_segment(first_coord, second_coord, via_iter->second);
      updateSegmentViaMaster(unit_segment);
      routing_segment_list.push_back(unit_segment);
    }
  }
  return routing_segment_list;
}

// manager open list

void PinAccessor::pushToOpenList(PABox& pa_box, PANode* curr_node)
{
  OpenQueue<PANode>& open_queue = pa_box.get_route_state().get_open_queue();
  std::vector<PANode*>& single_path_visited_node_list = pa_box.get_route_state().get_single_path_visited_node_list();

  open_queue.push(curr_node);
  curr_node->set_state(PANodeState::kOpen);
  single_path_visited_node_list.push_back(curr_node);
}

// calculate known

double PinAccessor::getKnownCost(PABox& pa_box, PANode* start_node, PANode* end_node, Orientation orientation)
{
  if (pa_box.getNeighborNode(*start_node, orientation) != end_node) {
    RTLOG.error(Loc::current(), "The neighbor not exist!");
  }

  double cost = 0;
  cost += start_node->get_known_cost();
  cost += getNodeCost(pa_box, start_node, orientation);
  cost += getNodeCost(pa_box, end_node, RTUTIL.getOppositeOrientation(orientation));
  cost += getKnownWireCost(pa_box, start_node, end_node);
  cost += getKnownViaCost(pa_box, start_node, end_node);
  cost += getKnownSelfCost(pa_box, start_node, end_node);
  return cost;
}

double PinAccessor::getNodeCost(PABox& pa_box, PANode* curr_node, Orientation orientation)
{
  double fixed_rect_unit = pa_box.get_pa_iter_param()->get_fixed_rect_unit();
  double routed_rect_unit = pa_box.get_pa_iter_param()->get_routed_rect_unit();
  double violation_unit = pa_box.get_pa_iter_param()->get_violation_unit();

  int32_t net_idx = pa_box.get_route_state().get_curr_route_task()->get_net_idx();

  double cost = 0;
  cost += curr_node->getFixedRectCost(net_idx, orientation, fixed_rect_unit);
  cost += curr_node->getRoutedRectCost(net_idx, orientation, routed_rect_unit);
  cost += curr_node->getViolationCost(orientation, violation_unit);
  return cost;
}

double PinAccessor::getKnownWireCost(PABox& pa_box, PANode* start_node, PANode* end_node)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  double prefer_wire_unit = pa_box.get_pa_iter_param()->get_prefer_wire_unit();
  double non_prefer_wire_unit = pa_box.get_pa_iter_param()->get_non_prefer_wire_unit();

  double wire_cost = 0;
  if (start_node->get_layer_idx() == end_node->get_layer_idx()) {
    wire_cost += RTUTIL.getManhattanDistance(start_node->get_planar_coord(), end_node->get_planar_coord());

    RoutingLayer& routing_layer = routing_layer_list[start_node->get_layer_idx()];
    if (routing_layer.get_prefer_direction() == RTUTIL.getDirection(*start_node, *end_node)) {
      wire_cost *= prefer_wire_unit;
    } else {
      wire_cost *= non_prefer_wire_unit;
    }
  }
  return wire_cost;
}

double PinAccessor::getKnownViaCost(PABox& pa_box, PANode* start_node, PANode* end_node)
{
  double via_unit = pa_box.get_pa_iter_param()->get_via_unit();
  double via_cost = (via_unit * std::abs(start_node->get_layer_idx() - end_node->get_layer_idx()));
  return via_cost;
}

double PinAccessor::getKnownSelfCost(PABox& pa_box, PANode* start_node, PANode* end_node)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  double routed_rect_unit = pa_box.get_pa_iter_param()->get_routed_rect_unit();

  bool nonprefer_and_segment_end = false;
  if (start_node->get_layer_idx() == end_node->get_layer_idx()) {
    RoutingLayer& routing_layer = routing_layer_list[start_node->get_layer_idx()];
    if (routing_layer.get_prefer_direction() != RTUTIL.getDirection(*start_node, *end_node)) {
      nonprefer_and_segment_end = end_node->get_is_target();
      if (!nonprefer_and_segment_end) {
        return 0;
      }
    }
  }
  RoutingLayer& routing_layer = routing_layer_list[start_node->get_layer_idx()];
  int32_t target_wire_length = _routing_layer_costs[start_node->get_layer_idx()].target_wire_length;

  int32_t non_prefer_wire_length = 0;
  {
    PANode* curr_node = start_node;
    PANode* pre_node = curr_node->get_parent_node();
    while (pre_node != nullptr) {
      if (pre_node->get_layer_idx() != curr_node->get_layer_idx()) {
        break;
      }
      if (routing_layer.get_prefer_direction() == RTUTIL.getDirection(*pre_node, *curr_node)) {
        break;
      }
      non_prefer_wire_length += RTUTIL.getManhattanDistance(pre_node->get_planar_coord(), curr_node->get_planar_coord());
      curr_node = pre_node;
      pre_node = curr_node->get_parent_node();
    }
    if (nonprefer_and_segment_end) {
      non_prefer_wire_length += RTUTIL.getManhattanDistance(start_node->get_planar_coord(), end_node->get_planar_coord());
    }
  }
  double self_cost = 0;
  if (0 < non_prefer_wire_length && non_prefer_wire_length < target_wire_length) {
    self_cost += routed_rect_unit;
  }
  return self_cost;
}

ViaMasterIdx PinAccessor::getSelectedViaMasterIdx(PABox& pa_box, AccessPoint& access_point, const LayerCoord& via_coord, ViaCostScratch& scratch)
{
  if (access_point.get_candidate_via_list().empty()) {
    return ViaMasterIdx();
  }
  boost::container::small_vector<ViaMasterIdx, 8> candidate_via_list;
  for (ViaMasterIdx& via_master_idx : access_point.get_candidate_via_list()) {
    if (!via_master_idx.isValid()) {
      RTLOG.error(Loc::current(), "The access point contains an invalid via master index!");
      continue;
    }
    if (via_master_idx.get_below_layer_idx() != via_coord.get_layer_idx()) {
      continue;
    }
    std::vector<std::vector<ViaMaster>>& layer_via_master_list = RTDM.getDatabase().get_layer_via_master_list();
    if (via_master_idx.get_below_layer_idx() < 0 || via_master_idx.get_below_layer_idx() >= static_cast<int32_t>(layer_via_master_list.size())
        || via_master_idx.get_via_idx() < 0
        || via_master_idx.get_via_idx() >= static_cast<int32_t>(layer_via_master_list[via_master_idx.get_below_layer_idx()].size())) {
      RTLOG.error(Loc::current(), "The access point contains an out-of-range via master index!");
      continue;
    }
    const ViaMaster& via_master = layer_via_master_list[via_master_idx.get_below_layer_idx()][via_master_idx.get_via_idx()];
    if (via_master.get_below_enclosure().get_layer_idx() != via_coord.get_layer_idx()
        || via_master.get_above_enclosure().get_layer_idx() != via_coord.get_layer_idx() + 1) {
      RTLOG.error(Loc::current(), "The access point via master does not match the AP transition layer!");
      continue;
    }
    if (!via_master.fitsInDie(via_coord.get_planar_coord())) {
      continue;
    }
    if (std::ranges::find(candidate_via_list, via_master_idx) == candidate_via_list.end()) {
      candidate_via_list.push_back(via_master_idx);
    }
  }
  if (candidate_via_list.empty()) {
    return ViaMasterIdx();
  }
  if (candidate_via_list.size() == 1) {
    return candidate_via_list.front();
  }

  const size_t start_idx = static_cast<size_t>(pa_box.get_route_state().get_curr_route_task()->get_routed_times()) % candidate_via_list.size();
  ViaMasterIdx best_via_master_idx = candidate_via_list[start_idx];
  ViaConflictCost best_cost{INT32_MAX, INT64_MAX};
  LayerCoord above_coord(via_coord.get_planar_coord(), via_coord.get_layer_idx() + 1);
  for (size_t i = 0; i < candidate_via_list.size(); i++) {
    ViaMasterIdx& via_master_idx = candidate_via_list[(start_idx + i) % candidate_via_list.size()];
    Segment<LayerCoord> via_segment(via_coord, above_coord, via_master_idx);
    const ViaConflictCost cost = getViaMasterCost(pa_box, pa_box.get_route_state().get_curr_route_task()->get_net_idx(), via_segment, scratch);
    if (cost < best_cost) {
      best_cost = cost;
      best_via_master_idx = via_master_idx;
      if (best_cost.isZero() && pa_box.get_initial_routing() && pa_box.get_route_state().get_curr_route_task()->get_routed_times() == 0) {
        break;
      }
    }
  }
  return best_via_master_idx;
}

PinAccessor::ViaConflictCost PinAccessor::getViaMasterCost(PABox& pa_box, int32_t net_idx, const Segment<LayerCoord>& via_segment, ViaCostScratch& scratch)
{
  auto& query_shape_list = scratch.candidate;
  RTDM.getNetDetailedShapeList(net_idx, via_segment, query_shape_list);
  std::erase_if(query_shape_list, [&](const NetShape& shape) {
    const int32_t layer = shape.get_layer_idx();
    return shape.get_is_routing() ? !pa_box.hasRoutingNodes(layer) : layer < 0 || static_cast<size_t>(layer) >= _cut_layer_spacing_table.size();
  });
  if (query_shape_list.empty()) {
    return {};
  }
  // One worker owns this box throughout routing. Build both indexes once,
  // then query cut layers directly, including layers without routing nodes.
  PAFixedGeometry& fixed_geometry = pa_box.get_fixed_geometry();
  fixed_geometry.ensureIndex(/*include_cut=*/true);
  auto& hits = scratch.fixed_hits;
  hits.clear();
  for (const NetShape& shape : query_shape_list) {
    if (shape.get_is_routing()) {
      fixed_geometry.appendLayerHits(true, shape.get_layer_idx(), shape, hits);
      continue;
    }
    for (const auto& target : _cut_layer_spacing_table[shape.get_layer_idx()]) {
      const int64_t reach = target.rules.reach();
      const auto clamp = [](int64_t value) {
        return static_cast<int32_t>(std::clamp<int64_t>(value, std::numeric_limits<int32_t>::min(), std::numeric_limits<int32_t>::max()));
      };
      const PlanarRect region(clamp(shape.get_ll_x() - reach), clamp(shape.get_ll_y() - reach), clamp(shape.get_ur_x() + reach),
                              clamp(shape.get_ur_y() + reach));
      fixed_geometry.appendLayerHits(false, target.cut_layer_idx, region, hits);
    }
  }
  std::ranges::sort(hits);
  hits.erase(std::unique(hits.begin(), hits.end()), hits.end());
  ViaConflictCost cost;
  const auto& fixed_shape_list = fixed_geometry.get_shape_list();
  for (size_t shape_idx : hits) {
    const PAFixedShape& shape = fixed_shape_list[shape_idx];
    if (shape.net_idx == net_idx) {
      continue;
    }
    cost += getViaShapeCost(query_shape_list, shape.is_routing, shape.rect->get_layer_idx(), shape.rect->get_real_rect());
  }
  const auto add_result_cost = [&](int32_t other_net_idx, const Segment<LayerCoord>& segment) {
    RTDM.getNetDetailedShapeList(other_net_idx, segment, scratch.result);
    for (const NetShape& net_shape : scratch.result)
      cost += getViaShapeCost(scratch.candidate, net_shape.get_is_routing(), net_shape.get_layer_idx(), net_shape.get_rect());
  };
  for (auto& [other_net_idx, pin_result_map] : pa_box.get_net_pin_env_result_map()) {
    if (other_net_idx == net_idx) {
      continue;
    }
    for (auto& [pin_idx, segment_set] : pin_result_map) {
      (void) pin_idx;
      for (Segment<LayerCoord>* segment : segment_set) {
        add_result_cost(other_net_idx, *segment);
      }
    }
  }
  for (PATask& pa_task : pa_box.get_pa_task_list()) {
    int32_t other_net_idx = pa_task.get_net_idx();
    if (other_net_idx == net_idx) {
      continue;
    }
    for (Segment<LayerCoord>& segment : pa_box.get_curr_result().get_task_result_list()[pa_task.get_task_idx()].get_segment_list()) {
      add_result_cost(other_net_idx, segment);
    }
  }
  for (auto& [other_net_idx, pin_patch_map] : pa_box.get_net_pin_env_patch_map()) {
    if (other_net_idx == net_idx) {
      continue;
    }
    for (auto& [pin_idx, patch_set] : pin_patch_map) {
      (void) pin_idx;
      for (EXTLayerRect* patch : patch_set) {
        cost += getViaShapeCost(query_shape_list, true, patch->get_layer_idx(), patch->get_real_rect());
      }
    }
  }
  for (PATask& pa_task : pa_box.get_pa_task_list()) {
    int32_t other_net_idx = pa_task.get_net_idx();
    if (other_net_idx == net_idx) {
      continue;
    }
    for (EXTLayerRect& patch : pa_box.get_curr_result().get_task_result_list()[pa_task.get_task_idx()].get_patch_list()) {
      cost += getViaShapeCost(query_shape_list, true, patch.get_layer_idx(), patch.get_real_rect());
    }
  }
  return cost;
}

PinAccessor::ViaConflictCost PinAccessor::getViaShapeCost(const std::vector<NetShape>& query_shape_list, bool is_routing, int32_t layer_idx,
                                                          const PlanarRect& rect)
{
  ViaConflictCost cost;
  for (const NetShape& query_shape : query_shape_list) {
    if (query_shape.get_is_routing() != is_routing) {
      continue;
    }
    if (is_routing) {
      if (query_shape.get_layer_idx() == layer_idx && RTUTIL.isOpenOverlap(query_shape.get_rect(), rect)) {
        ++cost.conflicts;
        cost.overlap_area += RTUTIL.getOverlap(query_shape.get_rect(), rect).getArea();
      }
      continue;
    }
    for (const auto& target : _cut_layer_spacing_table[query_shape.get_layer_idx()]) {
      if (target.cut_layer_idx == layer_idx && hasCutSpacingConflict(query_shape, rect, target.rules)) {
        // Charge one violation per cut pair, even when several rules apply.
        ++cost.conflicts;
      }
    }
  }
  return cost;
}

// calculate estimate

double PinAccessor::getEstimateCostToEnd(PABox& pa_box, PANode* curr_node)
{
  double estimate_cost = DBL_MAX;
  for (PANode* target_node : pa_box.get_route_state().get_target_node_list()) {
    if (target_node->isClose()) {
      continue;
    }
    estimate_cost = std::min(estimate_cost, getEstimateCost(pa_box, curr_node, target_node));
  }
  return estimate_cost;
}

double PinAccessor::getEstimateCost(PABox& pa_box, PANode* start_node, PANode* end_node)
{
  double estimate_cost = 0;
  estimate_cost += getEstimateWireCost(pa_box, start_node, end_node);
  estimate_cost += getKnownViaCost(pa_box, start_node, end_node);
  return estimate_cost;
}

double PinAccessor::getEstimateWireCost(PABox& pa_box, PANode* start_node, PANode* end_node)
{
  double prefer_wire_unit = pa_box.get_pa_iter_param()->get_prefer_wire_unit();
  double non_prefer_wire_unit = pa_box.get_pa_iter_param()->get_non_prefer_wire_unit();

  double wire_cost = 0;
  wire_cost += RTUTIL.getManhattanDistance(start_node->get_planar_coord(), end_node->get_planar_coord());
  wire_cost *= std::min(prefer_wire_unit, non_prefer_wire_unit);
  return wire_cost;
}

namespace {

bool hasOtherSameNetResults(PABox& box, const PATask& current)
{
  const int32_t net = current.get_net_idx();
  const auto has_entries = [net](const auto& map) {
    const auto it = map.find(net);
    return it != map.end() && !it->second.empty();
  };
  if (has_entries(box.get_net_pin_env_result_map()) || has_entries(box.get_net_pin_env_patch_map())) {
    return true;
  }
  auto& results = box.get_curr_result().get_task_result_list();
  return std::ranges::any_of(box.get_pa_task_list(), [&](const PATask& task) {
    const int32_t idx = task.get_task_idx();
    return task.get_net_idx() == net && idx != current.get_task_idx() && (!results[idx].get_segment_list().empty() || !results[idx].get_patch_list().empty());
  });
}

template <bool EnvPatchesFirst>
void visitOtherSameNetShapes(PABox& box, const PATask& current, std::vector<NetShape>& detailed_shapes, const auto& visit_segment, const auto& visit_patch)
{
  const int32_t net = current.get_net_idx();
  const auto add_segment = [&](const Segment<LayerCoord>& segment) {
    RTDM.getNetDetailedShapeList(net, segment, detailed_shapes);
    visit_segment(detailed_shapes);
  };
  const auto& env_results = box.get_net_pin_env_result_map();
  if (auto it = env_results.find(net); it != env_results.end()) {
    for (const auto& [pin, segments] : it->second) {
      for (const auto* segment : segments) {
        add_segment(*segment);
      }
    }
  }
  const auto add_env_patches = [&] {
    const auto& env_patches = box.get_net_pin_env_patch_map();
    if (auto it = env_patches.find(net); it != env_patches.end()) {
      for (const auto& [pin, patches] : it->second) {
        for (const auto* patch : patches) {
          visit_patch(patch->get_layer_idx(), patch->get_real_rect());
        }
      }
    }
  };
  if constexpr (EnvPatchesFirst) {
    add_env_patches();
  }
  auto& results = box.get_curr_result().get_task_result_list();
  for (const PATask& task : box.get_pa_task_list()) {
    if (task.get_net_idx() != net || task.get_task_idx() == current.get_task_idx()) {
      continue;
    }
    auto& result = results[task.get_task_idx()];
    for (const auto& segment : result.get_segment_list()) {
      add_segment(segment);
    }
    for (const auto& patch : result.get_patch_list()) {
      visit_patch(patch.get_layer_idx(), patch.get_real_rect());
    }
  }
  if constexpr (!EnvPatchesFirst) {
    add_env_patches();
  }
}

}  // namespace

bool PinAccessor::tryFastPatchPATask(PABox& pa_box, PATask* pa_task, PAWorkerScratch& scratch)
{
  auto& patch_state = pa_box.get_patch_state();
  patch_state.set_curr_patch_task(pa_task);
  patch_state.get_routing_patch_list().clear();
  patch_state.get_tried_fix_violation_set().clear();
  const auto fallback = [&]() {
    patch_state.resetTask();
    return false;
  };

  const int32_t net = pa_task->get_net_idx();
  const int32_t task_idx = pa_task->get_task_idx();
  auto& results = pa_box.get_curr_result().get_task_result_list();
  prepareTaskDRCShapes(pa_box, *pa_task, scratch);
  if (!results[task_idx].get_patch_list().empty()) {
    return fallback();
  }
  const auto& routing_layers = RTDM.getDatabase().get_routing_layer_list();
  std::vector<std::vector<PlanarRect>> task_rects(routing_layers.size());
  for (const ids::Shape& shape : scratch.task_shapes[task_idx].segments.shapes) {
    const int32_t layer = shape.layer_idx;
    if (shape.is_routing && pa_box.hasRoutingNodes(layer) && routing_layers[layer].get_min_area() > 0) {
      task_rects[layer].push_back(toPALayerRect(shape));
    }
  }

  if (std::ranges::all_of(task_rects, [](const auto& rects) { return rects.empty(); })) {
    if (hasOtherSameNetResults(pa_box, *pa_task)) {
      return fallback();
    }
    updateTaskPatch(pa_box, scratch);
    patch_state.resetTask();
    return true;
  }

  std::vector<std::vector<PlanarRect>> other_rects(routing_layers.size()), fixed_rects(routing_layers.size());
  const auto add_routing_rect = [&](int32_t layer, const PlanarRect& rect) {
    if (!task_rects[layer].empty()) {
      other_rects[layer].push_back(rect);
    }
  };
  const auto add_segment_shapes = [&](const std::vector<NetShape>& shapes) {
    for (const NetShape& shape : shapes) {
      if (shape.get_is_routing()) {
        add_routing_rect(shape.get_layer_idx(), shape.get_rect());
      }
    }
  };
  visitOtherSameNetShapes</*EnvPatchesFirst=*/true>(pa_box, *pa_task, scratch.detailed_shapes, add_segment_shapes, add_routing_rect);
  const auto& fixed = pa_box.get_fixed_geometry();
  if (const auto* indices = fixed.getNetShapeIdxList(net)) {
    for (size_t idx : *indices) {
      const auto& shape = fixed.get_shape_list()[idx];
      const int32_t layer = shape.rect->get_layer_idx();
      if (shape.is_routing && !task_rects[layer].empty()) {
        fixed_rects[layer].push_back(shape.rect->get_real_rect());
      }
    }
  }

  const PlanarRect& box_rect = pa_box.get_box_rect().get_real_rect();
  std::vector<EXTLayerRect> selected_patches;
  std::vector<GTLRectInt> h_rects, v_rects;
  for (size_t layer = 0; layer < routing_layers.size(); ++layer) {
    const auto& rects = task_rects[layer];
    if (rects.empty()) {
      continue;
    }
    if (other_rects[layer].empty() && !fixed_rects[layer].empty() && std::ranges::all_of(rects, [&](const PlanarRect& rect) {
          return std::ranges::any_of(fixed_rects[layer], [&](const PlanarRect& pin_rect) { return RTUTIL.isInside(pin_rect, rect); });
        })) {
      continue;
    }
    const int64_t min_area = routing_layers[layer].get_min_area();
    const PlanarRect* single_rect = nullptr;
    if (rects.size() == 1) {
      single_rect = &rects.front();
    } else if (rects.size() == 2) {
      if (RTUTIL.isInside(rects[0], rects[1])) {
        single_rect = &rects[0];
      } else if (RTUTIL.isInside(rects[1], rects[0])) {
        single_rect = &rects[1];
      }
    }
    int64_t poly_area = 0;
    h_rects.clear();
    v_rects.clear();
    if (single_rect != nullptr && !std::ranges::any_of(other_rects[layer], [&](const PlanarRect& other) { return RTUTIL.isClosedOverlap(*single_rect, other); })
        && !std::ranges::any_of(fixed_rects[layer], [&](const PlanarRect& other) { return RTUTIL.isClosedOverlap(*single_rect, other); })) {
      poly_area = static_cast<int64_t>(single_rect->getXSpan()) * single_rect->getYSpan();
      if (poly_area >= min_area || !RTUTIL.isOpenOverlap(box_rect, *single_rect)) {
        continue;
      }
      h_rects.push_back(RTUTIL.convertToGTLRectInt(*single_rect));
      v_rects.push_back(h_rects.front());
    } else {
      GTLPolySetInt metal_set, env_set;
      for (const auto& rect : rects) {
        metal_set.insert(RTUTIL.convertToGTLRectInt(rect));
      }
      for (const auto& rect : other_rects[layer]) {
        metal_set.insert(RTUTIL.convertToGTLRectInt(rect));
      }
      for (const auto& rect : fixed_rects[layer]) {
        const auto gtl_rect = RTUTIL.convertToGTLRectInt(rect);
        metal_set.insert(gtl_rect);
        env_set.insert(gtl_rect);
      }
      const auto overlaps_task = [&](const auto& poly) {
        return std::ranges::any_of(rects, [&](const PlanarRect& rect) { return gtl::area(poly & RTUTIL.convertToGTLRectInt(rect)) > 0; });
      };
      if (rects.size() + other_rects[layer].size() + fixed_rects[layer].size() >= 4) {
        std::vector<GTLHolePolyInt> hole_polys;
        metal_set.get(hole_polys);
        if (std::ranges::any_of(hole_polys, [&](const auto& poly) { return poly.size_holes() != 0 && overlaps_task(poly); })) {
          return fallback();
        }
      }
      std::vector<GTLPolyInt> polys;
      metal_set.get_polygons(polys);
      const GTLPolyInt* deficient = nullptr;
      for (const auto& poly : polys) {
        const int64_t area = gtl::area(poly);
        if (area >= min_area) {
          continue;
        }
        GTLRectInt bbox;
        gtl::extents(bbox, poly);
        if (!RTUTIL.isOpenOverlap(box_rect, RTUTIL.convertToPlanarRect(bbox)) || !overlaps_task(poly)
            || (!fixed_rects[layer].empty() && gtl::empty(poly - env_set))) {
          continue;
        }
        if (deficient != nullptr) {
          return fallback();
        }
        deficient = &poly;
        poly_area = area;
      }
      if (deficient == nullptr) {
        continue;
      }
      gtl::get_rectangles(h_rects, *deficient, gtl::HORIZONTAL);
      gtl::get_rectangles(v_rects, *deficient, gtl::VERTICAL);
    }

    auto candidates = getCandidatePatchList(pa_box, static_cast<int32_t>(layer), poly_area, h_rects, v_rects);
    const auto selected = std::ranges::find_if(candidates, [&](PAPatch& candidate) {
      const auto& rect = candidate.get_patch().get_real_rect();
      const int64_t patch_area = static_cast<int64_t>(rect.getXSpan()) * rect.getYSpan();
      return candidate.getTotalCost() == 0 && patch_area - candidate.get_overlap_area() >= min_area - poly_area;
    });
    if (selected == candidates.end()) {
      return fallback();
    }
    selected_patches.push_back(selected->get_patch());
  }

  patch_state.get_routing_patch_list() = std::move(selected_patches);
  updateTaskPatch(pa_box, scratch);
  patch_state.resetTask();
  return true;
}

void PinAccessor::initSinglePatchTask(PABox& pa_box, PATask* pa_task, PAWorkerScratch& scratch)
{
  // single task only checks relevant shapes
  pa_box.get_patch_state().set_curr_patch_task(pa_task);
  pa_box.get_patch_state().get_routing_patch_list().clear();
  pa_box.get_patch_state().get_tried_fix_violation_set().clear();
  const auto& routing_layers = RTDM.getDatabase().get_routing_layer_list();
  std::vector<LayerRect> check_region_list;
  int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
  int32_t curr_net_idx = pa_task->get_net_idx();
  int32_t curr_task_idx = pa_task->get_task_idx();
  std::vector<std::vector<PlanarRect>> layer_result_rects(routing_layers.size());
  prepareTaskDRCShapes(pa_box, *pa_task, scratch);
  for (const ids::Shape& shape : scratch.task_shapes[curr_task_idx].segments.shapes) {
    if (shape.is_routing) {
      const LayerRect rect = toPALayerRect(shape);
      check_region_list.emplace_back(RTUTIL.getEnlargedRect(rect, detection_distance), shape.layer_idx);
      layer_result_rects[shape.layer_idx].push_back(rect);
    }
  }
  for (EXTLayerRect& patch : pa_box.get_curr_result().get_task_result_list()[curr_task_idx].get_patch_list()) {
    check_region_list.emplace_back(RTUTIL.getEnlargedRect(patch.get_real_rect(), detection_distance), patch.get_layer_idx());
  }
  if (check_region_list.empty() && !hasOtherSameNetResults(pa_box, *pa_task)) {
    pa_box.get_patch_state().set_patch_violation_list({});
    return;
  }

  std::set<int32_t> layers_needing_check;
  if (!check_region_list.empty()) {
    const int32_t cluster_pitch = RTI.getDRCClusterPitch();
    const int32_t cluster_size = ids::kRuleClusterPitchCount * cluster_pitch;
    const int32_t expand_size = ids::kRuleClusterHaloPitchCount * cluster_pitch;
    PlanarRect bounds(INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN);
    std::vector<std::vector<PlanarRect>> layer_search_rects(routing_layers.size());
    for (const LayerRect& region : check_region_list) {
      const PlanarRect expanded = RTUTIL.getEnlargedRect(region, expand_size);
      bounds.set_ll(std::min(bounds.get_ll_x(), expanded.get_ll_x()), std::min(bounds.get_ll_y(), expanded.get_ll_y()));
      bounds.set_ur(std::max(bounds.get_ur_x(), expanded.get_ur_x()), std::max(bounds.get_ur_y(), expanded.get_ur_y()));
      const int32_t layer = region.get_layer_idx();
      for (int32_t idx = std::max(0, layer - 1); idx <= std::min(static_cast<int32_t>(routing_layers.size()) - 1, layer + 1); ++idx) {
        layer_search_rects[idx].push_back(expanded);
      }
    }
    const auto add_if_nearby = [&](int32_t layer, const PlanarRect& rect) {
      if (std::ranges::any_of(layer_search_rects[layer], [&](const PlanarRect& region) { return RTUTIL.isClosedOverlap(region, rect); })) {
        layer_result_rects[layer].push_back(rect);
      }
    };
    const auto add_segment_shapes = [&](const std::vector<NetShape>& shapes) {
      if (!std::ranges::any_of(shapes, [&](const NetShape& shape) {
            return shapeOverlapsCheckRegion(shape.get_is_routing(), shape.get_layer_idx(), shape.get_rect(), check_region_list);
          })) {
        return;
      }
      for (const NetShape& shape : shapes) {
        if (shape.get_is_routing()) {
          add_if_nearby(shape.get_layer_idx(), shape.get_rect());
        }
      }
    };
    const auto add_patch = [&](int32_t layer, const PlanarRect& rect) {
      if (overlapCheckRegion(layer, rect, check_region_list)) {
        add_if_nearby(layer, rect);
      }
    };
    visitOtherSameNetShapes</*EnvPatchesFirst=*/false>(pa_box, *pa_task, scratch.detailed_shapes, add_segment_shapes, add_patch);

    std::vector<std::vector<PlanarRect>> layer_pin_rects(routing_layers.size());
    const PAFixedGeometry& fixed = pa_box.get_fixed_geometry();
    if (const auto* indices = fixed.getNetShapeIdxList(curr_net_idx)) {
      const auto& shapes = fixed.get_shape_list();
      for (size_t idx : *indices) {
        const PAFixedShape& shape = shapes[idx];
        if (!shape.is_routing) {
          continue;
        }
        const int32_t layer = shape.rect->get_layer_idx();
        if (layer_result_rects[layer].empty() || routing_layers[layer].get_min_area() <= 0) {
          continue;
        }
        const PlanarRect& rect = shape.rect->get_real_rect();
        if (overlapCheckRegion(layer, rect, check_region_list)
            && std::ranges::any_of(layer_search_rects[layer], [&](const PlanarRect& region) { return RTUTIL.isClosedOverlap(region, rect); })) {
          layer_pin_rects[layer].push_back(rect);
        }
      }
    }

    const auto to_area_rect = [&](const PlanarRect& rect, bool is_env) {
      const PlanarRect clipped = RTUTIL.getRegularRect(RTUTIL.getEnlargedRect(rect, expand_size), bounds);
      return PatchGeometry::AreaRect{
          rect,
          PlanarRect((int64_t{clipped.get_ll_x()} - bounds.get_ll_x()) / cluster_size, (int64_t{clipped.get_ll_y()} - bounds.get_ll_y()) / cluster_size,
                     (int64_t{clipped.get_ur_x()} - bounds.get_ll_x()) / cluster_size, (int64_t{clipped.get_ur_y()} - bounds.get_ll_y()) / cluster_size),
          is_env};
    };
    for (size_t layer = 0; layer < routing_layers.size(); ++layer) {
      const int64_t min_area = routing_layers[layer].get_min_area();
      if (min_area <= 0 || layer_result_rects[layer].empty()) {
        continue;
      }
      std::vector<PatchGeometry::AreaRect> rects;
      rects.reserve(layer_result_rects[layer].size() + layer_pin_rects[layer].size());
      for (const PlanarRect& rect : layer_result_rects[layer]) {
        rects.push_back(to_area_rect(rect, false));
      }
      for (const PlanarRect& rect : layer_pin_rects[layer]) {
        rects.push_back(to_area_rect(rect, true));
      }
      if (!PatchGeometry::hasMinimumAreaWitnesses(rects, min_area) && !PatchGeometry::hasMinimumAreaInClusters(rects, min_area)) {
        layers_needing_check.insert(static_cast<int32_t>(layer));
      }
    }
    if (layers_needing_check.empty()) {
      pa_box.get_patch_state().set_patch_violation_list({});
      return;
    }
  }

  static const std::set<ViolationType> kMinAreaTypes = {ViolationType::kMinimumArea};
  preparePatchDRCInputs(pa_box, scratch, /*include_cut=*/check_region_list.empty(), check_region_list);
  ids::VerificationOptions options;
  options.minimum_area_net = curr_net_idx;
  options.minimum_area_layers = check_region_list.empty() ? nullptr : &layers_needing_check;
  options.max_threads = 1;
  pa_box.get_patch_state().set_patch_violation_list(RTDE.getViolationList(scratch.patch_env_shapes, scratch.patch_result_shapes, scratch.drc.checked_net_set,
                                                                          kMinAreaTypes, check_region_list, DEProcType::kGet, DENetType::kPatchHybrid, &options,
                                                                          false));
}

bool PinAccessor::searchViolation(PABox& pa_box, GTLPolyInt& patch_poly)
{
  for (Violation& violation : pa_box.get_patch_state().get_patch_violation_list()) {
    if (!isBoxMinAreaViolation(pa_box, violation)) {
      continue;
    }
    if (RTUTIL.exist(pa_box.get_patch_state().get_tried_fix_violation_set(), violation)) {
      continue;
    }
    int32_t net_idx = *violation.get_violation_net_set().begin();
    if (pa_box.get_patch_state().get_curr_patch_task()->get_net_idx() != net_idx) {
      continue;
    }
    patch_poly = getViolationOverlapPoly(pa_box, violation);
    if (patch_poly.size() == 0) {
      continue;
    }
    pa_box.get_patch_state().set_curr_patch_violation(violation);
    return true;
  }
  return false;
}

bool PinAccessor::isBoxMinAreaViolation(PABox& pa_box, const Violation& violation)
{
  // Geometry eligibility only; searchViolation separately selects the current task net.
  return violation.get_violation_type() == ViolationType::kMinimumArea && pa_box.hasRoutingNodes(violation.get_violation_shape().get_layer_idx())
         && RTUTIL.isOpenOverlap(pa_box.get_box_rect().get_real_rect(), violation.get_violation_shape().get_real_rect());
}

GTLPolyInt PinAccessor::getViolationOverlapPoly(PABox& pa_box, Violation& violation)
{
  int32_t curr_net_idx = pa_box.get_patch_state().get_curr_patch_task()->get_net_idx();
  int32_t curr_pin_idx = pa_box.get_patch_state().get_curr_patch_task()->get_pa_pin()->get_pin_idx();
  int32_t curr_task_idx = pa_box.get_patch_state().get_curr_patch_task()->get_task_idx();
  EXTLayerRect& violation_shape = violation.get_violation_shape();
  PlanarRect violation_real_rect = violation_shape.get_real_rect();
  int32_t violation_layer_idx = violation_shape.get_layer_idx();

  GTLPolySetInt gtl_poly_set;
  {
    PAFixedGeometry& fixed_geometry = pa_box.get_fixed_geometry();
    fixed_geometry.ensureIndex(/*include_cut=*/false);
    for (size_t shape_idx : fixed_geometry.query({violation_shape.getRealLayerRect()}, /*include_cut=*/false)) {
      const PAFixedShape& shape = fixed_geometry.get_shape_list()[shape_idx];
      if (shape.is_routing && shape.net_idx == curr_net_idx) {
        gtl_poly_set += RTUTIL.convertToGTLRectInt(shape.rect->get_real_rect());
      }
    }
    const auto& env_result_map = pa_box.get_net_pin_env_result_map();
    auto result_net_iter = env_result_map.find(curr_net_idx);
    if (result_net_iter != env_result_map.end()) {
      auto pin_iter = result_net_iter->second.find(curr_pin_idx);
      if (pin_iter != result_net_iter->second.end()) {
        for (Segment<LayerCoord>* segment : pin_iter->second) {
          for (NetShape& net_shape : RTDM.getNetDetailedShapeList(curr_net_idx, *segment)) {
            if (net_shape.get_is_routing() && violation_layer_idx == net_shape.get_layer_idx()
                && RTUTIL.isClosedOverlap(violation_real_rect, net_shape.get_rect())) {
              gtl_poly_set += RTUTIL.convertToGTLRectInt(net_shape.get_rect());
            }
          }
        }
      }
    }
    for (Segment<LayerCoord>& segment : pa_box.get_curr_result().get_task_result_list()[curr_task_idx].get_segment_list()) {
      for (NetShape& net_shape : RTDM.getNetDetailedShapeList(curr_net_idx, segment)) {
        if (!net_shape.get_is_routing()) {
          continue;
        }
        if (violation_layer_idx == net_shape.get_layer_idx() && RTUTIL.isClosedOverlap(violation_real_rect, net_shape.get_rect())) {
          gtl_poly_set += RTUTIL.convertToGTLRectInt(net_shape.get_rect());
        }
      }
    }
    const auto& env_patch_map = pa_box.get_net_pin_env_patch_map();
    auto patch_net_iter = env_patch_map.find(curr_net_idx);
    if (patch_net_iter != env_patch_map.end()) {
      auto pin_iter = patch_net_iter->second.find(curr_pin_idx);
      if (pin_iter != patch_net_iter->second.end()) {
        for (EXTLayerRect* patch : pin_iter->second) {
          if (violation_layer_idx == patch->get_layer_idx() && RTUTIL.isClosedOverlap(violation_real_rect, patch->get_real_rect())) {
            gtl_poly_set += RTUTIL.convertToGTLRectInt(patch->get_real_rect());
          }
        }
      }
    }
  }
  std::vector<GTLPolyInt> gtl_poly_list;
  gtl_poly_set.get_polygons(gtl_poly_list);
  if (gtl_poly_list.empty()) {
    return {};
  }
  GTLPolyInt best_gtl_poly = gtl_poly_list.front();
  {
    int32_t max_overlap_area = INT32_MIN;
    for (GTLPolyInt& gtl_poly : gtl_poly_list) {
      int32_t overlap_area = static_cast<int32_t>(gtl::area(gtl_poly & RTUTIL.convertToGTLRectInt(violation_real_rect)));
      if (max_overlap_area < overlap_area) {
        max_overlap_area = overlap_area;
        best_gtl_poly = gtl_poly;
      }
    }
  }
  return best_gtl_poly;
}

void PinAccessor::patchSingleViolation(PABox& pa_box, const GTLPolyInt& patch_poly, PAWorkerScratch& scratch)
{
  std::vector<PAPatch> candidate_patch_list = getCandidatePatchList(pa_box, patch_poly);
  if (auto selected = selectPatch(pa_box, patch_poly, candidate_patch_list, scratch)) {
    pa_box.get_patch_state().get_routing_patch_list().push_back(candidate_patch_list[*selected].get_patch());
  }
  pa_box.get_patch_state().get_tried_fix_violation_set().insert(pa_box.get_patch_state().get_curr_patch_violation());
}

std::optional<size_t> PinAccessor::selectPatch(PABox& pa_box, const GTLPolyInt& patch_poly, std::vector<PAPatch>& candidate_patch_list,
                                               PAWorkerScratch& scratch)
{
  int32_t layer_idx = pa_box.get_patch_state().get_curr_patch_violation().get_violation_shape().get_layer_idx();
  RoutingLayer& routing_layer = RTDM.getDatabase().get_routing_layer_list()[layer_idx];
  if (routing_layer.get_min_area() <= static_cast<int64_t>(gtl::area(patch_poly))) {
    return {};
  }
  const int32_t curr_net_idx = pa_box.get_patch_state().get_curr_patch_task()->get_net_idx();
  static const std::set<ViolationType> kEmptyCheckTypes;
  ids::RVClusterCache patch_cluster_cache;
  ids::VerificationOptions options;
  options.max_threads = 1;
  options.env_cache_key = nextPADRCEnvironmentKey();
  options.cluster_cache = &patch_cluster_cache;
  bool prepared = false;
  std::vector<LayerRect> check_region_list;
  auto& env_ids_shapes = scratch.patch_env_shapes;
  auto& result_ids_shapes = scratch.patch_result_shapes;
  size_t candidate_slot = 0;
  const auto check = [&] {
    return RTDE.getViolationList(env_ids_shapes, result_ids_shapes, scratch.drc.checked_net_set, kEmptyCheckTypes, check_region_list, DEProcType::kGet,
                                 DENetType::kPatchHybrid, &options, false);
  };
  PatchViolationCounts baseline;
  std::vector<std::pair<LayerRect, bool>> checked_rects;
  for (bool is_compact : {false, true}) {
    size_t patch_begin_idx = 0;
    if (is_compact) {
      patch_begin_idx = candidate_patch_list.size();
      std::vector<PAPatch> compact_patch_list = getCompactPatchList(pa_box, patch_poly, candidate_patch_list);
      candidate_patch_list.insert(candidate_patch_list.end(), compact_patch_list.begin(), compact_patch_list.end());
    }
    if (patch_begin_idx == candidate_patch_list.size()) {
      continue;
    }
    if (!prepared) {
      LayerRect violation_rect = pa_box.get_patch_state().get_curr_patch_violation().get_violation_shape().getRealLayerRect();
      int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
      check_region_list.emplace_back(RTUTIL.getEnlargedRect(violation_rect.get_rect(), detection_distance), layer_idx);
      preparePatchDRCInputs(pa_box, scratch, /*include_cut=*/true, check_region_list, &candidate_slot);
      baseline = countPatchViolations(pa_box, check());
      result_ids_shapes.insert(result_ids_shapes.begin() + candidate_slot, ids::Shape{});
      prepared = true;
    }
    for (size_t patch_idx = patch_begin_idx; patch_idx < candidate_patch_list.size(); patch_idx++) {
      EXTLayerRect& patch = candidate_patch_list[patch_idx].get_patch();
      LayerRect patch_rect = patch.getRealLayerRect();
      bool improved = false;
      bool found = false;
      for (const auto& [prev_rect, prev_improved] : checked_rects) {
        if (prev_rect == patch_rect) {
          improved = prev_improved;
          found = true;
          break;
        }
      }
      if (!found) {
        if (overlapCheckRegion(patch.get_layer_idx(), patch.get_real_rect(), check_region_list)) {
          result_ids_shapes[candidate_slot] = RTI.getIDSShape(curr_net_idx, patch_rect, true);
          improved = isPatchImprovement(baseline, countPatchViolations(pa_box, check()));
        } else {
          improved = isPatchImprovement(baseline, baseline);
        }
        checked_rects.emplace_back(patch_rect, improved);
      }
      if (improved) {
        return patch_idx;
      }
    }
  }
  if (candidate_patch_list.empty()) {
    RTLOG.error(Loc::current(), "No ordinary or compact patch candidate for net ", curr_net_idx, " on layer ", layer_idx, "!");
  }
  // Keep the violation for rerouting when no candidate passes the DRC improvement check.
  return {};
}

std::vector<PAPatch> PinAccessor::getCandidatePatchList(PABox& pa_box, const GTLPolyInt& patch_poly)
{
  const int32_t layer = pa_box.get_patch_state().get_curr_patch_violation().get_violation_shape().get_layer_idx();
  std::vector<GTLRectInt> h_gtl_rect_list;
  std::vector<GTLRectInt> v_gtl_rect_list;
  gtl::get_rectangles(h_gtl_rect_list, patch_poly, gtl::HORIZONTAL);
  gtl::get_rectangles(v_gtl_rect_list, patch_poly, gtl::VERTICAL);
  return getCandidatePatchList(pa_box, layer, gtl::area(patch_poly), h_gtl_rect_list, v_gtl_rect_list);
}

std::vector<PAPatch> PinAccessor::getCandidatePatchList(PABox& pa_box, int32_t violation_layer_idx, int64_t poly_area,
                                                        const std::vector<GTLRectInt>& h_gtl_rect_list, const std::vector<GTLRectInt>& v_gtl_rect_list)
{
  int32_t manufacture_grid = RTDM.getDatabase().get_manufacture_grid();
  Die& die = RTDM.getDatabase().get_die();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  int32_t max_candidate_patch_num = pa_box.get_pa_iter_param()->get_max_candidate_patch_num();
  if (max_candidate_patch_num <= 0) {
    RTLOG.error(Loc::current(), "The max_candidate_patch_num must be positive!");
  }

  RoutingLayer& routing_layer = routing_layer_list[violation_layer_idx];
  int32_t min_area = routing_layer.get_min_area();
  int32_t wire_width = routing_layer.get_min_width();

  if (manufacture_grid <= 0 || wire_width <= 0) {
    RTLOG.error(Loc::current(), "Invalid patch manufacture grid or wire width!");
  }
  if (min_area <= poly_area) {
    return {};
  }
  PlanarRect h_cutting_rect = PatchGeometry::getCuttingRect(h_gtl_rect_list, Direction::kHorizontal);
  PlanarRect v_cutting_rect = PatchGeometry::getCuttingRect(v_gtl_rect_list, Direction::kVertical);
  std::vector<PAPatch> pa_patch_list;
  std::vector<PlanarRect> seen_rects, pass_rects;
  const CmpPlanarRectByXASC cmp_rect;
  {
    const int64_t v_area = static_cast<int64_t>(v_cutting_rect.getXSpan()) * v_cutting_rect.getYSpan();
    const int64_t h_area = static_cast<int64_t>(h_cutting_rect.getXSpan()) * h_cutting_rect.getYSpan();
    const int32_t h_wire_length = PatchGeometry::getMinAreaWireLength(min_area, v_area, v_cutting_rect.getXSpan(), wire_width, manufacture_grid);
    const int32_t v_wire_length = PatchGeometry::getMinAreaWireLength(min_area, h_area, h_cutting_rect.getYSpan(), wire_width, manufacture_grid);
    int32_t h_start_x = v_cutting_rect.get_ur_x() - h_wire_length;
    int32_t v_start_y = h_cutting_rect.get_ur_y() - v_wire_length;
    int32_t h_position_num = ((v_cutting_rect.get_ll_x() - h_start_x) / manufacture_grid) + 1;
    int32_t v_position_num = ((h_cutting_rect.get_ll_y() - v_start_y) / manufacture_grid) + 1;

    int32_t initial_sample_step = 1;
    int32_t patch_position_num = 3 * (h_position_num + v_position_num);
    int32_t initial_patch_num = std::max(1, 4 * max_candidate_patch_num);
    while ((patch_position_num + initial_sample_step - 1) / initial_sample_step > initial_patch_num) {
      initial_sample_step *= 2;
    }
    pa_patch_list.reserve(initial_patch_num + 6);

    int32_t zero_cost_patch_num = 0;
    for (int32_t sample_step = initial_sample_step; sample_step >= 1; sample_step /= 2) {
      bool is_initial_sample = (sample_step == initial_sample_step);
      pass_rects.clear();
      std::vector<int32_t> h_x_list = PatchGeometry::getSampleCoordList(h_start_x, v_cutting_rect.get_ll_x(), manufacture_grid, sample_step, is_initial_sample);
      for (int32_t patch_y : {h_cutting_rect.get_ll_y(), v_cutting_rect.get_ll_y(), v_cutting_rect.get_ur_y() - wire_width}) {
        for (int32_t patch_x : h_x_list) {
          PlanarRect h_real_rect = RTUTIL.getEnlargedRect(PlanarCoord(patch_x, patch_y), 0, 0, h_wire_length, wire_width);
          if (RTUTIL.isInside(die.get_real_rect(), h_real_rect)) {
            pass_rects.push_back(h_real_rect);
          }
        }
      }
      std::vector<int32_t> v_y_list = PatchGeometry::getSampleCoordList(v_start_y, h_cutting_rect.get_ll_y(), manufacture_grid, sample_step, is_initial_sample);
      for (int32_t patch_x : {v_cutting_rect.get_ll_x(), h_cutting_rect.get_ll_x(), h_cutting_rect.get_ur_x() - wire_width}) {
        for (int32_t patch_y : v_y_list) {
          PlanarRect v_real_rect = RTUTIL.getEnlargedRect(PlanarCoord(patch_x, patch_y), 0, 0, wire_width, v_wire_length);
          if (RTUTIL.isInside(die.get_real_rect(), v_real_rect)) {
            pass_rects.push_back(v_real_rect);
          }
        }
      }
      std::ranges::sort(pass_rects, cmp_rect);
      pass_rects.erase(std::unique(pass_rects.begin(), pass_rects.end()), pass_rects.end());
      const auto seen_end = seen_rects.end();
      auto seen = seen_rects.begin();
      const size_t seen_count = seen_rects.size();
      for (const auto& rect : pass_rects) {
        seen = std::lower_bound(seen, seen_end, rect, cmp_rect);
        if (seen == seen_end || *seen != rect) {
          pa_patch_list.emplace_back(rect, violation_layer_idx);
        }
      }
      for (size_t patch_idx = seen_count; patch_idx < pa_patch_list.size(); ++patch_idx) {
        PAPatch& pa_patch = pa_patch_list[patch_idx];
        updatePatchCost(pa_box, pa_patch, h_gtl_rect_list);
        if (pa_patch.getTotalCost() == 0) {
          zero_cost_patch_num++;
        }
      }
      if (zero_cost_patch_num >= max_candidate_patch_num || sample_step == 1) {
        break;
      }
      for (size_t patch_idx = seen_count; patch_idx < pa_patch_list.size(); ++patch_idx) {
        seen_rects.push_back(pa_patch_list[patch_idx].get_patch().get_real_rect());
      }
      std::inplace_merge(seen_rects.begin(), seen_rects.begin() + seen_count, seen_rects.end(), cmp_rect);
    }
  }
  return selectCandidatePatchList(pa_box, violation_layer_idx, pa_patch_list);
}

std::vector<PAPatch> PinAccessor::getCompactPatchList(PABox& pa_box, const GTLPolyInt& patch_poly, const std::vector<PAPatch>& candidate_patch_list)
{
  int32_t manufacture_grid = RTDM.getDatabase().get_manufacture_grid();
  PlanarRect& die_rect = RTDM.getDatabase().get_die().get_real_rect();
  int32_t layer_idx = pa_box.get_patch_state().get_curr_patch_violation().get_violation_shape().get_layer_idx();
  RoutingLayer& routing_layer = RTDM.getDatabase().get_routing_layer_list()[layer_idx];
  int32_t min_area = routing_layer.get_min_area();
  int32_t wire_width = routing_layer.get_min_width();
  int32_t max_candidate_patch_num = pa_box.get_pa_iter_param()->get_max_candidate_patch_num();
  if (manufacture_grid <= 0 || wire_width <= 0 || max_candidate_patch_num <= 0) {
    RTLOG.error(Loc::current(), "Invalid compact patch grid, wire width or candidate limit!");
  }
  if (min_area <= static_cast<int64_t>(gtl::area(patch_poly))) {
    return {};
  }
  std::vector<GTLRectInt> h_gtl_rect_list;
  std::vector<GTLRectInt> v_gtl_rect_list;
  gtl::get_rectangles(h_gtl_rect_list, patch_poly, gtl::HORIZONTAL);
  gtl::get_rectangles(v_gtl_rect_list, patch_poly, gtl::VERTICAL);
  PlanarRect h_cutting_rect = PatchGeometry::getCuttingRect(h_gtl_rect_list, Direction::kHorizontal);
  PlanarRect v_cutting_rect = PatchGeometry::getCuttingRect(v_gtl_rect_list, Direction::kVertical);
  int32_t compact_span = 2 * wire_width;
  int32_t h_start_x = h_cutting_rect.get_ll_x() - compact_span + manufacture_grid;
  int32_t h_end_x = h_cutting_rect.get_ur_x() - manufacture_grid;
  int32_t v_start_y = v_cutting_rect.get_ll_y() - compact_span + manufacture_grid;
  int32_t v_end_y = v_cutting_rect.get_ur_y() - manufacture_grid;
  int32_t h_position_num = std::max(0, (h_end_x - h_start_x) / manufacture_grid + 1);
  int32_t v_position_num = std::max(0, (v_end_y - v_start_y) / manufacture_grid + 1);
  int32_t patch_position_num = 2 * (h_position_num + v_position_num);
  int32_t initial_patch_num = 4 * max_candidate_patch_num;
  int32_t initial_sample_step = 1;
  while ((patch_position_num + initial_sample_step - 1) / initial_sample_step > initial_patch_num) {
    initial_sample_step *= 2;
  }
  std::vector<PAPatch> pa_patch_list;
  std::set<PlanarRect, CmpPlanarRectByXASC> patch_rect_set;
  for (const PAPatch& pa_patch : candidate_patch_list) {
    patch_rect_set.insert(pa_patch.get_patch().get_real_rect());
  }
  int32_t zero_cost_patch_num = 0;
  for (int32_t sample_step = initial_sample_step; sample_step >= 1; sample_step /= 2) {
    bool is_initial_sample = sample_step == initial_sample_step;
    size_t patch_begin_idx = pa_patch_list.size();
    for (int32_t patch_x : PatchGeometry::getSampleCoordList(h_start_x, h_end_x, manufacture_grid, sample_step, is_initial_sample)) {
      PlanarRect north_rect(patch_x, h_cutting_rect.get_ur_y() - wire_width, patch_x + compact_span, h_cutting_rect.get_ur_y());
      if (PatchGeometry::enlargeToMinArea(patch_poly, min_area, manufacture_grid, die_rect, Orientation::kNorth, north_rect)
          && patch_rect_set.insert(north_rect).second) {
        pa_patch_list.emplace_back(north_rect, layer_idx);
      }
      PlanarRect south_rect(patch_x, h_cutting_rect.get_ll_y(), patch_x + compact_span, h_cutting_rect.get_ll_y() + wire_width);
      if (PatchGeometry::enlargeToMinArea(patch_poly, min_area, manufacture_grid, die_rect, Orientation::kSouth, south_rect)
          && patch_rect_set.insert(south_rect).second) {
        pa_patch_list.emplace_back(south_rect, layer_idx);
      }
    }
    for (int32_t patch_y : PatchGeometry::getSampleCoordList(v_start_y, v_end_y, manufacture_grid, sample_step, is_initial_sample)) {
      PlanarRect east_rect(v_cutting_rect.get_ur_x() - wire_width, patch_y, v_cutting_rect.get_ur_x(), patch_y + compact_span);
      if (PatchGeometry::enlargeToMinArea(patch_poly, min_area, manufacture_grid, die_rect, Orientation::kEast, east_rect)
          && patch_rect_set.insert(east_rect).second) {
        pa_patch_list.emplace_back(east_rect, layer_idx);
      }
      PlanarRect west_rect(v_cutting_rect.get_ll_x(), patch_y, v_cutting_rect.get_ll_x() + wire_width, patch_y + compact_span);
      if (PatchGeometry::enlargeToMinArea(patch_poly, min_area, manufacture_grid, die_rect, Orientation::kWest, west_rect)
          && patch_rect_set.insert(west_rect).second) {
        pa_patch_list.emplace_back(west_rect, layer_idx);
      }
    }
    for (size_t patch_idx = patch_begin_idx; patch_idx < pa_patch_list.size(); patch_idx++) {
      PAPatch& pa_patch = pa_patch_list[patch_idx];
      updatePatchCost(pa_box, pa_patch, h_gtl_rect_list);
      if (pa_patch.getTotalCost() == 0) {
        zero_cost_patch_num++;
      }
    }
    if (zero_cost_patch_num >= max_candidate_patch_num || sample_step == 1) {
      break;
    }
  }
  return selectCandidatePatchList(pa_box, layer_idx, pa_patch_list);
}

void PinAccessor::updatePatchCost(PABox& pa_box, PAPatch& pa_patch, const std::vector<GTLRectInt>& poly_rect_list)
{
  int32_t curr_net_idx = pa_box.get_patch_state().get_curr_patch_task()->get_net_idx();
  EXTLayerRect& patch = pa_patch.get_patch();
  PlanarRect& patch_rect = patch.get_real_rect();
  Direction layer_direction = RTDM.getDatabase().get_routing_layer_list()[patch.get_layer_idx()].get_prefer_direction();
  patch.set_grid_rect(RTUTIL.getClosedGCellGridRect(patch_rect, RTDM.getDatabase().get_gcell_axis()));
  if (pa_box.hasRoutingNodes(patch.get_layer_idx())) {
    auto& shadow = pa_box.get_layer_shadow_map()[patch.get_layer_idx()];
    const auto& param = *pa_box.get_pa_iter_param();
    pa_patch.set_fixed_rect_cost(shadow.getFixedRectCost(curr_net_idx, patch_rect, param.get_fixed_rect_unit()));
    pa_patch.set_routed_rect_cost(shadow.getRoutedRectCost(curr_net_idx, patch_rect, param.get_routed_rect_unit()));
  } else {
    pa_patch.set_fixed_rect_cost(0);
    pa_patch.set_routed_rect_cost(0);
  }
  pa_patch.set_direction(patch_rect.getRectDirection(layer_direction));
  int64_t overlap_area = 0;
  for (const GTLRectInt& gtl_rect : poly_rect_list) {
    int32_t x_span = std::min(gtl::xh(gtl_rect), patch_rect.get_ur_x()) - std::max(gtl::xl(gtl_rect), patch_rect.get_ll_x());
    int32_t y_span = std::min(gtl::yh(gtl_rect), patch_rect.get_ur_y()) - std::max(gtl::yl(gtl_rect), patch_rect.get_ll_y());
    if (x_span > 0 && y_span > 0) {
      overlap_area += static_cast<int64_t>(x_span) * y_span;
    }
  }
  pa_patch.set_overlap_area(overlap_area);
}

std::vector<PAPatch> PinAccessor::selectCandidatePatchList(PABox& pa_box, int32_t layer_idx, std::vector<PAPatch>& pa_patch_list)
{
  if (pa_patch_list.empty()) {
    return {};
  }
  Direction layer_direction = RTDM.getDatabase().get_routing_layer_list()[layer_idx].get_prefer_direction();
  int32_t max_candidate_patch_num = pa_box.get_pa_iter_param()->get_max_candidate_patch_num();
  std::vector<PAPatch> zero_cost_patch_list;
  zero_cost_patch_list.reserve(pa_patch_list.size());
  for (PAPatch& pa_patch : pa_patch_list) {
    if (pa_patch.getTotalCost() == 0) {
      zero_cost_patch_list.push_back(pa_patch);
    }
  }
  auto cmp_pa_patch
      = [&layer_direction](const PAPatch& first_patch, const PAPatch& second_patch) { return CmpPAPatch()(first_patch, second_patch, layer_direction); };
  if (zero_cost_patch_list.empty()) {
    return {*std::ranges::min_element(pa_patch_list, cmp_pa_patch)};
  }
  std::ranges::sort(zero_cost_patch_list, cmp_pa_patch);
  int32_t patch_size = static_cast<int32_t>(zero_cost_patch_list.size());
  if (patch_size <= max_candidate_patch_num) {
    return zero_cost_patch_list;
  }
  if (max_candidate_patch_num == 1) {
    return {zero_cost_patch_list.front()};
  }
  std::vector<PAPatch> candidate_patch_list;
  candidate_patch_list.reserve(max_candidate_patch_num);
  for (int32_t sample_idx = 0; sample_idx < max_candidate_patch_num; sample_idx++) {
    int32_t candidate_idx = static_cast<int32_t>(static_cast<int64_t>(sample_idx) * (patch_size - 1) / (max_candidate_patch_num - 1));
    candidate_patch_list.push_back(zero_cost_patch_list[candidate_idx]);
  }
  return candidate_patch_list;
}

PinAccessor::PatchViolationCounts PinAccessor::countPatchViolations(PABox& pa_box, const std::vector<Violation>& violations)
{
  PatchViolationCounts counts;
  for (const Violation& violation : violations) {
    const auto type = static_cast<size_t>(violation.get_violation_type());
    if (type >= PatchViolationCounts::kRuleCount) {
      RTLOG.error(Loc::current(), "Invalid patch violation type ", type);
    }
    if (isBoxMinAreaViolation(pa_box, violation)) {
      ++counts.min_area;
    } else {
      ++counts.environment[type];
    }
    if (violation.get_violation_net_set().size() > 1) {
      ++counts.inter_net[type];
    }
  }
  return counts;
}

bool PinAccessor::isPatchImprovement(const PatchViolationCounts& baseline, const PatchViolationCounts& candidate)
{
  if ((baseline.min_area > 0 || candidate.min_area > 0) && candidate.min_area >= baseline.min_area) {
    return false;
  }
  for (size_t i = 0; i < baseline.environment.size(); ++i) {
    if (candidate.environment[i] > baseline.environment[i] || candidate.inter_net[i] > baseline.inter_net[i]) {
      return false;
    }
  }
  return true;
}

void PinAccessor::updateTaskPatch(PABox& pa_box, PAWorkerScratch& scratch)
{
  int32_t curr_net_idx = pa_box.get_patch_state().get_curr_patch_task()->get_net_idx();
  int32_t curr_task_idx = pa_box.get_patch_state().get_curr_patch_task()->get_task_idx();
  std::vector<EXTLayerRect>& routing_patch_list = pa_box.get_curr_result().get_task_result_list()[curr_task_idx].get_patch_list();
  auto& next_patches = pa_box.get_patch_state().get_routing_patch_list();
  if (!std::ranges::equal(routing_patch_list, next_patches, [](const auto& a, const auto& b) {
        return a.get_layer_idx() == b.get_layer_idx() && a.get_real_rect() == b.get_real_rect() && a.get_grid_rect() == b.get_grid_rect();
      })) {
    ++scratch.task_shapes[curr_task_idx].result_version;
  }
  routing_patch_list = next_patches;
  // 新结果添加到graph
  for (EXTLayerRect& routing_patch : routing_patch_list) {
    updateRectToEnvironment(pa_box, ChangeType::kAdd, curr_net_idx, routing_patch, /*is_routing=*/true, /*is_fixed=*/false);
  }
}

void PinAccessor::updateRouteViolationList(PABox& pa_box, PAWorkerScratch& scratch, bool add_history)
{
  std::vector<Violation>& violation_list = pa_box.get_curr_result().get_route_violation_list();
  violation_list.clear();
  std::set<Violation, CmpViolation> violation_set;
  for (Violation new_violation : getRouteViolationList(pa_box, scratch)) {
    if (RTUTIL.isClosedOverlap(pa_box.get_box_rect().get_real_rect(),
                               RTUTIL.getEnlargedRect(new_violation.get_violation_shape().get_real_rect(), RTDM.getViolationPitch(new_violation)))
        && violation_set.insert(new_violation).second) {
      violation_list.push_back(std::move(new_violation));
    }
  }
  if (!add_history)
    return;
  for (Violation& violation : violation_list) {
    addRouteViolationToGraph(pa_box, violation);
  }
}

bool PinAccessor::isAPViaSegment(const Segment<LayerCoord>& segment, const LayerCoord& access_coord)
{
  bool touch_access_point = (segment.get_first() == access_coord || segment.get_second() == access_coord);
  bool via_segment = (segment.get_first().get_planar_coord() == segment.get_second().get_planar_coord()
                      && std::abs(segment.get_first().get_layer_idx() - segment.get_second().get_layer_idx()) == 1);
  return touch_access_point && via_segment;
}

int32_t PinAccessor::getViolationScore(const std::vector<Violation>& violation_list)
{
  int32_t violation_score = 0;
  for (const Violation& violation : violation_list) {
    violation_score += violation.get_violation_type() == ViolationType::kCutEOLSpacing ? 10 : 1;
  }
  return violation_score;
}

void PinAccessor::updateAccessPoint(PABox& pa_box, const std::vector<int32_t>& task_ids)
{
  for (int32_t task_idx : task_ids) {
    PATask* pa_task = &pa_box.get_pa_task_list()[task_idx];
    AccessPoint* selected_access_point = pa_task->get_selected_access_point();
    if (selected_access_point == nullptr) {
      RTLOG.error(Loc::current(), "The PA task has no selected access point when updating the result!");
      continue;
    }
    LayerCoord access_coord = selected_access_point->getRealLayerCoord();
    AccessPoint access_point(pa_task->get_pa_pin()->get_pin_idx(), access_coord);
    access_point.set_init_cost(selected_access_point->get_init_cost());
    access_point.set_landing_tier(selected_access_point->get_landing_tier());
    if (!selected_access_point->get_candidate_via_list().empty()) {
      access_point.set_candidate_via_list({*std::ranges::min_element(selected_access_point->get_candidate_via_list(), {}, candidateViaRank)});
    }

    PATaskResult& task_result = pa_box.get_curr_result().get_task_result_list()[task_idx];
    for (const Segment<LayerCoord>& segment : task_result.get_segment_list()) {
      if (isAPViaSegment(segment, access_coord) && segment.hasValidViaMaster()) {
        access_point.set_candidate_via_list({segment.get_via_master_idx()});
        break;
      }
    }
    task_result.set_access_point(access_point);
  }
}

void PinAccessor::updateBestResult(PABox& pa_box, bool require_improvement)
{
  PABoxResult& curr_result = pa_box.get_curr_result();
  PABoxResult& best_result = pa_box.get_best_result();
  if (best_result.get_valid()) {
    const int32_t best_score = getViolationScore(best_result.get_route_violation_list());
    const int32_t curr_score = getViolationScore(curr_result.get_route_violation_list());
    const auto total_init_cost = [](PABoxResult& result) {
      double cost = 0.0;
      for (auto& task_result : result.get_task_result_list()) {
        cost += task_result.get_access_point().get_init_cost();
      }
      return cost;
    };
    if (best_score < curr_score || (best_score == curr_score && (require_improvement || total_init_cost(curr_result) > total_init_cost(best_result)))) {
      return;
    }
  }
  best_result = curr_result;
  best_result.set_valid(true);
}

void PinAccessor::updateTaskSchedule(PABox& pa_box, std::vector<int32_t>& routing_task_list, int32_t routing_rounds)
{
  int32_t max_routed_times = pa_box.get_pa_iter_param()->get_max_routed_times();

  std::vector<bool> visited_task_list(pa_box.get_pa_task_list().size(), false);
  std::vector<int32_t> new_routing_task_list;
  for (Violation& violation : pa_box.get_curr_result().get_route_violation_list()) {
    EXTLayerRect& violation_shape = violation.get_violation_shape();
    PlanarRect enlarged_rect = RTUTIL.getEnlargedRect(violation_shape.get_real_rect(), RTDM.getViolationPitch(violation));
    if (!RTUTIL.isClosedOverlap(pa_box.get_box_rect().get_real_rect(), enlarged_rect)) {
      continue;
    }
    for (int32_t task_idx : pa_box.get_task_order_list()) {
      PATask* pa_task = &pa_box.get_pa_task_list()[task_idx];
      if (visited_task_list[task_idx] || pa_task->get_routed_times() >= max_routed_times
          || !RTUTIL.exist(violation.get_violation_net_set(), pa_task->get_net_idx())) {
        continue;
      }
      bool result_overlap = false;
      for (Segment<LayerCoord>& segment : pa_box.get_curr_result().get_task_result_list()[pa_task->get_task_idx()].get_segment_list()) {
        for (NetShape& net_shape : RTDM.getNetDetailedShapeList(pa_task->get_net_idx(), segment)) {
          if (violation_shape.get_layer_idx() == net_shape.get_layer_idx() && RTUTIL.isClosedOverlap(enlarged_rect, net_shape.get_rect())) {
            result_overlap = true;
            break;
          }
        }
        if (result_overlap) {
          break;
        }
      }
      bool patch_overlap = false;
      for (EXTLayerRect& patch : pa_box.get_curr_result().get_task_result_list()[pa_task->get_task_idx()].get_patch_list()) {
        if (violation_shape.get_layer_idx() == patch.get_layer_idx() && RTUTIL.isClosedOverlap(enlarged_rect, patch.get_real_rect())) {
          patch_overlap = true;
          break;
        }
      }
      if (!result_overlap && !patch_overlap) {
        continue;
      }
      visited_task_list[task_idx] = true;
      new_routing_task_list.push_back(task_idx);
    }
  }
  routing_task_list = new_routing_task_list;

  std::vector<int32_t> new_task_order_list;
  for (int32_t task_idx : pa_box.get_task_order_list()) {
    if (!visited_task_list[task_idx]) {
      new_task_order_list.push_back(task_idx);
    }
  }
  new_task_order_list.insert(new_task_order_list.end(), routing_task_list.begin(), routing_task_list.end());
  if (routing_rounds % 2 == 1) {
    std::reverse(new_task_order_list.begin(), new_task_order_list.end());
  }
  pa_box.get_task_order_list() = std::move(new_task_order_list);
}

void PinAccessor::selectBestResult(PABox& pa_box)
{
  if (!pa_box.get_best_result().get_valid()) {
    RTLOG.error(Loc::current(), "The PA box has no best result!");
  }
  pa_box.get_curr_result() = std::move(pa_box.get_best_result());
  pa_box.get_best_result().set_valid(false);
}

void PinAccessor::uploadPABoxResult(PAModel& pa_model, PABox& pa_box)
{
  auto& tasks = pa_box.get_pa_task_list();
  std::vector<PAOwnedPinEntry<Segment<LayerCoord>>> results;
  std::vector<PAOwnedPinEntry<EXTLayerRect>> patches;
  results.reserve(tasks.size());
  patches.reserve(tasks.size());
  for (auto& task : tasks) {
    const int32_t net_idx = task.get_net_idx();
    auto& pin = *task.get_pa_pin();
    const int32_t pin_idx = pin.get_pin_idx();
    auto& task_result = pa_box.get_curr_result().get_task_result_list()[task.get_task_idx()];
    results.push_back({net_idx, pin_idx, std::move(task_result.get_segment_list())});
    patches.push_back({net_idx, pin_idx, std::move(task_result.get_patch_list())});
    const auto& selected = task_result.get_access_point();
    if (pa_box.get_initial_routing()) {
      pin.set_needs_boundary_recovery(needsBoundaryRecovery(pin, selected, pa_box.get_box_rect().get_real_rect()));
    } else if (pa_box.get_dirty()) {
      pin.set_needs_boundary_recovery(false);
    }
    pin.set_access_point(selected);
    pa_model.markNetDirtySinceBest(net_idx);
  }
  pa_box.get_own_results().upsertBatch(std::move(results));
  pa_box.get_own_patches().upsertBatch(std::move(patches));
  pa_box.get_route_violation_list() = std::move(pa_box.get_curr_result().get_route_violation_list());
}

void PinAccessor::freePABox(PABox& pa_box)
{
  pa_box.get_route_state().release();
  std::vector<PATask>().swap(pa_box.get_pa_task_list());
  std::vector<int32_t>().swap(pa_box.get_task_order_list());

  pa_box.get_fixed_geometry() = PAFixedGeometry();
  pa_box.get_net_access_point_map().clear();
  pa_box.get_net_pin_env_result_map().clear();
  pa_box.get_net_pin_env_patch_map().clear();
  std::vector<ScaleGrid>().swap(pa_box.get_box_track_axis().get_x_grid_list());
  std::vector<ScaleGrid>().swap(pa_box.get_box_track_axis().get_y_grid_list());
  pa_box.get_layer_node_map().clear();
  pa_box.detachNodeStorage();
  pa_box.get_layer_shadow_map().clear();
  pa_box.get_layer_axis_list().clear();
  pa_box.get_curr_result() = PABoxResult();
  pa_box.get_best_result() = PABoxResult();
  pa_box.get_patch_state().release();
}

void PinAccessor::updatePAModel(PAModel& pa_model)
{
  auto& boxes = pa_model.get_pa_box_map();
  auto& nets = pa_model.get_pa_net_list();
  auto& results = pa_model.get_net_pin_access_results();
  auto& patches = pa_model.get_net_pin_access_patches();
  std::atomic<bool> invalid_owner{false};
#pragma omp parallel for collapse(2) schedule(dynamic, 32)
  for (int32_t x = 0; x < boxes.get_x_size(); ++x) {
    for (int32_t y = 0; y < boxes.get_y_size(); ++y) {
      auto& box = boxes[x][y];
      for (auto& [net_idx, pin_idx, segments] : box.get_own_results()) {
        PAPin& pin = nets[net_idx].get_pa_pin_list()[pin_idx];
        auto& result = results[net_idx][pin_idx];
        if (pin.get_owner_pa_box_id() != box.get_pa_box_id() || !result.empty() || pin.has_empty_access_result()) {
          invalid_owner.store(true, std::memory_order_relaxed);
          continue;
        }
        pin.set_has_empty_access_result(segments.empty());
        result = std::move(segments);
      }
      for (auto& [net_idx, pin_idx, pin_patches] : box.get_own_patches()) {
        PAPin& pin = nets[net_idx].get_pa_pin_list()[pin_idx];
        if (pin.get_owner_pa_box_id() != box.get_pa_box_id() || pin.has_access_patch_entry()) {
          invalid_owner.store(true, std::memory_order_relaxed);
          continue;
        }
        pin.set_has_access_patch_entry(true);
        patches[net_idx][pin_idx] = std::move(pin_patches);
      }
      box.get_environment_projection().reset();
      box.get_own_results().release();
      box.get_own_patches().release();
      std::vector<Violation>().swap(box.get_route_violation_list());
    }
  }
  if (invalid_owner.load(std::memory_order_relaxed)) {
    RTLOG.error(Loc::current(), "A PA result or patch has an invalid or duplicate owner box!");
  }
}

void PinAccessor::updateViolation(PAModel& pa_model)
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  GridMap<PABox>& pa_box_map = pa_model.get_pa_box_map();
  GridMap<bool> dirty_box_map(pa_box_map.get_x_size(), pa_box_map.get_y_size(), false);
  int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
  size_t routed_box_num = 0;
  for (int32_t x = 0; x < pa_box_map.get_x_size(); x++) {
    for (int32_t y = 0; y < pa_box_map.get_y_size(); y++) {
      PABox& pa_box = pa_box_map[x][y];
      if (!pa_box.get_dirty()) {
        continue;
      }
      routed_box_num++;
      auto box_rect = getPABoxIndexRect(pa_model, RTUTIL.getEnlargedRect(pa_box.get_box_rect().get_real_rect(), detection_distance));
      if (box_rect) {
        for (int32_t box_x = box_rect->get_ll_x(); box_x <= box_rect->get_ur_x(); box_x++) {
          for (int32_t box_y = box_rect->get_ll_y(); box_y <= box_rect->get_ur_y(); box_y++) {
            dirty_box_map[box_x][box_y] = true;
          }
        }
      }
    }
  }
  std::vector<PABoxId> dirty_box_id_list;
  for (int32_t x = 0; x < pa_box_map.get_x_size(); x++) {
    for (int32_t y = 0; y < pa_box_map.get_y_size(); y++) {
      if (dirty_box_map[x][y]) {
        dirty_box_id_list.emplace_back(x, y);
      }
    }
  }
  RTLOG.info(Loc::current(), "Checking ", dirty_box_id_list.size(), " dirty boxes from ", routed_box_num, " routed boxes");

  size_t total_box_num = static_cast<size_t>(pa_box_map.get_x_size()) * pa_box_map.get_y_size();
  if (dirty_box_id_list.size() * 4 >= total_box_num) {
    RTLOG.info(Loc::current(), "Dirty box ratio reached 25%, using full DRC");
    std::set<Violation, CmpViolation> violation_set;
    std::vector<Violation> violation_list = getFullRouteViolationList(pa_model);
    violation_set.insert(violation_list.begin(), violation_list.end());
    pa_model.get_route_violation_list().assign(violation_set.begin(), violation_set.end());
    RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
    return;
  }

  buildPAEnvironment(pa_model, dirty_box_id_list, {});
  std::vector<std::vector<Violation>> violation_list_list(dirty_box_id_list.size());
#pragma omp parallel for schedule(dynamic, 1)
  for (size_t i = 0; i < dirty_box_id_list.size(); i++) {
    PABoxId& pa_box_id = dirty_box_id_list[i];
    PABox& pa_box = pa_box_map[pa_box_id.get_x()][pa_box_id.get_y()];
    violation_list_list[i] = getDirtyRouteViolationList(pa_model, pa_box);
  }
  std::set<Violation, CmpViolation> violation_set;
  for (std::vector<Violation>& violation_list : violation_list_list) {
    violation_set.insert(violation_list.begin(), violation_list.end());
  }
  pa_model.get_route_violation_list().assign(violation_set.begin(), violation_set.end());
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void PinAccessor::updateBestResult(PAModel& pa_model)
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  auto& best_access_results = pa_model.get_best_net_pin_access_results();
  const auto& access_results = pa_model.get_net_pin_access_results();
  auto& best_access_patches = pa_model.get_best_net_pin_access_patches();
  const auto& access_patches = pa_model.get_net_pin_access_patches();
  std::vector<Violation>& best_route_violation_list = pa_model.get_best_route_violation_list();

  int32_t curr_violation_score = getViolationScore(pa_model.get_route_violation_list());
  if (pa_model.get_best_result_valid() && getViolationScore(best_route_violation_list) < curr_violation_score) {
    return;
  }
  const bool best_valid = pa_model.get_best_result_valid();
  auto& pa_net_list = pa_model.get_pa_net_list();
#pragma omp parallel for schedule(dynamic, 256)
  for (size_t net_idx = 0; net_idx < pa_net_list.size(); net_idx++) {
    if (best_valid && !pa_model.isNetDirtySinceBest(net_idx)) {
      continue;
    }
    best_access_results[net_idx] = access_results[net_idx];
    best_access_patches[net_idx] = access_patches[net_idx];
    for (PAPin& pa_pin : pa_net_list[net_idx].get_pa_pin_list()) {
      pa_pin.set_has_best_empty_access_result(pa_pin.has_empty_access_result());
      pa_pin.set_has_best_access_patch_entry(pa_pin.has_access_patch_entry());
      pa_pin.set_best_access_point(pa_pin.get_access_point());
    }
    pa_model.clearNetDirtySinceBest(net_idx);
  }
  best_route_violation_list = pa_model.get_route_violation_list();
  pa_model.set_best_result_valid(true);

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

bool PinAccessor::stopIteration(PAModel& pa_model, std::vector<PAIterParam>& pa_iter_param_list)
{
  if (pa_model.get_iter() != static_cast<int32_t>(pa_iter_param_list.size()) && pa_model.get_route_violation_list().empty()) {
    if (pa_model.get_iter() == 1 && pa_iter_param_list.size() > 1 && pa_iter_param_list[1].get_offset() != pa_iter_param_list[0].get_offset()) {
      for (PANet& net : pa_model.get_pa_net_list()) {
        if (std::ranges::any_of(net.get_pa_pin_list(), &PAPin::needs_boundary_recovery)) {
          return false;
        }
      }
    }
    RTLOG.info(Loc::current(), "***** Iteration stopped early *****");
    return true;
  }
  return false;
}

void PinAccessor::selectBestResult(PAModel& pa_model)
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  if (!pa_model.get_best_result_valid()) {
    RTLOG.error(Loc::current(), "The PA model has no best result!");
  }
  pa_model.set_best_result_valid(false);
  pa_model.set_iter(pa_model.get_iter() + 1);
  auto& previous_results = pa_model.get_best_net_pin_access_results();
  auto& previous_patches = pa_model.get_best_net_pin_access_patches();
  pa_model.get_net_pin_access_results().swap(previous_results);
  pa_model.get_net_pin_access_patches().swap(previous_patches);
  pa_model.get_route_violation_list() = std::move(pa_model.get_best_route_violation_list());
  auto& pa_net_list = pa_model.get_pa_net_list();
#pragma omp parallel for schedule(dynamic, 256)
  for (size_t net_idx = 0; net_idx < pa_net_list.size(); ++net_idx) {
    std::vector<std::vector<Segment<LayerCoord>>>().swap(previous_results[net_idx]);
    std::vector<std::vector<EXTLayerRect>>().swap(previous_patches[net_idx]);
    for (PAPin& pa_pin : pa_net_list[net_idx].get_pa_pin_list()) {
      pa_pin.set_has_empty_access_result(pa_pin.has_best_empty_access_result());
      pa_pin.set_has_access_patch_entry(pa_pin.has_best_access_patch_entry());
      pa_pin.set_access_point(pa_pin.get_best_access_point());
    }
  }
  PAModel::NetPinAccessResults().swap(previous_results);
  PAModel::NetPinAccessPatches().swap(previous_patches);
  updateSummary(pa_model);
  printSummary(pa_model);
  outputNetCSV(pa_model);
  outputViolationCSV(pa_model);

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

namespace {

BGRectInt getMacroSearchBounds(const PlanarRect& rect, int32_t x_margin, int32_t y_margin)
{
  const auto clamp_coord = [](int64_t coord) { return static_cast<int32_t>(std::clamp<int64_t>(coord, INT32_MIN, INT32_MAX)); };
  return RTUTIL.convertToBGRectInt(PlanarRect(clamp_coord(int64_t{rect.get_ll_x()} - x_margin), clamp_coord(int64_t{rect.get_ll_y()} - y_margin),
                                              clamp_coord(int64_t{rect.get_ur_x()} + x_margin), clamp_coord(int64_t{rect.get_ur_y()} + y_margin)));
}

}  // namespace

std::vector<PinAccessor::MacroObsRTree> PinAccessor::buildMacroObsRTreeList()
{
  const auto& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  std::vector<MacroObsRTree> trees(routing_layer_list.size());
  const auto& macro_obs_list = RTDM.getDatabase().get_macro_obs_list();
  if (macro_obs_list.empty()) {
    return trees;
  }
  std::vector<int32_t> layer_max_spacing(routing_layer_list.size());
  for (size_t i = 0; i < routing_layer_list.size(); ++i) {
    const RoutingLayer& layer = routing_layer_list[i];
    const auto& table = layer.get_prl_spacing_table();
    const auto& spacing_map = table.get_width_parallel_length_map();
    int32_t max_spacing = std::max(layer.get_eol_spacing(), layer.get_eol_within());
    for (size_t row = 0; row < table.get_width_list().size(); ++row) {
      max_spacing = std::max(max_spacing, spacing_map[row].back());
    }
    layer_max_spacing[i] = max_spacing;
  }
  std::vector<std::vector<MacroObsRTree::value_type>> layer_values(routing_layer_list.size());
  for (const auto& macro : macro_obs_list) {
    for (const auto& layer : macro.obs_layer_list) {
      if (layer.is_routing) {
        const int32_t spacing = std::max(layer.min_spacing, layer_max_spacing[layer.layer_idx]);
        const int32_t margin = std::max(0, spacing);
        auto bounds = getMacroSearchBounds(layer.bounding_box, margin, margin);
        layer_values[layer.layer_idx].emplace_back(bounds, std::make_pair(&layer, spacing));
      }
    }
  }
#pragma omp parallel for schedule(dynamic)
  for (size_t i = 0; i < trees.size(); ++i) {
    const auto& values = layer_values[i];
    trees[i] = MacroObsRTree(values.begin(), values.end());
  }
  return trees;
}

std::vector<AccessPoint> PinAccessor::getViaLegalOnTrackAccessPoints(PAModel& model, int32_t net, const PAPin& pin, const AccessPoint& primary,
                                                                     const BoundingBox& bounds)
{
  const int layer = primary.get_layer_idx();
  const auto found = _selected_via_master_list_map.find(layer);
  if ((!pin.get_is_core() && !pin.get_is_macro()) || found == _selected_via_master_list_map.end())
    return {};
  std::vector<EXTLayerRect> shapes;
  for (const auto& shape : pin.get_routing_shape_list())
    if (shape.get_layer_idx() == layer)
      shapes.push_back(shape);
  if (shapes.empty())
    return {};
  const auto& axis = RTDM.getDatabase().get_gcell_axis();
  const auto& config = RTDM.getConfig();
  const int32_t primary_lb_x = RTUTIL.getGCellGridLB(primary.get_real_x(), axis.get_x_grid_list());
  const int32_t primary_lb_y = RTUTIL.getGCellGridLB(primary.get_real_y(), axis.get_y_grid_list());
  APGeometryCache cache;
  std::vector<AccessPoint> choices;
  std::set<PlanarCoord, CmpPlanarCoordByXASC> seen{primary.get_real_coord()};
  for (auto tier : {PALandingTier::kEnclosureInPin, PALandingTier::kCutInPin}) {
    std::vector<PALegalShape> legal;
    for (auto* via : found->second) {
      const int other
          = via->get_below_enclosure().get_layer_idx() == layer ? via->get_above_enclosure().get_layer_idx() : via->get_below_enclosure().get_layer_idx();
      if (other < config.bottom_routing_layer_idx || other > config.top_routing_layer_idx)
        continue;
      auto regions = getPlanarLegalShapeList(net, shapes, via, PALandingMode::kViaMaster, &cache, tier, pin.get_is_core() ? &pin.get_inst_bbox() : nullptr);
      legal.insert(legal.end(), regions.begin(), regions.end());
    }
    for (auto& ap : getAccessPointList(model, net, pin.get_pin_idx(), legal, PALandingMode::kViaMaster, true)) {
      if (!inPrimaryGCell(ap.get_real_coord(), axis, bounds, primary.get_grid_coord(), primary_lb_x, primary_lb_y) || ap.get_candidate_via_list().empty()
          || !seen.insert(ap.get_real_coord()).second)
        continue;
      // DR stores one required master at each terminal.
      const auto best = *std::ranges::min_element(ap.get_candidate_via_list(), {}, candidateViaRank);
      ap.set_candidate_via_list({best});
      ap.set_grid_coord(primary.get_grid_coord());
      choices.push_back(std::move(ap));
    }
  }
  return choices;
}

void PinAccessor::tagConflictRisk(PAModel& model)
{
  auto& nets = model.get_pa_net_list();
  for (auto& net : nets)
    for (auto& pin : net.get_pa_pin_list()) {
      pin.set_pa_conflict_risk((pin.get_is_core() || pin.get_is_macro()) && pin.get_access_point().get_landing_tier() == PALandingTier::kUncertifiedFallback);
    }
  for (const auto& violation : model.get_route_violation_list()) {
    const auto pitch = RTDM.getViolationPitch(violation);
    const auto& marker = violation.get_violation_shape().get_real_rect();
    for (auto net : violation.get_violation_net_set()) {
      if (net < 0 || size_t(net) >= nets.size())
        continue;
      for (auto& pin : nets[net].get_pa_pin_list()) {
        if ((!pin.get_is_core() && !pin.get_is_macro()) || pin.get_pa_conflict_risk())
          continue;
        const auto& pt = pin.get_access_point().get_real_coord();
        std::vector<PlanarRect> shapes;
        for (const auto& shape : pin.get_routing_shape_list())
          shapes.push_back(shape.get_real_rect());
        if (nearPinAccess(marker, {pt, pt}, pitch) || (!shapes.empty() && nearPinAccess(marker, RTUTIL.getBoundingBox(shapes), pitch)))
          pin.set_pa_conflict_risk(true);
      }
    }
  }
}

void PinAccessor::uploadAccessPoint(PAModel& pa_model)
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  const Config& config = RTDM.getConfig();
  tagConflictRisk(pa_model);
  size_t early_multi_ap_pin_count = 0;
  size_t early_alternate_ap_count = 0;
  size_t multi_ap_pin_count = 0;
  size_t alternate_ap_count = 0;
  struct MultiAPWorkItem
  {
    int32_t net_idx;
    const BoundingBox* bounding_box;
    const PAPin* pa_pin;
    Pin* origin_pin;
  };
  const ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  auto& pa_nets = pa_model.get_pa_net_list();
  const auto eligible = [&](PAPin& pin) {
    const AccessPoint& ap = pin.get_access_point();
    const int32_t layer = ap.get_layer_idx();
    return !pin.get_is_pad() && (layer >= config.bottom_routing_layer_idx ? layer <= config.top_routing_layer_idx : pin.get_is_core() && layer >= 0);
  };
  enum class UploadError
  {
    kNone,
    kNetIndex,
    kAccessPoint,
    kPinIndex
  };
  UploadError first_error = UploadError::kNone;
  size_t error_net = pa_nets.size();
  int32_t error_pin = -1;
  const auto record_error = [&](UploadError error, size_t net, int32_t pin = -1) {
#pragma omp critical(pa_upload_error)
    {
      if (net < error_net) {
        first_error = error;
        error_net = net;
        error_pin = pin;
      }
    }
  };
  std::vector<size_t> item_offsets(pa_nets.size() + 1);
#pragma omp parallel
  {
    std::vector<PlanarCoord> coord_list;
#pragma omp for schedule(static)
    for (size_t i = 0; i < pa_nets.size(); ++i) {
      PANet& pa_net = pa_nets[i];
      Net* origin_net = pa_net.get_origin_net();
      if (origin_net->get_net_idx() != pa_net.get_net_idx()) {
        record_error(UploadError::kNetIndex, i);
        continue;
      }
      auto& pins = pa_net.get_pa_pin_list();
      coord_list.clear();
      for (PAPin& pin : pins) {
        const auto& coord = pin.get_access_point().get_real_coord();
        if (coord == PlanarCoord(-1, -1)) {
          record_error(UploadError::kAccessPoint, i, pin.get_pin_idx());
          break;
        }
        coord_list.push_back(coord);
      }
      if (coord_list.size() != pins.size()) {
        continue;
      }
      BoundingBox& bounding_box = pa_net.get_bounding_box();
      bounding_box.set_real_rect(RTUTIL.getBoundingBox(coord_list));
      bounding_box.set_grid_rect(RTUTIL.getOpenGCellGridRect(bounding_box.get_real_rect(), gcell_axis));
      origin_net->set_bounding_box(bounding_box);
      size_t count = 0;
      for (PAPin& pin : pins) {
        auto& origin_pins = origin_net->get_pin_list();
        const int32_t pin_idx = pin.get_pin_idx();
        if (pin_idx < 0 || static_cast<size_t>(pin_idx) >= origin_pins.size() || origin_pins[pin_idx].get_pin_idx() != pin_idx) {
          record_error(UploadError::kPinIndex, i);
          break;
        }
        Pin& origin_pin = origin_pins[pin_idx];
        AccessPoint& ap = pin.get_access_point();
        ap.set_grid_coord(RTUTIL.getGCellGridCoordByBBox(ap.get_real_coord(), gcell_axis, bounding_box));
        origin_pin.set_access_point(ap);
        origin_pin.set_pa_conflict_risk(pin.get_pa_conflict_risk());
        origin_pin.get_conflict_candidate_access_point_list().clear();
        if (eligible(pin)) {
          ++count;
        } else {
          origin_pin.get_candidate_access_point_list().clear();
          origin_pin.set_early_candidate_access_point_count(0);
        }
      }
      item_offsets[i + 1] = count;
    }
  }
  switch (first_error) {
    case UploadError::kNetIndex:
      RTLOG.error(Loc::current(), "The net idx is not equal!");
      break;
    case UploadError::kAccessPoint:
      RTLOG.error(Loc::current(), "The access_point is invalid! net_idx: ", pa_nets[error_net].get_net_idx(), " pin_idx: ", error_pin);
      break;
    case UploadError::kPinIndex:
      RTLOG.error(Loc::current(), "The pin idx is not equal!");
      break;
    case UploadError::kNone:
      break;
  }

  std::partial_sum(item_offsets.begin(), item_offsets.end(), item_offsets.begin());
  std::vector<MultiAPWorkItem> work_items(item_offsets.back());
#pragma omp parallel for schedule(static)
  for (size_t i = 0; i < pa_nets.size(); ++i) {
    auto& pa_net = pa_nets[i];
    auto& origin_pins = pa_net.get_origin_net()->get_pin_list();
    size_t next = item_offsets[i];
    for (PAPin& pin : pa_net.get_pa_pin_list()) {
      if (eligible(pin)) {
        work_items[next++] = {pa_net.get_net_idx(), &pa_net.get_bounding_box(), &pin, &origin_pins[pin.get_pin_idx()]};
      }
    }
  }

  if (!work_items.empty()) {
    const auto& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
    const auto& die = RTDM.getDatabase().get_die();

#pragma omp parallel for schedule(dynamic, 64) reduction(+ : early_multi_ap_pin_count, early_alternate_ap_count, multi_ap_pin_count, alternate_ap_count)
    for (size_t i = 0; i < work_items.size(); ++i) {
      const auto& [net_idx, bounding_box, pa_pin, origin_pin] = work_items[i];
      const AccessPoint& primary_ap = origin_pin->get_access_point();
      const int32_t primary_lb_x = RTUTIL.getGCellGridLB(primary_ap.get_real_x(), gcell_axis.get_x_grid_list());
      const int32_t primary_lb_y = RTUTIL.getGCellGridLB(primary_ap.get_real_y(), gcell_axis.get_y_grid_list());
      std::vector<AccessPoint> early_candidates, off_track;
      for (const AccessPoint& candidate : pa_pin->get_access_point_list()) {
        if (candidate.get_landing_tier() == PALandingTier::kUncertifiedFallback || candidate.get_layer_idx() != primary_ap.get_layer_idx()
            || candidate.get_real_coord() == primary_ap.get_real_coord()
            || !inPrimaryGCell(candidate.get_real_coord(), gcell_axis, *bounding_box, primary_ap.get_grid_coord(), primary_lb_x, primary_lb_y)) {
          continue;
        }
        early_candidates.push_back(candidate);
        if (!RTDM.filterAccessPointVias(net_idx, early_candidates.back(), pa_pin->get_is_core())) {
          early_candidates.pop_back();
          continue;
        }
        if (early_candidates.back().get_candidate_via_list().size() > 1) {
          auto& vias = early_candidates.back().get_candidate_via_list();
          const auto best = *std::ranges::min_element(vias, {}, candidateViaRank);
          vias = {best};
        }
        early_candidates.back().set_grid_coord(primary_ap.get_grid_coord());
        if (candidate.get_init_cost() > 0) {
          if (pa_pin->get_is_core() && !early_candidates.back().get_candidate_via_list().empty()) {
            off_track.push_back(std::move(early_candidates.back()));
          }
          early_candidates.pop_back();
        }
      }

      const int32_t layer_idx = primary_ap.get_layer_idx();
      std::vector<AccessPoint> clean_candidates;
      if (layer_idx >= config.bottom_routing_layer_idx && layer_idx <= config.top_routing_layer_idx && layer_idx >= 0
          && static_cast<size_t>(layer_idx) < routing_layer_list.size()
          && !accessPointRequiresNonDefaultVia(primary_ap, config.bottom_routing_layer_idx, config.top_routing_layer_idx)) {
        const int32_t half_min_width = routing_layer_list[static_cast<size_t>(layer_idx)].get_min_width() / 2;
        PlanarRect die_valid_rect = die.get_real_rect();
        if (RTUTIL.hasShrinkedRect(die_valid_rect, half_min_width)) {
          die_valid_rect = RTUTIL.getShrinkedRect(die_valid_rect, half_min_width);
        }
        clean_candidates = getWireLegalOnTrackAccessPoints(net_idx, *pa_pin, primary_ap, *bounding_box, primary_lb_x, primary_lb_y, die_valid_rect);
      }
      const bool below_routing = layer_idx < config.bottom_routing_layer_idx;
      const bool needs_expansion = pa_pin->get_pa_conflict_risk() || primary_ap.get_init_cost() > 0.0;
      const auto strict = [](const AccessPoint& ap) { return ap.get_landing_tier() == PALandingTier::kEnclosureInPin; };
      const bool reuse = below_routing && !needs_expansion && primary_ap.get_init_cost() == 0.0 && std::ranges::count_if(early_candidates, strict) >= 2;
      std::vector<AccessPoint> expanded;
      if ((pa_pin->get_is_core() || pa_pin->get_is_macro()) && (below_routing || needs_expansion) && !reuse)
        expanded = getViaLegalOnTrackAccessPoints(pa_model, net_idx, *pa_pin, primary_ap, *bounding_box);
      const auto& via_candidates = reuse ? early_candidates : expanded;
      // The selector always includes the primary at index zero. Below the routing
      // range the complete normal list must be enclosure-contained.
      std::vector<AccessPoint> filtered;
      const auto& normal = below_routing ? via_candidates : early_candidates;
      const bool filter = below_routing && (!strict(primary_ap) || !std::ranges::all_of(normal, strict));
      if (filter && strict(primary_ap))
        std::ranges::copy_if(normal, std::back_inserter(filtered), strict);
      auto tiered = selectTieredOnTrackCandidateAccessPoints(primary_ap, filter ? filtered : normal, clean_candidates, 4, config.bottom_routing_layer_idx,
                                                             config.top_routing_layer_idx);
      const auto conflict_only = [&](const AccessPoint& candidate) {
        return !strict(candidate) || std::ranges::none_of(tiered.candidates, [&](const AccessPoint& ap) {
          return ap.get_real_coord() == candidate.get_real_coord() && ap.get_candidate_via_list() == candidate.get_candidate_via_list();
        });
      };
      if (!off_track.empty() || (!via_candidates.empty() && (needs_expansion || std::ranges::any_of(via_candidates, conflict_only)))) {
        std::vector<AccessPoint> conflict{primary_ap};
        appendOnTrackAlternates(primary_ap, via_candidates, 7, config.bottom_routing_layer_idx, config.top_routing_layer_idx, false, conflict);
        // Off-track candidates remain dormant until this pin has a conflict.
        while (conflict.size() < 7 && !off_track.empty()) {
          const auto distance = [&](const AccessPoint& ap) {
            int64_t nearest = INT64_MAX;
            for (const auto& chosen : conflict) {
              nearest = std::min(nearest, std::abs(int64_t{ap.get_real_x()} - chosen.get_real_x()) + std::abs(int64_t{ap.get_real_y()} - chosen.get_real_y()));
            }
            return nearest;
          };
          auto pick = std::ranges::max_element(off_track, {}, distance);
          if (distance(*pick) == 0)
            break;
          conflict.push_back(std::move(*pick));
          off_track.erase(pick);
        }
        if (conflict.size() > 1)
          origin_pin->set_conflict_candidate_access_point_list(std::move(conflict));
      }
      origin_pin->set_early_candidate_access_point_count(tiered.early_count);
      if (tiered.early_count >= 2) {
        ++early_multi_ap_pin_count;
        early_alternate_ap_count += tiered.early_count - 1;
      }
      if (!tiered.candidates.empty()) {
        ++multi_ap_pin_count;
        alternate_ap_count += tiered.candidates.size() - 1;
      }
      origin_pin->get_candidate_access_point_list() = std::move(tiered.candidates);
    }
  }
  RTDM.rebuildAccessPointRTree();
  RTLOG.info(Loc::current(), "DR Tier 1 multi-AP candidates for ", early_multi_ap_pin_count, " pins, with ", early_alternate_ap_count,
             " alternate access points");
  RTLOG.info(Loc::current(), "DR multi-AP candidates for ", multi_ap_pin_count, " pins, with ", alternate_ap_count, " alternate access points");
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

std::vector<AccessPoint> PinAccessor::getWireLegalOnTrackAccessPoints(int32_t net_idx, const PAPin& pa_pin, const AccessPoint& primary_ap,
                                                                      const BoundingBox& bounding_box, int32_t primary_lb_x, int32_t primary_lb_y,
                                                                      const PlanarRect& die_valid_rect)
{
  if (!pa_pin.get_is_core() && !pa_pin.get_is_macro()) {
    return {};
  }
  const auto& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  const int32_t curr_layer_idx = primary_ap.get_layer_idx();
  const int32_t manufacture_grid = RTDM.getDatabase().get_manufacture_grid();
  if (curr_layer_idx < 0 || curr_layer_idx >= static_cast<int32_t>(routing_layer_list.size()) || manufacture_grid <= 0) {
    return {};
  }

  std::vector<PlanarRect> origin_pin_shape_list;
  for (const auto& shape : pa_pin.get_routing_shape_list()) {
    if (shape.get_layer_idx() == curr_layer_idx) {
      origin_pin_shape_list.push_back(shape.get_real_rect());
    }
  }
  if (origin_pin_shape_list.empty()) {
    return {};
  }
  const RoutingLayer& curr_layer = routing_layer_list[curr_layer_idx];
  const int32_t half_min_width = curr_layer.get_min_width() / 2;
  auto legal_rect_list = RTUTIL.getClosedShrinkedRectListByBoost(origin_pin_shape_list, half_min_width, half_min_width, half_min_width, half_min_width);
  if (legal_rect_list.empty()) {
    return {};
  }

  const PALandingMode landing_mode = pa_pin.get_is_core() ? PALandingMode::kViaMaster : PALandingMode::kPlanarWire;
  const bool enclosure_in_pin = !pa_pin.get_is_core();
  for (int32_t obs_layer_idx : getAccessObstacleLayerList(curr_layer_idx, nullptr, landing_mode)) {
    auto obs_shape_list = getAccessObstacleList(net_idx, curr_layer_idx, obs_layer_idx, pa_pin.get_routing_shape_list(), enclosure_in_pin, legal_rect_list,
                                                nullptr, landing_mode);
    clipLandingRegions(legal_rect_list, obs_shape_list);
    if (legal_rect_list.empty())
      return {};
  }

  const auto round_up = [manufacture_grid](int64_t coord) {
    const int64_t remainder = coord % manufacture_grid;
    return coord - remainder + (remainder > 0 ? manufacture_grid : 0);
  };
  const auto round_down = [manufacture_grid](int64_t coord) {
    const int64_t remainder = coord % manufacture_grid;
    return coord - remainder - (remainder < 0 ? manufacture_grid : 0);
  };
  const auto& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  const PlanarCoord& primary_grid_coord = primary_ap.get_grid_coord();
  std::vector<AccessPoint> access_point_list;
  for (const PlanarRect& rect : legal_rect_list) {
    const int64_t ll_x = round_up(rect.get_ll_x());
    const int64_t ll_y = round_up(rect.get_ll_y());
    const int64_t ur_x = round_down(rect.get_ur_x());
    const int64_t ur_y = round_down(rect.get_ur_y());
    if (ll_x > ur_x || ll_y > ur_y) {
      continue;
    }
    const auto x_tracks = RTDM.getLandingTracks(curr_layer_idx, true, ll_x, ur_x);
    const auto y_tracks = RTDM.getLandingTracks(curr_layer_idx, false, ll_y, ur_y);
    for (int32_t x : x_tracks) {
      for (int32_t y : y_tracks) {
        const LayerCoord coord(x, y, curr_layer_idx);
        if (x % manufacture_grid != 0 || y % manufacture_grid != 0 || !RTUTIL.isInside(die_valid_rect, coord)
            || !inPrimaryGCell(coord, gcell_axis, bounding_box, primary_grid_coord, primary_lb_x, primary_lb_y)) {
          continue;
        }
        if (coord.get_planar_coord() == primary_ap.get_real_coord()) {
          continue;
        }
        auto& access_point = access_point_list.emplace_back(pa_pin.get_pin_idx(), coord);
        if (!RTDM.filterAccessPointVias(net_idx, access_point, pa_pin.get_is_core())) {
          access_point_list.pop_back();
          continue;
        }
        access_point.set_grid_coord(primary_grid_coord);
        access_point.set_init_cost(0.0);
      }
    }
  }
  return access_point_list;
}

void PinAccessor::uploadAccessResult(PAModel& pa_model)
{
  std::map<int32_t, std::vector<Segment<LayerCoord>>>& net_detailed_result_map = RTDM.getDatabase().get_net_detailed_result_map();
  net_detailed_result_map.clear();
  auto& access_results = pa_model.get_net_pin_access_results();
  for (size_t net_idx = 0; net_idx < access_results.size(); net_idx++) {
    auto& pin_results = access_results[net_idx];
    auto& pin_list = pa_model.get_pa_net_list()[net_idx].get_pa_pin_list();
    for (size_t pin_idx = 0; pin_idx < pin_results.size(); pin_idx++) {
      auto& segment_list = pin_results[pin_idx];
      if (!segment_list.empty() || pin_list[pin_idx].has_empty_access_result()) {
        auto& result = net_detailed_result_map[static_cast<int32_t>(net_idx)];
        result.insert(result.end(), std::make_move_iterator(segment_list.begin()), std::make_move_iterator(segment_list.end()));
      }
    }
  }
}

void PinAccessor::uploadAccessPatch(PAModel& pa_model)
{
  auto& net_detailed_patch_map = RTDM.getDatabase().get_net_detailed_patch_map();
  net_detailed_patch_map.clear();
  auto& patches = pa_model.get_net_pin_access_patches();
  auto& nets = pa_model.get_pa_net_list();
  for (size_t net_idx = 0; net_idx < patches.size(); ++net_idx) {
    const auto& pins = nets[net_idx].get_pa_pin_list();
    for (size_t pin_idx = 0; pin_idx < patches[net_idx].size(); ++pin_idx) {
      auto& list = patches[net_idx][pin_idx];
      if (!list.empty() || pins[pin_idx].has_access_patch_entry()) {
        auto& net_patches = net_detailed_patch_map[net_idx];
        net_patches.insert(net_patches.end(), std::make_move_iterator(list.begin()), std::make_move_iterator(list.end()));
      }
    }
  }
}

void PinAccessor::uploadViolation(PAModel& pa_model)
{
  Die& die = RTDM.getDatabase().get_die();
  for (const Violation& violation : RTDM.getViolationList(die)) {
    RTDM.updateViolationToRTree(ChangeType::kDel, violation);
  }
  for (Violation& violation : pa_model.get_route_violation_list()) {
    RTDM.updateViolationToRTree(ChangeType::kAdd, violation);
  }
}

// Environment projection.

void PinAccessor::updateRectToEnvironment(PABox& pa_box, ChangeType change_type, int32_t net_idx, EXTLayerRect& rect, bool is_routing, bool is_fixed)
{
  NetShape net_shape(net_idx, rect.getRealLayerRect(), is_routing);
  std::optional<int32_t> keepout_spacing;
  if (is_routing && is_fixed && net_idx == -1) {
    if (const Obstacle* obs = RTDM.findObstacle(&rect, true); obs != nullptr && obs->is_keepout_blockage()) {
      int32_t sp = 0;
      if (obs->get_min_spacing() > 0) {
        sp = obs->get_min_spacing();
      } else if (obs->get_effective_width() > 0) {
        const int32_t layer_idx = net_shape.get_layer_idx();
        if (layer_idx >= 0 && static_cast<size_t>(layer_idx) < RTDM.getDatabase().get_routing_layer_list().size()) {
          sp = RTDM.getDatabase().get_routing_layer_list()[layer_idx].getPRLSpacing(obs->get_effective_width());
        }
      }
      keepout_spacing = sp;
    }
  }
  if (keepout_spacing.has_value()) {
    updateRoutingNetShapeToGraph(pa_box, change_type, net_shape, is_fixed, keepout_spacing);
  } else {
    updateNetShapeToGraph(pa_box, change_type, net_shape, is_fixed);
  }
  updateNetShapeToShadow(pa_box, change_type, net_shape, is_fixed, keepout_spacing);
}

void PinAccessor::updateRectToEnvironment(PABox& pa_box, ChangeType change_type, int32_t net_idx, Segment<LayerCoord>& segment, bool is_fixed)
{
  for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, segment)) {
    updateNetShapeToGraph(pa_box, change_type, net_shape, is_fixed);
    updateNetShapeToShadow(pa_box, change_type, net_shape, is_fixed);
  }
}

void PinAccessor::addRouteViolationToGraph(PABox& pa_box, Violation& violation)
{
  if (!violation.get_is_routing()) {
    RTLOG.error(Loc::current(), "The violation layer is cut!");
  }
  if (!pa_box.hasRoutingNodes(violation.get_violation_shape().get_layer_idx())) {
    return;
  }
  LayerRect searched_rect = violation.get_violation_shape().getRealLayerRect();
  std::vector<Segment<LayerCoord>> overlap_segment_list;
  const auto pitch = RTDM.getViolationPitch(violation);
  while (true) {
    searched_rect.set_rect(RTUTIL.getEnlargedRect(searched_rect, pitch));
    for (PATask& pa_task : pa_box.get_pa_task_list()) {
      if (!RTUTIL.exist(violation.get_violation_net_set(), pa_task.get_net_idx())) {
        continue;
      }
      for (Segment<LayerCoord>& segment : pa_box.get_curr_result().get_task_result_list()[pa_task.get_task_idx()].get_segment_list()) {
        if (!RTUTIL.isOverlap(searched_rect, segment)) {
          continue;
        }
        overlap_segment_list.push_back(segment);
      }
    }
    if (!overlap_segment_list.empty()) {
      break;
    }
    if (!RTUTIL.isInside(pa_box.get_box_rect().get_real_rect(), searched_rect)) {
      break;
    }
  }
  addRouteViolationToGraph(pa_box, searched_rect, overlap_segment_list);
}

void PinAccessor::addRouteViolationToGraph(PABox& pa_box, LayerRect& searched_rect, std::vector<Segment<LayerCoord>>& overlap_segment_list)
{
  ScaleAxis& box_track_axis = pa_box.get_box_track_axis();
  std::vector<GridMap<PANode>>& layer_node_map = pa_box.get_layer_node_map();

  for (Segment<LayerCoord>& overlap_segment : overlap_segment_list) {
    LayerCoord& first_coord = overlap_segment.get_first();
    LayerCoord& second_coord = overlap_segment.get_second();
    if (first_coord == second_coord) {
      continue;
    }
    PlanarRect real_rect = RTUTIL.getRect(first_coord, second_coord);
    if (!RTUTIL.existTrackGrid(real_rect, box_track_axis)) {
      continue;
    }
    PlanarRect grid_rect = RTUTIL.getTrackGrid(real_rect, box_track_axis);
    std::map<int32_t, std::set<PANode*>> distance_node_map;
    {
      int32_t first_layer_idx = first_coord.get_layer_idx();
      int32_t second_layer_idx = second_coord.get_layer_idx();
      RTUTIL.swapByASC(first_layer_idx, second_layer_idx);
      for (int32_t layer_idx = first_layer_idx; layer_idx <= second_layer_idx; layer_idx++) {
        if (layer_idx != searched_rect.get_layer_idx() || !pa_box.hasRoutingNodes(layer_idx)) {
          continue;
        }
        for (int32_t x = grid_rect.get_ll_x(); x <= grid_rect.get_ur_x(); x++) {
          for (int32_t y = grid_rect.get_ll_y(); y <= grid_rect.get_ur_y(); y++) {
            PANode* pa_node = &layer_node_map[layer_idx][x][y];
            int32_t distance = 0;
            if (!RTUTIL.isInside(searched_rect.get_rect(), pa_node->get_planar_coord())) {
              distance = RTUTIL.getManhattanDistance(searched_rect.getMidPoint(), pa_node->get_planar_coord());
            }
            distance_node_map[distance].insert(pa_node);
          }
        }
      }
    }
    std::set<PANode*> valid_node_set;
    if (!distance_node_map[0].empty()) {
      valid_node_set = distance_node_map[0];
    } else {
      for (auto& [distance, node_set] : distance_node_map) {
        valid_node_set.insert(node_set.begin(), node_set.end());
        if (valid_node_set.size() >= 2) {
          break;
        }
      }
    }
    Orientation orientation = RTUTIL.getOrientation(first_coord, second_coord);
    Orientation oppo_orientation = RTUTIL.getOppositeOrientation(orientation);
    for (PANode* valid_node : valid_node_set) {
      if (LayerCoord(*valid_node) != first_coord) {
        valid_node->addViolationNumber(oppo_orientation);
        if (PANode* neighbor_node = pa_box.getNeighborNode(*valid_node, oppo_orientation)) {
          neighbor_node->addViolationNumber(orientation);
        }
      }
      if (LayerCoord(*valid_node) != second_coord) {
        valid_node->addViolationNumber(orientation);
        if (PANode* neighbor_node = pa_box.getNeighborNode(*valid_node, orientation)) {
          neighbor_node->addViolationNumber(oppo_orientation);
        }
      }
    }
  }
}

void PinAccessor::updateNetShapeToGraph(PABox& pa_box, ChangeType change_type, NetShape& net_shape, bool is_fixed)
{
  if (net_shape.get_is_routing()) {
    updateRoutingNetShapeToGraph(pa_box, change_type, net_shape, is_fixed);
  } else {
    updateCutNetShapeToGraph(pa_box, change_type, net_shape, is_fixed);
  }
}

void PinAccessor::updateNodeNetToGraph(PABox& pa_box, PANode& pa_node, ChangeType change_type, int32_t net_idx, Orientation orientation, bool is_fixed)
{
  if (change_type == ChangeType::kAdd) {
    if (is_fixed) {
      pa_box.addFixedRectNet(pa_node, orientation, net_idx);
    } else {
      pa_box.addRoutedRectNet(pa_node, orientation, net_idx);
    }
  } else if (change_type == ChangeType::kDel) {
    if (is_fixed) {
      pa_box.delFixedRectNet(pa_node, orientation, net_idx);
    } else {
      pa_box.delRoutedRectNet(pa_node, orientation, net_idx);
    }
  }
}

void PinAccessor::initRoutingLayerCosts()
{
  const auto& layers = RTDM.getDatabase().get_routing_layer_list();
  _routing_layer_costs.resize(layers.size());
  for (const RoutingLayer& layer : layers) {
    const int32_t idx = layer.get_layer_idx();
    if (idx < 0 || static_cast<size_t>(idx) >= layers.size()) {
      RTLOG.error(Loc::current(), "Invalid PA routing layer ", idx);
    }
    const int32_t width = layer.get_min_width();
    auto& costs = _routing_layer_costs[idx];
    costs.half_wire_width = width / 2;
    costs.target_wire_length = std::max(layer.getPRLSpacing(width), layer.get_notch_spacing()) + width;
    costs.eol_spacing = {std::max(layer.get_eol_spacing(), layer.get_eol_ete()), layer.get_eol_within()};
    if (!layer.isPreferH()) {
      std::swap(costs.eol_spacing.first, costs.eol_spacing.second);
    }
  }
}

void PinAccessor::initCutLayerSpacingTable()
{
  const auto& cut_layer_list = RTDM.getDatabase().get_cut_layer_list();
  const auto& layer_via_master_list = RTDM.getDatabase().get_layer_via_master_list();

  _cut_layer_spacing_table.assign(cut_layer_list.size(), {});
  for (int32_t src = 0; src < static_cast<int32_t>(cut_layer_list.size()); ++src) {
    const auto add_target = [&](int32_t target_cut_layer_idx) {
      const CutSpacingRules rules = getCutSpacingRules(cut_layer_list[src], target_cut_layer_idx - src);
      if (rules.reach() <= 0) {
        return;
      }
      auto& target = _cut_layer_spacing_table[src].emplace_back(CutLayerTargetSpacing{target_cut_layer_idx, rules, {}});
      for (const auto& [below, above] : _cut_layer_interactions[target_cut_layer_idx].via_routing_pairs) {
        if (below < 0 || below >= above || static_cast<size_t>(above) >= _routing_layer_costs.size()
            || static_cast<size_t>(below) >= layer_via_master_list.size()) {
          continue;
        }
        const auto matches = [&](const ViaMaster& via) {
          return via.get_below_enclosure().get_layer_idx() == below && via.get_above_enclosure().get_layer_idx() == above
                 && via.get_cut_layer_idx() == target_cut_layer_idx;
        };
        std::vector<PlanarRect> cuts;
        const auto include_cuts = [&](const ViaMaster& via) {
          const auto& shapes = via.get_cut_shape_list();
          cuts.insert(cuts.end(), shapes.begin(), shapes.end());
        };
        bool has_selected_match = false;
        if (auto it = _selected_via_master_list_map.find(below); it != _selected_via_master_list_map.end()) {
          for (const ViaMaster* via : it->second) {
            if (matches(*via)) {
              include_cuts(*via);
              has_selected_match = true;
            }
          }
        }
        if (!has_selected_match) {
          const auto& masters = layer_via_master_list[below];
          if (auto it = std::ranges::find_if(masters, matches); it != masters.end()) {
            include_cuts(*it);
          }
        }
        if (!cuts.empty()) {
          deduplicateCutRects(cuts);
          target.vias.push_back({below, above, std::move(cuts)});
        }
      }
    };

    add_target(src);
    if (src > 0 && _cut_layer_interactions[src].has_diff_spacing_below) {
      add_target(src - 1);
    }
    if (src + 1 < static_cast<int32_t>(_cut_layer_interactions.size()) && _cut_layer_interactions[src + 1].has_diff_spacing_below) {
      add_target(src + 1);
    }
  }
}

void PinAccessor::updateRoutingNetShapeToGraph(PABox& pa_box, ChangeType change_type, NetShape& net_shape, bool is_fixed,
                                               std::optional<int32_t> keepout_spacing)
{
  std::map<int32_t, PlanarRect>& layer_enclosure_map = RTDM.getDatabase().get_layer_enclosure_map();
  if (!net_shape.get_is_routing()) {
    RTLOG.error(Loc::current(), "The type of net_shape is cut!");
  }
  int32_t layer_idx = net_shape.get_layer_idx();
  const auto& config = RTDM.getConfig();
  const int32_t layer_count = static_cast<int32_t>(_routing_layer_costs.size());
  const bool has_routing_range
      = 0 <= config.bottom_routing_layer_idx && config.bottom_routing_layer_idx <= config.top_routing_layer_idx && config.top_routing_layer_idx < layer_count;
  if (!pa_box.hasRoutingNodes(layer_idx) || (has_routing_range && (layer_idx < config.bottom_routing_layer_idx || config.top_routing_layer_idx < layer_idx))) {
    return;
  }
  // x_spacing y_spacing
  std::array<std::pair<int32_t, int32_t>, 2> spacing_pair_list
      = keepout_spacing.has_value()
            ? std::array<std::pair<int32_t, int32_t>, 2>{std::make_pair(*keepout_spacing, *keepout_spacing), std::make_pair(*keepout_spacing, *keepout_spacing)}
            : getRoutingSpacingPairList(net_shape);
  const size_t pair_count = (spacing_pair_list[1].first <= spacing_pair_list[0].first && spacing_pair_list[1].second <= spacing_pair_list[0].second) ? 1 : 2;
  int32_t half_wire_width = _routing_layer_costs[layer_idx].half_wire_width;
  PlanarRect& enclosure = layer_enclosure_map[layer_idx];
  int32_t enclosure_half_x_span = enclosure.getXSpan() / 2;
  int32_t enclosure_half_y_span = enclosure.getYSpan() / 2;

  // wire 与 net_shape
  for (size_t i = 0; i < pair_count; ++i) {
    const auto& [x_spacing, y_spacing] = spacing_pair_list[i];
    // 膨胀size为 half_wire_width + spacing
    int32_t enlarged_x_size = half_wire_width + x_spacing;
    int32_t enlarged_y_size = half_wire_width + y_spacing;
    // 贴合的也不算违例
    enlarged_x_size -= 1;
    enlarged_y_size -= 1;
    PlanarRect planar_enlarged_rect = RTUTIL.getEnlargedRect(net_shape.get_rect(), enlarged_x_size, enlarged_y_size, enlarged_x_size, enlarged_y_size);
    updateRectToGraph<false>(pa_box, change_type, net_shape.get_net_idx(), layer_idx, planar_enlarged_rect, is_fixed);
  }
  // enclosure 与 net_shape
  for (size_t i = 0; i < pair_count; ++i) {
    const auto& [x_spacing, y_spacing] = spacing_pair_list[i];
    // 膨胀size为 enclosure_half_span + spacing
    int32_t enlarged_x_size = enclosure_half_x_span + x_spacing;
    int32_t enlarged_y_size = enclosure_half_y_span + y_spacing;
    // 贴合的也不算违例
    enlarged_x_size -= 1;
    enlarged_y_size -= 1;
    PlanarRect space_enlarged_rect = RTUTIL.getEnlargedRect(net_shape.get_rect(), enlarged_x_size, enlarged_y_size, enlarged_x_size, enlarged_y_size);
    updateRectToGraph<true>(pa_box, change_type, net_shape.get_net_idx(), layer_idx, space_enlarged_rect, is_fixed);
  }
}

template <bool IsVia>
void PinAccessor::updateRectToGraph(PABox& pa_box, ChangeType change_type, int32_t net_idx, int32_t layer_idx, const PlanarRect& rect, bool is_fixed)
{
  if (!pa_box.hasRoutingNodes(layer_idx)) {
    return;
  }
  GridMap<PANode>& pa_node_map = pa_box.get_layer_node_map()[layer_idx];
  for (const TrackGridOrientation& grid_orientation : RTUTIL.getTrackGridOrientationList(rect, pa_box.get_box_track_axis())) {
    if (!grid_orientation.isValid()) {
      continue;
    }
    const PlanarRect& grid_rect = grid_orientation.grid_rect;
    for (int32_t grid_x = grid_rect.get_ll_x(); grid_x <= grid_rect.get_ur_x(); grid_x++) {
      for (int32_t grid_y = grid_rect.get_ll_y(); grid_y <= grid_rect.get_ur_y(); grid_y++) {
        PANode& node = pa_node_map[grid_x][grid_y];
        for (Orientation orientation : grid_orientation) {
          const bool is_vertical = orientation == Orientation::kAbove || orientation == Orientation::kBelow;
          if (is_vertical != IsVia) {
            continue;
          }
          PANode* neighbor_node = pa_box.getNeighborNode(node, orientation);
          if (neighbor_node == nullptr) {
            continue;
          }
          updateNodeNetToGraph(pa_box, node, change_type, net_idx, orientation, is_fixed);
          updateNodeNetToGraph(pa_box, *neighbor_node, change_type, net_idx, RTUTIL.getOppositeOrientation(orientation), is_fixed);
        }
      }
    }
  }
}

void PinAccessor::updateCutNetShapeToGraph(PABox& pa_box, ChangeType change_type, NetShape& net_shape, bool is_fixed)
{
  if (net_shape.get_is_routing()) {
    RTLOG.error(Loc::current(), "The type of net_shape is routing!");
  }
  const int32_t src_cut_layer_idx = net_shape.get_layer_idx();
  if (src_cut_layer_idx < 0 || src_cut_layer_idx >= static_cast<int32_t>(_cut_layer_spacing_table.size())) {
    return;
  }
  std::vector<GridMap<PANode>>& layer_node_map = pa_box.get_layer_node_map();
  ScaleAxis& box_track_axis = pa_box.get_box_track_axis();
  for (const CutLayerTargetSpacing& target : _cut_layer_spacing_table[src_cut_layer_idx]) {
    for (const auto& via : target.vias) {
      if (!pa_box.hasRoutingNodes(via.below) || !pa_box.hasRoutingNodes(via.above)) {
        continue;
      }
      GridMap<PANode>& below_node_map = layer_node_map[via.below];
      GridMap<PANode>& above_node_map = layer_node_map[via.above];
      const auto update_column = [&](int32_t x, int32_t gy_lo, int32_t gy_hi) {
        for (int32_t y = gy_lo; y <= gy_hi; ++y) {
          PANode& below_node = below_node_map[x][y];
          if (below_node.hasNeighbor(Orientation::kAbove)) {
            updateNodeNetToGraph(pa_box, below_node, change_type, net_shape.get_net_idx(), Orientation::kAbove, is_fixed);
          }
          PANode& above_node = above_node_map[x][y];
          if (above_node.hasNeighbor(Orientation::kBelow)) {
            updateNodeNetToGraph(pa_box, above_node, change_type, net_shape.get_net_idx(), Orientation::kBelow, is_fixed);
          }
        }
      };
      projectCutSpacingColumns(net_shape.get_rect(), via.cuts, target.rules, box_track_axis.get_x_scale_list(), box_track_axis.get_y_scale_list(),
                               update_column);
    }
  }
}

void PinAccessor::updateNetShapeToShadow(PABox& pa_box, ChangeType change_type, NetShape& net_shape, bool is_fixed,
                                         std::optional<int32_t> keepout_spacing)
{
  if (!net_shape.get_is_routing() || !pa_box.hasRoutingNodes(net_shape.get_layer_idx())) {
    return;
  }
  PAShadow& pa_shadow = pa_box.get_layer_shadow_map()[net_shape.get_layer_idx()];
  int32_t net_idx = net_shape.get_net_idx();
  const std::array<std::pair<int32_t, int32_t>, 2> spacing_pairs
      = keepout_spacing.has_value()
            ? std::array<std::pair<int32_t, int32_t>, 2>{std::make_pair(*keepout_spacing, *keepout_spacing), std::make_pair(*keepout_spacing, *keepout_spacing)}
            : getRoutingSpacingPairList(net_shape);
  const size_t pair_count
      = keepout_spacing.has_value() || (spacing_pairs[1].first <= spacing_pairs[0].first && spacing_pairs[1].second <= spacing_pairs[0].second) ? 1 : 2;
  for (size_t i = 0; i < pair_count; ++i) {
    const auto& [x_spacing, y_spacing] = spacing_pairs[i];
    const int32_t x = std::max(x_spacing - 1, 0);
    const int32_t y = std::max(y_spacing - 1, 0);
    const PlanarRect shadow_shape = RTUTIL.getEnlargedRect(net_shape.get_rect(), x, y, x, y);
    if (is_fixed) {
      if (change_type != ChangeType::kAdd) {
        RTLOG.error(Loc::current(), "The fixed PA shadow is immutable during routing!");
      }
      pa_shadow.addFixedRect(net_idx, shadow_shape);
    } else if (change_type == ChangeType::kAdd) {
      pa_shadow.addRoutedRect(net_idx, shadow_shape);
    } else {
      pa_shadow.delRoutedRect(net_idx, shadow_shape);
    }
  }
}

std::array<std::pair<int32_t, int32_t>, 2> PinAccessor::getRoutingSpacingPairList(const NetShape& net_shape)
{
  const int32_t layer_idx = net_shape.get_layer_idx();
  if (!net_shape.get_is_routing() || layer_idx < 0 || static_cast<size_t>(layer_idx) >= _routing_layer_costs.size()) {
    RTLOG.error(Loc::current(), "Invalid layer for PA routing spacing ", layer_idx);
  }
  const auto& routing_layer = RTDM.getDatabase().get_routing_layer_list()[layer_idx];
  int32_t prl_spacing = routing_layer.getPRLSpacing(net_shape.get_rect());
  return {std::make_pair(prl_spacing, prl_spacing), _routing_layer_costs[layer_idx].eol_spacing};
}

// DRC input and checks.

bool PinAccessor::overlapCheckRegion(int32_t layer_idx, const PlanarRect& real_rect, const std::vector<LayerRect>& check_region_list)
{
  if (check_region_list.empty()) {
    return true;
  }
  for (const LayerRect& check_region : check_region_list) {
    if (layer_idx == check_region.get_layer_idx() && RTUTIL.isClosedOverlap(real_rect, check_region)) {
      return true;
    }
  }
  return false;
}

bool PinAccessor::shapeOverlapsCheckRegion(bool is_routing, int32_t layer_idx, const PlanarRect& rect, const std::vector<LayerRect>& regions)
{
  if (is_routing || regions.empty()) {
    return overlapCheckRegion(layer_idx, rect, regions);
  }
  if (layer_idx < 0 || static_cast<size_t>(layer_idx) >= _cut_layer_interactions.size()) {
    return false;
  }
  return std::ranges::any_of(_cut_layer_interactions[layer_idx].adjacent_routing_layers,
                             [&](int32_t routing) { return overlapCheckRegion(routing, rect, regions); });
}

void PinAccessor::flattenFixedToIDS(const PAFixedGeometry& fixed_geometry, const std::vector<LayerRect>& regions, bool include_cut,
                                    std::vector<ids::Shape>& output, std::vector<std::pair<int32_t, size_t>>& pin_order)
{
  output.clear();
  pin_order.clear();
  const auto& shape_list = fixed_geometry.get_shape_list();
  const auto visit = [&](size_t index) {
    const PAFixedShape& shape = shape_list[index];
    if (shape.net_idx == -1) {
      output.push_back(RTI.getIDSShape(-1, shape.rect, shape.is_routing));
    } else {
      pin_order.emplace_back(shape.net_idx, index);
    }
  };
  if (regions.empty() && include_cut) {
    output.reserve(shape_list.size());
    for (size_t index = 0; index < shape_list.size(); ++index) {
      visit(index);
    }
  } else {
    const std::vector<size_t> indices = fixed_geometry.query(regions, include_cut, &_routing_adjacent_cuts);
    output.reserve(indices.size());
    for (size_t index : indices) {
      visit(index);
    }
  }
  std::stable_sort(pin_order.begin(), pin_order.end(), [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
  for (const auto& [net_idx, index] : pin_order) {
    const PAFixedShape& shape = shape_list[index];
    output.push_back(RTI.getIDSShape(net_idx, shape.rect, shape.is_routing));
  }
}

void PinAccessor::preparePatchDRCInputs(PABox& pa_box, PAWorkerScratch& scratch, bool include_cut, const std::vector<LayerRect>& regions,
                                        size_t* candidate_slot)
{
  if (!regions.empty()) {
    pa_box.get_fixed_geometry().ensureIndex(include_cut);
  }
  flattenFixedToIDS(pa_box.get_fixed_geometry(), regions, include_cut, scratch.patch_env_shapes, scratch.fixed_pin_order);
  if (!scratch.drc.initialized) {
    initPABoxDRCCache(pa_box, scratch);
  }
  auto* patch_task = pa_box.get_patch_state().get_curr_patch_task();
  const auto& patches = pa_box.get_patch_state().get_routing_patch_list();
  flattenPAResults(pa_box, scratch, scratch.patch_result_shapes, regions, patch_task, patches, candidate_slot);
}

std::vector<Violation> PinAccessor::getRouteViolationList(DETask& route_task, DETask& ap_via_task)
{
  route_task.set_proc_type(DEProcType::kGet);
  route_task.set_net_type(DENetType::kRouteHybrid);
  std::vector<Violation> violation_list = RTDE.getViolationList(route_task);

  // Both views use the same fixed geometry, but AP-via-only must exclude all patches and other results.
  ap_via_task.set_proc_type(DEProcType::kGet);
  ap_via_task.set_net_type(DENetType::kRouteHybrid);
  ap_via_task.set_top_name(route_task.get_top_name());
  ap_via_task.set_env_shape_list(std::move(route_task.get_env_shape_list()));
  ap_via_task.set_net_pin_shape_map(std::move(route_task.get_net_pin_shape_map()));
  ap_via_task.set_check_type_set(route_task.get_check_type_set());
  ap_via_task.set_check_region_list(route_task.get_check_region_list());
  ap_via_task.set_skip_single_net_violation(true);
  std::vector<Violation> ap_violation_list = RTDE.getViolationList(ap_via_task);
  violation_list.insert(violation_list.end(), std::make_move_iterator(ap_violation_list.begin()), std::make_move_iterator(ap_violation_list.end()));
  return violation_list;
}

void PinAccessor::initPABoxDRCCache(PABox& pa_box, PAWorkerScratch& scratch)
{
  PABoxDRCCache& cache = scratch.drc;
  flattenFixedToIDS(pa_box.get_fixed_geometry(), {}, true, cache.env_ids_shapes, scratch.fixed_pin_order);
  cache.ap_via_checked_net_set.clear();
  for (int32_t net_idx : pa_box.get_fixed_geometry().get_net_idx_list()) {
    cache.ap_via_checked_net_set.insert(net_idx);
  }
  std::vector<PAFixedShape> cross_window_shapes;
  for (size_t layer = 0; layer < scratch.drc_routing_mask.size(); ++layer) {
    if (!scratch.drc_routing_mask[layer] || pa_box.get_active_layers().contains(layer)) {
      continue;
    }
    RTDM.forEachFixedRect(true, LayerRect(pa_box.get_box_rect().get_real_rect(), layer),
                          [&](int32_t net, EXTLayerRect* rect) { cross_window_shapes.push_back({net, rect, true}); });
  }
  if (!cross_window_shapes.empty()) {
    std::ranges::sort(cross_window_shapes, [](const PAFixedShape& lhs, const PAFixedShape& rhs) {
      if (lhs.net_idx != rhs.net_idx) {
        return lhs.net_idx < rhs.net_idx;
      }
      if (lhs.rect->get_layer_idx() != rhs.rect->get_layer_idx()) {
        return lhs.rect->get_layer_idx() < rhs.rect->get_layer_idx();
      }
      return std::less<EXTLayerRect*>{}(lhs.rect, rhs.rect);
    });
    cross_window_shapes.erase(std::unique(cross_window_shapes.begin(), cross_window_shapes.end()), cross_window_shapes.end());
    for (const PAFixedShape& shape : cross_window_shapes) {
      cache.env_ids_shapes.push_back(RTI.getIDSShape(shape.net_idx, shape.rect, true));
      if (shape.net_idx >= 0) {
        cache.ap_via_checked_net_set.insert(shape.net_idx);
      }
    }
  }
  for (const PATask& task : pa_box.get_pa_task_list()) {
    cache.ap_via_checked_net_set.insert(task.get_net_idx());
  }
  cache.checked_net_set = cache.ap_via_checked_net_set;
  cache.env_cache_key = nextPADRCEnvironmentKey();
  for (auto& [net_idx, pin_result_map] : pa_box.get_net_pin_env_result_map()) {
    cache.checked_net_set.insert(net_idx);
    auto& shapes = cache.env_result_ids_by_net[net_idx];
    for (auto& [pin_idx, segment_set] : pin_result_map) {
      (void) pin_idx;
      for (Segment<LayerCoord>* segment : segment_set) {
        shapes.append(net_idx, *segment, scratch.detailed_shapes);
      }
    }
  }
  for (auto& [net_idx, pin_patch_map] : pa_box.get_net_pin_env_patch_map()) {
    cache.checked_net_set.insert(net_idx);
    auto& shapes = cache.env_patch_ids_by_net[net_idx];
    for (auto& [pin_idx, patch_set] : pin_patch_map) {
      (void) pin_idx;
      for (EXTLayerRect* patch : patch_set) {
        shapes.push_back(RTI.getIDSShape(net_idx, patch->getRealLayerRect(), true));
      }
    }
  }
  cache.initialized = true;
}

void PinAccessor::prepareTaskDRCShapes(PABox& pa_box, PATask& task, PAWorkerScratch& scratch)
{
  const int32_t idx = task.get_task_idx();
  const int32_t net = task.get_net_idx();
  auto& cached = scratch.task_shapes[idx];
  if (cached.expanded_version == cached.result_version) {
    return;
  }
  auto& result = pa_box.get_curr_result().get_task_result_list()[idx];
  cached.segments.clear();
  cached.patch_shapes.clear();
  for (const auto& segment : result.get_segment_list()) {
    cached.segments.append(net, segment, scratch.detailed_shapes);
  }
  for (auto& patch : result.get_patch_list()) {
    cached.patch_shapes.push_back(RTI.getIDSShape(net, patch.getRealLayerRect(), true));
  }
  cached.expanded_version = cached.result_version;
}

void PinAccessor::flattenPAResults(PABox& pa_box, PAWorkerScratch& scratch, std::vector<ids::Shape>& output, const std::vector<LayerRect>& regions,
                                   PATask* patch_task, const std::vector<EXTLayerRect>& live_patches, size_t* candidate_slot)
{
  auto& tasks = pa_box.get_pa_task_list();
  for (PATask& task : tasks) {
    prepareTaskDRCShapes(pa_box, task, scratch);
  }
  output.clear();
  const auto overlaps = [&](const ids::Shape& shape) {
    const LayerRect rect = toPALayerRect(shape);
    return shapeOverlapsCheckRegion(shape.is_routing, rect.get_layer_idx(), rect, regions);
  };
  const auto append_segments = [&](const PASegmentShapes& segments) {
    if (regions.empty()) {
      output.insert(output.end(), segments.shapes.begin(), segments.shapes.end());
      return;
    }
    for (size_t i = 0; i < segments.ends.size(); ++i) {
      const auto shapes = segments.getSegment(i);
      if (std::ranges::any_of(shapes, overlaps)) {
        output.insert(output.end(), shapes.begin(), shapes.end());
      }
    }
  };
  const auto append_patches = [&](const std::vector<ids::Shape>& patches) {
    if (regions.empty()) {
      output.insert(output.end(), patches.begin(), patches.end());
    } else {
      std::ranges::copy_if(patches, std::back_inserter(output), overlaps);
    }
  };
  const auto merge_by_net = [&](const auto& environment, const auto& emit_env, const auto& emit_task) {
    auto env = environment.begin();
    auto task = tasks.begin();
    while (env != environment.end() || task != tasks.end()) {
      const int32_t net = (task == tasks.end() || (env != environment.end() && env->first <= task->get_net_idx())) ? env->first : task->get_net_idx();
      if (env != environment.end() && env->first == net) {
        emit_env(net, env->second);
        ++env;
      }
      for (; task != tasks.end() && task->get_net_idx() == net; ++task) {
        emit_task(net, *task);
      }
    }
  };
  merge_by_net(
      scratch.drc.env_result_ids_by_net, [&](int32_t, const auto& segments) { append_segments(segments); },
      [&](int32_t, const PATask& task) { append_segments(scratch.task_shapes[task.get_task_idx()].segments); });

  if (candidate_slot) {
    *candidate_slot = output.size();
  }
  const auto update_slot = [&](int32_t net) {
    if (candidate_slot && net <= patch_task->get_net_idx()) {
      *candidate_slot = output.size();
    }
  };
  merge_by_net(
      scratch.drc.env_patch_ids_by_net,
      [&](int32_t net, const auto& patches) {
        append_patches(patches);
        update_slot(net);
      },
      [&](int32_t net, const PATask& task) {
        if (&task == patch_task) {
          for (const auto& patch : live_patches) {
            if (overlapCheckRegion(patch.get_layer_idx(), patch.get_real_rect(), regions)) {
              output.push_back(RTI.getIDSShape(net, LayerRect(patch.get_real_rect(), patch.get_layer_idx()), true));
            }
          }
        } else {
          append_patches(scratch.task_shapes[task.get_task_idx()].patch_shapes);
        }
        update_slot(net);
      });
}

std::vector<Violation> PinAccessor::getRouteViolationList(PABox& pa_box, PAWorkerScratch& scratch)
{
  PABoxDRCCache& cache = scratch.drc;
  if (!cache.initialized) {
    initPABoxDRCCache(pa_box, scratch);
  }
  auto& route_shapes = scratch.route_result_shapes;
  auto& ap_via_shapes = scratch.ap_via_result_shapes;
  flattenPAResults(pa_box, scratch, route_shapes, {}, nullptr, {}, nullptr);
  ap_via_shapes.clear();
  auto& task_results = pa_box.get_curr_result().get_task_result_list();
  for (PATask& task : pa_box.get_pa_task_list()) {
    const int32_t idx = task.get_task_idx();
    auto& cached = scratch.task_shapes[idx];
    AccessPoint* selected = task.get_selected_access_point();
    if (selected == nullptr) {
      RTLOG.error(Loc::current(), "The PA task has no selected access point!");
    }
    const LayerCoord access_coord = selected->getRealLayerCoord();
    if (cached.ap_via_version != cached.result_version || cached.ap_via_coord != access_coord) {
      cached.ap_via_shapes.clear();
      const auto& segments = task_results[idx].get_segment_list();
      auto via = std::ranges::find_if(segments, [&](const auto& segment) { return isAPViaSegment(segment, access_coord); });
      if (via != segments.end()) {
        const auto shapes = cached.segments.getSegment(via - segments.begin());
        cached.ap_via_shapes.assign(shapes.begin(), shapes.end());
      }
      cached.ap_via_coord = access_coord;
      cached.ap_via_version = cached.result_version;
    }
    ap_via_shapes.insert(ap_via_shapes.end(), cached.ap_via_shapes.begin(), cached.ap_via_shapes.end());
  }
  ids::VerificationOptions options;
  options.max_threads = 1;
  options.env_cache_key = cache.env_cache_key;
  options.cluster_cache = &cache.route_cluster_cache;
  auto violations
      = RTDE.getViolationList(cache.env_ids_shapes, route_shapes, cache.checked_net_set, {}, {}, DEProcType::kGet, DENetType::kRouteHybrid, &options, false);
  options.cluster_cache = &cache.ap_via_cluster_cache;
  options.env_cluster_cache = &cache.route_cluster_cache;
  auto ap_violations = RTDE.getViolationList(cache.env_ids_shapes, ap_via_shapes, cache.ap_via_checked_net_set, {}, {}, DEProcType::kGet,
                                             DENetType::kRouteHybrid, &options, true);
  violations.insert(violations.end(), std::make_move_iterator(ap_violations.begin()), std::make_move_iterator(ap_violations.end()));
  return violations;
}

std::vector<Violation> PinAccessor::getFullRouteViolationList(PAModel& pa_model)
{
  auto& pa_net_list = pa_model.get_pa_net_list();
  const size_t net_count = pa_net_list.size();
  const auto net_indices = std::views::iota(size_t{0}, net_count);
  bool dense_net_indices = std::ranges::all_of(net_indices, [&](size_t i) { return pa_net_list[i].get_net_idx() == static_cast<int32_t>(i); });
  auto& pa_box_map = pa_model.get_pa_box_map();
  auto order_by_net = [](size_t bucket_count, auto visit, auto sample) {
    std::vector<size_t> offsets(bucket_count + 1, 0);
    visit([&](size_t bucket, const auto&) { ++offsets[bucket + 1]; });
    std::partial_sum(offsets.begin(), offsets.end(), offsets.begin());
    std::vector<size_t> next = offsets;
    std::vector<decltype(sample)> entries(offsets.back());
    visit([&](size_t bucket, const auto& entry) { entries[next[bucket]++] = entry; });
    return std::make_pair(std::move(offsets), std::move(entries));
  };

  struct PinRoute
  {
    int32_t net_idx;
    int32_t pin_idx;
    const std::vector<Segment<LayerCoord>>* segments;
  };
  using Patch = std::pair<int32_t, EXTLayerRect*>;
  const int32_t x_size = pa_box_map.get_x_size();
  const int32_t y_size = pa_box_map.get_y_size();
  std::vector<bool> used_cuts(_cut_layer_interactions.size());
  std::vector<bool> used_routing(_routing_layer_costs.size());
  std::vector<PinRoute> column_routes;
  std::vector<Patch> column_patches;
  {
    std::vector<size_t> column_route_offsets(x_size + 1);
    std::vector<size_t> column_patch_offsets(x_size + 1);
#pragma omp parallel reduction(&& : dense_net_indices)
    {
      std::vector<bool> cuts(used_cuts.size());
      std::vector<bool> routing(used_routing.size());
      std::vector<NetShape> shapes;
#pragma omp for schedule(dynamic, 4) nowait
      for (int32_t x = 0; x < x_size; ++x) {
        size_t route_count = 0;
        size_t patch_count = 0;
        for (int32_t y = 0; y < y_size; ++y) {
          const auto& box = pa_box_map[x][y];
          route_count += box.get_own_results().size();
          for (const auto& entry : box.get_own_results()) {
            dense_net_indices = dense_net_indices && static_cast<size_t>(entry.net_idx) < net_count;
            for (const auto& segment : entry.items) {
              markSegmentLayers(segment, cuts, routing, shapes);
            }
          }
          for (const auto& entry : box.get_own_patches()) {
            dense_net_indices = dense_net_indices && static_cast<size_t>(entry.net_idx) < net_count;
            patch_count += entry.items.size();
            for (const auto& patch : entry.items) {
              routing[patch.get_layer_idx()] = true;
            }
          }
        }
        column_route_offsets[x + 1] = route_count;
        column_patch_offsets[x + 1] = patch_count;
      }
#pragma omp critical(pa_full_route_layer_masks)
      {
        for (size_t i = 0; i < cuts.size(); ++i) {
          used_cuts[i] = used_cuts[i] || cuts[i];
        }
        for (size_t i = 0; i < routing.size(); ++i) {
          used_routing[i] = used_routing[i] || routing[i];
        }
      }
    }
    std::partial_sum(column_route_offsets.begin(), column_route_offsets.end(), column_route_offsets.begin());
    std::partial_sum(column_patch_offsets.begin(), column_patch_offsets.end(), column_patch_offsets.begin());
    column_routes.resize(column_route_offsets.back());
    column_patches.resize(column_patch_offsets.back());
#pragma omp parallel for schedule(dynamic, 4)
    for (int32_t x = 0; x < x_size; ++x) {
      size_t route_pos = column_route_offsets[x];
      size_t patch_pos = column_patch_offsets[x];
      for (int32_t y = 0; y < y_size; ++y) {
        auto& box = pa_box_map[x][y];
        for (const auto& [net_idx, pin_idx, segments] : box.get_own_results()) {
          column_routes[route_pos++] = {net_idx, pin_idx, &segments};
        }
        for (auto& entry : box.get_own_patches()) {
          for (auto& patch : entry.items) {
            column_patches[patch_pos++] = {entry.net_idx, &patch};
          }
        }
      }
    }
  }
  const auto needed_cuts = getPANeededCutMask(_cut_layer_interactions, _max_via_stack_cut_range, used_cuts, used_routing);
  auto drc_routing = used_routing;
  for (size_t cut = 0; cut < needed_cuts.size(); ++cut) {
    if (needed_cuts[cut]) {
      for (int32_t routing : _cut_layer_interactions[cut].adjacent_routing_layers) {
        drc_routing[routing] = true;
      }
    }
  }
  for (int32_t layer : RTI.getDRCEnvOnlyRoutingLayers()) {
    drc_routing[layer] = true;
  }

  ids::RVClusterCache full_cluster_cache;
  ids::VerificationOptions full_options;
  full_options.env_cache_key = nextPADRCEnvironmentKey();
  std::vector<size_t> route_offsets;
  std::vector<PinRoute> routes;
  std::vector<Patch> patches;
  std::vector<ids::Shape> env_shapes;
  std::vector<PANet*> sparse_nets;
  std::set<int32_t> checked_nets;
  {
    struct FixedLayer
    {
      bool is_routing;
      const Database::FixedRectRTree* tree;
      std::vector<const Database::FixedRectRTree::value_type*> entries;
    };
    const auto& fixed_rect_rtree_map = RTDM.getDatabase().get_type_layer_fixed_rect_rtree_map();
    std::vector<FixedLayer> fixed_layers;
    PlanarRect unfiltered_bounds(INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN);
    bool omitted_layer = false;
    for (bool is_routing : {false, true}) {
      for (const auto& [layer_idx, tree] : fixed_rect_rtree_map[is_routing]) {
        if (tree.empty() || (!is_routing && !needed_cuts[layer_idx])) {
          continue;
        }
        const auto bounds = tree.bounds();
        const PlanarRect rect(bg::get<bg::min_corner, 0>(bounds), bg::get<bg::min_corner, 1>(bounds), bg::get<bg::max_corner, 0>(bounds),
                              bg::get<bg::max_corner, 1>(bounds));
        unfiltered_bounds.set_ll(std::min(unfiltered_bounds.get_ll_x(), rect.get_ll_x()), std::min(unfiltered_bounds.get_ll_y(), rect.get_ll_y()));
        unfiltered_bounds.set_ur(std::max(unfiltered_bounds.get_ur_x(), rect.get_ur_x()), std::max(unfiltered_bounds.get_ur_y(), rect.get_ur_y()));
        if (is_routing && !drc_routing[layer_idx]) {
          omitted_layer = true;
          continue;
        }
        fixed_layers.push_back({is_routing, &tree, {}});
      }
    }
    if (omitted_layer) {
      full_options.env_bounds = {unfiltered_bounds.get_ll_x(), unfiltered_bounds.get_ll_y(), unfiltered_bounds.get_ur_x(), unfiltered_bounds.get_ur_y()};
    }
    const auto layer_threads = std::min<size_t>(omp_get_max_threads(), std::max<size_t>(1, fixed_layers.size()));
#pragma omp parallel for schedule(dynamic) num_threads(layer_threads) reduction(&& : dense_net_indices)
    for (size_t i = 0; i < fixed_layers.size(); ++i) {
      auto& layer = fixed_layers[i];
      layer.entries.reserve(layer.tree->size());
      for (const auto& entry : *layer.tree) {
        const int32_t net = entry.second.first;
        dense_net_indices = dense_net_indices && (net == -1 || static_cast<size_t>(net) < net_count);
        layer.entries.push_back(&entry);
      }
    }
    auto order_shapes = [&](size_t slot_count, auto slot_of) {
      auto by_net = [&](const auto& column_entries, auto net_of, auto sample) {
        return order_by_net(
            slot_count,
            [&](auto emit) {
              for (const auto& entry : column_entries) {
                emit(slot_of(net_of(entry)), entry);
              }
            },
            sample);
      };
      std::tie(route_offsets, routes) = by_net(column_routes, [](const PinRoute& route) { return route.net_idx; }, PinRoute{});
      std::vector<PinRoute>().swap(column_routes);
      patches = by_net(column_patches, [](const Patch& patch) { return patch.first; }, Patch{}).second;
      std::vector<Patch>().swap(column_patches);

      std::vector<size_t> offsets(slot_count + 2);
      for (const auto& layer : fixed_layers) {
        for (const auto* entry : layer.entries) {
          ++offsets[slot_of(entry->second.first) + 2];
        }
      }
      std::partial_sum(offsets.begin(), offsets.end(), offsets.begin());
      env_shapes.resize(offsets.back());
      for (const auto& layer : fixed_layers) {
        for (const auto* entry : layer.entries) {
          const auto& [net, rect] = entry->second;
          env_shapes[offsets[slot_of(net) + 1]++] = RTI.getIDSShape(net, rect, layer.is_routing);
        }
      }
    };
    if (dense_net_indices) {
      order_shapes(net_count, [](int32_t net) { return static_cast<int64_t>(net); });
    } else {
      std::map<int32_t, size_t> slots;
      for (const PANet& net : pa_net_list) {
        checked_nets.insert(checked_nets.end(), net.get_net_idx());
        slots.try_emplace(net.get_net_idx());
      }
      for (const auto& route : column_routes) {
        slots.try_emplace(route.net_idx);
      }
      for (const auto& patch : column_patches) {
        slots.try_emplace(patch.first);
      }
      for (const auto& layer : fixed_layers) {
        for (const auto* entry : layer.entries) {
          slots.try_emplace(entry->second.first);
        }
      }
      size_t next_slot = 0;
      for (auto& [net, slot] : slots) {
        slot = next_slot++;
      }
      sparse_nets.resize(slots.size());
      for (PANet& net : pa_net_list) {
        sparse_nets[slots.at(net.get_net_idx())] = &net;
      }
      order_shapes(slots.size(), [&](int32_t net) { return slots.at(net); });
    }
  }

  const auto checked_net_count = dense_net_indices ? std::optional(net_count) : std::nullopt;
  full_options.cluster_cache = &full_cluster_cache;
  const size_t slot_count = route_offsets.size() - 1;
  auto check_routes = [&](bool ap_via_only) {
    const auto visit_net_segments = [&](size_t slot, const auto& emit) {
      for (size_t i = route_offsets[slot]; i < route_offsets[slot + 1]; ++i) {
        const auto& route = routes[i];
        const auto* segment_list = route.segments;
        if (ap_via_only) {
          PANet* net = dense_net_indices ? &pa_net_list[slot] : sparse_nets[slot];
          if (net == nullptr) {
            continue;
          }
          auto& ap = net->get_pa_pin_list()[route.pin_idx].get_access_point();
          if (ap.get_real_coord() == PlanarCoord(-1, -1) || ap.get_layer_idx() < 0) {
            RTLOG.error(Loc::current(), "The pin access point is invalid!");
          }
          const LayerCoord coord = ap.getRealLayerCoord();
          auto via = std::ranges::find_if(*segment_list, [&](const auto& segment) { return isAPViaSegment(segment, coord); });
          if (via != segment_list->end()) {
            emit(route.net_idx, *via);
          }
        } else {
          for (const auto& segment : *segment_list) {
            emit(route.net_idx, segment);
          }
        }
      }
    };
    std::vector<size_t> shape_offsets(slot_count + 1, 0);
#pragma omp parallel for schedule(static)
    for (size_t slot = 0; slot < slot_count; ++slot) {
      visit_net_segments(slot, [&](int32_t, const auto& segment) { shape_offsets[slot + 1] += RTDM.getNetDetailedShapeCount(segment); });
    }
    std::partial_sum(shape_offsets.begin(), shape_offsets.end(), shape_offsets.begin());

    const size_t patch_count = ap_via_only ? 0 : patches.size();
    std::vector<ids::Shape> result_shapes(shape_offsets.back() + patch_count);
#pragma omp parallel
    {
      std::vector<NetShape> shapes;
#pragma omp for schedule(static)
      for (size_t slot = 0; slot < slot_count; ++slot) {
        size_t offset = shape_offsets[slot];
        visit_net_segments(slot, [&](int32_t net, const auto& segment) {
          RTDM.getNetDetailedShapeList(net, segment, shapes);
          for (const NetShape& shape : shapes) {
            result_shapes[offset++] = RTI.getIDSShape(net, LayerRect(shape), shape.get_is_routing());
          }
        });
      }
    }
#pragma omp parallel for schedule(static)
    for (size_t i = 0; i < patch_count; i++) {
      const auto& [net_idx, patch] = patches[i];
      result_shapes[shape_offsets.back() + i] = RTI.getIDSShape(net_idx, patch->getRealLayerRect(), true);
    }
    return RTDE.getViolationList(env_shapes, result_shapes, checked_nets, {}, {}, DEProcType::kGet, DENetType::kRouteHybrid, &full_options, ap_via_only,
                                 checked_net_count);
  };

  std::vector<Violation> violation_list = check_routes(false);
  full_options.cluster_cache = nullptr;
  full_options.env_cluster_cache = &full_cluster_cache;
  std::vector<Violation> ap_violation_list = check_routes(true);
  violation_list.insert(violation_list.end(), std::make_move_iterator(ap_violation_list.begin()), std::make_move_iterator(ap_violation_list.end()));
  return violation_list;
}

std::vector<Violation> PinAccessor::getDirtyRouteViolationList(PAModel& pa_model, PABox& pa_box)
{
  DETask route_task;
  DETask ap_via_task;
  route_task.set_top_name(RTUTIL.getString("pa_box_", pa_box.get_pa_box_id().get_x(), "_", pa_box.get_pa_box_id().get_y(), "_dirty"));
  std::vector<bool> used_cuts(_cut_layer_interactions.size());
  std::vector<bool> used_routing(_routing_layer_costs.size());
  std::vector<NetShape> shapes;
  for (auto& [net_idx, pin_result_map] : pa_box.get_net_pin_env_result_map()) {
    route_task.get_need_checked_net_set().insert(net_idx);
    for (auto& [pin_idx, segment_set] : pin_result_map) {
      for (Segment<LayerCoord>* segment : segment_set) {
        route_task.get_net_result_map()[net_idx].push_back(segment);
        markSegmentLayers(*segment, used_cuts, used_routing, shapes);
      }
      AccessPoint& access_point = pa_model.get_pa_net_list()[net_idx].get_pa_pin_list()[pin_idx].get_access_point();
      if (access_point.get_real_coord() == PlanarCoord(-1, -1) || access_point.get_layer_idx() < 0) {
        RTLOG.error(Loc::current(), "The environment pin access point is invalid!");
      }
      LayerCoord access_coord = access_point.getRealLayerCoord();
      for (Segment<LayerCoord>* segment : segment_set) {
        if (isAPViaSegment(*segment, access_coord)) {
          ap_via_task.get_net_result_map()[net_idx].push_back(segment);
          break;
        }
      }
    }
  }
  for (auto& [net_idx, pin_patch_map] : pa_box.get_net_pin_env_patch_map()) {
    for (auto& [pin_idx, patch_set] : pin_patch_map) {
      for (EXTLayerRect* patch : patch_set) {
        route_task.get_net_patch_map()[net_idx].push_back(patch);
        used_routing[patch->get_layer_idx()] = true;
      }
    }
  }
  const auto needed_cuts = getPANeededCutMask(_cut_layer_interactions, _max_via_stack_cut_range, used_cuts, used_routing);
  std::vector<PAFixedShape> fixed_shapes;
  const auto& rect = pa_box.get_box_rect().get_real_rect();
  const auto query = [&](bool routing, int32_t layer) {
    RTDM.forEachFixedRect(routing, LayerRect(rect, layer), [&](int32_t net, EXTLayerRect* shape) { fixed_shapes.push_back({net, shape, routing}); });
  };
  for (size_t cut = 0; cut < needed_cuts.size(); ++cut) {
    if (needed_cuts[cut]) {
      query(false, cut);
    }
  }
  for (RoutingLayer& routing_layer : RTDM.getDatabase().get_routing_layer_list()) {
    query(true, routing_layer.get_layer_idx());
  }
  PAFixedGeometry fixed_geometry;
  fixed_geometry.build(std::move(fixed_shapes));
  for (const auto& shape : fixed_geometry.get_shape_list()) {
    auto& shapes = shape.net_idx == -1 ? route_task.get_env_shape_list() : route_task.get_net_pin_shape_map()[shape.net_idx];
    shapes.emplace_back(shape.rect, shape.is_routing);
  }
  for (const auto& [net_idx, shape_list] : route_task.get_net_pin_shape_map()) {
    (void) shape_list;
    route_task.get_need_checked_net_set().insert(net_idx);
  }
  ap_via_task.set_need_checked_net_set(route_task.get_need_checked_net_set());
  for (const auto& [net_idx, patch_list] : route_task.get_net_patch_map()) {
    (void) patch_list;
    route_task.get_need_checked_net_set().insert(net_idx);
  }
  for (RoutingLayer& layer : RTDM.getDatabase().get_routing_layer_list()) {
    route_task.get_check_region_list().emplace_back(rect, layer.get_layer_idx());
  }
  std::vector<Violation> owned_violation_list;
  for (Violation& violation : getRouteViolationList(route_task, ap_via_task)) {
    PABoxId owner_box_id = getPABoxId(pa_model, violation.get_violation_shape().get_real_rect().getMidPoint());
    if (owner_box_id.get_x() == pa_box.get_pa_box_id().get_x() && owner_box_id.get_y() == pa_box.get_pa_box_id().get_y()) {
      owned_violation_list.push_back(std::move(violation));
    }
  }
  return owned_violation_list;
}

// Summary and output.

void PinAccessor::updateSummary(PAModel& pa_model)
{
  int32_t micron_dbu = RTDM.getDatabase().get_micron_dbu();
  std::vector<std::vector<ViaMaster>>& layer_via_master_list = RTDM.getDatabase().get_layer_via_master_list();
  Summary& summary = RTDM.getDatabase().get_summary();

  std::map<int32_t, double>& routing_wire_length_map = summary.iter_pa_summary_map[pa_model.get_iter()].routing_wire_length_map;
  double& total_wire_length = summary.iter_pa_summary_map[pa_model.get_iter()].total_wire_length;
  std::map<int32_t, int32_t>& cut_via_num_map = summary.iter_pa_summary_map[pa_model.get_iter()].cut_via_num_map;
  int32_t& total_via_num = summary.iter_pa_summary_map[pa_model.get_iter()].total_via_num;
  std::map<int32_t, int32_t>& routing_patch_num_map = summary.iter_pa_summary_map[pa_model.get_iter()].routing_patch_num_map;
  int32_t& total_patch_num = summary.iter_pa_summary_map[pa_model.get_iter()].total_patch_num;
  std::map<int32_t, int32_t>& routing_violation_num_map = summary.iter_pa_summary_map[pa_model.get_iter()].routing_violation_num_map;
  int32_t& total_violation_num = summary.iter_pa_summary_map[pa_model.get_iter()].total_violation_num;

  routing_wire_length_map.clear();
  total_wire_length = 0;
  cut_via_num_map.clear();
  total_via_num = 0;
  routing_patch_num_map.clear();
  total_patch_num = 0;
  routing_violation_num_map.clear();
  total_violation_num = 0;

  const auto& access_results = pa_model.get_net_pin_access_results();
  const auto& access_patches = pa_model.get_net_pin_access_patches();
  const size_t routing_count = RTDM.getDatabase().get_routing_layer_list().size();
  const size_t cut_count = RTDM.getDatabase().get_cut_layer_list().size();
  struct Wire
  {
    int32_t layer_idx;
    int32_t length_dbu;
  };
  struct NetSliceTotals
  {
    std::vector<Wire> wires;
    std::vector<int64_t> vias;
    std::vector<int64_t> patches;
  };

  const size_t slice_count = std::clamp(access_results.size(), size_t(1), size_t(omp_get_max_threads()));
  std::vector<NetSliceTotals> slices(slice_count);
#pragma omp parallel for schedule(static)
  for (size_t slice = 0; slice < slice_count; ++slice) {
    auto& [wires, vias, patches] = slices[slice];
    vias.resize(cut_count);
    patches.resize(routing_count);
    const size_t net_end = access_results.size() * (slice + 1) / slice_count;
    for (size_t net_idx = access_results.size() * slice / slice_count; net_idx < net_end; ++net_idx) {
      for (const auto& segment_list : access_results[net_idx]) {
        for (const auto& segment : segment_list) {
          const auto& first = segment.get_first();
          const auto& second = segment.get_second();
          int32_t first_layer = first.get_layer_idx();
          int32_t second_layer = second.get_layer_idx();
          if (first_layer == second_layer) {
            wires.push_back({first_layer, RTUTIL.getManhattanDistance(first, second)});
          } else {
            RTUTIL.swapByASC(first_layer, second_layer);
            const auto& via_master_idx = segment.get_via_master_idx();
            for (int32_t layer = first_layer; layer < second_layer; ++layer) {
              if (static_cast<size_t>(layer) >= layer_via_master_list.size() || layer_via_master_list[layer].empty()) {
                continue;
              }
              const auto& masters = layer_via_master_list[layer];
              const bool use_selected = second_layer - first_layer == 1 && via_master_idx.isValid() && via_master_idx.get_below_layer_idx() == layer
                                        && static_cast<size_t>(via_master_idx.get_via_idx()) < masters.size();
              const auto& master = use_selected ? masters[via_master_idx.get_via_idx()] : masters.front();
              const int32_t cut_layer_idx = master.get_cut_layer_idx();
              if (static_cast<size_t>(cut_layer_idx) < vias.size()) {
                ++vias[cut_layer_idx];
              }
            }
          }
        }
      }
      for (const auto& patch_list : access_patches[net_idx]) {
        for (const auto& patch : patch_list) {
          ++patches[patch.get_layer_idx()];
        }
      }
    }
  }

  std::vector<double> wire_lengths(routing_count);
  std::vector<bool> has_wire(routing_count);
  std::vector<int64_t> vias(cut_count);
  std::vector<int64_t> patches(routing_count);
  for (const auto& slice : slices) {
    for (const auto& [layer_idx, length_dbu] : slice.wires) {
      const double length = static_cast<double>(length_dbu) / micron_dbu;
      wire_lengths[layer_idx] += length;
      has_wire[layer_idx] = true;
      total_wire_length += length;
    }
    for (size_t layer = 0; layer < cut_count; ++layer) {
      vias[layer] += slice.vias[layer];
    }
    for (size_t layer = 0; layer < routing_count; ++layer) {
      patches[layer] += slice.patches[layer];
    }
  }
  for (size_t layer = 0; layer < cut_count; ++layer) {
    if (vias[layer] != 0) {
      cut_via_num_map[layer] = vias[layer];
      total_via_num += vias[layer];
    }
  }
  for (size_t layer = 0; layer < routing_count; ++layer) {
    if (has_wire[layer]) {
      routing_wire_length_map[layer] = wire_lengths[layer];
    }
    if (patches[layer] != 0) {
      routing_patch_num_map[layer] = patches[layer];
      total_patch_num += patches[layer];
    }
  }
  for (Violation& violation : pa_model.get_route_violation_list()) {
    routing_violation_num_map[violation.get_violation_shape().get_layer_idx()]++;
    total_violation_num++;
  }
}

void PinAccessor::printSummary(PAModel& pa_model)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  std::vector<CutLayer>& cut_layer_list = RTDM.getDatabase().get_cut_layer_list();
  Summary& summary = RTDM.getDatabase().get_summary();

  std::map<int32_t, double>& routing_wire_length_map = summary.iter_pa_summary_map[pa_model.get_iter()].routing_wire_length_map;
  double& total_wire_length = summary.iter_pa_summary_map[pa_model.get_iter()].total_wire_length;
  std::map<int32_t, int32_t>& cut_via_num_map = summary.iter_pa_summary_map[pa_model.get_iter()].cut_via_num_map;
  int32_t& total_via_num = summary.iter_pa_summary_map[pa_model.get_iter()].total_via_num;
  std::map<int32_t, int32_t>& routing_patch_num_map = summary.iter_pa_summary_map[pa_model.get_iter()].routing_patch_num_map;
  int32_t& total_patch_num = summary.iter_pa_summary_map[pa_model.get_iter()].total_patch_num;
  std::map<int32_t, int32_t>& routing_violation_num_map = summary.iter_pa_summary_map[pa_model.get_iter()].routing_violation_num_map;
  int32_t& total_violation_num = summary.iter_pa_summary_map[pa_model.get_iter()].total_violation_num;

  fort::char_table routing_wire_length_map_table;
  {
    routing_wire_length_map_table.set_cell_text_align(fort::text_align::right);
    routing_wire_length_map_table << fort::header << "routing"
                                  << "wire_length"
                                  << "prop" << fort::endr;
    for (RoutingLayer& routing_layer : routing_layer_list) {
      routing_wire_length_map_table << routing_layer.get_layer_name() << routing_wire_length_map[routing_layer.get_layer_idx()]
                                    << RTUTIL.getPercentage(routing_wire_length_map[routing_layer.get_layer_idx()], total_wire_length) << fort::endr;
    }
    routing_wire_length_map_table << fort::header << "Total" << total_wire_length << RTUTIL.getPercentage(total_wire_length, total_wire_length) << fort::endr;
  }
  fort::char_table cut_via_num_map_table;
  {
    cut_via_num_map_table.set_cell_text_align(fort::text_align::right);
    cut_via_num_map_table << fort::header << "cut"
                          << "#via"
                          << "prop" << fort::endr;
    for (CutLayer& cut_layer : cut_layer_list) {
      cut_via_num_map_table << cut_layer.get_layer_name() << cut_via_num_map[cut_layer.get_layer_idx()]
                            << RTUTIL.getPercentage(cut_via_num_map[cut_layer.get_layer_idx()], total_via_num) << fort::endr;
    }
    cut_via_num_map_table << fort::header << "Total" << total_via_num << RTUTIL.getPercentage(total_via_num, total_via_num) << fort::endr;
  }
  fort::char_table routing_patch_num_map_table;
  {
    routing_patch_num_map_table.set_cell_text_align(fort::text_align::right);
    routing_patch_num_map_table << fort::header << "routing"
                                << "#patch"
                                << "prop" << fort::endr;
    for (RoutingLayer& routing_layer : routing_layer_list) {
      routing_patch_num_map_table << routing_layer.get_layer_name() << routing_patch_num_map[routing_layer.get_layer_idx()]
                                  << RTUTIL.getPercentage(routing_patch_num_map[routing_layer.get_layer_idx()], total_patch_num) << fort::endr;
    }
    routing_patch_num_map_table << fort::header << "Total" << total_patch_num << RTUTIL.getPercentage(total_patch_num, total_patch_num) << fort::endr;
  }
  fort::char_table routing_violation_num_map_table;
  {
    routing_violation_num_map_table.set_cell_text_align(fort::text_align::right);
    routing_violation_num_map_table << fort::header << "routing"
                                    << "#violation"
                                    << "prop" << fort::endr;
    for (RoutingLayer& routing_layer : routing_layer_list) {
      routing_violation_num_map_table << routing_layer.get_layer_name() << routing_violation_num_map[routing_layer.get_layer_idx()]
                                      << RTUTIL.getPercentage(routing_violation_num_map[routing_layer.get_layer_idx()], total_violation_num) << fort::endr;
    }
    routing_violation_num_map_table << fort::header << "Total" << total_violation_num << RTUTIL.getPercentage(total_violation_num, total_violation_num)
                                    << fort::endr;
  }
  RTUTIL.printTableList({routing_wire_length_map_table, cut_via_num_map_table, routing_patch_num_map_table});
  RTUTIL.printTableList({routing_violation_num_map_table});
}

void PinAccessor::outputNetCSV(PAModel& pa_model)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  Die& die = RTDM.getDatabase().get_die();
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  GridMap<PlanarRect>& gcell_map = RTDM.getDatabase().get_gcell_map();
  std::string& pa_temp_directory_path = RTDM.getConfig().pa_temp_directory_path;
  int32_t output_inter_result = RTDM.getConfig().output_inter_result;
  if (!output_inter_result) {
    return;
  }
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  int32_t detection_distance = RTDM.getDatabase().get_detection_distance();
  std::vector<GridMap<std::set<int32_t>>> layer_net_map(routing_layer_list.size());
  for (GridMap<std::set<int32_t>>& net_map : layer_net_map) {
    net_map.init(gcell_map.get_x_size(), gcell_map.get_y_size());
  }
  auto& access_results = pa_model.get_net_pin_access_results();
  for (int32_t net_idx = 0; net_idx < static_cast<int32_t>(access_results.size()); net_idx++) {
    for (auto& segment_list : access_results[net_idx]) {
      for (Segment<LayerCoord>& segment : segment_list) {
        int32_t first_layer_idx = segment.get_first().get_layer_idx();
        int32_t second_layer_idx = segment.get_second().get_layer_idx();
        RTUTIL.swapByASC(first_layer_idx, second_layer_idx);
        for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, segment)) {
          PlanarRect real_rect = RTUTIL.getEnlargedRect(net_shape, detection_distance);
          if (!RTUTIL.hasRegularRect(real_rect, die.get_real_rect())) {
            continue;
          }
          PlanarRect grid_rect = RTUTIL.getClosedGCellGridRect(RTUTIL.getRegularRect(real_rect, die.get_real_rect()), gcell_axis);
          for (int32_t x = grid_rect.get_ll_x(); x <= grid_rect.get_ur_x(); x++) {
            for (int32_t y = grid_rect.get_ll_y(); y <= grid_rect.get_ur_y(); y++) {
              for (int32_t layer_idx = first_layer_idx; layer_idx <= second_layer_idx; layer_idx++) {
                layer_net_map[layer_idx][x][y].insert(net_idx);
              }
            }
          }
        }
      }
    }
  }
  auto& access_patches = pa_model.get_net_pin_access_patches();
  for (size_t net_idx = 0; net_idx < access_patches.size(); ++net_idx) {
    for (auto& patch_list : access_patches[net_idx]) {
      for (EXTLayerRect& patch : patch_list) {
        PlanarRect real_rect = RTUTIL.getEnlargedRect(patch.get_real_rect(), detection_distance);
        if (!RTUTIL.hasRegularRect(real_rect, die.get_real_rect())) {
          continue;
        }
        PlanarRect grid_rect = RTUTIL.getClosedGCellGridRect(RTUTIL.getRegularRect(real_rect, die.get_real_rect()), gcell_axis);
        for (int32_t x = grid_rect.get_ll_x(); x <= grid_rect.get_ur_x(); x++) {
          for (int32_t y = grid_rect.get_ll_y(); y <= grid_rect.get_ur_y(); y++) {
            layer_net_map[patch.get_layer_idx()][x][y].insert(net_idx);
          }
        }
      }
    }
  }
  for (RoutingLayer& routing_layer : routing_layer_list) {
    std::ofstream* net_csv_file
        = RTUTIL.getOutputFileStream(RTUTIL.getString(pa_temp_directory_path, "net_map_", routing_layer.get_layer_name(), "_", pa_model.get_iter(), ".csv"));
    GridMap<std::set<int32_t>>& net_map = layer_net_map[routing_layer.get_layer_idx()];
    for (int32_t y = net_map.get_y_size() - 1; y >= 0; y--) {
      for (int32_t x = 0; x < net_map.get_x_size(); x++) {
        RTUTIL.pushStream(net_csv_file, net_map[x][y].size(), ",");
      }
      RTUTIL.pushStream(net_csv_file, "\n");
    }
    RTUTIL.closeFileStream(net_csv_file);
  }
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

void PinAccessor::outputViolationCSV(PAModel& pa_model)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  GridMap<PlanarRect>& gcell_map = RTDM.getDatabase().get_gcell_map();
  std::string& pa_temp_directory_path = RTDM.getConfig().pa_temp_directory_path;
  int32_t output_inter_result = RTDM.getConfig().output_inter_result;
  if (!output_inter_result) {
    return;
  }
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  std::vector<GridMap<int32_t>> layer_violation_map;
  layer_violation_map.resize(routing_layer_list.size());
  for (GridMap<int32_t>& violation_map : layer_violation_map) {
    violation_map.init(gcell_map.get_x_size(), gcell_map.get_y_size());
  }
  for (Violation& violation : pa_model.get_route_violation_list()) {
    EXTLayerRect& violation_shape = violation.get_violation_shape();
    PlanarRect& grid_rect = violation_shape.get_grid_rect();
    for (int32_t x = grid_rect.get_ll_x(); x <= grid_rect.get_ur_x(); x++) {
      for (int32_t y = grid_rect.get_ll_y(); y <= grid_rect.get_ur_y(); y++) {
        layer_violation_map[violation_shape.get_layer_idx()][x][y]++;
      }
    }
  }
  for (RoutingLayer& routing_layer : routing_layer_list) {
    std::ofstream* violation_csv_file = RTUTIL.getOutputFileStream(
        RTUTIL.getString(pa_temp_directory_path, "violation_map_", routing_layer.get_layer_name(), "_", pa_model.get_iter(), ".csv"));
    GridMap<int32_t>& violation_map = layer_violation_map[routing_layer.get_layer_idx()];
    for (int32_t y = violation_map.get_y_size() - 1; y >= 0; y--) {
      for (int32_t x = 0; x < violation_map.get_x_size(); x++) {
        RTUTIL.pushStream(violation_csv_file, violation_map[x][y], ",");
      }
      RTUTIL.pushStream(violation_csv_file, "\n");
    }
    RTUTIL.closeFileStream(violation_csv_file);
  }
  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

// Debugging.

void PinAccessor::debugPlotPAModel(PAModel& pa_model, std::string flag)
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  Die& die = RTDM.getDatabase().get_die();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  std::string& pa_temp_directory_path = RTDM.getConfig().pa_temp_directory_path;

  int32_t point_size = 5;

  GPGDS gp_gds;

  // base_region
  {
    GPStruct base_region_struct("base_region");
    base_region_struct.push(GPBoundary(die.get_real_rect(), 0, 0));
    gp_gds.addStruct(base_region_struct);
  }

  // gcell_axis
  {
    GPStruct gcell_axis_struct("gcell_axis");
    std::vector<int32_t> gcell_x_list = RTUTIL.getScaleList(die.get_real_ll_x(), die.get_real_ur_x(), gcell_axis.get_x_grid_list());
    std::vector<int32_t> gcell_y_list = RTUTIL.getScaleList(die.get_real_ll_y(), die.get_real_ur_y(), gcell_axis.get_y_grid_list());
    for (int32_t x : gcell_x_list) {
      GPPath gp_path;
      gp_path.set_layer_idx(0);
      gp_path.set_data_type(1);
      gp_path.set_segment(x, die.get_real_ll_y(), x, die.get_real_ur_y());
      gcell_axis_struct.push(gp_path);
    }
    for (int32_t y : gcell_y_list) {
      GPPath gp_path;
      gp_path.set_layer_idx(0);
      gp_path.set_data_type(1);
      gp_path.set_segment(die.get_real_ll_x(), y, die.get_real_ur_x(), y);
      gcell_axis_struct.push(gp_path);
    }
    gp_gds.addStruct(gcell_axis_struct);
  }

  // track_axis_struct
  {
    GPStruct track_axis_struct("track_axis_struct");
    for (RoutingLayer& routing_layer : routing_layer_list) {
      std::vector<int32_t> x_list = RTUTIL.getScaleList(die.get_real_ll_x(), die.get_real_ur_x(), routing_layer.getXTrackGridList());
      std::vector<int32_t> y_list = RTUTIL.getScaleList(die.get_real_ll_y(), die.get_real_ur_y(), routing_layer.getYTrackGridList());
      for (int32_t x : x_list) {
        GPPath gp_path;
        gp_path.set_data_type(static_cast<int32_t>(GPDataType::kAxis));
        gp_path.set_segment(x, die.get_real_ll_y(), x, die.get_real_ur_y());
        gp_path.set_layer_idx(RTGP.getGDSIdxByRouting(routing_layer.get_layer_idx()));
        track_axis_struct.push(gp_path);
      }
      for (int32_t y : y_list) {
        GPPath gp_path;
        gp_path.set_data_type(static_cast<int32_t>(GPDataType::kAxis));
        gp_path.set_segment(die.get_real_ll_x(), y, die.get_real_ur_x(), y);
        gp_path.set_layer_idx(RTGP.getGDSIdxByRouting(routing_layer.get_layer_idx()));
        track_axis_struct.push(gp_path);
      }
    }
    gp_gds.addStruct(track_axis_struct);
  }

  // fixed_rect
  auto& type_layer_fixed_rect_rtree_map = RTDM.getDatabase().get_type_layer_fixed_rect_rtree_map();
  for (bool is_routing : {false, true}) {
    for (auto& [layer_idx, fixed_rect_rtree] : type_layer_fixed_rect_rtree_map[is_routing]) {
      std::map<int32_t, GPStruct> net_fixed_rect_struct_map;
      for (const auto& [rect, net_fixed_rect] : fixed_rect_rtree) {
        auto [net_idx, fixed_rect] = net_fixed_rect;
        auto struct_iter = net_fixed_rect_struct_map.try_emplace(net_idx, RTUTIL.getString("fixed_rect(net_", net_idx, ")")).first;
        int32_t gds_layer_idx = is_routing ? RTGP.getGDSIdxByRouting(layer_idx) : RTGP.getGDSIdxByCut(layer_idx);
        struct_iter->second.push(GPBoundary(fixed_rect->get_real_rect(), gds_layer_idx, static_cast<int32_t>(GPDataType::kShape)));
      }
      for (auto& [net_idx, fixed_rect_struct] : net_fixed_rect_struct_map) {
        gp_gds.addStruct(fixed_rect_struct);
      }
    }
  }

  // access_point
  for (PANet& pa_net : pa_model.get_pa_net_list()) {
    GPStruct access_point_struct(RTUTIL.getString("access_point(net_", pa_net.get_net_idx(), ")"));
    for (PAPin& pa_pin : pa_net.get_pa_pin_list()) {
      for (AccessPoint& access_point : pa_pin.get_access_point_list()) {
        access_point_struct.push(GPBoundary(RTUTIL.getEnlargedRect(access_point.get_real_coord(), point_size),
                                            RTGP.getGDSIdxByRouting(access_point.get_layer_idx()), static_cast<int32_t>(GPDataType::kAccessPoint)));
      }
    }
    gp_gds.addStruct(access_point_struct);
  }

  // access result
  auto& access_results = pa_model.get_net_pin_access_results();
  for (int32_t net_idx = 0; net_idx < static_cast<int32_t>(access_results.size()); net_idx++) {
    GPStruct access_result_struct(RTUTIL.getString("access_result(net_", net_idx, ")"));
    bool has_access_result = false;
    auto& pin_results = access_results[net_idx];
    auto& pin_list = pa_model.get_pa_net_list()[net_idx].get_pa_pin_list();
    for (size_t pin_idx = 0; pin_idx < pin_results.size(); pin_idx++) {
      auto& segment_list = pin_results[pin_idx];
      has_access_result |= !segment_list.empty() || pin_list[pin_idx].has_empty_access_result();
      for (Segment<LayerCoord>& segment : segment_list) {
        for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, segment)) {
          int32_t gds_layer_idx
              = net_shape.get_is_routing() ? RTGP.getGDSIdxByRouting(net_shape.get_layer_idx()) : RTGP.getGDSIdxByCut(net_shape.get_layer_idx());
          access_result_struct.push(GPBoundary(net_shape.get_rect(), gds_layer_idx, static_cast<int32_t>(GPDataType::kDetailedPath)));
        }
      }
    }
    if (has_access_result) {
      gp_gds.addStruct(access_result_struct);
    }
  }

  // access patch
  auto& access_patches = pa_model.get_net_pin_access_patches();
  for (size_t net_idx = 0; net_idx < access_patches.size(); ++net_idx) {
    const auto& pins = pa_model.get_pa_net_list()[net_idx].get_pa_pin_list();
    if (std::none_of(pins.begin(), pins.end(), [](const PAPin& pin) { return pin.has_access_patch_entry(); })) {
      continue;
    }
    GPStruct access_patch_struct(RTUTIL.getString("access_patch(net_", net_idx, ")"));
    for (auto& patch_list : access_patches[net_idx]) {
      for (EXTLayerRect& patch : patch_list) {
        access_patch_struct.push(GPBoundary(patch.get_real_rect(), RTGP.getGDSIdxByRouting(patch.get_layer_idx()), static_cast<int32_t>(GPDataType::kPatch)));
      }
    }
    gp_gds.addStruct(access_patch_struct);
  }

  // violation
  {
    for (Violation& violation : pa_model.get_route_violation_list()) {
      GPStruct violation_struct(RTUTIL.getString("violation_", GetViolationTypeName()(violation.get_violation_type())));
      EXTLayerRect& violation_shape = violation.get_violation_shape();

      int32_t gds_layer_idx
          = violation.get_is_routing() ? RTGP.getGDSIdxByRouting(violation_shape.get_layer_idx()) : RTGP.getGDSIdxByCut(violation_shape.get_layer_idx());
      violation_struct.push(GPBoundary(violation_shape.get_real_rect(), gds_layer_idx, static_cast<int32_t>(GPDataType::kRouteViolation)));
      gp_gds.addStruct(violation_struct);
    }
  }

  std::string gds_file_path = RTUTIL.getString(pa_temp_directory_path, flag, "_pa_model.gds");
  RTGP.plot(gp_gds, gds_file_path);
}

void PinAccessor::debugPlotPABox(PABox& pa_box, std::string flag)
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();
  std::string& pa_temp_directory_path = RTDM.getConfig().pa_temp_directory_path;

  PlanarRect box_real_rect = pa_box.get_box_rect().get_real_rect();

  int32_t point_size = 5;

  GPGDS gp_gds;

  // base_region
  {
    GPStruct base_region_struct("base_region");
    base_region_struct.push(GPBoundary(box_real_rect, 0, 0));
    gp_gds.addStruct(base_region_struct);
  }

  // gcell_axis
  {
    GPStruct gcell_axis_struct("gcell_axis");
    for (int32_t x : RTUTIL.getScaleList(box_real_rect.get_ll_x(), box_real_rect.get_ur_x(), gcell_axis.get_x_grid_list())) {
      GPPath gp_path;
      gp_path.set_layer_idx(0);
      gp_path.set_data_type(1);
      gp_path.set_segment(x, box_real_rect.get_ll_y(), x, box_real_rect.get_ur_y());
      gcell_axis_struct.push(gp_path);
    }
    for (int32_t y : RTUTIL.getScaleList(box_real_rect.get_ll_y(), box_real_rect.get_ur_y(), gcell_axis.get_y_grid_list())) {
      GPPath gp_path;
      gp_path.set_layer_idx(0);
      gp_path.set_data_type(1);
      gp_path.set_segment(box_real_rect.get_ll_x(), y, box_real_rect.get_ur_x(), y);
      gcell_axis_struct.push(gp_path);
    }
    gp_gds.addStruct(gcell_axis_struct);
  }

  // box_track_axis
  {
    GPStruct box_track_axis_struct("box_track_axis");
    PlanarCoord& real_ll = box_real_rect.get_ll();
    PlanarCoord& real_ur = box_real_rect.get_ur();
    ScaleAxis& box_track_axis = pa_box.get_box_track_axis();
    std::vector<int32_t> x_list = RTUTIL.getScaleList(real_ll.get_x(), real_ur.get_x(), box_track_axis.get_x_grid_list());
    std::vector<int32_t> y_list = RTUTIL.getScaleList(real_ll.get_y(), real_ur.get_y(), box_track_axis.get_y_grid_list());
    for (int32_t layer_idx = 0; layer_idx < static_cast<int32_t>(routing_layer_list.size()); layer_idx++) {
      for (int32_t x : x_list) {
        GPPath gp_path;
        gp_path.set_data_type(static_cast<int32_t>(GPDataType::kAxis));
        gp_path.set_segment(x, real_ll.get_y(), x, real_ur.get_y());
        gp_path.set_layer_idx(RTGP.getGDSIdxByRouting(layer_idx));
        box_track_axis_struct.push(gp_path);
      }
      for (int32_t y : y_list) {
        GPPath gp_path;
        gp_path.set_data_type(static_cast<int32_t>(GPDataType::kAxis));
        gp_path.set_segment(real_ll.get_x(), y, real_ur.get_x(), y);
        gp_path.set_layer_idx(RTGP.getGDSIdxByRouting(layer_idx));
        box_track_axis_struct.push(gp_path);
      }
    }
    gp_gds.addStruct(box_track_axis_struct);
  }

  // fixed_rect
  {
    std::map<int32_t, GPStruct> net_fixed_rect_struct_map;
    for (const PAFixedShape& shape : pa_box.get_fixed_geometry().get_shape_list()) {
      auto [iter, inserted] = net_fixed_rect_struct_map.try_emplace(shape.net_idx, RTUTIL.getString("fixed_rect(net_", shape.net_idx, ")"));
      int32_t gds_layer_idx = shape.is_routing ? RTGP.getGDSIdxByRouting(shape.rect->get_layer_idx()) : RTGP.getGDSIdxByCut(shape.rect->get_layer_idx());
      iter->second.push(GPBoundary(shape.rect->get_real_rect(), gds_layer_idx, static_cast<int32_t>(GPDataType::kShape)));
    }
    for (auto& [net_idx, fixed_rect_struct] : net_fixed_rect_struct_map) {
      gp_gds.addStruct(fixed_rect_struct);
    }
  }

  // access_point
  for (auto& [net_idx, access_point_set] : pa_box.get_net_access_point_map()) {
    GPStruct access_point_struct(RTUTIL.getString("access_point(net_", net_idx, ")"));
    for (AccessPoint* access_point : access_point_set) {
      access_point_struct.push(GPBoundary(RTUTIL.getEnlargedRect(access_point->get_real_coord(), point_size),
                                          RTGP.getGDSIdxByRouting(access_point->get_layer_idx()), static_cast<int32_t>(GPDataType::kAccessPoint)));
    }
    gp_gds.addStruct(access_point_struct);
  }

  // access result
  for (auto& [net_idx, pin_access_result_map] : pa_box.get_net_pin_env_result_map()) {
    GPStruct access_result_struct(RTUTIL.getString("access_result(net_", net_idx, ")"));
    for (auto& [pin_idx, segment_set] : pin_access_result_map) {
      for (Segment<LayerCoord>* segment : segment_set) {
        for (NetShape& net_shape : RTDM.getNetDetailedShapeList(net_idx, *segment)) {
          int32_t gds_layer_idx
              = net_shape.get_is_routing() ? RTGP.getGDSIdxByRouting(net_shape.get_layer_idx()) : RTGP.getGDSIdxByCut(net_shape.get_layer_idx());
          access_result_struct.push(GPBoundary(net_shape.get_rect(), gds_layer_idx, static_cast<int32_t>(GPDataType::kShape)));
        }
      }
    }
    gp_gds.addStruct(access_result_struct);
  }

  // access patch
  for (auto& [net_idx, pin_access_patch_map] : pa_box.get_net_pin_env_patch_map()) {
    GPStruct access_patch_struct(RTUTIL.getString("access_patch(net_", net_idx, ")"));
    for (auto& [pin_idx, patch_set] : pin_access_patch_map) {
      for (EXTLayerRect* patch : patch_set) {
        access_patch_struct.push(GPBoundary(patch->get_real_rect(), RTGP.getGDSIdxByRouting(patch->get_layer_idx()), static_cast<int32_t>(GPDataType::kShape)));
      }
    }
    gp_gds.addStruct(access_patch_struct);
  }

  // layer_node_map
  {
    std::vector<GridMap<PANode>>& layer_node_map = pa_box.get_layer_node_map();
    // pa_node_map
    {
      GPStruct pa_node_map_struct("pa_node_map");
      for (GridMap<PANode>& pa_node_map : layer_node_map) {
        for (int32_t grid_x = 0; grid_x < pa_node_map.get_x_size(); grid_x++) {
          for (int32_t grid_y = 0; grid_y < pa_node_map.get_y_size(); grid_y++) {
            PANode& pa_node = pa_node_map[grid_x][grid_y];
            PlanarRect real_rect = RTUTIL.getEnlargedRect(pa_node.get_planar_coord(), point_size);
            int32_t y_reduced_span = std::max(1, real_rect.getYSpan() / 12);
            int32_t y = real_rect.get_ur_y();

            GPBoundary gp_boundary;
            switch (pa_node.get_state()) {
              case PANodeState::kNone:
                gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kNone));
                break;
              case PANodeState::kOpen:
                gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kOpen));
                break;
              case PANodeState::kClose:
                gp_boundary.set_data_type(static_cast<int32_t>(GPDataType::kClose));
                break;
              default:
                RTLOG.error(Loc::current(), "The type is error!");
                break;
            }
            gp_boundary.set_rect(real_rect);
            gp_boundary.set_layer_idx(RTGP.getGDSIdxByRouting(pa_node.get_layer_idx()));
            pa_node_map_struct.push(gp_boundary);

            int32_t gds_layer_idx = gp_boundary.get_layer_idx();
            int32_t text_type = static_cast<int32_t>(GPDataType::kInfo);
            y -= y_reduced_span;
            pa_node_map_struct.push(GPText(gds_layer_idx, text_type, GPTextPresentation::kLeftMiddle, PlanarCoord(real_rect.get_ll_x(), y),
                                           RTUTIL.getString("(", pa_node.get_x(), " , ", pa_node.get_y(), " , ", pa_node.get_layer_idx(), ")")));

            y -= y_reduced_span;
            pa_node_map_struct.push(GPText(gds_layer_idx, text_type, GPTextPresentation::kLeftMiddle, PlanarCoord(real_rect.get_ll_x(), y),
                                           RTUTIL.getString("(", grid_x, " , ", grid_y, " , ", pa_node.get_layer_idx(), ")")));

            y -= y_reduced_span;
            pa_node_map_struct.push(
                GPText(gds_layer_idx, text_type, GPTextPresentation::kLeftMiddle, PlanarCoord(real_rect.get_ll_x(), y), "orient_fixed_rect_map: "));

            const auto fixed_rect_set = pa_box.getOrientFixedRectSet(pa_node);
            if (!fixed_rect_set.empty()) {
              y -= y_reduced_span;
              std::string orient_fixed_rect_map_info_message = "--";
              for (auto& [orient, net_idx] : fixed_rect_set) {
                orient_fixed_rect_map_info_message += RTUTIL.getString("(", GetOrientationName()(orient), ",", net_idx, ")");
              }
              pa_node_map_struct.push(GPText(gds_layer_idx, text_type, GPTextPresentation::kLeftMiddle, PlanarCoord(real_rect.get_ll_x(), y),
                                             std::move(orient_fixed_rect_map_info_message)));
            }

            y -= y_reduced_span;
            pa_node_map_struct.push(
                GPText(gds_layer_idx, text_type, GPTextPresentation::kLeftMiddle, PlanarCoord(real_rect.get_ll_x(), y), "orient_routed_rect_map: "));

            const auto routed_rect_map = pa_box.getOrientRoutedRectMap(pa_node);
            if (!routed_rect_map.empty()) {
              y -= y_reduced_span;
              std::string orient_routed_rect_map_info_message = "--";
              for (const auto& [orient_net, count] : routed_rect_map) {
                auto [orient, net_idx] = orient_net;
                orient_routed_rect_map_info_message += RTUTIL.getString("(", GetOrientationName()(orient), ",", net_idx, ",", count, ")");
              }
              pa_node_map_struct.push(GPText(gds_layer_idx, text_type, GPTextPresentation::kLeftMiddle, PlanarCoord(real_rect.get_ll_x(), y),
                                             std::move(orient_routed_rect_map_info_message)));
            }

            y -= y_reduced_span;
            pa_node_map_struct.push(
                GPText(gds_layer_idx, text_type, GPTextPresentation::kLeftMiddle, PlanarCoord(real_rect.get_ll_x(), y), "orient_violation_number_map: "));

            if (pa_node.hasViolation()) {
              y -= y_reduced_span;
              std::string orient_violation_number_map_info_message = "--";
              for (Orientation orient : PANode::kOrientationList) {
                if (pa_node.getViolationNumber(orient) != 0) {
                  orient_violation_number_map_info_message += RTUTIL.getString("(", GetOrientationName()(orient), ",", true, ")");
                }
              }
              pa_node_map_struct.push(GPText(gds_layer_idx, text_type, GPTextPresentation::kLeftMiddle, PlanarCoord(real_rect.get_ll_x(), y),
                                             std::move(orient_violation_number_map_info_message)));
            }
          }
        }
      }
      gp_gds.addStruct(pa_node_map_struct);
    }

    // neighbor_map
    {
      GPStruct neighbor_map_struct("neighbor_map");
      for (GridMap<PANode>& pa_node_map : layer_node_map) {
        for (int32_t grid_x = 0; grid_x < pa_node_map.get_x_size(); grid_x++) {
          for (int32_t grid_y = 0; grid_y < pa_node_map.get_y_size(); grid_y++) {
            PANode& pa_node = pa_node_map[grid_x][grid_y];
            PlanarRect real_rect = RTUTIL.getEnlargedRect(pa_node.get_planar_coord(), point_size);

            int32_t ll_x = real_rect.get_ll_x();
            int32_t ll_y = real_rect.get_ll_y();
            int32_t ur_x = real_rect.get_ur_x();
            int32_t ur_y = real_rect.get_ur_y();
            int32_t mid_x = (ll_x + ur_x) / 2;
            int32_t mid_y = (ll_y + ur_y) / 2;
            int32_t x_reduced_span = (ur_x - ll_x) / 4;
            int32_t y_reduced_span = (ur_y - ll_y) / 4;

            for (Orientation orientation : PANode::kOrientationList) {
              if (!pa_node.hasNeighbor(orientation)) {
                continue;
              }
              GPPath gp_path;
              switch (orientation) {
                case Orientation::kEast:
                  gp_path.set_segment(ur_x - x_reduced_span, mid_y, ur_x, mid_y);
                  break;
                case Orientation::kSouth:
                  gp_path.set_segment(mid_x, ll_y, mid_x, ll_y + y_reduced_span);
                  break;
                case Orientation::kWest:
                  gp_path.set_segment(ll_x, mid_y, ll_x + x_reduced_span, mid_y);
                  break;
                case Orientation::kNorth:
                  gp_path.set_segment(mid_x, ur_y - y_reduced_span, mid_x, ur_y);
                  break;
                case Orientation::kAbove:
                  gp_path.set_segment(ur_x - x_reduced_span, ur_y - y_reduced_span, ur_x, ur_y);
                  break;
                case Orientation::kBelow:
                  gp_path.set_segment(ll_x, ll_y, ll_x + x_reduced_span, ll_y + y_reduced_span);
                  break;
                default:
                  RTLOG.error(Loc::current(), "The orientation is oblique!");
                  break;
              }
              gp_path.set_layer_idx(RTGP.getGDSIdxByRouting(pa_node.get_layer_idx()));
              gp_path.set_width(std::min(x_reduced_span, y_reduced_span) / 2);
              gp_path.set_data_type(static_cast<int32_t>(GPDataType::kNeighbor));
              neighbor_map_struct.push(gp_path);
            }
          }
        }
      }
      gp_gds.addStruct(neighbor_map_struct);
    }
  }

  // layer_shadow_map
  {
    std::vector<PAShadow>& layer_shadow_map = pa_box.get_layer_shadow_map();
    for (int32_t layer_idx = 0; layer_idx < static_cast<int32_t>(routing_layer_list.size()); layer_idx++) {
      PAShadow& pa_shadow = layer_shadow_map[layer_idx];

      std::map<int32_t, std::set<PlanarRect, CmpPlanarRectByXASC>> net_fixed_rect_map;
      for (const auto& [bg_rect, net_idx] : pa_shadow.get_fixed_rect_rtree()) {
        BGRectInt rect = bg_rect;
        net_fixed_rect_map[net_idx].insert(RTUTIL.convertToPlanarRect(rect));
      }
      for (const auto& [net_idx, rect_set] : net_fixed_rect_map) {
        GPStruct fixed_rect_struct(RTUTIL.getString("shadow_fixed_rect(net_", net_idx, ")"));
        for (const PlanarRect& rect : rect_set) {
          fixed_rect_struct.push(GPBoundary(rect, RTGP.getGDSIdxByRouting(layer_idx), static_cast<int32_t>(GPDataType::kShadow)));
        }
        gp_gds.addStruct(fixed_rect_struct);
      }

      for (const auto& [net_idx, rect_set] : pa_shadow.get_net_routed_rect_map()) {
        GPStruct routed_rect_struct(RTUTIL.getString("shadow_routed_rect(net_", net_idx, ")"));
        for (const auto& [rect, count] : rect_set) {
          (void) count;
          routed_rect_struct.push(GPBoundary(rect, RTGP.getGDSIdxByRouting(layer_idx), static_cast<int32_t>(GPDataType::kShadow)));
        }
        gp_gds.addStruct(routed_rect_struct);
      }
    }
  }

  // task
  for (int32_t task_idx : pa_box.get_task_order_list()) {
    PATask* pa_task = &pa_box.get_pa_task_list()[task_idx];
    GPStruct task_struct(RTUTIL.getString("task(net_", pa_task->get_net_idx(), ")"));

    for (const PAGroup& pa_group : pa_task->get_pa_group_list()) {
      for (const LayerCoord& coord : pa_group.get_coord_list()) {
        task_struct.push(
            GPBoundary(RTUTIL.getEnlargedRect(coord, point_size), RTGP.getGDSIdxByRouting(coord.get_layer_idx()), static_cast<int32_t>(GPDataType::kKey)));
      }
    }
    {
      // bounding_box
      task_struct.push(GPBoundary(pa_task->get_bounding_box(), 0, 2));
    }
    for (Segment<LayerCoord>& segment : pa_box.get_curr_result().get_task_result_list()[pa_task->get_task_idx()].get_segment_list()) {
      for (NetShape& net_shape : RTDM.getNetDetailedShapeList(pa_task->get_net_idx(), segment)) {
        int32_t gds_layer_idx
            = net_shape.get_is_routing() ? RTGP.getGDSIdxByRouting(net_shape.get_layer_idx()) : RTGP.getGDSIdxByCut(net_shape.get_layer_idx());
        task_struct.push(GPBoundary(net_shape.get_rect(), gds_layer_idx, static_cast<int32_t>(GPDataType::kDetailedPath)));
      }
    }
    for (EXTLayerRect& patch : pa_box.get_curr_result().get_task_result_list()[pa_task->get_task_idx()].get_patch_list()) {
      task_struct.push(GPBoundary(patch.get_real_rect(), RTGP.getGDSIdxByRouting(patch.get_layer_idx()), static_cast<int32_t>(GPDataType::kPatch)));
    }
    gp_gds.addStruct(task_struct);
  }

  // violation
  {
    for (Violation& violation : pa_box.get_curr_result().get_route_violation_list()) {
      GPStruct violation_struct(RTUTIL.getString("violation_", GetViolationTypeName()(violation.get_violation_type())));
      EXTLayerRect& violation_shape = violation.get_violation_shape();

      int32_t gds_layer_idx
          = violation.get_is_routing() ? RTGP.getGDSIdxByRouting(violation_shape.get_layer_idx()) : RTGP.getGDSIdxByCut(violation_shape.get_layer_idx());
      violation_struct.push(GPBoundary(violation_shape.get_real_rect(), gds_layer_idx, static_cast<int32_t>(GPDataType::kRouteViolation)));
      gp_gds.addStruct(violation_struct);
    }
    for (Violation& violation : pa_box.get_patch_state().get_patch_violation_list()) {
      GPStruct violation_struct(RTUTIL.getString("violation_", GetViolationTypeName()(violation.get_violation_type())));
      EXTLayerRect& violation_shape = violation.get_violation_shape();

      int32_t gds_layer_idx
          = violation.get_is_routing() ? RTGP.getGDSIdxByRouting(violation_shape.get_layer_idx()) : RTGP.getGDSIdxByCut(violation_shape.get_layer_idx());
      violation_struct.push(GPBoundary(violation_shape.get_real_rect(), gds_layer_idx, static_cast<int32_t>(GPDataType::kPatchViolation)));
      gp_gds.addStruct(violation_struct);
    }
  }

  std::string gds_file_path
      = RTUTIL.getString(pa_temp_directory_path, flag, "_pa_box_", pa_box.get_pa_box_id().get_x(), "_", pa_box.get_pa_box_id().get_y(), ".gds");
  RTGP.plot(gp_gds, gds_file_path);
}

}  // namespace irt
