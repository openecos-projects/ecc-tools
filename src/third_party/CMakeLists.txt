add_compile_options(-w)

if(NOT BUILD_STATIC_LIB)
    # When building shared libraries, ensure position independent code
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()

add_subdirectory(libfort)
add_subdirectory(flute3)
if(NOT DEFINED PYBIND11_FINDPYTHON)
    set(PYBIND11_FINDPYTHON ON CACHE BOOL "Use CMake FindPython for bundled pybind11")
endif()
if(PYBIND11_FINDPYTHON AND NOT Python_FOUND AND NOT Python3_FOUND)
    # Find Python here so the bundled pybind11 reuses this result instead of
    # requesting the full Development component, which also requires
    # Development.Embed (an embeddable libpython) that the manylinux build
    # images do not ship. The py_* extension modules only need the
    # Development.Module headers. Promote the imported targets to global so the
    # pybind11_add_module calls outside this directory can link them.
    find_package(Python 3.6 REQUIRED COMPONENTS Interpreter Development.Module)
    set_property(TARGET Python::Interpreter PROPERTY IMPORTED_GLOBAL TRUE)
    if(TARGET Python::Module)
        set_property(TARGET Python::Module PROPERTY IMPORTED_GLOBAL TRUE)
    endif()
endif()
add_subdirectory(pybind11)
add_subdirectory(lefdef EXCLUDE_FROM_ALL)
add_subdirectory(salt)
add_subdirectory(lemon)

function(ecc_add_highs)
    set(FAST_BUILD ON)
    set(BUILD_CXX ON)
    set(BUILD_CXX_EXE OFF)
    set(BUILD_TESTING OFF)
    set(BUILD_EXAMPLES OFF)
    set(BUILD_CXX_EXAMPLE OFF)
    set(BUILD_SHARED_LIBS OFF)
    set(FORTRAN OFF)
    set(CSHARP OFF)
    set(PYTHON_BUILD_SETUP OFF)
    set(ZLIB OFF)
    set(CUPDLP_GPU OFF)
    set(CUPDLP_FIND_CUDA OFF)
    set(HIGHS_NO_DEFAULT_THREADS ON)
    add_subdirectory(highs EXCLUDE_FROM_ALL)
endfunction()

ecc_add_highs()

set(GDSTK_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
add_subdirectory(gdstk EXCLUDE_FROM_ALL)
# add_subdirectory(mt-kahypar)
