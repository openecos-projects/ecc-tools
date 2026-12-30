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
#include <exception>
#include <set>
#include <string>
#include <vector>

#include "DataManager.hpp"
#include "Logger.hpp"
#include "clock/ClockCommands.hpp"
#include "query/ObjectQuery.hpp"

namespace ista::sdc {

TclSetPropagatedClock::TclSetPropagatedClock(const char* cmd_name, ClientData client_data) : SdcTclCmd(cmd_name, client_data)
{
  addOption(new ecc::TclStringListOption("clocks", 1));
}

unsigned TclSetPropagatedClock::exec()
{
  ecc::TclOption* clock_option = getOptionOrArg("clocks");
  if (!clock_option->is_set_val()) {
    setTclError("set_propagated_clock requires a clock collection");
    return 0;
  }
  Database& database = STADM.getDatabase();
  bool applied = false;
  const auto targets = resolveClockTargets(interpreter(), database, getOptionObjects("clocks"));
  for (const auto& [kind, name] : targets) {
    if (kind == QueryObjectType::kClock) {
      auto& clock = database.sdc().get_clock_map().at(name);
      if (clock.isVirtual()) {
        warn("set_propagated_clock cannot be applied to virtual clock '" + name + "'");
        continue;
      }
      clock.set_is_propagated(true);
      clock.clear_network_latency();
      addAppliedTo("clock", name, "target");
      applied = true;
    } else {
      // Pin propagation applies to every clock. Scoped entries inherit it until a new network latency overrides it.
      auto& sdc = database.sdc();
      sdc.clockPinConstraints()[name][""].propagated = true;
      sdc.editClockPinConstraints(name, [](const std::string& selector, ClockPinConstraint& value) {
        if (!selector.empty())
          value.propagated.reset();
        value.network_latency.clear();
      });
      addAppliedTo(kind == QueryObjectType::kPin ? "pin" : "port", name, "target");
    }
    applied = true;
  }
  if (!applied)
    markAppliedTo("PROVEN", "NONE");
  return applied ? 1 : ignoreCommand(SdcIgnoreReason::kVirtualClock);
}

}  // namespace ista::sdc
