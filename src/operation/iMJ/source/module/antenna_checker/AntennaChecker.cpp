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

#include "AntennaChecker.hpp"

#include <cstdio>
#include "AntennaKernel.hpp"

#include "ACEdge.hpp"
#include "ACGraphNode.hpp"
#include "ACNormRect.hpp"
#include "ACPinShape.hpp"
#include "ACSegmentTree.hpp"
#include "ACSweepEvent.hpp"
#include "ACUFNode.hpp"
#include "ACUnionFind.hpp"
#include "DataManager.hpp"
#include "GeometryDisplayWriter.h"
#include "IdbDesign.h"
#include "IdbInstance.h"
#include "IdbLayer.h"
#include "IdbLayout.h"
#include "IdbNet.h"
#include "IdbPins.h"
#include "IdbRegularWire.h"
#include "IdbTerm.h"
#include "IdbUnits.h"
#include "IdbVias.h"
#include "ReplayCapture.h"
#include "Utility.hpp"
#include "idm.h"

namespace imj {

// public

void AntennaChecker::initInst()
{
  if (_ac_instance == nullptr) {
    _ac_instance = new AntennaChecker();
  }
}

AntennaChecker& AntennaChecker::getInst()
{
  if (_ac_instance == nullptr) {
    MJLOG.error(Loc::current(), "The instance not initialized!");
    abort();
  }

  return *_ac_instance;
}

void AntennaChecker::destroyInst()
{
  if (_ac_instance != nullptr) {
    delete _ac_instance;
    _ac_instance = nullptr;
  }
}

// function

void AntennaChecker::check(std::map<std::string, std::any> config_map)
{
  Monitor monitor;

  MJLOG.info(Loc::current(), "Starting...");

  ecc::replay::analysisPhase("antenna_check_started", "check antenna");
  ACModel ac_model = initACModel(config_map);
  runACModel(ac_model);
  ecc::replay::analysisPhase("antenna_check_completed", "check antenna");
  reportACModel(ac_model);
  ecc::replay::analysisPhase("antenna_report_completed", "check antenna");

  MJLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

namespace {

void sortViolationsDeterministic(std::vector<ACViolation>& violations)
{
  std::sort(violations.begin(), violations.end(), [](const ACViolation& a, const ACViolation& b) {
    return std::tie(a.net_name, a.layer_name, a.type, a.ratio, a.threshold, a.lx, a.ly, a.hx, a.hy) <
           std::tie(b.net_name, b.layer_name, b.type, b.ratio, b.threshold, b.lx, b.ly, b.hx, b.hy);
  });
}

void resetACRunCounters(ACModel& ac_model)
{
  ac_model.get_signal_net_cnt() = 0;
  ac_model.get_violation_list().clear();
  ac_model.set_violation_num(0);
  ac_model.get_pins_missing_antenna_info().store(0, std::memory_order_relaxed);
  ac_model.get_pins_with_gate_area().store(0, std::memory_order_relaxed);
  ac_model.get_comps_without_gate().store(0, std::memory_order_relaxed);
  ac_model.get_skipped_segments().store(0, std::memory_order_relaxed);
  ac_model.get_conductors_out_of_range().store(0, std::memory_order_relaxed);
  ac_model.get_partial_areas_dropped().store(0, std::memory_order_relaxed);
}

}  // namespace

ACModel AntennaChecker::buildModelForDesign(idb::IdbDesign* design)
{
  ACModel ac_model;
  if (!design || !design->get_layout()) {
    return ac_model;
  }
  int dbu = 0;
  if (design->get_units() != nullptr && design->get_units()->get_micron_dbu() > 0) {
    dbu = design->get_units()->get_micron_dbu();
  } else if (design->get_layout()->get_units() != nullptr && design->get_layout()->get_units()->get_micron_dbu() > 0) {
    dbu = design->get_layout()->get_units()->get_micron_dbu();
  }
  if (dbu > 0) {
    ac_model.get_micron_dbu() = dbu;
  }
  initLayers(ac_model, design);
  return ac_model;
}

std::vector<ACViolation> AntennaChecker::collectDesignViolations(idb::IdbDesign* design, ACModel& ac_model)
{
  resetACRunCounters(ac_model);
  if (!design || !design->get_layout() || ac_model.get_rule_list().empty()) {
    return {};
  }
  idb::IdbNetList* net_list = design->get_net_list();
  if (!net_list) {
    return {};
  }

  // Analyze all non-PDN nets (signal, clock, reset, scan, tie-off, and unspecified USE).
  std::vector<idb::IdbNet*> signal_nets;
  for (idb::IdbNet* net : net_list->get_net_list()) {
    if (net && !net->is_pdn()) {
      signal_nets.push_back(net);
    }
  }
  ac_model.get_signal_net_cnt() = static_cast<int64_t>(signal_nets.size());

  const int nthreads = std::max(1u, std::thread::hardware_concurrency());
  std::vector<std::vector<ACViolation>> local_violations(nthreads);

#pragma omp parallel for schedule(dynamic, 16) num_threads(nthreads)
  for (long long i = 0; i < static_cast<long long>(signal_nets.size()); ++i) {
    const int tid = omp_get_thread_num();
    checkNet(ac_model, design, signal_nets[static_cast<size_t>(i)], local_violations[tid]);
  }

  std::vector<ACViolation>& violation_list = ac_model.get_violation_list();
  for (auto& v : local_violations) {
    violation_list.insert(violation_list.end(), std::make_move_iterator(v.begin()), std::make_move_iterator(v.end()));
  }

  sortViolationsDeterministic(violation_list);
  ac_model.set_violation_num(static_cast<int32_t>(violation_list.size()));
  return violation_list;
}

std::vector<ACViolation> AntennaChecker::collectNetViolations(idb::IdbDesign* design, ACModel& ac_model, idb::IdbNet* net)
{
  std::vector<ACViolation> out;
  if (!design || !net || net->is_pdn() || ac_model.get_rule_list().empty()) {
    return out;
  }
  checkNet(ac_model, design, net, out);
  sortViolationsDeterministic(out);
  return out;
}

// private

ACModel AntennaChecker::initACModel(std::map<std::string, std::any>& config_map)
{
  ACModel ac_model;
  ac_model.get_report_dir() = MJDM.getConfig().ac_temp_directory_path;
  if (Utility::exist(config_map, std::string("-step_json"))) {
    ac_model.get_step_json_path() = Utility::getConfigValue<std::string>(config_map, "-step_json", "");
  }

  if (!config_map.empty() && ac_model.get_step_json_path().empty()) {
    MJLOG.warn(Loc::current(), "The checkAntenna config has not been consumed yet!");
  }

  initDatabaseInfo(ac_model);
  return ac_model;
}

void AntennaChecker::runACModel(ACModel& ac_model)
{
  idb::IdbDesign* design = nullptr;
  if (dmInst != nullptr) {
    auto* def_service = dmInst->get_idb_def_service();
    if (def_service != nullptr) {
      design = def_service->get_design();
    }
  }
  resetACRunCounters(ac_model);

  if (!design || !design->get_layout()) {
    return;
  }

  initLayers(ac_model, design);

  if (ac_model.get_rule_list().empty()) {
    MJLOG.info(Loc::current(), "No antenna rules defined in technology; skipping antenna check");
    return;
  }

  if (!design->get_net_list()) {
    return;
  }

  collectDesignViolations(design, ac_model);

  const int64_t signal_net_cnt = ac_model.get_signal_net_cnt();
  const auto& pins_missing_antenna_info = ac_model.get_pins_missing_antenna_info();
  const auto& pins_with_gate_area = ac_model.get_pins_with_gate_area();
  const auto& comps_without_gate = ac_model.get_comps_without_gate();
  const auto& skipped_segments = ac_model.get_skipped_segments();
  const auto& conductors_out_of_range = ac_model.get_conductors_out_of_range();
  const auto& partial_areas_dropped = ac_model.get_partial_areas_dropped();

  if (pins_missing_antenna_info.load() > 0) {
    MJLOG.warn(Loc::current(), pins_missing_antenna_info.load(),
               " instance pins have no antenna gate/diffusion area annotation; affected nets may be under-checked");
  }

  if (signal_net_cnt > 0 && pins_with_gate_area.load() == 0) {
    MJLOG.warn(Loc::current(), "No instance pin in ", signal_net_cnt,
               " signal nets provided ANTENNAGATEAREA, so no antenna ratio could be evaluated. "
               "A zero violation count here means the check did not run, not that the design is clean.");
  }

  if (comps_without_gate.load() > 0) {
    MJLOG.warn(Loc::current(), comps_without_gate.load(),
               " conductor components had no connected gate state at their layer event and were excluded "
               "from damage accumulation");
  }

  if (conductors_out_of_range.load() > 0) {
    MJLOG.warn(Loc::current(), conductors_out_of_range.load(),
               " pin shapes or wire segments had a layer order outside the technology range and were skipped");
  }

  if (skipped_segments.load() > 0) {
    MJLOG.warn(Loc::current(), skipped_segments.load(), " segments were neither wire nor via and were skipped");
  }

  if (partial_areas_dropped.load() > 0) {
    MJLOG.warn(Loc::current(), partial_areas_dropped.load(),
               " pin partial antenna area annotations referenced invalid/unknown layers and were dropped");
  }
}

void AntennaChecker::reportACModel(const ACModel& ac_model)
{
  MJLOG.info(Loc::current(), "violation count: ", ac_model.get_violation_num());

  writeReport(ac_model);

  MJLOG.info(Loc::current(), "MJ checkAntenna");
  MJLOG.info(Loc::current(), "Found ", ac_model.get_violation_num(), " antenna violations");
}

void AntennaChecker::initDatabaseInfo(ACModel& ac_model)
{
  idb::IdbDesign* design = nullptr;
  if (dmInst != nullptr) {
    auto* def_service = dmInst->get_idb_def_service();
    if (def_service != nullptr) {
      design = def_service->get_design();
    }
  }

  if (design && design->get_layout() && design->get_layout()->get_units()) {
    const int dbu = design->get_layout()->get_units()->get_micron_dbu();
    if (dbu > 0) {
      ac_model.get_micron_dbu() = dbu;
    }
  }
}

void AntennaChecker::initLayers(ACModel& ac_model, idb::IdbDesign* design)
{
  std::vector<ACAntennaRule>& rules = ac_model.get_rule_list();
  std::vector<std::vector<const ACAntennaRule*>>& rule_map = ac_model.get_rule_map();
  std::vector<double>& thickness_by_order = ac_model.get_thickness_by_order();
  std::vector<bool>& conductive_order = ac_model.get_conductive_order();
  int& max_layer_order = ac_model.get_max_layer_order();
  if (!design || !design->get_layout()) {
    return;
  }

  idb::IdbLayers* layers = design->get_layout()->get_layers();
  if (!layers) {
    return;
  }

  rules.clear();
  rule_map.clear();
  thickness_by_order.clear();

  max_layer_order = 0;

  for (idb::IdbLayer* layer : layers->get_layers()) {
    if (layer) {
      max_layer_order = std::max(max_layer_order, static_cast<int>(layer->get_order()));
    }
  }

  // Routing layers
  for (idb::IdbLayer* layer : layers->get_routing_layers()) {
    idb::IdbLayerRouting* routing = dynamic_cast<idb::IdbLayerRouting*>(layer);
    if (routing == nullptr) {
      continue;
    }

    bool has_any_rule = false;

    has_any_rule |= routing->has_antenna_area_ratio();
    has_any_rule |= routing->has_antenna_cum_area_ratio();
    has_any_rule |= routing->has_antenna_area_factor();
    has_any_rule |= routing->has_antenna_side_area_ratio();
    has_any_rule |= routing->has_antenna_cum_side_area_ratio();
    has_any_rule |= routing->has_antenna_side_area_factor();
    has_any_rule |= routing->has_antenna_gate_plus_diff();
    has_any_rule |= routing->has_antenna_area_minus_diff();
    has_any_rule |= routing->has_antenna_diff_area_ratio();
    has_any_rule |= routing->has_antenna_cum_diff_area_ratio();
    has_any_rule |= routing->has_antenna_diff_side_area_ratio();
    has_any_rule |= routing->has_antenna_cum_diff_side_area_ratio();
    has_any_rule |= routing->has_antenna_diff_area_ratio_pwl();
    has_any_rule |= routing->has_antenna_cum_diff_area_ratio_pwl();
    has_any_rule |= routing->has_antenna_diff_side_area_ratio_pwl();
    has_any_rule |= routing->has_antenna_cum_diff_side_area_ratio_pwl();
    has_any_rule |= routing->has_antenna_area_diff_reduce_pwl();
    has_any_rule |= routing->get_antenna_cum_routing_plus_cut();

    if (!has_any_rule) {
      continue;
    }

    ACAntennaRule rule;
    rule.layer_name = routing->get_name();
    rule.layer_order = static_cast<int>(routing->get_order());
    rule.is_routing = true;
    rule.thickness_um = Utility::getRatio(static_cast<int64_t>(routing->get_thickness()), ac_model.get_micron_dbu());

    if (routing->has_antenna_area_ratio()) {
      rule.area_ratio = routing->get_antenna_area_ratio();
    }
    if (routing->has_antenna_cum_area_ratio()) {
      rule.cum_area_ratio = routing->get_antenna_cum_area_ratio();
    }
    if (routing->has_antenna_area_factor()) {
      rule.area_factor = routing->get_antenna_area_factor();
    }

    rule.area_factor_diffuse_only = routing->get_antenna_area_factor_diffuse_only();

    if (routing->has_antenna_side_area_ratio()) {
      rule.side_area_ratio = routing->get_antenna_side_area_ratio();
    }
    if (routing->has_antenna_cum_side_area_ratio()) {
      rule.cum_side_area_ratio = routing->get_antenna_cum_side_area_ratio();
    }
    if (routing->has_antenna_side_area_factor()) {
      rule.side_area_factor = routing->get_antenna_side_area_factor();
    }

    rule.side_area_factor_diffuse_only = routing->get_antenna_side_area_factor_diffuse_only();

    if (routing->has_antenna_gate_plus_diff()) {
      rule.gate_plus_diff = routing->get_antenna_gate_plus_diff();
    }
    if (routing->has_antenna_area_minus_diff()) {
      rule.area_minus_diff = routing->get_antenna_area_minus_diff();
    }
    if (routing->has_antenna_diff_area_ratio()) {
      rule.diff_area_ratio = routing->get_antenna_diff_area_ratio();
    }
    if (routing->has_antenna_cum_diff_area_ratio()) {
      rule.cum_diff_area_ratio = routing->get_antenna_cum_diff_area_ratio();
    }
    if (routing->has_antenna_diff_side_area_ratio()) {
      rule.diff_side_area_ratio = routing->get_antenna_diff_side_area_ratio();
    }
    if (routing->has_antenna_cum_diff_side_area_ratio()) {
      rule.cum_diff_side_area_ratio = routing->get_antenna_cum_diff_side_area_ratio();
    }

    rule.cum_routing_plus_cut = routing->get_antenna_cum_routing_plus_cut();

    if (routing->has_antenna_diff_area_ratio_pwl()) {
      rule.diff_area_ratio_pwl = routing->get_antenna_diff_area_ratio_pwl();
    }
    if (routing->has_antenna_cum_diff_area_ratio_pwl()) {
      rule.cum_diff_area_ratio_pwl = routing->get_antenna_cum_diff_area_ratio_pwl();
    }
    if (routing->has_antenna_diff_side_area_ratio_pwl()) {
      rule.diff_side_area_ratio_pwl = routing->get_antenna_diff_side_area_ratio_pwl();
    }
    if (routing->has_antenna_cum_diff_side_area_ratio_pwl()) {
      rule.cum_diff_side_area_ratio_pwl = routing->get_antenna_cum_diff_side_area_ratio_pwl();
    }
    if (routing->has_antenna_area_diff_reduce_pwl()) {
      rule.area_diff_reduce_pwl = routing->get_antenna_area_diff_reduce_pwl();
    }

    rules.push_back(rule);
  }

  // Cut layers
  for (idb::IdbLayer* layer : layers->get_cut_layers()) {
    idb::IdbLayerCut* cut = dynamic_cast<idb::IdbLayerCut*>(layer);
    if (cut == nullptr) {
      continue;
    }

    bool has_any_rule = false;

    has_any_rule |= cut->has_antenna_area_ratio();
    has_any_rule |= cut->has_antenna_cum_area_ratio();
    has_any_rule |= cut->has_antenna_area_factor();
    has_any_rule |= cut->has_antenna_diff_area_ratio();
    has_any_rule |= cut->has_antenna_cum_diff_area_ratio();
    has_any_rule |= cut->has_antenna_gate_plus_diff();
    has_any_rule |= cut->has_antenna_area_minus_diff();
    has_any_rule |= cut->has_antenna_diff_area_ratio_pwl();
    has_any_rule |= cut->has_antenna_cum_diff_area_ratio_pwl();
    has_any_rule |= cut->has_antenna_area_diff_reduce_pwl();
    has_any_rule |= cut->get_antenna_cum_routing_plus_cut();

    if (!has_any_rule) {
      continue;
    }

    ACAntennaRule rule;
    rule.layer_name = cut->get_name();
    rule.layer_order = static_cast<int>(cut->get_order());
    rule.is_routing = false;

    if (cut->has_antenna_area_factor()) {
      rule.area_factor = cut->get_antenna_area_factor();
    }
    rule.area_factor_diffuse_only = cut->get_antenna_area_factor_diffuse_only();

    if (cut->has_antenna_area_ratio()) {
      rule.area_ratio = cut->get_antenna_area_ratio();
    }
    if (cut->has_antenna_cum_area_ratio()) {
      rule.cum_area_ratio = cut->get_antenna_cum_area_ratio();
    }
    if (cut->has_antenna_diff_area_ratio()) {
      rule.diff_area_ratio = cut->get_antenna_diff_area_ratio();
    }
    if (cut->has_antenna_cum_diff_area_ratio()) {
      rule.cum_diff_area_ratio = cut->get_antenna_cum_diff_area_ratio();
    }
    if (cut->has_antenna_gate_plus_diff()) {
      rule.gate_plus_diff = cut->get_antenna_gate_plus_diff();
    }
    if (cut->has_antenna_area_minus_diff()) {
      rule.area_minus_diff = cut->get_antenna_area_minus_diff();
    }

    rule.cum_routing_plus_cut = cut->get_antenna_cum_routing_plus_cut();

    if (cut->has_antenna_diff_area_ratio_pwl()) {
      rule.diff_area_ratio_pwl = cut->get_antenna_diff_area_ratio_pwl();
    }
    if (cut->has_antenna_cum_diff_area_ratio_pwl()) {
      rule.cum_diff_area_ratio_pwl = cut->get_antenna_cum_diff_area_ratio_pwl();
    }
    if (cut->has_antenna_area_diff_reduce_pwl()) {
      rule.area_diff_reduce_pwl = cut->get_antenna_area_diff_reduce_pwl();
    }

    rules.push_back(rule);
  }

  // Masterslice (POLY) layers
  for (idb::IdbLayer* layer : layers->get_layers()) {
    idb::IdbLayerMasterslice* ms = dynamic_cast<idb::IdbLayerMasterslice*>(layer);
    if (ms == nullptr) {
      continue;
    }

    bool has_any_rule = false;

    has_any_rule |= ms->has_antenna_area_ratio();
    has_any_rule |= ms->has_antenna_cum_area_ratio();
    has_any_rule |= ms->has_antenna_area_factor();
    has_any_rule |= ms->has_antenna_side_area_ratio();
    has_any_rule |= ms->has_antenna_cum_side_area_ratio();
    has_any_rule |= ms->has_antenna_side_area_factor();
    has_any_rule |= ms->has_antenna_gate_plus_diff();
    has_any_rule |= ms->has_antenna_area_minus_diff();
    has_any_rule |= ms->has_antenna_diff_area_ratio();
    has_any_rule |= ms->has_antenna_cum_diff_area_ratio();
    has_any_rule |= ms->has_antenna_diff_side_area_ratio();
    has_any_rule |= ms->has_antenna_cum_diff_side_area_ratio();
    has_any_rule |= ms->has_antenna_diff_area_ratio_pwl();
    has_any_rule |= ms->has_antenna_cum_diff_area_ratio_pwl();
    has_any_rule |= ms->has_antenna_diff_side_area_ratio_pwl();
    has_any_rule |= ms->has_antenna_cum_diff_side_area_ratio_pwl();
    has_any_rule |= ms->has_antenna_area_diff_reduce_pwl();
    has_any_rule |= ms->get_antenna_cum_routing_plus_cut();

    if (!has_any_rule) {
      continue;
    }

    ACAntennaRule rule;
    rule.layer_name = ms->get_name();
    rule.layer_order = static_cast<int>(ms->get_order());
    rule.is_routing = true;
    rule.thickness_um = Utility::getRatio(static_cast<int64_t>(ms->get_thickness()), ac_model.get_micron_dbu());

    if (ms->has_antenna_area_ratio()) {
      rule.area_ratio = ms->get_antenna_area_ratio();
    }
    if (ms->has_antenna_cum_area_ratio()) {
      rule.cum_area_ratio = ms->get_antenna_cum_area_ratio();
    }
    if (ms->has_antenna_area_factor()) {
      rule.area_factor = ms->get_antenna_area_factor();
    }

    rule.area_factor_diffuse_only = ms->get_antenna_area_factor_diffuse_only();

    if (ms->has_antenna_side_area_ratio()) {
      rule.side_area_ratio = ms->get_antenna_side_area_ratio();
    }
    if (ms->has_antenna_cum_side_area_ratio()) {
      rule.cum_side_area_ratio = ms->get_antenna_cum_side_area_ratio();
    }
    if (ms->has_antenna_side_area_factor()) {
      rule.side_area_factor = ms->get_antenna_side_area_factor();
    }

    rule.side_area_factor_diffuse_only = ms->get_antenna_side_area_factor_diffuse_only();

    if (ms->has_antenna_gate_plus_diff()) {
      rule.gate_plus_diff = ms->get_antenna_gate_plus_diff();
    }
    if (ms->has_antenna_area_minus_diff()) {
      rule.area_minus_diff = ms->get_antenna_area_minus_diff();
    }
    if (ms->has_antenna_diff_area_ratio()) {
      rule.diff_area_ratio = ms->get_antenna_diff_area_ratio();
    }
    if (ms->has_antenna_cum_diff_area_ratio()) {
      rule.cum_diff_area_ratio = ms->get_antenna_cum_diff_area_ratio();
    }
    if (ms->has_antenna_diff_side_area_ratio()) {
      rule.diff_side_area_ratio = ms->get_antenna_diff_side_area_ratio();
    }
    if (ms->has_antenna_cum_diff_side_area_ratio()) {
      rule.cum_diff_side_area_ratio = ms->get_antenna_cum_diff_side_area_ratio();
    }

    rule.cum_routing_plus_cut = ms->get_antenna_cum_routing_plus_cut();

    if (ms->has_antenna_diff_area_ratio_pwl()) {
      rule.diff_area_ratio_pwl = ms->get_antenna_diff_area_ratio_pwl();
    }
    if (ms->has_antenna_cum_diff_area_ratio_pwl()) {
      rule.cum_diff_area_ratio_pwl = ms->get_antenna_cum_diff_area_ratio_pwl();
    }
    if (ms->has_antenna_diff_side_area_ratio_pwl()) {
      rule.diff_side_area_ratio_pwl = ms->get_antenna_diff_side_area_ratio_pwl();
    }
    if (ms->has_antenna_cum_diff_side_area_ratio_pwl()) {
      rule.cum_diff_side_area_ratio_pwl = ms->get_antenna_cum_diff_side_area_ratio_pwl();
    }
    if (ms->has_antenna_area_diff_reduce_pwl()) {
      rule.area_diff_reduce_pwl = ms->get_antenna_area_diff_reduce_pwl();
    }

    rules.push_back(rule);
  }

  if (max_layer_order < 0) {
    max_layer_order = 0;
  }

  rule_map.resize(static_cast<size_t>(max_layer_order) + 1);
  thickness_by_order.assign(static_cast<size_t>(max_layer_order) + 1, 0.0);
  conductive_order.assign(static_cast<size_t>(max_layer_order) + 1, false);

  for (const auto& rule : rules) {
    if (rule.layer_order >= 0 && static_cast<size_t>(rule.layer_order) < rule_map.size()) {
      rule_map[rule.layer_order].push_back(&rule);
      conductive_order[rule.layer_order] = true;

      if (rule.is_routing && rule.thickness_um > 0.0 && thickness_by_order[rule.layer_order] <= 0.0) {
        thickness_by_order[rule.layer_order] = rule.thickness_um;
      }
    }
  }
}

void AntennaChecker::checkNet(ACModel& ac_model, idb::IdbDesign* design, idb::IdbNet* net,
                              std::vector<ACViolation>& out_violations)
{
  const auto& conductive_order = ac_model.get_conductive_order();
  const int max_layer_order = ac_model.get_max_layer_order();
  auto& skipped_segments = ac_model.get_skipped_segments();
  auto& conductors_out_of_range = ac_model.get_conductors_out_of_range();
  auto& partial_areas_dropped = ac_model.get_partial_areas_dropped();
  if (net == nullptr) {
    return;
  }

  const std::string& net_name = net->get_net_name();

  std::vector<ACGraphNode> nodes;
  std::vector<ACEdge> all_edges;

  size_t estimated_nodes = 0;

  if (net->get_instance_pin_list() != nullptr) {
    estimated_nodes += net->get_instance_pin_list()->get_pin_list().size() * 2;
  }

  if (net->get_io_pins() != nullptr) {
    estimated_nodes += net->get_io_pins()->get_pin_list().size() * 2;
  }

  if (net->get_wire_list() != nullptr) {
    estimated_nodes += net->get_wire_list()->get_wire_list().size() * 4;
  }

  estimated_nodes += net->special_wires().size() * 4;
  nodes.reserve(estimated_nodes);
  all_edges.reserve(estimated_nodes * 2);

  auto addEdge = [&](int a, int b, int t) {
    if (a < 0 || b < 0 || a == b) {
      return;
    }
    if (a > b) {
      std::swap(a, b);
    }
    if (t < 0) {
      t = 0;
    }
    if (t > max_layer_order) {
      return;
    }

    all_edges.push_back({a, b, t});
  };

  auto createGateNode = [&](double gate_area, double diff_area, bool provides_diff, idb::IdbPin* pin, bool instance_pin, int pin_id = -1,
                            int layer_order = -1) -> int {
    if (Utility::equalDoubleByError(gate_area, 0.0, MJ_ERROR) &&
        Utility::equalDoubleByError(diff_area, 0.0, MJ_ERROR) && !provides_diff) {
      return -1;
    }

    ACGraphNode n;
    n.id = static_cast<int>(nodes.size());
    n.time = 0;
    n.pin_id = pin_id;
    n.layer_order = layer_order;
    n.is_conductor = false;

    n.gate_area = gate_area;
    n.diff_area = diff_area;
    n.provides_diff = provides_diff || !Utility::equalDoubleByError(diff_area, 0.0, MJ_ERROR);
    if (pin != nullptr) {
      n.pin_name = pin->get_pin_name();
      if (instance_pin && pin->get_instance() != nullptr) {
        n.instance_name = pin->get_instance()->get_name();
      }
    }

    nodes.push_back(std::move(n));
    return static_cast<int>(nodes.size()) - 1;
  };

  auto createConductorNode = [&](int order, bool is_routing, bool is_cut, const std::vector<idb::IdbRect>& rects) -> int {
    if (order < 0 || order > max_layer_order || rects.empty()) {
      return -1;
    }

    ACGraphNode n;
    n.id = static_cast<int>(nodes.size());
    n.time = order;
    n.is_conductor = true;
    n.is_routing = is_routing;
    n.is_cut = is_cut;

    n.shapes.reserve(rects.size());
    for (const auto& r : rects) {
      n.shapes.push_back({order, r});
    }


    nodes.push_back(std::move(n));
    return static_cast<int>(nodes.size()) - 1;
  };

  auto isRoutingLike = [&](idb::IdbLayer* layer, int order) -> bool {
    if (layer == nullptr) {
      return false;
    }
    if (layer->is_routing()) {
      return true;
    }
    if (layer->get_type() == idb::IdbLayerType::kLayerMasterslice && order >= 0 &&
        static_cast<size_t>(order) < conductive_order.size() && conductive_order[order]) {
      return true;
    }
    return false;
  };

  auto createVirtualConductorNode = [&](int order, double area, bool is_routing, bool is_side, bool is_cut) -> int {
    ACGraphNode n;
    n.id = static_cast<int>(nodes.size());
    n.time = order;
    n.is_conductor = true;
    n.is_routing = is_routing;
    n.is_side = is_side;
    n.is_cut = is_cut;
    n.declared_area = area;

    nodes.push_back(std::move(n));
    return static_cast<int>(nodes.size()) - 1;
  };

  int next_pin_id = 0;
  auto processPin = [&](idb::IdbPin* pin, bool instance_pin) {
    if (pin == nullptr) {
      return;
    }

    const int pin_id = next_pin_id++;
    double gate_area = 0.0;
    double diff_area = 0.0;
    bool provides_diff = false;

    readPinAntennaInfo(ac_model, pin, instance_pin, gate_area, diff_area, provides_diff);
    int gate_node = createGateNode(gate_area, diff_area, provides_diff, pin, instance_pin);

    idb::IdbTerm* term = pin->get_term();
    const auto& port_boxes = pin->get_port_box_list();
    std::vector<int> shape_port_indices(port_boxes.size(), 0);
    if (term != nullptr && !term->get_port_list().empty()) {
      size_t total_port_shapes = 0;
      for (idb::IdbPort* port : term->get_port_list()) {
        if (port != nullptr) {
          total_port_shapes += port->get_layer_shape().size();
        }
      }
      if (total_port_shapes == port_boxes.size()) {
        size_t flat_idx = 0;
        int p_idx = 0;
        for (idb::IdbPort* port : term->get_port_list()) {
          if (port != nullptr) {
            for (size_t s = 0; s < port->get_layer_shape().size(); ++s) {
              shape_port_indices[flat_idx++] = p_idx;
            }
          }
          ++p_idx;
        }
      }
    }

    std::vector<ACPinShape> pin_shapes;

    auto pushPinShape = [&](idb::IdbLayerShape* shape, int port_idx) {
      if (shape == nullptr || shape->get_layer() == nullptr) {
        return;
      }
      idb::IdbLayer* layer = shape->get_layer();
      int order = static_cast<int>(layer->get_order());

      if (order < 0 || order > max_layer_order) {
        conductors_out_of_range.fetch_add(1, std::memory_order_relaxed);
        return;
      }

      bool routing = isRoutingLike(layer, order);
      bool cut = layer->is_cut();
      for (idb::IdbRect* r : shape->get_rect_list()) {
        if (r != nullptr) {
          pin_shapes.push_back({port_idx, order, routing, cut, *r});
        }
      }
    };

    for (size_t shape_i = 0; shape_i < port_boxes.size(); ++shape_i) {
      pushPinShape(port_boxes[shape_i], shape_port_indices[shape_i]);
    }

    const auto& pin_vias = pin->get_via_list();
    if (!pin_vias.empty()) {
      std::vector<int> via_port_indices(pin_vias.size(), 0);
      if (term != nullptr && !term->get_port_list().empty()) {
        size_t total_port_vias = 0;
        for (idb::IdbPort* port : term->get_port_list()) {
          if (port != nullptr) {
            total_port_vias += port->get_via_list().size();
          }
        }
        if (total_port_vias == pin_vias.size()) {
          size_t flat_idx = 0;
          int p_idx = 0;
          for (idb::IdbPort* port : term->get_port_list()) {
            if (port != nullptr) {
              for (size_t v = 0; v < port->get_via_list().size(); ++v) {
                via_port_indices[flat_idx++] = p_idx;
              }
            }
            ++p_idx;
          }
        }
      }
      for (size_t via_i = 0; via_i < pin_vias.size(); ++via_i) {
        idb::IdbVia* via = pin_vias[via_i];
        if (via == nullptr) {
          continue;
        }
        const int port_idx = via_port_indices[via_i];
        idb::IdbLayerShape bottom_shape = via->get_bottom_layer_shape();
        idb::IdbLayerShape cut_shape = via->get_cut_layer_shape();
        idb::IdbLayerShape top_shape = via->get_top_layer_shape();
        pushPinShape(&bottom_shape, port_idx);
        pushPinShape(&cut_shape, port_idx);
        pushPinShape(&top_shape, port_idx);
      }
    }

    int first_shape_node = -1;
    std::map<int, int> shape_node_by_order;
    std::vector<std::pair<int, int>> all_shape_nodes;

    if (!pin_shapes.empty()) {
      std::sort(pin_shapes.begin(), pin_shapes.end(), [](const ACPinShape& a, const ACPinShape& b) {
        return std::tie(a.port_idx, a.order) < std::tie(b.port_idx, b.order);
      });

      size_t i = 0;
      while (i < pin_shapes.size()) {
        const int port_idx = pin_shapes[i].port_idx;
        int prev_port_shape = -1;

        while (i < pin_shapes.size() && pin_shapes[i].port_idx == port_idx) {
          int order = pin_shapes[i].order;

          bool routing = false;
          bool cut = false;
          std::vector<idb::IdbRect> rects;

          while (i < pin_shapes.size() && pin_shapes[i].port_idx == port_idx && pin_shapes[i].order == order) {
            routing = routing || pin_shapes[i].routing;
            cut = cut || pin_shapes[i].cut;
            rects.push_back(pin_shapes[i].rect);
            ++i;
          }

          int shape_node = createConductorNode(order, routing, cut, rects);

          if (shape_node >= 0) {
            all_shape_nodes.emplace_back(order, shape_node);
            shape_node_by_order.emplace(order, shape_node);
            if (first_shape_node < 0) {
              first_shape_node = shape_node;
            }
            if (prev_port_shape >= 0) {
              // Shapes of the same LEF PORT are internally connected at the higher layer stage.
              addEdge(prev_port_shape, shape_node, order);
            }
            prev_port_shape = shape_node;
          }

          if (gate_node >= 0 && shape_node >= 0) {
            addEdge(gate_node, shape_node, order);
          }
        }
      }
    }

    auto resolvePinAnchor = [&](int order, int& anchor_order) -> int {
      anchor_order = order;
      if (gate_node >= 0) {
        return gate_node;
      }
      if (auto exact = shape_node_by_order.find(order); exact != shape_node_by_order.end()) {
        return exact->second;
      }
      auto it = shape_node_by_order.lower_bound(order);
      if (it != shape_node_by_order.begin()) {
        auto below = std::prev(it);
        anchor_order = below->first;
        return below->second;
      }
      if (it != shape_node_by_order.end()) {
        anchor_order = it->first;
        return it->second;
      }
      return first_shape_node;
    };

    idb::IdbLayers* layers = (design && design->get_layout()) ? design->get_layout()->get_layers() : nullptr;

    std::map<int, double> qualified_gate_by_order;
    std::map<int, double> qualified_diff_by_order;
    if (term != nullptr && layers != nullptr) {
      for (const auto& [layer_name, area] : term->get_antenna_gate_area_by_layer()) {
        int order = layers->get_layer_order(layer_name);
        if (order >= 0 && order <= max_layer_order) {
          qualified_gate_by_order[order] = area;
        }
      }
      for (const auto& [layer_name, area] : term->get_antenna_diff_area_by_layer()) {
        int order = layers->get_layer_order(layer_name);
        if (order >= 0 && order <= max_layer_order) {
          qualified_diff_by_order[order] = area;
        }
      }
    }

    auto emitQualifiedNode = [&](double g_area, int g_order, double d_area, int d_order, int anchor, int edge_time) {
      const bool has_g = g_order >= 0 && !Utility::equalDoubleByError(g_area, 0.0, MJ_ERROR);
      const bool has_d = d_order >= 0 && !Utility::equalDoubleByError(d_area, 0.0, MJ_ERROR);
      if (has_g && has_d && g_order == d_order) {
        int q_node = createGateNode(g_area, d_area, true, pin, instance_pin, pin_id, g_order);
        if (q_node >= 0) {
          addEdge(q_node, anchor, edge_time);
        }
        return;
      }
      if (has_g) {
        int q_node = createGateNode(g_area, 0.0, false, pin, instance_pin, pin_id, g_order);
        if (q_node >= 0) {
          addEdge(q_node, anchor, edge_time);
        }
      }
      if (has_d) {
        int q_node = createGateNode(0.0, d_area, true, pin, instance_pin, pin_id, d_order);
        if (q_node >= 0) {
          addEdge(q_node, anchor, edge_time);
        }
      }
    };

    // LAYER-qualified gate/diffusion area: attach to every exposed PORT shape of the pin
    // (activating already-reached lower/equal annotations at port_order and higher-stage ones
    // at their annotated order, even without an exposed PORT shape on that higher layer).
    if (!qualified_gate_by_order.empty() || !qualified_diff_by_order.empty()) {
      auto attachQualifiedToAnchor = [&](int anchor, int anchor_order) {
        int best_gate_order = -1;
        double best_gate_area = 0.0;
        for (const auto& [q_order, area] : qualified_gate_by_order) {
          if (q_order <= anchor_order && !Utility::equalDoubleByError(area, 0.0, MJ_ERROR)) {
            best_gate_order = q_order;
            best_gate_area = area;
          }
        }
        int best_diff_order = -1;
        double best_diff_area = 0.0;
        for (const auto& [q_order, area] : qualified_diff_by_order) {
          if (q_order <= anchor_order && !Utility::equalDoubleByError(area, 0.0, MJ_ERROR)) {
            best_diff_order = q_order;
            best_diff_area = area;
          }
        }
        emitQualifiedNode(best_gate_area, best_gate_order, best_diff_area, best_diff_order, anchor, anchor_order);

        std::map<int, std::pair<double, double>> above_by_order;
        for (const auto& [q_order, area] : qualified_gate_by_order) {
          if (q_order > anchor_order) {
            above_by_order[q_order].first = area;
          }
        }
        for (const auto& [q_order, area] : qualified_diff_by_order) {
          if (q_order > anchor_order) {
            above_by_order[q_order].second = area;
          }
        }
        for (const auto& [q_order, areas] : above_by_order) {
          int g_ord = !Utility::equalDoubleByError(areas.first, 0.0, MJ_ERROR) ? q_order : -1;
          int d_ord = !Utility::equalDoubleByError(areas.second, 0.0, MJ_ERROR) ? q_order : -1;
          emitQualifiedNode(areas.first, g_ord, areas.second, d_ord, anchor, q_order);
        }
      };

      if (!all_shape_nodes.empty()) {
        for (const auto& [port_order, shape_node] : all_shape_nodes) {
          attachQualifiedToAnchor(shape_node, port_order);
        }
      } else if (gate_node >= 0) {
        attachQualifiedToAnchor(gate_node, 0);
      }
    }

    if (term != nullptr && (term->has_antenna_partial_metal_area() ||
                            term->has_antenna_partial_metal_side_area() ||
                            term->has_antenna_partial_cut_area())) {
      auto addPartialArea = [&](const std::string& layer_name, double area, bool is_routing, bool is_side, bool is_cut) {
        if (layers == nullptr) {
          partial_areas_dropped.fetch_add(1, std::memory_order_relaxed);
          return;
        }

        int order = layers->get_layer_order(layer_name);
        if (order < 0 || order > max_layer_order) {
          partial_areas_dropped.fetch_add(1, std::memory_order_relaxed);
          return;
        }

        int anchor_order = order;
        int anchor = resolvePinAnchor(order, anchor_order);
        if (anchor < 0) {
          partial_areas_dropped.fetch_add(1, std::memory_order_relaxed);
          return;
        }

        int vnode = createVirtualConductorNode(order, area, is_routing, is_side, is_cut);
        addEdge(anchor, vnode, std::max(order, anchor_order));
        if (anchor_order > order &&
            (!qualified_gate_by_order.empty() || !qualified_diff_by_order.empty())) {
          // If the pin has no port on `order` (first reachable PORT is on `anchor_order`),
          // connect internal metal/cut at `order` to the applicable qualified gate/diff area.
          auto findForPartial = [&](const std::map<int, double>& by_order, int& out_order, double& out_area) {
            out_order = -1;
            out_area = 0.0;
            for (const auto& [q_order, q_area] : by_order) {
              if (q_order <= order && !Utility::equalDoubleByError(q_area, 0.0, MJ_ERROR)) {
                out_order = q_order;
                out_area = q_area;
              }
            }
            if (out_order >= 0) {
              return;
            }
            for (const auto& [q_order, q_area] : by_order) {
              if (q_order > order && q_order <= anchor_order && !Utility::equalDoubleByError(q_area, 0.0, MJ_ERROR)) {
                out_order = q_order;
                out_area = q_area;
                return;
              }
            }
          };
          int p_gate_order = -1;
          double p_gate_area = 0.0;
          int p_diff_order = -1;
          double p_diff_area = 0.0;
          findForPartial(qualified_gate_by_order, p_gate_order, p_gate_area);
          findForPartial(qualified_diff_by_order, p_diff_order, p_diff_area);
          emitQualifiedNode(p_gate_area, p_gate_order, p_diff_area, p_diff_order, vnode, order);
        }
      };

      for (const auto& [layer_name, area] : term->get_antenna_partial_metal_area()) {
        addPartialArea(layer_name, area, true, false, false);
      }
      for (const auto& [layer_name, area] : term->get_antenna_partial_metal_side_area()) {
        addPartialArea(layer_name, area, false, true, false);
      }
      for (const auto& [layer_name, area] : term->get_antenna_partial_cut_area()) {
        addPartialArea(layer_name, area, false, false, true);
      }
    }
  };

  if (net->get_instance_pin_list() != nullptr) {
    for (idb::IdbPin* pin : net->get_instance_pin_list()->get_pin_list()) {
      processPin(pin, true);
    }
  }

  if (net->get_io_pins() != nullptr) {
    for (idb::IdbPin* pin : net->get_io_pins()->get_pin_list()) {
      processPin(pin, false);
    }
  }

  auto addViaShape = [&](idb::IdbLayerShape& shape) {
    auto* layer = shape.get_layer();
    if (!layer || static_cast<int>(layer->get_order()) > max_layer_order) {
      return -1;
    }
    std::vector<idb::IdbRect> rects;
    for (auto* rect : shape.get_rect_list()) {
      if (rect) {
        rects.push_back(*rect);
      }
    }
    return createConductorNode(layer->get_order(), layer->is_routing(), layer->is_cut(), rects);
  };

  net->for_each_segment([&](auto* seg) {
    if (!seg) {
      return;
    }
    std::vector<idb::IdbRect> rects;
    if constexpr (std::is_same_v<decltype(seg), idb::IdbSpecialWireSegment*>) {
      rects = seg->get_metal_rects();
    } else {
      if (dynamic_cast<idb::IdbLayerRouting*>(seg->get_layer())) {
        seg->for_each_wire_rect([&](size_t, const idb::IdbRect& rect) { rects.push_back(rect); });
      }
      if (seg->is_rect() && seg->get_delta_rect()) {
        rects.push_back(seg->get_segment_rect());
      }
    }

    if (!rects.empty()) {
      auto* layer = seg->get_layer();
      const int order = layer ? static_cast<int>(layer->get_order()) : -1;
      if (!layer || !isRoutingLike(layer, order)) {
        skipped_segments.fetch_add(1, std::memory_order_relaxed);
      } else if (order < 0 || order > max_layer_order) {
        conductors_out_of_range.fetch_add(1, std::memory_order_relaxed);
      } else {
        // Let overlap edges establish connectivity. A RECT can be disjoint from the path.
        for (const auto& rect : rects) {
          createConductorNode(order, true, false, {rect});
        }
      }
    } else if (seg->get_via_list().empty()) {
      skipped_segments.fetch_add(1, std::memory_order_relaxed);
    }

    for (auto* via : seg->get_via_list()) {
      if (!via) {
        continue;
      }
      auto bottom = via->get_bottom_layer_shape();
      auto cut = via->get_cut_layer_shape();
      auto top = via->get_top_layer_shape();
      const int b = addViaShape(bottom);
      const int c = addViaShape(cut);
      const int t = addViaShape(top);
      if (b >= 0 && c >= 0) {
        addEdge(b, c, nodes[c].time);
      }
      if (t >= 0 && (c >= 0 || b >= 0)) {
        addEdge(c >= 0 ? c : b, t, nodes[t].time);
      }
    }
  });

  AntennaGraphInput graph;
  graph.net_name = net_name;
  graph.nodes.reserve(nodes.size());
  graph.edges.reserve(all_edges.size());
  for (const auto& node : nodes) {
    AntennaGraphNode normalized{.id = node.id,
                                .time = node.time,
                                .is_conductor = node.is_conductor,
                                .is_routing = node.is_routing,
                                .is_cut = node.is_cut,
                                .is_side = node.is_side,
                                .declared_area = node.declared_area,
                                .gate_area = node.gate_area,
                                .diff_area = node.diff_area,
                                .provides_diff = node.provides_diff,
                                .pin_id = node.pin_id,
                                .layer_order = node.layer_order,
                                .pin_name = node.pin_name,
                                .instance_name = node.instance_name};
    normalized.shapes.reserve(node.shapes.size());
    for (const auto& shape : node.shapes) {
      const auto& rect = shape.rect;
      normalized.shapes.push_back({shape.layer_order, {rect.get_low_x(), rect.get_low_y(), rect.get_high_x(), rect.get_high_y()}});
    }
    graph.nodes.push_back(std::move(normalized));
  }
  for (const auto& edge : all_edges) {
    graph.edges.push_back({edge.a, edge.b, edge.time});
  }
  AntennaKernel::checkNet(ac_model, graph, out_violations);
}

void AntennaChecker::readPinAntennaInfo(ACModel& ac_model, idb::IdbPin* pin, const bool instance_pin, double& gate_area,
                                        double& diff_area, bool& provides_diff)
{
  std::atomic<int64_t>& pins_missing_antenna_info = ac_model.get_pins_missing_antenna_info();
  std::atomic<int64_t>& pins_with_gate_area = ac_model.get_pins_with_gate_area();
  gate_area = 0.0;
  diff_area = 0.0;
  provides_diff = false;

  if (pin == nullptr) {
    return;
  }

  idb::IdbTerm* term = pin->get_term();
  if (term == nullptr) {
    if (instance_pin) {
      pins_missing_antenna_info.fetch_add(1, std::memory_order_relaxed);
    }
    return;
  }

  // Unqualified areas apply on every layer. LAYER-qualified ones apply at their annotated
  // process stage (see processPin), and still count as antenna info for the pin.
  const bool has_layer_gate = term->has_antenna_gate_area_by_layer();
  const bool has_layer_diff = term->has_antenna_diff_area_by_layer();

  if (term->has_antenna_gate_area()) {
    gate_area = term->get_antenna_gate_area();
  }
  if (instance_pin && (term->has_antenna_gate_area() || has_layer_gate)) {
    pins_with_gate_area.fetch_add(1, std::memory_order_relaxed);
  }

  if (term->has_antenna_diff_area()) {
    diff_area = term->get_antenna_diff_area();
  }

  // A pin protects the net only through real diffusion area. An output or an explicit
  // "ANTENNADIFFAREA 0" has none, so it must not select the diode thresholds.
  provides_diff = !Utility::equalDoubleByError(diff_area, 0.0, MJ_ERROR);

  if (instance_pin && !term->has_antenna_gate_area() && !term->has_antenna_diff_area() && !has_layer_gate && !has_layer_diff) {
    pins_missing_antenna_info.fetch_add(1, std::memory_order_relaxed);
  }
}

void AntennaChecker::writeReport(const ACModel& ac_model) const
{
  if (!ac_model.get_report_dir().empty()) {
    std::string report_path = ac_model.get_report_dir() + "/antenna_check.rpt";
    std::ofstream* stream = MJUTIL.getOutputFileStream(report_path);
    *stream << "========================================================================\n";
    *stream << "                      Antenna Violations Report                         \n";
    *stream << "========================================================================\n";
    *stream << "Total Violations: " << ac_model.get_violation_num() << "\n\n";

    if (ac_model.get_violation_num() > 0) {
      *stream << "Areas are in um^2; locations are in um.\n"
              << "Gate pin identifies one gate in the connected component, not every affected gate.\n\n"
              << "Details:\n"
              << "------------------------------------------------------------------------\n";

      for (const ACViolation& violation : ac_model.get_violation_list()) {
        *stream << "Net: " << violation.net_name << " | Layer: " << violation.layer_name << " | Type: " << GetACViolationTypeName()(violation.type) << "\n"
                << "  Ratio: " << violation.ratio << " (Threshold: " << violation.threshold << ")\n";
        if (!violation.pin_name.empty()) {
          *stream << "  Gate pin: " << (violation.instance_name.empty() ? violation.pin_name : violation.instance_name + "/" + violation.pin_name) << "\n";
        }
        *stream << "  Gate area: " << violation.gate_area << " | Diffusion area: " << violation.diff_area << "\n"
                << "  Metal area: " << violation.metal_area << " | Side area: " << violation.side_area << " | Cut area: " << violation.cut_area << "\n"
                << "  Location: (" << violation.lx << ", " << violation.ly << ") to (" << violation.hx << ", " << violation.hy << ")\n\n";
      }
    }
    MJUTIL.closeFileStream(stream);
  }

  if (!ac_model.get_step_json_path().empty()) {
    constexpr size_t kMaxStepPreviewViolations = 100;
    const std::filesystem::path json_path(ac_model.get_step_json_path());
    if (!json_path.parent_path().empty()) {
      std::filesystem::create_directories(json_path.parent_path());
    }
    const auto& violations = ac_model.get_violation_list();
    std::map<std::string, std::map<std::string, int64_t>> distribution_counts;
    nlohmann::json preview_violations = nlohmann::json::array();

    auto build_violation_row = [](const ACViolation& violation) -> nlohmann::json {
      return nlohmann::json{
          {"net", violation.net_name},
          {"layer", violation.layer_name},
          {"type", GetACViolationTypeName()(violation.type)},
          {"pin", violation.pin_name},
          {"instance", violation.instance_name},
          {"ratio", violation.ratio},
          {"threshold", violation.threshold},
          {"gate_area", violation.gate_area},
          {"diffusion_area", violation.diff_area},
          {"metal_area", violation.metal_area},
          {"side_area", violation.side_area},
          {"cut_area", violation.cut_area},
          {"location", {{"lx", violation.lx}, {"ly", violation.ly}, {"hx", violation.hx}, {"hy", violation.hy}}},
      };
    };

    std::string detail_artifact;
    std::ofstream detail_stream;
    if (!ac_model.get_report_dir().empty()) {
      const std::filesystem::path detail_path = std::filesystem::path(ac_model.get_report_dir()) / "antenna_violations.json";
      if (!detail_path.parent_path().empty()) {
        std::filesystem::create_directories(detail_path.parent_path());
      }
      detail_stream.open(detail_path);
      if (detail_stream.is_open()) {
        detail_stream << "{\"schema_version\":1,\"violation_count\":" << violations.size() << ",\"violations\":[";
        std::error_code ec;
        const auto rel = std::filesystem::relative(detail_path, json_path.parent_path(), ec);
        detail_artifact = (!ec && !rel.empty()) ? rel.generic_string() : detail_path.filename().string();
      }
    }

    std::optional<ecc::geometry::GeometryDisplayWriter> binary;
    try {
      auto binary_path = json_path;
      binary_path.replace_extension(".gdisplay");
      using Writer = ecc::geometry::GeometryDisplayWriter;
      binary.emplace(binary_path,
                     nlohmann::json{{"kind", "antenna"},
                                    {"key", "antenna"},
                                    {"label", "Antenna violations"},
                                    {"coordinate_unit", "dbu"},
                                    {"dbu_per_micron", ac_model.get_micron_dbu()}},
                     Writer::Encoding::kRecords);
    } catch (const std::exception& e) {
      std::fprintf(stderr, "Warning: Antenna display export failed: %s\n", e.what());
    } catch (...) {
      std::fputs("Warning: Antenna display export failed\n", stderr);
    }

    for (size_t i = 0; i < violations.size(); ++i) {
      const auto& violation = violations[i];
      const std::string type_name = GetACViolationTypeName()(violation.type);
      ++distribution_counts[type_name][violation.layer_name];

      nlohmann::json row = build_violation_row(violation);
      if (detail_stream.is_open()) {
        if (i > 0) {
          detail_stream << ',';
        }
        detail_stream << '\n' << row.dump();
      }
      if (i < kMaxStepPreviewViolations) {
        preview_violations.push_back(row);
      }
      if (binary) {
        try {
          row["location"] = {{"lx", violation.bbox_lx}, {"ly", violation.bbox_ly}, {"hx", violation.bbox_hx}, {"hy", violation.bbox_hy}};
          binary->record(row);
        } catch (const std::exception& e) {
          binary.reset();
          std::fprintf(stderr, "Warning: Antenna display export failed: %s\n", e.what());
        } catch (...) {
          binary.reset();
          std::fputs("Warning: Antenna display export failed\n", stderr);
        }
      }
    }

    if (detail_stream.is_open()) {
      if (!violations.empty()) {
        detail_stream << '\n';
      }
      detail_stream << "]}\n";
      detail_stream.close();
    }
    if (binary) {
      try {
        binary->finish();
      } catch (const std::exception& e) {
        std::fprintf(stderr, "Warning: Antenna display export failed: %s\n", e.what());
      } catch (...) {
        std::fputs("Warning: Antenna display export failed\n", stderr);
      }
    }

    nlohmann::json distribution = nlohmann::json::object();
    for (const auto& [type_name, layers] : distribution_counts) {
      nlohmann::json layer_obj = nlohmann::json::object();
      for (const auto& [layer_name, count] : layers) {
        layer_obj[layer_name] = {{"number", count}};
      }
      distribution[type_name] = {{"layers", std::move(layer_obj)}};
    }

    nlohmann::json payload = {{"schema_version", 1},
                              {"step", "antenna_check"},
                              {"antenna_check",
                               {{"violation_count", ac_model.get_violation_num()},
                                {"signal_net_count", ac_model.get_signal_net_cnt()},
                                {"pins_missing_antenna_info", ac_model.get_pins_missing_antenna_info().load()},
                                {"pins_with_gate_area", ac_model.get_pins_with_gate_area().load()},
                                {"components_without_gate", ac_model.get_comps_without_gate().load()},
                                {"skipped_segments", ac_model.get_skipped_segments().load()},
                                {"conductors_out_of_range", ac_model.get_conductors_out_of_range().load()},
                                {"partial_areas_dropped", ac_model.get_partial_areas_dropped().load()}}},
                              {"distribution", std::move(distribution)},
                              {"violations", std::move(preview_violations)},
                              {"violations_truncated", violations.size() > kMaxStepPreviewViolations}};
    if (!detail_artifact.empty()) {
      payload["detail_artifact"] = detail_artifact;
    }
    std::ofstream output(json_path);
    if (!output.is_open()) {
      MJLOG.error(Loc::current(), "Failed to write antenna step JSON: ", json_path.string());
      return;
    }
    output << payload.dump(2) << '\n';
    output.close();
    if (!output) {
      MJLOG.warn(Loc::current(), "Failed to finish antenna JSON: ", json_path.string());
      return;
    }
  }
}

AntennaChecker* AntennaChecker::_ac_instance = nullptr;

}  // namespace imj
