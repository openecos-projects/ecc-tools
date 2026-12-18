// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <pybind11/pybind11.h>

namespace python_interface {

void register_iemir(pybind11::module& m);

}  // namespace python_interface
