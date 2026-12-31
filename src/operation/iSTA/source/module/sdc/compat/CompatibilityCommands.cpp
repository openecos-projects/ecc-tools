// SPDX-License-Identifier: MulanPSL-2.0
#include "compat/CompatibilityCommands.hpp"

#include "CommandRegistration.hpp"
#include "compat/GetFan.hpp"
#include "shell/EditingCommands.hpp"
#include "shell/ObjectCommands.hpp"
namespace ista::sdc {
void registerCompatibilityCommands(SdcCommand& interpreter)
{
  registerSelectorCommand<TclAllDelayCorners>(interpreter, "all_delay_corners");
  registerSelectorCommand<TclGetFullName>(interpreter, "get_full_name");
  registerSelectorCommand<TclGetName>(interpreter, "get_name");
  registerSelectorCommand<TclGetFan>(interpreter, "get_fanin");
  registerSelectorCommand<TclGetFan>(interpreter, "get_fanout");
  registerConstraintCommand<TclRemoveClockLatency>(interpreter, "unset_clock_latency");
  registerConstraintCommand<TclRemoveClockUncertainty>(interpreter, "unset_clock_uncertainty");
  registerConstraintCommand<TclRemovePropagatedClock>(interpreter, "unset_propagated_clock");
  registerConstraintCommand<TclResetPath>(interpreter, "unset_path_exceptions");
}
}  // namespace ista::sdc
