// SPDX-License-Identifier: MulanPSL-2.0
#include <cmath>

#include "DataManager.hpp"
#include "environment/EnvironmentCommands.hpp"

namespace ista::sdc {

TclSetMaxArea::TclSetMaxArea(const char* cmd_name, ClientData client_data) : SdcTclCmd(cmd_name, client_data)
{
  addOption(new ecc::TclDoubleOption("area", 1));
}

unsigned TclSetMaxArea::exec()
{
  ecc::TclOption* area_option = getOptionOrArg("area");
  if (!area_option->is_set_val()) {
    setTclError("set_max_area requires an area value");
    return 0;
  }
  const double area = area_option->getDoubleVal();
  if (!std::isfinite(area) || area < 0.0) {
    setTclError("set_max_area must be finite and non-negative");
    return 0;
  }
  // Canonicalize -0.0 to +0.0 so write_sdc round-trips stably.
  STADM.getDatabase().sdc().get_max_area() = (area == 0.0) ? 0.0 : area;
  addAppliedTo("design", STADM.getDatabase().network().name(), "target", "DESIGN_WIDE");
  return 1;
}

}  // namespace ista::sdc
