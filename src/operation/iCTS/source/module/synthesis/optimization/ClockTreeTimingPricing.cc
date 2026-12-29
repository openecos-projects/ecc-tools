// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
// ***************************************************************************************
/** @file ClockTreeTimingPricing.cc @brief Net timing pricing helpers. */
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <optional>
#include <ranges>
#include <type_traits>
#include <utility>

#include "ClockTreeModel.hh"
#include "FastSTALiberty.hh"
#include "timing/FastSTADmpCeff.hh"

namespace icts::optimization {
namespace {

auto hasState(unsigned mask, std::size_t index) -> bool
{
  return (mask & (1U << index)) != 0U;
}

struct DriverWaveforms
{
  icts::DriverTiming electrical;
  std::array<std::optional<icts::DriverTiming>, 2> nominal;
  unsigned output_valid = 0U;
};

auto priceDriver(const FastStaLibertyCell* cell, const Signal& input, const ElectricalSlew& electrical, double cap_pf, std::size_t analysis)
    -> std::optional<DriverWaveforms>
{
  const auto kind = analysis == 0U ? FastStaAnalysisKind::kEarly : FastStaAnalysisKind::kLate;
  const auto base = 2U * analysis;
  const auto inverted = static_cast<std::size_t>(cell != nullptr && cell->timing_arc.negative_unate);
  const auto evaluate = [&](const icts::EdgeValues& slew) -> std::optional<icts::DriverTiming> {
    return cell == nullptr ? std::optional<icts::DriverTiming>{{.slew_ns = slew, .worst_slew_ns = slew}}
                           : icts::StageTimingModel::evaluateDriver(*cell, slew, cap_pf, kind);
  };
  const icts::EdgeValues slew{electrical.values[base], electrical.values[base + 1U]};
  const auto timing = evaluate(slew);
  if (!timing)
    return std::nullopt;
  DriverWaveforms result{.electrical = *timing, .nominal = {}};
  for (std::size_t edge = 0; edge < 2U; ++edge) {
    if (hasState(electrical.valid, base + edge))
      result.output_valid |= 1U << (base + (edge ^ inverted));
    const auto state = base + edge;
    const auto local = static_cast<std::size_t>(input.falling[state]);
    if (hasState(input.valid, state) && input.slew[state] != slew[local]) {
      auto nominal_slew = slew;
      nominal_slew[local] = input.slew[state];
      auto& nominal = result.nominal[edge];
      nominal = evaluate(nominal_slew);
      if (!nominal)
        return std::nullopt;
      const auto output = local ^ inverted;
      auto& worst = result.electrical.worst_slew_ns[output];
      worst = std::max(worst, nominal->worst_slew_ns[output]);
    }
  }
  return result;
}

struct NetTimingPricer
{
  template <class Prices, class Cache, class Master>
  static auto run(const Branch& driver, const std::vector<Branch>& nodes, const ClockOptEnv& environment, Prices& prices, Cache* cache,
                  const std::array<bool, 4>& phase, const Master* operating_master) -> std::shared_ptr<const ClockTreeModel::NetTiming>
  {
    const auto load_kind = [](const Branch& load) -> LoadKind {
      if (load.macro) {
        return LoadKind::kSinkMacro;
      }
      return load.endpoint && !load.driver() ? LoadKind::kSinkFF : load.generated ? LoadKind::kBuiltBuffer : LoadKind::kExistingClockBranch;
    };
    const auto receiver_cell = [](const Branch& load) -> const FastStaLibertyCell* {
      return load.inputData().receiver_cell != nullptr ? load.inputData().receiver_cell : load.driverData().cell;
    };
    // Compare the live branches directly. Cache hits need no temporary load
    // roster, and placement/layer mutations invalidate the same keys as misses.
    const auto matches_loads = [&](const std::vector<ClockLoad>& cached, bool compare_receivers) -> bool {
      return std::ranges::equal(cached, driver.driverData().children, [&](const ClockLoad& old, NodeId child) -> bool {
        const auto& load = nodes[child];
        return old.kind == load_kind(load) && old.access_geom.point == load.input && old.access_geom.pin_layers == load.inputData().input_layers.value()
               && old.pin_cap_pf == load.inputData().pin_cap_pf && (!compare_receivers || old.receiver_cell == receiver_cell(load));
      });
    };
    if (cache != nullptr) {
      ++cache->price_queries;
    }
    auto& waveforms = prices.waveforms;
    using NetTimingType = std::decay_t<decltype(*waveforms.front()->timing)>;
    using CachedNetType = std::decay_t<decltype(waveforms.front().value())>;
    using CachedRouteType = std::decay_t<decltype(prices.routes.front().value())>;
    for (auto& entry : waveforms) {
      // Stage response stores relative delays. The upstream arrival increment
      // does not affect its electrical waveform or the extracted RC.
      if (entry && entry->cell == driver.driverData().cell && entry->signal.slew == driver.signal.slew && entry->signal.falling == driver.signal.falling
          && entry->signal.valid == driver.signal.valid && entry->signal.worst_slew == driver.signal.worst_slew && entry->output == driver.driverData().output
          && entry->output_layers == driver.driverData().output_layers.value() && matches_loads(entry->loads, true)) {
        if (cache != nullptr) {
          ++cache->price_hits;
        }
        auto timing = entry->timing;
        if (&entry != &waveforms.front()) {
          std::swap(entry, waveforms.front());
        }
        return timing;
      }
    }
    std::vector<ClockLoad> loads;
    loads.reserve(driver.driverData().children.size());
    double pin_cap_pf = 0.0;

    for (const auto child : driver.driverData().children) {
      const auto& load = nodes[child];
      pin_cap_pf += load.inputData().pin_cap_pf;

      loads.push_back({.kind = load_kind(load),
                       .access_geom = {.point = load.input, .pin_layers = load.inputData().input_layers.value()},
                       .pin_cap_pf = load.inputData().pin_cap_pf,
                       .receiver_cell = receiver_cell(load)});
    }
    const bool detailed_trunk = RequiresDetailedTrunkCap(driver, nodes);
    const bool operating = operating_master && operating_master->hasOperatingLimits();
    const bool check_waveform
        = operating
          || (detailed_trunk && driver.driverData().cell && driver.hasOutputLimit()
              && (environment.checkpoint == Checkpoint::kDelayReduction || environment.checkpoint == Checkpoint::kPowerAreaRecovery
                  || (environment.checkpoint == Checkpoint::kElectricalClosure && environment.independent_routes && environment.routing->hasTrackPromotion())));
    const auto& route_price = [&]() -> const ClockTreeModel::RoutePrice& {
      // This geometry and RC calculation does not depend on the input
      // waveform. The timing evaluation below still prices each waveform.
      auto& routes = prices.routes;
      for (auto& entry : routes) {
        if (entry && entry->output == driver.driverData().output && entry->output_layers == driver.driverData().output_layers.value()
            && matches_loads(entry->loads, false)) {
          if (cache != nullptr) {
            ++cache->route_hits;
          }
          if (&entry != &routes.front()) {
            std::swap(entry, routes.front());
          }
          return routes.front().value().price;
        }
      }
      const auto route_started = cache == nullptr ? std::chrono::steady_clock::time_point{} : std::chrono::steady_clock::now();
      FastStaPiModel pi;
      auto parasitics
          = environment.routing->measure(driver.driverData().output, loads, driver.driverData().output_layers.value(), check_waveform ? &pi : nullptr);
      const auto detours = parasitics ? environment.routing->pinAccessDetours(driver.driverData().output, loads, PinAccessLoads::kAll) : 0U;
      if (cache != nullptr) {
        cache->route_time += std::chrono::steady_clock::now() - route_started;
      }
      routes.back() = std::move(routes.front());
      return routes.front()
          .emplace(CachedRouteType{driver.driverData().output, driver.driverData().output_layers.value(), loads, {std::move(parasitics), pi, detours}})
          .price;
    }();
    const auto& route = route_price.parasitics;
    if (!route) {
      return nullptr;
    }
    const double projected_load = route->loadPf();
    NetTimingType result{.cap_pf = route->physical_load_pf,
                         .timing_cap_pf = route->timing_load_pf,
                         .projected_load_pf = projected_load,
                         .route_load_reserve_pf = std::max(0.0, projected_load - route->timing_load_pf),
                         .wire_cap_pf = route->physical_load_pf - pin_cap_pf,
                         .wirelength_um = route->wirelength_um,
                         .pin_access_detours = route_price.pin_access_detours,
                         .output_slew = {},
                         .projected_output_slew = {},
                         .children = std::vector<Signal>(loads.size())};
    const auto electrical = driver.signal.electricalSlew();
    for (std::size_t analysis = 0; analysis < 2; ++analysis) {
      const auto timing = priceDriver(driver.driverData().cell, driver.signal, electrical, route->timing_load_pf, analysis);
      if (!timing) {
        return nullptr;
      }
      for (std::size_t edge = 0; edge < 2; ++edge) {
        const auto bin = 2U * analysis + edge;
        if (hasState(timing->output_valid, bin)) {
          result.output_slew.include(bin, timing->electrical.worst_slew_ns[edge]);
          const auto local = phase[bin] ? 1U : 0U;
          result.output_delay[bin] = timing->nominal[edge].value_or(timing->electrical).delay_ns[local];
        }
      }
      for (std::size_t k = 0; k < loads.size(); ++k) {
        const auto* receiver = loads[k].receiver_cell;
        const auto child = icts::StageTimingModel::evaluateChild(timing->electrical, route->elmore_ns[k], receiver);
        for (std::size_t edge = 0; edge < 2; ++edge) {
          const auto state = 2U * analysis + edge;
          if (hasState(timing->output_valid, state)) {
            result.children[k].worst_slew.include(state, child.worst_slew_ns[edge]);
          }
          if (!hasState(driver.signal.valid, state)) {
            continue;
          }
          const auto local = phase[state] ? 1U : 0U;
          const auto& nominal_timing = timing->nominal[edge];
          if (nominal_timing) {
            const auto transition = local == 0U ? FastStaTransition::kRise : FastStaTransition::kFall;
            const auto nominal = FastStaDmpCeff::calcInputPortDelaySlew(nominal_timing->slew_ns[local], route->elmore_ns[k], transition, receiver);
            result.children[k].arrival[state] = nominal_timing->delay_ns[local] + nominal.wire_delay_ns;
            result.children[k].slew[state] = nominal.load_slew_ns;
          } else {
            result.children[k].arrival[state] = child.delay_ns[local];
            result.children[k].slew[state] = child.slew_ns[local];
          }
        }
      }
    }
    if (detailed_trunk && result.projected_load_pf > route->timing_load_pf && environment.checkpoint != Checkpoint::kInitial) {
      const auto projected = DetailedOutputSlew(driver, route->timing_load_pf, result.projected_load_pf, result.output_slew);
      if (!projected) {
        return nullptr;
      }
      result.projected_output_slew = *projected;
      // A resize or a new route can change the distributed waveform even
      // at equal lumped capacitance. Use the same Pi response as the site
      // certificate, separately from the checkpoint-anchored Liberty delta.
      if (check_waveform) {
        for (const auto mode : {FastStaAnalysisKind::kEarly, FastStaAnalysisKind::kLate}) {
          const auto base = mode == FastStaAnalysisKind::kEarly ? 0U : 2U;
          const EdgeValues input{electrical.values[base], electrical.values[base + 1U]};
          const auto response
              = StageTimingModel::projectedDriverSlew(*driver.driverData().cell, input, route_price.pi, route->timing_load_pf, projected_load, mode);
          if (!response) {
            return nullptr;
          }
          for (std::size_t edge = 0U; edge < response->size(); ++edge) {
            if (hasState(projected->valid, base + edge)) {
              result.distributed_projected_slew.include(base + edge, (*response)[edge]);
            }
          }
        }
      }
    }
    // The operating scenario must not alter FastSTA capacitances or
    // native/projected DRV counters. Price it on the same distributed Pi.
    if (operating) {
      result.operating_load_pf = projected_load;
      const EdgeValues input{electrical.values[2], electrical.values[3]};
      const auto wave = StageTimingModel::projectedDriverSlew(*driver.driverData().cell, input, route_price.pi, route->timing_load_pf, result.operating_load_pf,
                                                              FastStaAnalysisKind::kLate);
      if (!wave)
        return nullptr;
      result.operating_slew_ns = std::max((*wave)[0], (*wave)[1]);
    }
    for (auto& child : result.children) {
      child.falling = phase;
      child.valid = driver.signal.valid;
    }
    waveforms.back() = std::move(waveforms.front());
    auto timing = std::make_shared<const NetTimingType>(std::move(result));
    waveforms.front() = CachedNetType{driver.driverData().cell, driver.signal, driver.driverData().output, driver.driverData().output_layers.value(),
                                      std::move(loads),         timing};
    return timing;
  }
};

}  // namespace

auto ClockTreeModel::newInputPhase(NodeId id) const -> std::array<bool, 4>
{
  auto phase = _nodes[id].signal.falling;
  const auto* cell = _nodes[id].driverData().cell;
  if (cell != nullptr && cell->timing_arc.negative_unate) {
    for (auto& falling : phase) {
      falling = !falling;
    }
  }
  return phase;
}

auto ClockTreeModel::price(NodeId id, SizingCache* cache) const -> std::shared_ptr<const NetTiming>
{
  return price(id, (*_net_prices)[id], cache);
}

auto ClockTreeModel::price(NodeId id, NetPrices& prices, SizingCache* cache) const -> std::shared_ptr<const NetTiming>
{
  const auto& driver = _nodes[id];
  const auto* operating_master = driver.generated && _environment->timing && _environment->timing->hasOperatingLimits() ? masterTiming(driver) : nullptr;
  return NetTimingPricer::run(driver, _nodes, *_environment, prices, cache, newInputPhase(id), operating_master);
}

auto ClockTreeModel::leaf(NodeId id) const -> bool
{
  return std::ranges::any_of(_nodes[id].driverData().children, [&](NodeId child) -> bool { return _nodes[child].endpoint && !_nodes[child].driver(); });
}

auto ClockTreeModel::stageIds() const -> std::vector<NodeId>
{
  std::vector<NodeId> stages;
  for (NodeId id = 0; id < _nodes.size(); ++id) {
    if (_nodes[id].active && _nodes[id].driver()) {
      stages.push_back(id);
    }
  }
  return stages;
}

auto ClockTreeModel::balancingAncestors(NodeId id) const -> std::size_t
{
  std::size_t stages = 0U;
  for (auto node = id; node != kNoNode; node = _nodes[node].parent) {
    stages += static_cast<std::size_t>(_nodes[node].balancing);
  }
  return stages;
}

}  // namespace icts::optimization
