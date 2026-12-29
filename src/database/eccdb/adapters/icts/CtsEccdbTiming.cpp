// SPDX-License-Identifier: MulanPSL-2.0

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "CtsEccdbAdapter.hh"
#include "CtsEccdbEndpointDetail.h"
#include "context/DatabaseContext.h"
#include "design/DesignStore.h"
#include "geometry/PhysicalDesignService.h"
#include "tech/TechStore.h"
#include "WrapperLayerCap.hh"

namespace eccdb::adapter::icts {

namespace {

using detail::averageBlockPinLocation;
using detail::averageInstancePinLocationLikeIdb;
auto makeNativeRoutingLayer(uint32_t sequence, uint32_t level, const TechLayerInfo& info, const TechRoutingLayer& layer,
                            int32_t dbu_per_um) -> std::optional<::icts::WrapperSignalRoutingLayer>
{
  const auto area = ::icts::wrapper_io::LefLayerCapacitanceOrZero(layer.capacitance);
  const auto edge = ::icts::wrapper_io::LefLayerCapacitanceOrZero(layer.edge_capacitance);
  if (level == 0U || dbu_per_um <= 0 || layer.width <= 0
      || (layer.direction != TechRoutingDirection::kHorizontal && layer.direction != TechRoutingDirection::kVertical)
      || !std::isfinite(layer.resistance) || layer.resistance <= 0.0 || !area || !edge) {
    return std::nullopt;
  }
  const double width_um = static_cast<double>(layer.width) / static_cast<double>(dbu_per_um);
  const double resistance_per_um = layer.resistance / width_um;
  const double capacitance_per_um = *area * width_um + 2.0 * *edge;
  if (!std::isfinite(width_um) || width_um <= 0.0 || !std::isfinite(resistance_per_um) || resistance_per_um <= 0.0
      || !std::isfinite(capacitance_per_um) || capacitance_per_um <= 0.0) {
    return std::nullopt;
  }
  return ::icts::WrapperSignalRoutingLayer{.name = info.name,
                                           .id = static_cast<int32_t>(level - 1U),
                                           .order = sequence,
                                           .direction = layer.direction == TechRoutingDirection::kHorizontal
                                                            ? ::icts::WrapperRoutingDirection::kHorizontal
                                                            : ::icts::WrapperRoutingDirection::kVertical,
                                           .width_dbu = layer.width,
                                           .width_um = width_um,
                                           .sheet_resistance_ohm_per_square = layer.resistance,
                                           .area_capacitance_pf_per_um2 = *area,
                                           .edge_capacitance_pf_per_um = *edge,
                                           .resistance_ohm_per_um = resistance_per_um,
                                           .capacitance_pf_per_um = capacitance_per_um};
}

auto makeNativeRoutingAuthority(const PhysicalDesignService& physical, int32_t dbu_per_um, std::string_view anchor_name,
                                std::optional<uint32_t> anchor_level) -> ::icts::WrapperSignalRoutingAuthority
{
  struct Candidate
  {
    uint32_t sequence = 0U;
    uint32_t level = 0U;
    const TechLayerInfo* info = nullptr;
    const TechRoutingLayer* layer = nullptr;
  };
  std::vector<Candidate> candidates;
  physical.forEachRoutingLayer(
      [&](TechRoutingLayerId, uint32_t sequence, uint32_t level, const TechLayerInfo& info, const TechRoutingLayer& layer) {
        candidates.push_back(Candidate{.sequence = sequence, .level = level, .info = &info, .layer = &layer});
      });
  std::ranges::sort(candidates, {}, &Candidate::sequence);
  ::icts::WrapperSignalRoutingAuthority result;
  result.policy_version = "eccdb-tech-routing-rc-v1";
  if (anchor_name.empty() && !anchor_level) {
    result.status = ::icts::WrapperSignalRoutingStatus::kAnchorUnavailable;
    result.diagnostic = "platform LayerSettings.routing_layer_1st is empty";
    return result;
  }
  if (candidates.empty()) {
    result.status = ::icts::WrapperSignalRoutingStatus::kLayoutUnavailable;
    result.diagnostic = "EccDB has no routing layers";
    return result;
  }
  std::size_t anchor_index = 0U;
  if (anchor_level.has_value() || !anchor_name.empty()) {
    auto iter = candidates.end();
    // A named platform anchor is authoritative.  The numeric iCTS value
    // belongs to the CTS characterization space and is only a fallback for
    // callers that have no technology-layer name.  Prefer the name even
    // when both are supplied; otherwise sky130's numeric value 4 can select
    // li1 instead of the configured met1 anchor.
    if (!anchor_name.empty()) {
      iter = std::ranges::find_if(
          candidates, [&](const Candidate& candidate) { return candidate.info != nullptr && candidate.info->name == anchor_name; });
    } else if (anchor_level.has_value()) {
      // The one-based signal anchor indexes the interconnect stack,
      // including cuts. LEF masterslice and overlap layers precede it.
      auto first = candidates.front().sequence;
      physical.forEachCutLayer([&](auto, uint32_t sequence, const auto&, const auto&) { first = std::min(first, sequence); });
      if (*anchor_level > 0U) {
        const auto sequence = uint64_t{first} + *anchor_level - 1U;
        iter = std::ranges::find_if(candidates, [&](const Candidate& candidate) { return candidate.sequence >= sequence; });
      }
    }
    if (iter == candidates.end()) {
      result.status = ::icts::WrapperSignalRoutingStatus::kAnchorUnavailable;
      result.anchor_name = anchor_name.empty() ? std::string{} : std::string(anchor_name);
      result.anchor_order = anchor_level.value_or(0U);
      if (!anchor_name.empty() && physical.tech().findLayer(anchor_name)) {
        result.status = ::icts::WrapperSignalRoutingStatus::kAnchorNotRouting;
        result.diagnostic = "configured signal-routing anchor is not a routing layer";
      } else {
        result.diagnostic = "configured signal-routing anchor is absent from EccDB technology";
      }
      return result;
    }
    anchor_index = static_cast<std::size_t>(std::distance(candidates.begin(), iter));
  }
  result.anchor_name = candidates[anchor_index].info == nullptr ? std::string{} : candidates[anchor_index].info->name;
  // Order includes all LEF layers, while IDs count only routing layers.
  result.anchor_order = candidates[anchor_index].sequence;
  result.anchor_id = static_cast<int32_t>(candidates[anchor_index].level) - 1;
  for (std::size_t index = anchor_index; index < candidates.size(); ++index) {
    const auto& candidate = candidates[index];
    if (candidate.info == nullptr || candidate.layer == nullptr) {
      continue;
    }
    const auto layer = makeNativeRoutingLayer(candidate.sequence, candidate.level, *candidate.info, *candidate.layer, dbu_per_um);
    if (!layer.has_value()) {
      continue;
    }
    if (layer->direction == ::icts::WrapperRoutingDirection::kHorizontal && !result.horizontal.has_value()) {
      result.horizontal = layer;
    } else if (layer->direction == ::icts::WrapperRoutingDirection::kVertical && !result.vertical.has_value()) {
      result.vertical = layer;
    }
    if (result.horizontal.has_value() && result.vertical.has_value()) {
      result.status = ::icts::WrapperSignalRoutingStatus::kComplete;
      return result;
    }
  }
  result.status = ::icts::WrapperSignalRoutingStatus::kDirectionalLayerUnavailable;
  result.diagnostic = "no valid horizontal/vertical EccDB routing-layer pair exists at or above anchor";
  return result;
}

}  // namespace

auto CtsEccdbAdapter::signalRoutingAuthority(std::string_view anchor_name, std::optional<unsigned> anchor_level) const
    -> ::icts::WrapperSignalRoutingAuthority
{
  if (!isLayoutReady()) {
    return {};
  }
  const auto dbu = queryDbUnit();
  if (!dbu || *dbu <= 0) {
    ::icts::WrapperSignalRoutingAuthority result;
    result.status = ::icts::WrapperSignalRoutingStatus::kInvalidDbu;
    result.diagnostic = "EccDB DBU-per-micron is unavailable";
    return result;
  }
  return makeNativeRoutingAuthority(PhysicalDesignService{*_context}, *dbu, anchor_name, anchor_level);
}

auto CtsEccdbAdapter::timingSnapshot(std::string& diagnostic) const -> std::shared_ptr<const ::icts::CtsTimingSnapshot>
{
  diagnostic.clear();
  if (!isDesignReady()) {
    diagnostic = "EccDB timing input unavailable";
    return {};
  }
  const auto freeze = _context->freezeReads();
  const PhysicalDesignService physical{*_context};
  const auto& store = physical.design().netlistStorage();
  auto input = std::make_shared<::icts::CtsTimingSnapshot>();
  input->instances.reserve(store.instanceCount());
  input->pins.reserve(static_cast<std::size_t>(store.instanceTermCount()) + store.blockTermCount());

  // Materialize disconnected terminals as well. A Liberty arc referencing a
  // physically present open terminal differs from an unknown master port.
  const auto add_pin = [&](std::string name, const ::icts::CtsTimingInstance* owner, bool in, bool out) {
    auto [it, inserted] = input->pins.try_emplace(std::move(name));
    if (!inserted || it->first.empty() || (owner && (owner->name.empty() || it->first.size() <= owner->name.size() + 1U))) {
      diagnostic = "invalid or duplicate canonical timing pin:" + it->first;
      return;
    }
    it->second = {.name = it->first, .instance = owner, .input = in, .output = out};
  };
  store.forEachInstance([&](DesignInstanceId, const DesignInstance& instance, std::span<const DesignInstanceTermId> terms) {
    const auto& owner = input->instances.emplace_back(instance.name, physical.master(instance.master).name);
    for (const auto id : terms) {
      const auto& pin = store.instanceTerm(id);
      const auto& port = physical.masterTerm(pin.master_term);
      const auto direction = port.direction;
      add_pin(owner.name + "/" + port.name, &owner, direction == LibraryMasterTermDirection::kInput,
              direction == LibraryMasterTermDirection::kOutput || direction == LibraryMasterTermDirection::kOutputTriState);
    }
  });
  store.forEachBlockTerm([&](DesignBlockTermId, const DesignBlockTerm& port) {
    const bool inout = port.direction == DesignBlockTermDirection::kInOut;
    add_pin(port.name, nullptr, inout || port.direction == DesignBlockTermDirection::kInput,
            inout || port.direction == DesignBlockTermDirection::kOutput);
  });
  if (!diagnostic.empty()) {
    return {};
  }

  // EnTT traverses the dense registry backwards. Occupancy must accumulate
  // rectangles in the physical order used by the paired DEF.
  const auto nets = store.regularNets();
  input->nets.reserve(nets.size());
  for (const auto id : std::views::reverse(nets)) {
    const auto& net = store.net(id);
    if (net.use != DesignSignalUse::kSignal && net.use != DesignSignalUse::kClock && net.use != DesignSignalUse::kNone) {
      continue;
    }
    const auto ports = store.blockTerms(id);
    const auto terms = store.instanceTerms(id);
    const auto is_supply = [](const LibraryMasterTerm& port) {
      return port.use == LibraryMasterTermUse::kPower || port.use == LibraryMasterTermUse::kGround;
    };
    // A SIGNAL net may connect only supply terminals, even with a pad.
    // On mixed nets, require a real driver after excluding the PG pins.
    bool has_supply = false;
    bool has_signal = false;
    bool has_driver = false;
    for (const auto term_id : terms) {
      const auto& port = physical.masterTerm(store.instanceTerm(term_id).master_term);
      if (is_supply(port)) {
        has_supply = true;
      } else {
        has_signal = true;
        has_driver |= port.direction == LibraryMasterTermDirection::kOutput || port.direction == LibraryMasterTermDirection::kOutputTriState
                      || port.direction == LibraryMasterTermDirection::kInOut;
      }
    }
    if (has_supply) {
      const auto drives_net = [&](DesignBlockTermId id) {
        const auto direction = store.blockTerm(id).direction;
        return direction == DesignBlockTermDirection::kInput || direction == DesignBlockTermDirection::kInOut;
      };
      if (!has_signal || (!has_driver && std::ranges::none_of(ports, drives_net))) {
        continue;
      }
    }
    auto& target = input->nets.emplace_back();
    target.name = net.name;
    target.pins.reserve(ports.size() + terms.size());
    // Match the physical driver precedence, preserving the first terminal
    // within each class. Singleton pins still participate in timing nodes.
    unsigned best = 5U;
    const auto append = [&](::icts::CtsTimingPin& pin, Point location, unsigned rank) {
      pin.connected = true;
      pin.x = location.x;
      pin.y = location.y;
      target.pins.push_back(&pin);
      if (rank < best) {
        target.driver = &pin;
        best = rank;
      }
    };
    for (const auto port_id : ports) {
      auto& pin = input->pins.at(store.blockTerm(port_id).name);
      append(pin, averageBlockPinLocation(physical, port_id, Point{}), pin.input ? (pin.output ? 2U : 1U) : 3U);
    }
    for (const auto term_id : terms) {
      const auto& term = store.instanceTerm(term_id);
      const auto& port = physical.masterTerm(term.master_term);
      if (is_supply(port)) {
        continue;
      }
      const auto& instance = store.instance(term.instance);
      auto& pin = input->pins.at(instance.name + "/" + port.name);
      const bool drives = pin.output || (has_supply && port.direction == LibraryMasterTermDirection::kInOut);
      append(pin, averageInstancePinLocationLikeIdb(physical, term_id, instance.origin), drives ? 0U : 4U);
    }
  }
  input->net_index.reserve(input->nets.size());
  for (const auto& net : input->nets) {
    input->net_index.emplace(net.name, &net);
  }
  return input;
}

}  // namespace eccdb::adapter::icts
