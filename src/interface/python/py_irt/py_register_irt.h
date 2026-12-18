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

#include "ScriptEngine.hh"
#include "py_irt.h"
namespace python_interface {
namespace py = pybind11;
void register_irt(py::module& m)
{
  registerFastEgr(m);
  registerExactEgr(m);
  m.attr("SUPPORTS_INCREMENTAL_ECO_ROUTING") = true;
  m.attr("SUPPORTS_FAST_GR_PROBE") = true;
  m.def("init_rt", initRT, py::arg("config") = py::none(), py::arg("config_dict") = std::map<std::string, std::string>{});
  m.def("run_ert", runERT, py::arg("config") = py::none(), py::arg("config_dict") = py::dict());
  m.def("run_rt", runRT);
  m.def("check_global_route_region", checkGlobalRouteRegion, py::arg("bbox_dbu"),
        "Run through global routing, return regional overflow as JSON and release routing without writing a routed design.");
  m.def("check_global_route_regions", checkGlobalRouteRegions, py::arg("bboxes_dbu"), py::arg("export_overflow_maps") = false,
        "Run global routing once and return regional overflow reports in input order as a JSON array without writing the design.");
  m.def("destroy_rt", destroyRT);
}
}  // namespace python_interface
