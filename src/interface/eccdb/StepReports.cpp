// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#include "StepReports.h"

#include <algorithm>
#include <fstream>
#include <stdexcept>

#include <json.hpp>

#include "CTSAPI.hh"
#include "operation/iRT/source/data_manager/advance/Summary.hpp"
#include "summary/StageSummary.hh"

namespace ecc::scripting {
namespace {

using Json = nlohmann::json;

void writeJson(const std::string& path, const Json& payload)
{
  std::ofstream output(path);
  output << payload.dump(2) << '\n';
  output.close();
  if (!output) {
    throw std::runtime_error("cannot write step JSON: " + path);
  }
}

template <typename T>
Json layerMap(const std::map<int32_t, T>& values)
{
  auto result = Json::object();
  for (const auto& [layer, value] : values) {
    result[std::to_string(layer)] = value;
  }
  return result;
}

template <typename Summary>
Json detailedIterations(const std::map<int32_t, Summary>& iterations)
{
  auto result = Json::array();
  for (const auto& [iter, summary] : iterations) {
    result.push_back({
        {"iter", iter},
        {"routing_wire_length_map", layerMap(summary.routing_wire_length_map)},
        {"total_wire_length", summary.total_wire_length},
        {"cut_via_num_map", layerMap(summary.cut_via_num_map)},
        {"total_via_num", summary.total_via_num},
        {"routing_patch_num_map", layerMap(summary.routing_patch_num_map)},
        {"total_patch_num", summary.total_patch_num},
        {"routing_violation_num_map", layerMap(summary.routing_violation_num_map)},
        {"total_violation_num", summary.total_violation_num},
    });
  }
  return result;
}

template <typename Summary>
Json demandSummary(const Summary& summary)
{
  return {
      {"routing_demand_map", layerMap(summary.routing_demand_map)},
      {"total_demand", summary.total_demand},
      {"routing_overflow_map", layerMap(summary.routing_overflow_map)},
      {"total_overflow", summary.total_overflow},
      {"routing_wire_length_map", layerMap(summary.routing_wire_length_map)},
      {"total_wire_length", summary.total_wire_length},
      {"cut_via_num_map", layerMap(summary.cut_via_num_map)},
      {"total_via_num", summary.total_via_num},
  };
}

}  // namespace

void writeCtsStep(const std::string& path)
{
  const auto summary = icts::CTSAPI::outputSummary();
  writeJson(path, {{"cts",
                    {
                        {"buffer_num", summary.final_clock_buffer_count},
                        {"buffer_area", summary.final_buffer_area_um2 ? Json(*summary.final_buffer_area_um2) : Json(nullptr)},
                        {"clock_path_max_buffer", summary.clock_path_max_buffer},
                        {"clock_path_min_buffer", summary.clock_path_min_buffer},
                        {"total_clock_wirelength", summary.total_clock_network_wirelength_dbu},
                        {"max_clock_wirelength", summary.max_clock_net_wirelength_dbu},
                        {"max_level_of_clock_tree", summary.max_clock_network_level},
                    }}});
}

void writeCtsTiming(const std::string& path)
{
  const auto clocks = icts::CTSAPI::outputClockTiming();
  auto clock_list = Json::array();
  double worst_skew = 0.0;
  double worst_latency = 0.0;
  std::size_t target_unmet = 0;
  for (const auto& clock : clocks) {
    clock_list.push_back({
        {"clock", clock.clock},
        {"sink_count", clock.sink_count},
        {"target_skew_ns", clock.target_skew_ns},
        {"initial_skew_ns", clock.initial_skew_ns},
        {"optimized_skew_ns", clock.optimized_skew_ns},
        {"leaf_sink_count", clock.leaf_sink_count},
        {"gate_input_count", clock.gate_input_count},
        {"observed_span_ns", clock.max_insertion_latency_ns - clock.min_insertion_latency_ns},
        {"leaf_skew_ns", clock.leaf_skew_ns},
        {"leaf_target_met", clock.leaf_target_met},
        {"min_insertion_latency_ns", clock.min_insertion_latency_ns},
        {"max_insertion_latency_ns", clock.max_insertion_latency_ns},
        {"mean_insertion_latency_ns", clock.mean_insertion_latency_ns},
        {"target_met", clock.target_met},
    });
    worst_skew = std::max(worst_skew, clock.optimized_skew_ns);
    worst_latency = std::max(worst_latency, clock.max_insertion_latency_ns);
    target_unmet += !clock.target_met;
  }
  Json timing{
      {"schema_version", 1},
      {"analysis_stage", "cts_fast_sta_post_optimization"},
      {"availability", clocks.empty() ? "unavailable" : "available"},
      {"clock_count", clocks.size()},
      {"clocks", std::move(clock_list)},
  };
  if (!clocks.empty()) {
    timing["worst_optimized_skew_ns"] = worst_skew;
    timing["worst_max_insertion_latency_ns"] = worst_latency;
    timing["target_unmet_count"] = target_unmet;
  }
  writeJson(path, timing);
}

void writeRoutingStep(const std::string& path, const irt::Summary& summary)
{
  const auto& sa = summary.sa_summary;
  const auto& pr = summary.pr_summary;
  const auto& ta = summary.ta_summary;
  auto sr = Json::array();
  for (const auto& [iter, stats] : summary.iter_sr_summary_map) {
    auto row = demandSummary(stats);
    row["iter"] = iter;
    sr.push_back(std::move(row));
  }
  Json routing{
      {"PA", detailedIterations(summary.iter_pa_summary_map)},
      {"SA", {{"routing_supply_map", layerMap(sa.routing_supply_map)}, {"total_supply", sa.total_supply}}},
      {"PR", {{"total_demand", pr.total_demand}, {"total_overflow", pr.total_overflow}, {"total_wire_length", pr.total_wire_length}}},
      {"LA", demandSummary(summary.la_summary)},
      {"SR", std::move(sr)},
      {"TA", {{"routing_wire_length_map", layerMap(ta.routing_wire_length_map)}, {"total_wire_length", ta.total_wire_length},
              {"routing_violation_num_map", layerMap(ta.routing_violation_num_map)}, {"total_violation_num", ta.total_violation_num}}},
      {"DR", detailedIterations(summary.iter_dr_summary_map)},
  };
  writeJson(path, {{"routing", std::move(routing)}});
}

}  // namespace ecc::scripting
