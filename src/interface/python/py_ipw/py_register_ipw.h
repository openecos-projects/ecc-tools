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

#include "py_ipw.h"
#include "py_native_operation.h"

namespace python_interface {
namespace py = pybind11;

void register_ipw(py::module& m)
{
  NativeBindings native(m);
  native.def("init_pw", initPW, py::arg("config") = py::none(), py::arg("config_dict") = std::map<std::string, std::string>{});
  py::class_<ecc::PowerDataset>(m, "PowerDataset")
      .def_readonly("path", &ecc::PowerDataset::path)
      .def_readonly("window_count", &ecc::PowerDataset::window_count)
      .def_property_readonly("mode", [](const ecc::PowerDataset& data) { return std::string(ecc::powerModeName(data.mode)); })
      .def("__fspath__", [](const ecc::PowerDataset& data) { return data.path.string(); });
  native.def("run_pw", runPW, py::arg("mode") = "average", py::kw_only(), py::arg("window_ns") = py::none());
  native.def("destroy_pw", destroyPW);
}

}  // namespace python_interface
