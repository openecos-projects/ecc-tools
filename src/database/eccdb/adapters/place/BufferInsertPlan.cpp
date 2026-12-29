// SPDX-License-Identifier: MulanPSL-2.0
#include "BufferInsertPlan.h"

#include <set>

#include "geometry/PhysicalDesignService.h"
#include "session/ChipSession.h"

namespace eccdb {
namespace {

BufferEndpoint endpoint(const PhysicalDesignService& physical, DesignNetId net, const std::string& name)
{
  const auto& storage = physical.design().netlistStorage();
  if (auto port = storage.findBlockTerm(name); port && storage.blockTerm(port).net == net)
    return port;
  const auto sep = name.find_last_of(":/ ");
  if (sep != std::string::npos) {
    auto instance = storage.findInstance(name.substr(0, sep));
    if (instance) {
      auto pin = storage.findInstanceTerm(instance, name.substr(sep + 1));
      if (pin && storage.instanceTerm(pin).net == net)
        return pin;
    }
  }
  return DesignInstanceTermId{};
}

void checkNewNet(const DesignNetlistStorage& storage, const std::string& name, const char* code)
{
  if (storage.findRegularNet(name) || storage.findSpecialNet(name))
    throw BufferValidationError{code, "net already exists: " + name};
}

}  // namespace

void checkBufferNet(const PhysicalDesignService& physical, DesignNetId net, const std::string& expected_driver, bool allow_undriven)
{
  const auto& storage = physical.design().netlistStorage();
  const auto& value = storage.net(net);
  if ((value.flags & DesignNetFlag::kMustJoin) || value.use == DesignSignalUse::kClock || value.use == DesignSignalUse::kPower
      || value.use == DesignSignalUse::kGround)
    throw BufferValidationError{"PROTECTED_NET", "cannot buffer a protected net"};
  std::optional<BufferEndpoint> driver;
  auto record = [&](BufferEndpoint pin, bool output, bool input) {
    if ((!output && !input) || (output && driver))
      throw BufferValidationError{"INVALID_SOURCE_DRIVER", "ambiguous driver or unsupported net terminal"};
    if (output)
      driver = pin;
  };
  for (auto pin : storage.instanceTerms(net)) {
    const auto dir = physical.masterTerm(storage.instanceTerm(pin).master_term).direction;
    record(pin, dir == LibraryMasterTermDirection::kOutput, dir == LibraryMasterTermDirection::kInput);
  }
  for (auto port : storage.blockTerms(net)) {
    const auto dir = storage.blockTerm(port).direction;
    record(port, dir == DesignBlockTermDirection::kInput, dir == DesignBlockTermDirection::kOutput);
  }
  if ((!driver && !allow_undriven) || (!expected_driver.empty() && driver != endpoint(physical, net, expected_driver)))
    throw BufferValidationError{"INVALID_SOURCE_DRIVER", "driver pin is not the unique source net driver"};
}

BufferInsertPlan planBufferInsert(const PhysicalDesignService& physical, const BufferMasterResolver& resolver,
                                  const PlaceBufferAction& action)
{
  const auto& storage = physical.design().netlistStorage();
  if (storage.findInstance(action.instance_name))
    throw BufferValidationError{"INSTANCE_EXISTS", "name already exists: " + action.instance_name};
  checkNewNet(storage, action.net_name, "OUTPUT_NET_EXISTS");
  const auto net = storage.findRegularNet(action.source_net);
  if (!net)
    throw BufferValidationError{"MISSING_SOURCE_NET", "source net does not exist"};
  checkBufferNet(physical, net, action.driver_pin);
  if (action.sink_pins.empty())
    throw BufferValidationError{"EMPTY_LOAD_PARTITION", "downstream load partition is empty"};
  std::set<std::pair<std::size_t, uint64_t>> seen;
  std::vector<BufferEndpoint> sinks;
  for (const auto& name : action.sink_pins) {
    auto sink = endpoint(physical, net, name);
    const auto valid = std::visit(
        [&](auto id) {
          if (!id || !seen.emplace(sink.index(), id.packed()).second)
            return false;
          if constexpr (std::is_same_v<decltype(id), DesignInstanceTermId>)
            return !storage.specialNetForInstanceTerm(id)
                   && physical.masterTerm(storage.instanceTerm(id).master_term).direction == LibraryMasterTermDirection::kInput;
          else
            return storage.blockTerm(id).direction == DesignBlockTermDirection::kOutput;
        },
        sink);
    if (!valid)
      throw BufferValidationError{"INVALID_LOAD_PIN", "missing, duplicated or invalid load pin: " + name};
    sinks.push_back(sink);
  }
  const auto master = physical.library().cellMasterStorage().findCellMaster(action.master);
  auto pins = resolver.require(master, action.input_pin, action.output_pin);
  return {&action, net, master, std::move(pins), std::move(sinks), {}};
}

void PlaceSession::validateBufferInsert(const PlaceBufferAction& action, const std::string& input_net)
{
  std::lock_guard lock(_mutex);
  const auto guard = _db->context().freezeReads();
  const auto& storage = std::as_const(*_db).design().netlistStorage();
  if (action.instance_name.empty() || input_net.empty() || action.net_name.empty() || input_net == action.net_name)
    throw BufferValidationError{"INVALID_DESTINATION", "require an instance name and two distinct destination net names"};
  if (storage.findInstance(action.instance_name))
    throw BufferValidationError{"INSTANCE_EXISTS", "name already exists: " + action.instance_name};
  checkNewNet(storage, input_net, "INPUT_NET_EXISTS");
  planBufferInsert(PhysicalDesignService(_db->context()), bufferResolver(), action);
}

}  // namespace eccdb
