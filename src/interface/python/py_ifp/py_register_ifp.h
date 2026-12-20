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
#include <pybind11/stl/filesystem.h>

#include "py_ifp.h"
#include "py_native_operation.h"

namespace python_interface {

namespace py = pybind11;

void register_ifp(py::module& m)
{
  NativeBindings native(m);
  native.def("init_fp", init_fp, py::arg("config"));
  native.def("run_simple_fp", run_simple_fp);
  native.def("run_macro_placement", run_macro_placement);
  native.def("run_fp", run_fp);
  native.def("destroy_fp", destroy_fp);
}

}  // namespace python_interface
