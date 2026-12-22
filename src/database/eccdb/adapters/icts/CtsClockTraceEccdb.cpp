// SPDX-License-Identifier: MulanPSL-2.0

#include "CtsClockTraceEccdb.h"

#include <cstdint>
#include <string>
#include <unordered_map>

#include "ClockTraceNetlist.hh"
#include "adapters/common/LogicConstants.h"
#include "service/geometry/PhysicalDesignService.h"
#include "storage/design/DesignStore.h"

namespace eccdb::adapter::icts {
namespace {

using ::icts::TraceDirection;

template <typename Use>
auto isSignal(Use use) -> bool
{
  return use != Use::kPower && use != Use::kGround && use != Use::kAnalog;
}

template <typename Direction>
auto traceDirection(Direction direction) -> TraceDirection
{
  switch (direction) {
    case Direction::kInput:
      return TraceDirection::kInput;
    case Direction::kOutput:
      return TraceDirection::kOutput;
    case Direction::kInOut:
      return TraceDirection::kInOut;
    default:
      return TraceDirection::kUnknown;
  }
}

}  // namespace

auto traceNativeClocks(const PhysicalDesignService& physical, const ::icts::SdcClockData& data, const ::icts::SdcLibertyCellLookup& lookup,
                       std::size_t max_fanout, std::size_t workers) -> ::icts::ClockTraceBuild
{
  const auto& nets = physical.design().netlistStorage();
  const adapters::LogicConstants constants{physical};
  ::icts::ClockTraceNetlist topology;
  std::unordered_map<uint64_t, ::icts::TraceNet*> signals;
  nets.forEachRegularNet([&](DesignNetId id, const DesignNet& net) {
    if (isSignal(net.use)) {
      signals.emplace(id.packed(), topology.addNet(net.name, net.use == DesignSignalUse::kClock));
    }
  });
  const auto signal = [&](DesignNetId id) -> ::icts::TraceNet* {
    const auto it = signals.find(id.packed());
    return it == signals.end() ? nullptr : it->second;
  };
  nets.forEachBlockTerm([&](DesignBlockTermId, const DesignBlockTerm& pin) {
    // A non-signal terminal still masks a same-named net during port lookup.
    const bool usable = isSignal(pin.use) && (!pin.special_net || isSignal(nets.net(pin.special_net).use));
    topology.addPin(pin.name, traceDirection(pin.direction), pin.use == DesignSignalUse::kClock, nullptr,
                    usable ? signal(pin.net) : nullptr, constants.pinValue(pin.net, pin.special_net));
  });

  // Resolve library cells before parallel ownership scans. A backend lookup
  // may lazily fill a cache and need not support concurrent calls.
  std::unordered_map<std::string, eccdb::LibCell*> cells;
  nets.forEachInstance([&](DesignInstanceId, const DesignInstance& instance, auto terms) {
    const auto& master = physical.master(instance.master);
    auto [it, inserted] = cells.try_emplace(master.name, nullptr);
    if (inserted && lookup)
      it->second = lookup(master.name);
    auto* node = topology.addInstance(instance.name, master.name);
    node->macro = master.type >= LibraryCellMasterType::kBlock && master.type <= LibraryCellMasterType::kBlockSoft;
    node->pad = master.type >= LibraryCellMasterType::kPad && master.type <= LibraryCellMasterType::kPadAreaIo;
    node->pins.reserve(terms.size());
    for (const auto id : terms) {
      const auto& pin = nets.instanceTerm(id);
      const auto& term = physical.masterTerm(pin.master_term);
      if (!isSignal(term.use))
        continue;
      const auto direction
          = term.direction == LibraryMasterTermDirection::kOutputTriState ? TraceDirection::kOutput : traceDirection(term.direction);
      const bool clock = term.use == LibraryMasterTermUse::kClock;
      // Without Liberty, a LEF clock input is the only physical sink evidence.
      if (!it->second && !node->pad && !node->macro && clock
          && (direction == TraceDirection::kInput || direction == TraceDirection::kInOut)) {
        node->sequential = true;
      }
      topology.addPin(term.name, direction, clock, node, signal(pin.net), constants.instancePinValue(id));
    }
  });
  const auto cell = [&cells](const std::string& name) { return cells.at(name); };
  return ::icts::ClockTraceResolver::resolve(data, topology, cell, max_fanout, workers);
}

}  // namespace eccdb::adapter::icts
