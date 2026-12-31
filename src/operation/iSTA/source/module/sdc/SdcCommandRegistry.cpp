// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the License at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "CommandRegistration.hpp"
#include "DataManager.hpp"
#include "SdcCommand.hpp"
#include "SdcTclCmd.hpp"
#include "SetUnits.hpp"
#include "clock/ClockCommands.hpp"
#include "compat/CompatibilityCommands.hpp"
#include "environment/EnvironmentCommands.hpp"
#include "exception/PathExceptionCommand.hpp"
#include "shell/EditingCommands.hpp"
#include "shell/ObjectCommands.hpp"
#include "shell/WriteSdc.hpp"

namespace ista::sdc {

namespace {

void registerShellCommands(SdcCommand& interpreter)
{
  registerSelectorCommand<TclRemoveFromCollection>(interpreter, "remove_from_collection");
  registerSelectorCommand<TclGetDesigns>(interpreter, "get_designs");
  registerSelectorCommand<TclGetDesigns>(interpreter, "get_design");
  registerSelectorCommand<TclGetFullName>(interpreter, "get_object_name");
  registerSelectorCommand<TclGetGeneratedClocks>(interpreter, "get_generated_clocks");
  registerConstraintCommand<TclRemoveClockLatency>(interpreter, "remove_clock_latency");
  registerConstraintCommand<TclRemoveClockUncertainty>(interpreter, "remove_clock_uncertainty");
  registerConstraintCommand<TclRemoveMaxArea>(interpreter, "remove_max_area");
  registerConstraintCommand<TclRemovePropagatedClock>(interpreter, "remove_propagated_clock");
  registerConstraintCommand<TclResetPath>(interpreter, "reset_path");
  interpreter.createCmd("write_sdc", &writeSdcCommand);
  interpreter.markConstraintCommand("set_units");
}

void registerObjectQueryCommands(SdcCommand& interpreter)
{
  registerSelectorCommand<TclCurrentDesign>(interpreter, "current_design");
  registerSelectorCommand<TclAllInputs>(interpreter, "all_inputs");
  registerSelectorCommand<TclAllOutputs>(interpreter, "all_outputs");
  registerSelectorCommand<TclAllClocks>(interpreter, "all_clocks");
  registerSelectorCommand<TclGetClocks>(interpreter, "get_clock");
  registerSelectorCommand<TclGetClocks>(interpreter, "get_clocks");
  registerSelectorCommand<TclGetLibs>(interpreter, "get_lib");
  registerSelectorCommand<TclGetLibs>(interpreter, "get_libs");
  registerSelectorCommand<TclGetLibCells>(interpreter, "get_lib_cell");
  registerSelectorCommand<TclGetLibCells>(interpreter, "get_lib_cells");
  registerSelectorCommand<TclGetLibPins>(interpreter, "get_lib_pin");
  registerSelectorCommand<TclGetLibPins>(interpreter, "get_lib_pins");
  registerSelectorCommand<TclGetPorts>(interpreter, "get_port");
  registerSelectorCommand<TclGetPorts>(interpreter, "get_ports");
  registerSelectorCommand<TclGetCells>(interpreter, "get_cell");
  registerSelectorCommand<TclGetCells>(interpreter, "get_cells");
  registerSelectorCommand<TclGetNets>(interpreter, "get_net");
  registerSelectorCommand<TclGetNets>(interpreter, "get_nets");
  registerSelectorCommand<TclGetPins>(interpreter, "get_pins");
}

void registerClockConstraintCommands(SdcCommand& interpreter)
{
  registerConstraintCommand<TclCreateClock>(interpreter, "create_clock");
  registerConstraintCommand<TclCreateGeneratedClock>(interpreter, "create_generated_clock");
  registerConstraintCommand<TclSetClockGroups>(interpreter, "set_clock_groups");
  registerConstraintCommand<TclSetClockLatency>(interpreter, "set_clock_latency");
  registerConstraintCommand<TclSetClockTransition>(interpreter, "set_clock_transition");
  registerConstraintCommand<TclSetClockUncertainty>(interpreter, "set_clock_uncertainty");
  registerConstraintCommand<TclSetPropagatedClock>(interpreter, "set_propagated_clock");
}

void registerEnvironmentConstraintCommands(SdcCommand& interpreter)
{
  registerConstraintCommand<TclSetDrivingCell>(interpreter, "set_driving_cell");
  registerConstraintCommand<TclSetInputDelay>(interpreter, "set_input_delay");
  registerConstraintCommand<TclSetOutputDelay>(interpreter, "set_output_delay");
  registerConstraintCommand<TclSetInputTransition>(interpreter, "set_input_transition");
  registerConstraintCommand<TclSetLoad>(interpreter, "set_load");
  registerConstraintCommand<TclSetMaxArea>(interpreter, "set_max_area");
  registerConstraintCommand<TclSetMaxFanout>(interpreter, "set_max_fanout");
  registerConstraintCommand<TclSetElectricalLimit>(interpreter, "set_max_transition");
  registerConstraintCommand<TclSetElectricalLimit>(interpreter, "set_max_capacitance");
  registerConstraintCommand<TclSetTimingDerate>(interpreter, "set_timing_derate");
  registerConstraintCommand<TclSetCaseAnalysis>(interpreter, "set_case_analysis");
  registerConstraintCommand<TclSetDontTouch>(interpreter, "set_dont_touch");
  registerConstraintCommand<TclSetDontTouchNetwork>(interpreter, "set_dont_touch_network");
  registerConstraintCommand<TclSetSizeOnly>(interpreter, "set_size_only");
}

void registerPathExceptionCommands(SdcCommand& interpreter)
{
  registerConstraintCommand<TclSetFalsePath>(interpreter, "set_false_path");
  registerConstraintCommand<TclSetMaxDelay>(interpreter, "set_max_delay");
  registerConstraintCommand<TclSetMinDelay>(interpreter, "set_min_delay");
  registerConstraintCommand<TclSetMulticyclePath>(interpreter, "set_multicycle_path");
}

}  // namespace

void registerSdcCommands(SdcCommand& interpreter)
{
  registerCommand<TclSetUnits>(interpreter, "set_units");
  registerShellCommands(interpreter);
  registerCompatibilityCommands(interpreter);
  registerObjectQueryCommands(interpreter);
  registerClockConstraintCommands(interpreter);
  registerEnvironmentConstraintCommands(interpreter);
  registerPathExceptionCommands(interpreter);
}

}  // namespace ista::sdc
