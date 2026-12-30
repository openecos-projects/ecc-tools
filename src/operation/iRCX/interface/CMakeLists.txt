if(DEBUG_IRCX_INTERFACE)
    message(STATUS "iRCX: DEBUG_IRCX_INTERFACE")
    set(CMAKE_BUILD_TYPE "Debug")
else()
    message(STATUS "iRCX: RELEASE_IRCX_INTERFACE")
    set(CMAKE_BUILD_TYPE "Release")
endif()

find_package(Eigen3 REQUIRED NO_MODULE)
find_package(OpenMP REQUIRED)
include(${IRCX_SOURCE}/field_solver/field_solver.cmake)

add_library(ircx_interface
    ${IRCX_INTERFACE}/RCXInterface.cpp
    ${IRCX_INTERFACE}/RCXCaptabGen.cpp
    ${IRCX_INTERFACE}/RCXMetalShapes.cpp
    ${IRCX_FIELD_SOLVER_SOURCES}
)

add_subdirectory(${IRCX_INTERFACE}/spef_tools)

target_link_libraries(ircx_interface
    PUBLIC
    Eigen3::Eigen
    OpenMP::OpenMP_CXX
    ircx_signoff_cap_table
    ircx_field_stack
    ircx_sfs_fdm2d
    PRIVATE
    ircx_aux
    ircx_source
    geometry_builder
    idm
)

target_include_directories(ircx_interface
    PUBLIC
    ${IRCX_INTERFACE}
    ${IRCX_SOURCE}/data_manager/advance
    ${IRCX_FIELD_SOLVER_PUBLIC_INCLUDES}
    PRIVATE
    ${IRCX_FIELD_SOLVER_PRIVATE_INCLUDES}
)
