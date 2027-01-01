#include "ReplayCapture.h"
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
#include "FillerInserter.hpp"

#include <algorithm>
#include <boost/polygon/polygon.hpp>
#include <cctype>
#include <limits>
#include <map>
#include <memory>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "GeometryBuilder.h"
#include "GeometryLayerMetadata.h"
#include "GeometryStore.h"
#include "IdbBlockages.h"
#include "IdbHalo.h"
#include "IdbLayer.h"
#include "IdbMacroProperty.h"
#include "IdbObs.h"
#include "IdbOrientTransform.h"
#include "IdbPins.h"
#include "IdbRegion.h"
#include "IdbSite.h"
#include "IdbSpecialNet.h"
#include "IdbTerm.h"
#include "IdbVias.h"
#include "Utility.hpp"
#include "idm.h"

namespace imj {

namespace {

constexpr ecc::geometry::OwnerId kDerivedOwnerPayloadMask = 0x00ffffffffffffffULL;

idb::IdbOrient normalizeOrient(idb::IdbOrient orient)
{
  return orient == idb::IdbOrient::kNone ? idb::IdbOrient::kN_R0 : orient;
}

bool macroSupportsOrient(idb::IdbCellMaster* master, idb::IdbOrient orient)
{
  if (master == nullptr) {
    return false;
  }
  const bool sym_x = master->is_symmetry_x();
  const bool sym_y = master->is_symmetry_y();
  const bool sym_r90 = master->is_symmetry_R90();
  switch (normalizeOrient(orient)) {
    case idb::IdbOrient::kN_R0:
      return true;
    case idb::IdbOrient::kFS_MX:
      return sym_x;
    case idb::IdbOrient::kFN_MY:
      return sym_y;
    case idb::IdbOrient::kS_R180:
      return sym_x && sym_y;
    case idb::IdbOrient::kW_R90:
      return sym_r90;
    case idb::IdbOrient::kE_R270:
      return sym_r90 && sym_x && sym_y;
    case idb::IdbOrient::kFW_MX90:
      return sym_r90 && sym_x;
    case idb::IdbOrient::kFE_MY90:
      return sym_r90 && sym_y;
    default:
      return false;
  }
}

std::string toUpperAscii(const std::string& input)
{
  std::string out = input;
  for (char& ch : out) {
    ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
  }
  return out;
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

bool isTapCellName(const std::string& name)
{
  const std::string upper = toUpperAscii(name);
  if (upper.find("WELLTAP") != std::string::npos || upper.find("TAPCELL") != std::string::npos
      || upper.find("SUBTAP") != std::string::npos) {
    return true;
  }
  if (upper.rfind("TAP", 0) == 0 && (upper.size() == 3 || !std::isalpha(static_cast<unsigned char>(upper[3])) || upper[3] == 'X')) {
    return true;
  }
  return hasDelimitedToken(upper, "TAP");
}

bool isDecapCellName(const std::string& name)
{
  const std::string upper = toUpperAscii(name);
  return upper.find("DECAP") != std::string::npos || upper.find("DCAP") != std::string::npos
         || upper.find("FILLCAP") != std::string::npos || upper.find("FCAP") != std::string::npos
         || upper.find("ECAP") != std::string::npos || hasDelimitedToken(upper, "CAP");
}

idb::IdbRect transformMasterRect(const idb::IdbRect& master_rect, int32_t inst_x, int32_t inst_y,
                                 idb::IdbOrient orient, uint32_t master_w, uint32_t master_h)
{
  idb::IdbRect rect(master_rect);
  rect.moveByStep(inst_x, inst_y);
  idb::IdbCoordinate<int32_t> origin(inst_x, inst_y);
  idb::IdbOrientTransform tf(normalizeOrient(orient), &origin, static_cast<int32_t>(master_w),
                             static_cast<int32_t>(master_h));
  tf.transformRect(&rect);
  return rect;
}

idb::IdbRect transformMasterPortViaRect(const idb::IdbRect& master_rect, int32_t via_cx, int32_t via_cy,
                                        int32_t inst_x, int32_t inst_y, idb::IdbOrient orient,
                                        uint32_t master_w, uint32_t master_h)
{
  // Match IdbPins::transformVia: port vias transform their center coordinate and keep
  // their via enclosure rectangles unrotated in design space.
  idb::IdbCoordinate<int32_t> center(inst_x + via_cx, inst_y + via_cy);
  idb::IdbCoordinate<int32_t> origin(inst_x, inst_y);
  idb::IdbOrientTransform tf(normalizeOrient(orient), &origin, static_cast<int32_t>(master_w),
                             static_cast<int32_t>(master_h));
  tf.transformCoordinate(&center);
  idb::IdbRect rect(master_rect);
  rect.moveByStep(center.get_x() - via_cx, center.get_y() - via_cy);
  return rect;
}

std::vector<idb::IdbRect> mergeMaximalRects(const std::vector<idb::IdbRect>& rects)
{
  std::vector<idb::IdbRect> merged;
  if (rects.empty()) {
    return merged;
  }
  if (rects.size() == 1) {
    if (rects[0].get_low_x() < rects[0].get_high_x() && rects[0].get_low_y() < rects[0].get_high_y()) {
      merged.push_back(rects[0]);
    }
    return merged;
  }

  namespace gtl = boost::polygon;
  using GtlRect = gtl::rectangle_data<int32_t>;
  gtl::polygon_90_set_data<int32_t> polyset;
  for (const idb::IdbRect& r : rects) {
    const int32_t lx = std::min(r.get_low_x(), r.get_high_x());
    const int32_t ly = std::min(r.get_low_y(), r.get_high_y());
    const int32_t hx = std::max(r.get_low_x(), r.get_high_x());
    const int32_t hy = std::max(r.get_low_y(), r.get_high_y());
    if (lx < hx && ly < hy) {
      polyset.insert(GtlRect(lx, ly, hx, hy));
    }
  }
  std::vector<GtlRect> max_rects;
  gtl::get_max_rectangles(max_rects, polyset);
  merged.reserve(max_rects.size());
  for (const GtlRect& gr : max_rects) {
    merged.emplace_back(gtl::xl(gr), gtl::yl(gr), gtl::xh(gr), gtl::yh(gr));
  }
  return merged;
}

ecc::geometry::GeometryStoreOptions makeFillerStoreOptions()
{
  // Keep long FOLLOWPIN rails (up to ~16 mm) in the spatial grid instead of falling into
  // the linear _large_by_layer bucket on every candidate site.
  ecc::geometry::GeometryStoreOptions options;
  options.spatial_index.tile_size = 8192;
  options.spatial_index.max_tiles_per_shape = 2048;
  return options;
}

ecc::geometry::OwnerId makeDerivedOwnerId(ecc::geometry::OwnerType parent_type, ecc::geometry::OwnerId parent_id)
{
  return (static_cast<ecc::geometry::OwnerId>(static_cast<uint8_t>(parent_type)) << 56U)
         | (parent_id & kDerivedOwnerPayloadMask);
}

bool isPinOwnerType(ecc::geometry::OwnerType type)
{
  return type == ecc::geometry::OwnerType::kPinPortShape || type == ecc::geometry::OwnerType::kInstancePinPortShape
         || type == ecc::geometry::OwnerType::kIoPinPortShape;
}

bool isPhysicalObstacleOwner(ecc::geometry::OwnerType type)
{
  switch (type) {
    case ecc::geometry::OwnerType::kNetWireSegment:
    case ecc::geometry::OwnerType::kSpecialWireSegment:
    case ecc::geometry::OwnerType::kVia:
    case ecc::geometry::OwnerType::kPinPortShape:
    case ecc::geometry::OwnerType::kInstancePinPortShape:
    case ecc::geometry::OwnerType::kIoPinPortShape:
    case ecc::geometry::OwnerType::kObs:
    case ecc::geometry::OwnerType::kBlockage:
    case ecc::geometry::OwnerType::kFill:
      return true;
    default:
      return false;
  }
}

idb::IdbRect idbRectFromRect32(ecc::geometry::Rect32 r)
{
  r = ecc::geometry::normalize(r);
  return idb::IdbRect(r.lx, r.ly, r.hx, r.hy);
}

ecc::geometry::Rect32 rect32FromIdb(const idb::IdbRect& r)
{
  return ecc::geometry::normalize(ecc::geometry::Rect32{r.get_low_x(), r.get_low_y(), r.get_high_x(), r.get_high_y()});
}

bool rectClearOfObstacle(const idb::IdbRect& a, const idb::IdbRect& b, int32_t spacing)
{
  const int64_t sp = std::max<int32_t>(0, spacing);
  const bool x_too_close = static_cast<int64_t>(a.get_low_x()) < static_cast<int64_t>(b.get_high_x()) + sp
                           && static_cast<int64_t>(a.get_high_x()) + sp > static_cast<int64_t>(b.get_low_x());
  const bool y_too_close = static_cast<int64_t>(a.get_low_y()) < static_cast<int64_t>(b.get_high_y()) + sp
                           && static_cast<int64_t>(a.get_high_y()) + sp > static_cast<int64_t>(b.get_low_y());
  return !(x_too_close && y_too_close);
}

int64_t rectEuclidDistSq(const idb::IdbRect& a, const idb::IdbRect& b)
{
  int64_t dx = 0;
  if (a.get_high_x() < b.get_low_x()) {
    dx = static_cast<int64_t>(b.get_low_x()) - a.get_high_x();
  } else if (b.get_high_x() < a.get_low_x()) {
    dx = static_cast<int64_t>(a.get_low_x()) - b.get_high_x();
  }
  int64_t dy = 0;
  if (a.get_high_y() < b.get_low_y()) {
    dy = static_cast<int64_t>(b.get_low_y()) - a.get_high_y();
  } else if (b.get_high_y() < a.get_low_y()) {
    dy = static_cast<int64_t>(a.get_low_y()) - b.get_high_y();
  }
  return dx * dx + dy * dy;
}

// Pure boundary followpin rail strip: spans the full master width along the top or bottom rail edge
// without protruding into the cell interior.
bool isPureBoundaryRailRect(const idb::IdbRect& r, int32_t master_w, int32_t master_h)
{
  if (master_w <= 0 || master_h <= 0) {
    return false;
  }
  const int32_t rail_band = std::max<int32_t>(1, master_h / 4);
  const bool full_width = r.get_low_x() <= 0 && r.get_high_x() >= master_w;
  const bool bottom_rail = r.get_low_y() <= 0 && r.get_high_y() <= rail_band;
  const bool top_rail = r.get_high_y() >= master_h && r.get_low_y() >= master_h - rail_band;
  return full_width && (bottom_rail || top_rail);
}

bool masterHasInteriorMetalOrCut(idb::IdbCellMaster* master)
{
  if (master == nullptr) {
    return false;
  }
  const int32_t master_w = static_cast<int32_t>(master->get_width());
  const int32_t master_h = static_cast<int32_t>(master->get_height());

  for (idb::IdbObs* obs : master->get_obs_list()) {
    if (obs == nullptr) {
      continue;
    }
    for (idb::IdbObsLayer* obs_layer : obs->get_obs_layer_list()) {
      if (obs_layer == nullptr || obs_layer->get_shape() == nullptr) {
        continue;
      }
      idb::IdbLayerShape* shape = obs_layer->get_shape();
      idb::IdbLayer* layer = shape->get_layer();
      if (layer != nullptr && (layer->is_routing() || layer->is_cut()) && !shape->get_rect_list().empty()) {
        return true;
      }
    }
  }

  // Standard-cell fillers may carry pure full-width top/bottom PG followpin rails on a single
  // routing layer (which need not be the lowest routing layer in the tech LEF, e.g. M1 above a
  // local interconnect layer, or a standalone filler LEF loaded atop a separate tech LEF).
  // Reject non-PG metal, cut/via geometry, interior/non-rail shapes, or multi-layer PG stacks.
  int32_t single_rail_layer_order = -1;
  for (idb::IdbTerm* term : master->get_term_list()) {
    if (term == nullptr) {
      continue;
    }
    const bool is_pg_term = term->is_power() || term->is_ground()
                            || term->get_type() == idb::IdbConnectType::kPower
                            || term->get_type() == idb::IdbConnectType::kGround;
    for (idb::IdbPort* port : term->get_port_list()) {
      if (port == nullptr) {
        continue;
      }
      if (!port->get_via_list().empty()) {
        return true;
      }
      for (idb::IdbLayerShape* shape : port->get_layer_shape()) {
        if (shape == nullptr || shape->get_layer() == nullptr || shape->get_rect_list().empty()) {
          continue;
        }
        idb::IdbLayer* layer = shape->get_layer();
        if (layer->is_cut()) {
          return true;
        }
        if (layer->is_routing()) {
          if (!is_pg_term) {
            return true;
          }
          const int32_t layer_order = static_cast<int32_t>(layer->get_order());
          if (single_rail_layer_order < 0) {
            single_rail_layer_order = layer_order;
          } else if (layer_order != single_rail_layer_order) {
            return true;
          }
          for (idb::IdbRect* rect : shape->get_rect_list()) {
            if (rect != nullptr && !isPureBoundaryRailRect(*rect, master_w, master_h)) {
              return true;
            }
          }
        }
      }
    }
  }
  return false;
}

struct FillerPGSpecialNets
{
  idb::IdbSpecialNet* default_pwr = nullptr;
  idb::IdbSpecialNet* default_gnd = nullptr;
};

FillerPGSpecialNets findFillerPGSpecialNets(idb::IdbDesign* design)
{
  FillerPGSpecialNets pg;
  if (design == nullptr || design->get_special_net_list() == nullptr) {
    return pg;
  }
  for (idb::IdbSpecialNet* sn : design->get_special_net_list()->get_net_list()) {
    if (sn == nullptr) {
      continue;
    }
    if (pg.default_pwr == nullptr && sn->get_connect_type() == idb::IdbConnectType::kPower) {
      pg.default_pwr = sn;
    }
    if (pg.default_gnd == nullptr && sn->get_connect_type() == idb::IdbConnectType::kGround) {
      pg.default_gnd = sn;
    }
  }
  return pg;
}

idb::IdbSpecialNet* resolveFillerPGSpecialNet(idb::IdbDesign* design, idb::IdbTerm* term, const FillerPGSpecialNets& pg)
{
  if (design == nullptr || term == nullptr || design->get_special_net_list() == nullptr) {
    return nullptr;
  }
  auto* snets = design->get_special_net_list();
  const bool is_pwr = term->is_power() || term->get_type() == idb::IdbConnectType::kPower;
  const bool is_gnd = term->is_ground() || term->get_type() == idb::IdbConnectType::kGround;
  idb::IdbSpecialNet* sn = snets->find_net(term->get_name());
  if (sn != nullptr
      && ((is_pwr && sn->get_connect_type() == idb::IdbConnectType::kGround)
          || (is_gnd && sn->get_connect_type() == idb::IdbConnectType::kPower))) {
    sn = nullptr;
  }
  if (sn == nullptr && is_pwr) {
    sn = pg.default_pwr;
  } else if (sn == nullptr && is_gnd) {
    sn = pg.default_gnd;
  }
  return sn;
}

// Spatial DRC checker for metal/OBS/cut-bearing filler masters (e.g. decap cells).
// Instantiated lazily only when at least one candidate filler master carries interior geometry,
// so standard metal-clean core spacer insertion incurs zero GeometryStore overhead.
class FillerDrcChecker
{
 public:
  FillerDrcChecker() : _store(makeFillerStoreOptions()) {}

  void init(idb::IdbDesign* design, idb::IdbLayout* layout, const FillerPGSpecialNets& pg_nets,
            const std::vector<FIMaster>& masters)
  {
    _design = design;
    _pg_nets = pg_nets;
    _store.clear();
    _routing_layers.clear();
    _cut_layers.clear();
    _order_to_ridx.clear();
    _order_to_cidx.clear();
    _owner_to_net.clear();
    _owner_to_special_net.clear();
    _owner_pg_tag.clear();
    _special_net_owner_id.clear();
    _blockage_rules.clear();
    _obs_layer_spacing.clear();
    _committed_obs_spacing.clear();
    _master_geoms.clear();
    _next_commit_path = 1;

    if (design == nullptr || layout == nullptr || layout->get_layers() == nullptr) {
      return;
    }

    ecc::geometry::GeometryBuilder builder;
    builder.rebuild_from_design(*design, *layout, _store);
    const auto layer_meta = builder.collect_layer_metadata(*layout);

    std::unordered_map<int, ecc::geometry::LayerId> order_to_geom_id;
    std::unordered_map<int, int32_t> order_to_meta_spacing;
    std::unordered_map<int, int32_t> order_to_meta_cut_spacing;
    for (const auto& meta : layer_meta) {
      order_to_geom_id[static_cast<int>(meta.order)] = meta.layer_id;
      order_to_meta_spacing[static_cast<int>(meta.order)] = std::max<int32_t>(0, meta.min_spacing);
      order_to_meta_cut_spacing[static_cast<int>(meta.order)] = std::max<int32_t>(0, meta.cut_spacing);
    }

    for (idb::IdbLayer* layer : layout->get_layers()->get_routing_layers()) {
      auto* rlayer = dynamic_cast<idb::IdbLayerRouting*>(layer);
      if (rlayer == nullptr) {
        continue;
      }
      const int order = static_cast<int>(rlayer->get_order());
      auto git = order_to_geom_id.find(order);
      if (git == order_to_geom_id.end() || git->second == 0) {
        continue;
      }
      RoutingLayerMeta rmeta;
      rmeta.layer = rlayer;
      rmeta.geom_layer_id = git->second;
      rmeta.order = order;
      rmeta.min_spacing = std::max<int32_t>(0, order_to_meta_spacing[order]);
      rmeta.max_spacing = rmeta.min_spacing;
      if (rlayer->get_spacing_list() != nullptr) {
        for (idb::IdbLayerSpacing* item : rlayer->get_spacing_list()->get_spacing_list()) {
          if (item == nullptr) {
            continue;
          }
          if (item->get_spacing_type() == idb::IdbLayerSpacingType::kSpacingDefault) {
            rmeta.min_spacing = std::max(rmeta.min_spacing, item->get_min_spacing());
          } else if (item->get_spacing_type() == idb::IdbLayerSpacingType::kSpacingRange) {
            rmeta.max_rule_width = std::max(rmeta.max_rule_width, item->get_min_width());
          }
          rmeta.max_spacing = std::max(rmeta.max_spacing, item->get_min_spacing());
        }
      }
      if (auto tbl = rlayer->get_spacing_table(); tbl && tbl->is_parallel() && tbl->get_parallel()) {
        auto par = tbl->get_parallel();
        for (int32_t w : par->get_width_list()) {
          rmeta.max_rule_width = std::max(rmeta.max_rule_width, w);
        }
        for (const auto& row : par->get_spacing_table()) {
          for (int32_t val : row) {
            rmeta.max_spacing = std::max(rmeta.max_spacing, val);
          }
        }
      }
      _order_to_ridx[order] = static_cast<int>(_routing_layers.size());
      _routing_layers.push_back(rmeta);
    }

    for (idb::IdbLayer* layer : layout->get_layers()->get_cut_layers()) {
      auto* clayer = dynamic_cast<idb::IdbLayerCut*>(layer);
      if (clayer == nullptr) {
        continue;
      }
      const int order = static_cast<int>(clayer->get_order());
      auto git = order_to_geom_id.find(order);
      if (git == order_to_geom_id.end() || git->second == 0) {
        continue;
      }
      CutLayerMeta cmeta;
      cmeta.geom_layer_id = git->second;
      cmeta.order = order;
      const int32_t fallback = std::max<int32_t>(0, order_to_meta_cut_spacing[order]);
      int32_t max_non_same = 0;
      int32_t max_same = 0;
      for (idb::IdbLayerCutSpacing* sp : clayer->get_spacings()) {
        if (sp == nullptr || sp->get_spacing() <= 0 || sp->get_adjacent_cuts().has_value()) {
          continue;
        }
        if (sp->get_has_same_net()) {
          max_same = std::max(max_same, sp->get_spacing());
        } else {
          max_non_same = std::max(max_non_same, sp->get_spacing());
        }
      }
      cmeta.diff_net_spacing = max_non_same > 0 ? max_non_same : (max_same > 0 ? max_same : fallback);
      cmeta.same_net_spacing = max_same > 0 ? max_same : cmeta.diff_net_spacing;
      _order_to_cidx[order] = static_cast<int>(_cut_layers.size());
      _cut_layers.push_back(cmeta);
    }

    buildOwnerMaps(design);
    for (size_t ridx = 0; ridx < _routing_layers.size(); ++ridx) {
      for (const auto& [okey, sp] : _obs_layer_spacing) {
        if (okey.second == static_cast<int>(ridx)) {
          _routing_layers[ridx].max_spacing = std::max(_routing_layers[ridx].max_spacing, sp);
        }
      }
      for (const auto& [bid, rule] : _blockage_rules) {
        (void) bid;
        if (!rule.is_slots_or_fills) {
          _routing_layers[ridx].max_spacing = std::max(_routing_layers[ridx].max_spacing, rule.min_spacing);
        }
      }
    }

    for (const FIMaster& fm : masters) {
      if (fm.has_interior_geometry() && fm.get_master() != nullptr) {
        _master_geoms[fm.get_master()] = extractMasterGeometry(fm.get_master());
      }
    }
    _initialized = true;
  }

  bool isInitialized() const { return _initialized; }

  bool isPlacementClear(const FIMaster& fi_master, int32_t inst_x, int32_t inst_y, idb::IdbOrient orient) const
  {
    if (!_initialized || fi_master.get_master() == nullptr) {
      return true;
    }
    auto mit = _master_geoms.find(fi_master.get_master());
    if (mit == _master_geoms.end()) {
      return true;
    }
    const MasterGeom& mg = mit->second;
    const uint32_t mw = fi_master.get_master()->get_width();
    const uint32_t mh = fi_master.get_master()->get_height();

    for (const LocalMetalRect& obs : mg.obs_metals) {
      const idb::IdbRect placed = transformMasterRect(obs.rect, inst_x, inst_y, orient, mw, mh);
      if (!isRoutingRectClear(obs.ridx, placed, nullptr, obs.min_spacing)) {
        return false;
      }
    }
    for (const LocalPGMetalRect& pg : mg.pg_metals) {
      const idb::IdbRect placed =
          pg.is_port_via ? transformMasterPortViaRect(pg.rect, pg.via_cx, pg.via_cy, inst_x, inst_y, orient, mw, mh)
                         : transformMasterRect(pg.rect, inst_x, inst_y, orient, mw, mh);
      if (!isRoutingRectClear(pg.ridx, placed, &pg, 0)) {
        return false;
      }
    }
    for (const LocalCutRect& obs_cut : mg.obs_cuts) {
      const idb::IdbRect placed = transformMasterRect(obs_cut.rect, inst_x, inst_y, orient, mw, mh);
      if (!isCutRectClear(obs_cut.cidx, placed, nullptr)) {
        return false;
      }
    }
    for (const LocalPGCutRect& pg_cut : mg.pg_cuts) {
      const idb::IdbRect placed =
          pg_cut.is_port_via ? transformMasterPortViaRect(pg_cut.rect, pg_cut.via_cx, pg_cut.via_cy, inst_x, inst_y, orient, mw, mh)
                             : transformMasterRect(pg_cut.rect, inst_x, inst_y, orient, mw, mh);
      if (!isCutRectClear(pg_cut.cidx, placed, &pg_cut)) {
        return false;
      }
    }
    return true;
  }

  void commitPlacedMaster(const FIMaster& fi_master, int32_t inst_x, int32_t inst_y, idb::IdbOrient orient)
  {
    if (!_initialized || fi_master.get_master() == nullptr) {
      return;
    }
    auto mit = _master_geoms.find(fi_master.get_master());
    if (mit == _master_geoms.end()) {
      return;
    }
    const MasterGeom& mg = mit->second;
    const uint32_t mw = fi_master.get_master()->get_width();
    const uint32_t mh = fi_master.get_master()->get_height();

    for (const LocalMetalRect& obs : mg.obs_metals) {
      const idb::IdbRect placed = transformMasterRect(obs.rect, inst_x, inst_y, orient, mw, mh);
      ecc::geometry::OwnerRef owner;
      owner.type = ecc::geometry::OwnerType::kObs;
      owner.owner_id = _next_commit_path;
      owner.path0 = _next_commit_path++;
      const ecc::geometry::ShapeId sid =
          _store.add_rect(_routing_layers[obs.ridx].geom_layer_id, rect32FromIdb(placed), owner);
      if (sid != 0 && obs.min_spacing > 0) {
        _committed_obs_spacing[sid] = obs.min_spacing;
      }
    }
    for (const LocalPGMetalRect& pg : mg.pg_metals) {
      const idb::IdbRect placed =
          pg.is_port_via ? transformMasterPortViaRect(pg.rect, pg.via_cx, pg.via_cy, inst_x, inst_y, orient, mw, mh)
                         : transformMasterRect(pg.rect, inst_x, inst_y, orient, mw, mh);
      ecc::geometry::OwnerRef owner;
      if (pg.snet != nullptr) {
        owner.type = ecc::geometry::OwnerType::kSpecialWireSegment;
        owner.owner_id = getOrRegisterSpecialNetOwnerId(pg.snet);
      } else {
        owner.type = ecc::geometry::OwnerType::kInstancePinPortShape;
        owner.owner_id = _next_commit_path;
        _owner_pg_tag[{owner.type, owner.owner_id}] = {pg.term_name, pg.is_power, pg.is_ground};
      }
      owner.path0 = _next_commit_path++;
      _store.add_rect(_routing_layers[pg.ridx].geom_layer_id, rect32FromIdb(placed), owner);
    }
    for (const LocalCutRect& obs_cut : mg.obs_cuts) {
      const idb::IdbRect placed = transformMasterRect(obs_cut.rect, inst_x, inst_y, orient, mw, mh);
      ecc::geometry::OwnerRef owner;
      owner.type = ecc::geometry::OwnerType::kObs;
      owner.owner_id = _next_commit_path;
      owner.path0 = _next_commit_path++;
      _store.add_rect(_cut_layers[obs_cut.cidx].geom_layer_id, rect32FromIdb(placed), owner);
    }
    for (const LocalPGCutRect& pg_cut : mg.pg_cuts) {
      const idb::IdbRect placed =
          pg_cut.is_port_via ? transformMasterPortViaRect(pg_cut.rect, pg_cut.via_cx, pg_cut.via_cy, inst_x, inst_y, orient, mw, mh)
                             : transformMasterRect(pg_cut.rect, inst_x, inst_y, orient, mw, mh);
      ecc::geometry::OwnerRef owner;
      if (pg_cut.snet != nullptr) {
        const auto snet_id = getOrRegisterSpecialNetOwnerId(pg_cut.snet);
        owner.type = ecc::geometry::OwnerType::kVia;
        owner.owner_id = makeDerivedOwnerId(ecc::geometry::OwnerType::kSpecialWireSegment, snet_id);
      } else {
        owner.type = ecc::geometry::OwnerType::kObs;
        owner.owner_id = _next_commit_path;
      }
      owner.path0 = _next_commit_path++;
      _store.add_rect(_cut_layers[pg_cut.cidx].geom_layer_id, rect32FromIdb(placed), owner);
    }
  }

 private:
  struct RoutingLayerMeta
  {
    idb::IdbLayerRouting* layer = nullptr;
    ecc::geometry::LayerId geom_layer_id = 0;
    int order = -1;
    int32_t min_spacing = 0;
    int32_t max_spacing = 0;
    int32_t max_rule_width = 0;
  };
  struct CutLayerMeta
  {
    ecc::geometry::LayerId geom_layer_id = 0;
    int order = -1;
    int32_t diff_net_spacing = 0;
    int32_t same_net_spacing = 0;
  };
  struct PGPinTag
  {
    std::string term_name;
    bool is_power = false;
    bool is_ground = false;
  };
  struct BlockageRule
  {
    int32_t min_spacing = 0;
    int32_t effective_width = 0;
    bool except_pgnet = false;
    bool is_slots_or_fills = false;
  };
  struct LocalMetalRect
  {
    int ridx = -1;
    idb::IdbRect rect;
    int32_t min_spacing = 0;
  };
  struct LocalPGMetalRect
  {
    int ridx = -1;
    idb::IdbRect rect;
    idb::IdbSpecialNet* snet = nullptr;
    std::string term_name;
    bool is_power = false;
    bool is_ground = false;
    bool is_port_via = false;
    int32_t via_cx = 0;
    int32_t via_cy = 0;
  };
  struct LocalCutRect
  {
    int cidx = -1;
    idb::IdbRect rect;
  };
  struct LocalPGCutRect
  {
    int cidx = -1;
    idb::IdbRect rect;
    idb::IdbSpecialNet* snet = nullptr;
    std::string term_name;
    bool is_power = false;
    bool is_ground = false;
    bool is_port_via = false;
    int32_t via_cx = 0;
    int32_t via_cy = 0;
  };
  struct MasterGeom
  {
    std::vector<LocalMetalRect> obs_metals;
    std::vector<LocalPGMetalRect> pg_metals;
    std::vector<LocalCutRect> obs_cuts;
    std::vector<LocalPGCutRect> pg_cuts;
  };

  ecc::geometry::OwnerId getOrRegisterSpecialNetOwnerId(idb::IdbSpecialNet* snet)
  {
    auto it = _special_net_owner_id.find(snet);
    if (it != _special_net_owner_id.end()) {
      return it->second;
    }
    const ecc::geometry::OwnerId snet_id = static_cast<ecc::geometry::OwnerId>(_special_net_owner_id.size());
    _special_net_owner_id.emplace(snet, snet_id);
    _owner_to_special_net[{ecc::geometry::OwnerType::kSpecialWireSegment, snet_id}] = snet;
    _owner_to_special_net[{ecc::geometry::OwnerType::kVia,
                           makeDerivedOwnerId(ecc::geometry::OwnerType::kSpecialWireSegment, snet_id)}] = snet;
    return snet_id;
  }

  void buildOwnerMaps(idb::IdbDesign* design)
  {
    auto registerPinPG = [&](ecc::geometry::OwnerType pin_type, ecc::geometry::OwnerId pin_owner_id, idb::IdbPin* pin) {
      idb::IdbSpecialNet* sn = pin->get_special_net();
      idb::IdbTerm* term = pin->get_term();
      if (sn == nullptr && term != nullptr && (term->is_special_net() || term->is_power() || term->is_ground())) {
        sn = resolveFillerPGSpecialNet(design, term, _pg_nets);
      }
      if (sn != nullptr) {
        _owner_to_special_net[{pin_type, pin_owner_id}] = sn;
        _owner_to_special_net[{ecc::geometry::OwnerType::kVia, makeDerivedOwnerId(pin_type, pin_owner_id)}] = sn;
      } else if (term != nullptr && (term->is_special_net() || term->is_power() || term->is_ground())) {
        PGPinTag tag{term->get_name(), term->is_power() || term->get_type() == idb::IdbConnectType::kPower,
                     term->is_ground() || term->get_type() == idb::IdbConnectType::kGround};
        _owner_pg_tag[{pin_type, pin_owner_id}] = tag;
        _owner_pg_tag[{ecc::geometry::OwnerType::kVia, makeDerivedOwnerId(pin_type, pin_owner_id)}] = tag;
      }
    };

    if (idb::IdbInstanceList* instances = design->get_instance_list()) {
      uint32_t inst_idx = 0;
      for (idb::IdbInstance* inst : instances->get_instance_list()) {
        if (inst == nullptr || (!inst->is_fixed() && !inst->is_cover() && !inst->is_placed())) {
          ++inst_idx;
          continue;
        }
        const ecc::geometry::OwnerId inst_owner_id =
            inst->get_id() != 0 ? static_cast<ecc::geometry::OwnerId>(inst->get_id()) : static_cast<ecc::geometry::OwnerId>(inst_idx);
        if (idb::IdbCellMaster* cm = inst->get_cell_master()) {
          if (auto* mprop = cm->get_macro_property(); mprop != nullptr && mprop->has_obs_spacing()) {
            for (idb::macro::ObsSpacing& osp : mprop->get_obs_spacing_list()) {
              if (osp.get_layer() != nullptr && osp.get_layer()->is_routing()) {
                auto rit = _order_to_ridx.find(static_cast<int>(osp.get_layer()->get_order()));
                if (rit != _order_to_ridx.end()) {
                  auto key = std::make_pair(inst_owner_id, rit->second);
                  _obs_layer_spacing[key] = std::max(_obs_layer_spacing[key], std::max<int32_t>(0, osp.get_min_spacing()));
                }
              }
            }
          }
        }
        if (idb::IdbPins* pins = inst->get_pin_list()) {
          uint32_t pin_idx = 0;
          for (idb::IdbPin* pin : pins->get_pin_list()) {
            if (pin != nullptr) {
              const ecc::geometry::OwnerId pin_owner_id =
                  pin->get_id() != 0 ? static_cast<ecc::geometry::OwnerId>(pin->get_id())
                                     : ((static_cast<ecc::geometry::OwnerId>(inst_idx) << 32U) | pin_idx);
              if (idb::IdbNet* net = pin->get_net()) {
                _owner_to_net[{ecc::geometry::OwnerType::kInstancePinPortShape, pin_owner_id}] = net;
                _owner_to_net[{ecc::geometry::OwnerType::kVia,
                               makeDerivedOwnerId(ecc::geometry::OwnerType::kInstancePinPortShape, pin_owner_id)}] = net;
              } else {
                registerPinPG(ecc::geometry::OwnerType::kInstancePinPortShape, pin_owner_id, pin);
              }
            }
            ++pin_idx;
          }
        }
        ++inst_idx;
      }
    }

    if (auto* blockages = design->get_blockage_list()) {
      uint32_t bidx = 0;
      for (idb::IdbBlockage* blk : blockages->get_blockage_list()) {
        if (auto* rblk = dynamic_cast<idb::IdbRoutingBlockage*>(blk)) {
          BlockageRule br;
          br.min_spacing = std::max<int32_t>(0, rblk->get_min_spacing());
          br.effective_width = std::max<int32_t>(0, rblk->get_effective_width());
          br.except_pgnet = rblk->is_except_pgnet();
          br.is_slots_or_fills = rblk->is_slots() || rblk->is_fills();
          _blockage_rules[static_cast<ecc::geometry::OwnerId>(bidx)] = br;
        }
        ++bidx;
      }
    }

    if (idb::IdbPins* io_pins = design->get_io_pin_list()) {
      uint32_t pidx = 0;
      for (idb::IdbPin* pin : io_pins->get_pin_list()) {
        if (pin != nullptr) {
          const ecc::geometry::OwnerId pin_owner_id =
              pin->get_id() != 0 ? static_cast<ecc::geometry::OwnerId>(pin->get_id()) : static_cast<ecc::geometry::OwnerId>(pidx);
          if (idb::IdbNet* net = pin->get_net()) {
            _owner_to_net[{ecc::geometry::OwnerType::kIoPinPortShape, pin_owner_id}] = net;
            _owner_to_net[{ecc::geometry::OwnerType::kVia,
                           makeDerivedOwnerId(ecc::geometry::OwnerType::kIoPinPortShape, pin_owner_id)}] = net;
          } else {
            registerPinPG(ecc::geometry::OwnerType::kIoPinPortShape, pin_owner_id, pin);
          }
        }
        ++pidx;
      }
    }

    if (idb::IdbNetList* nets = design->get_net_list()) {
      uint32_t nidx = 0;
      for (idb::IdbNet* net : nets->get_net_list()) {
        if (net != nullptr) {
          const ecc::geometry::OwnerId net_id =
              net->get_id() != 0 ? static_cast<ecc::geometry::OwnerId>(net->get_id()) : static_cast<ecc::geometry::OwnerId>(nidx);
          _owner_to_net[{ecc::geometry::OwnerType::kNetWireSegment, net_id}] = net;
          _owner_to_net[{ecc::geometry::OwnerType::kVia,
                         makeDerivedOwnerId(ecc::geometry::OwnerType::kNetWireSegment, net_id)}] = net;
        }
        ++nidx;
      }
    }

    if (idb::IdbSpecialNetList* snets = design->get_special_net_list()) {
      uint32_t sidx = 0;
      for (idb::IdbSpecialNet* sn : snets->get_net_list()) {
        if (sn != nullptr) {
          const ecc::geometry::OwnerId snet_id = sidx;
          _special_net_owner_id[sn] = snet_id;
          _owner_to_special_net[{ecc::geometry::OwnerType::kSpecialWireSegment, snet_id}] = sn;
          _owner_to_special_net[{ecc::geometry::OwnerType::kVia,
                                 makeDerivedOwnerId(ecc::geometry::OwnerType::kSpecialWireSegment, snet_id)}] = sn;
        }
        ++sidx;
      }
    }
  }

  MasterGeom extractMasterGeometry(idb::IdbCellMaster* master) const
  {
    MasterGeom mg;
    std::unordered_map<int, int32_t> master_obs_sp;
    if (auto* mprop = master->get_macro_property(); mprop != nullptr && mprop->has_obs_spacing()) {
      for (idb::macro::ObsSpacing& osp : mprop->get_obs_spacing_list()) {
        if (osp.get_layer() != nullptr && osp.get_layer()->is_routing()) {
          auto rit = _order_to_ridx.find(static_cast<int>(osp.get_layer()->get_order()));
          if (rit != _order_to_ridx.end()) {
            master_obs_sp[rit->second] = std::max(master_obs_sp[rit->second], std::max<int32_t>(0, osp.get_min_spacing()));
          }
        }
      }
    }

    for (idb::IdbObs* obs : master->get_obs_list()) {
      if (obs == nullptr) {
        continue;
      }
      for (idb::IdbObsLayer* obs_layer : obs->get_obs_layer_list()) {
        if (obs_layer == nullptr || obs_layer->get_shape() == nullptr || obs_layer->get_shape()->get_layer() == nullptr) {
          continue;
        }
        idb::IdbLayer* layer = obs_layer->get_shape()->get_layer();
        const int order = static_cast<int>(layer->get_order());
        if (layer->is_routing()) {
          auto rit = _order_to_ridx.find(order);
          if (rit == _order_to_ridx.end()) {
            continue;
          }
          const int32_t sp = master_obs_sp.count(rit->second) ? master_obs_sp[rit->second] : 0;
          for (idb::IdbRect* r : obs_layer->get_shape()->get_rect_list()) {
            if (r != nullptr) {
              mg.obs_metals.push_back({rit->second, *r, sp});
            }
          }
        } else if (layer->is_cut()) {
          auto cit = _order_to_cidx.find(order);
          if (cit == _order_to_cidx.end()) {
            continue;
          }
          for (idb::IdbRect* r : obs_layer->get_shape()->get_rect_list()) {
            if (r != nullptr) {
              mg.obs_cuts.push_back({cit->second, *r});
            }
          }
        }
      }
    }

    auto pushPortShape = [&](idb::IdbLayerShape* shape, idb::IdbSpecialNet* sn, const std::string& tname, bool is_pwr,
                             bool is_gnd, bool is_port_via = false, int32_t via_cx = 0, int32_t via_cy = 0) {
      if (shape == nullptr || shape->get_layer() == nullptr) {
        return;
      }
      idb::IdbLayer* layer = shape->get_layer();
      const int order = static_cast<int>(layer->get_order());
      if (layer->is_routing()) {
        auto rit = _order_to_ridx.find(order);
        if (rit == _order_to_ridx.end()) {
          return;
        }
        for (idb::IdbRect* r : shape->get_rect_list()) {
          if (r != nullptr) {
            mg.pg_metals.push_back({rit->second, *r, sn, tname, is_pwr, is_gnd, is_port_via, via_cx, via_cy});
          }
        }
      } else if (layer->is_cut()) {
        auto cit = _order_to_cidx.find(order);
        if (cit == _order_to_cidx.end()) {
          return;
        }
        for (idb::IdbRect* r : shape->get_rect_list()) {
          if (r != nullptr) {
            mg.pg_cuts.push_back({cit->second, *r, sn, tname, is_pwr, is_gnd, is_port_via, via_cx, via_cy});
          }
        }
      }
    };

    for (idb::IdbTerm* term : master->get_term_list()) {
      if (term == nullptr) {
        continue;
      }
      idb::IdbSpecialNet* sn = resolveFillerPGSpecialNet(_design, term, _pg_nets);
      const bool is_pwr = term->is_power() || term->get_type() == idb::IdbConnectType::kPower;
      const bool is_gnd = term->is_ground() || term->get_type() == idb::IdbConnectType::kGround;
      for (idb::IdbPort* port : term->get_port_list()) {
        if (port == nullptr) {
          continue;
        }
        for (idb::IdbLayerShape* shape : port->get_layer_shape()) {
          pushPortShape(shape, sn, term->get_name(), is_pwr, is_gnd);
        }
        for (idb::IdbVia* via : port->get_via_list()) {
          if (via == nullptr) {
            continue;
          }
          const auto* coord = via->get_coordinate();
          const int32_t vx = coord != nullptr ? coord->get_x() : 0;
          const int32_t vy = coord != nullptr ? coord->get_y() : 0;
          idb::IdbLayerShape bsh = via->get_bottom_layer_shape();
          idb::IdbLayerShape tsh = via->get_top_layer_shape();
          idb::IdbLayerShape csh = via->get_cut_layer_shape();
          pushPortShape(&bsh, sn, term->get_name(), is_pwr, is_gnd, true, vx, vy);
          pushPortShape(&tsh, sn, term->get_name(), is_pwr, is_gnd, true, vx, vy);
          pushPortShape(&csh, sn, term->get_name(), is_pwr, is_gnd, true, vx, vy);
        }
      }
    }
    return mg;
  }

  int32_t requiredRoutingSpacing(int ridx, const idb::IdbRect& a, const idb::IdbRect& b, int32_t custom_min_spacing,
                                 int32_t b_effective_width) const
  {
    const auto& rmeta = _routing_layers[ridx];
    const int32_t wa = std::min(a.get_width(), a.get_height());
    const int32_t wb = std::max(std::min(b.get_width(), b.get_height()), b_effective_width);
    const int32_t max_w = std::max(wa, wb);
    const int64_t ox = std::max<int64_t>(0, static_cast<int64_t>(std::min(a.get_high_x(), b.get_high_x()))
                                                - std::max(a.get_low_x(), b.get_low_x()));
    const int64_t oy = std::max<int64_t>(0, static_cast<int64_t>(std::min(a.get_high_y(), b.get_high_y()))
                                                - std::max(a.get_low_y(), b.get_low_y()));
    const int32_t par_len =
        static_cast<int32_t>(std::min<int64_t>(std::numeric_limits<int32_t>::max(), std::max(ox, oy)));
    int32_t sp = std::max(rmeta.min_spacing, custom_min_spacing);
    idb::IdbLayerRouting* layer = rmeta.layer;
    if (layer != nullptr) {
      if (auto tbl = layer->get_spacing_table(); tbl && tbl->is_parallel() && tbl->get_parallel()) {
        sp = std::max(sp, tbl->get_parallel_spacing(max_w, par_len));
      }
      if (layer->get_spacing_list() != nullptr) {
        for (idb::IdbLayerSpacing* item : layer->get_spacing_list()->get_spacing_list()) {
          if (item == nullptr) {
            continue;
          }
          if (item->get_spacing_type() == idb::IdbLayerSpacingType::kSpacingDefault) {
            sp = std::max(sp, item->get_min_spacing());
          } else if (item->get_spacing_type() == idb::IdbLayerSpacingType::kSpacingRange
                     && max_w >= item->get_min_width() && max_w <= item->get_max_width()) {
            sp = std::max(sp, item->get_min_spacing());
          } else if (item->get_spacing_type() == idb::IdbLayerSpacingType::kSpacingEndOfLine
                     && item->get_min_spacing() > sp) {
            const int32_t eol_w = item->get_eol_width();
            const bool a_narrow = (a.get_width() < eol_w) || (a.get_height() < eol_w);
            const bool b_narrow = (b.get_width() < eol_w) || (b.get_height() < eol_w);
            if (a_narrow || b_narrow) {
              sp = std::max(sp, item->get_min_spacing());
            }
          }
        }
      }
    }
    return sp;
  }

  bool isSamePG(const ecc::geometry::OwnerIndexKey& okey, idb::IdbSpecialNet* exempt_snet,
                const std::string& term_name, bool is_power, bool is_ground) const
  {
    if (auto net_it = _owner_to_net.find(okey); net_it != _owner_to_net.end() && net_it->second != nullptr) {
      return false;  // Never exempt signal-net metal or pins.
    }
    if (auto sit = _owner_to_special_net.find(okey); sit != _owner_to_special_net.end()) {
      return exempt_snet != nullptr && sit->second == exempt_snet;
    }
    if (isPinOwnerType(okey.type) || okey.type == ecc::geometry::OwnerType::kVia) {
      auto pit = _owner_pg_tag.find(okey);
      if (pit != _owner_pg_tag.end()) {
        const PGPinTag& tag = pit->second;
        if ((is_power && tag.is_ground) || (is_ground && tag.is_power)) {
          return false;
        }
        if ((!term_name.empty() && tag.term_name == term_name) || (is_power && tag.is_power)
            || (is_ground && tag.is_ground)) {
          return true;
        }
      }
    }
    return false;
  }

  std::pair<uint8_t, uint64_t> obstacleGroupKey(ecc::geometry::OwnerRef owner) const
  {
    const ecc::geometry::OwnerIndexKey okey{owner.type, owner.owner_id};
    if (auto nit = _owner_to_net.find(okey); nit != _owner_to_net.end() && nit->second != nullptr) {
      return {1U, reinterpret_cast<uint64_t>(nit->second)};
    }
    if (auto sit = _owner_to_special_net.find(okey); sit != _owner_to_special_net.end() && sit->second != nullptr) {
      return {2U, reinterpret_cast<uint64_t>(sit->second)};
    }
    return {static_cast<uint8_t>(owner.type) + 16U, owner.owner_id};
  }

  bool isRoutingRectClear(int ridx, const idb::IdbRect& placed, const LocalPGMetalRect* exempt_pg,
                          int32_t extra_obs_spacing) const
  {
    if (ridx < 0 || ridx >= static_cast<int>(_routing_layers.size())) {
      return true;
    }
    const auto& rmeta = _routing_layers[ridx];
    const int32_t margin = std::max(rmeta.max_spacing, extra_obs_spacing) + std::max(rmeta.max_rule_width, 1) + 1;
    const ecc::geometry::Rect32 qbox{placed.get_low_x() - margin, placed.get_low_y() - margin,
                                     placed.get_high_x() + margin, placed.get_high_y() + margin};
    using BucketKey = std::tuple<uint8_t, uint64_t, int32_t, int32_t>;
    std::map<BucketKey, std::vector<idb::IdbRect>> grouped;
    for (ecc::geometry::ShapeId sid : _store.query_intersect(rmeta.geom_layer_id, qbox)) {
      const ecc::geometry::ShapeRecord* rec = _store.find_shape(sid);
      if (rec == nullptr || rec->state != ecc::geometry::ShapeState::kAlive || rec->kind != ecc::geometry::ShapeKind::kRect) {
        continue;
      }
      const ecc::geometry::OwnerRef owner = _store.owner_of(sid);
      if (!isPhysicalObstacleOwner(owner.type)) {
        continue;
      }
      const ecc::geometry::OwnerIndexKey okey{owner.type, owner.owner_id};
      if (exempt_pg != nullptr
          && isSamePG(okey, exempt_pg->snet, exempt_pg->term_name, exempt_pg->is_power, exempt_pg->is_ground)) {
        continue;
      }
      int32_t ob_min_sp = 0;
      int32_t ob_eff_w = 0;
      if (owner.type == ecc::geometry::OwnerType::kBlockage) {
        auto bit = _blockage_rules.find(owner.owner_id);
        if (bit != _blockage_rules.end()) {
          if (bit->second.is_slots_or_fills) {
            continue;
          }
          if (exempt_pg != nullptr && bit->second.except_pgnet) {
            continue;
          }
          ob_min_sp = bit->second.min_spacing;
          ob_eff_w = bit->second.effective_width;
        }
      } else if (owner.type == ecc::geometry::OwnerType::kObs) {
        if (auto cit = _committed_obs_spacing.find(sid); cit != _committed_obs_spacing.end()) {
          ob_min_sp = cit->second;
        } else if (auto oit = _obs_layer_spacing.find({owner.owner_id, ridx}); oit != _obs_layer_spacing.end()) {
          ob_min_sp = oit->second;
        }
      }
      const auto gkey = obstacleGroupKey(owner);
      grouped[{gkey.first, gkey.second, ob_min_sp, ob_eff_w}].push_back(idbRectFromRect32(rec->bbox));
    }
    for (const auto& [bkey, group_rects] : grouped) {
      const int32_t ob_min_sp = std::get<2>(bkey);
      const int32_t ob_eff_w = std::get<3>(bkey);
      if (group_rects.size() == 1) {
        const idb::IdbRect& existing = group_rects.front();
        const int32_t req =
            requiredRoutingSpacing(ridx, placed, existing, std::max(extra_obs_spacing, ob_min_sp), ob_eff_w);
        if (!rectClearOfObstacle(placed, existing, req)) {
          return false;
        }
        continue;
      }
      for (const idb::IdbRect& existing : mergeMaximalRects(group_rects)) {
        const int32_t req =
            requiredRoutingSpacing(ridx, placed, existing, std::max(extra_obs_spacing, ob_min_sp), ob_eff_w);
        if (!rectClearOfObstacle(placed, existing, req)) {
          return false;
        }
      }
    }
    return true;
  }

  bool isCutRectClear(int cidx, const idb::IdbRect& placed, const LocalPGCutRect* exempt_pg) const
  {
    if (cidx < 0 || cidx >= static_cast<int>(_cut_layers.size())) {
      return true;
    }
    const auto& cmeta = _cut_layers[cidx];
    const int32_t margin = std::max(cmeta.diff_net_spacing, cmeta.same_net_spacing) + 1;
    const ecc::geometry::Rect32 qbox{placed.get_low_x() - margin, placed.get_low_y() - margin,
                                     placed.get_high_x() + margin, placed.get_high_y() + margin};
    for (ecc::geometry::ShapeId sid : _store.query_intersect(cmeta.geom_layer_id, qbox)) {
      const ecc::geometry::ShapeRecord* rec = _store.find_shape(sid);
      if (rec == nullptr || rec->state != ecc::geometry::ShapeState::kAlive || rec->kind != ecc::geometry::ShapeKind::kRect) {
        continue;
      }
      const ecc::geometry::OwnerRef owner = _store.owner_of(sid);
      if (!isPhysicalObstacleOwner(owner.type)) {
        continue;
      }
      if (owner.type == ecc::geometry::OwnerType::kBlockage) {
        auto bit = _blockage_rules.find(owner.owner_id);
        if (bit != _blockage_rules.end()) {
          if (bit->second.is_slots_or_fills) {
            continue;
          }
          if (exempt_pg != nullptr && bit->second.except_pgnet) {
            continue;
          }
        }
      }
      const ecc::geometry::OwnerIndexKey okey{owner.type, owner.owner_id};
      const bool same_pg = exempt_pg != nullptr
                           && isSamePG(okey, exempt_pg->snet, exempt_pg->term_name, exempt_pg->is_power, exempt_pg->is_ground);
      const idb::IdbRect existing = idbRectFromRect32(rec->bbox);
      const int32_t req = same_pg ? cmeta.same_net_spacing : cmeta.diff_net_spacing;
      if (placed.get_low_x() <= existing.get_high_x() && placed.get_high_x() >= existing.get_low_x()
          && placed.get_low_y() <= existing.get_high_y() && placed.get_high_y() >= existing.get_low_y()) {
        if (!same_pg) {
          return false;
        }
        continue;
      }
      if (req > 0 && rectEuclidDistSq(placed, existing) < static_cast<int64_t>(req) * req) {
        return false;
      }
    }
    return true;
  }

  bool _initialized = false;
  idb::IdbDesign* _design = nullptr;
  FillerPGSpecialNets _pg_nets;
  ecc::geometry::GeometryStore _store;
  std::vector<RoutingLayerMeta> _routing_layers;
  std::vector<CutLayerMeta> _cut_layers;
  std::unordered_map<int, int> _order_to_ridx;
  std::unordered_map<int, int> _order_to_cidx;
  std::unordered_map<ecc::geometry::OwnerIndexKey, idb::IdbNet*, ecc::geometry::OwnerIndexKeyHash> _owner_to_net;
  std::unordered_map<ecc::geometry::OwnerIndexKey, idb::IdbSpecialNet*, ecc::geometry::OwnerIndexKeyHash> _owner_to_special_net;
  std::unordered_map<ecc::geometry::OwnerIndexKey, PGPinTag, ecc::geometry::OwnerIndexKeyHash> _owner_pg_tag;
  std::unordered_map<idb::IdbSpecialNet*, ecc::geometry::OwnerId> _special_net_owner_id;
  std::unordered_map<ecc::geometry::OwnerId, BlockageRule> _blockage_rules;
  std::map<std::pair<ecc::geometry::OwnerId, int>, int32_t> _obs_layer_spacing;
  std::unordered_map<ecc::geometry::ShapeId, int32_t> _committed_obs_spacing;
  std::unordered_map<idb::IdbCellMaster*, MasterGeom> _master_geoms;
  uint32_t _next_commit_path = 1;
};

}  // namespace

// public

void FillerInserter::initInst()
{
  if (_fi_instance == nullptr) {
    _fi_instance = new FillerInserter();
  }
}

FillerInserter& FillerInserter::getInst()
{
  if (_fi_instance == nullptr) {
    MJLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_fi_instance;
}

void FillerInserter::destroyInst()
{
  if (_fi_instance != nullptr) {
    delete _fi_instance;
    _fi_instance = nullptr;
  }
}

// function

FillerStats FillerInserter::insert(std::map<std::string, std::any> config_map)
{
  Monitor monitor;
  MJLOG.info(Loc::current(), "Starting...");

  MJLOG.info(Loc::current(), MJUTIL.getSpaceByTabNum(0), "MJ insertFiller");

  ecc::replay::guarded([&] { ecc::replay::sample("filler_start", "run filler", nlohmann::json::object(), "patch", "analysis_state"); });
  FIModel fi_model = initFIModel(config_map);
  idb::IdbDesign* idb_design = dmInst->get_idb_design();

  buildBlockage(fi_model, idb_design);
  buildAvailableSegmentList(fi_model);
  addFillerCell(fi_model, idb_design);

  MJLOG.info(Loc::current(), "Inserted ", fi_model.get_inserted_filler_num(), " filler cells");

  MJLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
  return fi_model.stats();
}

// private

FIModel FillerInserter::initFIModel(std::map<std::string, std::any>& config_map)
{
  idb::IdbLayout* idb_layout = dmInst->get_idb_layout();
  idb::IdbDesign* idb_design = dmInst->get_idb_design();
  if (idb_layout == nullptr || idb_design == nullptr) {
    MJLOG.error(Loc::current(), "The idb layout or design is null!");
  }

  FIModel fi_model;
  fi_model.set_min_filler_site_count(1);
  if (Utility::exist(config_map, std::string("-min_filler_width"))) {
    fi_model.set_min_filler_site_count(MJUTIL.getConfigValue<int32_t>(config_map, "-min_filler_width", 1));
  }
  if (fi_model.get_min_filler_site_count() <= 0) {
    MJLOG.error(Loc::current(), "The min_filler_width must be greater than 0!");
  }

  std::vector<std::string> filler_name_list = getFillerNameList(config_map);
  initRowList(fi_model, idb_layout);
  initFillerMasterList(fi_model, idb_layout, filler_name_list);

  MJLOG.info(Loc::current(), MJUTIL.getSpaceByTabNum(1), "filler_master_num: ", fi_model.get_filler_master_list().size());
  MJLOG.info(Loc::current(), MJUTIL.getSpaceByTabNum(1), "row_num: ", fi_model.get_row_list().size());
  MJLOG.info(Loc::current(), MJUTIL.getSpaceByTabNum(1), "min_filler_width: ", fi_model.get_min_filler_site_count());

  return fi_model;
}

std::vector<std::string> FillerInserter::getFillerNameList(std::map<std::string, std::any>& config_map)
{
  std::vector<std::string> filler_name_list;
  if (Utility::exist(config_map, std::string("-filler"))) {
    filler_name_list = splitFillerNameList(MJUTIL.getConfigValue<std::string>(config_map, "-filler", ""));
  }
  return filler_name_list;
}

std::vector<std::string> FillerInserter::splitFillerNameList(const std::string& filler_name_list_str)
{
  std::string normalized_str = filler_name_list_str;
  for (char& str_char : normalized_str) {
    if (std::string(" \t\r\n,;{}[]").find(str_char) != std::string::npos) {
      str_char = ' ';
    }
  }

  std::vector<std::string> filler_name_list;
  std::stringstream str_stream(normalized_str);
  std::string filler_name;
  while (str_stream >> filler_name) {
    filler_name_list.push_back(filler_name);
  }
  return filler_name_list;
}

void FillerInserter::initRowList(FIModel& fi_model, idb::IdbLayout* idb_layout)
{
  if (idb_layout == nullptr || idb_layout->get_rows() == nullptr) {
    MJLOG.error(Loc::current(), "The idb row list is null!");
  }

  std::vector<FIRow> fi_row_list;
  int32_t row_idx = 0;
  for (idb::IdbRow* idb_row : idb_layout->get_rows()->get_row_list()) {
    if (idb_row == nullptr || idb_row->get_site() == nullptr || idb_row->get_original_coordinate() == nullptr) {
      continue;
    }
    if (!idb_row->is_horizontal()) {
      MJLOG.warn(Loc::current(), "Skip non-horizontal row: ", idb_row->get_name());
      continue;
    }
    int32_t site_width = idb_row->get_step_x() > 0 ? idb_row->get_step_x() : idb_row->get_site()->get_width();
    int32_t row_height = idb_row->get_site()->get_height();
    int32_t site_count = idb_row->get_row_num_x();
    if (site_width <= 0 || row_height <= 0 || site_count <= 0) {
      MJLOG.warn(Loc::current(), "Skip invalid row: ", idb_row->get_name());
      continue;
    }

    FIRow fi_row;
    fi_row.set_row_idx(row_idx++);
    fi_row.set_origin_x(idb_row->get_original_coordinate()->get_x());
    fi_row.set_origin_y(idb_row->get_original_coordinate()->get_y());
    fi_row.set_site_width(site_width);
    fi_row.set_row_height(row_height);
    fi_row.set_site_count(site_count);
    fi_row.set_orient(idb_row->get_orient());
    fi_row.set_site_name(idb_row->get_site()->get_name());
    fi_row.initSiteAvailableList();
    fi_row_list.push_back(fi_row);
  }
  std::sort(fi_row_list.begin(), fi_row_list.end(), [](const FIRow& a, const FIRow& b) {
    if (a.get_origin_y() == b.get_origin_y()) {
      return a.get_origin_x() < b.get_origin_x();
    }
    return a.get_origin_y() < b.get_origin_y();
  });
  fi_model.set_row_list(std::move(fi_row_list));
  if (fi_model.get_row_list().empty()) {
    MJLOG.error(Loc::current(), "The filler row list is empty!");
  }
}

void FillerInserter::initFillerMasterList(FIModel& fi_model, idb::IdbLayout* idb_layout, const std::vector<std::string>& filler_name_list)
{
  if (idb_layout == nullptr || idb_layout->get_cell_master_list() == nullptr) {
    MJLOG.error(Loc::current(), "The idb cell master list is null!");
  }

  const bool explicit_list = !filler_name_list.empty();
  std::vector<idb::IdbCellMaster*> idb_filler_master_list;
  if (!explicit_list) {
    for (idb::IdbCellMaster* idb_cell_master : idb_layout->get_cell_master_list()->get_cell_master()) {
      if (isFillerMaster(idb_cell_master, idb_layout, /*allow_decap_or_metal=*/false)) {
        idb_filler_master_list.push_back(idb_cell_master);
      }
    }
  } else {
    for (const std::string& filler_name : filler_name_list) {
      idb::IdbCellMaster* idb_cell_master = idb_layout->get_cell_master_list()->find_cell_master(filler_name);
      if (idb_cell_master == nullptr) {
        MJLOG.error(Loc::current(), "Cannot find filler master: ", filler_name);
      }
      if (!isFillerMaster(idb_cell_master, idb_layout, /*allow_decap_or_metal=*/true)) {
        MJLOG.error(Loc::current(), "The master is not a core filler: ", filler_name);
      }
      idb_filler_master_list.push_back(idb_cell_master);
    }
  }

  const auto& rows = fi_model.get_row_list();
  const int32_t default_site_width = rows.front().get_site_width();

  std::vector<FIMaster> fi_master_list;
  for (idb::IdbCellMaster* idb_filler_master : idb_filler_master_list) {
    const int32_t master_width = static_cast<int32_t>(idb_filler_master->get_width());
    const int32_t master_height = static_cast<int32_t>(idb_filler_master->get_height());
    const std::string master_site =
        idb_filler_master->get_site() != nullptr ? idb_filler_master->get_site()->get_name() : "";

    bool fits_any_row = false;
    bool aligned_to_any_row = false;
    for (const FIRow& row : rows) {
      if (master_width > 0 && master_width % row.get_site_width() == 0) {
        aligned_to_any_row = true;
      }
      if (master_height == row.get_row_height() && master_width > 0 && master_width % row.get_site_width() == 0
          && (master_site.empty() || master_site == row.get_site_name())) {
        fits_any_row = true;
        break;
      }
    }
    if (!aligned_to_any_row) {
      if (explicit_list) {
        MJLOG.error(Loc::current(), "The filler width is not aligned to row site width: ", idb_filler_master->get_name());
      }
      continue;
    }
    if (!fits_any_row) {
      if (explicit_list) {
        MJLOG.warn(Loc::current(), "Skip incompatible filler master (height/site mismatch): ", idb_filler_master->get_name());
      }
      continue;
    }

    FIMaster fi_master;
    fi_master.set_master(idb_filler_master);
    fi_master.set_name(idb_filler_master->get_name());
    fi_master.set_site_name(master_site);
    fi_master.set_width(master_width);
    fi_master.set_height(master_height);
    fi_master.set_site_count(master_width / default_site_width);
    fi_master.set_has_interior_geometry(masterHasInteriorMetalOrCut(idb_filler_master));
    fi_master_list.push_back(std::move(fi_master));
  }
  if (explicit_list) {
    // Preserve user priority among equal-width masters (e.g. "-filler FILLCAP8 FILL8").
    std::stable_sort(fi_master_list.begin(), fi_master_list.end(),
                     [](const FIMaster& a, const FIMaster& b) { return a.get_width() > b.get_width(); });
  } else {
    std::sort(fi_master_list.begin(), fi_master_list.end(), [](const FIMaster& a, const FIMaster& b) {
      if (a.get_width() != b.get_width()) {
        return a.get_width() > b.get_width();
      }
      return a.get_name() < b.get_name();
    });
  }
  fi_model.set_filler_master_list(fi_master_list);
  if (fi_model.get_filler_master_list().empty()) {
    MJLOG.error(Loc::current(), "The filler master list is empty!");
  }
}

bool FillerInserter::isFillerMaster(idb::IdbCellMaster* idb_cell_master, idb::IdbLayout* idb_layout,
                                    bool allow_decap_or_metal)
{
  (void) idb_layout;
  // Reject non-core cells, endcaps, welltaps, tie cells, antenna diodes, feedthroughs, and zero-size cells.
  if (idb_cell_master == nullptr || !idb_cell_master->is_core() || idb_cell_master->is_endcap()
      || idb_cell_master->get_width() == 0 || idb_cell_master->get_height() == 0) {
    return false;
  }
  const idb::CellMasterType mtype = idb_cell_master->get_type();
  if (mtype != idb::CellMasterType::kCoreSpacer && mtype != idb::CellMasterType::kCore) {
    return false;
  }
  if (isTapCellName(idb_cell_master->get_name())) {
    return false;
  }
  const std::vector<idb::IdbTerm*> term_list = idb_cell_master->get_term_list();
  if (term_list.empty()) {
    if (mtype != idb::CellMasterType::kCoreSpacer) {
      return false;
    }
  } else {
    for (idb::IdbTerm* idb_term : term_list) {
      if (idb_term == nullptr) {
        continue;
      }
      if (idb_term->get_type() != idb::IdbConnectType::kPower && idb_term->get_type() != idb::IdbConnectType::kGround) {
        return false;
      }
    }
  }
  if (!allow_decap_or_metal) {
    if (isDecapCellName(idb_cell_master->get_name())) {
      return false;
    }
    if (masterHasInteriorMetalOrCut(idb_cell_master)) {
      return false;
    }
  }
  return true;
}

void FillerInserter::buildBlockage(FIModel& fi_model, idb::IdbDesign* idb_design)
{
  if (idb_design == nullptr || idb_design->get_instance_list() == nullptr) {
    MJLOG.error(Loc::current(), "The idb instance list is null!");
  }

  for (FIRow& fi_row : fi_model.get_row_list()) {
    fi_row.initSiteAvailableList();
  }
  for (idb::IdbInstance* idb_instance : idb_design->get_instance_list()->get_instance_list()) {
    addInstanceBlockage(fi_model, idb_instance);
  }
  addPlacementBlockage(fi_model, idb_design);
  addFenceRegionBlockage(fi_model, idb_design);
}

void FillerInserter::addInstanceBlockage(FIModel& fi_model, idb::IdbInstance* idb_instance)
{
  if (idb_instance == nullptr || idb_instance->get_cell_master() == nullptr || idb_instance->is_unplaced()
      || idb_instance->get_status() == idb::IdbPlacementStatus::kNone) {
    return;
  }
  idb::IdbRect* idb_rect = idb_instance->get_bounding_box();
  if (idb_rect == nullptr || idb_rect->get_width() <= 0 || idb_rect->get_height() <= 0) {
    idb_instance->set_bounding_box();
    idb_rect = idb_instance->get_bounding_box();
  }
  addRectBlockage(fi_model, idb_rect);
  if (idb_rect != nullptr) {
    if (idb::IdbHalo* halo = idb_instance->get_halo()) {
      const int32_t ext_l = std::max(0, halo->get_extend_lef());
      const int32_t ext_b = std::max(0, halo->get_extend_bottom());
      const int32_t ext_r = std::max(0, halo->get_extend_right());
      const int32_t ext_t = std::max(0, halo->get_extend_top());
      addRectBlockage(fi_model, idb_rect->get_low_x() - ext_l, idb_rect->get_low_y() - ext_b,
                      idb_rect->get_high_x() + ext_r, idb_rect->get_high_y() + ext_t);
    }
  }
}

void FillerInserter::addPlacementBlockage(FIModel& fi_model, idb::IdbDesign* idb_design)
{
  if (idb_design == nullptr || idb_design->get_blockage_list() == nullptr) {
    return;
  }
  for (idb::IdbBlockage* idb_blockage : idb_design->get_blockage_list()->get_blockage_list()) {
    if (idb_blockage == nullptr || !idb_blockage->is_palcement_blockage()) {
      continue;
    }
    for (idb::IdbRect* idb_rect : idb_blockage->get_rect_list()) {
      addRectBlockage(fi_model, idb_rect);
    }
  }
}

void FillerInserter::addFenceRegionBlockage(FIModel& fi_model, idb::IdbDesign* idb_design)
{
  if (idb_design == nullptr || idb_design->get_region_list() == nullptr) {
    return;
  }
  for (idb::IdbRegion* region : idb_design->get_region_list()->get_region_list()) {
    if (region == nullptr || region->get_type() != idb::IdbRegionType::kFence) {
      continue;
    }
    for (idb::IdbRect* rect : region->get_boundary()) {
      addRectBlockage(fi_model, rect);
    }
  }
}

void FillerInserter::addRectBlockage(FIModel& fi_model, idb::IdbRect* idb_rect)
{
  if (idb_rect == nullptr) {
    return;
  }
  addRectBlockage(fi_model, idb_rect->get_low_x(), idb_rect->get_low_y(), idb_rect->get_high_x(), idb_rect->get_high_y());
}

void FillerInserter::addRectBlockage(FIModel& fi_model, int32_t ll_x, int32_t ll_y, int32_t ur_x, int32_t ur_y)
{
  if (ur_x <= ll_x || ur_y <= ll_y) {
    return;
  }
  auto& row_list = fi_model.get_row_list();
  const auto& y_bands = fi_model.get_row_y_band_list();
  if (y_bands.empty()) {
    return;
  }
  const int64_t min_origin_y = static_cast<int64_t>(ll_y) - static_cast<int64_t>(fi_model.get_max_row_height());
  auto band_it = std::upper_bound(y_bands.begin(), y_bands.end(), min_origin_y,
                                  [](int64_t threshold, const FIRowYBand& band) { return threshold < band.origin_y; });
  for (; band_it != y_bands.end() && band_it->origin_y < ur_y; ++band_it) {
    if (band_it->max_end_y <= ll_y) {
      continue;
    }
    size_t row_idx = band_it->begin_idx;
    if (band_it->disjoint_x && band_it->end_idx - band_it->begin_idx > 4) {
      auto row_it = std::upper_bound(row_list.begin() + static_cast<std::ptrdiff_t>(band_it->begin_idx),
                                     row_list.begin() + static_cast<std::ptrdiff_t>(band_it->end_idx), ll_x,
                                     [](int32_t query_ll_x, const FIRow& row) { return query_ll_x < row.get_end_x(); });
      row_idx = static_cast<size_t>(row_it - row_list.begin());
    }
    for (; row_idx < band_it->end_idx; ++row_idx) {
      FIRow& fi_row = row_list[row_idx];
      if (fi_row.get_origin_x() >= ur_x) {
        break;
      }
      if (ur_y <= fi_row.get_origin_y() || ll_y >= fi_row.get_end_y()) {
        continue;
      }
      int32_t clipped_ll_x = std::max(ll_x, fi_row.get_origin_x());
      int32_t clipped_ur_x = std::min(ur_x, fi_row.get_end_x());
      if (clipped_ur_x <= clipped_ll_x) {
        continue;
      }
      int32_t begin_site_idx = (clipped_ll_x - fi_row.get_origin_x()) / fi_row.get_site_width();
      int32_t end_site_idx = getCeilDiv(clipped_ur_x - fi_row.get_origin_x(), fi_row.get_site_width()) - 1;
      fi_row.blockSiteRange(begin_site_idx, end_site_idx);
    }
  }
}

void FillerInserter::buildAvailableSegmentList(FIModel& fi_model)
{
  for (FIRow& fi_row : fi_model.get_row_list()) {
    fi_row.buildAvailableSegmentList();
  }
}

void FillerInserter::addFillerCell(FIModel& fi_model, idb::IdbDesign* idb_design)
{
  const FillerPGSpecialNets pg_nets = findFillerPGSpecialNets(idb_design);
  const bool has_special_nets = idb_design != nullptr && idb_design->get_special_net_list() != nullptr
                                && idb_design->get_special_net_list()->get_num() > 0;

  bool has_any_metal_master = false;
  for (const FIMaster& fm : fi_model.get_filler_master_list()) {
    if (fm.has_interior_geometry()) {
      has_any_metal_master = true;
      break;
    }
  }

  std::unique_ptr<FillerDrcChecker> drc_checker;
  if (has_any_metal_master) {
    drc_checker = std::make_unique<FillerDrcChecker>();
    drc_checker->init(idb_design, dmInst->get_idb_layout(), pg_nets, fi_model.get_filler_master_list());
  }

  std::map<idb::IdbSpecialNet*, std::vector<idb::IdbPin*>> pending_pg_pins;
  auto collectPGPins = [&](idb::IdbInstance* inst) {
    if (!has_special_nets || inst == nullptr || inst->get_pin_list() == nullptr) {
      return;
    }
    for (idb::IdbPin* pin : inst->get_pin_list()->get_pin_list()) {
      if (pin == nullptr || pin->get_term() == nullptr || pin->get_special_net() != nullptr) {
        continue;
      }
      if (idb::IdbSpecialNet* sn = resolveFillerPGSpecialNet(idb_design, pin->get_term(), pg_nets)) {
        pending_pg_pins[sn].push_back(pin);
      }
    }
  };

  auto createFillerInstance = [&](FIRow& fi_row, FIMaster& fi_master, int32_t begin_site_idx) -> idb::IdbInstance* {
    if (idb_design == nullptr || fi_master.get_master() == nullptr) {
      MJLOG.error(Loc::current(), "Cannot create filler instance because design or master is null!");
    }
    const int32_t inst_x = fi_row.get_origin_x() + begin_site_idx * fi_row.get_site_width();
    const int32_t inst_y = fi_row.get_origin_y();
    const idb::IdbOrient inst_orient = normalizeOrient(fi_row.get_orient());
    const std::string inst_name =
        idb_design->makeUniqueInstanceName(MJUTIL.getString(fi_master.get_name(), "_", fi_master.get_inserted_num()));
    idb::IdbInstance* idb_instance =
        idb_design->createInstance(inst_name, fi_master.get_name(), idb::IdbInstanceType::kDist,
                                   idb::IdbPlacementStatus::kPlaced, inst_orient, inst_x, inst_y,
                                   idb::IdbCreatePolicy::kErrorIfExists);
    if (idb_instance == nullptr) {
      MJLOG.error(Loc::current(), "Create filler instance failed: ", inst_name);
    }
    fi_master.addInsertedNum();
    fi_model.addInsertedFillerNum();
    fi_model.stats().inserted_area_dbu2 +=
        static_cast<double>(fi_master.get_master()->get_width()) * fi_master.get_master()->get_height();
    collectPGPins(idb_instance);
    if (drc_checker != nullptr && fi_master.has_interior_geometry()) {
      drc_checker->commitPlacedMaster(fi_master, inst_x, inst_y, inst_orient);
    }
    return idb_instance;
  };

  constexpr size_t kMaxFillerFrames = 12;
  const bool replay_on = ecc::replay::enabled();
  const bool overlapping_rows = fi_model.has_overlapping_rows();
  const size_t total_rows = fi_model.get_row_list().size();
  const size_t rows_per_frame = std::max<size_t>(1, (total_rows + kMaxFillerFrames - 1) / kMaxFillerFrames);
  size_t first = replay_on ? idb_design->get_instance_list()->get_instance_list().size() : 0;

  std::vector<std::pair<size_t, int32_t>> row_masters;
  for (size_t row = 0; row < total_rows; ++row) {
    auto& fi_row = fi_model.get_row_list()[row];
    if (overlapping_rows) {
      fi_row.buildAvailableSegmentList();
    }
    const idb::IdbOrient row_orient = normalizeOrient(fi_row.get_orient());
    row_masters.clear();
    const auto& all_masters = fi_model.get_filler_master_list();
    for (size_t mi = 0; mi < all_masters.size(); ++mi) {
      const FIMaster& fm = all_masters[mi];
      if (fm.get_height() != fi_row.get_row_height()) {
        continue;
      }
      if (!fm.get_site_name().empty() && fm.get_site_name() != fi_row.get_site_name()) {
        continue;
      }
      if (fm.get_width() <= 0 || fm.get_width() % fi_row.get_site_width() != 0) {
        continue;
      }
      if (!macroSupportsOrient(fm.get_master(), row_orient)) {
        continue;
      }
      row_masters.emplace_back(mi, fm.get_width() / fi_row.get_site_width());
    }

    for (FISegment& fi_segment : fi_row.get_available_segment_list()) {
      int32_t left_site_idx = fi_segment.get_begin_site_idx();
      const int32_t right_site_idx = fi_segment.get_end_site_idx();
      int32_t drc_skipped_run = 0;
      while (right_site_idx - left_site_idx + 1 >= fi_model.get_min_filler_site_count()) {
        const int32_t free_site_count = right_site_idx - left_site_idx + 1;
        bool added = false;
        bool blocked_by_drc = false;
        for (const auto& [mi, filler_site_count] : row_masters) {
          FIMaster& fi_master = fi_model.get_filler_master_list()[mi];
          const int32_t remain_site_count = free_site_count - filler_site_count;
          if (filler_site_count <= 0 || remain_site_count < 0) {
            continue;
          }
          if (remain_site_count < fi_model.get_min_filler_site_count() && remain_site_count != 0) {
            continue;
          }
          const int32_t inst_x = fi_row.get_origin_x() + left_site_idx * fi_row.get_site_width();
          const int32_t inst_y = fi_row.get_origin_y();
          if (fi_master.has_interior_geometry() && drc_checker != nullptr
              && !drc_checker->isPlacementClear(fi_master, inst_x, inst_y, row_orient)) {
            blocked_by_drc = true;
            continue;
          }
          createFillerInstance(fi_row, fi_master, left_site_idx);
          if (overlapping_rows) {
            addRectBlockage(fi_model, inst_x, inst_y, inst_x + fi_master.get_width(), inst_y + fi_master.get_height());
          }
          if (drc_skipped_run > 0) {
            fi_model.stats().short_gaps += drc_skipped_run < fi_model.get_min_filler_site_count();
            drc_skipped_run = 0;
          }
          left_site_idx += filler_site_count;
          added = true;
          break;
        }
        if (!added) {
          if (blocked_by_drc) {
            ++left_site_idx;
            ++fi_model.stats().unfilled_sites;
            ++drc_skipped_run;
            continue;
          }
          break;
        }
      }
      const auto remaining = std::max<int32_t>(0, right_site_idx - left_site_idx + 1);
      if (remaining > 0) {
        fi_model.stats().unfilled_sites += remaining;
      }
      const int32_t tail_unfilled = drc_skipped_run + remaining;
      if (tail_unfilled > 0) {
        fi_model.stats().short_gaps += tail_unfilled < fi_model.get_min_filler_site_count();
      }
    }

    if (replay_on && ((row + 1) % rows_per_frame == 0 || row + 1 == total_rows)) {
      ecc::replay::guarded([&] {
        auto objects = nlohmann::json::object();
        const auto& instances = idb_design->get_instance_list()->get_instance_list();
        for (; first < instances.size(); ++first) {
          auto object = ecc::replay::instance(*instances[first]);
          if (object.at("pins").empty())
            object.erase("pins");
          objects["inst:" + instances[first]->get_name()] = std::move(object);
        }
        if (!objects.empty())
          ecc::replay::sample("filler_row", "run filler", std::move(objects), "patch", "native_committed");
      });
    }
  }

  for (const auto& [snet, pins] : pending_pg_pins) {
    if (snet != nullptr && !pins.empty()) {
      idb_design->connectPinsToSpecialNet(pins, snet);
    }
  }
}

int32_t FillerInserter::getCeilDiv(int32_t dividend, int32_t divisor)
{
  if (divisor <= 0) {
    MJLOG.error(Loc::current(), "The divisor must be greater than 0!");
  }
  return dividend <= 0 ? 0 : (dividend + divisor - 1) / divisor;
}

FillerInserter* FillerInserter::_fi_instance = nullptr;

}  // namespace imj
