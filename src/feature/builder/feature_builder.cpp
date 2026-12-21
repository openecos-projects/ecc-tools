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
/**
 * @file		feature_builder.h
 * @date		13/05/2024
 * @version		0.1
 * @description


        build feature data
 *
 */

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
#include "feature_builder.h"

#include <map>

#include "IdbArea.h"
#include "idm.h"
#include "idm_placement.h"

namespace ecc_feature {

FeatureBuilder::FeatureBuilder()
{
}

FeatureBuilder::~FeatureBuilder()
{
}

DBSummary FeatureBuilder::buildDBSummary()
{
  DBSummary summary_db;
  summary_db.info = buildSummaryInfo();
  summary_db.layout = buildSummaryLayout();
  summary_db.statis = buildSummaryStatis();
  summary_db.instances = buildSummaryInstances();
  summary_db.nets = buildSummaryNets();
  summary_db.layers = buildSummaryLayers();
  summary_db.pins = buildSummaryPins();

  return summary_db;
}

SummaryInfo FeatureBuilder::buildSummaryInfo()
{
  SummaryInfo info;

  info.eda_tool = "ecc";
  info.design_name = dmInst->get_idb_design()->get_design_name();
  info.design_version = dmInst->get_idb_design()->get_version();

  return info;
}

SummaryLayout FeatureBuilder::buildSummaryLayout()
{
  SummaryLayout layout{};

  auto idb_design = dmInst->get_idb_design();
  auto idb_layout = dmInst->get_idb_layout();

  int dbu = idb_design->get_units()->get_micron_dbu() <= 0 ? idb_layout->get_units()->get_micron_dbu()
                                                           : idb_design->get_units()->get_micron_dbu();

  layout.design_dbu = dbu;
  if (dbu <= 0) {
    return layout;
  }
  const auto usage = idm::placementUsage(*idb_layout, *idb_design);
  if (usage.die_physical_occupancy) {
    layout.unplaced_std_cells = usage.unplaced_std_cells;
    layout.unplaced_macros = usage.unplaced_macros;
    layout.placed_macros = usage.placed_macros;
    layout.filler_count = usage.filler_count;
    layout.unplaced_io_pins = usage.unplaced_io_pins;
    layout.macro_overlap_pairs = usage.macro_overlap_pairs;
    layout.macro_halo_conflicts = usage.macro_halo_conflicts;
  }
  const auto area_um2 = [dbu](std::optional<double> area) -> std::optional<double> {
    if (!area) {
      return std::nullopt;
    }
    return *area / dbu / dbu;
  };
  layout.std_cell_demand_area = area_um2(usage.std_cell_demand_area);
  layout.row_area = area_um2(usage.row_area);
  layout.usable_row_area = area_um2(usage.usable_row_area);
  layout.filler_area = area_um2(usage.filler_area);
  layout.overlap_excess_area = area_um2(usage.overlap_excess_area);
  layout.outside_die_area = area_um2(usage.outside_die_area);
  layout.macro_outside_core_area = area_um2(usage.macro_outside_core_area);
  layout.std_cell_outside_core_area = area_um2(usage.std_cell_outside_core_area);
  layout.std_cell_blocked_area = area_um2(usage.std_cell_blocked_area);
  layout.std_cell_off_row_area = area_um2(usage.std_cell_off_row_area);
  layout.uncovered_row_area = area_um2(usage.uncovered_row_area);
  layout.std_cell_utilization = usage.std_cell_utilization;
  layout.core_physical_occupancy = usage.core_physical_occupancy;
  layout.die_physical_occupancy = usage.die_physical_occupancy;
  layout.die_area = dmInst->dieAreaUm();
  layout.die_usage = dmInst->dieUtilization();
  layout.die_bounding_width = ((double) idb_layout->get_die()->get_width()) / dbu;
  layout.die_bounding_height = ((double) idb_layout->get_die()->get_height()) / dbu;
  layout.core_area = dmInst->coreAreaUm();
  layout.core_usage = dmInst->coreUtilization();
  layout.core_bounding_width = ((double) idb_layout->get_core()->get_bounding_box()->get_width()) / dbu;
  layout.core_bounding_height = ((double) idb_layout->get_core()->get_bounding_box()->get_height()) / dbu;

  return layout;
}

SummaryStatis FeatureBuilder::buildSummaryStatis()
{
  SummaryStatis summary_statis;
  std::memset(&summary_statis, 0, sizeof(SummaryStatis));

  auto idb_design = dmInst->get_idb_design();
  auto idb_layout = dmInst->get_idb_layout();

  summary_statis.num_layers = idb_layout->get_layers()->get_layers_num();
  summary_statis.num_layers_routing = idb_layout->get_layers()->get_routing_layers_number();
  summary_statis.num_layers_cut = idb_layout->get_layers()->get_cut_layers_number();
  summary_statis.num_iopins = idb_design->get_io_pin_list()->get_pin_num();
  summary_statis.num_instances = idb_design->get_instance_list()->get_num();
  summary_statis.num_nets = idb_design->get_net_list()->get_num();
  summary_statis.num_pdn = idb_design->get_special_net_list()->get_num();

  return summary_statis;
}

SummaryInstances FeatureBuilder::buildSummaryInstances()
{
  SummaryInstances summary_insts;
  std::memset(&summary_insts, 0, sizeof(SummaryInstances));

  auto idb_design = dmInst->get_idb_design();
  auto idb_layout = dmInst->get_idb_layout();

  int dbu = idb_design->get_units()->get_micron_dbu() <= 0 ? idb_layout->get_units()->get_micron_dbu()
                                                           : idb_design->get_units()->get_micron_dbu();

  const double die_area = dmInst->dieAreaUm();
  const double core_area = dmInst->coreAreaUm();
  auto* instances = idb_design->get_instance_list();
  auto& total = summary_insts.total;
  total.num = instances->get_num();
  total.area = areaMicrons(instances->get_area(), dbu);
  total.pin_num = instances->get_connected_pin_num();

  // The total includes physical cells and IO, unlike Design Layout utilization.
  auto populate = [&](SummaryInstance& group, uint num, uint64_t area, uint pins) {
    group.num = num;
    group.area = areaMicrons(area, dbu);
    group.pin_num = pins;
    group.num_ratio = areaRatio(group.num, total.num);
    group.area_ratio = areaRatio(group.area, total.area);
    group.pin_ratio = areaRatio(group.pin_num, total.pin_num);
    group.die_usage = areaRatio(group.area, die_area);
    group.core_usage = areaRatio(group.area, core_area);
  };
  total.num_ratio = total.area_ratio = total.pin_ratio = 1.0;
  total.die_usage = areaRatio(total.area, die_area);
  total.core_usage = areaRatio(total.area, core_area);
  populate(summary_insts.iopads, instances->get_num_pad(), instances->get_area_pad(), instances->get_iopads_pin_num());
  populate(summary_insts.macros, instances->get_num_block(), instances->get_area_block(), instances->get_macro_pin_num());
  populate(summary_insts.logic, instances->get_num_core_logic(), instances->get_area_core_logic(), instances->get_logic_pin_num());
  populate(summary_insts.clock, instances->get_num_clockcell(), instances->get_area_clock(), instances->get_clock_pin_num());

  return summary_insts;
}

SummaryNets FeatureBuilder::buildSummaryNets()
{
  SummaryNets summary_nets;
  std::memset(&summary_nets, 0, sizeof(SummaryNets));

  auto idb_design = dmInst->get_idb_design();
  auto idb_layout = dmInst->get_idb_layout();

  int dbu = idb_design->get_units()->get_micron_dbu() <= 0 ? idb_layout->get_units()->get_micron_dbu()
                                                           : idb_design->get_units()->get_micron_dbu();

  summary_nets.num_total = idb_design->get_net_list()->get_num();
  summary_nets.num_signal = idb_design->get_net_list()->get_num_signal();
  summary_nets.num_clock = idb_design->get_net_list()->get_num_clock();
  summary_nets.num_pins = idb_design->get_net_list()->get_pin_num();
  summary_nets.num_segment = idb_design->get_net_list()->get_segment_num();
  summary_nets.num_via = idb_design->get_net_list()->get_via_num();
  summary_nets.num_wire = idb_design->get_net_list()->get_segment_wire_num();
  summary_nets.num_patch = idb_design->get_net_list()->get_patch_num();

  summary_nets.wire_len = ((double) dmInst->allNetLength()) / dbu;
  summary_nets.wire_len_signal = ((double) dmInst->getSignalNetListLength()) / dbu;
  summary_nets.ratio_signal = areaRatio(summary_nets.wire_len_signal, summary_nets.wire_len);
  summary_nets.wire_len_clock = ((double) dmInst->getClockNetListLength()) / dbu;
  summary_nets.ratio_clock = areaRatio(summary_nets.wire_len_clock, summary_nets.wire_len);

  return summary_nets;
}

SummaryLayers FeatureBuilder::buildSummaryLayers()
{
  SummaryLayers summary_layers;

  auto idb_design = dmInst->get_idb_design();
  auto idb_layout = dmInst->get_idb_layout();

  int dbu = idb_design->get_units()->get_micron_dbu() <= 0 ? idb_layout->get_units()->get_micron_dbu()
                                                           : idb_design->get_units()->get_micron_dbu();

  std::map<int, SummaryLayerRouting> routing_layer_map;
  std::map<int, SummaryLayerCut> cut_layer_map;

  bool find_routing_layer = false;
  for (auto layer : idb_layout->get_layers()->get_layers()) {
    if (layer->is_routing()) {
      find_routing_layer = true;

      SummaryLayerRouting layer_routing;
      layer_routing.layer_name = layer->get_name();
      layer_routing.layer_order = layer->get_order();
      layer_routing.wire_len = 0;
      layer_routing.wire_num = 0;
      layer_routing.patch_num = 0;

      routing_layer_map.insert(std::make_pair(layer->get_order(), layer_routing));
    }

    if (layer->is_cut() && find_routing_layer) {
      SummaryLayerCut layer_cut;
      layer_cut.layer_name = layer->get_name();
      layer_cut.layer_order = layer->get_order();
      layer_cut.via_num = 0;

      cut_layer_map.insert(std::make_pair(layer->get_order(), layer_cut));
    }
  }

  double wire_total = 0;
  uint64_t via_total = 0;
  for (auto net : idb_design->get_net_list()->get_net_list()) {
    net->for_each_segment([&](auto* segment) {
      if (auto* layer = segment->get_layer(); layer && (segment->is_wire() || segment->is_rect())) {
        auto& stats = routing_layer_map[layer->get_order()];
        stats.wire_num += segment->is_wire();
        stats.patch_num += segment->is_rect();
        const double length = static_cast<double>(segment->length()) / dbu;
        stats.wire_len += length;
        wire_total += length;
      }
      for (auto* via : segment->get_via_list()) {
        if (auto* layer = via ? via->get_cut_layer_shape().get_layer() : nullptr) {
          ++cut_layer_map[layer->get_order()].via_num;
          ++via_total;
        }
      }
    });
  }

  for (auto special_net : idb_design->get_special_net_list()->get_net_list()) {
    for (auto special_wire : special_net->get_wire_list()->get_wire_list()) {
      for (auto special_segment : special_wire->segments()) {
        for (auto* via : special_segment->get_via_list()) {
          if (via == nullptr) {
            ECCLOG.warn(ecc::Loc::current(), "Skip malformed special via segment on net ", special_net->get_net_name(),
                        ": missing via object.");
            continue;
          }

          auto layer_shape = via->get_cut_layer_shape();
          auto* layer = layer_shape.get_layer();
          if (layer == nullptr || layer_shape.get_rect_list_num() == 0) {
            ECCLOG.warn(ecc::Loc::current(), "Skip malformed special via segment on net ", special_net->get_net_name(),
                        ": missing cut-layer shape.");
            continue;
          }

          int order = layer->get_order();
          cut_layer_map[order].via_num += 1;

          via_total += 1;
        }
      }
    }
  }

  for (auto layer_iter = routing_layer_map.begin(); layer_iter != routing_layer_map.end(); layer_iter++) {
    auto layer = (*layer_iter).second;
    layer.wire_ratio = wire_total == 0 ? 0 : ((double) layer.wire_len) / wire_total;
    summary_layers.routing_layers.push_back(layer);
  }

  for (auto layer_iter = cut_layer_map.begin(); layer_iter != cut_layer_map.end(); layer_iter++) {
    auto layer = (*layer_iter).second;
    layer.via_ratio = via_total == 0 ? 0 : ((double) layer.via_num) / via_total;

    summary_layers.cut_layers.push_back(layer);
  }

  summary_layers.num_layers = idb_layout->get_layers()->get_layers_num();
  summary_layers.num_layers_routing = idb_layout->get_layers()->get_routing_layers_number();
  summary_layers.num_layers_cut = idb_layout->get_layers()->get_cut_layers_number();

  return summary_layers;
}

SummaryPins FeatureBuilder::buildSummaryPins()
{
  SummaryPins summary_pins;

  auto idb_design = dmInst->get_idb_design();

  summary_pins.max_fanout = 32;
  for (int i = 0; i <= summary_pins.max_fanout + 1; i++) {
    SummaryPin item;
    memset(&item, 0, sizeof(SummaryPin));
    item.pin_num = i;
    summary_pins.pin_distribution.push_back(item);
  }

  int net_total = idb_design->get_net_list()->get_net_list().size();

  for (auto net : idb_design->get_net_list()->get_net_list()) {
    auto pin_num = net->get_pin_number();
    if (pin_num >= 0 && pin_num <= summary_pins.max_fanout) {
      summary_pins.pin_distribution[pin_num].net_num += 1;
    } else {
      /// add to last item
      summary_pins.pin_distribution[summary_pins.max_fanout + 1].net_num += 1;
    }
  }

  for (int i = 0; i < (int) summary_pins.pin_distribution.size(); i++) {
    summary_pins.pin_distribution[i].net_ratio = areaRatio(summary_pins.pin_distribution[i].net_num, net_total);
  }

  int inst_total = idb_design->get_instance_list()->get_instance_list().size();

  for (auto inst : idb_design->get_instance_list()->get_instance_list()) {
    auto pin_num = inst->get_connected_pin_number();
    if (pin_num >= 0 && pin_num <= summary_pins.max_fanout) {
      summary_pins.pin_distribution[pin_num].inst_num += 1;
    } else {
      /// add to last item
      summary_pins.pin_distribution[summary_pins.max_fanout + 1].inst_num += 1;
    }
  }

  for (int i = 0; i < (int) summary_pins.pin_distribution.size(); i++) {
    summary_pins.pin_distribution[i].inst_ratio = areaRatio(summary_pins.pin_distribution[i].inst_num, inst_total);
  }

  return summary_pins;
}

}  // namespace ecc_feature
