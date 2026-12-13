// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#include <pybind11/stl.h>

#include "bindings.h"
#include "design/DesignStore.h"

namespace python_interface::sdk {
using namespace eccdb;

void bindDesignModelView(py::module_& module, DatabaseClass& db);

namespace {

std::vector<uint64_t> instances(Database& db, Rect rect)
{
  std::vector<uint64_t> result;
  for (const auto id : db.context().design().instanceIndex().queryInstances(rect))
    result.push_back(id.packed());
  return result;
}

}  // namespace

void bindGeometryView(py::module_& module, DatabaseClass& db)
{
  using namespace py::literals;
  db.def("query_instances_in_rect", instances, "rect"_a);
  bindDesignModelView(module, db);
}

}  // namespace python_interface::sdk
