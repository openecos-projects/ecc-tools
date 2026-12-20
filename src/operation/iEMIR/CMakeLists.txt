# SPDX-License-Identifier: MulanPSL-2.0
find_package(Eigen3 REQUIRED)
find_package(OpenMP REQUIRED)

set(HOME_IEMIR ${HOME_OPERATION}/iEMIR)
set(IEMIR_INTERFACE ${HOME_IEMIR}/interface)
set(IEMIR_SOURCE ${HOME_IEMIR}/source)
set(IEMIR_TEST ${HOME_IEMIR}/test)

# 1. Standalone PowerDataset reader library (also linked by iPW tests).
add_library(iemir_data_manager STATIC
    ${IEMIR_SOURCE}/power/InstancePowerReader.cpp
)
target_compile_features(iemir_data_manager PUBLIC cxx_std_20)
target_include_directories(iemir_data_manager
    PUBLIC
        ${IEMIR_SOURCE}/power
)
target_link_libraries(iemir_data_manager
    PUBLIC
        power_dataset
    PRIVATE
        ecc_gzip
)

# 2. Core domain, grid, and IR/EM analysis library (IDB-free, Boost-free).
add_library(iemir_core STATIC
    ${IEMIR_SOURCE}/input/Technology.cpp
    ${IEMIR_SOURCE}/input/PowerSources.cpp
    ${IEMIR_SOURCE}/input/SupplyBinding.cpp
    ${IEMIR_SOURCE}/input/LoadMapping.cpp
    ${IEMIR_SOURCE}/grid/SpatialIndex.cpp
    ${IEMIR_SOURCE}/grid/Geometry.cpp
    ${IEMIR_SOURCE}/grid/Contacts.cpp
    ${IEMIR_SOURCE}/grid/MasterNetwork.cpp
    ${IEMIR_SOURCE}/grid/IOAssembly.cpp
    ${IEMIR_SOURCE}/grid/GridBuilder.cpp
    ${IEMIR_SOURCE}/analysis/IRLinearSolver.cpp
    ${IEMIR_SOURCE}/analysis/SupplyCurrent.cpp
    ${IEMIR_SOURCE}/analysis/IRAnalysis.cpp
    ${IEMIR_SOURCE}/analysis/WindowAnalysis.cpp
    ${IEMIR_SOURCE}/analysis/EMAnalysis.cpp
)
target_compile_features(iemir_core PUBLIC cxx_std_20)
target_include_directories(iemir_core
    PUBLIC
        ${IEMIR_INTERFACE}
        ${IEMIR_SOURCE}/input
        ${IEMIR_SOURCE}/grid
        ${IEMIR_SOURCE}/analysis
)
target_link_libraries(iemir_core
    PUBLIC
        iemir_data_manager
        Eigen3::Eigen
)

# 3. Session orchestration, IDB/GDS extraction, canonical reports, and binary displays.
add_library(iemir_interface STATIC
    ${IEMIR_INTERFACE}/EMIRSession.cpp
    ${IEMIR_SOURCE}/integration/IdbAdapter.cpp
    ${IEMIR_SOURCE}/integration/GdsMasterReader.cpp
    ${IEMIR_SOURCE}/report/RunOutput.cpp
    ${IEMIR_SOURCE}/report/TextReports.cpp
    ${IEMIR_SOURCE}/report/Diagnostics.cpp
    ${IEMIR_SOURCE}/report/Displays.cpp
)
target_compile_features(iemir_interface PUBLIC cxx_std_20)
target_include_directories(iemir_interface
    PUBLIC
        ${IEMIR_INTERFACE}
    PRIVATE
        ${IEMIR_SOURCE}/integration
        ${IEMIR_SOURCE}/report
)
target_link_libraries(iemir_interface
    PRIVATE
        ecos_diag
        iemir_core
        idm
        gdstk::gdstk
        geometry_data
        OpenMP::OpenMP_CXX
)

if(BUILD_TESTING)
    add_subdirectory(${IEMIR_TEST})
endif()
