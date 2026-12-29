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
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "CapExtractor.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "CapResponseEvaluator.hpp"
#include "CrossingFringe.hpp"
#include "DataManager.hpp"
#include "ExactCrossCoverage.hpp"
#include "FieldStackAdapter.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "MultiNeighborCache.hpp"
#include "PatchCoverage.hpp"
#include "ReciprocalCap.hpp"
#include "Utility.hpp"

namespace ircx {
namespace {
using namespace pattern_cap;
namespace gtl = boost::polygon;
constexpr int32_t kCrossLayerDelta = 3;

struct CrossSpan
{
  int32_t lo;
  int32_t hi;
  int32_t below_lid;  // 0 = SUBSTRATE
  int32_t above_lid;  // 0 = none ("-")
};

struct LayerSpans
{
  int32_t layer_idx;
  std::vector<std::pair<int32_t, int32_t>> segs;
};

std::vector<CrossSpan> mergeExactCrossSpans(int32_t lo, int32_t hi, const std::vector<LayerSpans>& below_layers, const std::vector<LayerSpans>& above_layers)
{
  if (hi <= lo)
    return {};
  std::vector<int32_t> bp;
  bp.reserve(2 + below_layers.size() * 8 + above_layers.size() * 8);
  bp.push_back(lo);
  bp.push_back(hi);
  for (const auto& l : below_layers) {
    for (const auto& s : l.segs) {
      bp.push_back(std::max(lo, s.first));
      bp.push_back(std::min(hi, s.second));
    }
  }
  for (const auto& l : above_layers) {
    for (const auto& s : l.segs) {
      bp.push_back(std::max(lo, s.first));
      bp.push_back(std::min(hi, s.second));
    }
  }
  std::sort(bp.begin(), bp.end());
  bp.erase(std::unique(bp.begin(), bp.end()), bp.end());

  std::vector<std::size_t> b_cur(below_layers.size(), 0);
  std::vector<std::size_t> a_cur(above_layers.size(), 0);
  auto first_layer = [](const std::vector<LayerSpans>& layers, std::vector<std::size_t>& curs, int32_t a, int32_t b) {
    for (std::size_t i = 0; i < layers.size(); ++i) {
      const auto& segs = layers[i].segs;
      auto& idx = curs[i];
      while (idx < segs.size() && segs[idx].second <= a)
        ++idx;
      if (idx < segs.size() && segs[idx].first < b && segs[idx].second > a) {
        return layers[i].layer_idx;
      }
    }
    return 0;
  };

  std::vector<CrossSpan> out;
  out.reserve(bp.size());
  for (std::size_t i = 0; i + 1 < bp.size(); ++i) {
    const int32_t a = bp[i];
    const int32_t b = bp[i + 1];
    if (b <= a)
      continue;
    const int32_t blw = first_layer(below_layers, b_cur, a, b);
    const int32_t abv = first_layer(above_layers, a_cur, a, b);
    if (!out.empty() && out.back().hi == a && out.back().below_lid == blw && out.back().above_lid == abv) {
      out.back().hi = b;
    } else {
      out.push_back({a, b, blw, abv});
    }
  }
  return out;
}

// Phase 1. The ownership map and spatial index are shared across all corners.
struct SharedGeometry
{
  PatchTopology patches;
  MultiNeighborCache neighbors;

  SharedGeometry(Database& database, int32_t threads)
      : patches(buildCapTopology(database.get_layout_data(), database.get_topo_pool(), threads)), neighbors(patches.topology)
  {
  }
};

struct LateralObservation
{
  int32_t first, second;
  int32_t lo, hi;
  double cap;
};

struct CrossObservation
{
  int32_t first, second;
  double cap;
  double shield;
};

struct CornerResult
{
  std::vector<double> ground;
  std::vector<std::vector<LateralObservation>> lateral;
  std::vector<std::vector<CrossObservation>> cross;

  CornerResult(std::size_t edges, std::size_t nets) : ground(edges), lateral(nets), cross(nets) {}
};

// Phase 2. Etch changes the crossing index and the physical query coordinates for each corner.
struct CornerGeometry
{
  field_solver::FieldStack stack;
  double micron_per_dbu;
  std::unordered_map<int32_t, const field_solver::FieldLayer*> layers;
  std::unordered_map<int32_t, std::int64_t> etch_delta_dbu;
  std::map<int32_t, ExactCrossCoverage> exact_horz, exact_vert, exact_same_for_horz, exact_same_for_vert;
  std::map<std::pair<int32_t, int32_t>, int32_t> process_margins;

  CornerGeometry(Database& db, const CornerData& corner, SharedGeometry& geometry)
      : stack(field_solver::FieldStackAdapter::buildFromLayerTable(*corner.get_process_technology(), db.get_layer_table())),
        micron_per_dbu((1.0 / db.get_layout_data().get_dbu_per_micron()) * corner.get_half_node_scale_factor())
  {
    auto& layout = db.get_layout_data();
    auto& pool = geometry.patches.topology;
    const auto& routing = layout.get_routing_layer_map();
    const int32_t first_layer = routing.empty() ? 0 : routing.begin()->first;
    std::vector<int32_t> order;
    std::map<int32_t, CrossingLayerGeometry> cross_geom;
    for (const auto& layer : stack.routing_layers) {
      const auto id = layer.design_layer_idx;
      if (id <= 0)
        continue;
      order.push_back(id);
      layers[id] = &layer;
      etch_delta_dbu[id] = -std::llround(layer.capacitive_etch / micron_per_dbu);
      cross_geom[id] = {std::max(0.001, layer.wmin - 2.0 * layer.capacitive_etch), layer.z0, layer.z1};
    }
    geometry.neighbors.setLayerOrder(order);
    for (const auto& [target, tg] : cross_geom) {
      for (const auto& [crossing, cg] : cross_geom) {
        if (target == crossing || std::abs(target - crossing) > kCrossLayerDelta)
          continue;
        process_margins[{target, crossing}]
            = static_cast<int32_t>(crossingMarginUnclampedDbu(tg, cg, layers.at(crossing)->wmin, 1.0, layout.get_dbu_per_micron()));
      }
    }

    auto apply_etch = [](std::int64_t& a, std::int64_t& b, std::int64_t d) {
      if (d == 0)
        return;
      const std::int64_t na = a - d;
      const std::int64_t nb = b + d;
      if (nb > na) {
        a = na;
        b = nb;
      } else {
        const std::int64_t mid = (a + b) / 2;
        a = mid;
        b = mid + 1;
      }
    };

    auto add_shape = [&](int32_t lid, const GTLRectInt& r, bool horizontal, bool same_orientation) {
      std::int64_t x0 = gtl::xl(r), x1 = gtl::xh(r), y0 = gtl::yl(r), y1 = gtl::yh(r);
      if (x1 <= x0 || y1 <= y0)
        return;
      const auto delta = etch_delta_dbu.contains(lid) ? etch_delta_dbu.at(lid) : 0;
      if (horizontal) {
        apply_etch(y0, y1, delta);
        exact_horz[lid].add(y0, y1, x0, x1);
        if (same_orientation)
          exact_same_for_horz[lid].add(x0, x1, y0, y1);
      } else {
        apply_etch(x0, x1, delta);
        exact_vert[lid].add(x0, x1, y0, y1);
        if (same_orientation)
          exact_same_for_vert[lid].add(y0, y1, x0, x1);
      }
    };
    for (const auto* edges : {&pool.get_edge_pool(), &pool.get_special_edge_pool()}) {
      for (const auto& edge : *edges) {
        if (edge.get_is_wire()) {
          add_shape(edge.get_layer_idx(), edge.get_shape(), edge.get_line_segment().get_is_horizontal(), edge.get_is_special_net());
        }
      }
    }
    for (auto& net : layout.get_net_list()) {
      for (auto& pin : net.get_pin_list()) {
        if (pin.get_is_port())
          continue;
        for (const auto& shape : pin.get_layer_shape_list()) {
          if (shape.get_layer_idx() != first_layer)
            continue;
          const auto& r = shape.get_shape();
          add_shape(first_layer, r, gtl::xh(r) - gtl::xl(r) >= gtl::yh(r) - gtl::yl(r), true);
        }
      }
    }
    for (auto* index : {&exact_horz, &exact_vert, &exact_same_for_horz, &exact_same_for_vert}) {
      for (auto& [lid, coverage] : *index)
        coverage.build();
    }
  }

  std::vector<LayerSpans> crossings(int32_t base_lid, const LineSegment& segment, bool search_up) const
  {
    const auto edge_lo = segment.get_lower();
    const auto edge_hi = segment.get_upper();
    const auto edge_coord = segment.get_coord();
    const auto is_horz = segment.get_is_horizontal();
    std::vector<LayerSpans> bufs;
    const auto& indices = is_horz ? exact_vert : exact_horz;
    const auto& same_indices = is_horz ? exact_same_for_horz : exact_same_for_vert;
    for (int32_t delta = 1; delta <= kCrossLayerDelta; ++delta) {
      const int32_t cand_lid = search_up ? (base_lid + delta) : (base_lid - delta);
      if (!layers.count(cand_lid))
        continue;
      std::vector<ExactCrossCoverage::Span> cov;
      if (const auto it = indices.find(cand_lid); it != indices.end()) {
        const int32_t margin = process_margins.at({base_lid, cand_lid});
        cov = it->second.query(edge_lo, edge_hi, edge_coord, margin);
      }
      if (delta == 1) {
        if (const auto sit = same_indices.find(cand_lid); sit != same_indices.end()) {
          auto scov = sit->second.query(edge_lo, edge_hi, edge_coord, 0);
          if (!scov.empty()) {
            if (cov.empty()) {
              cov = std::move(scov);
            } else {
              cov.insert(cov.end(), scov.begin(), scov.end());
              std::sort(cov.begin(), cov.end());
              std::vector<ExactCrossCoverage::Span> merged;
              merged.reserve(cov.size());
              for (const auto& sp : cov) {
                if (!merged.empty() && sp.first <= merged.back().second) {
                  merged.back().second = std::max(merged.back().second, sp.second);
                } else {
                  merged.push_back(sp);
                }
              }
              cov = std::move(merged);
            }
          }
        }
      }
      if (cov.empty())
        continue;
      LayerSpans ls;
      ls.layer_idx = cand_lid;
      ls.segs.reserve(cov.size());
      for (const auto& sp : cov) {
        ls.segs.emplace_back(static_cast<int32_t>(sp.first), static_cast<int32_t>(sp.second));
      }
      bufs.push_back(std::move(ls));
    }
    return bufs;
  }

  void addViaCapacitance(Net& net, std::span<TopoEdge> net_edges, std::span<double> gcaps) const
  {
    if (net_edges.empty() || net.get_via_list().empty())
      return;
    auto avgEr = [&](double z0, double z1) -> double {
      if (z1 <= z0)
        return 3.9;
      double num = 0.0, den = 0.0;
      for (const auto& d : stack.raw_dielectrics) {
        const double lo = std::max(z0, d.z0);
        const double hi = std::min(z1, d.z1);
        if (hi > lo) {
          num += (hi - lo) * d.er;
          den += (hi - lo);
        }
      }
      return den > 0.0 ? num / den : 3.9;
    };

    constexpr double kEps0 = 8.854187817e-3;
    constexpr double kPi = 3.14159265358979323846;
    const bool use_via_grid = net_edges.size() > 128;
    constexpr int kVCell = 2000;
    auto vKey = [](int cx, int cy) -> std::int64_t { return (static_cast<std::int64_t>(cx) << 32) ^ static_cast<std::uint32_t>(cy); };
    std::unordered_map<std::int64_t, std::vector<int32_t>> vgrid;
    int32_t first_wire = -1;
    for (int32_t ei = 0; ei < static_cast<int32_t>(net_edges.size()); ++ei) {
      if (!net_edges[static_cast<std::size_t>(ei)].get_is_wire())
        continue;
      if (first_wire < 0)
        first_wire = ei;
      if (use_via_grid) {
        const auto& q = net_edges[static_cast<std::size_t>(ei)].get_shape();
        const int cx = ((gtl::xl(q) + gtl::xh(q)) / 2) / kVCell;
        const int cy = ((gtl::yl(q) + gtl::yh(q)) / 2) / kVCell;
        vgrid[vKey(cx, cy)].push_back(ei);
        vgrid[vKey(gtl::xl(q) / kVCell, gtl::yl(q) / kVCell)].push_back(ei);
        vgrid[vKey(gtl::xh(q) / kVCell, gtl::yh(q) / kVCell)].push_back(ei);
      }
    }
    for (auto& v : net.get_via_list()) {
      const int32_t btm_lid = v.get_bottom_layer_shape().get_layer_idx();
      const int32_t top_lid = v.get_top_layer_shape().get_layer_idx();
      auto it_b = layers.find(btm_lid);
      auto it_t = layers.find(top_lid);
      if (it_b == layers.end() || it_t == layers.end())
        continue;
      const auto* cb = it_b->second;
      const auto* ct = it_t->second;
      const double zb = cb->z1;
      const double zt = ct->z0;
      const double H = zt - zb;
      if (H <= 0.0)
        continue;
      const auto& cut_r = v.get_cut_layer_shape().get_shape();
      const double dx = std::max(1.0, static_cast<double>(gtl::xh(cut_r) - gtl::xl(cut_r))) * micron_per_dbu;
      const double dy = std::max(1.0, static_cast<double>(gtl::yh(cut_r) - gtl::yl(cut_r))) * micron_per_dbu;
      const double r_eq = std::sqrt(dx * dy / kPi);
      const double pitch = 0.5 * (cb->wmin + cb->smin + ct->wmin + ct->smin);
      const double R_eff = std::max(r_eq * 2.718281828, pitch);
      const double er = avgEr(zb, zt);
      const double c_via = 0.5 * 2.0 * kPi * kEps0 * er * H / std::log(R_eff / r_eq);

      const int32_t vpx = gtl::x(v.get_point());
      const int32_t vpy = gtl::y(v.get_point());
      int32_t best = -1;
      double best_d = 1e30;
      auto consider = [&](int32_t ei) {
        const auto& e = net_edges[static_cast<std::size_t>(ei)];
        if (!e.get_is_wire())
          return;
        if (e.get_layer_idx() != btm_lid && e.get_layer_idx() != top_lid)
          return;
        const auto& q = e.get_shape();
        const double ddx = std::max({0.0, static_cast<double>(vpx - gtl::xh(q)), static_cast<double>(gtl::xl(q) - vpx)});
        const double ddy = std::max({0.0, static_cast<double>(vpy - gtl::yh(q)), static_cast<double>(gtl::yl(q) - vpy)});
        const double d = ddx + ddy;
        if (d < best_d) {
          best_d = d;
          best = ei;
        }
      };
      if (use_via_grid) {
        const int vx = vpx / kVCell, vy = vpy / kVCell;
        for (int dx_c = -1; dx_c <= 1; ++dx_c) {
          for (int dy_c = -1; dy_c <= 1; ++dy_c) {
            if (auto it_g = vgrid.find(vKey(vx + dx_c, vy + dy_c)); it_g != vgrid.end()) {
              for (int32_t ei : it_g->second)
                consider(ei);
            }
          }
        }
      } else {
        for (int32_t ei = 0; ei < static_cast<int32_t>(net_edges.size()); ++ei)
          consider(ei);
      }
      if (best < 0)
        best = first_wire;
      if (best >= 0)
        gcaps[static_cast<std::size_t>(best)] += c_via;
    }
  }
};

double lateralShield(const CapResponseEvaluator& evaluator, const TopoEdge& edge, const CrossSpan& span, double width_um, double vertical_cap, double length)
{
  if (length <= 0.0)
    return 1.0;
  const double isolated = evaluator.evaluateIsolatedVerticalFlux(edge.get_layer_idx(), span.below_lid, span.above_lid, width_um);
  return isolated > 1e-9 ? std::clamp((vertical_cap / length) / isolated, 0.0, 1.0) : 1.0;
}

void evaluateCrossLayer(const MultiNeighborCache& multi, const CornerGeometry& geometry, const CapResponseEvaluator& evaluator, const TopoEdge& edge,
                        const CrossSpan& cs, double shield, int32_t global_id, const TopoEdge* edge_base, double& ground,
                        std::vector<CrossObservation>& observations)
{
  const double unit = geometry.micron_per_dbu;
  const auto lid = edge.get_layer_idx();
  const double max_gap = 15.0 * geometry.layers.at(lid)->smin;
  const auto partners = multi.crossLayerPartners(edge, cs.lo, cs.hi, unit, 2, signoff::kMaxPairSpan, max_gap);
  for (const auto& cp : partners) {
    const double length = static_cast<double>(cp.hi - cp.lo) * unit;
    if (length <= 0.0)
      continue;
    const auto other = cp.edge->get_layer_idx();
    const auto partner = evaluator.toProcessLayer(other);
    if (!partner)
      continue;
    const double per_um = evaluator.evaluateCrossLayerCoupling(lid, other, edge.get_width() * unit, cp.edge->get_width() * unit, cp.abs_offset_um);
    if (!(per_um > 0.0))
      continue;
    const int dir = cp.signed_span < 0 ? -1 : 1;
    const auto plane = evaluator.toProcessLayer(dir > 0 ? cs.above_lid : cs.below_lid);
    if (plane && (dir > 0 ? *plane < *partner : *plane > *partner))
      continue;

    std::vector<std::pair<int32_t, double>> screens;
    screens.reserve(cp.span - 1);
    for (int s = 1; s < cp.span; ++s) {
      const int32_t screen = multi.layerAtSpan(lid, dir * s);
      if (screen <= 0)
        continue;
      const double coverage = multi.corridorCoverage(edge, *cp.edge, cp.lo, cp.hi, unit, dir * s, &geometry.etch_delta_dbu);
      screens.emplace_back(screen, coverage);
    }
    const double transmission = evaluator.evaluateCorridorTransmission(lid, other, screens);
    const double cap = length * per_um * transmission * cp.unshielded;
    if (!(cap > 0.0))
      continue;
    if (cp.edge->get_is_special_net()) {
      ground += 0.5 * cap * shield;
    } else if (cp.edge->get_net_idx() != edge.get_net_idx()) {
      observations.push_back({global_id, static_cast<int32_t>(cp.edge - edge_base), cap, shield});
    }
  }
}

CornerResult evaluateCorner(Database& db, SharedGeometry& shared, const CornerData& corner, int32_t threads)
{
  auto& layout = db.get_layout_data();
  auto& pool = shared.patches.topology;
  const auto* edge_base = pool.get_edge_pool().data();
  const int32_t nets = layout.get_regular_net_num();
  const CapResponseEvaluator evaluator(corner.get_cap_library(), *corner.get_process_technology(), db.get_layer_table());
  const CornerGeometry geometry(db, corner, shared);
  const auto& neighbors = shared.neighbors;
  const double unit = geometry.micron_per_dbu;
  CornerResult result(pool.get_edge_pool().size(), nets);
  std::vector<std::string> errors(nets);
#pragma omp parallel for schedule(dynamic) num_threads(threads)
  for (int32_t net = 0; net < nets; ++net) {
    try {
      auto edges = pool.get_net_edge_list(net);
      const auto offset = pool.get_net_edge_range(net).get_offset();
      auto ground = std::span(result.ground).subspan(offset, edges.size());
      for (const auto& edge : edges) {
        if (!edge.get_is_wire() || !evaluator.toProcessLayer(edge.get_layer_idx()))
          continue;
        const int32_t id = offset + edge.get_edge_idx();
        double& g = ground[edge.get_edge_idx()];
        const auto& seg = edge.get_line_segment();
        const auto down = geometry.crossings(edge.get_layer_idx(), seg, false);
        const auto up = geometry.crossings(edge.get_layer_idx(), seg, true);
        for (const auto& cs : mergeExactCrossSpans(seg.get_lower(), seg.get_upper(), down, up)) {
          double vertical = 0.0, length = 0.0;
          for (const auto& part : neighbors.pieces(edge, cs.lo, cs.hi, unit, cs.below_lid, cs.above_lid, evaluator)) {
            if (part.kind == MultiNeighborCache::PieceKind::kZero)
              continue;
            const double len = unit * static_cast<double>(part.hi - part.lo);
            auto fold = [&](const TopoEdge* neighbor, double per_um) {
              if (!neighbor || per_um < 0.0)
                return;
              if (neighbor->get_is_special_net()) {
                g += len * per_um;
              } else if (neighbor->get_net_idx() != net) {
                result.lateral[net].push_back(
                    {id, static_cast<int32_t>(neighbor - edge_base), static_cast<int32_t>(part.lo), static_cast<int32_t>(part.hi), len * per_um});
              }
            };
            const auto response = part.kind == MultiNeighborCache::PieceKind::kNormal ? evaluator.evaluatePiece(part.geom) : std::nullopt;
            signoff::BaseCapResult base;
            if (response) {
              base = response->base;
              vertical += len * (base.c_ref + base.c_below + base.c_above);
              length += len;
            } else {
              auto side_gap = [&](const TopoEdge* nb, bool low) {
                if (!nb)
                  return -1.0;
                const auto& r = nb->get_shape();
                const bool horizontal = nb->get_line_segment().get_is_horizontal();
                const auto& master = edge.get_shape();
                const auto x0 = seg.get_is_horizontal() ? gtl::yl(master) : gtl::xl(master);
                const auto x1 = seg.get_is_horizontal() ? gtl::yh(master) : gtl::xh(master);
                const auto lo = horizontal ? gtl::yl(r) : gtl::xl(r);
                const auto hi = horizontal ? gtl::yh(r) : gtl::xh(r);
                return std::max(0.0, unit * (low ? x0 - hi : lo - x1));
              };
              base = evaluator.evaluateFallback(edge.get_layer_idx(), cs.below_lid, cs.above_lid, edge.get_width() * unit, side_gap(part.left, true),
                                                side_gap(part.right, false));
              if (base.status != signoff::QueryStatus::kOk)
                throw std::runtime_error("invalid signoff wire context");
            }
            g += len * (base.c_ref + base.c_below + base.c_above);
            fold(part.left, base.c_left);
            fold(part.right, base.c_right);
            if (response)
              fold(part.finite, response->c_finite);
          }
          const auto shield = lateralShield(evaluator, edge, cs, edge.get_width() * unit, vertical, length);
          evaluateCrossLayer(neighbors, geometry, evaluator, edge, cs, shield, id, edge_base, g, result.cross[net]);
        }
      }
      geometry.addViaCapacitance(layout.get_net_list()[net], edges, ground);
    } catch (const std::exception& error) {
      errors[net] = error.what();
    }
  }
  for (int32_t net = 0; net < nets; ++net) {
    if (!errors[net].empty())
      RCXLOG.error(Loc::current(), "CapExtractor failed on net ", net, ": ", errors[net]);
  }
  return result;
}

// Phase 3. Reconcile on physical pieces before folding them back to their routing owners.
struct PairCap
{
  int32_t a, b;
  double cap;
};

double reconcilePair(std::span<const LateralObservation> observations)
{
  if (observations.size() == 1)
    return observations.front().cap;
  ReciprocalCap reciprocal;
  for (const auto& obs : observations)
    reciprocal.add(obs.first < obs.second, obs.lo, obs.hi, obs.cap);
  return reciprocal.value();
}

double reconcilePair(std::span<const CrossObservation> observations)
{
  // Average the two directed totals and apply each endpoint's weighted lateral shield once.
  double sum[2]{}, weighted[2]{};
  for (const auto& obs : observations) {
    const auto direction = obs.first < obs.second ? 0 : 1;
    sum[direction] += obs.cap;
    weighted[direction] += obs.cap * obs.shield;
  }
  if (sum[0] == 0.0 || sum[1] == 0.0)
    return weighted[0] + weighted[1];
  return 0.5 * (sum[0] + sum[1]) * ((weighted[0] / sum[0]) * (weighted[1] / sum[1]));
}

constexpr std::size_t kShards = 64;
using PairShards = std::array<std::vector<PairCap>, kShards>;

template <class Observation>
PairShards reconcile(std::vector<std::vector<Observation>>& nets, const std::vector<int32_t>& owners, int threads)
{
  auto key = [](const Observation& obs) { return std::pair{std::min(obs.first, obs.second), std::max(obs.first, obs.second)}; };
  auto shard = [&](const Observation& obs) {
    const auto [a, b] = key(obs);
    const std::uint64_t hash = (a * 2654435761ULL) ^ (b * 40503ULL);
    return (hash ^ (hash >> 16) ^ (hash >> 32)) & (kShards - 1);
  };
  // Prefix sums give each worker a disjoint slice of every shard.
  std::vector<std::array<std::size_t, kShards>> offsets(threads);
  std::array<std::vector<Observation>, kShards> shards;
#pragma omp parallel for schedule(static) num_threads(threads)
  for (int t = 0; t < threads; ++t) {
    for (auto n = nets.size() * t / threads; n < nets.size() * (t + 1) / threads; ++n) {
      for (const auto& obs : nets[n])
        ++offsets[t][shard(obs)];
    }
  }
  for (std::size_t s = 0; s < kShards; ++s) {
    std::size_t size = 0;
    for (auto& worker : offsets) {
      const auto count = worker[s];
      worker[s] = size;
      size += count;
    }
    shards[s].resize(size);
  }
#pragma omp parallel for schedule(static) num_threads(threads)
  for (int t = 0; t < threads; ++t) {
    auto next = offsets[t];
    for (auto n = nets.size() * t / threads; n < nets.size() * (t + 1) / threads; ++n) {
      for (const auto& obs : nets[n]) {
        const auto s = shard(obs);
        shards[s][next[s]++] = obs;
      }
      std::vector<Observation>().swap(nets[n]);
    }
  }
  PairShards result;
#pragma omp parallel for schedule(dynamic) num_threads(threads)
  for (std::size_t s = 0; s < kShards; ++s) {
    auto& records = shards[s];
    std::sort(records.begin(), records.end(), [&](const auto& x, const auto& y) { return key(x) < key(y); });
    for (std::size_t i = 0; i < records.size();) {
      const auto pair = key(records[i]);
      std::size_t j = i + 1;
      while (j < records.size() && key(records[j]) == pair)
        ++j;
      const auto a = owners[pair.first];
      const auto b = owners[pair.second];
      if (a != b) {
        const double cap = reconcilePair(std::span<const Observation>(records).subspan(i, j - i));
        if (cap > 0.0)
          result[s].push_back({a, b, cap});
      }
      i = j;
    }
  }
  return result;
}

void publishCorner(Database& db, const std::vector<int32_t>& owners, CornerResult& result, int32_t corner, int threads)
{
  auto& pool = db.get_topo_pool();
  auto& rc = db.get_rc_data();
  auto lateral = reconcile(result.lateral, owners, threads);
  auto cross = reconcile(result.cross, owners, threads);

  std::vector<double> ground(pool.get_edge_pool().size());
  for (std::size_t i = 0; i < owners.size(); ++i)
    ground[owners[i]] += result.ground[i];

  // An owner can collect multiple pieces. Limit all its incident cross-layer pairs proportionally
  // if their combined debit would exhaust its ground, independent of pair traversal order.
  std::vector<double> scale(ground.size());
  for (const auto& shard : cross) {
    for (const auto& pair : shard) {
      scale[pair.a] += 0.5 * pair.cap;
      scale[pair.b] += 0.5 * pair.cap;
    }
  }
  for (std::size_t i = 0; i < scale.size(); ++i) {
    scale[i] = scale[i] > ground[i] ? ground[i] / scale[i] : 1.0;
  }
  for (auto& shard : cross) {
    for (auto& pair : shard) {
      pair.cap *= std::min(scale[pair.a], scale[pair.b]);
      ground[pair.a] -= 0.5 * pair.cap;
      ground[pair.b] -= 0.5 * pair.cap;
    }
  }

  for (const auto& edge : pool.get_edge_pool()) {
    const auto id = pool.get_edge_idx(edge.get_net_idx(), edge.get_edge_idx());
    rc.get_corner_net_ground_capacitance_list({corner, edge.get_net_idx()})[edge.get_edge_idx()] = std::max(0.0, ground[id]);
  }

  auto& merged = rc.get_merged_coupling_capacitance_map();
  const auto count = db.get_corner_data_list().size();
  if (corner == 0) {
    std::size_t pairs = 0;
    for (std::size_t s = 0; s < kShards; ++s)
      pairs += lateral[s].size() + cross[s].size();
    merged.reserve(pairs);
  }
  for (const auto* family : {&lateral, &cross}) {
    for (const auto& shard : *family) {
      for (const auto& pair : shard) {
        if (pair.cap <= 0.0)
          continue;
        auto& values = merged[CouplingKey(pair.a, pair.b)];
        if (values.empty())
          values.resize(count);
        values[corner] += pair.cap;
      }
    }
  }
}

}  // namespace

void CapExtractor::initInst()
{
  if (_ce_instance == nullptr) {
    _ce_instance = new CapExtractor();
  }
}

CapExtractor& CapExtractor::getInst()
{
  if (_ce_instance == nullptr) {
    RCXLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_ce_instance;
}

void CapExtractor::destroyInst()
{
  if (_ce_instance != nullptr) {
    delete _ce_instance;
    _ce_instance = nullptr;
  }
}

void CapExtractor::extract()
{
  Monitor monitor;
  RCXLOG.info(Loc::current(), "Starting...");

  auto& database = RCXDM.getDatabase();
  const auto& corners = database.get_corner_data_list();
  const auto nets = database.get_layout_data().get_regular_net_num();
  database.get_rc_data().initCapacitance(static_cast<int32_t>(corners.size()), nets, database.get_topo_pool());
  if (corners.empty() || nets == 0)
    return;

  const auto threads = RCXUTIL.getThreadNum(nets, RCXDM.getConfig().thread_number);
  SharedGeometry geometry(database, threads);
  for (std::size_t index = 0; index < corners.size(); ++index) {
    auto result = evaluateCorner(database, geometry, corners[index], threads);
    publishCorner(database, geometry.patches.owners, result, static_cast<int32_t>(index), threads);
  }

  RCXLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

// private

CapExtractor* CapExtractor::_ce_instance = nullptr;

}  // namespace ircx
