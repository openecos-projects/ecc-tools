// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#include "py_eccdb.h"

#include "bindings.h"

namespace python_interface {

void register_eccdb(pybind11::module_& module)
{
  auto sdk_module = module.def_submodule("eccdb", "Native EccDB database and design tools.");
  sdk_module.attr("SUPPORTS_INCREMENTAL_ECO_ROUTING") = true;
  sdk_module.attr("SUPPORTS_FAST_GR_PROBE") = true;
  sdk_module.attr("NATIVE_DEF_GZIP") = true;
  sdk_module.attr("NATIVE_THREAD_OVERRIDES") = true;
  sdk_module.attr("LIBERTY_CACHE") = true;
  sdk_module.attr("GDS_EXPORT_REPORT") = true;
  sdk_module.attr("GDS_TRANSITIVE_LIBRARY_MERGE") = true;
  sdk::DatabaseClass database(sdk_module, "Database");
  sdk::bindCoreTypes(sdk_module, database);
  sdk::bindTechLib(sdk_module, database);
  sdk::bindDesignApi(sdk_module, database);
  sdk::bindRouteEdit(database);
  sdk::bindDesignViews(sdk_module, database);
  sdk::bindGeometryView(sdk_module, database);
  sdk::bindColumnar(sdk_module, database);
  sdk::bindEco(database);
  sdk::bindPlaceSession(sdk_module);
  sdk::bindFastEgr(sdk_module);
  sdk::bindTools(sdk_module, database);
}

}  // namespace python_interface
