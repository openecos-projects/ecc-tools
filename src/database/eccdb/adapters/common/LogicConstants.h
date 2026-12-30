// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <optional>
#include <unordered_map>

#include "design/DesignStore.h"
#include "service/geometry/PhysicalDesignService.h"

namespace eccdb::adapters {

class LogicConstants
{
 public:
  explicit LogicConstants(const PhysicalDesignService& physical) : _netlist(physical.design().netlistStorage())
  {
    physical.forEachRegularNet([&](auto id, const auto& net) {
      if (supplyValue(net.use)) return;
      std::optional<bool> value;
      bool conflicting = false;
      physical.forEachNetPin(id, {.instance_pin = [&](auto, const auto&, const auto& instance, const auto& term) {
        if (term.direction != LibraryMasterTermDirection::kOutput) return;
        const auto type = physical.master(instance.master).type;
        if (type != LibraryCellMasterType::kCoreTieHigh && type != LibraryCellMasterType::kCoreTieLow) return;
        const bool high = type == LibraryCellMasterType::kCoreTieHigh;
        conflicting |= value && *value != high;
        value = high;
      }});
      if (value && !conflicting) _tied_nets.emplace(id.packed(), *value);
    });
  }

  [[nodiscard]] std::optional<bool> instancePinValue(DesignInstanceTermId id) const
  {
    const auto regular = _netlist.instanceTerm(id).net;
    return pinValue(regular, regular ? DesignNetId{} : _netlist.specialNetForInstanceTerm(id));
  }

  [[nodiscard]] std::optional<bool> pinValue(DesignNetId regular, DesignNetId special) const
  {
    if (regular) {
      if (const auto tie = _tied_nets.find(regular.packed()); tie != _tied_nets.end()) return tie->second;
      return supplyValue(_netlist.net(regular).use);
    }
    return special ? supplyValue(_netlist.net(special).use) : std::nullopt;
  }

 private:
  static std::optional<bool> supplyValue(DesignSignalUse use)
  {
    if (use == DesignSignalUse::kPower) return true;
    if (use == DesignSignalUse::kGround) return false;
    return std::nullopt;
  }

  const DesignNetlistStorage& _netlist;
  std::unordered_map<uint64_t, bool> _tied_nets;
};

}  // namespace eccdb::adapters
