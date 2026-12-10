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
 * @file ClusterInputPrep.cc
 * @brief Adapt existing Wrapper design, Liberty and placement facts for clustering.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ClusterSynthesizer.hh"
#include "FastSTALiberty.hh"
#include "Logger.hh"
#include "config/Config.hh"
#include "design/Design.hh"
#include "io/Wrapper.hh"
#include "synthesis/model/RouteEstimator.hh"
#include "utility/Utility.hh"

namespace icts::clustering {
namespace {

auto minimumRoutePitch(const ClockWireTechnology* technology) -> double
{
  double pitch = std::numeric_limits<double>::infinity();
  if (technology != nullptr) {
    const std::array layers{technology->horizontal_layer, technology->vertical_layer};
    for (const auto layer : layers) {
      for (const auto& track : technology->layers[layer].tracks) {
        if (track.pitch_dbu > 0) {
          pitch = std::min(pitch, static_cast<double>(track.pitch_dbu));
        }
      }
    }
  }
  // The obstruction router also supports designs with only a DBU grid.
  return std::isfinite(pitch) ? pitch : 1.0;
}

}  // namespace

auto ClusterSynthesizer::prepare(Wrapper& wrapper, const Config& config, Net& root_net, std::span<const ClockLoad> loads, const EdgeValues& source_slew_ns,
                                 const std::string& object_name_prefix, const ScopedElectricalLimits& limits, std::string_view clock_name, bool use_slew_target,
                                 ClusterPreparation* cache, std::string* diagnostic) -> std::optional<ClusterSynthInput>
{
  const auto fail = [&](std::string reason) -> std::optional<ClusterSynthInput> {
    CTSLOG.warn(Loc::current(), "Cluster input preparation: clock=", clock_name, " net=", root_net.get_name(), " ", reason);
    if (diagnostic != nullptr) {
      *diagnostic = std::move(reason);
    }
    return std::nullopt;
  };
  const auto* source = root_net.get_driver();
  if (source == nullptr) {
    return fail("clock source pin is missing");
  }
  ClockPlacementCache standalone_placement;
  std::shared_ptr<const ClusterPhysicalFacts> standalone_physical;
  ClusterPreparation standalone{standalone_placement, standalone_physical, {}, {}, {}};
  auto& facts = cache == nullptr ? standalone : *cache;
  const bool report_memory = !facts.physical;
  const auto placement = facts.placement.spatialEnvironment(wrapper);
  if (report_memory) {
    CTSLOG.info(Loc::current(), "CTS cluster memory: stage=placement_input, rss_mib=", Utility::currentRssMb().value_or(0.0));
  }
  const double cap = config.has_sdc_max_cap() ? config.get_sdc_max_cap_pf() : config.get_max_cap();
  double slew = config.has_sdc_max_transition() ? config.get_sdc_max_transition_ns() : config.get_max_buf_tran();
  if (use_slew_target) {
    if (const auto clock_tran = config.get_sdc_clock_transition_ns(clock_name); clock_tran.has_value() && std::isfinite(*clock_tran) && *clock_tran > 0.0) {
      slew = std::min(slew, *clock_tran);
    }
  }
  if (!placement) {
    return fail("placement: iDB core, row/site, placed footprint or placement restriction is invalid");
  }
  const auto prepared_placement = facts.placement.prepared(wrapper);
  if (report_memory) {
    CTSLOG.info(Loc::current(), "CTS cluster memory: stage=placement_prepared, rss_mib=", Utility::currentRssMb().value_or(0.0));
  }
  if (!prepared_placement) {
    return fail("placement: no valid legalizer environment from the iDB core and row/site grid");
  }
  const auto design_cap = config.has_sdc_max_cap() ? UsableElectricalLimit(config.get_sdc_max_cap_pf()) : std::nullopt;
  const auto design_slew = config.has_sdc_max_transition() ? UsableElectricalLimit(config.get_sdc_max_transition_ns()) : std::nullopt;
  const auto resolve = [&](const Pin& pin, std::optional<double> cap_fallback) -> ClockPinElectricalLimits {
    const auto* inst = pin.get_inst();
    const auto name = Design::getPinFullName(&pin);
    const auto master = inst == nullptr ? std::string{} : inst->get_cell_master();
    return limits.clockPin({name, master, pin.get_name(), pin.is_io()}, wrapper.queryLibertyElectricalPin(master, pin.get_name()), clock_name,
                           UsableElectricalLimit(config.get_max_buf_tran()), cap_fallback, design_slew, design_cap);
  };
  auto source_limits = resolve(*source, UsableElectricalLimit(config.get_max_cap()));
  double source_cap = source_limits.cap_pf.value_or(cap);
  if (!source_limits.cap_forced) {
    for (const auto* load : root_net.get_ignore_loads()) {
      source_cap = std::min(source_cap, resolve(*load, std::nullopt).cap_pf.value_or(source_cap));
    }
  }
  if (use_slew_target) {
    for (auto& edge : source_limits.slew_ns) {
      edge = std::min(edge.value_or(slew), slew);
    }
  }
  if (!facts.physical) {
    const auto width = config.get_wire_width() > 0.0 ? std::optional{config.get_wire_width()} : std::nullopt;
    const auto& layers = config.get_routing_layers();
    if (layers.empty()) {
      return fail("wire RC: no configured routing layers");
    }
    const auto technology = wrapper.queryClockWireTechnology(static_cast<int>(layers.front()), layers);
    ClockRouteSegmentRc route_rc;
    try {
      route_rc = wrapper.queryConfiguredClockRouteSegmentRcAffine(config, technology ? &*technology : nullptr);
    } catch (const CtsError& error) {
      return fail(std::string("wire RC: ") + error.what());
    }
    const std::array coefficients{route_rc.resistance_per_um_ohm, route_rc.capacitance_per_um_pf, route_rc.timing_capacitance_per_um_pf,
                                  route_rc.capacitance_end_pf, route_rc.timing_capacitance_end_pf};
    if (route_rc.dbu_per_um <= 0 || !std::ranges::all_of(coefficients, [](double value) { return std::isfinite(value) && value >= 0.0; })) {
      return fail("wire RC: invalid DBU scale or affine R/C coefficients");
    }
    const auto occupancy = technology ? wrapper.queryClockWireOccupancy(*technology) : nullptr;
    CTSLOG.info(Loc::current(), "CTS cluster memory: stage=wire_occupancy, rss_mib=", Utility::currentRssMb().value_or(0.0));
    auto physical = ClusterPhysicalFacts{
        .route_rc = route_rc,
        .occupancy = occupancy,
        .technology = technology ? std::make_shared<const ClockWireTechnology>(*technology) : nullptr,
        .obstructions = wrapper.queryClockRouteObstructions(layers, width, ClockMacroBypassPolicy::kCapacityAwareUpperBypass),
        .pin_access_obstructions = technology ? wrapper.queryClockPinAccessObstructions(*technology, width) : ClockRouteObstructions{},
        .minimum_route_pitch_dbu = minimumRoutePitch(technology ? &*technology : nullptr),
        .routing = nullptr,
    };
    physical.routing = std::make_shared<const RouteEstimator>(physical.route_rc, physical.obstructions, physical.pin_access_obstructions, physical.occupancy,
                                                              physical.technology);
    facts.physical = std::make_shared<const ClusterPhysicalFacts>(std::move(physical));
    CTSLOG.info(Loc::current(), "CTS cluster memory: stage=cluster_spatial_environment, rss_mib=", Utility::currentRssMb().value_or(0.0));
  }
  const auto& physical = *facts.physical;
  const auto& technology = physical.technology;
  const bool has_existing_branch = std::ranges::any_of(loads, [](const ClockLoad& load) -> bool { return load.kind == LoadKind::kExistingClockBranch; });
  const bool explicit_port_cap = source_limits.cap_forced || limits.hasExplicitPortLimit(SdcElectricalRule::kCapacitance, Design::getPinFullName(source));
  const bool default_port_cap_budget = source->is_io() && source->get_inst() == nullptr && !has_existing_branch && !explicit_port_cap;
  ClusterSynthInput input{
      .root_net = &root_net,
      .loads = {loads.begin(), loads.end()},
      .source = {.point = source->get_location(),
                 .cap_limit_pf = source_cap,
                 .slew_ns = source_slew_ns,
                 .electrical = std::move(source_limits),
                 .default_port_cap_budget = default_port_cap_budget},
      .masters = {},
      .route_rc = physical.route_rc,
      .occupancy = physical.occupancy,
      .technology = physical.technology,
      .obstructions = {},
      .pin_access_obstructions = {},
      .placement = {},
      .shared_placement = placement,
      .prepared_placement = prepared_placement,
      .physical = facts.physical,
      .max_fanout = config.get_max_fanout(),
      .root_ignore_fanout = root_net.get_ignore_loads().size(),
      .max_cap_pf = cap,
      .max_slew_ns = slew,
      .target_skew_ns = config.get_skew_bound(),
      .object_name_prefix = object_name_prefix,
      .minimum_route_pitch_dbu = physical.minimum_route_pitch_dbu,
  };
  if (technology && !technology->vias.empty()) {
    input.source.pin_layers = wrapper.queryClockPinLayers(*source);
    std::map<std::pair<std::string_view, std::string_view>, std::vector<int32_t>> pin_layers;
    const std::string empty_master;
    for (auto& load : input.loads) {
      if (load.pin == nullptr) {
        continue;
      }
      const auto* inst = load.pin->get_inst();
      const auto& master = load.pin->is_io() || inst == nullptr ? empty_master : inst->get_cell_master();
      auto [entry, inserted] = pin_layers.try_emplace({master, load.pin->get_name()});
      if (inserted) {
        entry->second = wrapper.queryClockPinLayers(*load.pin);
      }
      load.access_geom.pin_layers = entry->second;
    }
  }
  if (const auto* inst = source->get_inst(); !source->is_io() && inst != nullptr && (inst->is_buffer() || inst->is_inverter())) {
    std::string_view issue;
    input.source.liberty = FastStaLiberty::extractBufferCell(wrapper, inst->get_cell_master(), &issue);
    if (!input.source.liberty) {
      return fail(inst->get_cell_master() + ": " + std::string(issue));
    }
    if (input.source.liberty->output_port != source->get_name()) {
      return fail(inst->get_cell_master() + ": Liberty output port differs from the root driver pin");
    }
    if (const auto axis = wrapper.queryCellOutPinCapTableAxisMax(inst->get_cell_master())) {
      input.source.cap_limit_pf = std::min(input.source.cap_limit_pf, *axis);
    }
  }
  auto& cached_masters = facts.masters[use_slew_target];
  if (!cached_masters) {
    auto& masters = cached_masters.emplace();
    for (const auto& name : config.get_buffer_types()) {
      std::string_view issue;
      auto liberty = FastStaLiberty::extractBufferCell(wrapper, name, &issue);
      if (!liberty) {
        CTSLOG.warn(Loc::current(), "Cluster driver preparation: master=", name, " ", issue);
        continue;
      }
      auto geometry = wrapper.queryClockBufferGeometry(name, liberty->input_port, liberty->output_port);
      if (!geometry) {
        CTSLOG.warn(Loc::current(), "Cluster driver preparation: master=", name, " LEF pin geometry unavailable for ", liberty->input_port, "/",
                    liberty->output_port);
      } else {
        auto input_layers = wrapper.queryPinRoutingLayers(name, liberty->input_port);
        auto output_layers = wrapper.queryPinRoutingLayers(name, liberty->output_port);
        const auto pin_limits = [&](const std::string& port, std::optional<double> cap_fallback) -> ClockPinElectricalLimits {
          auto result = limits.clockPin({.master = name, .port = port}, wrapper.queryLibertyElectricalPin(name, port), clock_name,
                                        UsableElectricalLimit(config.get_max_buf_tran()), cap_fallback, design_slew, design_cap);
          if (use_slew_target) {
            for (auto& edge : result.slew_ns) {
              edge = std::min(edge.value_or(slew), slew);
            }
          }
          return result;
        };
        auto input_limits = pin_limits(liberty->input_port, std::nullopt);
        auto output_limits = pin_limits(liberty->output_port, UsableElectricalLimit(config.get_max_cap()));
        masters.push_back(
            {std::move(*liberty), std::move(*geometry), std::move(input_layers), std::move(output_layers), std::move(input_limits), std::move(output_limits)});
      }
    }
  }
  if (cached_masters->empty()) {
    return fail("no configured master has both a usable Liberty arc and LEF pin geometry");
  }
  if (cache == nullptr) {
    input.masters = *cached_masters;
  } else {
    auto& timing = facts.timing[use_slew_target];
    if (!timing) {
      if (auto model = StageTimingModel::calibrate(*cached_masters, input.route_rc, input.max_cap_pf, input.max_slew_ns)) {
        timing = std::make_shared<const StageTimingModel>(std::move(*model));
      } else {
        for (const auto& driver : *cached_masters) {
          const auto& cell = driver.liberty;
          const auto& arc = cell.timing_arc;
          CTSLOG.warn(Loc::current(), "Stage timing calibration: master=", cell.cell_master, " library=", cell.library_name,
                      " input_cap_pf=", cell.input_cap_pf, " conditional=", arc.conditional, " when=", arc.when, " positive_unate=", arc.positive_unate,
                      " negative_unate=", arc.negative_unate, " delay_tables=", arc.delay_tables.size(), " slew_tables=", arc.slew_tables.size());
        }
        return fail("StageTimingModel::calibrate: no self-consistent Liberty stage at max_cap_pf=" + std::to_string(input.max_cap_pf)
                    + " max_slew_ns=" + std::to_string(input.max_slew_ns));
      }
      facts.macro_escape_obstacles[use_slew_target] = std::make_shared<const std::vector<Rect<int>>>(CollectMacroEscapeObstacles(*placement, *timing));
    }
    input.timing = timing;
    input.macro_escape_obstacles = facts.macro_escape_obstacles[use_slew_target];
  }
  if (diagnostic != nullptr) {
    diagnostic->clear();
  }
  return input;
}

}  // namespace icts::clustering
