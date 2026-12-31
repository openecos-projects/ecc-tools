# ***************************************************************************************
# Copyright (c) 2023-2025 Peng Cheng Laboratory
# Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
# Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
#
# iEDA is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
# http://license.coscl.org.cn/MulanPSL2
#
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
#
# See the Mulan PSL v2 for more details.
# ***************************************************************************************

cmake_minimum_required(VERSION 3.11)
project(ecc)

include(CTest)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_VERBOSE_MAKEFILE OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Choose linker for linking
set(LINKER "default" CACHE STRING "Select linker type (default, lld, mold)")
set_property(CACHE LINKER PROPERTY STRINGS "default" "lld" "mold")
string(TOLOWER "${LINKER}" LINKER_CHOICE)



set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_CXX_FLAGS_RELEASE "$ENV{CXXFLAGS} -O3 -DNDEBUG -Wall -Werror=return-type")
set(CMAKE_CXX_FLAGS_DEBUG "$ENV{CXXFLAGS} -O0 -g -Wall -Werror=return-type")
# set(CMAKE_BUILD_TYPE "Release")
set(BUILD_ECOS ON)
set(CMAKE_CXX_FLAGS_DEBUG "$ENV{CXXFLAGS} -O0 -Wall -g2 -ggdb -Werror=return-type")

# if(NOT DEFINED CMAKE_BUILD_TYPE OR CMAKE_BUILD_TYPE STREQUAL "")
#     set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Build type (default: Release)" FORCE)
# endif()

if(DEFINED BUILD_ECOS)
    option(BUILD_STATIC_LIB "Build static library OFF" OFF)
    option(BUILD_PYTHON "Build Python bindings ON" ON)
else()
    option(BUILD_STATIC_LIB "Build static library (default ON)" ON)
    option(BUILD_PYTHON "Build Python bindings (default OFF)" OFF)
endif()
option(USE_PROFILER "Enable performance profiling (default OFF)" OFF)
option(SANITIZER "Enable address sanitizer (default OFF)" OFF)
option(COMPATIBILITY_MODE "Enable compatibility mode (disable aggressive optimizations)" ON)
# Shadow any stale COMPATIBILITY_MODE=OFF in restored CMakeCache.txt so portable
# builds never silently turn on -march=native / -flto=auto across CI runners.
set(COMPATIBILITY_MODE ON)
option(IECO_ENABLE_OPENSTA "Enable optional OpenSTA timing backend in iECO (GPLv3)" OFF)
set(IECO_OPENSTA_SOURCE_DIR "" CACHE PATH "Optional external path to OpenSTA source tree (defaults to src/third_party/OpenSTA)")

if(LINKER_CHOICE STREQUAL "lld")
    find_program(LLD_PATH NAMES "ld.lld" "lld")
    if(LLD_PATH)
        message(STATUS "Use LLD linker: ${LLD_PATH}")
        add_link_options("-fuse-ld=lld")
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            # https://github.com/llvm/llvm-project/issues/41791
            message(STATUS "Disable compatibility-sensitive optimizations for GNU + LLD")
            if(COMPATIBILITY_MODE_DEFINED AND NOT COMPATIBILITY_MODE)
                message(FATAL_ERROR "GNU + LLD requires COMPATIBILITY_MODE=ON because ld.lld does not handle GCC LTO objects reliably")
            endif()
            if(NOT COMPATIBILITY_MODE_DEFINED)
                set(COMPATIBILITY_MODE ON)
            endif()
            set(CMAKE_INTERPROCEDURAL_OPTIMIZATION OFF)
        endif()
    else()
        message(WARNING "LLD not found. Falling back to system default linker.")
    endif()

elseif(LINKER_CHOICE STREQUAL "mold")
    find_program(MOLD_PATH NAMES "mold")
    if(MOLD_PATH)
        message(STATUS "Use MOLD linker: ${MOLD_PATH}")
        add_link_options("-fuse-ld=mold")
    else()
        message(WARNING "MOLD not found. Falling back to system default linker.")
    endif()
endif()

# Define GLOG_USE_GLOG_EXPORT for glog 0.7.1+ compatibility
add_definitions(-DGLOG_USE_GLOG_EXPORT)

if(NOT DEFINED CMD_BUILD)
    set(SANITIZER OFF)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${PROJECT_SOURCE_DIR}/bin)
endif()

if(BUILD_PYTHON AND BUILD_STATIC_LIB)
    message(FATAL_ERROR "Cannot enable both BUILD_PYTHON and BUILD_STATIC_LIB")
endif()

if(BUILD_PYTHON AND IECO_ENABLE_OPENSTA)
    message(FATAL_ERROR "ADR-05: Cannot enable both BUILD_PYTHON and IECO_ENABLE_OPENSTA. Python wheel builds must keep IECO_ENABLE_OPENSTA=OFF.")
endif()

if(SANITIZER AND NOT COMPATIBILITY_MODE)
    message(WARNING "Address sanitizer may conflict with aggressive optimization")
endif()

if(BUILD_PYTHON)
    set(BUILD_STATIC_LIB OFF)
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fPIC")
    set(ECC_INSTALL_LIB_DIR ${CMAKE_INSTALL_PREFIX}/ecc_tools_bin/lib)
else()
    set(ECC_INSTALL_LIB_DIR ${CMAKE_INSTALL_PREFIX})
endif()

if (BUILD_STATIC_LIB)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "Disable shared libs" FORCE)
    set(CMAKE_POSITION_INDEPENDENT_CODE OFF)
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -static-libstdc++ -static-libgcc")
else()
    # When building shared libraries, ensure position independent code
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()

if(NOT COMPATIBILITY_MODE)
    set(CMAKE_BUILD_TYPE "Release")
    add_compile_options(-flto=auto)
    add_link_options(-flto=auto)
    set(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} -march=native -mtune=native -fdata-sections -ffunction-sections")
    set(CMAKE_EXE_LINKER_FLAGS_RELEASE "-Wl,--gc-sections")

    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION TRUE)
    set(CMAKE_AR "gcc-ar")
    set(CMAKE_RANLIB "gcc-ranlib")
    
endif()

if(USE_PROFILER)
    list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")
    find_package(PROFILER REQUIRED) 
    message("LIBPROFILER_LIBRARY: ${LIBPROFILER_LIBRARY}")
endif()

if(SANITIZER)
    add_definitions(-DUSE_CPP_STD)
    add_compile_options("-fsanitize=address")
    add_link_options("-fsanitize=address")
    message("address sanitizer load")
endif()

set(HOME_CMAKE ${PROJECT_SOURCE_DIR}/cmake)
set(HOME_UTILITY ${PROJECT_SOURCE_DIR}/src/utility)
set(HOME_DATABASE ${PROJECT_SOURCE_DIR}/src/database)
set(HOME_INTERFACE ${PROJECT_SOURCE_DIR}/src/interface)
set(HOME_OPERATION ${PROJECT_SOURCE_DIR}/src/operation)
set(HOME_PLATFORM ${PROJECT_SOURCE_DIR}/src/platform)
set(HOME_EVALUATION ${PROJECT_SOURCE_DIR}/src/feature/evaluation)
set(HOME_THIRDPARTY ${PROJECT_SOURCE_DIR}/src/third_party)

SET(THIRD_PARTY_HOME ${HOME_THIRDPARTY})

add_definitions("-DBOOST_ALLOW_DEPRECATED_HEADERS")
add_definitions("-DBOOST_BIND_GLOBAL_PLACEHOLDERS")

find_package(Boost 1.91.0 EXACT CONFIG QUIET)
if(NOT Boost_FOUND)
    list(FIND Boost_CONSIDERED_VERSIONS "1.85.0" _boost_1_85_index)
    if(NOT _boost_1_85_index EQUAL -1)
        message(FATAL_ERROR "Boost 1.85.0 contains a critical known bug and must not be used. Install Boost 1.91.0 exactly.")
    endif()
    message(FATAL_ERROR "Boost 1.91.0 exactly is required.")
endif()

include_directories(SYSTEM
    ## third party
    ${Boost_INCLUDE_DIRS}
    ${THIRD_PARTY_HOME}
    ${THIRD_PARTY_HOME}/json
)

find_package(OpenMP REQUIRED)
if (OPENMP_CXX_FOUND)
    message("OPENMP FOUND")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${OpenMP_C_FLAGS}")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${OpenMP_CXX_FLAGS}")
endif()

# Disable building tests and examples in libfort project
set(FORT_ENABLE_TESTING OFF CACHE INTERNAL "")

add_subdirectory(src/third_party)
add_subdirectory(src/utility)
add_subdirectory(src/apps)
add_subdirectory(src/database)
add_subdirectory(src/interface)
add_subdirectory(src/operation)
add_subdirectory(src/platform)
add_subdirectory(src/feature)
