// SPDX-License-Identifier: MulanPSL-2.0
#include "DriverDesignEccdb.h"

#include <map>

#include "DAModel.hpp"
#include "service/geometry/PhysicalDesignService.h"

namespace eccdb::adapters {

void wrapMjDriverDesign(const DatabaseContext& context, imj::DAModel& model)
{
  const PhysicalDesignService physical(context);
  model.set_design_name(physical.designInfo().name);
  struct DriverNet
  {
    bool is_supply = false;
    imj::DANet net;
  };
  std::vector<DriverNet> nets;
  std::map<std::string, size_t, std::less<>> index;
  const auto add_net = [&](DesignNetId id, const DesignNet& source) {
    const auto it = index.try_emplace(source.name, nets.size());
    if (it.second) {
      nets.emplace_back().net.set_name(source.name);
    }
    auto& entry = nets[it.first->second];
    entry.is_supply |= source.use == DesignSignalUse::kPower || source.use == DesignSignalUse::kGround;
    physical.forEachNetPin(id, {
      .instance_pin = [&](auto, const auto&, const auto& instance, const auto& term) {
        using enum LibraryMasterTermDirection;
        entry.is_supply |= term.use == LibraryMasterTermUse::kPower || term.use == LibraryMasterTermUse::kGround;
        auto& pin = entry.net.get_pin_list().emplace_back();
        pin.set_pin_name(term.name);
        pin.set_instance_name(instance.name);
        const auto type = physical.master(instance.master).type;
        pin.set_is_pad(type >= LibraryCellMasterType::kPad && type <= LibraryCellMasterType::kPadAreaIo);
        if (term.direction == kInput) pin.set_type(imj::DAPinType::kLoad);
        else if (term.direction == kOutput || term.direction == kOutputTriState) pin.set_type(imj::DAPinType::kDriver);
        else if (term.direction == kInOut) pin.set_type(imj::DAPinType::kInout);
      },
      .io_pin = [&](auto, const auto& term) {
        using enum DesignBlockTermDirection;
        entry.is_supply |= term.use == DesignSignalUse::kPower || term.use == DesignSignalUse::kGround;
        auto& pin = entry.net.get_pin_list().emplace_back();
        pin.set_pin_name(term.name);
        pin.set_is_io(true);
        if (term.direction == kInput) pin.set_type(imj::DAPinType::kDriver);
        else if (term.direction == kOutput) pin.set_type(imj::DAPinType::kLoad);
        else if (term.direction == kInOut) pin.set_type(imj::DAPinType::kInout);
      }});
  };
  physical.forEachRegularNet(add_net);
  physical.forEachSpecialNet(add_net);
  for (auto& entry : nets) {
    if (entry.is_supply) {
      model.set_excluded_pg_net_num(model.get_excluded_pg_net_num() + 1);
    } else {
      model.get_net_list().push_back(std::move(entry.net));
    }
  }
}

}  // namespace eccdb::adapters
