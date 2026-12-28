// iEDA is licensed under Mulan PSL v2. See LICENSE for details.
#include <unordered_map>
#include <unordered_set>

#include "IdbDesign.h"

namespace idb {
std::size_t IdbDesign::canonicalizeNetNames()
{
  const auto is_pg_pin = [](IdbPin* pin) {
    if (!pin)
      return true;
    if (pin->is_special_net_pin())
      return true;
    auto* term = pin->get_term();
    return term != nullptr && (term->is_power() || term->is_ground());
  };

  std::unordered_map<std::string, IdbNet*> port_nets;
  port_nets.reserve(_io_pin_list->get_pin_list().size());
  for (auto* pin : _io_pin_list->get_pin_list()) {
    if (is_pg_pin(pin) && !pin->get_net())
      continue;
    port_nets.emplace(pin->get_pin_name(), pin->get_net());
  }

  std::size_t renamed = 0, next = 0;
  for (auto* net : _net_list->get_net_list()) {
    if (!net || net->is_power() || net->is_ground())
      continue;
    const auto& name = net->get_net_name();
    const auto port = port_nets.find(name);
    if ((port == port_nets.end() || port->second == net) && _instance_list->find_instance(name) == nullptr)
      continue;
    std::string candidate;
    do {
      candidate = "__ecc_net_" + std::to_string(next++);
    } while (_net_list->find_net(candidate) != nullptr
             || _instance_list->find_instance(candidate) != nullptr
             || port_nets.contains(candidate));
    // renameNet updates the lookup index and every connected pin's cached net name.
    renameNet(net, candidate);
    ++renamed;
  }

  // A scalar inout needs the same internal and external symbol: a directional
  // assign cannot represent its bidirectional connection. Conflicting nets have
  // already moved out of the port namespace above.
  std::unordered_set<IdbNet*> inouts;
  for (auto* pin : _io_pin_list->get_pin_list()) {
    if (is_pg_pin(pin))
      continue;
    auto* net = pin->get_net();
    if (!net || net->is_power() || net->is_ground() || !pin->get_term()
        || pin->get_term()->get_direction() != IdbConnectDirection::kInOut || !inouts.insert(net).second)
      continue;
    if (net->get_net_name() != pin->get_pin_name() && _instance_list->find_instance(pin->get_pin_name()) == nullptr) {
      renameNet(net, pin->get_pin_name());
      ++renamed;
    }
  }
  return renamed;
}
}  // namespace idb
