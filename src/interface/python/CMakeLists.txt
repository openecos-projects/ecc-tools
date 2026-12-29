set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})

pybind11_add_module(ecc_py python_moodule.cc)

# Build EccDB before the wheel install step. This is a build-order dependency,
# not a link dependency from the Python module to the EccDB shared library.
if(TARGET eccdb_database_owner)
    add_dependencies(ecc_py eccdb_database_owner)
endif()

# ecc_py statically incorporates a large part of the native ECC stack.  Leaving
# those implementation symbols in the module's dynamic symbol table lets later
# Python extensions resolve against ECC's private C++ implementation instead of
# their own dependencies (for example matplotlib.ft2font), which can abort the
# interpreter at import time.  A Python extension only needs to export its
# PyInit entry point, so keep the rest local on ELF platforms.
if(UNIX AND NOT APPLE)
    set(ECC_PY_EXPORT_MAP "${CMAKE_CURRENT_BINARY_DIR}/ecc_py.exports.map")
    configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/ecc_py.exports.map.in"
        "${ECC_PY_EXPORT_MAP}"
        COPYONLY
    )
    set_property(
        TARGET ecc_py
        APPEND_STRING PROPERTY LINK_FLAGS
        " -Wl,--version-script=${ECC_PY_EXPORT_MAP}"
    )
endif()

add_subdirectory(py_eccdb)
target_link_libraries(ecc_py PRIVATE py_eccdb ecos_diag)

if(BUILD_TESTING)
    add_test(NAME native_python_diagnostics
        COMMAND "${Python_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/native_diagnostics_test.py" "$<TARGET_FILE_DIR:ecc_py>")
endif()

set_target_properties(ecc_py PROPERTIES
    INSTALL_RPATH "$ORIGIN/lib"
)

# Native SDK installs put libeccdb_core in the prefix library directory.
# Wheels keep it alongside Tcl under ecc_tools_bin/lib.
if(ECCDB_INSTALL_SDK)
    include(GNUInstallDirs)
    if(IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}")
        set_property(TARGET ecc_py APPEND PROPERTY INSTALL_RPATH "${CMAKE_INSTALL_LIBDIR}")
    else()
        set_property(TARGET ecc_py APPEND PROPERTY INSTALL_RPATH "$ORIGIN/../${CMAKE_INSTALL_LIBDIR}")
    endif()
endif()

install(TARGETS ecc_py
    DESTINATION ecc_tools_bin
)

get_target_property(DEPENDENCIES ecc_py INTERFACE_LINK_LIBRARIES)
message(STATUS "ecc_py install prefix: ${CMAKE_INSTALL_PREFIX}")
message(STATUS "ecc_py dependencies: ${DEPENDENCIES}")
