// SPDX-License-Identifier: MulanPSL-2.0
#include "DataManager.hpp"
#include "shell/EditingCommands.hpp"

namespace ista::sdc {

TclRemoveMaxArea::TclRemoveMaxArea(const char* cmd_name, ClientData client_data) : SdcTclCmd(cmd_name, client_data)
{
}

unsigned TclRemoveMaxArea::exec()
{
  STADM.getDatabase().sdc().get_max_area().reset();
  return 1;
}

}  // namespace ista::sdc
