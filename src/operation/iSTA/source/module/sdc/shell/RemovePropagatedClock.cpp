#include "shell/EditingCommands.hpp"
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
TclRemovePropagatedClock::TclRemovePropagatedClock(const char* cmd_name, ClientData client_data) : SdcTclCmd(cmd_name, client_data)
{
  addOption(new ecc::TclStringListOption("objects", 1));
}

unsigned TclRemovePropagatedClock::exec()
{
  ecc::TclOption* object_option = getOptionOrArg("objects");
  if (!object_option->is_set_val()) {
    setTclError(std::string(get_cmd_name()) + " requires an object collection");
    return 0;
  }
  Database& database = STADM.getDatabase();
  const auto targets = resolveClockTargets(interpreter(), database, getOptionObjects("objects"));
  for (const auto& [kind, name] : targets) {
    if (kind == QueryObjectType::kClock) {
      database.sdc().get_clock_map().at(name).set_is_propagated(false);
      addAppliedTo("clock", name, "cleared");
    } else {
      bool cleared = false;
      database.sdc().editClockPinConstraints(name, [&](const std::string&, ClockPinConstraint& value) {
        if (value.propagated == true) {
          value.propagated.reset();
          cleared = true;
        }
      });
      if (cleared)
        addAppliedTo(kind == QueryObjectType::kPin ? "pin" : "port", name, "cleared");
    }
  }
  return 1;
}

}  // namespace ista::sdc
