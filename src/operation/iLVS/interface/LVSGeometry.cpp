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
#include <type_traits>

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

bool isPadOrCover(idb::IdbPin* pin)
{
  auto* instance = pin->get_instance();
  auto* master = instance == nullptr ? nullptr : instance->get_cell_master();
  return master != nullptr && (master->is_pad() || master->is_cover());
}

bool touchesInstance(const Shape& shape, idb::IdbInstance* instance, int64_t tolerance)
{
  const auto* box = instance->get_bounding_box();
  return box != nullptr && shape.get_ll_x() <= box->get_high_x() + tolerance && box->get_low_x() <= shape.get_ur_x() + tolerance
         && shape.get_ll_y() <= box->get_high_y() + tolerance && box->get_low_y() <= shape.get_ur_y() + tolerance;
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

bool isCoreOnlyTerm(idb::IdbTerm* term)
{
  if (term == nullptr) {
    return false;
  }
  bool has_core = false;
  bool has_other = false;
  for (idb::IdbPort* port : term->get_port_list()) {
    if (port == nullptr) {
      continue;
    }
    if (port->get_port_class() == idb::IdbPortClass::kCore) {
      has_core = true;
    } else {
      has_other = true;
    }
  }
  return has_core && !has_other;
}

bool isInternalInstancePin(idb::IdbPin* pin)
{
  if (pin == nullptr || pin->is_io_pin()) {
    return false;
  }
  idb::IdbNet* net = pin->get_net();
  if (net == nullptr) {
    return false;
  }
  if (idb::IdbPins* io_pins = net->get_io_pins(); io_pins != nullptr && !io_pins->get_pin_list().empty()) {
    return false;
  }
  idb::IdbPins* inst_pins = net->get_instance_pin_list();
  return inst_pins != nullptr && inst_pins->get_pin_list().size() >= 2;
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
        net_name_list.push_back(cache.getNormalizedNetName(net->get_net_name()));
      }
    }
  }
  if (idb::IdbSpecialNetList* special_net_list = design->get_special_net_list(); special_net_list != nullptr) {
    for (idb::IdbSpecialNet* net : special_net_list->get_net_list()) {
      if (net != nullptr) {
        net_name_list.push_back(cache.getNormalizedNetName(net->get_net_name()));
      }
    }
  }
  net_name_list = Utility::getSortedUniqueList(std::move(net_name_list));
  physical_graph.reserveNetNum(net_name_list.size());
  for (const std::string& net_name : net_name_list) {
    physical_graph.getOrCreateNetId(net_name);
  }

  wrapNetTerminalData(design, def_data, cache);
  wrapSpecialNetTerminalData(design, def_data, cache);
  for (NetRoutingGraph& routing_graph : physical_graph.get_net_routing_graph_list()) {
    routing_graph.set_terminal_routing_shape_num(static_cast<int32_t>(routing_graph.get_routing_shape_list().size()));
  }
  wrapNetWireData(design, def_data, cache);
  wrapSpecialNetWireData(design, def_data, cache);
  wrapNetViaData(design, def_data, cache);
  wrapSpecialNetViaData(design, def_data, cache);
  wrapObstacleData(design, def_data, cache);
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
      std::string net_name = cache.getNormalizedNetName(idb_net->get_net_name());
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
          routing_graph->set_driver_terminal_name(cache.getTerminalName(driving_pin));
        }
      }
      std::vector<std::pair<std::string, idb::IdbPin*>> pin_list;
      if (idb::IdbPins* io_pins = idb_net->get_io_pins(); io_pins != nullptr) {
        for (idb::IdbPin* pin : io_pins->get_pin_list()) {
          pin_list.emplace_back(cache.getTerminalName(pin), pin);
        }
      }
      if (idb::IdbPins* instance_pins = idb_net->get_instance_pin_list(); instance_pins != nullptr) {
        for (idb::IdbPin* pin : instance_pins->get_pin_list()) {
          pin_list.emplace_back(cache.getTerminalName(pin), pin);
        }
      }
      routing_graph->get_terminal_shape_idx_map().reserve(pin_list.size());
      std::sort(pin_list.begin(), pin_list.end(), [](const auto& first, const auto& second) { return first.first < second.first; });
      for (auto& [terminal_name, pin] : pin_list) {
        wrapRoutingDataPin(net_name, net_id, terminal_name, pin, is_power_net, is_ground_net, def_data, cache);
      }
      if (is_pg_net) {
        continue;
      }
      // Borrow access only on dedicated boundary nets. The pad and cover
      // still need a physical path to each other.
      auto io = std::find_if(pin_list.begin(), pin_list.end(), [](const auto& item) { return item.second && item.second->is_io_pin(); });
      if (io == pin_list.end() || pin_list.size() < 2
          || !std::all_of(pin_list.begin(), pin_list.end(), [&](const auto& item) { return &item == &*io || isExternalPadSignalPin(item.second); })) {
        continue;
      }
      auto& terminals = routing_graph->get_terminal_shape_idx_map();
      const auto& boxes = io->second->get_port_box_list();
      const bool portless = boxes.empty() && io->second->get_via_list().empty();
      if (!portless && (idb_net->get_segment_num() != 0 || boxes.empty() || !terminals.contains(io->first))) {
        continue;
      }
      const int32_t tolerance = design->get_layout() ? std::max(1, design->get_layout()->get_munufacture_grid()) : 1;
      size_t box_count = 0;
      for (auto* box : boxes) {
        if (box && box->get_layer()) {
          for (auto* rect : box->get_rect_list()) {
            box_count += rect != nullptr;
          }
        }
      }
      const std::string* donor = nullptr;
      int32_t matched_shape = -1;
      for (const auto& [name, pin] : pin_list) {
        if (pin->is_io_pin() || !terminals.contains(name) || terminals.at(name).empty()) {
          continue;
        }
        if (!portless) {
          const auto& indices = terminals.at(io->first);
          const auto end = indices.begin() + std::min(indices.size(), box_count);
          auto it = std::find_if(indices.begin(), end, [&](int32_t idx) {
            return touchesInstance(routing_graph->get_routing_shape_list()[idx].get_shape(), pin->get_instance(), tolerance);
          });
          if (it == end) {
            continue;
          }
          matched_shape = *it;
        }
        donor = &name;
        if (pin->get_instance()->get_cell_master()->is_cover()) {
          break;
        }
      }
      if (!donor) {
        continue;
      }
      if (portless) {
        terminals[io->first] = terminals.at(*donor);
        if (const auto* ports = routing_graph->findTerminalPorts(*donor)) {
          routing_graph->getOrCreateTerminalPorts(io->first) = *ports;
        }
      } else {
        const auto access = terminals.at(*donor).front();
        terminals.at(io->first).push_back(access);
        if (routing_graph->findTerminalPorts(io->first)) {
          for (auto& group : routing_graph->getOrCreateTerminalPorts(io->first).groups) {
            if (std::find(group.begin(), group.end(), matched_shape) != group.end()) {
              group.push_back(access);
              break;
            }
          }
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
  if (inst == nullptr || !inst->has_placed() || inst->is_unplaced() || master == nullptr || !(master->is_pad() || master->is_cover())) {
    return false;
  }
  idb::IdbTerm* term = pin->get_term();
  if (isSupplyTerm(term)) {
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
  int32_t pin_max_order = -1;
  bool has_opening = false;
  pin->visit_port_shapes([&](const idb::IdbPin::PortShape& port) {
    auto* layer = port.shape->get_layer();
    if (layer && !port.shape->get_rect_list().empty()) {
      if (layer->is_routing()) {
        pin_max_order = std::max<int32_t>(pin_max_order, layer->get_order());
      } else {
        has_opening = true;
      }
    }
  });
  if (has_bump_port || has_opening || (master->is_cover() && (pin_max_order >= 0 || !pin->get_via_list().empty()))) {
    return true;
  }
  if ((has_core_port && !has_unclassified_port) || pin_max_order < 0) {
    return false;
  }

  int32_t cell_max_signal_order = pin_max_order;
  for (idb::IdbTerm* candidate_term : master->get_term_list()) {
    if (candidate_term == nullptr || isSupplyTerm(candidate_term) || isCoreOnlyTerm(candidate_term)) {
      continue;
    }
    if (idb::IdbPin* inst_pin = inst->get_pin_by_term(candidate_term->get_name()); isInternalInstancePin(inst_pin)) {
      continue;
    }
    for (idb::IdbPort* port : candidate_term->get_port_list()) {
      if (port == nullptr || port->get_port_class() == idb::IdbPortClass::kCore) {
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
      if (candidate_pin == nullptr || isSupplyTerm(candidate_pin->get_term()) || isCoreOnlyTerm(candidate_pin->get_term())
          || isInternalInstancePin(candidate_pin)) {
        continue;
      }
      candidate_pin->visit_port_shapes([&](const idb::IdbPin::PortShape& port) {
        if (port.shape != nullptr && port.shape->get_layer() != nullptr && port.shape->get_layer()->is_routing()
            && !port.shape->get_rect_list().empty()) {
          cell_max_signal_order = std::max<int32_t>(cell_max_signal_order, port.shape->get_layer()->get_order());
        }
      });
    }
  }
  return pin_max_order >= cell_max_signal_order;
}

void LVSInterface::wrapNetWireData(idb::IdbDesign* design, DefData& def_data, const WrapConnectivityCache& cache)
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
      NetRoutingGraph* routing_graph = physical_graph.getNetRoutingGraph(cache.getNormalizedNetName(idb_net->get_net_name()));
      if (routing_graph == nullptr) {
        continue;
      }
      idb_net->for_each_segment([&](auto* segment) {
        if (!segment || !segment->get_layer() || !segment->get_layer()->is_routing()) {
          return;
        }
        if constexpr (std::is_same_v<decltype(segment), idb::IdbSpecialWireSegment*>) {
          for (const auto& rect : segment->get_metal_rects()) {
            appendRoutingShape(*routing_graph, wrapRoutingDataShape(segment->get_layer(), rect));
          }
        } else {
          segment->for_each_wire_rect([&](size_t, idb::IdbRect rect) { appendRoutingShape(*routing_graph, wrapRoutingDataShape(segment->get_layer(), rect)); });
          if (segment->is_rect() && segment->get_delta_rect() != nullptr) {
            idb::IdbRect patch_rect(segment->get_delta_rect());
            if (idb::IdbCoordinate<int32_t>* anchor = segment->get_point_end(); anchor != nullptr) {
              patch_rect.moveByStep(anchor->get_x(), anchor->get_y());
            }
            appendRoutingShape(*routing_graph, wrapRoutingDataShape(segment->get_layer(), patch_rect));
          }
        }
      });
    }
  }
}

void LVSInterface::wrapNetViaData(idb::IdbDesign* design, DefData& def_data, const WrapConnectivityCache& cache)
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
      NetRoutingGraph* routing_graph = physical_graph.getNetRoutingGraph(cache.getNormalizedNetName(idb_net->get_net_name()));
      if (routing_graph == nullptr) {
        continue;
      }
      idb_net->for_each_segment([&](auto* segment) {
        if (segment) {
          for (auto* via : segment->get_via_list()) {
            wrapRoutingDataVia(via, *routing_graph);
          }
        }
      });
    }
  }
}

bool LVSInterface::WrapConnectivityCache::isInternalSupplyPadFeedthrough(idb::IdbPin* pin, bool is_pg_net,
                                                                         const std::string& net_name) const
{
  if (!is_pg_net || !pin || pin->is_io_pin() || !pin->get_term()) {
    return false;
  }
  auto* inst = pin->get_instance();
  auto* master = inst ? inst->get_cell_master() : nullptr;
  if (!master || !master->is_pad() || !inst->has_placed() || inst->is_unplaced()) {
    return false;
  }

  // A passive pad contact can be untyped. Check both binding paths against
  // the resolved supply, including pins assigned by a wildcard.
  for (auto* other : inst->get_existing_pin_list()->get_pin_list()) {
    if (!other || isSupplyTerm(other->get_term())) {
      continue;
    }
    if (auto* net = other->get_net(); net && getNormalizedNetName(net->get_net_name()) != net_name) {
      return false;
    }
    if (auto* special = getSpecialNet(other); special && getNormalizedNetName(special->get_net_name()) != net_name) {
      return false;
    }
  }

  // In master coordinates a pass-through port contains only full-width
  // bars on one layer. Separate bars can use different layers.
  const int64_t width = master->get_width();
  for (auto* port : pin->get_term()->get_port_list()) {
    if (!port) {
      continue;
    }
    if (!port->get_via_list().empty()) {
      return true;
    }
    idb::IdbLayer* layer = nullptr;
    for (auto* shape : port->get_layer_shape()) {
      if (!shape || !shape->get_layer()) {
        continue;
      }
      for (const auto* rect : shape->get_rect_list()) {
        if (!rect) {
          continue;
        }
        if ((layer && layer != shape->get_layer()) || rect->get_low_x() > 0 || rect->get_high_x() < width) {
          return true;
        }
        layer = shape->get_layer();
      }
    }
  }
  return false;
}

void LVSInterface::wrapRoutingDataPin(const std::string& net_name, const int32_t net_id, const std::string& terminal_name, idb::IdbPin* pin,
                                      const bool is_power_net, const bool is_ground_net, DefData& def_data, const WrapConnectivityCache& cache)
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
  // Well/implant terminals have no metal connection to the routing graph.
  // Keep their logical supply assignment, and report the missing extraction
  // coverage separately. Empty, unknown, cut-only, and mixed metal pins still
  // participate in PDN checks so malformed or disconnected power pins fail.
  bool has_port_shape = false;
  bool has_other_shape = false;
  pin->visit_port_shapes([&](const idb::IdbPin::PortShape& port) {
    has_port_shape = true;
    auto* layer = port.shape->get_layer();
    if (layer == nullptr || port.shape->get_rect_list().empty()
        || (layer->get_type() != idb::IdbLayerType::kLayerMasterslice && layer->get_type() != idb::IdbLayerType::kLayerImplant)) {
      has_other_shape = true;
    }
  });
  const bool boundary_pin = pin->is_io_pin() || isPadOrCover(pin);
  const bool substrate_only
      = has_port_shape && !has_other_shape && pin->get_via_list().empty() && (!boundary_pin || cache.isPhysicalOnlyInstance(pin->get_instance()));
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
  // Projected and cached shapes both follow the non-null layer shapes in
  // port order. Vias follow the same port order in a separate flat list.
  auto* term = pin->get_term();
  NetRoutingGraph::TerminalPorts* ports = nullptr;
  std::vector<size_t> shape_ports, via_ports;
  if (term && term->get_port_number() > 1 && !cache.isInternalSupplyPadFeedthrough(pin, is_power_net || is_ground_net, net_name)) {
    ports = &routing_graph->getOrCreateTerminalPorts(terminal_name);
    ports->must_join_all_ports = pin->is_io_pin();
    for (auto* port : term->get_port_list()) {
      const size_t index = ports->groups.size();
      ports->groups.emplace_back();
      if (port != nullptr) {
        for (auto* shape : port->get_layer_shape()) {
          if (shape != nullptr) {
            shape_ports.push_back(index);
          }
        }
        via_ports.insert(via_ports.end(), port->get_via_list().size(), index);
      }
    }
  }
  std::vector<int32_t> indices;
  size_t shape_index = 0;
  pin->visit_port_shapes([&](const idb::IdbPin::PortShape& port) {
    const size_t group = shape_index < shape_ports.size() ? shape_ports[shape_index] : 0;
    ++shape_index;
    auto* layer = port.shape->get_layer();
    if (!layer || (!layer->is_routing() && !boundary_pin)) {
      return;
    }
    for (auto* rect : port.shape->get_rect_list()) {
      if (!rect) {
        continue;
      }
      auto shape = wrapRoutingDataShape(layer, port.transform(rect));
      if (!layer->is_routing()) {
        shape.get_shape().set_layer_idx(cache.openingLayerId(layer));
      }
      const int32_t idx = appendRoutingShape(*routing_graph, std::move(shape));
      indices.push_back(idx);
      if (ports) {
        ports->groups[group].push_back(idx);
      }
    }
  });
  size_t via_index = 0;
  for (auto* via : pin->get_via_list()) {
    const size_t start = indices.size();
    wrapRoutingDataVia(via, *routing_graph, &indices);
    if (ports) {
      auto& group = ports->groups[via_index < via_ports.size() ? via_ports[via_index] : 0];
      group.insert(group.end(), indices.begin() + start, indices.end());
    }
    ++via_index;
  }
  if (!indices.empty()) {
    routing_graph->get_terminal_shape_idx_map()[terminal_name] = std::move(indices);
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
      std::string net_name = cache.getNormalizedNetName(special_net->get_net_name());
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
            pin_list.emplace_back(cache.getTerminalName(pin), pin);
          }
        }
      }
      if (idb::IdbPins* instance_pin_list = special_net->get_instance_pin_list(); instance_pin_list != nullptr) {
        for (idb::IdbPin* pin : instance_pin_list->get_pin_list()) {
          if (pin != nullptr && special_pin_set.insert(pin).second) {
            pin_list.emplace_back(cache.getTerminalName(pin), pin);
          }
        }
      }
      if (auto iter = cache.wildcard_pins_by_special_net.find(special_net); iter != cache.wildcard_pins_by_special_net.end()) {
        for (idb::IdbPin* pin : iter->second) {
          if (special_pin_set.insert(pin).second) {
            pin_list.emplace_back(cache.getTerminalName(pin), pin);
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
        wrapRoutingDataPin(net_name, net_id, terminal_name, pin, is_power_net, is_ground_net, def_data, cache);
      }
    }
  }
}

void LVSInterface::wrapSpecialNetWireData(idb::IdbDesign* design, DefData& def_data, const WrapConnectivityCache& cache)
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
      NetRoutingGraph* routing_graph = physical_graph.getNetRoutingGraph(cache.getNormalizedNetName(special_net->get_net_name()));
      if (routing_graph == nullptr) {
        continue;
      }
      if (idb::IdbSpecialWireList* wire_list = special_net->get_wire_list(); wire_list != nullptr) {
        for (idb::IdbSpecialWire* wire : wire_list->get_wire_list()) {
          if (wire == nullptr) {
            continue;
          }
          for (idb::IdbSpecialWireSegment* segment : wire->segments()) {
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
            if (segment->is_polygon()) {
              for (const auto& rect : segment->get_metal_rects()) {
                appendRoutingShape(*routing_graph, wrapRoutingDataShape(segment->get_layer(), rect));
              }
            } else if (segment->is_rect() && segment->get_delta_rect() != nullptr) {
              appendRoutingShape(*routing_graph, wrapRoutingDataShape(segment->get_layer(), *segment->get_delta_rect()));
            }
          }
        }
      }
    }
  }
}

void LVSInterface::wrapSpecialNetViaData(idb::IdbDesign* design, DefData& def_data, const WrapConnectivityCache& cache)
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
      NetRoutingGraph* routing_graph = physical_graph.getNetRoutingGraph(cache.getNormalizedNetName(special_net->get_net_name()));
      if (routing_graph == nullptr) {
        continue;
      }
      if (idb::IdbSpecialWireList* wire_list = special_net->get_wire_list(); wire_list != nullptr) {
        for (idb::IdbSpecialWire* wire : wire_list->get_wire_list()) {
          if (wire == nullptr) {
            continue;
          }
          for (idb::IdbSpecialWireSegment* segment : wire->segments()) {
            if (segment != nullptr) {
              for (auto* via : segment->get_via_list()) {
                wrapRoutingDataVia(via, *routing_graph);
              }
            }
          }
        }
      }
    }
  }
}

namespace {

struct Box2D
{
  int32_t ll_x, ll_y, ur_x, ur_y;
  bool overlaps(const Box2D& other) const
  {
    return ll_x < other.ur_x && other.ll_x < ur_x && ll_y < other.ur_y && other.ll_y < ur_y;
  }
};

struct MasterObsRect
{
  idb::IdbLayer* layer;
  Box2D box;
};

struct MasterObs
{
  bool overlay_candidate = false;
  std::vector<MasterObsRect> metal;
  int32_t obs_count = 0;
  std::vector<std::pair<int32_t, int32_t>> via_pairs;
};

Box2D toBox(const idb::IdbRect& r)
{
  return {std::min(r.get_low_x(), r.get_high_x()), std::min(r.get_low_y(), r.get_high_y()), std::max(r.get_low_x(), r.get_high_x()),
          std::max(r.get_low_y(), r.get_high_y())};
}

MasterObs buildMasterObs(idb::IdbCellMaster* master, const std::map<int32_t, int32_t>& routing_layers)
{
  MasterObs result;
  result.overlay_candidate = master->is_cover() || (master->is_pad() && !master->is_pad_filler() && master->get_term_list().empty());
  const auto obstacles = master->get_obs_list();
  if (obstacles.empty()) {
    return result;
  }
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

  std::unordered_map<int32_t, std::vector<Box2D>> pin_boxes_by_layer;
  std::vector<MasterObsRect> pin_metal;
  auto add_cutout = [&](idb::IdbLayer* layer, const idb::IdbRect& rect) {
    const auto box = toBox(rect);
    pin_boxes_by_layer[layer->get_id()].push_back(box);
    if (result.overlay_candidate) {
      pin_metal.push_back({layer, box});
    }
  };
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
  std::map<std::pair<int32_t, int32_t>, std::vector<idb::IdbLayerShape*>> cut_shapes;
  const std::vector<Box2D> empty_cuts;
  for (idb::IdbObs* obs : obstacles) {
    if (obs == nullptr) {
      continue;
    }
    for (idb::IdbObsLayer* obs_layer : obs->get_obs_layer_list()) {
      idb::IdbLayerShape* shape = obs_layer == nullptr ? nullptr : obs_layer->get_shape();
      auto* layer = shape ? shape->get_layer() : nullptr;
      if (layer && result.overlay_candidate && layer->is_cut()) {
        auto upper = routing_layers.upper_bound(layer->get_order());
        if (upper != routing_layers.begin() && upper != routing_layers.end()) {
          const auto lower = std::prev(upper);
          if (lower->first < layer->get_order()) {
            cut_shapes[{lower->second, upper->second}].push_back(shape);
          }
        }
      }
      if (!layer || !layer->is_routing()) {
        continue;
      }
      auto pin_iter = pin_boxes_by_layer.find(layer->get_id());
      const auto& cutouts = pin_iter == pin_boxes_by_layer.end() ? empty_cuts : pin_iter->second;
      for (idb::IdbRect* rect : shape->get_rect_list()) {
        if (rect != nullptr) {
          for (const Box2D& piece : subtract_boxes(toBox(*rect), cutouts)) {
            result.metal.push_back({layer, piece});
          }
        }
      }
    }
  }
  result.obs_count = static_cast<int32_t>(result.metal.size());
  if (cut_shapes.empty()) {
    return result;
  }

  // A cut can land entirely inside a pin cutout. Keep that endpoint as a
  // reference to the pin metal, without emitting a second copy of the pin.
  result.metal.insert(result.metal.end(), pin_metal.begin(), pin_metal.end());
  for (const auto& [layers, shapes] : cut_shapes) {
    // Test each candidate pair once, stopping at the first cut in a dense array.
    auto linked = [&](const Box2D& a, const Box2D& b) {
      for (auto* shape : shapes) {
        for (auto* rect : shape->get_rect_list()) {
          if (rect) {
            const auto cut = toBox(*rect);
            if (cut.overlaps(a) && cut.overlaps(b)) {
              return true;
            }
          }
        }
      }
      return false;
    };
    const auto& metal = result.metal;
    for (int32_t i = 0; i < static_cast<int32_t>(metal.size()); ++i) {
      if (metal[i].layer->get_id() != layers.first) {
        continue;
      }
      for (int32_t j = 0; j < static_cast<int32_t>(metal.size()); ++j) {
        if (metal[j].layer->get_id() == layers.second && metal[i].box.overlaps(metal[j].box) && linked(metal[i].box, metal[j].box)) {
          result.via_pairs.emplace_back(i, j);
        }
      }
    }
  }
  return result;
}

}  // namespace

void LVSInterface::wrapObstacleData(idb::IdbDesign* design, DefData& def_data, const WrapConnectivityCache& cache)
{
  if (design == nullptr || design->get_instance_list() == nullptr) {
    return;
  }

  std::map<int32_t, int32_t> routing_layers;
  if (auto* layers = design->get_layout() ? design->get_layout()->get_layers() : nullptr) {
    for (auto* layer : layers->get_layers()) {
      if (layer && layer->is_routing()) {
        routing_layers.emplace(layer->get_order(), layer->get_id());
      }
    }
  }
  PhysicalGraph& physical_graph = def_data.get_physical_graph();
  std::unordered_map<idb::IdbCellMaster*, MasterObs> master_obs_cache;
  for (idb::IdbInstance* instance : design->get_instance_list()->get_instance_list()) {
    if (instance == nullptr || !instance->has_placed() || instance->is_unplaced()) {
      continue;
    }
    int32_t obs_instance_id = -1;
    auto owner = [&]() {
      if (obs_instance_id < 0) {
        obs_instance_id = physical_graph.getOrCreateObsInstanceId(cache.getNormalizedInstanceName(instance->get_name()));
      }
      return obs_instance_id;
    };
    auto* master = instance->get_cell_master();
    auto [cache_iter, inserted] = master_obs_cache.try_emplace(master);
    if (inserted && master) {
      cache_iter->second = buildMasterObs(master, routing_layers);
    }
    const auto& obs = cache_iter->second;
    const bool passive = obs.overlay_candidate && cache.isPhysicalOnlyInstance(instance);
    const int32_t overlay_id = passive ? physical_graph.addPassiveOverlay(owner()) : -1;
    if (auto* pins = instance->get_pin_list()) {
      for (auto* pin : pins->get_pin_list()) {
        if (!pin || !pin->get_term() || (!passive && isSupplyTerm(pin->get_term())) || pin->get_net() || cache.getSpecialNet(pin)) {
          continue;
        }
        const int32_t id = passive ? overlay_id : physical_graph.addUnconnectedPin(owner());
        wrapRoutingDataPin({}, id, cache.getTerminalName(pin), pin, false, false, def_data, cache);
        auto* routing = physical_graph.getNetRoutingGraph(id);
        routing->set_terminal_routing_shape_num(static_cast<int32_t>(routing->get_routing_shape_list().size()));
      }
    }
    auto* coord = instance->get_coordinate();
    if (!coord || obs.metal.empty()) {
      continue;
    }
    idb::IdbOrientTransform db_transform(instance->get_orient(), coord, master->get_width(), master->get_height());
    auto place = [&](const Box2D& box) {
      idb::IdbRect transformed(box.ll_x, box.ll_y, box.ur_x, box.ur_y);
      transformed.moveByStep(coord->get_x(), coord->get_y());
      db_transform.transformRect(&transformed);
      return transformed;
    };
    auto* overlay = physical_graph.getNetRoutingGraph(overlay_id);
    const int32_t pin_shape_count = overlay ? overlay->get_terminal_routing_shape_num() : 0;
    if (overlay) {
      overlay->get_routing_shape_list().reserve(pin_shape_count + obs.obs_count);
      auto& pairs = overlay->get_via_shape_idx_pair_list();
      pairs.reserve(pairs.size() + obs.via_pairs.size());
    }
    for (int32_t i = 0; i < obs.obs_count; ++i) {
      const auto& metal = obs.metal[i];
      if (overlay) {
        appendRoutingShape(*overlay, wrapRoutingDataShape(metal.layer, place(metal.box)));
      } else {
        physical_graph.addObstacleShape(wrapShape(metal.layer->get_id(), place(metal.box)), owner());
      }
    }
    if (!overlay) {
      continue;
    }
    auto endpoint = [&](int32_t index) -> int32_t {
      if (index < obs.obs_count) {
        return pin_shape_count + index;
      }
      const auto& metal = obs.metal[index];
      const auto box = toBox(place(metal.box));
      for (int32_t i = 0; i < pin_shape_count; ++i) {
        const auto& pin = overlay->get_routing_shape_list()[i].get_shape();
        if (pin.get_layer_idx() == metal.layer->get_id() && pin.get_ll_x() == box.ll_x && pin.get_ll_y() == box.ll_y
            && pin.get_ur_x() == box.ur_x && pin.get_ur_y() == box.ur_y) {
          return i;
        }
      }
      return -1;
    };
    for (const auto& [bottom, top] : obs.via_pairs) {
      const auto lower = endpoint(bottom);
      const auto upper = endpoint(top);
      if (lower >= 0 && upper >= 0) {
        overlay->get_via_shape_idx_pair_list().emplace_back(lower, upper);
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

int32_t LVSInterface::WrapConnectivityCache::openingLayerId(idb::IdbLayer* layer) const
{
  // Keep the low byte of the source ID and disambiguate layers with
  // identical local IDs. Routing layers and the invalid index stay separate.
  auto [it, inserted] = opening_layer_ids.try_emplace(layer, -2 - static_cast<uint8_t>(layer->get_id()));
  if (inserted) {
    while (
        std::any_of(opening_layer_ids.begin(), opening_layer_ids.end(), [&](const auto& item) { return item.first != layer && item.second == it->second; })) {
      it->second -= 256;
    }
  }
  return it->second;
}

std::string LVSInterface::WrapConnectivityCache::getTerminalName(idb::IdbPin* pin) const
{
  if (pin == nullptr) {
    return "";
  }
  if (pin->is_io_pin()) {
    return Utility::getIOName(getNormalizedIOPinName(pin->get_pin_name()));
  }
  if (idb::IdbInstance* instance = pin->get_instance(); instance != nullptr) {
    return Utility::getInstancePinName(getNormalizedInstanceName(instance->get_name()), pin->get_pin_name());
  }
  return Utility::getIOName(getNormalizedIOPinName(pin->get_pin_name()));
}

}  // namespace ilvs
