// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#include "bindings.h"
#include "viewer/DesignModelBindings.h"
#include "viewer/GeometryOccurrenceBindings.h"
#include "viewer/GeometryPayloadBindings.h"

namespace python_interface::sdk {

void bindPayloadAndModel(py::module_& module, DatabaseClass& db)
{
  eccdb::viewer::bindGeometryPayload(module);
  eccdb::viewer::bindGeometryOccurrences(module);
  eccdb::viewer::bindDesignModel(module);
  db.def("geometry_payload",
         [](std::shared_ptr<Database> database) { return ServiceView<eccdb::GeometryPayloadService>{std::move(database)}; })
      .def("occurrences",
           [](std::shared_ptr<Database> database) { return ServiceView<eccdb::GeometryOccurrenceService>{std::move(database)}; })
      .def("model", [](std::shared_ptr<Database> database) { return ServiceView<eccdb::DesignModelAdapter>{std::move(database)}; });
}

}  // namespace python_interface::sdk
