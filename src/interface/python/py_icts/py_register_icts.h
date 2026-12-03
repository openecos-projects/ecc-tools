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

#include "py_icts.h"

namespace python_interface {
namespace py = pybind11;
void register_icts(pybind11::module& m)
{
  m.def("run_cts", CtsAutoRun, py::arg("cts_config"), py::arg("cts_work_dir"));
  m.def("cts_report", CtsReport, py::arg("path"));
  m.def("destroy_cts", CtsDestroy);
  m.def("cts_last_status", CtsLastStatus);
  m.def("cts_timing_feature", CtsTimingFeature);
  m.def("cts_clock_graph", CtsClockGraph);
}

}  // namespace python_interface
