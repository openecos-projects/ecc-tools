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
// WHETHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "QorSummaryBuilder.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "ReportFormatter.hpp"
#include "ReportPathContext.hpp"
#include "ReportPathFilter.hpp"
#include "ReportPathSelector.hpp"
#include "TimingTolerance.hpp"
#include "network/Network.hpp"

namespace ista {
namespace {
std::optional<double> singleCycleFrequency(const TimingPath& path, double period)
{
  const double interval = ReportPathContext::captureEdgeTime(path) - ReportPathContext::launchEdgeTime(path);
  const double adjustment = path.get_required_time_adjustment();
  if (!std::isfinite(period) || period <= kTimingTolerance || !std::isfinite(interval) || std::fabs(interval - period) > kTimingTolerance
      || !std::isfinite(adjustment) || std::fabs(adjustment) > kTimingTolerance)
    return std::nullopt;
  const double effective_period = period - path.get_slack();
  if (!std::isfinite(effective_period) || effective_period <= kTimingTolerance)
    return std::nullopt;
  return 1000.0 / effective_period;
}

void updateMinimum(std::optional<double>& minimum, std::optional<double> candidate)
{
  if (candidate && (!minimum || *candidate < *minimum))
    minimum = candidate;
}
}  // namespace

int32_t QorSummaryBuilder::getFanoutViolationNum()
{
  const std::vector<FanoutCheck>& checks = _database.fanoutChecks();
  return static_cast<int32_t>(std::count_if(checks.begin(), checks.end(), [](const FanoutCheck& check) { return check.violated(); }));
}

std::vector<std::string> QorSummaryBuilder::getQorSortedGroupList(std::map<std::string, double>& value_map)
{
  std::vector<std::string> group_list;
  for (std::pair<const std::string, double>& value_pair : value_map) {
    group_list.push_back(value_pair.first);
  }
  std::sort(group_list.begin(), group_list.end(), [&value_map](std::string& left, std::string& right) {
    if (reportSlackOrder(value_map.at(left)) != reportSlackOrder(value_map.at(right))) {
      return reportSlackOrder(value_map.at(left)) < reportSlackOrder(value_map.at(right));
    }
    return left < right;
  });
  return group_list;
}

std::optional<double> QorSummaryBuilder::getQorFrequency(TimingPath& path)
{
  const auto& launch_name = path.get_clock_name();
  const auto& capture_name = path.get_capture_clock_name();
  if (path.get_analysis_type() != AnalysisType::kMax || launch_name.empty() || capture_name.empty())
    return std::nullopt;
  const auto& clocks = _database.sdc().get_clock_map();
  const auto launch = clocks.find(launch_name);
  if (launch == clocks.end())
    return std::nullopt;
  const double period = launch->second.get_period();
  if (launch_name != capture_name) {
    // A virtual IO clock can represent the same cycle as its physical clock.
    const auto capture = clocks.find(capture_name);
    if (capture == clocks.end() || launch->second.isVirtual() == capture->second.isVirtual())
      return std::nullopt;
    const double capture_period = capture->second.get_period();
    if (!std::isfinite(capture_period) || capture_period <= kTimingTolerance || std::fabs(period - capture_period) > kTimingTolerance)
      return std::nullopt;
  }
  return singleCycleFrequency(path, period);
}

std::optional<double> QorSummaryBuilder::getQorReg2RegFrequency(TimingPath& path)
{
  const auto& name = path.get_clock_name();
  if (path.get_analysis_type() != AnalysisType::kMax || name.empty() || name != path.get_capture_clock_name())
    return std::nullopt;
  const auto& clocks = _database.sdc().get_clock_map();
  const auto clock = clocks.find(name);
  if (clock == clocks.end() || clock->second.isVirtual())
    return std::nullopt;

  // Exclude IO without restricting sequential cells to a single output pin.
  ReportPathContext context(_database);
  if (path.get_source_type() == PathSourceType::kInput || path.get_input_delay() || path.get_output_delay() || context.isPort(path.get_start_point())
      || context.isClockSourceStartPoint(path.get_start_point()) || context.isPort(path.get_end_point()))
    return std::nullopt;
  return singleCycleFrequency(path, clock->second.get_period());
}

int32_t QorSummaryBuilder::getQorCellArea()
{
  Database& database = _database;
  double cell_area = 0.0;
  for (std::pair<const std::string, Instance>& instance_pair : database.network().instances()) {
    Instance& instance = database.network().instances()[instance_pair.first];
    std::map<std::string, LibertyCell>& timing_cell_map = database.liberty().get_cell_map();
    if (timing_cell_map.count(instance.get_cell_name()) > 0) {
      cell_area += timing_cell_map[instance.get_cell_name()].get_area();
    }
  }
  return static_cast<int32_t>(cell_area);
}

int32_t QorSummaryBuilder::getQorLeafCellK()
{
  std::size_t leaf_count = 0;
  const auto& cells = _database.liberty().get_cell_map();
  const auto& pins = _database.network().pins();
  for (const auto& [name, instance] : _database.network().instances()) {
    const bool connected = std::any_of(instance.get_pin_name_list().begin(), instance.get_pin_name_list().end(), [&](const std::string& pin_name) {
      const auto pin = pins.find(pin_name);
      return pin != pins.end() && !pin->second.get_net_name(_database.strings()).empty();
    });
    // Exclude empty unresolved physical fillers without altering the design.
    // Keep modeled instances and connected black boxes in the leaf inventory.
    if (cells.count(instance.get_cell_name()) > 0 || connected)
      ++leaf_count;
  }
  return static_cast<int32_t>(leaf_count / 1000);
}
QorSummary QorSummaryBuilder::build(ReportPathSelector& selector)
{
  QorSummary summary;
  Database& database = _database;

  for (PathGroup& timing_path_group : database.pathGroups()) {
    const std::string& group_name = timing_path_group.name();
    std::vector<TimingPath*> setup_timing_path_list = selector.endpointWorstPaths(timing_path_group, DelayType::kMax);
    if (!setup_timing_path_list.empty()) {
      summary.setup_wns_map[group_name] = setup_timing_path_list.front()->get_slack();
      summary.setup_tns_map[group_name] = 0.0;
      summary.setup_nvp_map[group_name] = 0;
      summary.setup_frequency_map[group_name] = getQorFrequency(*setup_timing_path_list.front());
      // An input path can outrank a register path at the same endpoint.
      auto& reg2reg_frequency = summary.setup_reg2reg_frequency_map[group_name];
      for (auto& [endpoint, paths] : timing_path_group.endpointPaths()) {
        for (TimingPath& path : paths)
          updateMinimum(reg2reg_frequency, getQorReg2RegFrequency(path));
      }
      updateMinimum(summary.summary_reg2reg_frequency_mhz, reg2reg_frequency);
      for (TimingPath* timing_path : setup_timing_path_list) {
        if (timing_path->get_slack() < 0.0) {
          summary.setup_tns_map[group_name] += timing_path->get_slack();
          summary.setup_nvp_map[group_name]++;
        }
      }
    }

    std::vector<TimingPath*> hold_timing_path_list = selector.endpointWorstPaths(timing_path_group, DelayType::kMin);
    if (!hold_timing_path_list.empty()) {
      summary.hold_wns_map[group_name] = hold_timing_path_list.front()->get_slack();
      summary.hold_tns_map[group_name] = 0.0;
      summary.hold_nvp_map[group_name] = 0;
      for (TimingPath* timing_path : hold_timing_path_list) {
        if (timing_path->get_slack() < 0.0) {
          summary.hold_tns_map[group_name] += timing_path->get_slack();
          summary.hold_nvp_map[group_name]++;
        }
      }
    }
  }

  for (std::pair<const std::string, double>& setup_wns_pair : summary.setup_wns_map) {
    summary.group_set.insert(setup_wns_pair.first);
  }
  for (std::pair<const std::string, double>& hold_wns_pair : summary.hold_wns_map) {
    summary.group_set.insert(hold_wns_pair.first);
  }

  for (std::string group_name : summary.group_set) {
    if (summary.setup_tns_map.count(group_name) > 0) {
      summary.total_setup_tns += summary.setup_tns_map[group_name];
    }
    if (summary.setup_nvp_map.count(group_name) > 0) {
      summary.total_setup_nvp += summary.setup_nvp_map[group_name];
    }
    if (summary.hold_tns_map.count(group_name) > 0) {
      summary.total_hold_tns += summary.hold_tns_map[group_name];
    }
    if (summary.hold_nvp_map.count(group_name) > 0) {
      summary.total_hold_nvp += summary.hold_nvp_map[group_name];
    }
  }

  summary.setup_group_list = getQorSortedGroupList(summary.setup_wns_map);
  summary.hold_group_list = getQorSortedGroupList(summary.hold_wns_map);
  summary.fanout_violations = getFanoutViolationNum();
  for (const auto& check : database.electricalChecks())
    if (check.violated()) {
      if (check.rule == ElectricalRule::kCapacitance)
        ++summary.capacitance_violations;
      else
        ++summary.transition_violations;
    }
  for (const auto& check : database.clockChecks()) {
    if (check.slack() < -kTimingTolerance) {
      if (check.type == TimingCheckType::kPeriod)
        ++summary.min_period_violations;
      else if (check.type == TimingCheckType::kWidth)
        ++summary.min_pulse_width_violations;
    }
  }
  summary.cell_area = getQorCellArea();
  summary.leaf_cell_k = getQorLeafCellK();
  return summary;
}
}  // namespace ista
