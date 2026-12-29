#include "PlaceDB.h"

#include <algorithm>
#include <boost/polygon/polygon.hpp>
#include <cassert>
#include <chrono>
#include <iostream>
#include <limits>
#include <map>
#include <unordered_map>

#include "IdbDesign.h"
#include "IdbEnum.h"
#include "IdbInstance.h"
#include "IdbLayout.h"
#include "IdbPins.h"
#include "PlaceDBGeometry.h"
#include "idm.h"
#include "utility/logger/Logger.hpp"

namespace python_interface {

namespace {

bool getConnectedPadCoordinate(idb::IdbPin* io_pin, int32_t& x, int32_t& y)
{
  if (io_pin == nullptr || io_pin->get_net() == nullptr) {
    return false;
  }

  for (idb::IdbPin* instance_pin : io_pin->get_net()->get_instance_pin_list()->get_pin_list()) {
    if (instance_pin == nullptr || instance_pin->get_instance() == nullptr || instance_pin->get_pin_name() != "PAD") {
      continue;
    }
    idb::IdbInstance* io_cell = instance_pin->get_instance();
    if (io_cell->get_cell_master() == nullptr || !io_cell->get_cell_master()->is_io_cell()) {
      continue;
    }
    idb::IdbCoordinate<int32_t>* coordinate = instance_pin->get_average_coordinate();
    if (coordinate == nullptr || coordinate->is_negative()) {
      continue;
    }

    x = coordinate->get_x();
    y = coordinate->get_y();
    return true;
  }

  return false;
}

}  // namespace

// Moved from PyPlaceDB::set(); iteration order and arithmetic are unchanged so
// node, pin and net ids stay identical to the Python-era snapshot.
PlaceDB PlaceDB::build(idm::DataManager* db, const PlaceDBOptions& options)
{
  const bool with_sta = options.with_sta;
  const bool include_m2_pg_rail_blockage = options.include_m2_pg_rail_blockage;
  const bool include_m2_pg_rail_density = options.include_m2_pg_rail_density;
  const bool include_clock_nets = options.include_clock_nets;
  PlaceDB out;

  auto phase_started = std::chrono::steady_clock::now();
  auto mark_phase = [&](const char* phase) {
    const auto now = std::chrono::steady_clock::now();
    ECCLOG.info(ecc::Loc::current(), "PyPlaceDB phase ", phase, ", seconds ",
                std::chrono::duration<double>(now - phase_started).count());
    std::cout.flush();
    phase_started = now;
  };
  using namespace idb;
  namespace gtl = boost::polygon;
  using namespace gtl::operators;
  typedef gtl::polygon_90_set_data<coordinate_type> PolygonSet;
  IdbDesign* db_deisgn = db->get_idb_design();
  db_deisgn->m_instID2Name.clear();
  out.num_terminal_NIs = 0;  // IO pins
  out.m2_pg_rail_blockage_rects = 0;
  out.dbu = db_deisgn->get_layout()->get_units()->get_micron_dbu();

  double total_fixed_terminal_area = 0;  // sum of fixed body and synthetic obstacle rectangles
  for (IdbNet* net : db_deisgn->get_net_list()->get_net_list()) {
    if (net->is_clock()) {
      out.clock_net_names.push_back(net->get_net_name());
    }
  }
  // Collect the rectangles used by DreamPlace and the corresponding unioned geometry
  // separately.  Fixed instances retain their body rectangle for pin/write-back
  // identity, while halos and blockages become pin-less synthetic terminals.
  std::vector<gtl::rectangle_data<coordinate_type>> fixed_boxes;
  std::vector<gtl::rectangle_data<coordinate_type>> fixed_body_boxes;
  std::vector<gtl::rectangle_data<coordinate_type>> fixed_halo_boxes;
  // record original node to new node mapping
  int inst_num = db_deisgn->get_instance_list()->get_num();
  std::unordered_map<std::string, index_type> mNode2PyNondeID;
  std::unordered_map<std::string, index_type> mNode2idbID;
  mNode2PyNondeID.reserve(static_cast<std::size_t>(inst_num) * 2 + 64);
  mNode2idbID.reserve(static_cast<std::size_t>(inst_num) * 2 + 64);
  std::vector<IdbInstance*> inst_resort_list = db_deisgn->get_instance_list()->get_instance_list();
  std::stable_sort(inst_resort_list.begin(), inst_resort_list.end(),
                   [](IdbInstance* a, IdbInstance* b) { return isPlacementFixed(a) < isPlacementFixed(b); });
  for (IdbInstance* node : inst_resort_list) {
    mNode2idbID[node->get_name()] = node->get_id();
  }
  std::unordered_map<std::string, int> mNet2ID;
  mNet2ID.reserve(db_deisgn->get_net_list()->get_net_list().size() * 2 + 64);
  int net_id = 0;
  for (IdbNet* net : db_deisgn->get_net_list()->get_net_list()) {
    // is special net
    if (isInvailidNet(net, with_sta || include_clock_nets)) {
      continue;
    }

    mNet2ID[net->get_net_name()] = net_id++;
  }
  std::unordered_map<std::string, int> mPin2ID;
  int pin_id = 0;
  for (IdbNet* net : db_deisgn->get_net_list()->get_net_list()) {
    if (isInvailidNet(net, with_sta || include_clock_nets)) {
      continue;
    }

    for (IdbPin* pin : net->get_instance_pin_list()->get_pin_list()) {
      std::string inst_name = pin->get_instance()->get_name();
      std::string pin_name = pin->get_pin_name();
      std::string full_pin_name = inst_name + ":" + pin_name;  //: or /
      out.pin_names.push_back(full_pin_name);
      mPin2ID[inst_name + pin->get_pin_name()] = pin_id++;
    }

    for (IdbPin* io_pin : net->get_io_pins()->get_pin_list()) {
      std::string inst_name = io_pin->get_pin_name();
      out.pin_names.push_back(inst_name);
      mPin2ID[io_pin->get_pin_name()] = pin_id++;
    }
  }
  // add a node to a bin
  auto addNode2Bin = [&](Box const& box) { fixed_boxes.emplace_back(box.xl, box.yl, box.xh, box.yh); };
  auto buildInstanceBox = [](IdbInstance* node) {
    auto* coord = node->get_coordinate();
    auto* box = node->get_bounding_box();
    if (node->get_cell_master() != nullptr && (box->get_width() <= 0 || box->get_height() <= 0)) {
      node->set_bounding_box();
      box = node->get_bounding_box();
    }
    int32_t lx = coord->get_x();
    int32_t ly = coord->get_y();
    if (box->get_width() > 0 && box->get_height() > 0) {
      return Box(lx, ly, box->get_high_x(), box->get_high_y());
    }
    auto* cell_master = node->get_cell_master();
    int32_t width = cell_master == nullptr ? 1 : static_cast<int32_t>(cell_master->get_width());
    int32_t height = cell_master == nullptr ? 1 : static_cast<int32_t>(cell_master->get_height());
    return Box(lx, ly, lx + width, ly + height);
  };
  // general add a node
  auto addNode = [&](std::string orient_str, std::string const& name, Box const& box, bool isFixed, bool is_hard_macro,
                     bool is_macro_writeback_candidate, IdbInstance* instance) {
    // this id may be different from node id
    int id = out.node_names.size();
    out.node_names.push_back(name);
    out.node_master_names.push_back(
        instance != nullptr && instance->get_cell_master() != nullptr ? instance->get_cell_master()->get_name() : std::string{});
    db->get_idb_design()->m_instID2Name.push_back(name);
    out.node_x.push_back(box.xl);
    out.node_y.push_back(box.yl);
    out.node_orient.push_back(orient_str);
    out.node_size_x.push_back(box.width());
    out.node_size_y.push_back(box.height());
    out.node_is_hard_macro.push_back(is_hard_macro);
    out.macro_writeback_candidate.push_back(is_macro_writeback_candidate);
    if (is_macro_writeback_candidate) {
      // Unplaced macros carry kNone; default them to N/R0 so the placement
      // written back (and the DEF saved from it) carries an orientation.
      auto orient = instance->get_orient();
      if (orient == IdbOrient::kNone) {
        orient = IdbOrient::kN_R0;
      }
      out.macro_writeback_candidates.push_back({id, name, instance->get_id(), orient});
    }
    // map new node to original index
    if (mNode2idbID.count(name)) {
      out.node2orig_node_map.push_back(mNode2idbID[name]);
    } else {
      out.node2orig_node_map.push_back(-1);
    }
    assert(mNode2PyNondeID.count(name) == 0);
    mNode2PyNondeID[name] = id;
    if (isFixed) {
      addNode2Bin(box);
    }
  };
  out.num_terminals = 0;  // regard only fixed macros as macros, placement blockages are ignored
  for (int i = 0; i < inst_num; ++i) {
    IdbInstance* node = inst_resort_list.at(i);
    auto* cell_master = node->get_cell_master();
    const bool is_hard_macro = cell_master != nullptr && cell_master->is_block();
    const auto status = node->get_status();
    const bool is_macro_writeback_candidate
        = is_hard_macro && (status == IdbPlacementStatus::kNone || status == IdbPlacementStatus::kUnplaced);
    if (is_hard_macro) {
      ECCLOG.info(ecc::Loc::current(), "Node ", node->get_name(), " is a block.");
    }
    if (!isPlacementFixed(node)) {
      Box box_tmp = buildInstanceBox(node);
      if (node->get_halo()) {
        // Jiaqi: add halo for fixed cells
        box_tmp.xl -= node->get_halo()->get_extend_lef();
        box_tmp.yl -= node->get_halo()->get_extend_bottom();
        box_tmp.xh += node->get_halo()->get_extend_right();
        box_tmp.yh += node->get_halo()->get_extend_top();
        ECCLOG.info(ecc::Loc::current(), "Instance ", node->get_name(), ", halo (", node->get_halo()->get_extend_lef(), ", ",
                    node->get_halo()->get_extend_bottom(), ", ", node->get_halo()->get_extend_right(), ", ",
                    node->get_halo()->get_extend_top(), ").");
      }
      addNode(IdbOrientToString(node->get_orient()), node->get_name(), box_tmp, false, is_hard_macro, is_macro_writeback_candidate, node);
    } else {
      Box body_box = buildInstanceBox(node);
      Box halo_box = body_box;
      if (node->get_halo()) {
        halo_box.xl -= node->get_halo()->get_extend_lef();
        halo_box.yl -= node->get_halo()->get_extend_bottom();
        halo_box.xh += node->get_halo()->get_extend_right();
        halo_box.yh += node->get_halo()->get_extend_top();
        ECCLOG.info(ecc::Loc::current(), "Macro instance ", node->get_name(), ", halo (", node->get_halo()->get_extend_lef(), ", ",
                    node->get_halo()->get_extend_bottom(), ", ", node->get_halo()->get_extend_right(), ", ",
                    node->get_halo()->get_extend_top(), ").");
      }
      // Keep the real instance as a body-only terminal.  Its halo is added to
      // the unioned obstacle set below so overlapping halos cannot be counted
      // multiple times as independent fixed nodes.
      addNode(IdbOrientToString(node->get_orient()), node->get_name(), body_box, true, is_hard_macro, is_macro_writeback_candidate, node);
      if (node->get_cell_master()->is_io_cell()) {
        ECCLOG.info(ecc::Loc::current(), "Fixed IO instance ", node->get_name(), ", coordinate (", node->get_coordinate()->get_x(), ", ",
                    node->get_coordinate()->get_y(), ", ", node->get_bounding_box()->get_high_x(), ", ",
                    node->get_bounding_box()->get_high_y(), ").");
      }
      out.num_terminals += 1;
      total_fixed_terminal_area += body_box.area();

      fixed_body_boxes.emplace_back(body_box.xl, body_box.yl, body_box.xh, body_box.yh);
      if (node->get_halo()) {
        fixed_halo_boxes.emplace_back(halo_box.xl, halo_box.yl, halo_box.xh, halo_box.yh);
      }
    }
  }

  auto core = db->get_idb_layout()->get_core();
  IdbRect* core_rect = core->get_bounding_box();
  auto core_box = gtl::rectangle_data<coordinate_type>(core_rect->get_low_x(), core_rect->get_low_y(), core_rect->get_high_x(),
                                                       core_rect->get_high_y());
  out.row_height = db->get_idb_layout()->get_rows()->get_row_height();
  const std::size_t row_count = db->get_idb_layout()->get_rows()->get_row_list().size();
  const std::size_t blockage_count = db->get_idb_design()->get_blockage_list()->get_blockage_list().size();
  const std::string design_name_str = db_deisgn != nullptr ? db_deisgn->get_design_name() : "";

  struct StaticObstacleCache
  {
    bool valid = false;
    idm::DataManager* db = nullptr;
    IdbDesign* design = nullptr;
    IdbLayout* layout = nullptr;
    std::string design_name;
    bool include_m2_pg_rail_blockage = false;
    bool include_m2_pg_rail_density = false;
    gtl::rectangle_data<coordinate_type> core_box;
    std::size_t row_count = 0;
    std::size_t blockage_count = 0;
    std::vector<gtl::rectangle_data<coordinate_type>> fixed_body_boxes;
    std::vector<gtl::rectangle_data<coordinate_type>> fixed_halo_boxes;
    int m2_pg_rail_blockage_rects = 0;
    std::vector<Rect> m2_pg_rail_boxes;
    std::vector<Rect> m2_pg_rail_density_boxes;
    std::vector<gtl::rectangle_data<coordinate_type>> vRect;
    double total_fixed_node_area = 0.0;
    double total_space_area = 0.0;
  };
  static StaticObstacleCache obstacle_cache;
  const bool cache_hit = obstacle_cache.valid
                         && obstacle_cache.db == db
                         && obstacle_cache.design == db_deisgn
                         && obstacle_cache.layout == db->get_idb_layout()
                         && obstacle_cache.design_name == design_name_str
                         && obstacle_cache.include_m2_pg_rail_blockage == include_m2_pg_rail_blockage
                         && obstacle_cache.include_m2_pg_rail_density == include_m2_pg_rail_density
                         && obstacle_cache.core_box == core_box
                         && obstacle_cache.row_count == row_count
                         && obstacle_cache.blockage_count == blockage_count
                         && obstacle_cache.fixed_body_boxes == fixed_body_boxes
                         && obstacle_cache.fixed_halo_boxes == fixed_halo_boxes;

  std::vector<gtl::rectangle_data<coordinate_type>> vRect;
  PolygonSet no_row_ps;
  if (cache_hit) {
    out.m2_pg_rail_blockage_rects = obstacle_cache.m2_pg_rail_blockage_rects;
    out.m2_pg_rail_boxes = obstacle_cache.m2_pg_rail_boxes;
    out.m2_pg_rail_density_boxes = obstacle_cache.m2_pg_rail_density_boxes;
    vRect = obstacle_cache.vRect;
  } else {
    PolygonSet blockage_ps_list;
    // def blockage list
    for (auto blockage : db->get_idb_design()->get_blockage_list()->get_blockage_list()) {
      if (!blockage->is_palcement_blockage()) {
        continue;
      }
      PolygonSet ps;
      for (auto rect : blockage->get_rect_list()) {
        // convert to absolute box
        Box box(rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y());
        ps.insert(gtl::rectangle_data<coordinate_type>(box.xl, box.yl, box.xh, box.yh));
      }
      blockage_ps_list += ps;
    }
    PolygonSet rail_ps;
    PolygonSet rail_density_ps;
    if (include_m2_pg_rail_blockage || include_m2_pg_rail_density) {
      auto routing_layers = db->get_idb_layout()->get_layers()->get_routing_layers();
      auto* special_net_list = db_deisgn->get_special_net_list();
      if (routing_layers.size() > 1 && special_net_list != nullptr) {
        auto* second_routing_layer = routing_layers.at(1);
        auto* second_idb_routing_layer = dynamic_cast<idb::IdbLayerRouting*>(second_routing_layer);
        for (auto* special_net : special_net_list->get_net_list()) {
          if (special_net == nullptr || (!special_net->is_vdd() && !special_net->is_vss())) {
            continue;
          }
          for (auto* wire : special_net->get_wire_list()->get_wire_list()) {
            for (auto* segment : wire->get_segment_list()) {
              if (!segment->is_line() || segment->get_layer() != second_idb_routing_layer) {
                continue;
              }
              auto* rect = segment->get_bounding_box();
              if (rect == nullptr || rect->get_high_x() <= rect->get_low_x() || rect->get_high_y() <= rect->get_low_y()) {
                continue;
              }
              Box box(rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y());
              rail_ps += gtl::rectangle_data<coordinate_type>(box.xl, box.yl, box.xh, box.yh);
              out.m2_pg_rail_boxes.push_back({box.xl, box.yl, box.xh, box.yh});
              ++out.m2_pg_rail_blockage_rects;
            }
          }
        }
      }
      if (include_m2_pg_rail_blockage) {
        blockage_ps_list += rail_ps;
      } else if (include_m2_pg_rail_density) {
        rail_density_ps += rail_ps;
      }
    }

    PolygonSet row_ps;
    for (IdbRow* idb_row : db->get_idb_layout()->get_rows()->get_row_list()) {
      IdbRect* row_rect = idb_row->get_bounding_box();
      row_ps.insert(
          gtl::rectangle_data<coordinate_type>(row_rect->get_low_x(), row_rect->get_low_y(), row_rect->get_high_x(), row_rect->get_high_y()));
    }
    row_ps &= core_box;
    no_row_ps.insert(core_box);
    no_row_ps -= row_ps;

    PolygonSet fixed_body_ps(gtl::HORIZONTAL, fixed_body_boxes.begin(), fixed_body_boxes.end());
    PolygonSet fixed_halo_ps(gtl::HORIZONTAL, fixed_halo_boxes.begin(), fixed_halo_boxes.end());
    rail_density_ps -= fixed_body_ps;
    rail_density_ps -= fixed_halo_ps;
    rail_density_ps -= blockage_ps_list;
    std::vector<gtl::rectangle_data<coordinate_type>> rail_density_rects;
    rail_density_ps.get_rectangles(rail_density_rects);
    for (auto const& rect : rail_density_rects) {
      Box box(gtl::xl(rect), gtl::yl(rect), gtl::xh(rect), gtl::yh(rect));
      if (box.width() <= 0 || box.height() <= 0) {
        continue;
      }
      out.m2_pg_rail_density_boxes.push_back({box.xl, box.yl, box.xh, box.yh});
    }

    // Union all hard obstacles before decomposition.  Areas inside the core
    // without placement rows are unavailable even when the DEF has no explicit
    // HALO or placement blockage.  Subtract fixed bodies because they are
    // already represented by their real instance terminals.
    PolygonSet obstacle_ps = blockage_ps_list;
    obstacle_ps += fixed_halo_ps;
    obstacle_ps += no_row_ps;
    obstacle_ps -= fixed_body_ps;
    obstacle_ps.get_rectangles(vRect);

    obstacle_cache.db = db;
    obstacle_cache.design = db_deisgn;
    obstacle_cache.layout = db->get_idb_layout();
    obstacle_cache.design_name = design_name_str;
    obstacle_cache.include_m2_pg_rail_blockage = include_m2_pg_rail_blockage;
    obstacle_cache.include_m2_pg_rail_density = include_m2_pg_rail_density;
    obstacle_cache.core_box = core_box;
    obstacle_cache.row_count = row_count;
    obstacle_cache.blockage_count = blockage_count;
    obstacle_cache.fixed_body_boxes = fixed_body_boxes;
    obstacle_cache.fixed_halo_boxes = fixed_halo_boxes;
    obstacle_cache.m2_pg_rail_blockage_rects = out.m2_pg_rail_blockage_rects;
    obstacle_cache.m2_pg_rail_boxes = out.m2_pg_rail_boxes;
    obstacle_cache.m2_pg_rail_density_boxes = out.m2_pg_rail_density_boxes;
    obstacle_cache.vRect = vRect;
  }
  int ext_blockage_num = 0;

  for (auto const& rect : vRect) {
    Box box(gtl::xl(rect), gtl::yl(rect), gtl::xh(rect), gtl::yh(rect));
    int id = out.node_names.size();
    std::string block_name = "blockage" + std::to_string(id);
    ECCLOG.info(ecc::Loc::current(), "PyPlaceDB detects fixed blockage ", block_name, ", (", box.xl, ", ", box.yl, ", ", box.xh, ", ",
                box.yh, ").");
    addNode("R0", block_name, box, true, false, false, nullptr);
    total_fixed_terminal_area += 1LL * box.area();
  }
  out.num_terminals += vRect.size();
  ext_blockage_num += vRect.size();

  // IO PINS
  for (auto io_pin : db_deisgn->get_io_pin_list()->get_pin_list()) {
    int lx = 0;
    int ly = 0;
    bool has_coordinate = false;
    IdbTerm* term = io_pin->get_term();
    if (term != nullptr && term->is_port_exist()) {
      for (IdbPort* port : term->get_port_list()) {
        IdbCoordinate<int32_t>* coordinate = port == nullptr ? nullptr : port->get_io_average_coordinate();
        if (coordinate != nullptr && !coordinate->is_negative()) {
          lx = coordinate->get_x();
          ly = coordinate->get_y();
          has_coordinate = true;
        }
        break;
      }
    }
    if (!has_coordinate) {
      lx = io_pin->get_location()->get_x();
      ly = io_pin->get_location()->get_y();
      has_coordinate = !io_pin->get_location()->is_negative();
    }
    if (!has_coordinate) {
      getConnectedPadCoordinate(io_pin, lx, ly);
    }
    Box box_tmp(lx, ly, lx + 1, ly + 1);
    addNode("R0", io_pin->get_pin_name(), box_tmp, false, false, false, nullptr);
    ECCLOG.info(ecc::Loc::current(), "IO pin ", io_pin->get_pin_name(), ", coordinate (", lx, ", ", ly, ").");
    out.num_terminal_NIs += 1;
  }
  // we only know num_nodes when all fixed cells with shapes are expanded
  ECCLOG.info(ecc::Loc::current(), "num_terminals ", out.num_terminals, ", num_place_blockages ", ext_blockage_num, ", num_terminal_NIs ",
              out.num_terminal_NIs, ".");
  out.num_nodes = inst_num + ext_blockage_num + out.num_terminal_NIs;
  if (cache_hit) {
    out.total_fixed_node_area = obstacle_cache.total_fixed_node_area;
    out.total_space_area = obstacle_cache.total_space_area;
  } else {
    // Compute the exact fixed/obstacle area inside the core from the same union
    // represented by the terminal rectangles above.
    PolygonSet ps(gtl::HORIZONTAL, fixed_boxes.begin(), fixed_boxes.end());
    // critical to make sure only overlap with the die area is computed
    ps &= core_box;
    double total_fixed_geometry_area = gtl::area(ps);
    out.total_fixed_node_area = total_fixed_geometry_area;
    out.total_space_area = core_rect->get_area() - total_fixed_geometry_area;
    obstacle_cache.total_fixed_node_area = out.total_fixed_node_area;
    obstacle_cache.total_space_area = out.total_space_area;
    obstacle_cache.valid = true;

    PolygonSet body_core_ps(gtl::HORIZONTAL, fixed_body_boxes.begin(), fixed_body_boxes.end());
    body_core_ps &= core_box;
    PolygonSet halo_core_ps(gtl::HORIZONTAL, fixed_halo_boxes.begin(), fixed_halo_boxes.end());
    halo_core_ps &= core_box;
    PolygonSet residual_obstacle_core_ps(gtl::HORIZONTAL, vRect.begin(), vRect.end());
    residual_obstacle_core_ps &= core_box;
    ECCLOG.info(ecc::Loc::current(), "PyPlaceDB fixed geometry: body_union_area ", gtl::area(body_core_ps), ", halo_union_area ",
                gtl::area(halo_core_ps), ", no_row_area ", gtl::area(no_row_ps), ", residual_obstacle_area ",
                gtl::area(residual_obstacle_core_ps), ", terminal_union_area ", total_fixed_geometry_area, ", terminal_area_sum ",
                total_fixed_terminal_area, ", synthetic_rectangles ", ext_blockage_num, ".");
  }
  mark_phase("geometry_and_obstacles");
  int count = 0;
  for (int i = 0; i < static_cast<int>(mNode2PyNondeID.size()) - out.num_terminal_NIs - ext_blockage_num; ++i) {
    const std::string& node_name = out.node_names[i];
    IdbInstance* node = inst_resort_list[mNode2PyNondeID[node_name]];
    std::vector<int32_t> pins;
    int pin_num = 0;
    for (IdbPin* pin : node->get_pin_list()->get_pin_list()) {
      std::string inst_name = pin->get_instance()->get_name();
      if (!mPin2ID.count(inst_name + pin->get_pin_name())) {
        continue;
      }
      int pin_id = mPin2ID[inst_name + pin->get_pin_name()];
      pins.push_back(pin_id);
      out.flat_node2pin_map.push_back(pin_id);
      pin_num += 1;
    }
    out.node2pin_map.push_back(std::move(pins));
    out.flat_node2pin_start_map.push_back(count);
    count += pin_num;
  }
  for (int i = 0; i < ext_blockage_num; i++) {
    out.node2pin_map.emplace_back();
    out.flat_node2pin_start_map.push_back(count);
  }
  for (int i = static_cast<int>(mNode2PyNondeID.size()) - out.num_terminal_NIs; i < static_cast<int>(mNode2PyNondeID.size()); ++i) {
    const std::string& io_pin_name = out.node_names[i];
    std::vector<int32_t> pins;
    int pin_num = 0;
    if (mPin2ID.count(io_pin_name)) {
      int pin_id = mPin2ID[io_pin_name];
      pins.push_back(pin_id);
      out.flat_node2pin_map.push_back(pin_id);
      pin_num = 1;
    }
    out.node2pin_map.push_back(std::move(pins));
    out.flat_node2pin_start_map.push_back(count);
    count += pin_num;
  }
  out.flat_node2pin_start_map.push_back(count);
  mark_phase("node_pin_map");

  out.num_movable_pins = 0;
  for (IdbNet* net : db_deisgn->get_net_list()->get_net_list()) {
    if (isInvailidNet(net, with_sta || include_clock_nets)) {
      continue;
    }
    for (IdbPin* pin : net->get_instance_pin_list()->get_pin_list()) {
      IdbInstance* node = pin->get_instance();
      IdbTerm* term = pin->get_term();
      out.pin_direct.push_back(term != nullptr ? IdbDirectionToString(term->get_direction()) : "UNKNOWN");
      // for fixed macros with multiple boxes, put all pins to the first one
      std::string temp_name = node->get_name();
      assert(mNode2PyNondeID.count(temp_name));
      index_type new_node_id = mNode2PyNondeID[node->get_name()];
      IdbCoordinate<int>* inst_coord = pin->get_instance()->get_coordinate();
      IdbCoordinate<int>* pin_coord = pin->get_average_coordinate();
      out.pin_offset_x.push_back(pin_coord->get_x() - inst_coord->get_x());
      out.pin_offset_y.push_back(pin_coord->get_y() - inst_coord->get_y());
      out.pin2node_map.push_back(new_node_id);
      assert(mNet2ID.count(pin->get_net()->get_net_name()));
      out.pin2net_map.push_back(mNet2ID[pin->get_net()->get_net_name()]);

      if (!isPlacementFixed(node)) {
        out.num_movable_pins += 1;
      }
    }

    for (IdbPin* pin : net->get_io_pins()->get_pin_list()) {
      std::string io_pin_name = pin->get_pin_name();
      IdbTerm* term = pin->get_term();
      out.pin_direct.push_back(term != nullptr ? IdbDirectionToString(term->get_direction()) : "UNKNOWN");
      assert(mNode2PyNondeID.count(io_pin_name));
      index_type new_node_id = mNode2PyNondeID[io_pin_name];
      out.pin_offset_x.push_back(0);
      out.pin_offset_y.push_back(0);
      out.pin2node_map.push_back(new_node_id);
      out.pin2net_map.push_back(mNet2ID[pin->get_net()->get_net_name()]);
    }
  }

  mark_phase("pin_geometry");
  count = 0;
  for (IdbNet* net : db_deisgn->get_net_list()->get_net_list()) {
    if (isInvailidNet(net, with_sta || include_clock_nets)) {
      continue;
    }
    out.net_weights.push_back(1);
    out.net_names.push_back(net->get_net_name());
    std::vector<int32_t> pins;
    for (IdbPin* pin : net->get_instance_pin_list()->get_pin_list()) {
      std::string inst_name = pin->get_instance()->get_name();
      assert(mPin2ID.count(inst_name + pin->get_pin_name()));
      pins.push_back(mPin2ID[inst_name + pin->get_pin_name()]);
    }
    for (IdbPin* pin : net->get_io_pins()->get_pin_list()) {
      assert(mPin2ID.count(pin->get_pin_name()));
      pins.push_back(mPin2ID[pin->get_pin_name()]);
    }
    out.net2pin_map.push_back(std::move(pins));

    // Make driving pin the first pin
    IdbPin* driver = net->get_driving_pin();
    std::string driver_name;
    int pin_num;
    if (driver) {
      if (driver->get_instance() != nullptr) {  // Instance Pin
        driver_name = driver->get_instance()->get_name() + driver->get_pin_name();
      } else {  // IO Pin
        driver_name = driver->get_pin_name();
      }
      out.flat_net2pin_map.push_back(mPin2ID[driver_name]);
      pin_num = 1;  // include driving pin
    } else {
      ECCLOG.error(ecc::Loc::current(), "Net ", net->get_net_name(), " has no driver.");
      pin_num = 0;
    }
    for (IdbPin* pin : net->get_instance_pin_list()->get_pin_list()) {
      if (pin == driver) {
        continue;
      }
      std::string inst_name = pin->get_instance()->get_name();
      assert(mPin2ID.count(inst_name + pin->get_pin_name()));
      out.flat_net2pin_map.push_back(mPin2ID[inst_name + pin->get_pin_name()]);
      pin_num += 1;
    }

    for (IdbPin* pin : net->get_io_pins()->get_pin_list()) {
      if (pin == driver) {
        continue;
      }
      out.flat_net2pin_map.push_back(mPin2ID[pin->get_pin_name()]);
      pin_num += 1;
    }
    out.flat_net2pin_start_map.push_back(count);
    count += pin_num;
  }
  out.flat_net2pin_start_map.push_back(count);
  mark_phase("net_pin_map");

  for (IdbRow* idb_row : db->get_idb_layout()->get_rows()->get_row_list()) {
    IdbRect* row_rect = idb_row->get_bounding_box();
    out.rows.push_back({row_rect->get_low_x(), row_rect->get_low_y(), row_rect->get_high_x(), row_rect->get_high_y()});
  }

  // initialize regions
  count = 0;

  for (IdbRegion* region : db->get_idb_design()->get_region_list()->get_region_list()) {
    std::vector<Rect> boxes;
    for (IdbRect* itb : region->get_boundary()) {
      Rect box{itb->get_low_x(), itb->get_low_y(), itb->get_high_x(), itb->get_high_y()};
      boxes.push_back(box);
      out.flat_region_boxes.push_back(box);
    }
    out.regions.push_back(std::move(boxes));
    out.flat_region_boxes_start.push_back(count);
    count += region->get_boundary().size();
  }
  out.flat_region_boxes_start.push_back(count);

  // I assume one cell only belongs to one FENCE region
  out.node2fence_region_map.assign(inst_num, std::numeric_limits<int>::max());
  int region_id = 0;
  for (IdbRegion* region : db->get_idb_design()->get_region_list()->get_region_list()) {
    if (region->get_type() == IdbRegionType::kFence) {
      for (IdbInstance* inst : region->get_instance_list()) {
        // FIXME:
        index_type node_id = mNode2PyNondeID[inst->get_name()];
        if (!isPlacementFixed(inst))  // ignore fixed cells
        {
          out.node2fence_region_map.at(node_id) = region_id;
        }
      }
    }
    region_id++;
  }
  out.xl = core->get_bounding_box()->get_low_x();
  out.yl = core->get_bounding_box()->get_low_y();
  out.xh = core->get_bounding_box()->get_high_x();
  out.yh = core->get_bounding_box()->get_high_y();

  assert(out.yl >= 0 && out.xl >= 0 && out.xh > out.xl && out.yh > out.yl);
  out.row_height = db->get_idb_layout()->get_rows()->get_row_height();
  out.site_width = db->get_idb_layout()->get_rows()->get_row_list().at(0)->get_site()->get_width();
  mark_phase("regions_and_rows");
  return out;
}

void PlaceDB::syncPlacementFromIdb(idm::DataManager* db)
{
  if (db == nullptr || db->get_idb_design() == nullptr) {
    return;
  }
  auto* instances = db->get_idb_design()->get_instance_list();
  if (instances == nullptr) {
    return;
  }
  const std::size_t movable_count =
      (num_nodes >= num_terminals + num_terminal_NIs)
          ? static_cast<std::size_t>(num_nodes - num_terminals - num_terminal_NIs)
          : 0;
  const std::size_t limit = std::min(movable_count, node_names.size());
  for (std::size_t node_id = 0; node_id < limit; ++node_id) {
    const std::string& instance_name = node_names[node_id];
    auto* inst = instances->find_instance(instance_name);
    if (inst == nullptr) {
      continue;
    }
    auto* bbox = inst->get_bounding_box();
    if (bbox != nullptr && node_id < node_x.size() && node_id < node_y.size()) {
      node_x[node_id] = bbox->get_low_x();
      node_y[node_id] = bbox->get_low_y();
    }
    const std::string orient_str = IdbOrientToString(inst->get_orient());
    if (node_id < node_orient.size()) {
      node_orient[node_id] = orient_str;
    }
    auto* inst_coord = inst->get_coordinate();
    if (inst_coord != nullptr && node_id + 1 < flat_node2pin_start_map.size()) {
      const int32_t pin_begin = flat_node2pin_start_map[node_id];
      const int32_t pin_end = flat_node2pin_start_map[node_id + 1];
      const std::string prefix = instance_name + ":";
      for (int32_t p = pin_begin; p < pin_end; ++p) {
        if (p < 0 || static_cast<std::size_t>(p) >= flat_node2pin_map.size()) {
          continue;
        }
        const int32_t pin_id = flat_node2pin_map[static_cast<std::size_t>(p)];
        if (pin_id < 0 || static_cast<std::size_t>(pin_id) >= pin_names.size()
            || static_cast<std::size_t>(pin_id) >= pin_offset_x.size()
            || static_cast<std::size_t>(pin_id) >= pin_offset_y.size()) {
          continue;
        }
        const std::string& full_name = pin_names[static_cast<std::size_t>(pin_id)];
        if (full_name.rfind(prefix, 0) != 0) {
          continue;
        }
        const std::string term_name = full_name.substr(prefix.size());
        auto* pin = inst->get_pin(term_name);
        if (pin == nullptr) {
          pin = inst->get_pin_by_term(term_name);
        }
        auto* pin_coord = pin == nullptr ? nullptr : pin->get_average_coordinate();
        if (pin_coord != nullptr) {
          pin_offset_x[static_cast<std::size_t>(pin_id)] = pin_coord->get_x() - inst_coord->get_x();
          pin_offset_y[static_cast<std::size_t>(pin_id)] = pin_coord->get_y() - inst_coord->get_y();
        }
        if (static_cast<std::size_t>(pin_id) < pin_direct.size() && pin != nullptr && pin->get_term() != nullptr) {
          pin_direct[static_cast<std::size_t>(pin_id)] = IdbDirectionToString(pin->get_term()->get_direction());
        }
      }
    }
  }
}

void PlaceDB::syncInstancesGeometryFromIdb(idm::DataManager* db, const std::vector<int>& node_ids)
{
  if (db == nullptr || db->get_idb_design() == nullptr) {
    return;
  }
  auto* instances = db->get_idb_design()->get_instance_list();
  if (instances == nullptr) {
    return;
  }
  for (const int node_id : node_ids) {
    if (node_id < 0 || static_cast<std::size_t>(node_id) >= node_names.size()) {
      continue;
    }
    const auto idx = static_cast<std::size_t>(node_id);
    const std::string& instance_name = node_names[idx];
    auto* inst = instances->find_instance(instance_name);
    if (inst == nullptr) {
      continue;
    }
    if (idx < node_master_names.size() && inst->get_cell_master() != nullptr) {
      node_master_names[idx] = inst->get_cell_master()->get_name();
    }
    auto* bbox = inst->get_bounding_box();
    if (bbox != nullptr && idx < node_size_x.size() && idx < node_size_y.size()) {
      node_size_x[idx] = bbox->get_width();
      node_size_y[idx] = bbox->get_height();
    }
    auto* inst_coord = inst->get_coordinate();
    if (inst_coord != nullptr && idx + 1 < flat_node2pin_start_map.size()) {
      const int32_t pin_begin = flat_node2pin_start_map[idx];
      const int32_t pin_end = flat_node2pin_start_map[idx + 1];
      const std::string prefix = instance_name + ":";
      for (int32_t p = pin_begin; p < pin_end; ++p) {
        if (p < 0 || static_cast<std::size_t>(p) >= flat_node2pin_map.size()) {
          continue;
        }
        const int32_t pin_id = flat_node2pin_map[static_cast<std::size_t>(p)];
        if (pin_id < 0 || static_cast<std::size_t>(pin_id) >= pin_names.size()
            || static_cast<std::size_t>(pin_id) >= pin_offset_x.size()
            || static_cast<std::size_t>(pin_id) >= pin_offset_y.size()) {
          continue;
        }
        const std::string& full_name = pin_names[static_cast<std::size_t>(pin_id)];
        if (full_name.rfind(prefix, 0) != 0) {
          continue;
        }
        const std::string term_name = full_name.substr(prefix.size());
        auto* pin = inst->get_pin(term_name);
        if (pin == nullptr) {
          pin = inst->get_pin_by_term(term_name);
        }
        auto* pin_coord = pin == nullptr ? nullptr : pin->get_average_coordinate();
        if (pin_coord != nullptr) {
          pin_offset_x[static_cast<std::size_t>(pin_id)] = pin_coord->get_x() - inst_coord->get_x();
          pin_offset_y[static_cast<std::size_t>(pin_id)] = pin_coord->get_y() - inst_coord->get_y();
        }
      }
    }
  }
}

}  // namespace python_interface
