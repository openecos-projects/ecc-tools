#include "LayoutSceneBuilder.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <stdexcept>
#include <utility>
#include <vector>

#include "EdgeEtchInterval.hpp"
#include "ProcessBinding.hpp"
#include "ircx/itf/Conductor.hpp"
#include "ircx/itf/Table.hpp"
#include "ircx/process/SpatialEvaluator.hpp"
#include "ircx/process/Evaluator.hpp"

namespace ircx::field_solver {

namespace {

constexpr double kMinBoxDimUm = 1e-4;

struct LayerElevation
{
  double z0 = 0.0;
  double z1 = 0.0;
  double capacitive_etch = 0.0;
  double wmin_si = 0.0;
  bool is_via = false;
  bool valid = false;
};

LayerElevation resolveLayerElevation(const FieldStack& stack, int32_t design_layer_idx)
{
  if (const FieldLayer* fl = stack.findRoutingByDesignIdx(design_layer_idx); fl != nullptr) {
    return {fl->z0, fl->z1, fl->capacitive_etch, fl->wmin, false, fl->z1 > fl->z0 + 1e-9};
  }
  if (const FieldViaLayer* vl = stack.findViaByDesignIdx(design_layer_idx); vl != nullptr) {
    return {vl->z0, vl->z1, 0.0, 0.0, true, vl->z1 > vl->z0 + 1e-9};
  }
  return {};
}

bool prepareDbuRect(const GTLRectInt& rect,
                    double xy_scale,
                    double cap_etch_per_side,
                    bool is_horizontal,
                    bool apply_etch,
                    GTLRectInt& out_rect)
{
  int32_t rx0 = boost::polygon::xl(rect);
  int32_t ry0 = boost::polygon::yl(rect);
  int32_t rx1 = boost::polygon::xh(rect);
  int32_t ry1 = boost::polygon::yh(rect);
  if (rx1 <= rx0 || ry1 <= ry0) {
    return false;
  }

  if (apply_etch && std::abs(cap_etch_per_side) > 1e-12 && xy_scale > 0.0) {
    const int32_t etch_dbu = static_cast<int32_t>(std::llround(cap_etch_per_side / xy_scale));
    if (etch_dbu != 0) {
      if (is_horizontal) {
        const int64_t mid2 = static_cast<int64_t>(ry0) + static_cast<int64_t>(ry1);
        const int64_t new_w = std::max<int64_t>(1, static_cast<int64_t>(ry1) - ry0 - 2LL * etch_dbu);
        ry0 = static_cast<int32_t>((mid2 - new_w) / 2);
        ry1 = static_cast<int32_t>(ry0 + new_w);
      } else {
        const int64_t mid2 = static_cast<int64_t>(rx0) + static_cast<int64_t>(rx1);
        const int64_t new_w = std::max<int64_t>(1, static_cast<int64_t>(rx1) - rx0 - 2LL * etch_dbu);
        rx0 = static_cast<int32_t>((mid2 - new_w) / 2);
        rx1 = static_cast<int32_t>(rx0 + new_w);
      }
    }
  }

  if (rx1 <= rx0 || ry1 <= ry0) {
    return false;
  }
  out_rect = GTLRectInt(rx0, ry0, rx1, ry1);
  return true;
}

bool makeSiliconBoxFromDbuRect(const GTLRectInt& rect,
                               double xy_scale,
                               double z0,
                               double z1,
                               int tag,
                               sfs::Box3D& out_box)
{
  const int32_t rx0 = boost::polygon::xl(rect);
  const int32_t ry0 = boost::polygon::yl(rect);
  const int32_t rx1 = boost::polygon::xh(rect);
  const int32_t ry1 = boost::polygon::yh(rect);
  if (rx1 <= rx0 || ry1 <= ry0 || z1 <= z0 + 1e-9) {
    return false;
  }

  const double xl = static_cast<double>(rx0) * xy_scale;
  const double yl = static_cast<double>(ry0) * xy_scale;
  const double xr = static_cast<double>(rx1) * xy_scale;
  const double yr = static_cast<double>(ry1) * xy_scale;
  if (xr <= xl + 1e-9 || yr <= yl + 1e-9) {
    return false;
  }
  if ((xr - xl) < 0.1 * kMinBoxDimUm && (yr - yl) < 0.1 * kMinBoxDimUm) {
    return false;
  }
  out_box = sfs::Box3D(xl, yl, z0, xr, yr, z1, tag);
  return true;
}

int64_t rectOverlapArea(const GTLRectInt& a, const GTLRectInt& b)
{
  const int64_t ox = std::min<int64_t>(boost::polygon::xh(a), boost::polygon::xh(b)) -
                     std::max<int64_t>(boost::polygon::xl(a), boost::polygon::xl(b));
  const int64_t oy = std::min<int64_t>(boost::polygon::yh(a), boost::polygon::yh(b)) -
                     std::max<int64_t>(boost::polygon::yl(a), boost::polygon::yl(b));
  return (ox > 0 && oy > 0) ? (ox * oy) : 0;
}

int64_t rectManhattanGap(const GTLRectInt& a, const GTLRectInt& b)
{
  const int64_t dx = std::max<int64_t>(
      {0,
       static_cast<int64_t>(boost::polygon::xl(a)) - boost::polygon::xh(b),
       static_cast<int64_t>(boost::polygon::xl(b)) - boost::polygon::xh(a)});
  const int64_t dy = std::max<int64_t>(
      {0,
       static_cast<int64_t>(boost::polygon::yl(a)) - boost::polygon::yh(b),
       static_cast<int64_t>(boost::polygon::yl(b)) - boost::polygon::yh(a)});
  return dx + dy;
}

int32_t findBestGlobalEdgeForRect(std::span<TopoEdge> edge_list,
                                  int32_t global_offset,
                                  int32_t layer_idx,
                                  bool is_via_layer,
                                  const GTLRectInt& query_rect)
{
  int32_t best_same_layer = -1;
  int64_t best_same_overlap = -1;
  int64_t best_same_dist = std::numeric_limits<int64_t>::max();

  int32_t best_any_layer = -1;
  int64_t best_any_dist = std::numeric_limits<int64_t>::max();

  for (int32_t local_idx = 0; local_idx < static_cast<int32_t>(edge_list.size()); ++local_idx) {
    const TopoEdge& e = edge_list[local_idx];
    if (e.get_is_contact()) {
      continue;
    }
    const GTLRectInt& er = e.get_shape();
    const int64_t dist = rectManhattanGap(er, query_rect);
    if (dist < best_any_dist) {
      best_any_dist = dist;
      best_any_layer = global_offset + local_idx;
    }

    if (e.get_is_via() != is_via_layer || e.get_layer_idx() != layer_idx) {
      continue;
    }
    const int64_t ov = rectOverlapArea(er, query_rect);
    if (ov > best_same_overlap || (ov == best_same_overlap && dist < best_same_dist)) {
      best_same_overlap = ov;
      best_same_dist = dist;
      best_same_layer = global_offset + local_idx;
    }
  }
  return (best_same_layer >= 0) ? best_same_layer : best_any_layer;
}

int encodePinShieldTag(int32_t global_edge_idx)
{
  return -static_cast<int>(global_edge_idx + 2);
}

bool touchesAnyRect(const GTLRectInt& r, const std::vector<GTLRectInt>& rects)
{
  for (const GTLRectInt& pr : rects) {
    if (rectManhattanGap(r, pr) <= 1) {
      return true;
    }
  }
  return false;
}

bool hasCapacitiveEtchTables(const itf::Conductor* conductor)
{
  if (conductor == nullptr) {
    return false;
  }
  for (const auto& etch : conductor->etch_tables) {
    if (etch.effect != itf::EffectDomain::kResistance) {
      return true;
    }
  }
  return false;
}

}  // namespace

LayoutScene3D LayoutSceneBuilder::build(Database& database, const FieldStack& stack, int32_t corner_idx)
{
  if (stack.capacitance_issue)
    throw std::runtime_error("LayoutSceneBuilder: " + *stack.capacitance_issue);
  if (stack.via_capacitance_issue)
    throw std::runtime_error("LayoutSceneBuilder: " + *stack.via_capacitance_issue);
  LayoutData& layout_data = database.get_layout_data();
  TopoPool& topo_pool = database.get_topo_pool();

  const int32_t dbu_per_um = layout_data.get_dbu_per_micron();
  if (dbu_per_um <= 0) {
    throw std::runtime_error("LayoutSceneBuilder: invalid dbu_per_micron");
  }
  const double micron_per_dbu = 1.0 / static_cast<double>(dbu_per_um);
  const double xy_scale = micron_per_dbu * stack.geometry_scale;

  const int32_t net_num = layout_data.get_regular_net_num();
  auto& corner_list = database.get_corner_data_list();
  CornerData* active_corner =
      (corner_idx >= 0 && corner_idx < static_cast<int32_t>(corner_list.size()))
          ? &corner_list[static_cast<std::size_t>(corner_idx)]
          : nullptr;
  if (active_corner && active_corner->get_process_technology()) {
    if (auto status = process::validateProcessEvaluation(*active_corner->get_process_technology(), itf::EffectDomain::kCapacitance); !status)
      throw std::runtime_error("LayoutSceneBuilder: " + status.error);
  }
  auto& etch_pool = database.get_corner_net_etch_profile_pool();
  const bool has_etch_pool =
      (active_corner != nullptr && corner_idx < etch_pool.get_corner_num() &&
       net_num <= etch_pool.get_net_num());

  LayoutScene3D result;
  result.scene.background_er = stack.background_er;
  result.scene.boundary = sfs::DomainBoundary3D::chip_default();
  result.scene.dielectric_layers = stack.dielectric_layers;
  result.net_to_cond.assign(static_cast<std::size_t>(std::max(0, net_num)), -1);
  result.scene.conductors.reserve(static_cast<std::size_t>(std::max(0, net_num)));
  result.cond_to_net.reserve(static_cast<std::size_t>(std::max(0, net_num)));

  std::vector<Net>& net_list = layout_data.get_net_list();
  std::map<int32_t, GTLPolySetInt> all_signal_layer_polys;

  for (int32_t net_idx = 0; net_idx < net_num; ++net_idx) {
    std::span<TopoEdge> edge_list = topo_pool.get_net_edge_list(net_idx);
    if (edge_list.empty()) {
      continue;
    }
    const int32_t edge_offset = topo_pool.get_net_edge_range(net_idx).get_offset();
    Net& net = net_list[net_idx];

    // 1. Partition pin geometry into standard-cell LEF PIN ports (equipotential passive shields,
    //    excluded from interconnect charge integration per PIN_CAP NONE) vs top-level IO ports.
    std::map<int32_t, GTLPolySetInt> stdcell_pin_polys;
    std::map<int32_t, std::vector<GTLRectInt>> stdcell_pin_rects;
    std::map<int32_t, GTLPolySetInt> extra_active_polys;

    for (Pin& pin : net.get_pin_list()) {
      const bool is_io_port = pin.get_is_port();
      for (LayerShape& ls : pin.get_layer_shape_list()) {
        const int32_t lidx = ls.get_layer_idx();
        const LayerElevation elev = resolveLayerElevation(stack, lidx);
        if (!elev.valid) {
          continue;
        }
        GTLRectInt r;
        if (!prepareDbuRect(ls.get_shape(), xy_scale, 0.0, true, false, r)) {
          continue;
        }
        if (is_io_port) {
          extra_active_polys[lidx].insert(r);
        } else {
          stdcell_pin_polys[lidx].insert(r);
          stdcell_pin_rects[lidx].push_back(r);
        }
      }
    }

    // 2. Collect routed via top/bottom metal enclosures and routing delta patches into extra_active_polys.
    //    DEF routed via pads and routing patches are active interconnect geometry
    for (Via& via : net.get_via_list()) {
      for (const LayerShape& enc : {via.get_bottom_layer_shape(), via.get_top_layer_shape()}) {
        const int32_t lidx = enc.get_layer_idx();
        const LayerElevation elev = resolveLayerElevation(stack, lidx);
        if (!elev.valid || elev.is_via) {
          continue;
        }
        GTLRectInt r;
        if (prepareDbuRect(enc.get_shape(), xy_scale, 0.0, true, false, r)) {
          extra_active_polys[lidx].insert(r);
        }
      }
    }
    for (Patch& patch : net.get_patch_list()) {
      const int32_t lidx = patch.get_layer_idx();
      const LayerElevation elev = resolveLayerElevation(stack, lidx);
      if (!elev.valid || elev.is_via) {
        continue;
      }
      GTLRectInt r;
      if (prepareDbuRect(patch.get_shape(), xy_scale, 0.0, true, false, r)) {
        extra_active_polys[lidx].insert(r);
      }
    }

    // 3. Clip each TopoEdge against standard-cell PIN ports and previously claimed same-layer geometry
    //    so distributed per-TopoEdge tags remain intact with zero corner/stub overlap.
    std::map<int32_t, GTLPolySetInt> claimed_layer_polys = stdcell_pin_polys;
    std::vector<sfs::Box3D> active_blocks;
    active_blocks.reserve(edge_list.size() + net.get_patch_list().size() + 2 * net.get_via_list().size());

    NetEtchProfile* net_etch_profile =
        has_etch_pool ? &etch_pool.get_item(CornerNetIdx(corner_idx, net_idx)) : nullptr;

    struct EtchedEdgeSpan
    {
      GTLRectInt rect;
      double z0 = 0.0;
      double z1 = 0.0;
    };
    std::vector<EtchedEdgeSpan> edge_spans;
    std::vector<GTLRectInt> piece_rects;

    for (int32_t local_idx = 0; local_idx < static_cast<int32_t>(edge_list.size()); ++local_idx) {
      TopoEdge& edge = edge_list[local_idx];
      if (edge.get_is_contact()) {
        continue;
      }
      const int32_t global_edge_idx = edge_offset + local_idx;
      const int32_t lidx = edge.get_layer_idx();
      const LayerElevation elev = resolveLayerElevation(stack, lidx);
      if (!elev.valid) {
        continue;
      }

      edge_spans.clear();
      const bool is_horiz = !edge.get_is_via() && edge.get_line_segment().get_is_horizontal();
      const itf::Conductor* conductor =
          (!elev.is_via && active_corner != nullptr)
              ? findProcessConductor(*active_corner, database.get_layer_table(), lidx)
              : nullptr;
      const bool use_interval_profile =
          (net_etch_profile != nullptr && !elev.is_via &&
           (hasCapacitiveEtchTables(conductor) ||
            (conductor != nullptr && conductor->thickness_polynomial.has_value())));

      if (use_interval_profile && xy_scale > 0.0) {
        std::span<const EdgeEtchInterval> iv_list = net_etch_profile->get_edge_interval_list(local_idx);
        const GTLRectInt& raw_shape = edge.get_shape();
        const int32_t shape_lo = is_horiz ? boost::polygon::xl(raw_shape) : boost::polygon::yl(raw_shape);
        const int32_t shape_hi = is_horiz ? boost::polygon::xh(raw_shape) : boost::polygon::yh(raw_shape);
        for (std::size_t iv_i = 0; iv_i < iv_list.size(); ++iv_i) {
          const EdgeEtchInterval& iv = iv_list[iv_i];
          int32_t lo_dbu = (iv_i == 0)
                               ? shape_lo
                               : std::max(shape_lo, static_cast<int32_t>(std::llround(iv.get_start_coord() / xy_scale)));
          int32_t hi_dbu = (iv_i + 1 == iv_list.size())
                               ? shape_hi
                               : std::min(shape_hi, static_cast<int32_t>(std::llround(iv.get_end_coord() / xy_scale)));
          if (hi_dbu <= lo_dbu) {
            continue;
          }
          double w_si = static_cast<double>(edge.get_width()) * xy_scale;
          double c_si = static_cast<double>(edge.get_line_segment().get_coord()) * xy_scale;
          const double lo_sp_si = iv.get_lower_spacing();
          const double hi_sp_si = iv.get_upper_spacing();
          for (const auto& etch : conductor->etch_tables) {
            if (etch.effect == itf::EffectDomain::kResistance) {
              continue;
            }
            double lo_e = etch.table.query(w_si, lo_sp_si).value_or(0.0);
            double hi_e = etch.table.query(w_si, hi_sp_si).value_or(0.0);
            if (lo_sp_si >= 0.0 && lo_e < -0.5 * lo_sp_si) {
              lo_e = -0.5 * lo_sp_si;
            }
            if (hi_sp_si >= 0.0 && hi_e < -0.5 * hi_sp_si) {
              hi_e = -0.5 * hi_sp_si;
            }
            c_si += 0.5 * (lo_e - hi_e);
            w_si -= (lo_e + hi_e);
          }
          w_si -= 2.0 * elev.capacitive_etch;
          if (!(w_si > 1e-6)) {
            continue;
          }
          const int32_t t_lo = static_cast<int32_t>(std::llround((c_si - 0.5 * w_si) / xy_scale));
          const int32_t t_hi = std::max(t_lo + 1, static_cast<int32_t>(std::llround((c_si + 0.5 * w_si) / xy_scale)));
          double iv_thick = iv.get_resistance_geometry().thickness;
          if (conductor != nullptr && conductor->thickness_polynomial) {
            const double mid_pos = 0.5 * (iv.get_start_coord() + iv.get_end_coord());
            if (auto cap_g = process::evaluateSegmentGeometry(*conductor, iv.get_drawn_geometry(), iv.get_resistance_segment(),
                                                     mid_pos, itf::EffectDomain::kCapacitance)) {
              iv_thick = cap_g->thickness;
            }
          }
          const double z1_iv = (iv_thick > 1e-6) ? (elev.z0 + iv_thick) : elev.z1;
          edge_spans.push_back({is_horiz ? GTLRectInt(lo_dbu, t_lo, hi_dbu, t_hi)
                                         : GTLRectInt(t_lo, lo_dbu, t_hi, hi_dbu),
                                elev.z0,
                                z1_iv});
        }
      }

      if (edge_spans.empty()) {
        GTLRectInt etched;
        if (!prepareDbuRect(edge.get_shape(),
                            xy_scale,
                            elev.capacitive_etch,
                            is_horiz,
                            /*apply_etch=*/!elev.is_via,
                            etched)) {
          continue;
        }
        edge_spans.push_back({etched, elev.z0, elev.z1});
      }

      const int32_t wmin_dbu =
          (xy_scale > 0.0 && elev.wmin_si > 0.0)
              ? static_cast<int32_t>(std::llround(elev.wmin_si / xy_scale))
              : edge.get_width();
      const int32_t sliver_thresh_dbu = std::max<int32_t>(2, wmin_dbu / 8);
      const auto it_pins = stdcell_pin_rects.find(lidx);

      for (const EtchedEdgeSpan& sp : edge_spans) {
        GTLPolySetInt piece;
        piece.insert(sp.rect);
        auto& claimed = claimed_layer_polys[lidx];
        piece -= claimed;
        claimed.insert(sp.rect);

        piece_rects.clear();
        piece.get_rectangles(piece_rects);
        for (const GTLRectInt& pr : piece_rects) {
          const int32_t min_dim = std::min(boost::polygon::xh(pr) - boost::polygon::xl(pr),
                                           boost::polygon::yh(pr) - boost::polygon::yl(pr));
          if (!elev.is_via && min_dim <= sliver_thresh_dbu && it_pins != stdcell_pin_rects.end() &&
              touchesAnyRect(pr, it_pins->second)) {
            stdcell_pin_polys[lidx].insert(pr);
            continue;
          }
          sfs::Box3D box;
          if (makeSiliconBoxFromDbuRect(pr, xy_scale, sp.z0, sp.z1, global_edge_idx, box)) {
            active_blocks.push_back(box);
          }
        }
      }
    }

    // 4. Emit remaining non-overlapping overhangs from via landing pads, patches, and top-level IO ports
    for (auto& [lidx, extra_poly] : extra_active_polys) {
      const LayerElevation elev = resolveLayerElevation(stack, lidx);
      if (!elev.valid) {
        continue;
      }
      auto& claimed = claimed_layer_polys[lidx];
      extra_poly -= claimed;
      claimed += extra_poly;

      piece_rects.clear();
      extra_poly.get_rectangles(piece_rects);
      for (const GTLRectInt& er : piece_rects) {
        const int32_t tag_edge = findBestGlobalEdgeForRect(edge_list, edge_offset, lidx, elev.is_via, er);
        if (tag_edge < 0) {
          continue;
        }
        sfs::Box3D box;
        if (makeSiliconBoxFromDbuRect(er, xy_scale, elev.z0, elev.z1, tag_edge, box)) {
          active_blocks.push_back(box);
        }
      }
    }

    // 5. Decompose merged standard-cell LEF PIN ports into disjoint passive shield_blocks
    std::vector<sfs::Box3D> shield_blocks;
    for (const auto& [lidx, pin_poly] : stdcell_pin_polys) {
      const LayerElevation elev = resolveLayerElevation(stack, lidx);
      if (!elev.valid) {
        continue;
      }
      piece_rects.clear();
      pin_poly.get_rectangles(piece_rects);
      for (const GTLRectInt& sr : piece_rects) {
        const int32_t owner_edge = findBestGlobalEdgeForRect(edge_list, edge_offset, lidx, elev.is_via, sr);
        if (owner_edge < 0) {
          continue;
        }
        sfs::Box3D box;
        if (makeSiliconBoxFromDbuRect(sr, xy_scale, elev.z0, elev.z1, encodePinShieldTag(owner_edge), box)) {
          shield_blocks.push_back(box);
        }
      }
    }

    for (const auto& [lidx, net_layer_poly] : claimed_layer_polys) {
      all_signal_layer_polys[lidx] += net_layer_poly;
    }

    if (active_blocks.empty() && shield_blocks.empty()) {
      continue;
    }

    const int32_t cond_id = static_cast<int32_t>(result.scene.conductors.size());
    result.net_to_cond[static_cast<std::size_t>(net_idx)] = cond_id;
    result.cond_to_net.push_back(net_idx);
    result.scene.conductors.emplace_back(
        std::move(active_blocks), std::move(shield_blocks), net.get_net_name());
  }

  // 6. Build deduplicated 0V ground_shields from environment ground shapes (SPECIALNETS wires/rects/vias,
  //    VDD/VSS & unconnected cell pins, cell LEF OBS metals, fills) + special_edge_pool fallback,
  //    subtracting all regular signal net regions per layer so macro OBS can never short a signal net.
  std::map<int32_t, GTLPolySetInt> ground_layer_polys;

  for (LayerShape& gs : layout_data.get_env_ground_shapes()) {
    const int32_t lidx = gs.get_layer_idx();
    const LayerElevation elev = resolveLayerElevation(stack, lidx);
    if (!elev.valid) {
      continue;
    }
    GTLRectInt r;
    if (prepareDbuRect(gs.get_shape(), xy_scale, 0.0, true, false, r)) {
      ground_layer_polys[lidx].insert(r);
    }
  }

  for (TopoEdge& sp_edge : topo_pool.get_special_edge_pool()) {
    if (sp_edge.get_is_contact()) {
      continue;
    }
    const int32_t lidx = sp_edge.get_layer_idx();
    const LayerElevation elev = resolveLayerElevation(stack, lidx);
    if (!elev.valid) {
      continue;
    }
    GTLRectInt r;
    const bool is_horiz = !sp_edge.get_is_via() && sp_edge.get_line_segment().get_is_horizontal();
    if (prepareDbuRect(
            sp_edge.get_shape(), xy_scale, elev.capacitive_etch, is_horiz, !elev.is_via, r)) {
      ground_layer_polys[lidx].insert(r);
    }
  }

  std::vector<GTLRectInt> gnd_rects;
  for (auto& [lidx, gnd_poly] : ground_layer_polys) {
    const LayerElevation elev = resolveLayerElevation(stack, lidx);
    if (!elev.valid) {
      continue;
    }
    if (auto it_sig = all_signal_layer_polys.find(lidx); it_sig != all_signal_layer_polys.end()) {
      gnd_poly -= it_sig->second;
    }
    gnd_rects.clear();
    gnd_poly.get_rectangles(gnd_rects);
    for (const GTLRectInt& gr : gnd_rects) {
      sfs::Box3D box;
      if (makeSiliconBoxFromDbuRect(gr, xy_scale, elev.z0, elev.z1, /*tag=*/0, box)) {
        result.scene.ground_shields.push_back(box);
      }
    }
  }

  return result;
}

}  // namespace ircx::field_solver
