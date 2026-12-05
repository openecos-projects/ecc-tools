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
#include "GRRefinementCore.hpp"

#include <atomic>
#include <iterator>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <ranges>
#include <stdexcept>

#include "DataManager.hpp"
#include "ScaleAxis.hpp"
#include "Utility.hpp"
#include "flute3/flute.h"

namespace irt {

GRGlobalRisk::GRGlobalRisk(const GRGridGraph& grid, const GRParams& params, const std::vector<GRNet>& nets, RoutingSearchWorkers* workers)
    : grid_(grid),
      via_demand_(params.via_demand),
      reduction_threads_(workers ? int(std::min<size_t>(8, workers->size())) : 1),
      hidden_dense_(size_t(grid.getXSize()) * grid.getYSize() * grActiveLayerCount(grid), 0.0),
      edge_watchers_(hidden_dense_.size())
{
  if (nets.size() > std::numeric_limits<uint32_t>::max()) {
    throw std::length_error("Too many nets for GR edge watchers");
  }
  footprints_.resize(nets.size());
  grForEachNet(nets.size(), workers, [&](size_t i) { footprints_[i] = footprint(nets[i], nets[i].get_tree()); });

  auto visit = [&](const GRRiskFootprint& fp, auto&& apply) {
    visitGRUsageUnion(std::array{&fp.regular, &fp.exempt}, [&](const auto& edge, const auto& usage) {
      const size_t index = grEdgeIndex(grid_, edge);
      if (index != kGRInvalidEdgeIndex) {
        apply(index, usage[1]);
      }
    });
  };
  {
    std::vector<uint32_t> degrees(edge_watchers_.size());
    if (workers && workers->size() > 1 && footprints_.size() >= 4096) {
      grForEachNet(footprints_.size(), workers, [&](size_t owner) {
        visit(footprints_[owner], [&](size_t index, double) { std::atomic_ref(degrees[index]).fetch_add(1, std::memory_order_relaxed); });
      });
    } else {
      for (const auto& fp : footprints_) {
        visit(fp, [&](size_t index, double) { ++degrees[index]; });
      }
    }
    grForEachNet(degrees.size(), workers, [&](size_t index) { edge_watchers_[index].reserve(degrees[index]); });
  }
  for (size_t owner = 0; owner < footprints_.size(); ++owner) {
    visit(footprints_[owner], [&](size_t index, double hidden) {
      edge_watchers_[index].push_back(static_cast<uint32_t>(owner));
      if (hidden != 0.0) {
        hidden_dense_[index] += hidden;
      }
    });
  }
}

void GRFlatEdgeMap::mergeVias(std::vector<GRWireEdgeId>& vias, double amount)
{
  if (vias.empty()) {
    return;
  }
  std::sort(vias.begin(), vias.end());
  // Via projections and planar wire usage are disjoint because wires occupy both endpoints.
  size_t wire = entries_.size();
  size_t via = vias.size();
  size_t out = wire + via;
  entries_.resize(out);
  while (via != 0) {
    if (wire != 0 && vias[via - 1] < entries_[wire - 1].first) {
      entries_[--out] = entries_[--wire];
    } else {
      assert(wire == 0 || !grSameEdge(vias[via - 1], entries_[wire - 1].first));
      entries_[--out] = {vias[--via], 0.0 + amount};
    }
  }
}

GRRiskFootprint GRGlobalRisk::footprint(const GRNet& net, const GRTree& tree) const
{
  GRRiskFootprint result;
  std::vector<GRWireEdgeId> vias;
  net.visitUsage(
      grid_, tree, [&](const auto& edge) { result.regular.appendSorted(edge, 1.0); }, [&](const auto& edge) { vias.push_back(edge); },
      [&](const auto& edge) { result.exempt.appendSorted(edge, 1.0); });
  result.regular.mergeVias(vias, via_demand_);
  return result;
}

void GRGlobalRisk::updateOwner(size_t index, uint32_t owner, bool add)
{
  auto& owners = edge_watchers_[index];
  const auto pos = std::lower_bound(owners.begin(), owners.end(), owner);
  if (add) {
    owners.insert(pos, owner);
  } else {
    owners.erase(pos);
  }
}

double GRGlobalRisk::priority(size_t owner, bool filter, bool overflow_only) const
{
  const auto& footprint = get(owner);
  double result = 0;
  bool eligible = !filter;
  auto accumulate = [&](const GRWireEdge& edge, double hidden, double regular, double exempt) {
    const double current = edge.getDemand();
    const double supply = edge.getUsableSupply();
    if (!eligible) {
      const bool overflow = current > supply;
      eligible = overflow_only ? regular > 0 && overflow : overflow || (supply <= 0.0 && hidden > 0.0) || (supply > 0.0 && current + hidden >= 0.90 * supply);
    }
    const double without = current - regular;
    result += grGlobalPressure(supply, current) - grGlobalPressure(supply, without);
    if (hidden != 0.0 || exempt != 0.0) {
      result += grAPPressure(supply, current, hidden) - grAPPressure(supply, without, hidden - exempt);
    }
  };

  if (footprint.exempt.empty()) {
    const int32_t bottom = grid_.getBottomLayerIdx();
    const int32_t top = grid_.getTopLayerIdx();
    const size_t x_size = grid_.getXSize();
    const size_t y_size = grid_.getYSize();
    int32_t layer = -1;
    const GridMap<GRWireEdge>* edges = nullptr;
    const double* hidden = nullptr;
    for (const auto& [id, own] : footprint.regular) {
      if (id.layer_idx != layer) {
        layer = id.layer_idx;
        edges = &grid_.getEdgeMap(layer);
        const int32_t active = grActiveLayer(layer, bottom, top);
        hidden = active >= 0 ? hidden_dense_.data() + size_t(active) * x_size * y_size : nullptr;
      }
      accumulate((*edges)[id.x][id.y], hidden ? hidden[size_t(id.x) * y_size + id.y] : 0.0, own, 0.0);
    }
  } else {
    visitGRUsageUnion(std::array{&footprint.regular, &footprint.exempt},
                      [&](const auto& id, const auto& own) { accumulate(grid_.getWireEdge(id), hiddenAt(id), own[0], own[1]); });
  }

  return eligible ? result : 0.0;
}

GRRiskChange GRGlobalRisk::preview(size_t owner, const GRRiskFootprint& candidate, const GRSearchDemand* ripped) const
{
  return previewImpl(owner, candidate, false, ripped);
}

GRRiskChange GRGlobalRisk::previewUnripped(size_t owner, const GRRiskFootprint& candidate) const
{
  return previewImpl(owner, candidate, true, nullptr);
}

GRRiskChange GRGlobalRisk::previewImpl(size_t owner, const GRRiskFootprint& candidate, bool unripped, const GRSearchDemand* ripped) const
{
  const auto& old = get(owner);
  GRRiskChange delta;
  visitGRUsageUnion(std::array{&old.regular, &old.exempt, &candidate.regular, &candidate.exempt}, [&](const auto& id, const auto& usage) {
    if (usage[0] == usage[2] && usage[1] == usage[3]) {
      return;
    }
    const auto& edge = grid_.getWireEdge(id);
    const double supply = edge.getUsableSupply();
    const double demand = edge.getDemand();
    const double before = unripped || ripped ? demand : demand + usage[0];
    const double background = ripped ? ripped->get(id, demand) : (unripped ? demand - usage[0] : demand);
    const double after = background + usage[2];
    const double hidden_before = hiddenAt(id);
    const double hidden_after = hidden_before - usage[1] + usage[3];
    const double native_delta = grGlobalPressure(supply, after) - grGlobalPressure(supply, before);
    delta.native += native_delta;
    delta.ap += grAPPressure(supply, after, hidden_after) - grAPPressure(supply, before, hidden_before);
    delta.overflow += std::max(0.0, after - supply) - std::max(0.0, before - supply);
  });
  return delta;
}

std::vector<GRWireEdgeId> GRGlobalRisk::changedEdges(size_t owner, const GRRiskFootprint& candidate) const
{
  const auto& old = get(owner);
  std::vector<GRWireEdgeId> changed;
  visitGRUsageUnion(std::array{&old.regular, &old.exempt, &candidate.regular, &candidate.exempt}, [&](const auto& edge, const auto& usage) {
    if (usage[0] != usage[2] || usage[1] != usage[3]) {
      changed.push_back(edge);
    }
  });
  return changed;
}

void GRGlobalRisk::commit(size_t owner, GRRiskFootprint candidate)
{
  const auto& old = get(owner);
  const auto& next = std::as_const(candidate);
  visitGRUsageUnion(std::array{&old.regular, &old.exempt, &next.regular, &next.exempt}, [&](const auto& edge, const auto& usage, const auto& present) {
    const size_t index = grEdgeIndex(grid_, edge);
    if (index == kGRInvalidEdgeIndex) {
      return;
    }
    const bool was_owner = present[0] || present[1];
    const bool is_owner = present[2] || present[3];
    if (was_owner != is_owner) {
      updateOwner(index, static_cast<uint32_t>(owner), is_owner);
    }
    // Exempt footprints count unit occupancies, so equal amounts cancel exactly.
    if (usage[1] != usage[3]) {
      auto& total = hidden_dense_[index];
      if (present[1]) {
        total += -usage[1];
        if (total == 0.0) {
          total = 0.0;
        }
      }
      if (present[3]) {
        total += usage[3];
      }
      if (total == 0.0) {
        total = 0.0;
      }
    }
  });
  footprints_[owner] = std::move(candidate);
}

GRRiskCost GRGlobalRisk::total() const
{
  GRRiskCost result;
  grFoldWireEdgeTerms(
      grid_, reduction_threads_,
      [&](const GRWireEdgeId& id) {
        const auto& edge = grid_.getWireEdge(id);
        const double supply = edge.getUsableSupply();
        const double demand = edge.getDemand();
        return GRRiskCost{grGlobalPressure(supply, demand), grAPPressure(supply, demand, hidden_dense_[grEdgeIndex(grid_, id)])};
      },
      [&](const GRRiskCost& cost) {
        result.native += cost.native;
        result.ap += cost.ap;
      });
  return result;
}

std::pair<int64_t, int64_t> grTreeGeometry(const GRTree& tree)
{
  std::pair<int64_t, int64_t> value{0, 0};
  auto& axis = RTDM.getDatabase().get_gcell_axis();
  for (const auto& wire : tree.wire_list) {
    auto first = RTUTIL.getRealRectByGCell(wire.first, axis).getMidPoint();
    auto second = RTUTIL.getRealRectByGCell(wire.second, axis).getMidPoint();
    value.first += std::abs(int64_t(first.get_x()) - second.get_x()) + std::abs(int64_t(first.get_y()) - second.get_y());
  }
  for (const auto& via : tree.via_list) {
    value.second += via.top_layer_idx - via.bottom_layer_idx;
  }
  return value;
}

static int64_t planarWireDbu(const PlanarCoord& first, const PlanarCoord& second, std::span<const int32_t> x_centers, std::span<const int32_t> y_centers)
{
  return std::abs(int64_t(x_centers[first.get_x()]) - x_centers[second.get_x()]) + std::abs(int64_t(y_centers[first.get_y()]) - y_centers[second.get_y()]);
}

std::pair<int64_t, int64_t> grTreeGeometry(const GRTree& tree, std::span<const int32_t> x_centers, std::span<const int32_t> y_centers)
{
  std::pair<int64_t, int64_t> value{0, 0};
  for (const auto& [first, second] : tree.wire_list) {
    value.first += planarWireDbu(first, second, x_centers, y_centers);
  }
  for (const auto& via : tree.via_list) {
    value.second += via.top_layer_idx - via.bottom_layer_idx;
  }
  return value;
}

static bool grTreeConnectedWide(std::span<const GRPin> pins, const GRTree& tree)
{
  std::map<LayerCoord, std::vector<LayerCoord>, CmpLayerCoordByXASC> graph;
  auto add = [&](const LayerCoord& first, const LayerCoord& second) {
    graph[first].push_back(second);
    graph[second].push_back(first);
  };
  for (const auto& wire : tree.wire_list) {
    auto current = wire.first;
    const auto& target = wire.second;
    if (current.get_layer_idx() != target.get_layer_idx() || (current.get_x() != target.get_x() && current.get_y() != target.get_y())) {
      return false;
    }
    while (current != target) {
      int32_t dx = (target.get_x() > current.get_x()) - (target.get_x() < current.get_x());
      int32_t dy = (target.get_y() > current.get_y()) - (target.get_y() < current.get_y());
      LayerCoord next(current.get_x() + dx, current.get_y() + dy, current.get_layer_idx());
      add(current, next);
      current = next;
    }
  }
  for (const auto& via : tree.via_list) {
    for (int32_t layer = via.bottom_layer_idx; layer < via.top_layer_idx; ++layer) {
      add(LayerCoord(via.coord, layer), LayerCoord(via.coord, layer + 1));
    }
  }
  if (pins.empty()) {
    return false;
  }
  const auto& root = pins.front();
  LayerCoord start(root.grid_coord, root.layer_idx);
  std::set<LayerCoord, CmpLayerCoordByXASC> visited{start};
  std::queue<LayerCoord> pending;
  pending.push(start);
  while (!pending.empty()) {
    auto current = pending.front();
    pending.pop();
    if (auto found = graph.find(current); found != graph.end()) {
      for (const auto& next : found->second) {
        if (visited.insert(next).second) {
          pending.push(next);
        }
      }
    }
  }
  for (const auto& pin : pins) {
    if (!visited.contains(LayerCoord(pin.grid_coord, pin.layer_idx))) {
      return false;
    }
  }
  return true;
}

bool grTreeConnected(std::span<const GRPin> pins, const GRTree& tree)
{
  if (pins.empty()) {
    return false;
  }
  auto packable = [](const LayerCoord& coord) { return grCanPackCoord(coord.get_x(), coord.get_y(), coord.get_layer_idx()); };
  for (const auto& wire : tree.wire_list) {
    if (wire.first.get_layer_idx() != wire.second.get_layer_idx() || (wire.first.get_x() != wire.second.get_x() && wire.first.get_y() != wire.second.get_y())) {
      return false;
    }
    if (!packable(wire.first) || !packable(wire.second)) {
      return grTreeConnectedWide(pins, tree);
    }
  }
  for (const auto& via : tree.via_list) {
    if (via.bottom_layer_idx < via.top_layer_idx
        && (!packable(LayerCoord(via.coord, via.bottom_layer_idx)) || !packable(LayerCoord(via.coord, via.top_layer_idx)))) {
      return grTreeConnectedWide(pins, tree);
    }
  }
  for (const auto& pin : pins) {
    if (!packable(LayerCoord(pin.grid_coord, pin.layer_idx))) {
      return grTreeConnectedWide(pins, tree);
    }
  }

  struct Node
  {
    size_t parent;
    size_t size;
  };
  struct Scratch
  {
    bool in_use = false;
    GRNetScratchMap<size_t, uint64_t> indices;
    std::vector<Node> nodes;
  };
  thread_local Scratch scratch;
  Scratch nested;
  auto& work = scratch.in_use ? nested : scratch;
  work.in_use = true;
  struct Restore
  {
    Scratch& work;
    ~Restore() { work.in_use = false; }
  } restore{work};
  work.indices.begin(pins.size() + tree.wire_list.size() + tree.via_list.size(), true);
  work.nodes.clear();
  auto index = [&](int32_t x, int32_t y, int32_t layer) {
    auto& slot = work.indices.getOrInsert(grPackCoord(x, y, layer));
    if (slot == 0) {
      work.nodes.push_back({work.nodes.size(), 1});
      slot = work.nodes.size();
    }
    return slot - 1;
  };
  auto root = [&](size_t i) {
    while (work.nodes[i].parent != i) {
      work.nodes[i].parent = work.nodes[work.nodes[i].parent].parent;
      i = work.nodes[i].parent;
    }
    return i;
  };
  auto join = [&](size_t a, size_t b) {
    a = root(a);
    b = root(b);
    if (a == b) {
      return;
    }
    if (work.nodes[a].size < work.nodes[b].size) {
      std::swap(a, b);
    }
    work.nodes[b].parent = a;
    work.nodes[a].size += work.nodes[b].size;
  };
  for (const auto& [first, second] : tree.wire_list) {
    int32_t x = first.get_x();
    int32_t y = first.get_y();
    int32_t layer = first.get_layer_idx();
    const int32_t tx = second.get_x();
    const int32_t ty = second.get_y();
    const int32_t dx = (tx > x) - (tx < x);
    const int32_t dy = (ty > y) - (ty < y);
    if (dx == 0 && dy == 0) {
      continue;
    }
    size_t previous = index(x, y, layer);
    while (x != tx || y != ty) {
      x += dx;
      y += dy;
      const size_t next = index(x, y, layer);
      join(previous, next);
      previous = next;
    }
  }
  for (const auto& via : tree.via_list) {
    const int32_t x = via.coord.get_x();
    const int32_t y = via.coord.get_y();
    if (via.bottom_layer_idx >= via.top_layer_idx) {
      continue;
    }
    size_t previous = index(x, y, via.bottom_layer_idx);
    for (int32_t layer = via.bottom_layer_idx + 1; layer <= via.top_layer_idx; ++layer) {
      const size_t next = index(x, y, layer);
      join(previous, next);
      previous = next;
    }
  }
  const size_t start = root(index(pins.front().grid_coord.get_x(), pins.front().grid_coord.get_y(), pins.front().layer_idx));
  for (const auto& pin : pins) {
    if (root(index(pin.grid_coord.get_x(), pin.grid_coord.get_y(), pin.layer_idx)) != start) {
      return false;
    }
  }
  return true;
}

// A second rejoin to an outside branch can form a cycle even when all pins remain connected.
bool isSingleTree(const GRTree& tree)
{
  const auto edges = patchEdges(tree);
  if (edges.empty()) {
    return false;
  }
  const auto packable = [](const GRPatchPoint& p) { return grCanPackCoord(p[0], p[1], p[2]); };
  auto check = [&](auto encode) {
    std::vector<decltype(encode(edges.front().first))> vertices;
    vertices.reserve(2 * edges.size());
    for (const auto& [a, b] : edges) {
      vertices.push_back(encode(a));
      vertices.push_back(encode(b));
    }
    std::sort(vertices.begin(), vertices.end());
    vertices.erase(std::unique(vertices.begin(), vertices.end()), vertices.end());
    if (vertices.size() != edges.size() + 1) {
      return false;
    }

    std::vector<size_t> parent(vertices.size());
    std::iota(parent.begin(), parent.end(), size_t{0});
    auto root = [&](const GRPatchPoint& p) {
      size_t i = std::lower_bound(vertices.begin(), vertices.end(), encode(p)) - vertices.begin();
      while (parent[i] != i) {
        parent[i] = parent[parent[i]];
        i = parent[i];
      }
      return i;
    };
    for (const auto& [a, b] : edges) {
      const size_t u = root(a);
      const size_t v = root(b);
      if (u == v) {
        return false;
      }
      parent[u] = v;
    }
    return true;
  };
  if (std::all_of(edges.begin(), edges.end(), [&](const auto& edge) { return packable(edge.first) && packable(edge.second); })) {
    return check([](const GRPatchPoint& p) { return grPackCoord(p[0], p[1], p[2]); });
  }
  return check([](const GRPatchPoint& p) { return p; });
}

namespace {
struct ReferenceTreeGuard
{
  Flute::Tree tree{0, 0, nullptr};
  ~ReferenceTreeGuard() { Flute::free_tree(tree); }
};
}

template <typename PinCenter>
int64_t steinerReferenceLength(const GRNet& net, const PinCenter& center)
{
  using GRReferencePoint = std::array<int32_t, 2>;
  std::vector<GRReferencePoint> pin_points;
  for (const auto& pin : net.get_pin_list()) {
    pin_points.push_back(center(pin.grid_coord));
  }
  std::sort(pin_points.begin(), pin_points.end());
  pin_points.erase(std::unique(pin_points.begin(), pin_points.end()), pin_points.end());
  if (pin_points.size() < 2) {
    return 0;
  }
  if (pin_points.size() <= 3) {
    const auto [low, high] = std::ranges::minmax_element(pin_points, {}, [](const auto& pin) { return pin[1]; });
    return (int64_t(pin_points.back()[0]) - pin_points.front()[0]) + (int64_t((*high)[1]) - (*low)[1]);
  }

  std::vector<Flute::DTYPE> xs;
  std::vector<Flute::DTYPE> ys;
  for (const auto& pin : pin_points) {
    xs.push_back(pin[0]);
    ys.push_back(pin[1]);
  }
  ReferenceTreeGuard guard;
  guard.tree = Flute::flute(static_cast<int>(xs.size()), xs.data(), ys.data(), FLUTE_ACCURACY);
  const auto& tree = guard.tree;
  if (tree.deg != static_cast<int>(pin_points.size()) || tree.branch == nullptr) {
    throw std::runtime_error("Invalid FLUTE reference tree");
  }

  return tree.length;
}

int64_t grSteinerReferenceLength(const GRNet& net, ScaleAxis& axis)
{
  return steinerReferenceLength(net, [&](const PlanarCoord& pin) {
    const auto point = RTUTIL.getRealRectByGCell(pin, axis).getMidPoint();
    return std::array{point.get_x(), point.get_y()};
  });
}

int64_t grSteinerReferenceLength(const GRNet& net, std::span<const int32_t> x_centers, std::span<const int32_t> y_centers)
{
  return steinerReferenceLength(net, [&](const PlanarCoord& pin) { return std::array{x_centers[pin.get_x()], y_centers[pin.get_y()]}; });
}

namespace {

using gr_detail::EpochPages;
using gr_detail::kEpochPageSize;

template <class Cell>
class CapacitySearchStorage
{
 public:
  void begin(size_t count)
  {
    pages_.trimPages();
    paged_ = count > 65536;
    if (paged_) {
      pages_.reserve(count);
      pages_.begin();
    } else {
      if (flat_.size() < count) {
        flat_.resize(count);
      }
      if (++epoch_ == 0) {
        for (auto& cell : flat_) {
          cell.epoch = 0;
        }
        ++epoch_;
      }
    }
  }

  Cell& get(size_t id)
  {
    if (paged_) {
      return pages_.current(id).values[Pages::offset(id)];
    }
    auto& cell = flat_[id];
    if (cell.epoch != epoch_) {
      cell = Cell{};
      cell.epoch = epoch_;
    }
    return cell;
  }

 private:
  struct Page
  {
    uint64_t epoch = 0;
    std::array<Cell, kEpochPageSize> values;
    void reset() { values.fill(Cell{}); }
  };
  using Pages = EpochPages<Page>;
  std::vector<Cell> flat_;
  Pages pages_{0};
  uint32_t epoch_ = 0;
  bool paged_ = false;
};

}

struct CapacitySearchWorkspace::Storage
{
  struct State
  {
    uint32_t epoch = 0;
    int32_t parent = -1;
    double distance = GRParams::kInf;
  };
  struct EdgeCost
  {
    uint32_t epoch = 0;
    bool known = false;
    bool allowed = false;
    double step = 0.0;
  };
  struct Terminal
  {
    LayerCoord point;
    int64_t nearest = INT64_MAX;
  };
  enum : uint8_t
  {
    occupied = 1,
    tree = 2,
    branch = 4
  };

  struct Point
  {
    uint32_t epoch = 0;
    uint8_t flags = 0;
  };

  struct Entry
  {
    double f;
    double g;
    int32_t state;
    LayerCoord point;

    bool operator>(const Entry& other) const { return std::tie(f, g, state) > std::tie(other.f, other.g, other.state); }
  };
  CapacitySearchStorage<State> states;
  CapacitySearchStorage<Point> points;
  CapacitySearchStorage<EdgeCost> wire_cost;
  CapacitySearchStorage<EdgeCost> via_side;
  std::vector<LayerCoord> pins;
  std::vector<LayerCoord> sources;
  std::vector<LayerCoord> merged_sources;
  std::vector<LayerCoord> branch_points;
  std::vector<Terminal> terminals;
  std::vector<Entry> frontier;

  void push(double f, double g, int32_t state, const LayerCoord& point)
  {
    frontier.push_back({f, g, state, point});
    std::push_heap(frontier.begin(), frontier.end(), std::greater<Entry>{});
  }
  Entry pop()
  {
    std::pop_heap(frontier.begin(), frontier.end(), std::greater<Entry>{});
    auto entry = frontier.back();
    frontier.pop_back();
    return entry;
  }
};

CapacitySearchWorkspace::CapacitySearchWorkspace() = default;
CapacitySearchWorkspace::~CapacitySearchWorkspace() = default;

namespace {

inline double neighborhoodPressure(double supply, double demand)
{
  if (supply <= GRParams::kEpsilon) {
    return 0;
  }
  double u = std::max(0.0, demand) / supply;
  double high = std::max(0.0, (u - 0.90) / 0.10);
  return u * u * u * u + high * high;
}
}

std::vector<GRPatchBox> grCapacityWireWindows(const std::vector<GRPin>& pins, const ScaleAxis& axis, int64_t max_wire_dbu)
{
  if (pins.empty()) {
    return {};
  }
  const auto& x = axis.get_x_scale_list();
  const auto& y = axis.get_y_scale_list();
  const auto [left, right]
      = std::minmax_element(pins.begin(), pins.end(), [](const GRPin& a, const GRPin& b) { return a.grid_coord.get_x() < b.grid_coord.get_x(); });
  const auto [bottom, top]
      = std::minmax_element(pins.begin(), pins.end(), [](const GRPin& a, const GRPin& b) { return a.grid_coord.get_y() < b.grid_coord.get_y(); });
  auto center = [](const std::vector<int32_t>& lines, int i) { return (int64_t(lines.at(i)) + lines.at(i + 1)) / 2; };
  const int64_t lx = center(x, left->grid_coord.get_x());
  const int64_t ux = center(x, right->grid_coord.get_x());
  const int64_t ly = center(y, bottom->grid_coord.get_y());
  const int64_t uy = center(y, top->grid_coord.get_y());
  const int64_t span = (ux - lx) + (uy - ly);
  if (max_wire_dbu < span) {
    return {};
  }
  // A two-pin path spends twice the excursion distance beyond its pin span.
  const int64_t slack = (max_wire_dbu - span) / (pins.size() == 2 ? 2 : 1);
  auto cells = [slack, &center](const std::vector<int32_t>& lines, int64_t low, int64_t high) {
    const auto margin = std::min(slack, int64_t(lines.back()) - lines.front());
    const auto indices = std::views::iota(0, static_cast<int>(lines.size() - 1));
    auto midpoint = [&](int i) { return center(lines, i); };
    const auto first = std::ranges::lower_bound(indices, low - margin, {}, midpoint);
    const auto end = std::ranges::upper_bound(indices, high + margin, {}, midpoint);
    return std::pair{*first, *(end - 1)};
  };
  const auto [x0, x1] = cells(x, lx, ux);
  const auto [y0, y1] = cells(y, ly, uy);
  return {{x0, y0, x1, y1}};
}

namespace {
GRPatchBox capacityBounds(const GRGridGraph& grid, const std::vector<GRPatchBox>& windows)
{
  GRPatchBox bounds{grid.getXSize(), grid.getYSize(), -1, -1};
  for (const auto& window : windows) {
    bounds[0] = std::min(bounds[0], std::max(0, window[0]));
    bounds[1] = std::min(bounds[1], std::max(0, window[1]));
    bounds[2] = std::max(bounds[2], std::min(grid.getXSize() - 1, window[2]));
    bounds[3] = std::max(bounds[3], std::min(grid.getYSize() - 1, window[3]));
  }
  return bounds;
}

bool buildCapacityTreeImpl(const GRNet& net, const GRGridGraph& current, const GRGridGraph& original, const GRParams& params, GRTree& result, double reserve,
                           bool track_via_state, double pressure_weight, const GRNeighborhoodSearch* neighborhood, const GRCapacityDemand* outside_demand,
                           bool* diverged_from_borrow, CapacitySearchWorkspace::Storage* scratch, std::span<const GRPin> pins_override)
{
  const auto* hotspot = params.refinement ? params.refinement->hotspot_search : nullptr;
  result.wire_list.clear();
  result.via_list.clear();
  const auto terminals = pins_override.empty() ? std::span<const GRPin>(net.get_pin_list()) : pins_override;
  if (terminals.empty() || (neighborhood && neighborhood->target.superseded())) {
    return false;
  }
  const auto* windows = neighborhood ? neighborhood->windows : nullptr;
  const auto [lx, ly, ux, uy] = windows ? capacityBounds(current, *windows) : GRPatchBox{0, 0, current.getXSize() - 1, current.getYSize() - 1};
  if (windows && (lx > ux || ly > uy)) {
    return false;
  }
  const int32_t width = ux - lx + 1;
  const int32_t height = uy - ly + 1;
  const int32_t bottom = current.getBottomLayerIdx();
  const int32_t modes = track_via_state ? 2 : 1;

  // Break queue ties by layer, y, x, and via state within the search window.
  auto id = [=](const LayerCoord& p, bool arrived_via = false) {
    return (((p.get_layer_idx() - bottom) * height + (p.get_y() - ly)) * width + (p.get_x() - lx)) * modes + (track_via_state && arrived_via);
  };
  const size_t plane = size_t(width) * height;
  auto coord = [=](int32_t state) {
    state /= modes;
    return LayerCoord(lx + state % width, ly + (state / width) % height, bottom + int(size_t(state) / plane));
  };
  const size_t point_count = plane * (current.getTopLayerIdx() - bottom + 1);
  const size_t state_count = point_count * modes;
  const int64_t layer_stride = int64_t(plane) * modes;
  const bool borrow = neighborhood && neighborhood->borrow_movable_capacity;
  const bool nonnegative_steps
      = params.unit_wire_cost >= 0 && params.via_base_cost >= 0 && pressure_weight >= 0 && !hotspot && (pressure_weight == 0 || params.via_demand >= 0);
  using Scratch = CapacitySearchWorkspace::Storage;
  auto pointIndex = [&](const LayerCoord& p) { return size_t(id(p)) / modes; };
  auto inBounds = [&](const LayerCoord& p) {
    return lx <= p.get_x() && p.get_x() <= ux && ly <= p.get_y() && p.get_y() <= uy
           && (!windows || windows->size() == 1 || patchInside(patchPoint(p), *windows));
  };
  scratch->pins.clear();
  scratch->sources.clear();
  scratch->terminals.clear();
  for (const auto& pin : terminals) {
    if (pin.layer_idx < bottom || pin.layer_idx > current.getTopLayerIdx()) {
      return false;
    }
    const LayerCoord point(pin.grid_coord, pin.layer_idx);
    if (!inBounds(point)) {
      return false;
    }
    scratch->pins.push_back(point);
  }
  if (state_count > size_t(std::numeric_limits<int32_t>::max()) + 1) {
    throw std::length_error("Capacity search exceeds its 32-bit state index");
  }
  auto distance = [](const LayerCoord& from, const LayerCoord& to) -> int64_t {
    return std::abs(from.get_x() - to.get_x()) + std::abs(from.get_y() - to.get_y()) + std::abs(from.get_layer_idx() - to.get_layer_idx());
  };
  const auto* search_demand = params.refinement ? params.refinement->search_demand : nullptr;
  GRCapacityDemand partial(current, outside_demand, search_demand);
  scratch->points.begin(point_count);
  auto& pins = scratch->pins;
  std::sort(pins.begin(), pins.end(), CmpLayerCoordByXASC{});
  pins.erase(std::unique(pins.begin(), pins.end()), pins.end());
  for (const auto& pin : pins) {
    scratch->points.get(pointIndex(pin)).flags |= Scratch::occupied;
  }
  const auto& root = pins.front();
  scratch->sources.push_back(root);
  scratch->points.get(pointIndex(root)).flags |= Scratch::tree;
  for (size_t i = 1; i < pins.size(); ++i) {
    scratch->terminals.push_back({pins[i], distance(pins[i], root)});
  }
  auto inTree = [&](const LayerCoord& p) { return bool(scratch->points.get(pointIndex(p)).flags & Scratch::tree); };
  auto occupied = [&](const LayerCoord& p) { return bool(scratch->points.get(pointIndex(p)).flags & Scratch::occupied); };
  auto& states = scratch->states;
  auto stateDistance = [&](int32_t state) -> double& { return states.get(state).distance; };
  auto stateParent = [&](int32_t state) -> int32_t& { return states.get(state).parent; };
  while (!scratch->terminals.empty()) {
    if (neighborhood && neighborhood->target.superseded()) {
      return false;
    }
    LayerCoord target;
    int64_t nearest = INT64_MAX;
    for (const auto& terminal : scratch->terminals) {
      if (terminal.nearest < nearest) {
        nearest = terminal.nearest;
        target = terminal.point;
      }
    }
    states.begin(state_count);
    scratch->wire_cost.begin(point_count);
    scratch->via_side.begin(point_count);
    scratch->frontier.clear();
    const GRCapacityDemand* demand = outside_demand;
    if (!result.wire_list.empty() || !result.via_list.empty()) {
      partial.assign(net, params, result, pins_override);
      demand = &partial;
    }
    auto demandAt = [&](const GRWireEdgeId& edge) {
      if (demand) {
        return demand->get(edge);
      }
      const double committed = current.getWireEdge(edge).getDemand();
      return search_demand ? search_demand->get(edge, committed) : committed;
    };
    auto available = [&](const GRWireEdgeId& edge, double amount) {
      if (!current.hasWireEdge(edge)) {
        return false;
      }
      if (net.isExempt(edge)) {
        return true;
      }
      if (borrow) {
        return current.hasUsableSupply(edge);
      }
      const auto& before = original.getWireEdge(edge);
      double limit = std::max(before.getUsableSupply() - reserve, before.getDemand());
      const bool ok = demandAt(edge) + amount <= limit + GRParams::kEpsilon;
      if (diverged_from_borrow && !*diverged_from_borrow && ok != current.hasUsableSupply(edge)) {
        *diverged_from_borrow = true;
      }
      return ok;
    };
    auto pressureAdded = [&](const GRWireEdgeId& edge, double amount) {
      if (!current.hasUsableSupply(edge) || net.isExempt(edge)) {
        return 0.0;
      }
      const auto& e = current.getWireEdge(edge);
      const double background = demandAt(edge);
      return neighborhoodPressure(e.getUsableSupply(), background + amount) - neighborhoodPressure(e.getUsableSupply(), background);
    };
    auto hotspotAdded
        = [&](const GRWireEdgeId& edge, double amount) { return hotspot ? params.cost_weight * amount * hotspot->price(edge.layer_idx, edge.x, edge.y) : 0.0; };
    const bool price_via = pressure_weight > 0 || hotspot;
    const double base_via_step = params.via_base_cost + pressure_weight * 0.0 + 0.0;
    auto viaSide = [&](const LayerCoord& p, size_t point, bool cost_needed) -> const Scratch::EdgeCost& {
      auto& entry = scratch->via_side.get(point);
      if (entry.known) {
        return entry;
      }
      entry.known = true;
      entry.allowed = true;
      entry.step = base_via_step;
      if ((scratch->points.get(point).flags & Scratch::occupied) || (borrow && !cost_needed)) {
        return entry;
      }
      if (!borrow) {
        for (GRViaEdgeIter iter(current, p, p.get_layer_idx()); iter.isValid(); iter.next()) {
          const auto& edge = iter.getEdgeId();
          if (current.hasUsableSupply(edge) && !net.isExempt(edge) && !available(edge, params.via_demand)) {
            entry.allowed = false;
            return entry;
          }
        }
      }
      double pressure = 0.0;
      double hotspot_cost = 0.0;
      if (cost_needed && pressure_weight > 0) {
        for (GRViaEdgeIter iter(current, p, p.get_layer_idx()); iter.isValid(); iter.next()) {
          pressure += pressureAdded(iter.getEdgeId(), params.via_demand);
        }
      }
      if (cost_needed && hotspot) {
        for (GRViaEdgeIter iter(current, p, p.get_layer_idx()); iter.isValid(); iter.next()) {
          const auto& edge = iter.getEdgeId();
          if (current.hasUsableSupply(edge) && !net.isExempt(edge)) {
            hotspot_cost += hotspotAdded(edge, params.via_demand);
          }
        }
      }
      if (cost_needed) {
        entry.step = params.via_base_cost + pressure_weight * pressure + hotspot_cost;
      }
      return entry;
    };
    auto heuristic = [&](const LayerCoord& p) {
      return params.unit_wire_cost * (std::abs(p.get_x() - target.get_x()) + std::abs(p.get_y() - target.get_y()))
             + params.via_base_cost * std::abs(p.get_layer_idx() - target.get_layer_idx());
    };
    for (const auto& source : scratch->sources) {
      const int32_t source_id = id(source, !occupied(source));
      auto& cell = states.get(source_id);
      cell.distance = 0;
      cell.parent = -1;
      scratch->push(heuristic(source), 0.0, source_id, source);
    }
    int32_t goal = -1;
    while (!scratch->frontier.empty()) {
      if (neighborhood && neighborhood->target.superseded()) {
        return false;
      }
      const auto [priority, cost, state, p] = scratch->pop();
      const auto& current_state = states.get(state);
      if (cost != current_state.distance) {
        continue;
      }
      if (p == target) {
        goal = state;
        break;
      }
      auto visit = [&](const LayerCoord& next, int32_t next_id, double step_cost) {
        double next_cost = cost + step_cost;
        auto& cell = states.get(next_id);
        if (next_cost < cell.distance) {
          if (track_via_state) {
            // Reject out-and-back spurs that would falsely mark a via side as connected by wire.
            if (nonnegative_steps) {
              // Nonnegative costs keep ancestor distances nonincreasing, so stop below the opposite-mode state's distance.
              const int32_t other = next_id ^ 1;
              const double floor = stateDistance(other);
              if (floor <= cost) {
                int32_t ancestor = state;
                do {
                  if (ancestor == other) {
                    return;
                  }
                  ancestor = stateParent(ancestor);
                } while (ancestor >= 0 && stateDistance(ancestor) >= floor);
              }
            } else {
              for (int32_t ancestor = state; ancestor >= 0; ancestor = stateParent(ancestor)) {
                if ((ancestor >> 1) == (next_id >> 1)) {
                  return;
                }
              }
            }
          }
          cell.distance = next_cost;
          cell.parent = state;
          scratch->push(next_cost + heuristic(next), next_cost, next_id, next);
        }
      };
      const int32_t layer = p.get_layer_idx();
      const bool horizontal = current.isHorizontalLayer(layer);
      const bool arrived_via = track_via_state && (state & 1);
      const int32_t base_state = state - int32_t(arrived_via);
      const int32_t point = state >> int(track_via_state);
      const int32_t wire_stride = horizontal ? 1 : width;
      Scratch::EdgeCost tracked_side;
      tracked_side.allowed = true;
      tracked_side.step = base_via_step;
      // A tracked via only charges its departure side after a via arrival.
      if (arrived_via && bottom < current.getTopLayerIdx() && (!borrow || price_via)) {
        tracked_side = viaSide(p, point, price_via);
      }
      for (int32_t step : {-1, 1}) {
        LayerCoord next(p.get_x() + (horizontal ? step : 0), p.get_y() + (horizontal ? 0 : step), layer);
        if (inBounds(next)) {
          GRWireEdgeId edge{std::min(p.get_x(), next.get_x()), std::min(p.get_y(), next.get_y()), layer};
          auto& cached = scratch->wire_cost.get(step < 0 ? point - wire_stride : point);
          if (!cached.known) {
            cached.known = true;
            cached.allowed = available(edge, 1.0);
            if (cached.allowed) {
              const double pressure = pressure_weight > 0 ? pressureAdded(edge, 1.0) : 0.0;
              cached.step = params.unit_wire_cost + pressure_weight * pressure + hotspotAdded(edge, 1.0);
            }
          }
          if (cached.allowed) {
            visit(next, base_state + step * wire_stride * modes, cached.step);
          }
        }
        const int32_t next_layer = layer + step;
        if (next_layer < bottom || next_layer > current.getTopLayerIdx()) {
          continue;
        }
        const LayerCoord next_via(p, next_layer);
        const int32_t next_base = int32_t(base_state + step * layer_stride);
        if (track_via_state ? tracked_side.allowed : (viaSide(p, point, false).allowed && viaSide(next_via, next_base, false).allowed)) {
          visit(next_via, next_base + int32_t(track_via_state), tracked_side.step);
        }
      }
    }
    if (goal < 0) {
      return false;
    }
    int32_t state = goal;
    auto p = coord(state);
    auto& branch = scratch->branch_points;
    branch.clear();
    while (!inTree(p)) {
      auto& flags = scratch->points.get(pointIndex(p)).flags;
      if (flags & Scratch::branch) {
        return false;
      }
      flags |= Scratch::branch;
      branch.push_back(p);
      const int32_t previous_id = stateParent(state);
      if (previous_id < 0) {
        return false;
      }
      const auto previous = coord(previous_id);
      if (previous.get_layer_idx() == p.get_layer_idx()) {
        result.wire_list.push_back({previous, p});
        scratch->points.get(pointIndex(previous)).flags |= Scratch::occupied;
        scratch->points.get(pointIndex(p)).flags |= Scratch::occupied;
      } else {
        result.via_list.push_back({p, std::min(previous.get_layer_idx(), p.get_layer_idx()), std::max(previous.get_layer_idx(), p.get_layer_idx())});
      }
      state = previous_id;
      p = previous;
    }
    // Seed the next search in XASC order to preserve tie-breaking.
    for (const auto& point : branch) {
      scratch->points.get(pointIndex(point)).flags |= Scratch::tree;
    }
    auto& sources = scratch->sources;
    auto& merged = scratch->merged_sources;
    std::sort(branch.begin(), branch.end(), CmpLayerCoordByXASC{});
    merged.clear();
    merged.reserve(sources.size() + branch.size());
    std::merge(sources.begin(), sources.end(), branch.begin(), branch.end(), std::back_inserter(merged), CmpLayerCoordByXASC{});
    sources.swap(merged);
    std::erase_if(scratch->terminals, [&](const auto& terminal) { return inTree(terminal.point); });
    for (auto& terminal : scratch->terminals) {
      for (const auto& point : branch) {
        terminal.nearest = std::min(terminal.nearest, distance(terminal.point, point));
      }
    }
  }
  return true;
}

}

bool buildCapacityTree(const GRNet& net, const GRGridGraph& current, const GRGridGraph& original, const GRParams& params, GRTree& result, double reserve,
                       bool track_via_state, double pressure_weight, const GRNeighborhoodSearch* neighborhood, const GRCapacityDemand* outside_demand,
                       bool* diverged_from_borrow, CapacitySearchWorkspace* workspace, std::span<const GRPin> pins_override)
{
  if (!workspace) {
    CapacitySearchWorkspace::Storage local;
    return buildCapacityTreeImpl(net, current, original, params, result, reserve, track_via_state, pressure_weight, neighborhood, outside_demand,
                                 diverged_from_borrow, &local, pins_override);
  }
  if (!workspace->storage) {
    workspace->storage = std::make_unique<CapacitySearchWorkspace::Storage>();
  }
  return buildCapacityTreeImpl(net, current, original, params, result, reserve, track_via_state, pressure_weight, neighborhood, outside_demand,
                               diverged_from_borrow, workspace->storage.get(), pins_override);
}

namespace {

std::vector<GRPatchBox> componentWindows(const std::vector<GRPatchBox>& windows, std::span<const GRPin> pins)
{
  std::vector<bool> seen(windows.size());
  std::vector<size_t> queue;
  for (size_t i = 0; i < windows.size(); ++i) {
    const auto& box = windows[i];
    for (const auto& pin : pins) {
      const auto& p = pin.grid_coord;
      if (box[0] <= p.get_x() && p.get_x() <= box[2] && box[1] <= p.get_y() && p.get_y() <= box[3]) {
        seen[i] = true;
        queue.push_back(i);
        break;
      }
    }
  }
  for (size_t cursor = 0; cursor < queue.size(); ++cursor) {
    const auto& a = windows[queue[cursor]];
    for (size_t i = 0; i < windows.size(); ++i) {
      if (seen[i]) {
        continue;
      }
      const auto& b = windows[i];
      const int64_t dx = std::max<int64_t>(0, int64_t(std::max(a[0], b[0])) - std::min(a[2], b[2]));
      const int64_t dy = std::max<int64_t>(0, int64_t(std::max(a[1], b[1])) - std::min(a[3], b[3]));
      if (dx + dy <= 1) {
        seen[i] = true;
        queue.push_back(i);
      }
    }
  }
  std::vector<GRPatchBox> result;
  result.reserve(queue.size());
  for (size_t i : queue) {
    result.push_back(windows[i]);
  }
  return result;
}

GRCapacityDemand patchOutsideDemand(const GRNet& net, const GRGridGraph& grid, const GRParams& params, const std::vector<GRPatchEdge>& edges,
                                    const std::vector<GRPatchBox>& windows)
{
  const auto* search_demand = params.refinement ? params.refinement->search_demand : nullptr;
  GRCapacityDemand demand(grid, nullptr, search_demand);
  const auto bounds = capacityBounds(grid, windows);

  // Include one GCell of halo for via projections and two for wires that can cover their endpoints.
  std::vector<GRPatchEdge> halo;
  const auto first = std::lower_bound(edges.begin(), edges.end(), int64_t(bounds[0]) - 2, [](const GRPatchEdge& edge, int64_t x) { return edge.first[0] < x; });
  for (auto it = first; it != edges.end() && it->first[0] <= int64_t(bounds[2]) + 2; ++it) {
    const auto& [a, b] = *it;
    const int offset = a[2] == b[2] ? 2 : 1;
    if (a[0] < int64_t(bounds[0]) - offset || a[0] > int64_t(bounds[2]) + offset || a[1] < int64_t(bounds[1]) - offset || a[1] > int64_t(bounds[3]) + offset) {
      continue;
    }
    halo.push_back(*it);
  }
  if (!halo.empty()) {
    demand.assign(net, params, patchTree(halo));
  }
  return demand;
}

}

GRLocalPatchPlan::GRLocalPatchPlan(const GRNet& net, const GRTree& original_tree, const std::vector<GRPatchBox>& windows, std::span<const GRPin> pins_override)
    : original(patchEdges(original_tree))
{
  auto boxes = windows;
  std::sort(boxes.begin(), boxes.end());
  boxes.erase(std::unique(boxes.begin(), boxes.end()), boxes.end());
  std::erase_if(boxes, [&](const GRPatchBox& box) {
    return std::any_of(windows.begin(), windows.end(), [&](const GRPatchBox& other) {
      return box != other && other[0] <= box[0] && other[1] <= box[1] && box[2] <= other[2] && box[3] <= other[3];
    });
  });
  auto terminals = patchBoundary(original, boxes);
  for (const auto& p : pins_override.empty() ? std::span<const GRPin>(net.get_pin_list()) : pins_override) {
    terminals.insert({p.grid_coord.get_x(), p.grid_coord.get_y(), p.layer_idx});
  }
  std::map<GRPatchPoint, std::vector<GRPatchPoint>> graph;
  for (const auto& e : original) {
    if (patchInside(e, boxes)) {
      graph[e.first].push_back(e.second);
      graph[e.second].push_back(e.first);
    }
  }
  std::set<GRPatchPoint> seen;
  for (const auto& [root, unused] : graph) {
    // Canonical edge order makes the traversal visit lower neighbors before higher ones.
    if (seen.contains(root)) {
      continue;
    }
    std::vector<GRPatchPoint> queue{root};
    seen.insert(root);
    std::vector<GRPatchEdge> component;
    std::vector<GRPin> pins;
    for (size_t i = 0; i < queue.size(); ++i) {
      auto p = queue[i];
      if (terminals.contains(p)) {
        pins.push_back({nullptr, PlanarCoord(p[0], p[1]), p[2]});
      }
      for (auto next : graph.at(p)) {
        if (p < next) {
          component.emplace_back(p, next);
        }
        if (seen.insert(next).second) {
          queue.push_back(next);
        }
      }
    }
    if (pins.size() >= 2) {
      std::sort(component.begin(), component.end());
      auto local = componentWindows(boxes, pins);
      components.push_back({std::move(component), std::move(pins), std::move(local)});
    }
  }
}

bool buildLocalPatch(const GRLocalPatchPlan& plan, const GRNet& net, const GRGridGraph& without_net, const GRGridGraph& original, const GRParams& params,
                     const std::vector<GRPatchBox>& windows, GRTree& result, bool preserve_capacity, const GRSpeculativeTarget& target,
                     bool* diverged_from_borrow, CapacitySearchWorkspace* workspace)
{
  auto combined = plan.original;
  std::vector<GRPatchEdge> merged;
  CapacitySearchWorkspace local_workspace;
  GRTree patch;
  for (const auto& component : plan.components) {
    auto next = component.edges.begin();
    std::erase_if(combined, [&](const GRPatchEdge& edge) {
      while (next != component.edges.end() && *next < edge) {
        ++next;
      }
      return next != component.edges.end() && *next == edge;
    });
    std::optional<GRCapacityDemand> demand;
    if (!combined.empty()) {
      demand.emplace(patchOutsideDemand(net, without_net, params, combined, component.windows));
    }
    const GRNeighborhoodSearch search{!preserve_capacity, &component.windows, target};
    if (!buildCapacityTree(net, without_net, original, params, patch, 0, true, 4, &search, demand ? &*demand : nullptr, diverged_from_borrow,
                           workspace ? workspace : &local_workspace, component.pins)) {
      return false;
    }
    auto edges = patchEdges(patch);
    for (const auto& edge : edges) {
      if (!patchInside(edge, windows)) {
        return false;
      }
    }
    merged.clear();
    merged.reserve(combined.size() + edges.size());
    std::set_union(combined.begin(), combined.end(), edges.begin(), edges.end(), std::back_inserter(merged));
    combined.swap(merged);
  }
  result = patchTree(combined);
  return grTreeConnected(net.get_pin_list(), result);
}

}
