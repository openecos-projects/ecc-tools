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
#include "DefData.hpp"
#include "IdbDesign.h"
#include "IdbDie.h"
#include "IdbInstance.h"
#include "IdbLayout.h"
#include "IdbNet.h"
#include "IdbPins.h"
#include "IdbSite.h"
#include "IdbSpecialNet.h"
#include "IdbVias.h"
#include "LVSInterface.hpp"
#include "RoutingShape.hpp"
#include "Utility.hpp"

namespace ilvs {

namespace {

idb::IdbRect makeWireRect(idb::IdbCoordinate<int32_t>& first, idb::IdbCoordinate<int32_t>& second, int32_t width, int32_t first_ext, int32_t second_ext)
{
  const int32_t x1 = first.get_x();
  const int32_t y1 = first.get_y();
  const int32_t x2 = second.get_x();
  const int32_t y2 = second.get_y();
  idb::IdbRect rect;
  if (y1 == y2) {
    const int32_t bottom = y1 - width / 2;
    rect.set_rect(x1 <= x2 ? x1 - first_ext : x2 - second_ext, bottom, x1 <= x2 ? x2 + second_ext : x1 + first_ext, bottom + width);
  } else if (x1 == x2) {
    const int32_t left = x1 - width / 2;
    rect.set_rect(left, y1 <= y2 ? y1 - first_ext : y2 - second_ext, left + width, y1 <= y2 ? y2 + second_ext : y1 + first_ext);
  } else {
    rect = idb::IdbRect(x1, y1, x2, y2, std::max(width, 1));
  }
  return rect;
}

template <typename Visitor>
void forEachRoutingRect(idb::IdbLayerShape* shape, const Visitor& visit)
{
  auto* layer = shape == nullptr ? nullptr : shape->get_layer();
  if (layer == nullptr || !layer->is_routing()) {
    return;
  }
  for (const auto* rect : shape->get_rect_list()) {
    if (rect != nullptr) {
      visit(layer, *rect);
    }
  }
}

template <typename Visitor>
void forEachViaEnclosure(idb::IdbVia* via, const Visitor& visit)
{
  if (via != nullptr) {
    auto bottom = via->get_bottom_layer_shape();
    auto top = via->get_top_layer_shape();
    forEachRoutingRect(&bottom, visit);
    forEachRoutingRect(&top, visit);
  }
}

}  // namespace

void LVSInterface::wrapDie(idb::IdbDesign* design, DefData& def_data)
{
  if (design == nullptr || design->get_layout() == nullptr || design->get_layout()->get_die() == nullptr) {
    return;
  }

  idb::IdbDie* idb_die = design->get_layout()->get_die();
  Die& die = def_data.get_die();
  die.set_real_ll(idb_die->get_llx(), idb_die->get_lly());
  die.set_real_ur(idb_die->get_urx(), idb_die->get_ury());
}

void LVSInterface::wrapDefRoutingData(idb::IdbDesign* design, DefData& def_data, const WrapConnectivityCache& cache)
{
  if (design == nullptr) {
    return;
  }

  PhysicalGraph& physical_graph = def_data.get_physical_graph();
  std::vector<std::string> net_name_list;
  if (idb::IdbNetList* net_list = design->get_net_list(); net_list != nullptr) {
    net_name_list.reserve(net_list->get_net_list().size());
    for (idb::IdbNet* net : net_list->get_net_list()) {
      if (net != nullptr && !(isVerilogConstantSupplyNet(net) && net->get_pin_number() == 0 && net->get_segment_num() == 0)) {
        net_name_list.push_back(getNormalizedNetName(net->get_net_name()));
      }
    }
  }
  if (idb::IdbSpecialNetList* special_net_list = design->get_special_net_list(); special_net_list != nullptr) {
    for (idb::IdbSpecialNet* net : special_net_list->get_net_list()) {
      if (net != nullptr) {
        net_name_list.push_back(getNormalizedNetName(net->get_net_name()));
      }
    }
  }
  net_name_list = LVSUTIL.getSortedUniqueList(std::move(net_name_list));
  physical_graph.reserveNetNum(net_name_list.size());
  for (const std::string& net_name : net_name_list) {
    physical_graph.getOrCreateNetId(net_name);
  }

  wrapNetTerminalData(design, def_data, cache);
  wrapSpecialNetTerminalData(design, def_data, cache);
  for (NetRoutingGraph& routing_graph : physical_graph.get_net_routing_graph_list()) {
    routing_graph.set_terminal_routing_shape_num(static_cast<int32_t>(routing_graph.get_routing_shape_list().size()));
  }
  wrapNetWireData(design, def_data);
  wrapSpecialNetWireData(design, def_data);
  wrapNetViaData(design, def_data);
  wrapSpecialNetViaData(design, def_data);
  wrapObstacleData(design, def_data, !cache.wildcard_pins_by_special_net.empty());
}

void LVSInterface::wrapNetTerminalData(idb::IdbDesign* design, DefData& def_data, const WrapConnectivityCache& cache)
{
  if (design == nullptr) {
    return;
  }

  PhysicalGraph& physical_graph = def_data.get_physical_graph();
  if (idb::IdbNetList* net_list = design->get_net_list(); net_list != nullptr) {
    for (idb::IdbNet* idb_net : net_list->get_net_list()) {
      if (idb_net == nullptr) {
        continue;
      }
      std::string net_name = getNormalizedNetName(idb_net->get_net_name());
      int32_t net_id = physical_graph.getNetId(net_name);
      NetRoutingGraph* routing_graph = physical_graph.getNetRoutingGraph(net_id);
      if (routing_graph == nullptr) {
        continue;
      }
      ConnectType net_connect_type = cache.regular_net_connect_types.at(idb_net);
      const bool is_constant_supply = isVerilogConstantSupplyNet(idb_net);
      const bool is_power_net = !is_constant_supply && net_connect_type == ConnectType::kPower;
      const bool is_ground_net = !is_constant_supply && net_connect_type == ConnectType::kGround;
      const bool is_pg_net = net_connect_type != ConnectType::kNone;
      if (!is_pg_net && idb_net->has_unmodeled_def_routing()) {
        routing_graph->set_has_unmodeled_routing(true);
      }
      if (is_power_net) {
        physical_graph.get_power_net_name_set().insert(net_name);
      } else if (is_ground_net) {
        physical_graph.get_ground_net_name_set().insert(net_name);
      }
      if (!is_pg_net && idb_net->get_pin_number() > 0) {
        if (idb::IdbPin* driving_pin = idb_net->get_driving_pin(); driving_pin != nullptr) {
          routing_graph->set_driver_terminal_name(getTerminalName(driving_pin));
        }
      }
      std::vector<std::pair<std::string, idb::IdbPin*>> pin_list;
      if (idb::IdbPins* io_pins = idb_net->get_io_pins(); io_pins != nullptr) {
        for (idb::IdbPin* pin : io_pins->get_pin_list()) {
          pin_list.emplace_back(getTerminalName(pin), pin);
        }
      }
      if (idb::IdbPins* instance_pins = idb_net->get_instance_pin_list(); instance_pins != nullptr) {
        for (idb::IdbPin* pin : instance_pins->get_pin_list()) {
          pin_list.emplace_back(getTerminalName(pin), pin);
        }
      }
      routing_graph->get_terminal_shape_idx_map().reserve(pin_list.size());
      std::sort(pin_list.begin(), pin_list.end(), [](const auto& first, const auto& second) { return first.first < second.first; });
      for (auto& [terminal_name, pin] : pin_list) {
        wrapRoutingDataPin(net_name, net_id, terminal_name, pin, is_power_net, is_ground_net, def_data);
      }
      if (is_pg_net) {
        continue;
      }
      // Only a dedicated 1-to-1 chip-boundary pad net (exactly 1 portless top-level IO pin and
      // 1 placed CLASS PAD external bondpad pin, with no core/other terminals) may share the
      // pad's physical access shapes.
      std::string portless_io_terminal_name;
      idb::IdbPin* single_io_pin = nullptr;
      std::string single_inst_terminal_name;
      idb::IdbPin* single_inst_pin = nullptr;
      size_t io_pin_count = 0;
      size_t inst_pin_count = 0;
      for (const auto& [terminal_name, pin] : pin_list) {
        if (pin == nullptr || terminal_name.empty()) {
          continue;
        }
        if (pin->is_io_pin()) {
          ++io_pin_count;
          single_io_pin = pin;
          portless_io_terminal_name = terminal_name;
        } else {
          ++inst_pin_count;
          single_inst_pin = pin;
          single_inst_terminal_name = terminal_name;
        }
      }
      if (io_pin_count == 1 && inst_pin_count == 1 && single_io_pin != nullptr && single_io_pin->get_port_box_list().empty()
          && single_io_pin->get_via_list().empty() && isExternalPadSignalPin(single_inst_pin)) {
        auto& terminal_shape_idx_map = routing_graph->get_terminal_shape_idx_map();
        auto shape_iter = terminal_shape_idx_map.find(single_inst_terminal_name);
        if (shape_iter != terminal_shape_idx_map.end() && !shape_iter->second.empty()) {
          terminal_shape_idx_map.try_emplace(portless_io_terminal_name, shape_iter->second);
        }
      }
    }
  }
}

bool LVSInterface::isExternalPadSignalPin(idb::IdbPin* pin)
{
  if (pin == nullptr || pin->is_io_pin()) {
    return false;
  }
  idb::IdbInstance* inst = pin->get_instance();
  idb::IdbCellMaster* master = inst == nullptr ? nullptr : inst->get_cell_master();
  if (inst == nullptr || !inst->has_placed() || inst->is_unplaced() || master == nullptr || !master->is_pad()) {
    return false;
  }
  idb::IdbTerm* term = pin->get_term();
  if (term != nullptr && term->is_pdn()) {
    return false;
  }

  bool has_bump_port = false;
  bool has_core_port = false;
  bool has_unclassified_port = false;
  if (term != nullptr) {
    for (idb::IdbPort* port : term->get_port_list()) {
      if (port == nullptr) {
        continue;
      }
      if (port->get_port_class() == idb::IdbPortClass::kBump) {
        has_bump_port = true;
      } else if (port->get_port_class() == idb::IdbPortClass::kCore) {
        has_core_port = true;
      } else {
        has_unclassified_port = true;
      }
    }
  }
  if (has_bump_port) {
    return true;
  }
  if (has_core_port && !has_unclassified_port) {
    return false;
  }

  int32_t pin_max_order = -1;
  for (idb::IdbLayerShape* layer_shape : pin->get_port_box_list()) {
    if (layer_shape != nullptr && layer_shape->get_layer() != nullptr && layer_shape->get_layer()->is_routing() && !layer_shape->get_rect_list().empty()) {
      pin_max_order = std::max<int32_t>(pin_max_order, layer_shape->get_layer()->get_order());
    }
  }
  if (pin_max_order < 0) {
    return false;
  }

  int32_t cell_max_signal_order = pin_max_order;
  for (idb::IdbTerm* candidate_term : master->get_term_list()) {
    if (candidate_term == nullptr || candidate_term->is_pdn()) {
      continue;
    }
    for (idb::IdbPort* port : candidate_term->get_port_list()) {
      if (port == nullptr) {
        continue;
      }
      for (idb::IdbLayerShape* layer_shape : port->get_layer_shape()) {
        if (layer_shape != nullptr && layer_shape->get_layer() != nullptr && layer_shape->get_layer()->is_routing() && !layer_shape->get_rect_list().empty()) {
          cell_max_signal_order = std::max<int32_t>(cell_max_signal_order, layer_shape->get_layer()->get_order());
        }
      }
    }
  }
  if (idb::IdbPins* inst_pins = inst->get_pin_list(); inst_pins != nullptr) {
    for (idb::IdbPin* candidate_pin : inst_pins->get_pin_list()) {
      if (candidate_pin == nullptr || (candidate_pin->get_term() != nullptr && candidate_pin->get_term()->is_pdn())) {
        continue;
      }
      for (idb::IdbLayerShape* layer_shape : candidate_pin->get_port_box_list()) {
        if (layer_shape != nullptr && layer_shape->get_layer() != nullptr && layer_shape->get_layer()->is_routing() && !layer_shape->get_rect_list().empty()) {
          cell_max_signal_order = std::max<int32_t>(cell_max_signal_order, layer_shape->get_layer()->get_order());
        }
      }
    }
  }
  return pin_max_order >= cell_max_signal_order;
}

void LVSInterface::wrapNetWireData(idb::IdbDesign* design, DefData& def_data)
{
  if (design == nullptr) {
    return;
  }
  PhysicalGraph& physical_graph = def_data.get_physical_graph();
  if (idb::IdbNetList* net_list = design->get_net_list(); net_list != nullptr) {
    for (idb::IdbNet* idb_net : net_list->get_net_list()) {
      if (idb_net == nullptr) {
        continue;
      }
      NetRoutingGraph* routing_graph = physical_graph.getNetRoutingGraph(getNormalizedNetName(idb_net->get_net_name()));
      if (routing_graph == nullptr) {
        continue;
      }
      if (idb::IdbRegularWireList* wire_list = idb_net->get_wire_list(); wire_list != nullptr) {
        for (idb::IdbRegularWire* wire : wire_list->get_wire_list()) {
          if (wire == nullptr) {
            continue;
          }
          for (idb::IdbRegularWireSegment* segment : wire->get_segment_list()) {
            if (segment == nullptr || segment->get_layer() == nullptr || !segment->get_layer()->is_routing()) {
              continue;
            }
            const auto& point_list = segment->get_point_list();
            if (point_list.size() >= 2) {
              auto* routing_layer = dynamic_cast<idb::IdbLayerRouting*>(segment->get_layer());
              int32_t routing_width = routing_layer == nullptr ? 0 : std::max(routing_layer->get_width(), 0);
              for (size_t idx = 0; idx + 1 < point_list.size(); ++idx) {
                idb::IdbCoordinate<int32_t>* point_1 = point_list[idx];
                idb::IdbCoordinate<int32_t>* point_2 = point_list[idx + 1];
                if (point_1 == nullptr || point_2 == nullptr || segment->is_virtual(point_2)) {
                  continue;
                }
                idb::IdbRect wire_rect = makeWireRect(*point_1, *point_2, routing_width, segment->get_point_ext(point_1).value_or(routing_width / 2),
                                                      segment->get_point_ext(point_2).value_or(routing_width / 2));
                appendRoutingShape(*routing_graph, wrapRoutingDataShape(segment->get_layer(), wire_rect));
              }
            }
            if (segment->is_rect() && segment->get_delta_rect() != nullptr) {
              idb::IdbRect patch_rect(segment->get_delta_rect());
              if (idb::IdbCoordinate<int32_t>* anchor = segment->get_point_end(); anchor != nullptr) {
                patch_rect.moveByStep(anchor->get_x(), anchor->get_y());
              }
              appendRoutingShape(*routing_graph, wrapRoutingDataShape(segment->get_layer(), patch_rect));
            }
          }
        }
      }
    }
  }
}

void LVSInterface::wrapNetViaData(idb::IdbDesign* design, DefData& def_data)
{
  if (design == nullptr) {
    return;
  }
  PhysicalGraph& physical_graph = def_data.get_physical_graph();
  if (idb::IdbNetList* net_list = design->get_net_list(); net_list != nullptr) {
    for (idb::IdbNet* idb_net : net_list->get_net_list()) {
      if (idb_net == nullptr) {
        continue;
      }
      NetRoutingGraph* routing_graph = physical_graph.getNetRoutingGraph(getNormalizedNetName(idb_net->get_net_name()));
      if (routing_graph == nullptr) {
        continue;
      }
      if (idb::IdbRegularWireList* wire_list = idb_net->get_wire_list(); wire_list != nullptr) {
        for (idb::IdbRegularWire* wire : wire_list->get_wire_list()) {
          if (wire == nullptr) {
            continue;
          }
          for (idb::IdbRegularWireSegment* segment : wire->get_segment_list()) {
            if (segment == nullptr || !segment->is_via()) {
              continue;
            }
            for (idb::IdbVia* via : segment->get_via_list()) {
              wrapRoutingDataVia(via, *routing_graph);
            }
          }
        }
      }
    }
  }
}

void LVSInterface::wrapRoutingDataPin(const std::string& net_name, const int32_t net_id, const std::string& terminal_name, idb::IdbPin* pin,
                                      const bool is_power_net, const bool is_ground_net, DefData& def_data)
{
  if (pin == nullptr) {
    return;
  }

  PhysicalGraph& physical_graph = def_data.get_physical_graph();
  NetRoutingGraph* routing_graph = physical_graph.getNetRoutingGraph(net_id);
  if (routing_graph == nullptr) {
    return;
  }
  if (terminal_name.empty()) {
    return;
  }
  if (is_power_net || is_ground_net) {
    def_data.get_terminal_connect_type_map()[terminal_name] = is_power_net ? ConnectType::kPower : ConnectType::kGround;
    def_data.get_pg_terminal_net_map()[terminal_name] = net_name;
  }
  // Well/implant terminals have no metal connection to the routing graph.
  // Keep their logical supply assignment, and report the missing extraction
  // coverage separately. Empty, unknown, cut-only, and mixed metal pins still
  // participate in PDN checks so malformed or disconnected power pins fail.
  bool substrate_only = !pin->get_port_box_list().empty() && pin->get_via_list().empty();
  for (idb::IdbLayerShape* shape : pin->get_port_box_list()) {
    auto* layer = shape == nullptr ? nullptr : shape->get_layer();
    if (layer == nullptr || shape->get_rect_list().empty()
        || (layer->get_type() != idb::IdbLayerType::kLayerMasterslice && layer->get_type() != idb::IdbLayerType::kLayerImplant)) {
      substrate_only = false;
      break;
    }
  }
  if ((is_power_net || is_ground_net) && substrate_only) {
    physical_graph.get_non_routing_supply_pin_net_map()[terminal_name] = net_name;
    return;
  }
  if (!pin->is_io_pin()) {
    if (is_power_net) {
      physical_graph.get_power_instance_pin_net_map()[terminal_name] = net_name;
    } else if (is_ground_net) {
      physical_graph.get_ground_instance_pin_net_map()[terminal_name] = net_name;
    }
    if ((is_power_net || is_ground_net) && pin->get_instance() != nullptr) {
      auto* master = pin->get_instance()->get_cell_master();
      if (master != nullptr && (master->is_io_cell() || (master->is_endcap() && master->get_site() != nullptr && master->get_site()->is_pad_site()))) {
        physical_graph.get_io_supply_terminal_set().insert(terminal_name);
      }
    }
  }

  if (routing_graph->get_terminal_shape_idx_map().find(terminal_name) != routing_graph->get_terminal_shape_idx_map().end()) {
    return;
  }
  std::vector<int32_t> terminal_shape_idx_list;
  for (idb::IdbLayerShape* layer_shape : pin->get_port_box_list()) {
    forEachRoutingRect(layer_shape, [&](idb::IdbLayer* layer, const idb::IdbRect& rect) {
      terminal_shape_idx_list.push_back(appendRoutingShape(*routing_graph, wrapRoutingDataShape(layer, rect)));
    });
  }
  for (idb::IdbVia* via : pin->get_via_list()) {
    wrapRoutingDataVia(via, *routing_graph, &terminal_shape_idx_list);
  }
  if (!terminal_shape_idx_list.empty()) {
    routing_graph->get_terminal_shape_idx_map()[terminal_name] = std::move(terminal_shape_idx_list);
  }
}

RoutingShape LVSInterface::wrapRoutingDataShape(idb::IdbLayer* layer, const idb::IdbRect& rect)
{
  RoutingShape routing_shape;
  routing_shape.set_shape(wrapShape(layer->get_id(), rect));
  routing_shape.set_layer_order(layer->get_order());
  return routing_shape;
}

int32_t LVSInterface::appendRoutingShape(NetRoutingGraph& net_routing_graph, RoutingShape routing_shape)
{
  net_routing_graph.get_routing_shape_list().push_back(std::move(routing_shape));
  return static_cast<int32_t>(net_routing_graph.get_routing_shape_list().size()) - 1;
}

void LVSInterface::wrapRoutingDataVia(idb::IdbVia* via, NetRoutingGraph& net_routing_graph, std::vector<int32_t>* shape_idx_sink)
{
  if (via == nullptr) {
    return;
  }

  idb::IdbLayerShape bottom_shape = via->get_bottom_layer_shape();
  idb::IdbLayerShape top_shape = via->get_top_layer_shape();
  if (bottom_shape.get_layer() == nullptr || top_shape.get_layer() == nullptr || !bottom_shape.get_layer()->is_routing()
      || !top_shape.get_layer()->is_routing()) {
    return;
  }

  std::vector<idb::IdbRect*> bottom_rects;
  for (idb::IdbRect* rect : bottom_shape.get_rect_list()) {
    if (rect != nullptr) {
      bottom_rects.push_back(rect);
    }
  }
  std::vector<idb::IdbRect*> top_rects;
  for (idb::IdbRect* rect : top_shape.get_rect_list()) {
    if (rect != nullptr) {
      top_rects.push_back(rect);
    }
  }
  if (bottom_rects.empty() || top_rects.empty()) {
    return;
  }

  std::vector<int32_t> bottom_shape_idx_list;
  bottom_shape_idx_list.reserve(bottom_rects.size());
  for (idb::IdbRect* rect : bottom_rects) {
    bottom_shape_idx_list.push_back(appendRoutingShape(net_routing_graph, wrapRoutingDataShape(bottom_shape.get_layer(), *rect)));
  }
  std::vector<int32_t> top_shape_idx_list;
  top_shape_idx_list.reserve(top_rects.size());
  for (idb::IdbRect* rect : top_rects) {
    top_shape_idx_list.push_back(appendRoutingShape(net_routing_graph, wrapRoutingDataShape(top_shape.get_layer(), *rect)));
  }
  if (shape_idx_sink != nullptr) {
    shape_idx_sink->insert(shape_idx_sink->end(), bottom_shape_idx_list.begin(), bottom_shape_idx_list.end());
    shape_idx_sink->insert(shape_idx_sink->end(), top_shape_idx_list.begin(), top_shape_idx_list.end());
  }

  int32_t primary_bottom_idx = bottom_shape_idx_list.front();
  int32_t primary_top_idx = top_shape_idx_list.front();
  net_routing_graph.get_via_shape_idx_pair_list().emplace_back(primary_bottom_idx, primary_top_idx);
  for (size_t idx = 1; idx < bottom_shape_idx_list.size(); ++idx) {
    net_routing_graph.get_via_shape_idx_pair_list().emplace_back(bottom_shape_idx_list[idx], primary_top_idx);
  }
  for (size_t idx = 1; idx < top_shape_idx_list.size(); ++idx) {
    net_routing_graph.get_via_shape_idx_pair_list().emplace_back(primary_bottom_idx, top_shape_idx_list[idx]);
  }
}

void LVSInterface::wrapSpecialNetTerminalData(idb::IdbDesign* design, DefData& def_data, const WrapConnectivityCache& cache)
{
  if (design == nullptr) {
    return;
  }

  PhysicalGraph& physical_graph = def_data.get_physical_graph();
  if (idb::IdbSpecialNetList* special_net_list = design->get_special_net_list(); special_net_list != nullptr) {
    if (design->get_instance_list() != nullptr) {
      size_t instance_num = design->get_instance_list()->get_instance_list().size();
      physical_graph.get_power_instance_pin_net_map().reserve(instance_num);
      physical_graph.get_ground_instance_pin_net_map().reserve(instance_num);
    }
    for (idb::IdbSpecialNet* special_net : special_net_list->get_net_list()) {
      if (special_net == nullptr) {
        continue;
      }
      std::string net_name = getNormalizedNetName(special_net->get_net_name());
      int32_t net_id = physical_graph.getNetId(net_name);
      bool is_power_net = special_net->is_vdd();
      bool is_ground_net = special_net->is_vss();
      if (is_power_net) {
        physical_graph.get_power_net_name_set().insert(net_name);
      } else if (is_ground_net) {
        physical_graph.get_ground_net_name_set().insert(net_name);
      }

      std::unordered_set<idb::IdbPin*> special_pin_set;
      std::vector<std::pair<std::string, idb::IdbPin*>> pin_list;
      if (idb::IdbPins* io_pin_list = special_net->get_io_pins(); io_pin_list != nullptr) {
        for (idb::IdbPin* pin : io_pin_list->get_pin_list()) {
          if (pin != nullptr && special_pin_set.insert(pin).second) {
            pin_list.emplace_back(getTerminalName(pin), pin);
          }
        }
      }
      if (idb::IdbPins* instance_pin_list = special_net->get_instance_pin_list(); instance_pin_list != nullptr) {
        for (idb::IdbPin* pin : instance_pin_list->get_pin_list()) {
          if (pin != nullptr && special_pin_set.insert(pin).second) {
            pin_list.emplace_back(getTerminalName(pin), pin);
          }
        }
      }
      if (auto iter = cache.wildcard_pins_by_special_net.find(special_net); iter != cache.wildcard_pins_by_special_net.end()) {
        for (idb::IdbPin* pin : iter->second) {
          if (special_pin_set.insert(pin).second) {
            pin_list.emplace_back(getTerminalName(pin), pin);
          }
        }
      }
      NetRoutingGraph* routing_graph = physical_graph.getNetRoutingGraph(net_id);
      if (routing_graph == nullptr) {
        continue;
      }
      routing_graph->get_terminal_shape_idx_map().reserve(pin_list.size());
      std::sort(pin_list.begin(), pin_list.end(), [](const auto& first, const auto& second) { return first.first < second.first; });
      for (auto& [terminal_name, pin] : pin_list) {
        wrapRoutingDataPin(net_name, net_id, terminal_name, pin, is_power_net, is_ground_net, def_data);
      }
    }
  }
}

void LVSInterface::wrapSpecialNetWireData(idb::IdbDesign* design, DefData& def_data)
{
  if (design == nullptr) {
    return;
  }
  PhysicalGraph& physical_graph = def_data.get_physical_graph();
  if (idb::IdbSpecialNetList* special_net_list = design->get_special_net_list(); special_net_list != nullptr) {
    for (idb::IdbSpecialNet* special_net : special_net_list->get_net_list()) {
      if (special_net == nullptr) {
        continue;
      }
      NetRoutingGraph* routing_graph = physical_graph.getNetRoutingGraph(getNormalizedNetName(special_net->get_net_name()));
      if (routing_graph == nullptr) {
        continue;
      }
      if (idb::IdbSpecialWireList* wire_list = special_net->get_wire_list(); wire_list != nullptr) {
        for (idb::IdbSpecialWire* wire : wire_list->get_wire_list()) {
          if (wire == nullptr) {
            continue;
          }
          for (idb::IdbSpecialWireSegment* segment : wire->get_segment_list()) {
            if (segment == nullptr || segment->get_layer() == nullptr || !segment->get_layer()->is_routing()) {
              continue;
            }
            const auto& point_list = segment->get_point_list();
            if (point_list.size() >= 2) {
              auto* routing_layer = dynamic_cast<idb::IdbLayerRouting*>(segment->get_layer());
              int32_t routing_width
                  = segment->get_route_width() > 0 ? segment->get_route_width() : (routing_layer == nullptr ? 0 : std::max(routing_layer->get_width(), 0));
              for (size_t idx = 0; idx + 1 < point_list.size(); ++idx) {
                idb::IdbCoordinate<int32_t>* point_1 = point_list[idx];
                idb::IdbCoordinate<int32_t>* point_2 = point_list[idx + 1];
                if (point_1 == nullptr || point_2 == nullptr) {
                  continue;
                }
                int32_t default_ext_1 = idx > 0 ? routing_width / 2 : 0;
                int32_t default_ext_2 = (idx + 2 < point_list.size()) ? routing_width / 2 : 0;
                idb::IdbRect wire_rect = makeWireRect(*point_1, *point_2, routing_width, segment->get_point_ext(point_1).value_or(default_ext_1),
                                                      segment->get_point_ext(point_2).value_or(default_ext_2));
                appendRoutingShape(*routing_graph, wrapRoutingDataShape(segment->get_layer(), wire_rect));
              }
            }
            if (segment->is_rect() && segment->get_delta_rect() != nullptr) {
              appendRoutingShape(*routing_graph, wrapRoutingDataShape(segment->get_layer(), *segment->get_delta_rect()));
            }
          }
        }
      }
    }
  }
}

void LVSInterface::wrapSpecialNetViaData(idb::IdbDesign* design, DefData& def_data)
{
  if (design == nullptr) {
    return;
  }
  PhysicalGraph& physical_graph = def_data.get_physical_graph();
  if (idb::IdbSpecialNetList* special_net_list = design->get_special_net_list(); special_net_list != nullptr) {
    for (idb::IdbSpecialNet* special_net : special_net_list->get_net_list()) {
      if (special_net == nullptr) {
        continue;
      }
      NetRoutingGraph* routing_graph = physical_graph.getNetRoutingGraph(getNormalizedNetName(special_net->get_net_name()));
      if (routing_graph == nullptr) {
        continue;
      }
      if (idb::IdbSpecialWireList* wire_list = special_net->get_wire_list(); wire_list != nullptr) {
        for (idb::IdbSpecialWire* wire : wire_list->get_wire_list()) {
          if (wire == nullptr) {
            continue;
          }
          for (idb::IdbSpecialWireSegment* segment : wire->get_segment_list()) {
            if (segment != nullptr && segment->is_via()) {
              wrapRoutingDataVia(segment->get_via(), *routing_graph);
            }
          }
        }
      }
    }
  }
}

void LVSInterface::wrapObstacleData(idb::IdbDesign* design, DefData& def_data, bool has_wildcard_pins)
{
  if (design == nullptr || design->get_instance_list() == nullptr) {
    return;
  }

  struct Box2D
  {
    int32_t ll_x, ll_y, ur_x, ur_y;
  };
  struct MasterObsRect
  {
    int32_t layer_idx;
    Box2D box;
  };
  auto to_box = [](const idb::IdbRect& r) -> Box2D {
    return {std::min(r.get_low_x(), r.get_high_x()), std::min(r.get_low_y(), r.get_high_y()), std::max(r.get_low_x(), r.get_high_x()),
            std::max(r.get_low_y(), r.get_high_y())};
  };
  auto subtract_boxes = [](const Box2D& initial, const std::vector<Box2D>& cutouts) {
    std::vector<Box2D> pieces;
    if (initial.ll_x < initial.ur_x && initial.ll_y < initial.ur_y) {
      pieces.push_back(initial);
    }
    std::vector<Box2D> next_pieces;
    for (const Box2D& cut : cutouts) {
      if (pieces.empty() || cut.ll_x >= cut.ur_x || cut.ll_y >= cut.ur_y) {
        continue;
      }
      next_pieces.clear();
      for (const Box2D& p : pieces) {
        int32_t ix0 = std::max(p.ll_x, cut.ll_x), iy0 = std::max(p.ll_y, cut.ll_y);
        int32_t ix1 = std::min(p.ur_x, cut.ur_x), iy1 = std::min(p.ur_y, cut.ur_y);
        if (ix0 >= ix1 || iy0 >= iy1) {
          next_pieces.push_back(p);
          continue;
        }
        if (p.ll_x < ix0) {
          next_pieces.push_back({p.ll_x, p.ll_y, ix0, p.ur_y});
        }
        if (ix1 < p.ur_x) {
          next_pieces.push_back({ix1, p.ll_y, p.ur_x, p.ur_y});
        }
        if (p.ll_y < iy0) {
          next_pieces.push_back({ix0, p.ll_y, ix1, iy0});
        }
        if (iy1 < p.ur_y) {
          next_pieces.push_back({ix0, iy1, ix1, p.ur_y});
        }
      }
      pieces.swap(next_pieces);
    }
    return pieces;
  };
  auto build_master_obs = [&](idb::IdbCellMaster* master) {
    std::unordered_map<int32_t, std::vector<Box2D>> pin_boxes_by_layer;
    auto add_cutout = [&](idb::IdbLayer* layer, const idb::IdbRect& rect) { pin_boxes_by_layer[layer->get_id()].push_back(to_box(rect)); };
    for (idb::IdbTerm* term : master->get_term_list()) {
      if (term == nullptr) {
        continue;
      }
      for (idb::IdbPort* port : term->get_port_list()) {
        if (port == nullptr) {
          continue;
        }
        for (idb::IdbLayerShape* shape : port->get_layer_shape()) {
          forEachRoutingRect(shape, add_cutout);
        }
        for (idb::IdbVia* via : port->get_via_list()) {
          forEachViaEnclosure(via, add_cutout);
        }
      }
    }
    std::vector<MasterObsRect> result;
    const std::vector<Box2D> empty_cuts;
    for (idb::IdbObs* obs : master->get_obs_list()) {
      if (obs == nullptr) {
        continue;
      }
      for (idb::IdbObsLayer* obs_layer : obs->get_obs_layer_list()) {
        idb::IdbLayerShape* shape = obs_layer == nullptr ? nullptr : obs_layer->get_shape();
        if (shape == nullptr || shape->get_layer() == nullptr || !shape->get_layer()->is_routing()) {
          continue;
        }
        int32_t layer_idx = shape->get_layer()->get_id();
        auto pin_iter = pin_boxes_by_layer.find(layer_idx);
        const auto& cutouts = pin_iter == pin_boxes_by_layer.end() ? empty_cuts : pin_iter->second;
        for (idb::IdbRect* rect : shape->get_rect_list()) {
          if (rect != nullptr) {
            for (const Box2D& piece : subtract_boxes(to_box(*rect), cutouts)) {
              result.push_back({layer_idx, piece});
            }
          }
        }
      }
    }
    return result;
  };

  PhysicalGraph& physical_graph = def_data.get_physical_graph();
  std::unordered_map<idb::IdbCellMaster*, std::vector<MasterObsRect>> master_obs_cache;
  for (idb::IdbInstance* instance : design->get_instance_list()->get_instance_list()) {
    if (instance == nullptr || !instance->has_placed() || instance->is_unplaced()) {
      continue;
    }
    int32_t obs_instance_id = -1;
    auto add_obstacle = [&](int32_t layer_idx, const idb::IdbRect& rect) {
      if (obs_instance_id < 0) {
        obs_instance_id = physical_graph.getOrCreateObsInstanceId(getNormalizedInstanceName(instance->get_name()));
      }
      physical_graph.addObstacleShape(wrapShape(layer_idx, rect), obs_instance_id);
    };
    auto* master = instance->get_cell_master();
    auto* coord = instance->get_coordinate();
    if (master != nullptr && coord != nullptr && !master->get_obs_list().empty()) {
      auto [cache_iter, inserted] = master_obs_cache.try_emplace(master);
      if (inserted) {
        cache_iter->second = build_master_obs(master);
      }
      idb::IdbOrientTransform db_transform(instance->get_orient(), coord, master->get_width(), master->get_height());
      for (const MasterObsRect& master_obs : cache_iter->second) {
        idb::IdbRect transformed(master_obs.box.ll_x, master_obs.box.ll_y, master_obs.box.ur_x, master_obs.box.ur_y);
        transformed.moveByStep(coord->get_x(), coord->get_y());
        db_transform.transformRect(&transformed);
        add_obstacle(master_obs.layer_idx, transformed);
      }
    }
    if (instance->get_pin_list() == nullptr) {
      continue;
    }
    for (idb::IdbPin* pin : instance->get_pin_list()->get_pin_list()) {
      if (pin == nullptr || pin->get_term() == nullptr || pin->get_term()->is_pdn() || pin->get_net() != nullptr || pin->get_special_net() != nullptr
          || (has_wildcard_pins && design->findSpecialNetForInstancePin(pin) != nullptr)) {
        continue;
      }
      // IDB pin boxes and vias already use design coordinates.
      auto add_pin_obstacle = [&](idb::IdbLayer* layer, const idb::IdbRect& rect) { add_obstacle(layer->get_id(), rect); };
      for (idb::IdbLayerShape* shape : pin->get_port_box_list()) {
        forEachRoutingRect(shape, add_pin_obstacle);
      }
      for (idb::IdbVia* via : pin->get_via_list()) {
        forEachViaEnclosure(via, add_pin_obstacle);
      }
    }
  }
}

Shape LVSInterface::wrapShape(const int32_t layer_idx, idb::IdbRect idb_rect)
{
  Shape shape;
  shape.set_layer_idx(layer_idx);
  shape.set_ll_x(std::min(idb_rect.get_low_x(), idb_rect.get_high_x()));
  shape.set_ll_y(std::min(idb_rect.get_low_y(), idb_rect.get_high_y()));
  shape.set_ur_x(std::max(idb_rect.get_low_x(), idb_rect.get_high_x()));
  shape.set_ur_y(std::max(idb_rect.get_low_y(), idb_rect.get_high_y()));
  return shape;
}

idb::IdbRect LVSInterface::getPhysicalSegmentRect(idb::IdbRegularWireSegment* idb_segment)
{
  // DEF path RECT coordinates are offsets from the preceding path point, resolved by get_segment_rect().
  return idb_segment->get_segment_rect();
}

std::string LVSInterface::getTerminalName(idb::IdbPin* pin)
{
  if (pin == nullptr) {
    return "";
  }
  if (pin->is_io_pin()) {
    return LVSUTIL.getIOName(getNormalizedIOPinName(pin->get_pin_name()));
  }
  if (idb::IdbInstance* instance = pin->get_instance(); instance != nullptr) {
    return LVSUTIL.getInstancePinName(getNormalizedInstanceName(instance->get_name()), pin->get_pin_name());
  }
  return LVSUTIL.getIOName(getNormalizedIOPinName(pin->get_pin_name()));
}

}  // namespace ilvs
