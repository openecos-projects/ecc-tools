// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#include "bindings.h"
#include "DesignModelBindings.h"

namespace python_interface::sdk {

void bindDesignModelView(py::module_& module, DatabaseClass& db)
{
  eccdb::viewer::bindDesignModel(module);
  db.def("model", [](std::shared_ptr<Database> database) { return ServiceView<eccdb::DesignModelAdapter>{std::move(database)}; });
}

}  // namespace python_interface::sdk
