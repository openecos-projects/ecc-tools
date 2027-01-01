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
#include "RepairTransaction.hpp"

#include <algorithm>
#include <cctype>
#include <limits>
#include <map>
#include <utility>

#include "IdbInstance.h"
#include "IdbLayout.h"
#include "IdbObs.h"
#include "IdbPins.h"
#include "IdbSite.h"

namespace imj {
namespace {

void connectDiodePGPins(idb::IdbDesign* design, idb::IdbInstance* inst, idb::IdbTerm* sig_term,
                        const PGSpecialNets& pg_nets)
{
  if (!design || !inst || !inst->get_pin_list() || !design->get_special_net_list()) {
    return;
  }
  for (idb::IdbPin* pin : inst->get_pin_list()->get_pin_list()) {
    if (!pin || !pin->get_term() || pin->get_term() == sig_term) {
      continue;
    }
    if (idb::IdbSpecialNet* sn = resolvePGSpecialNet(design, pin->get_term(), pg_nets)) {
      design->connectPinToSpecialNet(pin, sn);
    }
  }
}

idb::IdbRegularWire* findExistingRoutedWire(idb::IdbNet* net)
{
  if (!net || !net->get_wire_list()) {
    return nullptr;
  }
  for (idb::IdbRegularWire* wire : net->get_wire_list()->get_wire_list()) {
    if (wire && wire->get_wire_statement() == idb::IdbWiringStatement::kRouted) {
      return wire;
    }
  }
  return nullptr;
}

bool hasDelimitedToken(const std::string& upper, const std::string& token)
{
  size_t pos = 0;
  while ((pos = upper.find(token, pos)) != std::string::npos) {
    const bool left_ok = (pos == 0) || !std::isalpha(static_cast<unsigned char>(upper[pos - 1]));
    const size_t end = pos + token.size();
    const bool right_ok = (end == upper.size()) || !std::isalpha(static_cast<unsigned char>(upper[end]));
    if (left_ok && right_ok) {
      return true;
    }
    pos += 1;
  }
  return false;
}

bool isExcludedRefillName(const std::string& name)
{
  std::string upper = name;
  for (char& ch : upper) {
    ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
  }
  if (upper.find("WELLTAP") != std::string::npos || upper.find("TAPCELL") != std::string::npos
      || upper.find("SUBTAP") != std::string::npos || upper.find("DECAP") != std::string::npos
      || upper.find("DCAP") != std::string::npos || upper.find("FILLCAP") != std::string::npos
      || upper.find("FCAP") != std::string::npos || upper.find("ECAP") != std::string::npos) {
    return true;
  }
  if (upper.rfind("TAP", 0) == 0 && (upper.size() == 3 || !std::isalpha(static_cast<unsigned char>(upper[3])) || upper[3] == 'X')) {
    return true;
  }
  return hasDelimitedToken(upper, "TAP") || hasDelimitedToken(upper, "CAP");
}

bool isMetalCleanSpacerMaster(idb::IdbCellMaster* master, int32_t lowest_routing_order)
{
  if (master == nullptr || !master->is_core() || master->is_endcap() || master->get_width() == 0 || master->get_height() == 0) {
    return false;
  }
  const idb::CellMasterType mtype = master->get_type();
  if (mtype != idb::CellMasterType::kCoreSpacer && mtype != idb::CellMasterType::kCore) {
    return false;
  }
  if (isExcludedRefillName(master->get_name())) {
    return false;
  }
  const auto& terms = master->get_term_list();
  if (terms.empty()) {
    if (mtype != idb::CellMasterType::kCoreSpacer) {
      return false;
    }
  } else {
    for (idb::IdbTerm* term : terms) {
      if (term != nullptr && term->get_type() != idb::IdbConnectType::kPower && term->get_type() != idb::IdbConnectType::kGround) {
        return false;
      }
    }
  }
  for (idb::IdbObs* obs : master->get_obs_list()) {
    if (obs == nullptr) {
      continue;
    }
    for (idb::IdbObsLayer* ol : obs->get_obs_layer_list()) {
      if (ol != nullptr && ol->get_shape() != nullptr && ol->get_shape()->get_layer() != nullptr
          && (ol->get_shape()->get_layer()->is_routing() || ol->get_shape()->get_layer()->is_cut())
          && !ol->get_shape()->get_rect_list().empty()) {
        return false;
      }
    }
  }
  const int32_t mw = static_cast<int32_t>(master->get_width());
  const int32_t mh = static_cast<int32_t>(master->get_height());
  const int32_t rail_band = std::max<int32_t>(1, mh / 4);
  for (idb::IdbTerm* term : terms) {
    if (term == nullptr) {
      continue;
    }
    for (idb::IdbPort* port : term->get_port_list()) {
      if (port == nullptr) {
        continue;
      }
      if (!port->get_via_list().empty()) {
        return false;
      }
      for (idb::IdbLayerShape* sh : port->get_layer_shape()) {
        if (sh == nullptr || sh->get_layer() == nullptr || sh->get_rect_list().empty()) {
          continue;
        }
        if (sh->get_layer()->is_cut()) {
          return false;
        }
        if (sh->get_layer()->is_routing()) {
          if (lowest_routing_order != std::numeric_limits<int32_t>::max()
              && static_cast<int32_t>(sh->get_layer()->get_order()) != lowest_routing_order) {
            return false;
          }
          for (idb::IdbRect* r : sh->get_rect_list()) {
            if (r == nullptr) {
              continue;
            }
            const bool full_w = r->get_low_x() <= 0 && r->get_high_x() >= mw;
            const bool bot = r->get_low_y() <= 0 && r->get_high_y() <= rail_band;
            const bool top = r->get_high_y() >= mh && r->get_low_y() >= mh - rail_band;
            if (!(full_w && (bot || top))) {
              return false;
            }
          }
        }
      }
    }
  }
  return true;
}

// Compute optimal spacer sequence (widest-first tie-break, exact DP for gaps <= 256 sites)
// to re-fill a contiguous leftover gap after wide-filler eviction.
std::vector<std::pair<idb::IdbCellMaster*, int32_t>> planGapRefill(
    int32_t gap_sites, const std::vector<std::pair<idb::IdbCellMaster*, int32_t>>& compat_spacers)
{
  std::vector<std::pair<idb::IdbCellMaster*, int32_t>> plan;
  if (gap_sites <= 0 || compat_spacers.empty()) {
    return plan;
  }
  if (gap_sites <= 256) {
    constexpr int32_t kInf = 1000000000;
    std::vector<int32_t> dp(static_cast<size_t>(gap_sites + 1), kInf);
    std::vector<int32_t> choice(static_cast<size_t>(gap_sites + 1), -1);
    dp[0] = 0;
    for (int32_t w = 1; w <= gap_sites; ++w) {
      for (size_t i = 0; i < compat_spacers.size(); ++i) {
        const int32_t sw = compat_spacers[i].second;
        if (sw > 0 && sw <= w && dp[static_cast<size_t>(w - sw)] + 1 < dp[static_cast<size_t>(w)]) {
          dp[static_cast<size_t>(w)] = dp[static_cast<size_t>(w - sw)] + 1;
          choice[static_cast<size_t>(w)] = static_cast<int32_t>(i);
        }
      }
    }
    if (dp[static_cast<size_t>(gap_sites)] < kInf) {
      int32_t rem = gap_sites;
      while (rem > 0) {
        const int32_t idx = choice[static_cast<size_t>(rem)];
        if (idx < 0) {
          break;
        }
        plan.push_back(compat_spacers[static_cast<size_t>(idx)]);
        rem -= compat_spacers[static_cast<size_t>(idx)].second;
      }
      return plan;
    }
  }
  // Greedy widest-first fallback (for huge gaps or non-exact combinations).
  int32_t rem = gap_sites;
  while (rem > 0) {
    bool placed = false;
    for (const auto& [master, sw] : compat_spacers) {
      if (sw > 0 && sw <= rem) {
        plan.emplace_back(master, sw);
        rem -= sw;
        placed = true;
        break;
      }
    }
    if (!placed) {
      break;
    }
  }
  return plan;
}

}  // namespace

std::vector<idb::IdbCellMaster*> discoverMetalCleanRefillSpacers(idb::IdbLayout* layout)
{
  std::vector<idb::IdbCellMaster*> spacers;
  if (layout == nullptr || layout->get_cell_master_list() == nullptr) {
    return spacers;
  }
  int32_t lowest_routing_order = std::numeric_limits<int32_t>::max();
  if (layout->get_layers() != nullptr) {
    for (idb::IdbLayer* layer : layout->get_layers()->get_routing_layers()) {
      if (layer != nullptr) {
        lowest_routing_order = std::min(lowest_routing_order, static_cast<int32_t>(layer->get_order()));
      }
    }
  }
  for (idb::IdbCellMaster* master : layout->get_cell_master_list()->get_cell_master()) {
    if (isMetalCleanSpacerMaster(master, lowest_routing_order)) {
      spacers.push_back(master);
    }
  }
  std::sort(spacers.begin(), spacers.end(), [](idb::IdbCellMaster* a, idb::IdbCellMaster* b) {
    if (a->get_width() != b->get_width()) {
      return a->get_width() > b->get_width();
    }
    return a->get_name() < b->get_name();
  });
  return spacers;
}

idb::IdbSpecialNet* resolvePGSpecialNet(idb::IdbDesign* design, idb::IdbTerm* term, const PGSpecialNets& pg_nets)
{
  if (!design || !term || !design->get_special_net_list()) {
    return nullptr;
  }
  auto* snets = design->get_special_net_list();
  idb::IdbSpecialNet* sn = snets->find_net(term->get_name());
  if (sn != nullptr &&
      ((term->is_power() && sn->get_connect_type() == idb::IdbConnectType::kGround) ||
       (term->is_ground() && sn->get_connect_type() == idb::IdbConnectType::kPower))) {
    sn = nullptr;
  }
  if (!sn && term->is_power()) {
    sn = pg_nets.default_pwr;
  } else if (!sn && term->is_ground()) {
    sn = pg_nets.default_gnd;
  }
  return sn;
}

PGSpecialNets findDefaultPGSpecialNets(idb::IdbDesign* design)
{
  PGSpecialNets pg;
  if (!design || !design->get_special_net_list()) {
    return pg;
  }
  for (idb::IdbSpecialNet* sn : design->get_special_net_list()->get_net_list()) {
    if (!sn) {
      continue;
    }
    if (!pg.default_pwr && sn->get_connect_type() == idb::IdbConnectType::kPower) {
      pg.default_pwr = sn;
    }
    if (!pg.default_gnd && sn->get_connect_type() == idb::IdbConnectType::kGround) {
      pg.default_gnd = sn;
    }
  }
  return pg;
}

bool RepairTransaction::commit(idb::IdbDesign* design, idb::IdbNet* net, const DiodeCandidateMaster& dm,
                               const SiteCandidate& cand, const CandidateDiodeGeometry& geom, const RoutePlan& plan,
                               const PGSpecialNets& pg_nets, RowSiteGrid& row_grid, LocalStubRouter& router,
                               const std::vector<idb::IdbCellMaster*>* refill_spacers)
{
  if (!design || !net || !net->get_wire_list() || !dm.master || !dm.signal_term || !plan.found) {
    return false;
  }

  // Pre-validate via templates before mutating IDB state.
  for (const StubMove& mv : plan.moves) {
    if (mv.is_via) {
      const ViaOption* vo = router.viaBetween(mv.layer_idx, mv.next_layer_idx);
      if (!vo || !vo->tmpl) {
        return false;
      }
    } else if (mv.layer_idx < 0 || mv.layer_idx >= static_cast<int>(router.layers().size())) {
      return false;
    }
  }

  _design = design;
  _net = net;
  _site = cand;
  _pg_nets = pg_nets;
  _row_grid = &row_grid;
  _router = &router;
  _created_wire = false;
  _added_segments.clear();
  _added_shape_ids.clear();
  _evicted_fillers.clear();
  _refill_fillers.clear();
  _wire_segments_added = 0;
  _vias_added = 0;

  // Step 1: Atomically evict any overlapping removable core fillers before placing the diode.
  const std::vector<idb::IdbInstance*> overlap_fillers = row_grid.collectOverlappingFillers(cand);
  std::map<size_t, std::vector<std::pair<int32_t, int32_t>>> evicted_row_ranges;
  for (idb::IdbInstance* filler : overlap_fillers) {
    if (filler == nullptr || filler->get_cell_master() == nullptr || filler->get_coordinate() == nullptr) {
      continue;
    }
    EvictedFillerRecord rec;
    rec.name = filler->get_name();
    rec.master_name = filler->get_cell_master()->get_name();
    rec.type = filler->get_type();
    rec.status = filler->get_status();
    rec.orient = normalizeOrient(filler->get_orient());
    rec.x = filler->get_coordinate()->get_x();
    rec.y = filler->get_coordinate()->get_y();
    if (idb::IdbRect* bb = filler->get_bounding_box()) {
      rec.bbox = *bb;
    } else {
      rec.bbox = idb::IdbRect(rec.x, rec.y, rec.x + static_cast<int32_t>(filler->get_cell_master()->get_width()),
                              rec.y + static_cast<int32_t>(filler->get_cell_master()->get_height()));
    }
    rec.spans = row_grid.getFillerSpans(filler);
    for (const FillerSiteSpan& sp : rec.spans) {
      evicted_row_ranges[sp.row_idx].emplace_back(sp.begin_site, sp.end_site);
    }
    rec.saved_geom = router.removeEvictableInstanceShapes(filler);
    row_grid.unregisterEvictableFiller(filler);
    if (!design->removeInstanceSafe(rec.name)) {
      row_grid.registerEvictableFiller(filler, rec.bbox);
      router.restoreEvictableInstanceShapes(filler, rec.saved_geom);
      rollback();
      return false;
    }
    _evicted_fillers.push_back(std::move(rec));
  }

  _target_wire = findExistingRoutedWire(net);
  if (!_target_wire) {
    _target_wire = net->get_wire_list()->add_wire();
    if (!_target_wire) {
      rollback();
      return false;
    }
    _target_wire->set_wire_state(idb::IdbWiringStatement::kRouted);
    _created_wire = true;
  }

  _inst_name = design->makeUniqueInstanceName("ant_diode");
  idb::IdbInstance* inst = design->createInstance(
      _inst_name, dm.master->get_name(), idb::IdbInstanceType::kDist, idb::IdbPlacementStatus::kPlaced,
      normalizeOrient(cand.orient), cand.inst_x, cand.inst_y, idb::IdbCreatePolicy::kErrorIfExists);
  if (!inst) {
    rollback();
    return false;
  }

  idb::IdbPin* sig_pin = inst->get_pin(dm.signal_term->get_name());
  if (!sig_pin || !design->connectPinToNet(sig_pin, net)) {
    rollback();
    return false;
  }
  connectDiodePGPins(design, inst, dm.signal_term, pg_nets);

  std::vector<LayerShapeBox> metal_shapes = geom.all_signal_metal_shapes;
  std::vector<std::pair<ecc::geometry::LayerId, idb::IdbRect>> cut_shapes;
  for (const CutShapeBox& cs : geom.all_signal_cut_shapes) {
    const ecc::geometry::LayerId cut_lid = router.geomCutLayerIdForOrder(cs.cut_order);
    if (cut_lid != 0) {
      cut_shapes.emplace_back(cut_lid, cs.rect);
    }
  }

  bool first_seg = (_target_wire->get_num() == 0);
  for (const StubMove& mv : plan.moves) {
    idb::IdbRegularWireSegment* seg = _target_wire->add_segment();
    if (!seg) {
      rollback();
      return false;
    }
    // LocalStubRouter checked these new diode stubs at the technology width.
    // Preserve all existing clock rules, including on rollback.
    if (!net->get_non_default_rule_name().empty()) {
      seg->set_taper();
    }
    _added_segments.push_back(seg);
    if (!first_seg) {
      seg->set_layer_as_new();
    }
    first_seg = false;

    if (mv.is_via) {
      const ViaOption* vo = router.viaBetween(mv.layer_idx, mv.next_layer_idx);
      seg->set_layer(vo->bottom_layer);
      seg->set_layer_name(vo->bottom_layer->get_name());
      seg->set_is_via(true);
      seg->add_point(mv.x1, mv.y1);
      idb::IdbVia* v = seg->copy_via(vo->tmpl);
      if (!v) {
        rollback();
        return false;
      }
      v->set_coordinate(mv.x1, mv.y1);
      for (const idb::IdbRect& br : vo->bottom_rects) {
        metal_shapes.push_back({mv.layer_idx, shiftedRect(br, mv.x1, mv.y1)});
      }
      for (const idb::IdbRect& tr : vo->top_rects) {
        metal_shapes.push_back({mv.next_layer_idx, shiftedRect(tr, mv.x1, mv.y1)});
      }
      for (const idb::IdbRect& cr : vo->cut_rects) {
        if (vo->cut_geom_layer_id != 0) {
          cut_shapes.emplace_back(vo->cut_geom_layer_id, shiftedRect(cr, mv.x1, mv.y1));
        }
      }
      ++_vias_added;
    } else {
      const auto& linfo = router.layers()[mv.layer_idx];
      seg->set_layer(linfo.layer);
      seg->set_layer_name(linfo.layer->get_name());
      if (linfo.has_custom_wire_ext) {
        seg->add_flush_point(mv.x1, mv.y1, linfo.end_ext);
        seg->add_flush_point(mv.x2, mv.y2, linfo.end_ext);
      } else {
        seg->add_point(mv.x1, mv.y1);
        seg->add_point(mv.x2, mv.y2);
      }
      metal_shapes.push_back({mv.layer_idx, seg->get_wire_rect()});
      ++_wire_segments_added;
    }
  }

  auto appendShapeIds = [&](const std::vector<ecc::geometry::ShapeId>& sids) {
    _added_shape_ids.insert(_added_shape_ids.end(), sids.begin(), sids.end());
  };

  appendShapeIds(router.addCommittedNetShapes(net, metal_shapes, cut_shapes));

  std::map<idb::IdbSpecialNet*, std::pair<std::vector<LayerShapeBox>, std::vector<CutShapeBox>>> pg_by_snet;
  std::vector<LayerShapeBox> obs_metals = geom.obs_metal_shapes;
  std::vector<CutShapeBox> obs_cuts = geom.obs_cut_shapes;
  for (const PGShapeBox& pg : geom.pg_metal_shapes) {
    if (pg.snet != nullptr) {
      pg_by_snet[pg.snet].first.push_back({pg.layer_idx, pg.rect, 0});
    } else {
      obs_metals.push_back({pg.layer_idx, pg.rect, 0});
    }
  }
  for (const PGCutShapeBox& pgc : geom.pg_cut_shapes) {
    if (pgc.snet != nullptr) {
      pg_by_snet[pgc.snet].second.push_back({pgc.cut_order, pgc.rect});
    } else {
      obs_cuts.push_back({pgc.cut_order, pgc.rect});
    }
  }
  for (const auto& [snet, shapes] : pg_by_snet) {
    appendShapeIds(router.addCommittedSpecialNetShapes(snet, shapes.first, shapes.second));
  }
  appendShapeIds(router.addCommittedObstacles(obs_metals));
  appendShapeIds(router.addCommittedCutObstacles(obs_cuts));

  row_grid.markOccupied(cand.row_idx, cand.site_idx, cand.sites_needed);
  _committed = true;

  // Step 2: Re-fill any uncovered leftover sub-intervals left behind by evicted wide fillers
  // using metal-clean core spacer masters so surrounding NWELL/implant continuity stays intact.
  if (!evicted_row_ranges.empty() && refill_spacers != nullptr && !refill_spacers->empty()) {
    for (const auto& [ridx, ranges] : evicted_row_ranges) {
      const RowSiteGrid::RowOccupancy* ro = row_grid.rowAt(ridx);
      if (ro == nullptr || ro->step_x <= 0) {
        continue;
      }
      int32_t min_s = std::numeric_limits<int32_t>::max();
      int32_t max_s = std::numeric_limits<int32_t>::min();
      for (const auto& [b, e] : ranges) {
        min_s = std::min(min_s, b);
        max_s = std::max(max_s, e);
      }
      min_s = std::max<int32_t>(0, min_s);
      max_s = std::min<int32_t>(ro->num_sites - 1, max_s);
      if (min_s > max_s) {
        continue;
      }

      std::vector<std::pair<idb::IdbCellMaster*, int32_t>> compat;
      for (idb::IdbCellMaster* sm : *refill_spacers) {
        if (sm == nullptr || static_cast<int32_t>(sm->get_height()) != ro->height) {
          continue;
        }
        if (sm->get_site() != nullptr && sm->get_site()->get_name() != ro->site_name) {
          continue;
        }
        const int32_t sw = static_cast<int32_t>(sm->get_width());
        if (sw <= 0 || sw % ro->step_x != 0 || !macroSupportsRowOrient(sm, ro->orient)) {
          continue;
        }
        compat.emplace_back(sm, sw / ro->step_x);
      }
      if (compat.empty()) {
        continue;
      }

      const idb::IdbRect diode_bbox(cand.inst_x, cand.inst_y, cand.inst_x + static_cast<int32_t>(dm.master->get_width()),
                                    cand.inst_y + static_cast<int32_t>(dm.master->get_height()));
      auto siteCanRefill = [&](int32_t s) -> bool {
        if (!row_grid.isSiteFreeForRefill(ridx, s)) {
          return false;
        }
        if (ridx != cand.row_idx) {
          const int32_t sx0 = ro->x0 + s * ro->step_x;
          const int32_t sx1 = sx0 + (ro->site_width > 0 ? ro->site_width : ro->step_x);
          const int32_t sy0 = ro->y0;
          const int32_t sy1 = ro->y0 + ro->height;
          if (sx0 < diode_bbox.get_high_x() && sx1 > diode_bbox.get_low_x() && sy0 < diode_bbox.get_high_y()
              && sy1 > diode_bbox.get_low_y()) {
            return false;
          }
        }
        return true;
      };

      int32_t cur = min_s;
      while (cur <= max_s) {
        while (cur <= max_s && !siteCanRefill(cur)) {
          ++cur;
        }
        if (cur > max_s) {
          break;
        }
        const int32_t gap_start = cur;
        while (cur <= max_s && siteCanRefill(cur)) {
          ++cur;
        }
        const int32_t gap_len = cur - gap_start;
        const auto plan_fill = planGapRefill(gap_len, compat);
        int32_t place_s = gap_start;
        for (const auto& [spacer_master, spacer_sites] : plan_fill) {
          const int32_t fx = ro->x0 + place_s * ro->step_x;
          const int32_t fy = ro->y0;
          const std::string fname = design->makeUniqueInstanceName(spacer_master->get_name() + "_ar_refill");
          idb::IdbInstance* finst =
              design->createInstance(fname, spacer_master->get_name(), idb::IdbInstanceType::kDist,
                                     idb::IdbPlacementStatus::kPlaced, normalizeOrient(ro->orient), fx, fy,
                                     idb::IdbCreatePolicy::kErrorIfExists);
          if (finst == nullptr) {
            rollback();
            return false;
          }
          connectDiodePGPins(design, finst, nullptr, pg_nets);
          idb::IdbRect fbbox(fx, fy, fx + static_cast<int32_t>(spacer_master->get_width()),
                             fy + static_cast<int32_t>(spacer_master->get_height()));
          row_grid.registerEvictableFiller(finst, fbbox);
          _refill_fillers.push_back({fname, finst});
          place_s += spacer_sites;
        }
      }
    }
  }
  return true;
}

void RepairTransaction::rollback()
{
  if (_router != nullptr && !_added_shape_ids.empty()) {
    _router->removeCommittedShapes(_added_shape_ids);
  }
  _added_shape_ids.clear();

  if (_committed && _row_grid != nullptr) {
    _row_grid->unmarkOccupied(_site.row_idx, _site.site_idx, _site.sites_needed);
  }
  _committed = false;

  if (_target_wire != nullptr) {
    for (idb::IdbRegularWireSegment* seg : _added_segments) {
      if (seg != nullptr) {
        _target_wire->delete_seg(seg);
      }
    }
  }
  _added_segments.clear();

  if (_created_wire && _net != nullptr && _net->get_wire_list() != nullptr && _target_wire != nullptr) {
    auto& wlist = _net->get_wire_list()->get_wire_list();
    auto it = std::find(wlist.begin(), wlist.end(), _target_wire);
    if (it != wlist.end()) {
      wlist.erase(it);
      delete _target_wire;
    }
  }
  _target_wire = nullptr;
  _created_wire = false;

  if (_design != nullptr && !_inst_name.empty()) {
    _design->removeInstanceSafe(_inst_name);
  }
  _inst_name.clear();

  // Remove any refill spacers added during this transaction.
  for (const RefillFillerRecord& rf : _refill_fillers) {
    if (_row_grid != nullptr && rf.inst != nullptr) {
      _row_grid->unregisterEvictableFiller(rf.inst);
    }
    if (_design != nullptr && !rf.name.empty()) {
      _design->removeInstanceSafe(rf.name);
    }
  }
  _refill_fillers.clear();

  // Restore every evicted original filler instance, its RowSiteGrid spans, and its router geometry.
  for (const EvictedFillerRecord& rec : _evicted_fillers) {
    if (_design == nullptr) {
      continue;
    }
    idb::IdbInstance* restored =
        _design->createInstance(rec.name, rec.master_name, rec.type, rec.status, rec.orient, rec.x, rec.y,
                                idb::IdbCreatePolicy::kErrorIfExists);
    if (restored != nullptr) {
      connectDiodePGPins(_design, restored, nullptr, _pg_nets);
      if (_row_grid != nullptr) {
        _row_grid->registerEvictableFiller(restored, rec.bbox);
      }
      if (_router != nullptr) {
        _router->restoreEvictableInstanceShapes(restored, rec.saved_geom);
      }
    }
  }
  _evicted_fillers.clear();

  _wire_segments_added = 0;
  _vias_added = 0;
}

}  // namespace imj
