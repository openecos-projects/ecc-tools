// SPDX-License-Identifier: MulanPSL-2.0
#include "WrapperClockSourceHelpers.hh"

#include <ranges>
#include <tuple>

#include "liberty/Lib.hh"

namespace icts::clock_source {
auto sameIntegratedGateBehavior(eccdb::LibCell& current, eccdb::LibCell& candidate) -> bool
{
  const auto& state = current.get_sequentials();
  const auto& replacement = candidate.get_sequentials();
  return current.get_clock_gating_integrated_cell() == candidate.get_clock_gating_integrated_cell()
         && current.get_cell_ports().size() == candidate.get_cell_ports().size() && current.get_state_table() == candidate.get_state_table()
         && state.size() == replacement.size()
         && std::ranges::equal(state, replacement,
                               [](const auto& lhs, const auto& rhs) -> bool {
                                 return std::tie(lhs.is_latch, lhs.state_variables, lhs.attributes)
                                        == std::tie(rhs.is_latch, rhs.state_variables, rhs.attributes);
                               })
         && std::ranges::all_of(current.get_cell_ports(), [&](const auto& port) -> bool {
              auto* other = candidate.get_cell_port_or_port_bus(port->get_port_name());
              return other != nullptr && port->get_port_type() == other->get_port_type() && port->get_internal_node() == other->get_internal_node()
                     && port->get_func_expr_str() == other->get_func_expr_str() && port->get_state_function() == other->get_state_function()
                     && (!port->isOutput() || !port->get_func_expr_str().empty() || !port->get_state_function().empty());
            });
}
}  // namespace icts::clock_source
