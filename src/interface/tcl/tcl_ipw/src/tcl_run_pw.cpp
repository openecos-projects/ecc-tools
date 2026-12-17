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
#include "PWInterface.hpp"
#include "tcl_pw.h"
#include "tcl_util.h"

namespace tcl {

TclRunPW::TclRunPW(const char* cmd_name) : TclCmd(cmd_name)
{
  addOption(new TclStringOption("-mode", 0));
  addOption(new TclStringOption("-window_ns", 0));
}

unsigned TclRunPW::exec()
{
  if (!check())
    return 0;
  auto* interp = ScriptEngine::getOrCreateInstance()->get_interp();
  auto* mode = getOptionOrArg("-mode");
  auto* size = getOptionOrArg("-window_ns");
  try {
    std::optional<double> window_ns;
    if (size->is_set_val()) {
      double value = 0.0;
      if (Tcl_GetDouble(interp, size->getStringVal(), &value) != TCL_OK)
        return 0;
      window_ns = value;
    }
    const auto dataset = PWI.runPW(ecc::parsePowerMode(mode->is_set_val() ? mode->getStringVal() : "average"), window_ns);
    Tcl_SetObjResult(interp, Tcl_NewStringObj(dataset.path.string().c_str(), -1));
    return 1;
  } catch (const std::exception& error) {
    Tcl_SetObjResult(interp, Tcl_NewStringObj(error.what(), -1));
    return 0;
  }
}

}  // namespace tcl
