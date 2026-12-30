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
#pragma once

#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <pybind11/stl/filesystem.h>

#include "py_ista.h"
#include "py_native_operation.h"

namespace python_interface {
namespace py = pybind11;

void register_ista(py::module& m)
{
  NativeBindings native(m, "sta.corner_failed");
  native.def("init_sta", initSTA, py::arg("config") = py::none(), py::arg("config_dict") = std::map<std::string, std::string>{},
             py::arg("min_lib_paths") = std::vector<std::string>{});
  native.def("prepare_timing_model", prepareTimingModel);
  native.def("export_timing_model", exportTimingModel);
  native.def("run_sta", runSTA);
  native.def("extract_lib", extractLib);
  native.def("destroy_sta", destroySTA);
  native.def("is_model_ready", isModelReady);
  native.def("is_timing_ready", isTimingReady);
  native.def("sta_clock_graph", staClockGraph);
  native.def("set_sdc_trace_enabled", setSdcTraceEnabled, py::arg("enabled"));
  native.def("sdc_trace_json", sdcTraceJson);
  native.def("sdc_model_json", sdcModelJson);
  native.def("sta_slack", staSlack);
}

}  // namespace python_interface
