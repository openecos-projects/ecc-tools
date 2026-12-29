# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2026 Peng Cheng Laboratory

add_library(py_eccdb
    py_eccdb.cpp
    py_core_types.cpp
    py_design_api.cpp
    RouteValidation.cpp
    py_route_edit.cpp
    PlacementUsage.cpp
    py_design_views.cpp
    py_tech_lib.cpp
    py_geometry_view.cpp
    py_design_model.cpp
    DesignModelAdapter.cpp
    py_columnar.cpp
    py_place_session.cpp
    py_buffer_actions.cpp
    py_eco.cpp
    py_fast_egr.cpp
    py_tools.cpp
)

if(DEFINED ECC_PY_BUILD_OUTPUT_DIRECTORY)
    set_target_properties(ecc_py PROPERTIES LIBRARY_OUTPUT_DIRECTORY "${ECC_PY_BUILD_OUTPUT_DIRECTORY}")
endif()

set_target_properties(py_eccdb PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)

target_link_libraries(py_eccdb
    PUBLIC
        eccdb_scripting
        pybind11::pybind11
)

target_include_directories(py_eccdb
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
)

target_include_directories(py_eccdb PRIVATE
    ${PROJECT_SOURCE_DIR}/src/database/eccdb/service
    ${PROJECT_SOURCE_DIR}/src/database/eccdb/io
    ${PROJECT_SOURCE_DIR}/src/database/eccdb/storage
)
target_link_libraries(py_eccdb PRIVATE ecos_diag ecc_replay_capture eccdb_binary_v3 eccdb_place_adapter eccdb_irt_adapter irt_early_router flute)

if(ECCDB_BUILD_TESTS AND TARGET eccdb_lef_import AND TARGET eccdb_def_import)
    add_test(NAME eccdb_route_patch_smoke
        COMMAND "${CMAKE_COMMAND}" -E env
            "PYTHONPATH=$<TARGET_FILE_DIR:ecc_py>"
            "${Python_EXECUTABLE}"
            "${PROJECT_SOURCE_DIR}/src/database/eccdb/tests/unified_geometry/RoutePatchSmoke.py"
    )
    add_test(NAME eccdb_service_bindings_smoke
        COMMAND "${CMAKE_COMMAND}" -E env
            "PYTHONPATH=$<TARGET_FILE_DIR:ecc_py>"
            "${Python_EXECUTABLE}"
            "${PROJECT_SOURCE_DIR}/src/database/eccdb/tests/unified_geometry/ServiceBindingsSmoke.py"
    )
endif()
