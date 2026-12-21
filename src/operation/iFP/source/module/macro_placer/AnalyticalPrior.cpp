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
#include <Eigen/Eigenvalues>
#include <Eigen/IterativeLinearSolvers>
#include <Eigen/SparseCholesky>
#include <chrono>
#include <numeric>
#include <random>
#include <set>
#include <span>
#include <unordered_map>
#include <unordered_set>

#include "Logger.hpp"
#include "MPPlacementUtil.hpp"

namespace ifp::mp {
namespace {

struct AnalyticalPriorOptions
{
  int max_fanout = 100;
  int target_coarse_nodes = 1200;
  double spread_alpha = 0.15;
  int n_orth_bins = 8;
  bool align_d2_to_io = true;
};

struct NetlistIndex
{
  using NameIndex = std::unordered_map<std::string_view, int>;
  const std::vector<Instance>& cells;
  const std::vector<IOPin>& ports;
  const double dbu;
  std::vector<const CellMaster*> masters;
  std::vector<size_t> offsets;
  Ids endpoints;

  NetlistIndex(const Database& database, int max_fanout)
      : cells(database.get_instance_list()), ports(database.get_io_pin_list()), dbu(database.get_micron_dbu()), masters(cells.size())
  {
    NameIndex indices, port_indices;
    indices.reserve(cells.size());
    for (size_t idx = 0; idx < cells.size(); ++idx) {
      const auto& cell = cells[idx];
      if (cell.is_delete_instance()) {
        continue;
      }
      const auto master = database.get_cell_master_map().find(cell.get_master_name());
      if (master != database.get_cell_master_map().end()) {
        masters[idx] = &master->second;
        indices.emplace(cell.get_name(), idx);
      }
    }
    for (size_t idx = 0; idx < ports.size(); ++idx) {
      port_indices.emplace(ports[idx].get_name(), idx);
    }
    // Keep one index per signal pin in net order, releasing the name maps before solving.
    offsets.reserve(database.get_net_list().size() + 1);
    offsets.push_back(0);
    for (const auto& net : database.get_net_list()) {
      if (!resolveSignalNet(net, max_fanout, indices, port_indices)) {
        endpoints.resize(offsets.back());
      }
      offsets.push_back(endpoints.size());
    }
  }

  std::span<const int> signalPins(size_t net_id) const
  {
    return std::span<const int>(endpoints).subspan(offsets[net_id], offsets[net_id + 1] - offsets[net_id]);
  }

  bool resolveSignalNet(const Net& net, int max_fanout, const NameIndex& indices, const NameIndex& port_indices)
  {
    if (net.get_clock() || net.get_pdn() || net.get_ground() || net.get_power() || static_cast<int>(net.get_net_pin_list().size()) > max_fanout) {
      return false;
    }
    for (const auto& pin : net.get_net_pin_list()) {
      const auto& name = pin.get_pin_name();
      if (pin.get_is_clock() || pin.get_is_pdn()) {
        return false;
      }
      int endpoint = -1;
      if (pin.get_io()) {
        auto port = port_indices.find(name);
        if (port != port_indices.end()) {
          const auto& io = ports[port->second];
          if (io.get_special_net()) {
            return false;
          }
          if (io.get_placed() || io.get_fixed()) {
            endpoint = port->second;
          }
        }
      } else if (auto cell = indices.find(pin.get_instance_name()); cell != indices.end()) {
        if (masters[cell->second]->get_pg_pin_types().contains(name)) {
          return false;
        }
        endpoint = cell->second;
      }
      endpoints.push_back(endpoint);
    }
    return true;
  }

  bool fixedSignalPad(int idx) const { return masters[idx]->get_pad() && masters[idx]->get_signal_pin_count() > 0 && cells[idx].get_fixed(); }
};

using Sparse = Eigen::SparseMatrix<double>;
using Dense = Eigen::MatrixXd;
using Vector = Eigen::VectorXd;
constexpr double kEpsilon = 1e-8;

struct Graph
{
  Sparse weights;
  std::vector<double> areas;
  Ids macros;
  std::vector<std::string> names;
  Dense anchors;
};

Graph buildGraph(const Database& database, const NetlistIndex& index)
{
  Graph graph;
  Ids nodes(index.cells.size(), -1);
  for (size_t idx = 0; idx < index.cells.size(); ++idx) {
    const auto& cell = index.cells[idx];
    const auto* master = index.masters[idx];
    if (!master || isPeripheral(*master) || (!cell.get_macro() && !isMovableStdcell(cell, *master))
        || (cell.get_macro() && outsideCore(cell, database.get_core()))) {
      continue;
    }
    nodes[idx] = graph.areas.size();
    if (cell.get_macro()) {
      graph.macros.push_back(nodes[idx]);
      graph.names.push_back(cell.get_name());
    }
    double area = (master->get_width() / index.dbu) * (master->get_height() / index.dbu);
    graph.areas.push_back(area > 0 ? area : (cell.get_macro() ? 2 * kEps : kEps));
  }
  if (graph.macros.empty()) {
    return graph;
  }
  int count = graph.areas.size();
  graph.anchors = Dense::Zero(count, 3);
  std::vector<Eigen::Triplet<double>> edges;
  auto connect = [&](int first, int second, double weight) {
    edges.emplace_back(first, second, weight);
    edges.emplace_back(second, first, weight);
  };
  auto wireWeight = [](int count) { return count <= 5 ? 1.0 / (count * (count - 1)) : 1.0 / (count - 1); };
  Ids members;
  std::vector<Point> anchors;
  for (size_t net_id = 0; net_id < database.get_net_list().size(); ++net_id) {
    const auto pins = index.signalPins(net_id);
    if (pins.size() < 2) {
      continue;
    }
    members.clear();
    anchors.clear();
    const auto& net = database.get_net_list()[net_id];
    for (size_t i = 0; i < pins.size(); ++i) {
      const int idx = pins[i];
      if (idx < 0) {
        continue;
      }
      if (net.get_net_pin_list()[i].get_io()) {
        const auto& port = index.ports[idx];
        anchors.emplace_back(port.get_x() / index.dbu, port.get_y() / index.dbu);
        continue;
      }
      if (index.fixedSignalPad(idx)) {
        anchors.emplace_back(index.cells[idx].get_x() / index.dbu, index.cells[idx].get_y() / index.dbu);
      } else if (nodes[idx] >= 0 && std::find(members.begin(), members.end(), nodes[idx]) == members.end()) {
        members.push_back(nodes[idx]);
      }
    }
    const int size = members.size();
    if (!anchors.empty() && size > 0) {
      const double weight = wireWeight(size + anchors.size());
      for (int node : members) {
        for (const auto& [anchor_x, anchor_y] : anchors) {
          graph.anchors(node, 0) += weight;
          graph.anchors(node, 1) += weight * anchor_x;
          graph.anchors(node, 2) += weight * anchor_y;
        }
      }
    }
    if (size > 5) {
      for (int node : members) {
        connect(node, count, wireWeight(size));
      }
      ++count;
    } else {
      for (int first = 0; first < size; ++first) {
        for (int second = first + 1; second < size; ++second) {
          connect(members[first], members[second], wireWeight(size));
        }
      }
    }
  }
  graph.weights.resize(count, count);
  graph.weights.setFromTriplets(edges.begin(), edges.end());
  return graph;
}

Sparse coarsen(const Graph& graph, int target, Ids& fine_to_coarse)
{
  Sparse weights = graph.weights;
  while (weights.rows() > target) {
    const int size = weights.rows();
    std::vector<bool> singleton(size);
    for (int macro : graph.macros) {
      singleton[fine_to_coarse[macro]] = true;
    }
    auto order = sequence(size);
    const auto* offsets = weights.outerIndexPtr();
    std::stable_sort(order.begin(), order.end(),
                     [&](int first, int second) { return offsets[first + 1] - offsets[first] < offsets[second + 1] - offsets[second]; });
    Ids cluster(size, -1);
    int count = 0;
    for (int node : order) {
      if (cluster[node] >= 0) {
        continue;
      }
      cluster[node] = count++;
      if (singleton[node]) {
        continue;
      }
      double best = -1;
      int partner = -1;
      for (Sparse::InnerIterator edge(weights, node); edge; ++edge) {
        if (!singleton[edge.row()] && cluster[edge.row()] < 0 && edge.value() > best) {
          best = edge.value();
          partner = edge.row();
        }
      }
      if (partner >= 0) {
        cluster[partner] = cluster[node];
      }
    }
    if (count >= 0.92 * size) {
      break;
    }
    for (int& node : fine_to_coarse) {
      node = cluster[node];
    }
    Sparse projection(count, size);
    projection.reserve(size);
    for (int node = 0; node < size; ++node) {
      projection.insert(cluster[node], node) = 1;
    }
    weights = projection * weights * projection.transpose();
    weights.prune([](int row, int col, double) { return row != col; });
  }
  return weights;
}

Ids largestComponent(const Sparse& weights)
{
  std::vector<bool> seen(weights.rows());
  Ids largest;
  for (int root = 0; root < weights.rows(); ++root) {
    if (seen[root]) {
      continue;
    }
    Ids component{root};
    seen[root] = true;
    for (size_t pos = 0; pos < component.size(); ++pos) {
      for (Sparse::InnerIterator edge(weights, component[pos]); edge; ++edge) {
        if (!seen[edge.row()]) {
          seen[edge.row()] = true;
          component.push_back(edge.row());
        }
      }
    }
    if (component.size() > largest.size()) {
      largest.swap(component);
    }
  }
  std::sort(largest.begin(), largest.end());
  return largest;
}

Sparse laplacian(const Sparse& weights, const Vector& diagonal)
{
  Sparse degrees(weights.rows(), weights.cols());
  degrees.setIdentity();
  degrees.diagonal() = diagonal;
  return degrees - weights;
}

Dense inverseIteration(const Sparse& normalized, const Vector& trivial)
{
  Sparse shifted = normalized;
  shifted.diagonal().array() += 1e-5;
  Eigen::SimplicialLDLT<Sparse> factor(shifted);
  if (factor.info() != Eigen::Success) {
    throw std::runtime_error("Could not factor normalized macro Laplacian");
  }
  constexpr int block = 8;
  std::mt19937_64 generator(0);
  std::normal_distribution<double> normal;
  Dense basis(normalized.rows(), block);
  for (int idx = 0; idx < basis.size(); ++idx) {
    basis.data()[idx] = normal(generator);
  }
  for (int step = 0; step < 150; ++step) {
    basis -= trivial * (trivial.transpose() * basis).eval();
    Dense next = factor.solve(basis);
    next -= trivial * (trivial.transpose() * next).eval();
    basis = next.householderQr().householderQ() * Dense::Identity(next.rows(), block);
    Dense product = normalized * basis;
    Eigen::SelfAdjointEigenSolver<Dense> ritz(basis.transpose() * product);
    basis = basis * ritz.eigenvectors();
    if ((normalized * basis.leftCols(2) - basis.leftCols(2) * ritz.eigenvalues().head(2).asDiagonal()).norm() < 1e-10) {
      break;
    }
  }
  return basis.leftCols(2);
}

Dense embedding(const Sparse& weights, const Ids& fine_to_coarse)
{
  const auto component = largestComponent(weights);
  const int size = component.size();
  Dense fine = Dense::Zero(fine_to_coarse.size(), 2);
  if (size < 4) {
    return fine;
  }
  Ids local(weights.rows(), -1);
  for (int idx = 0; idx < size; ++idx) {
    local[component[idx]] = idx;
  }
  Sparse adjacency(size, size);
  adjacency.reserve(weights.nonZeros());
  for (int idx = 0; idx < size; ++idx) {
    for (Sparse::InnerIterator edge(weights, component[idx]); edge; ++edge) {
      adjacency.insert(local[edge.row()], idx) = edge.value();
    }
  }
  Vector degree = adjacency * Vector::Ones(size);
  Vector inverse = (degree.array() > 1e-12).select(degree.array().max(1e-12).rsqrt(), 0.0);
  Sparse normalized = inverse.asDiagonal() * laplacian(adjacency, degree) * inverse.asDiagonal();
  Dense modes;
  if (size <= 64) {
    Eigen::SelfAdjointEigenSolver<Dense> solver{Dense(normalized)};
    modes = solver.eigenvectors().middleCols(1, 2);
  } else {
    modes = inverseIteration(normalized, degree.cwiseSqrt().normalized());
  }
  modes = inverse.asDiagonal() * modes;
  for (int axis = 0; axis < 2; ++axis) {
    Eigen::Index peak;
    modes.col(axis).cwiseAbs().maxCoeff(&peak);
    if (modes(peak, axis) < 0) {
      modes.col(axis) *= -1;
    }
  }
  for (int node = 0; node < fine.rows(); ++node) {
    const int idx = local[fine_to_coarse[node]];
    if (idx >= 0) {
      fine.row(node) = modes.row(idx);
    }
  }
  return fine;
}

Vector stripSpread(const Dense& modes, int axis, const std::vector<double>& areas, int bins, double low, double high)
{
  const int count = areas.size();
  bins = std::clamp(bins, 1, count);
  Vector target = Vector::Constant(modes.rows(), (low + high) / 2);
  auto order = sequence(count);
  std::stable_sort(order.begin(), order.end(), [&](int first, int second) { return modes(first, 1 - axis) < modes(second, 1 - axis); });
  std::vector<double> cumulative;
  cumulative.reserve(count);
  double total = 0;
  for (int node : order) {
    total += areas[node];
    cumulative.push_back(total);
  }
  auto start = order.begin();
  for (int bin = 1; bin <= bins; ++bin) {
    auto cut = std::lower_bound(cumulative.begin(), cumulative.end(), total * bin / bins);
    auto end = bin == bins ? order.end() : order.begin() + (cut - cumulative.begin());
    std::stable_sort(start, end, [&](int first, int second) { return modes(first, axis) < modes(second, axis); });
    double strip = std::accumulate(start, end, 0.0, [&](double area, int node) { return area + areas[node]; });
    double sum = 0;
    for (; start != end; ++start) {
      sum += areas[*start];
      target[*start] = low + (sum - 0.5 * areas[*start]) / std::max(1e-9, strip) * (high - low);
    }
  }
  return target;
}

void alignToIO(const Graph& graph, const Sparse& coarse, const Ids& fine_to_coarse, const Dense& positions, Point center, std::array<int, 2>& reflection)
{
  const int n_movable = graph.areas.size();
  Dense anchors = Dense::Zero(coarse.rows(), 3);
  for (int node = 0; node < n_movable; ++node) {
    anchors.row(fine_to_coarse[node]) += graph.anchors.row(node);
  }
  Vector diagonal = coarse * Vector::Ones(coarse.rows()) + anchors.col(0);
  diagonal.array() += kEpsilon;
  Eigen::SimplicialLDLT<Sparse> solver(laplacian(coarse, diagonal));
  if (solver.info() != Eigen::Success) {
    throw std::runtime_error("Could not factor macro IO potential");
  }
  const Eigen::Map<const Vector> areas(graph.areas.data(), n_movable);
  const double total = areas.sum();
  for (int axis = 0; axis < 2; ++axis) {
    Vector rhs = anchors.col(axis + 1).array() + kEpsilon * (axis == 0 ? center.first : center.second);
    Vector potential = solver.solve(rhs);
    Vector fine(n_movable);
    for (int node = 0; node < n_movable; ++node) {
      fine[node] = potential[fine_to_coarse[node]];
    }
    const auto coord = positions.col(axis).head(n_movable);
    const auto mean = areas.dot(coord) / total;
    const auto phi_mean = areas.dot(fine) / total;
    const double covariance = (areas.array() * (coord.array() - mean) * (fine.array() - phi_mean)).sum() / total;
    reflection[axis] = covariance < -1e-9 ? -1 : 1;
  }
}

std::map<std::string, Point> solvePrior(const Database& database, const NetlistIndex& index, const AnalyticalPriorOptions& options)
{
  std::map<std::string, Point> macro_centers_um;
  Graph graph = buildGraph(database, index);
  if (graph.macros.empty()) {
    return macro_centers_um;
  }
  const double dbu = database.get_micron_dbu();
  const auto& core = database.get_core();
  const std::array<double, 2> low{core.get_ll_x() / dbu, core.get_ll_y() / dbu};
  const std::array<double, 2> high{core.get_ur_x() / dbu, core.get_ur_y() / dbu};
  const Point center{(low[0] + high[0]) / 2, (low[1] + high[1]) / 2};
  const int n_movable = graph.areas.size();
  const int size = graph.weights.rows();
  auto fine_to_coarse = sequence(size);
  Sparse coarse = coarsen(graph, std::max(options.target_coarse_nodes, 4 * static_cast<int>(graph.macros.size())), fine_to_coarse);
  Dense modes = embedding(coarse, fine_to_coarse);
  if (std::max(kEps, high[1] - low[1]) > 1.15 * std::max(kEps, high[0] - low[0])) {
    modes.col(0).swap(modes.col(1));
  }
  Vector degree = graph.weights * Vector::Ones(size);
  Vector spread = Vector::Zero(size);
  spread.head(n_movable) = options.spread_alpha * degree.head(n_movable).cwiseMax(1e-3);
  Sparse system = laplacian(graph.weights, (degree + spread).array() + kEpsilon);
  Eigen::ConjugateGradient<Sparse, Eigen::Lower | Eigen::Upper, Eigen::DiagonalPreconditioner<double>> solver(system);
  solver.setTolerance(1e-5);
  solver.setMaxIterations(1500);
  Dense positions(size, 2);
  for (int axis = 0; axis < 2; ++axis) {
    Vector target = stripSpread(modes, axis, graph.areas, options.n_orth_bins, low[axis], high[axis]);
    Vector rhs = spread.array() * target.array() + kEpsilon * (axis == 0 ? center.first : center.second);
    positions.col(axis) = solver.solveWithGuess(rhs, target);
  }
  std::array<int, 2> reflection{1, 1};
  if (options.align_d2_to_io && graph.anchors.col(0).sum() > 1e-9) {
    alignToIO(graph, coarse, fine_to_coarse, positions, center, reflection);
  }
  Dense macro_coords(graph.macros.size(), 2);
  for (size_t idx = 0; idx < graph.macros.size(); ++idx) {
    macro_coords.row(idx) = positions.row(graph.macros[idx]);
  }
  for (int axis = 0; axis < 2; ++axis) {
    const double mid = axis == 0 ? center.first : center.second;
    auto values = macro_coords.col(axis);
    const double mean = values.mean();
    for (int idx = 0; idx < values.size(); ++idx) {
      const double centered = std::clamp(mid + (values[idx] - mean), low[axis], high[axis]);
      values[idx] = mid + reflection[axis] * (centered - mid);
    }
  }
  for (size_t idx = 0; idx < graph.names.size(); ++idx) {
    const int node = graph.macros[idx];
    const bool disconnected = degree[node] <= 1e-12 && graph.anchors(node, 0) == 0;
    macro_centers_um[graph.names[idx]] = disconnected ? center : Point{macro_coords(idx, 0), macro_coords(idx, 1)};
  }
  return macro_centers_um;
}

using Names = std::set<std::string>;
using Reach = std::unordered_set<int>;

struct Links
{
  std::vector<int> inputs;
  std::vector<int> outputs;
};

struct Incidence
{
  std::vector<Links> cells;
  std::vector<Links> nets;
  std::map<int, std::vector<BoundaryAnchor>> anchors;
  std::map<std::string, int> macros;
  size_t bus_limit = 2;
};

void addClique(Coupling& weights, const Names& names, double weight)
{
  for (auto first = names.begin(); first != names.end(); ++first) {
    for (auto second = std::next(first); second != names.end(); ++second) {
      weights[{*first, *second}] += weight;
    }
  }
}

Incidence buildIncidence(const Database& database, const NetlistIndex& index, Coupling& direct_in)
{
  Incidence graph;
  graph.cells.resize(index.cells.size());
  graph.nets.resize(database.get_net_list().size());
  for (size_t idx = 0; idx < index.cells.size(); ++idx) {
    if (index.masters[idx] && index.cells[idx].get_macro() && !isPeripheral(*index.masters[idx])) {
      graph.macros.emplace(index.cells[idx].get_name(), idx);
    }
  }
  graph.bus_limit = std::max<size_t>(2, graph.macros.size() * 3 / 4);
  for (size_t net_id = 0; net_id < graph.nets.size(); ++net_id) {
    const auto& net = database.get_net_list()[net_id];
    const auto pins = index.signalPins(net_id);
    if (pins.empty()) {
      continue;
    }
    Names inputs;
    for (size_t i = 0; i < pins.size(); ++i) {
      const int cell = pins[i];
      if (cell < 0) {
        continue;
      }
      const auto& pin = net.get_net_pin_list()[i];
      if (pin.get_io()) {
        const auto& port = index.ports[cell];
        graph.anchors[net_id].push_back({port.get_name(), {port.get_x() / index.dbu, port.get_y() / index.dbu}});
        continue;
      }
      const auto& master = *index.masters[cell];
      if (index.fixedSignalPad(cell)) {
        const auto& instance = index.cells[cell];
        const auto& centers = master.get_pin_centers_dbu();
        auto center = centers.find(pin.get_pin_name());
        const Point local = center != centers.end() ? center->second : Point{pin.get_offset_x(), pin.get_offset_y()};
        const auto [offset_x, offset_y] = orientPoint({local.first / index.dbu, local.second / index.dbu}, master.get_width() / index.dbu,
                                                      master.get_height() / index.dbu, instance.get_orient());
        graph.anchors[net_id].push_back(
            {pin.get_instance_name(), {instance.get_x() / index.dbu + offset_x, instance.get_y() / index.dbu + offset_y}, 0, 1, AnchorKind::kFixedPad});
        continue;
      }
      if (isPeripheral(master)) {
        continue;
      }
      const auto& name = pin.get_pin_name();
      auto direction = pin.get_direction();
      if (direction == IOPinDirection::kNone) {
        const auto& directions = master.get_pin_directions();
        if (auto found = directions.find(name); found != directions.end()) {
          direction = found->second;
        }
      }
      const bool macro = index.cells[cell].get_macro();
      if (direction == IOPinDirection::kOutput || direction == IOPinDirection::kOutputTriState) {
        graph.cells[cell].outputs.push_back(net_id);
        if (!macro) {
          graph.nets[net_id].outputs.push_back(cell);
        }
      } else {
        graph.cells[cell].inputs.push_back(net_id);
        if (macro) {
          inputs.insert(pin.get_instance_name());
        } else {
          graph.nets[net_id].inputs.push_back(cell);
        }
      }
    }
    if (inputs.size() >= 2 && inputs.size() <= graph.bus_limit) {
      addClique(direct_in, inputs, 2.0 / inputs.size());
    }
  }
  return graph;
}

struct RegisterCone
{
  Names drivers;
  Names sinks;
};

using Registers = std::map<std::string, RegisterCone>;

Reach walkCone(const Incidence& graph, const NetlistIndex& index, int root, bool forward, int depth_limit, MacroTimingDepth& timing, Registers& registers)
{
  Reach two_hop;
  Reach visited;
  Reach seen_nets;
  std::vector<int> frontier{root};
  int& depth = forward ? timing.out_depth : timing.in_depth;
  for (int level = 1; level <= std::max(2, depth_limit) && !frontier.empty(); ++level) {
    std::vector<int> next;
    for (int cell : frontier) {
      for (int net : forward ? graph.cells[cell].outputs : graph.cells[cell].inputs) {
        if (!seen_nets.insert(net).second) {
          continue;
        }
        for (int other : forward ? graph.nets[net].inputs : graph.nets[net].outputs) {
          if (!visited.insert(other).second) {
            continue;
          }
          if (level <= 2) {
            two_hop.insert(other);
          }
          if (!index.masters[other]->get_sequential()) {
            next.push_back(other);
          } else if (level <= depth_limit) {
            auto& cone = registers[index.cells[other].get_name()];
            (forward ? cone.drivers : cone.sinks).insert(index.cells[root].get_name());
            depth = level;
          }
        }
      }
    }
    frontier.swap(next);
  }
  return two_hop;
}

void walkBoundary(const Incidence& graph, int root, bool forward, int depth_limit, std::map<int, int>& hits)
{
  Reach visited;
  Reach seen_nets;
  std::vector<int> frontier{root};
  for (int depth = 0; depth <= depth_limit && !frontier.empty(); ++depth) {
    std::vector<int> next;
    for (int cell : frontier) {
      for (int net : forward ? graph.cells[cell].outputs : graph.cells[cell].inputs) {
        if (!seen_nets.insert(net).second) {
          continue;
        }
        if (graph.anchors.contains(net) && (!hits.contains(net) || hits.at(net) > depth)) {
          hits[net] = depth;
        }
        for (int other : forward ? graph.nets[net].inputs : graph.nets[net].outputs) {
          if (visited.insert(other).second) {
            next.push_back(other);
          }
        }
      }
    }
    frontier.swap(next);
  }
}

int intersection(const Reach& first, const Reach& second)
{
  if (first.size() > second.size()) {
    return intersection(second, first);
  }
  return std::count_if(first.begin(), first.end(), [&](int cell) { return second.contains(cell); });
}

void accumulateDataflow(const Registers& registers, size_t limit, Coupling& weights)
{
  for (const auto& [name, cone] : registers) {
    Names group = cone.drivers;
    group.insert(cone.sinks.begin(), cone.sinks.end());
    if (group.size() < 2 || group.size() > limit) {
      continue;
    }
    for (const auto& driver : cone.drivers) {
      for (const auto& sink : cone.sinks) {
        if (driver != sink) {
          weights[std::minmax(driver, sink)] += 2.0 / group.size();
        }
      }
    }
    addClique(weights, cone.drivers, 1.0 / group.size());
    addClique(weights, cone.sinks, 1.0 / group.size());
  }
  for (auto& [pair, weight] : weights) {
    weight = std::nearbyint(weight * 100) / 100;
  }
}

MacroConnectivity extractConnectivity(const Database& database, const NetlistIndex& index, int boundary_depth)
{
  MacroConnectivity result;
  Coupling direct_in;
  const auto graph = buildIncidence(database, index, direct_in);
  Registers registers;
  std::map<std::string, Reach> outputs;
  std::map<std::string, Reach> inputs;
  bool has_registers = false;
  for (size_t i = 0; i < index.cells.size(); ++i) {
    const auto* master = index.masters[i];
    if (master && !index.cells[i].get_macro() && index.cells[i].is_utilization_cell() && !isPeripheral(*master) && master->get_sequential()) {
      has_registers = true;
      break;
    }
  }
  if (!has_registers && !graph.macros.empty()) {
    FPLOG.warn(Loc::current(), "No sequential standard cells with input USE CLOCK pins. Keeping structural connectivity without timing depths.");
  }
  const int cone_depth = has_registers ? 16 : 0;
  const auto& die = database.get_die();
  result.boundary_die_um = {die.get_ll_x() / index.dbu, die.get_ll_y() / index.dbu, die.get_ur_x() / index.dbu, die.get_ur_y() / index.dbu};
  for (const auto& [name, root] : graph.macros) {
    MacroTimingDepth timing;
    outputs[name] = walkCone(graph, index, root, true, cone_depth, timing, registers);
    inputs[name] = walkCone(graph, index, root, false, cone_depth, timing, registers);
    if (has_registers) {
      result.macro_timing_depth.emplace(name, timing);
    }
    if (boundary_depth) {
      auto& anchors = result.boundary_anchors[name];
      if (graph.anchors.empty()) {
        continue;
      }
      std::map<int, int> hits;
      walkBoundary(graph, root, true, boundary_depth, hits);
      walkBoundary(graph, root, false, boundary_depth, hits);
      std::vector<std::pair<int, int>> ordered(hits.begin(), hits.end());
      const auto& nets = database.get_net_list();
      std::stable_sort(ordered.begin(), ordered.end(),
                       [&](const auto& first, const auto& second) { return nets[first.first].get_name() < nets[second.first].get_name(); });
      for (const auto& [net, depth] : ordered) {
        for (const auto& anchor : graph.anchors.at(net)) {
          anchors.push_back({anchor.name, anchor.xy_um, depth, 1.0 / (1 + depth), anchor.kind});
        }
      }
    }
  }
  for (auto first = graph.macros.begin(); first != graph.macros.end(); ++first) {
    const auto& source = first->first;
    for (auto second = std::next(first); second != graph.macros.end(); ++second) {
      const auto& target = second->first;
      const auto pair = std::make_pair(source, target);
      const int common_outputs = intersection(outputs[source], outputs[target]);
      const int common_inputs = intersection(inputs[source], inputs[target]);
      const int forward = intersection(outputs[source], inputs[target]);
      const int reverse = intersection(outputs[target], inputs[source]);
      if (common_outputs) {
        result.shared[pair] = common_outputs;
      }
      const auto it = direct_in.find(pair);
      const double direct = it == direct_in.end() ? 0 : it->second;
      const double total = common_outputs + forward + reverse + direct + 0.5 * common_inputs;
      if (total > 1e-6) {
        result.bidirectional_shared[pair] = std::nearbyint(total * 100) / 100;
      }
    }
  }
  accumulateDataflow(registers, graph.bus_limit, result.dataflow_shared);
  return result;
}

}  // namespace

MacroConnectivity prepareMacroPlacement(const Database& database, Macros& macros, const Box& core, double& solve_seconds)
{
  const auto start = std::chrono::steady_clock::now();
  const AnalyticalPriorOptions options;
  const NetlistIndex index(database, options.max_fanout);
  const auto macro_centers_um = solvePrior(database, index, options);
  solve_seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  const auto [xl, yl, xh, yh] = core;
  for (auto& macro : macros) {
    auto found = macro_centers_um.find(macro.name);
    auto [cx, cy] = found == macro_centers_um.end() ? Point{(xl + xh) / 2, (yl + yh) / 2} : found->second;
    macro.x = std::clamp(cx - macro.w / 2, xl, std::max(xl, xh - macro.w));
    macro.y = std::clamp(cy - macro.h / 2, yl, std::max(yl, yh - macro.h));
  }
  return extractConnectivity(database, index, 16);
}

}  // namespace ifp::mp
