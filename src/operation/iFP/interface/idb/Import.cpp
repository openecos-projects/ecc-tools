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

#include <fnmatch.h>

#include <algorithm>
#include <boost/polygon/polygon.hpp>
#include <fstream>
#include <set>

#include "Config.hpp"
#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "IOPadSource.hpp"
#include "IdbArea.h"
#include "IdbBlockages.h"
#include "IdbHalo.h"
#include "IdbNet.h"
#include "IdbObs.h"
#include "IdbOrientTransform.h"
#include "IdbPins.h"
#include "IdbRegularWire.h"
#include "IdbSite.h"
#include "IdbSpecialNet.h"
#include "IdbSpecialWire.h"
#include "IdbTerm.h"
#include "IdbUnits.h"
#include "IdbViaMaster.h"
#include "IdbVias.h"
#include "Logger.hpp"
#include "PGNetValidation.hpp"
#include "idm.h"
#include "json.hpp"

namespace ifp {

namespace {

void appendCutBlockage(idb::IdbRoutingBlockage& blockage, std::vector<PGDesignCutObstacle>& obstacles)
{
  auto* layer = blockage.get_layer();
  if (layer == nullptr || !layer->is_cut()) {
    return;
  }
  namespace gtl = boost::polygon;
  using namespace boost::polygon::operators;
  using Rect = gtl::rectangle_data<int32_t>;
  using RectSet = gtl::polygon_90_set_data<int32_t>;
  auto add_rects = [](RectSet& region, const auto& rects) {
    for (const auto* rect : rects) {
      if (rect != nullptr) {
        region += Rect(rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y());
      }
    }
  };
  RectSet blocked;
  add_rects(blocked, blockage.get_rect_list());
  if (auto* instance = blockage.get_instance()) {
    // iDRC clips component blockages by same-layer port boxes. Its via
    // enclosure boxes only apply to routing layers.
    RectSet pins;
    for (auto* pin : instance->get_pin_list()->get_pin_list()) {
      for (auto* port : pin->get_port_box_list()) {
        if (port != nullptr && port->get_layer() == layer) {
          add_rects(pins, port->get_rect_list());
        }
      }
    }
    blocked -= pins;
  }
  std::vector<Rect> pieces;
  gtl::get_max_rectangles(pieces, blocked);
  for (const auto& rect : pieces) {
    obstacles.push_back({layer->get_name(), {}, {gtl::xl(rect), gtl::yl(rect), gtl::xh(rect), gtl::yh(rect)}, std::max(0, blockage.get_min_spacing())});
  }
}

bool isClockTerm(const idb::IdbTerm& term)
{
  return term.get_type() == idb::IdbConnectType::kClock;
}

IOPinDirection pinDirection(const idb::IdbTerm& term)
{
  using Direction = idb::IdbConnectDirection;
  switch (term.get_direction()) {
    case Direction::kInput:
      return IOPinDirection::kInput;
    case Direction::kOutput:
      return IOPinDirection::kOutput;
    case Direction::kOutputTriState:
      return IOPinDirection::kOutputTriState;
    case Direction::kInOut:
      return IOPinDirection::kInOut;
    case Direction::kFeedThru:
      return IOPinDirection::kFeedThru;
    default:
      return IOPinDirection::kNone;
  }
}

bool isConfiguredSupply(const Config& config, const std::string& name)
{
  return !name.empty()
         && (name == config.core_power_net || name == config.core_ground_net
             || std::any_of(config.pg_connect_list.begin(), config.pg_connect_list.end(),
                            [&](const PGGlobalConnect& rule) { return rule.get_net_name() == name; }));
}

bool isSupplyNet(const idb::IdbSpecialNet& net, const Config& config)
{
  return net.get_connect_type() == idb::IdbConnectType::kPower || net.get_connect_type() == idb::IdbConnectType::kGround
         || isConfiguredSupply(config, net.get_net_name());
}

bool isCornerMaster(idb::IdbCellMaster& master)
{
  const auto* site = master.get_site();
  const auto type = master.get_type();
  using MasterType = idb::CellMasterType;
  return (site != nullptr && site->get_site_class() == idb::IdbSiteClass::kCorner)
         || (type >= MasterType::kEndcapTopLeft && type <= MasterType::kEndcapBottomRight);
}

bool isUtilizationCell(const idb::IdbInstance& instance, const std::string& io_corner)
{
  // IDB exposes these read-only queries only on non-const instances.
  auto& inst = const_cast<idb::IdbInstance&>(instance);
  auto* master = inst.get_cell_master();
  using Type = idb::CellMasterType;
  if (inst.is_physical() || !master || master->is_pad() || master->is_cover() || master->is_ring() || master->is_endcap() || master->is_core_filler()
      || master->get_type() == Type::kCoreWelltap || master->get_type() == Type::kCoreAntenaCell || isCornerMaster(*master)
      || (!io_corner.empty() && master->get_name() == io_corner)) {
    return false;
  }
  if (master->get_type() != Type::kCore || master->get_term_num() == 0) {
    return true;
  }
  for (auto* term : master->get_term_list()) {
    if (!term->is_power() && !term->is_ground()) {
      return true;
    }
  }
  return false;
}

// Without a definition, only infer an unambiguous single-terminal pad for a
// configured core supply. Multi-terminal pads need an explicit package role.
void discoverPowerPads(Config& config)
{
  std::set<std::string> supplies;
  auto members = nlohmann::json::array();
  for (auto* master : dmInst->get_idb_layout()->get_cell_master_list()->get_cell_master()) {
    if (!master || !master->is_pad() || master->is_pad_filler() || isCornerMaster(*master) || master->get_term_num() != 1) {
      continue;
    }
    auto* pin = master->get_term_list().front();
    if (!pin || !(pin->is_power() || pin->is_ground())) {
      continue;
    }
    const auto& net = pin->is_power() ? config.core_power_net : config.core_ground_net;
    if (net.empty() || net != pin->get_name()) {
      continue;
    }
    if (!supplies.insert(net).second) {
      FPLOG.errorWithCode(Logger::kInfeasible, Loc::current(), "Multiple pad masters match supply '", net, "'. Specify io_placer.io_cell.definition.");
    }
    members.push_back({{"master", master->get_name()}, {"pin", pin->get_name()}, {"net_pattern", {net}}});
  }
  if (!members.empty()) {
    config.io_cell_definition["power_members"] = std::move(members);
  }
}

std::string configuredIOCorner(const Config& config)
{
  if (config.io_placer_mode != IOPlacerMode::kIOCell || !hasIOCellDefinition(config)) {
    return {};
  }
  const auto definition = resolveIOCellDefinitionJson(config);
  return definition.value("corner", nlohmann::json::object()).value("master", "");
}

}  // namespace

void FPInterface::input(std::map<std::string, std::any>& config_map)
{
  wrapConfig(config_map);
  auto& config = FPDM.getConfig();
  const int32_t dbu = checkedMicronDBU();
  auto* design = dmInst->get_idb_design();
  auto* instances = design ? design->get_instance_list() : nullptr;
  if (config.io_placer_mode == IOPlacerMode::kIOPin && instances) {
    for (auto* inst : instances->get_instance_list()) {
      auto* master = inst ? inst->get_cell_master() : nullptr;
      if (!master || inst->is_physical() || (inst->has_placed() && !inst->is_unplaced())
          || !(master->is_pad() || master->is_pad_filler() || isCornerMaster(*master))) {
        continue;
      }
      if (config.io_placer_mode_auto && config.io_cell_configured && !hasIOCellDefinition(config)) {
        discoverPowerPads(config);
      }
      if (!config.io_placer_mode_auto || !hasIOCellDefinition(config)) {
        FPLOG.errorWithCode(Logger::kInfeasible, Loc::current(), "Netlist contains unplaced CLASS PAD instance '", inst->get_name(),
                            "' while io_placer.mode resolved to io_pin. Configure io_placer.io_cell and select auto or io_cell.");
      }
      config.io_placer_mode = IOPlacerMode::kIOCell;
      break;
    }
  }
  validateMicronRanges(dbu);
  wrapDatabase();
  if (config.io_placer_mode == IOPlacerMode::kIOCell) {
    auto ensure_supply = [&](const std::string& name, idb::IdbConnectType type) {
      if (name.empty() || design->get_net_list()->find_net(name) != nullptr || design->get_special_net_list()->find_net(name) != nullptr) {
        return;
      }
      if (design->createOrFindNet(name, type) == nullptr) {
        FPLOG.error(Loc::current(), "Cannot create IO supply net '", name, "'.");
      }
      auto& net = FPDM.getDatabase().get_net_list().emplace_back();
      net.set_name(name);
      net.set_pdn(true);
      net.set_power(type == idb::IdbConnectType::kPower);
      net.set_ground(type == idb::IdbConnectType::kGround);
      net.set_pin_num(0);
      FPLOG.info(Loc::current(), "Created missing IO supply net '", name, "'.");
    };
    auto pattern_matches = [](const std::string& pattern, const std::string& value) {
      return pattern == "*" || fnmatch(pattern.c_str(), value.c_str(), 0) == 0;
    };
    const auto& db = FPDM.getDatabase();
    const auto& masters = db.get_cell_master_map();
    const std::set<std::string> required_nets(config.pg_required_net_list.begin(), config.pg_required_net_list.end());
    auto rule_has_target = [&](const PGGlobalConnect& rule) {
      if ((rule.get_instance_pattern() == "*" && rule.get_master_pattern() == "*") || required_nets.contains(rule.get_net_name())) {
        return true;
      }
      for (const Instance& instance : db.get_instance_list()) {
        if (instance.is_delete_instance() || !pattern_matches(rule.get_instance_pattern(), instance.get_name())
            || !pattern_matches(rule.get_master_pattern(), instance.get_master_name())) {
          continue;
        }
        if (const auto it = masters.find(instance.get_master_name()); it != masters.end()) {
          if (it->second.get_pg_pin_types().contains(rule.get_pin_name())) {
            return true;
          }
        } else {
          for (const auto& shape : instance.get_pin_shape_list()) {
            if (shape.get_pin_name() == rule.get_pin_name()) {
              return true;
            }
          }
        }
      }
      return false;
    };
    for (const PGGlobalConnect& rule : config.pg_connect_list) {
      if (rule_has_target(rule)) {
        ensure_supply(rule.get_net_name(), rule.get_net_type() == PGNetType::kPower ? idb::IdbConnectType::kPower : idb::IdbConnectType::kGround);
      }
    }
    ensure_supply(config.core_power_net, idb::IdbConnectType::kPower);
    ensure_supply(config.core_ground_net, idb::IdbConnectType::kGround);
  }
}

void FPInterface::wrapDatabase()
{
  clearPGViaCaches();
  FPDM.getDatabase().get_instance_rename_map().clear();
  FPDM.getDatabase().get_macro_routing_blockage_list().clear();
  wrapMicronDBU();
  wrapDBInfo();
  wrapManufactureGrid();
  wrapCellArea();
  wrapSiteMap();
  wrapCellMasterMap();
  wrapRoutingLayerList();
  wrapInstanceList();
  inputMacroPlacement(FPDM.getConfig().input_macro_path);
  wrapNetList();
  wrapIOPinList();
}

void FPInterface::wrapDBInfo()
{
  auto& database = FPDM.getDatabase();
  database.set_design_name(dmInst->get_idb_design()->get_design_name());
  auto* layout = dmInst->get_idb_layout();
  auto* die = layout->get_die();
  if (!die->get_points().empty()) {
    database.get_die().set_rect(die->get_llx(), die->get_lly(), die->get_urx(), die->get_ury());
    const auto* core = layout->get_core()->get_bounding_box();
    database.get_core().set_rect(core->get_low_x(), core->get_low_y(), core->get_high_x(), core->get_high_y());
    database.get_core().set_core_site_name(FPDM.getConfig().die_site_name);
  }
  auto& rows = database.get_row_list();
  rows.clear();
  database.get_new_row_list().clear();
  for (auto* source : layout->get_rows()->get_row_list()) {
    const auto* box = source->get_bounding_box();
    if (box && source->get_site() && source->get_site()->is_core_site()) {
      auto& row = rows.emplace_back();
      row.set_name(source->get_name());
      row.set_site_name(source->get_site()->get_name());
      row.set_site_origin_x(box->get_low_x());
      row.set_y(box->get_low_y());
      row.set_orient(wrapPlacementOrientation(source->get_orient()));
      row.set_rect(box->get_low_x(), box->get_low_y(), box->get_high_x(), box->get_high_y());
    }
  }
}

int32_t FPInterface::checkedMicronDBU()
{
  auto* design = dmInst->get_idb_design();
  auto* layout = dmInst->get_idb_layout();
  const auto* def_units = design != nullptr ? design->get_units() : nullptr;
  const auto* lef_units = layout != nullptr ? layout->get_units() : nullptr;
  if (def_units == nullptr || lef_units == nullptr || def_units->get_micron_dbu() <= 0 || lef_units->get_micron_dbu() <= 0) {
    FPLOG.error(Loc::current(), "Both LEF and DEF must define positive micron DBU values.");
  }
  if (def_units->get_micron_dbu() != lef_units->get_micron_dbu()) {
    FPLOG.error(Loc::current(), "LEF micron DBU ", lef_units->get_micron_dbu(), " differs from DEF micron DBU ", def_units->get_micron_dbu(), ".");
  }
  return def_units->get_micron_dbu();
}

void FPInterface::wrapMicronDBU()
{
  FPDM.getDatabase().set_micron_dbu(checkedMicronDBU());
}

void FPInterface::wrapManufactureGrid()
{
  FPDM.getDatabase().set_manufacture_grid(dmInst->get_idb_layout()->get_munufacture_grid());
}

void FPInterface::wrapCellArea()
{
  const auto io_corner = configuredIOCorner(FPDM.getConfig());
  uint64_t area = 0;
  for (auto* instance : dmInst->get_idb_design()->get_instance_list()->get_instance_list()) {
    if (isUtilizationCell(*instance, io_corner)) {
      area += idb::masterArea(instance->get_cell_master());
    }
  }
  FPDM.getDatabase().set_cell_area(idb::areaMicrons(area, FPDM.getDatabase().get_micron_dbu()));
}

void FPInterface::wrapSiteMap()
{
  std::map<std::string, Site>& site_map = FPDM.getDatabase().get_site_map();
  site_map.clear();
  for (idb::IdbSite* idb_site : dmInst->get_idb_layout()->get_sites()->get_site_list()) {
    Site site;
    site.set_name(idb_site->get_name());
    site.set_width(idb_site->get_width());
    site.set_height(idb_site->get_height());
    switch (idb_site->get_site_class()) {
      case idb::IdbSiteClass::kCore:
        site.set_site_class(SiteClass::kCore);
        break;
      case idb::IdbSiteClass::kPad:
        site.set_site_class(SiteClass::kPad);
        break;
      case idb::IdbSiteClass::kCorner:
        site.set_site_class(SiteClass::kCorner);
        break;
      default:
        break;
    }
    const auto symmetry = idb_site->get_symmetry();
    site.set_symmetry(symmetry == idb::IdbSymmetry::kX, symmetry == idb::IdbSymmetry::kY, symmetry == idb::IdbSymmetry::kR90);
    site_map[site.get_name()] = site;
  }
}

void FPInterface::wrapCellMasterMap()
{
  std::map<std::string, CellMaster>& cell_master_map = FPDM.getDatabase().get_cell_master_map();
  cell_master_map.clear();
  const auto io_corner = configuredIOCorner(FPDM.getConfig());
  for (idb::IdbCellMaster* idb_cell_master : dmInst->get_idb_layout()->get_cell_master_list()->get_cell_master()) {
    CellMaster cell_master;
    cell_master.set_name(idb_cell_master->get_name());
    cell_master.set_width(idb_cell_master->get_width());
    cell_master.set_height(idb_cell_master->get_height());
    cell_master.set_origin_x(idb_cell_master->get_origin_x());
    cell_master.set_origin_y(idb_cell_master->get_origin_y());
    cell_master.set_pad(idb_cell_master->is_pad());
    cell_master.set_block(idb_cell_master->is_block());
    cell_master.set_symmetry_x(idb_cell_master->is_symmetry_x());
    cell_master.set_symmetry_y(idb_cell_master->is_symmetry_y());
    cell_master.set_symmetry_r90(idb_cell_master->is_symmetry_R90());
    if (auto* site = idb_cell_master->get_site()) {
      cell_master.set_site_name(site->get_name());
    }
    cell_master.set_pad_filler(idb_cell_master->is_pad_filler());
    cell_master.set_spacer(idb_cell_master->is_spacer());
    cell_master.set_corner(isCornerMaster(*idb_cell_master) || idb_cell_master->get_name() == io_corner);
    for (idb::IdbTerm* term : idb_cell_master->get_term_list()) {
      const bool pg = term->is_power() || term->is_ground();
      cell_master.set_sequential(cell_master.get_sequential() || (isClockTerm(*term) && term->get_direction() == idb::IdbConnectDirection::kInput));
      cell_master.get_pin_directions()[term->get_name()] = pinDirection(*term);
      double center_x = 0.0;
      double center_y = 0.0;
      int32_t rectangles = 0;
      if (pg) {
        cell_master.get_pg_pin_types()[term->get_name()] = term->is_power() ? PGNetType::kPower : PGNetType::kGround;
      } else {
        cell_master.set_signal_pin_count(cell_master.get_signal_pin_count() + 1);
      }
      int32_t port_idx = 0;
      for (idb::IdbPort* port : term->get_port_list()) {
        if (port == nullptr) {
          ++port_idx;
          continue;
        }
        auto import_shape = [&](idb::IdbLayerShape* shape, const idb::IdbCoordinate<int32_t>* via_center = nullptr) {
          auto* layer = shape != nullptr ? shape->get_layer() : nullptr;
          if (layer == nullptr || (!layer->is_cut() && (via_center != nullptr || !layer->is_routing()))) {
            return;
          }
          for (idb::IdbRect* rect : shape->get_rect_list()) {
            if (rect == nullptr) {
              continue;
            }
            InstancePinShape pin_shape;
            pin_shape.set_pin_name(term->get_name());
            pin_shape.set_layer_name(layer->get_name());
            pin_shape.set_port_idx(port_idx);
            pin_shape.set_core_port(port->get_port_class() == idb::IdbPortClass::kCore);
            pin_shape.set_rect(rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y());
            if (via_center != nullptr) {
              cell_master.get_pin_via_cuts().push_back({via_center->get_x(), via_center->get_y(), pin_shape});
              continue;
            }
            if (layer->is_cut()) {
              cell_master.get_pin_cut_shapes().push_back(pin_shape);
              continue;
            }
            (pg ? cell_master.get_pg_pin_shapes() : cell_master.get_obstruction_shapes()).push_back(pin_shape);
            if (!pg) {
              cell_master.get_signal_pin_shapes().push_back(pin_shape);
              center_x += 0.5 * rect->get_low_x() + 0.5 * rect->get_high_x();
              center_y += 0.5 * rect->get_low_y() + 0.5 * rect->get_high_y();
              ++rectangles;
            }
          }
        };
        for (auto* shape : port->get_layer_shape()) {
          import_shape(shape);
        }
        for (auto* via : port->get_via_list()) {
          auto* master = via != nullptr ? via->peek_instance() : nullptr;
          if (master != nullptr && via->get_coordinate() != nullptr) {
            import_shape(master->get_cut_layer_shape(), via->get_coordinate());
          }
        }
        ++port_idx;
      }
      if (rectangles > 0) {
        cell_master.get_pin_centers_dbu()[term->get_name()] = {center_x / rectangles, center_y / rectangles};
      }
    }
    // IDB OBS rectangles are already normalized to the pin frame.
    auto* property = idb_cell_master->get_macro_property();
    for (auto* obs : idb_cell_master->get_obs_list()) {
      if (obs == nullptr) {
        continue;
      }
      for (auto* obs_layer : obs->get_obs_layer_list()) {
        auto* shape = obs_layer != nullptr ? obs_layer->get_shape() : nullptr;
        if (shape == nullptr || shape->get_layer() == nullptr) {
          continue;
        }
        auto* layer = shape->get_layer();
        if (!layer->is_routing() && !layer->is_cut()) {
          continue;
        }
        auto* spacing = property != nullptr ? property->find_obs_spacing(layer) : nullptr;
        for (auto* rect : shape->get_rect_list()) {
          if (rect == nullptr) {
            continue;
          }
          InstancePinShape obstruction;
          obstruction.set_layer_name(layer->get_name());
          obstruction.set_obs_spacing(spacing != nullptr ? std::max(0, spacing->get_min_spacing()) : 0);
          obstruction.set_rect(rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y());
          if (layer->is_cut()) {
            cell_master.get_cut_obstruction_shapes().push_back(obstruction);
          } else {
            cell_master.get_obstruction_shapes().push_back(obstruction);
            cell_master.get_obs_only_shapes().push_back(obstruction);
          }
        }
      }
    }
    cell_master_map[cell_master.get_name()] = cell_master;
  }
}

std::vector<InstancePinShape> FPInterface::getPlacedShapes(const Instance& instance, const std::vector<InstancePinShape>& shapes)
{
  auto placed = shapes;
  idb::IdbCoordinate<int32_t> origin(instance.get_x(), instance.get_y());
  idb::IdbOrientTransform transform(unwrapPlacementOrientation(instance.get_orient()), &origin, instance.get_width(), instance.get_height());
  for (auto& shape : placed) {
    idb::IdbRect rect(shape.get_ll_x() + instance.get_x(), shape.get_ll_y() + instance.get_y(), shape.get_ur_x() + instance.get_x(),
                      shape.get_ur_y() + instance.get_y());
    transform.transformRect(&rect);
    shape.set_rect(rect.get_low_x(), rect.get_low_y(), rect.get_high_x(), rect.get_high_y());
  }
  return placed;
}

void FPInterface::refreshPlacedMacroPinShapes(Instance& instance, bool was_placed)
{
  auto* design = dmInst->get_idb_design();
  auto* idb_instances = design != nullptr ? design->get_instance_list() : nullptr;
  idb::IdbInstance* idb_instance = idb_instances != nullptr ? idb_instances->find_instance(instance.get_name()) : nullptr;
  if (idb_instance != nullptr && idb_instance->get_cell_master() != nullptr) {
    instance.get_pin_shape_list().clear();
    wrapUnplacedMacroPinShapeList(idb_instance, instance);
    instance.set_pin_shape_list(getPlacedShapes(instance, instance.get_pin_shape_list()));
    return;
  }
  if (!was_placed && !instance.get_pin_shape_list().empty()) {
    instance.set_pin_shape_list(getPlacedShapes(instance, instance.get_pin_shape_list()));
  }
}

std::vector<InstancePinShape> FPInterface::getPlacedPinCutShapes(const Instance& instance, const CellMaster& master)
{
  auto placed = getPlacedShapes(instance, master.get_pin_cut_shapes());
  placed.reserve(placed.size() + master.get_pin_via_cuts().size());
  idb::IdbCoordinate<int32_t> origin(instance.get_x(), instance.get_y());
  idb::IdbOrientTransform transform(unwrapPlacementOrientation(instance.get_orient()), &origin, master.get_width(), master.get_height());
  for (const auto& via : master.get_pin_via_cuts()) {
    idb::IdbCoordinate<int32_t> center(instance.get_x() + via.center_x, instance.get_y() + via.center_y);
    transform.transformCoordinate(&center);
    const auto& cut = via.relative_cut;
    placed.emplace_back(cut).set_rect(center.get_x() + cut.get_ll_x(), center.get_y() + cut.get_ll_y(), center.get_x() + cut.get_ur_x(),
                                      center.get_y() + cut.get_ur_y());
  }
  return placed;
}

PlanarCoord FPInterface::transformMasterPoint(const Instance& instance, const CellMaster& master, int32_t local_x, int32_t local_y)
{
  const idb::IdbOrient idb_orient = unwrapPlacementOrientation(instance.get_orient());
  if (idb_orient == idb::IdbOrient::kNone) {
    FPLOG.error(Loc::current(), "Unsupported placement orientation for instance '", instance.get_name(), "'.");
  }
  idb::IdbCoordinate<int32_t> origin(instance.get_x(), instance.get_y());
  idb::IdbOrientTransform transform(idb_orient, &origin, master.get_width(), master.get_height());
  idb::IdbCoordinate<int32_t> point(instance.get_x() + local_x, instance.get_y() + local_y);
  transform.transformCoordinate(&point);
  return PlanarCoord(point.get_x(), point.get_y());
}

std::vector<PGDesignCutObstacle> FPInterface::getDesignCutObstacles(const std::set<std::string>& replaced_special_nets)
{
  std::vector<PGDesignCutObstacle> obstacles;
  auto* design = dmInst->get_idb_design();
  if (design == nullptr) {
    return obstacles;
  }
  for (auto* blockage : design->get_blockage_list()->get_blockage_list()) {
    if (blockage != nullptr && blockage->is_routing_blockage()) {
      appendCutBlockage(*static_cast<idb::IdbRoutingBlockage*>(blockage), obstacles);
    }
  }

  auto append_vias = [&](auto* segment, const std::string& net_name) {
    for (auto* via : segment->get_via_list()) {
      if (via == nullptr || via->peek_instance() == nullptr) {
        continue;
      }
      auto cuts = via->get_cut_layer_shape();
      auto* layer = cuts.get_layer();
      if (layer == nullptr || !layer->is_cut()) {
        continue;
      }
      for (const auto* rect : cuts.get_rect_list()) {
        if (rect != nullptr) {
          obstacles.push_back({layer->get_name(), net_name, {rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y()}});
        }
      }
    }
  };
  for (auto* net : design->get_net_list()->get_net_list()) {
    const auto name = net->get_net_name();
    net->for_each_segment([&](auto* segment) { append_vias(segment, name); });
  }
  for (auto* net : design->get_special_net_list()->get_net_list()) {
    if (replaced_special_nets.contains(net->get_net_name())) {
      continue;
    }
    for (auto* wire : net->get_wire_list()->get_wire_list()) {
      for (auto* segment : wire->get_segment_list()) {
        append_vias(segment, net->get_net_name());
      }
    }
  }
  return obstacles;
}

void FPInterface::wrapRoutingLayerList()
{
  std::vector<RoutingLayer>& routing_layer_list = FPDM.getDatabase().get_routing_layer_list();
  routing_layer_list.clear();
  FPDM.getDatabase().get_new_track_list().clear();
  auto& tracks = FPDM.getDatabase().get_track_list();
  tracks.clear();
  for (idb::IdbLayer* idb_layer : dmInst->get_idb_layout()->get_layers()->get_routing_layers()) {
    idb::IdbLayerRouting* idb_routing_layer = dynamic_cast<idb::IdbLayerRouting*>(idb_layer);
    RoutingLayer routing_layer;
    routing_layer.set_name(idb_routing_layer->get_name());
    routing_layer.set_layer_idx(idb_routing_layer->get_id());
    routing_layer.set_order(idb_routing_layer->get_order());
    routing_layer.set_pitch_x(idb_routing_layer->get_pitch_x());
    routing_layer.set_pitch_y(idb_routing_layer->get_pitch_y());
    routing_layer.set_min_width(idb_routing_layer->get_min_width());
    routing_layer.set_wire_width(idb_routing_layer->get_width() > 0 ? idb_routing_layer->get_width() : idb_routing_layer->get_min_width());
    routing_layer.set_max_width(idb_routing_layer->get_max_width());
    auto positive_finite = [](double value) { return std::isfinite(value) && value > 0.0 ? value : 0.0; };
    routing_layer.set_resistance_per_sq(positive_finite(idb_routing_layer->get_resistance()));
    routing_layer.set_capacitance_per_sq_um(positive_finite(idb_routing_layer->get_capacitance()));
    routing_layer.set_edge_capacitance_per_um(positive_finite(idb_routing_layer->get_edge_capacitance()));
    routing_layer.set_min_area(std::max(idb_routing_layer->get_area(), 0));
    routing_layer.set_prefer_track_offset(idb_routing_layer->get_offset_prefer());
    routing_layer.set_offset_x(idb_routing_layer->get_offset_x());
    routing_layer.set_offset_y(idb_routing_layer->get_offset_y());
    routing_layer.set_spacing(idb_routing_layer->get_spacing(0));
    int32_t io_spacing = std::max(0, routing_layer.get_spacing());
    for (const auto* rule : idb_routing_layer->get_spacing_list()->get_spacing_list()) {
      io_spacing = std::max(io_spacing, rule->get_min_spacing());
      if (rule->get_has_parallel_edge())
        io_spacing = std::max(io_spacing, rule->get_par_space());
    }
    const auto table = idb_routing_layer->get_spacing_table();
    if (table && table->is_parallel()) {
      for (const auto& row : table->get_parallel()->get_spacing_table()) {
        for (const int32_t value : row)
          io_spacing = std::max(io_spacing, value);
      }
    }
    for (const auto& rule : idb_routing_layer->get_lef58_spacing_eol_list()) {
      io_spacing = std::max(io_spacing, rule->get_eol_space());
      if (const auto edge = rule->get_parallel_edge())
        io_spacing = std::max(io_spacing, edge->get_par_space());
      if (const auto ends = rule->get_end_to_end())
        io_spacing = std::max(io_spacing, ends->get_end_to_end_space());
    }
    routing_layer.set_io_spacing(io_spacing);
    int32_t enclosed_area = 0;
    for (const auto& rule : idb_routing_layer->get_min_enclose_area_list()->get_min_area_list()) {
      enclosed_area = std::max(enclosed_area, rule._area);
    }
    routing_layer.set_min_enclosed_area(enclosed_area);
    routing_layer.set_prefer_direction(idb_routing_layer->is_horizontal() ? Direction::kHorizontal : Direction::kVertical);

    idb::IdbTrackGrid* prefer_track_grid = idb_routing_layer->get_prefer_track_grid();
    if (prefer_track_grid != nullptr && prefer_track_grid->get_track() != nullptr) {
      routing_layer.set_prefer_track_pitch(prefer_track_grid->get_track()->get_pitch());
    }
    idb::IdbTrackGrid* nonprefer_track_grid = idb_routing_layer->get_nonprefer_track_grid();
    if (nonprefer_track_grid != nullptr && nonprefer_track_grid->get_track() != nullptr) {
      routing_layer.set_nonprefer_track_pitch(nonprefer_track_grid->get_track()->get_pitch());
    }
    const int preferred = routing_layer.get_prefer_track_pitch();
    const int other = routing_layer.get_nonprefer_track_pitch();
    if (preferred > 0 || other > 0) {
      auto& track = tracks.emplace_back();
      track.set_layer_name(routing_layer.get_name());
      const int horizontal = idb_routing_layer->is_horizontal() ? preferred : other;
      const int vertical = idb_routing_layer->is_horizontal() ? other : preferred;
      track.set_x_pitch(vertical);
      track.set_y_pitch(horizontal);
    }
    routing_layer_list.push_back(routing_layer);
  }
}

void FPInterface::wrapInstanceList()
{
  std::vector<Instance>& instance_list = FPDM.getDatabase().get_instance_list();
  instance_list.clear();
  const auto io_corner = configuredIOCorner(FPDM.getConfig());
  for (idb::IdbInstance* idb_instance : dmInst->get_idb_design()->get_instance_list()->get_instance_list()) {
    Instance instance;
    instance.set_name(idb_instance->get_name());
    instance.set_master_name(idb_instance->get_cell_master()->get_name());
    instance.set_utilization_cell(isUtilizationCell(*idb_instance, io_corner));
    instance.set_from_netlist(!idb_instance->is_physical());
    instance.set_width(idb_instance->get_cell_master()->get_width());
    instance.set_height(idb_instance->get_cell_master()->get_height());
    instance.set_macro(idb_instance->get_cell_master()->is_block());
    instance.set_orient(wrapPlacementOrientation(idb_instance->get_orient()));
    instance.set_fixed(idb_instance->is_fixed());
    instance.set_cover(idb_instance->is_cover());
    instance.set_placed(idb_instance->has_placed() && !idb_instance->is_unplaced());
    if (instance.get_placed()) {
      instance.set_coord(idb_instance->get_coordinate()->get_x(), idb_instance->get_coordinate()->get_y());
      idb_instance->set_bounding_box();
      instance.set_bounding_rect(idb_instance->get_bounding_box()->get_low_x(), idb_instance->get_bounding_box()->get_low_y(),
                                 idb_instance->get_bounding_box()->get_high_x(), idb_instance->get_bounding_box()->get_high_y());
    }

    if (instance.get_macro() && instance.get_placed()) {
      if (idb::IdbHalo* idb_halo = idb_instance->get_halo(); idb_halo != nullptr) {
        const int32_t el = idb_halo->get_extend_lef();
        const int32_t eb = idb_halo->get_extend_bottom();
        const int32_t er = idb_halo->get_extend_right();
        const int32_t et = idb_halo->get_extend_top();
        if (el > 0 || eb > 0 || er > 0 || et > 0) {
          const auto& b = instance.get_bounding_rect();
          instance.set_imported_placement_halo_rect(PlanarRect(b.get_ll_x() - el, b.get_ll_y() - eb, b.get_ur_x() + er, b.get_ur_y() + et));
          instance.set_has_imported_placement_halo(true);
        }
      }
    }

    if (idb_instance->get_cell_master()->is_io_cell()) {
      // IO Cell placement is regenerated by IOCellPlacer. Keep pin shapes in
      // master-local coordinates even when the input DEF already placed it.
      wrapUnplacedMacroPinShapeList(idb_instance, instance);
    } else if (instance.get_macro()) {
      // An external placement file transforms master-local pin shapes after this
      // function. Without one, IDB already owns the absolute placed pin shapes.
      if (FPDM.getConfig().input_macro_path.empty() && instance.get_placed()) {
        wrapPlacedMacroPinShapeList(idb_instance, instance);
      } else {
        wrapUnplacedMacroPinShapeList(idb_instance, instance);
      }
    }
    instance_list.push_back(instance);
  }
}

void FPInterface::wrapMacroPinShapeList(idb::IdbInstance* idb_instance, Instance& instance)
{
  if (idb_instance->has_placed() && !idb_instance->is_unplaced()) {
    wrapPlacedMacroPinShapeList(idb_instance, instance);
  } else {
    wrapUnplacedMacroPinShapeList(idb_instance, instance);
  }
}

void FPInterface::wrapPlacedMacroPinShapeList(idb::IdbInstance* idb_instance, Instance& instance)
{
  for (idb::IdbPin* idb_pin : idb_instance->get_pin_list()->get_pin_list()) {
    idb_pin->set_bounding_box();
    for (idb::IdbLayerShape* idb_layer_shape : idb_pin->get_port_box_list()) {
      for (idb::IdbRect* idb_rect : idb_layer_shape->get_rect_list()) {
        InstancePinShape pin_shape;
        pin_shape.set_pin_name(idb_pin->get_pin_name());
        pin_shape.set_layer_name(idb_layer_shape->get_layer()->get_name());
        pin_shape.set_rect(idb_rect->get_low_x(), idb_rect->get_low_y(), idb_rect->get_high_x(), idb_rect->get_high_y());
        instance.get_pin_shape_list().push_back(pin_shape);
      }
    }
  }
}

void FPInterface::wrapUnplacedMacroPinShapeList(idb::IdbInstance* idb_instance, Instance& instance)
{
  for (idb::IdbTerm* idb_term : idb_instance->get_cell_master()->get_term_list()) {
    for (idb::IdbPort* idb_port : idb_term->get_port_list()) {
      for (idb::IdbLayerShape* idb_layer_shape : idb_port->get_layer_shape()) {
        for (idb::IdbRect* idb_rect : idb_layer_shape->get_rect_list()) {
          InstancePinShape pin_shape;
          pin_shape.set_pin_name(idb_term->get_name());
          pin_shape.set_layer_name(idb_layer_shape->get_layer()->get_name());
          pin_shape.set_rect(idb_rect->get_low_x(), idb_rect->get_low_y(), idb_rect->get_high_x(), idb_rect->get_high_y());
          instance.get_pin_shape_list().push_back(pin_shape);
        }
      }
    }
  }
}

PlacementOrientation FPInterface::wrapPlacementOrientation(idb::IdbOrient idb_orient)
{
  switch (idb_orient) {
    case idb::IdbOrient::kN_R0:
      return PlacementOrientation::kN;
    case idb::IdbOrient::kW_R90:
      return PlacementOrientation::kW;
    case idb::IdbOrient::kS_R180:
      return PlacementOrientation::kS;
    case idb::IdbOrient::kE_R270:
      return PlacementOrientation::kE;
    case idb::IdbOrient::kFN_MY:
      return PlacementOrientation::kFN;
    case idb::IdbOrient::kFE_MY90:
      return PlacementOrientation::kFE;
    case idb::IdbOrient::kFS_MX:
      return PlacementOrientation::kFS;
    case idb::IdbOrient::kFW_MX90:
      return PlacementOrientation::kFW;
    default:
      return PlacementOrientation::kNone;
  }
}

void FPInterface::wrapNetList()
{
  validateConfiguredSupplies(*dmInst->get_idb_design(), FPDM.getConfig());
  auto& database = FPDM.getDatabase();
  std::map<std::string, Instance*> instance_map;
  for (auto& instance : database.get_instance_list()) {
    instance_map.emplace(instance.get_name(), &instance);
  }

  auto append_pins = [&](Net& net, idb::IdbPins* instance_pins, idb::IdbPins* io_pins, std::set<idb::IdbPin*>& seen) {
    const bool supply = net.get_pdn() || isConfiguredSupply(FPDM.getConfig(), net.get_name());
    auto classify = [supply](NetPin& dest, idb::IdbTerm& term) {
      dest.set_direction(pinDirection(term));
      dest.set_is_clock(isClockTerm(term));
      dest.set_is_pdn(supply || term.is_power() || term.is_ground());
    };
    for (auto* pin : instance_pins->get_pin_list()) {
      if (!seen.insert(pin).second) {
        continue;
      }
      const auto& instance = *instance_map.at(pin->get_instance()->get_name());
      NetPin net_pin;
      net_pin.set_instance_name(instance.get_name());
      classify(net_pin, *pin->get_term());
      net_pin.set_pin_name(pin->get_pin_name());
      net_pin.set_offset_x(pin->get_term()->get_average_position().get_x());
      net_pin.set_offset_y(pin->get_term()->get_average_position().get_y());
      if (instance.get_placed()) {
        if (instance.get_macro()) {
          idb::IdbCoordinate<int32_t> origin(instance.get_x(), instance.get_y());
          idb::IdbCoordinate<int32_t> coord(instance.get_x() + net_pin.get_offset_x(), instance.get_y() + net_pin.get_offset_y());
          idb::IdbOrientTransform transform(unwrapPlacementOrientation(instance.get_orient()), &origin, instance.get_width(), instance.get_height());
          transform.transformCoordinate(&coord);
          net_pin.set_coord(coord.get_x(), coord.get_y());
        } else {
          net_pin.set_coord(pin->get_average_coordinate()->get_x(), pin->get_average_coordinate()->get_y());
        }
      }
      net_pin.set_placed(instance.get_placed());
      net.get_net_pin_list().push_back(net_pin);
    }
    for (auto* pin : io_pins->get_pin_list()) {
      if (!seen.insert(pin).second) {
        continue;
      }
      NetPin net_pin;
      net_pin.set_pin_name(pin->get_pin_name());
      net_pin.set_coord(pin->get_average_coordinate()->get_x(), pin->get_average_coordinate()->get_y());
      net_pin.set_placed(pin->get_term()->is_placed());
      net_pin.set_io(true);
      classify(net_pin, *pin->get_term());
      net.get_net_pin_list().push_back(net_pin);
    }
    net.set_pin_num(static_cast<int32_t>(net.get_net_pin_list().size()));
  };

  auto* design = dmInst->get_idb_design();
  auto& nets = database.get_net_list();
  nets.clear();
  auto* special_nets = design->get_special_net_list();
  auto append_supply = [&](Net& net, idb::IdbSpecialNet* supply, std::set<idb::IdbPin*>& seen) {
    using Type = idb::IdbConnectType;
    const auto type = supply->get_connect_type();
    net.set_pdn(true);
    net.set_power(type == Type::kPower || net.get_power());
    net.set_ground(type == Type::kGround || net.get_ground());
    append_pins(net, supply->get_instance_pin_list(), supply->get_io_pins(), seen);
  };

  for (auto* regular : design->get_net_list()->get_net_list()) {
    Net& net = nets.emplace_back();
    net.set_name(regular->get_net_name());
    net.set_clock(regular->is_clock());
    net.set_pdn(regular->is_pdn());
    net.set_power(regular->is_power());
    net.set_ground(regular->is_ground());
    std::set<idb::IdbPin*> seen;
    append_pins(net, regular->get_instance_pin_list(), regular->get_io_pins(), seen);
    if (auto* supply = special_nets->find_net(net.get_name())) {
      // An IdbNet's own special wires never enter the independent PG list.
      validateSupplyName(*design, net.get_name(), supply->get_connect_type());
      if (isSupplyNet(*supply, FPDM.getConfig()))
        append_supply(net, supply, seen);
    }
  }

  for (auto* supply : special_nets->get_net_list()) {
    if (!isSupplyNet(*supply, FPDM.getConfig()) || design->get_net_list()->find_net(supply->get_net_name()) != nullptr) {
      continue;
    }
    Net& net = nets.emplace_back();
    net.set_name(supply->get_net_name());
    std::set<idb::IdbPin*> seen;
    append_supply(net, supply, seen);
  }
}

bool FPInterface::isPGIOPin(idb::IdbPin& pin, const Config& config)
{
  if (auto* term = pin.get_term(); term && (term->is_power() || term->is_ground())) {
    return true;
  }
  if (auto* special = pin.get_special_net(); special && isSupplyNet(*special, config)) {
    return true;
  }
  auto* regular = pin.get_net();
  return regular != nullptr && isConfiguredSupply(config, regular->get_net_name());
}

void FPInterface::wrapIOPinList()
{
  std::vector<IOPin>& io_pin_list = FPDM.getDatabase().get_io_pin_list();
  io_pin_list.clear();
  for (idb::IdbPin* idb_pin : dmInst->get_idb_design()->get_io_pin_list()->get_pin_list()) {
    idb::IdbTerm* idb_term = idb_pin->get_term();
    IOPin io_pin;
    io_pin.set_name(idb_pin->get_pin_name());
    io_pin.set_orient(wrapPlacementOrientation(idb_pin->get_orient()));
    io_pin.set_coord(idb_pin->get_average_coordinate()->get_x(), idb_pin->get_average_coordinate()->get_y());
    io_pin.set_offset(idb_term->get_average_position().get_x(), idb_term->get_average_position().get_y());
    io_pin.set_port_exist(idb_term->is_port_exist());
    io_pin.set_special_net(isPGIOPin(*idb_pin, FPDM.getConfig()));
    io_pin.set_placed(idb_term->is_placed());
    io_pin.set_fixed(idb_term->get_placement_status() == idb::IdbPlacementStatus::kFixed);
    idb_pin->set_bounding_box();
    for (idb::IdbLayerShape* idb_layer_shape : idb_pin->get_port_box_list()) {
      for (idb::IdbRect* idb_rect : idb_layer_shape->get_rect_list()) {
        IOPort io_port;
        io_port.set_layer_name(idb_layer_shape->get_layer()->get_name());
        io_port.set_rect(idb_rect->get_low_x(), idb_rect->get_low_y(), idb_rect->get_high_x(), idb_rect->get_high_y());
        io_pin.get_port_list().push_back(io_port);
      }
    }

    // IOCellPlacer resolves (instance, terminal) bindings from nets directly.
    if (FPDM.getConfig().io_placer_mode != IOPlacerMode::kIOCell && idb_pin->get_net() != nullptr) {
      idb::IdbInstance* idb_instance = dmInst->getIoCellByIoPin(idb_pin);
      if (idb_instance != nullptr) {
        io_pin.set_instance_name(idb_instance->get_name());
      }
    }
    io_pin_list.push_back(io_pin);
  }
}

bool FPInterface::hasExistingPGRouting(const std::string& net_name)
{
  auto* design = dmInst->get_idb_design();
  if (design == nullptr || net_name.empty()) {
    return false;
  }
  if (auto* special_nets = design->get_special_net_list(); special_nets != nullptr) {
    if (auto* special = special_nets->find_net(net_name); special != nullptr && special->get_segment_num() > 0) {
      return true;
    }
  }
  if (auto* regular_nets = design->get_net_list(); regular_nets != nullptr) {
    if (auto* regular = regular_nets->find_net(net_name); regular != nullptr && regular->get_segment_num() > 0) {
      return true;
    }
  }
  return false;
}

std::vector<RetainedObstacle> FPInterface::getRetainedRoutingObstacles(const std::set<std::string>& replaced_special_nets)
{
  std::vector<RetainedObstacle> obstacles;
  auto* design = dmInst->get_idb_design();
  if (design == nullptr) {
    return obstacles;
  }
  auto append_rect = [&](idb::IdbLayer* layer, const std::string& net_name, const idb::IdbRect& rect, int32_t min_spacing = 0) {
    if (layer == nullptr || (!layer->is_routing() && !layer->is_cut())) {
      return;
    }
    if (rect.get_low_x() >= rect.get_high_x() || rect.get_low_y() >= rect.get_high_y()) {
      return;
    }
    obstacles.push_back(
        {layer->get_name(), net_name, rect.get_low_x(), rect.get_low_y(), rect.get_high_x(), rect.get_high_y(), std::max(0, min_spacing), layer->is_cut()});
  };
  auto append_via = [&](idb::IdbVia& via, const std::string& net_name) {
    auto visit_shape = [&](idb::IdbLayerShape shape) {
      auto* layer = shape.get_layer();
      if (layer == nullptr) {
        return;
      }
      for (auto* rect : shape.get_rect_list()) {
        if (rect != nullptr) {
          append_rect(layer, net_name, *rect);
        }
      }
    };
    visit_shape(via.get_bottom_layer_shape());
    visit_shape(via.get_cut_layer_shape());
    visit_shape(via.get_top_layer_shape());
  };
  auto append_special_wires = [&](idb::IdbSpecialWireList* wire_list, const std::string& net_name) {
    if (wire_list == nullptr) {
      return;
    }
    for (auto* wire : wire_list->get_wire_list()) {
      if (wire == nullptr) {
        continue;
      }
      for (auto* segment : wire->segments()) {
        if (segment == nullptr) {
          continue;
        }
        if (auto* layer = segment->get_layer(); layer != nullptr && layer->is_routing()) {
          for (const auto& rect : segment->get_metal_rects()) {
            append_rect(layer, net_name, rect);
          }
        }
        for (auto* placement : segment->get_via_list()) {
          if (placement != nullptr && placement->peek_instance() != nullptr) {
            append_via(*placement, net_name);
          }
        }
      }
    }
  };
  auto append_regular_wires = [&](idb::IdbRegularWireList* wire_list, const std::string& net_name) {
    if (wire_list == nullptr) {
      return;
    }
    for (auto* wire : wire_list->get_wire_list()) {
      if (wire == nullptr || (!wire->is_fixed() && wire->get_wire_statement() != idb::IdbWiringStatement::kCover)) {
        continue;
      }
      for (auto* segment : wire->segments()) {
        if (segment == nullptr) {
          continue;
        }
        if (auto* layer = segment->get_layer(); layer != nullptr && layer->is_routing()) {
          if (segment->is_rect() && segment->get_delta_rect() != nullptr) {
            append_rect(layer, net_name, segment->get_segment_rect());
          }
          segment->for_each_wire_rect([&](size_t, const idb::IdbRect& rect) { append_rect(layer, net_name, rect); });
        }
        for (auto* placement : segment->get_via_list()) {
          if (placement != nullptr && placement->peek_instance() != nullptr) {
            append_via(*placement, net_name);
          }
        }
      }
    }
  };

  if (auto* blockages = design->get_blockage_list(); blockages != nullptr) {
    for (auto* blockage : blockages->get_blockage_list()) {
      auto* route = dynamic_cast<idb::IdbRoutingBlockage*>(blockage);
      if (route == nullptr || route->is_except_pgnet()) {
        continue;
      }
      auto* layer = route->get_layer();
      if (layer == nullptr) {
        continue;
      }
      int32_t spacing = std::max(0, route->get_min_spacing());
      if (route->get_effective_width() > 0 && layer->is_routing()) {
        spacing = std::max(spacing, getRoutingLayerSpacing(layer->get_name(), route->get_effective_width()));
      }
      for (auto* rect : route->get_rect_list()) {
        if (rect != nullptr) {
          append_rect(layer, "", *rect, spacing);
        }
      }
    }
  }
  if (auto* special_nets = design->get_special_net_list(); special_nets != nullptr) {
    for (auto* net : special_nets->get_net_list()) {
      if (net != nullptr && net->get_segment_num() > 0 && !replaced_special_nets.contains(net->get_net_name())) {
        append_special_wires(net->get_wire_list(), net->get_net_name());
      }
    }
  }
  if (auto* regular_nets = design->get_net_list(); regular_nets != nullptr) {
    for (auto* net : regular_nets->get_net_list()) {
      if (net == nullptr) {
        continue;
      }
      const std::string net_name = net->is_pdn() ? net->get_net_name() : "";
      append_regular_wires(net->get_wire_list(), net_name);
      if (net->has_special_wires()) {
        append_special_wires(net->get_special_wire_list(), net_name);
      }
    }
  }
  return obstacles;
}

}  // namespace ifp
