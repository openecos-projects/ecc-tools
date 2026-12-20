cmake_minimum_required(VERSION 3.11)
set(CMAKE_CXX_STANDARD 20)

# add include and lib dirs
include_directories(SYSTEM ${HOME_THIRDPARTY})
include_directories(${HOME_UTILITY})

link_directories(${CMAKE_BINARY_DIR}/lib)

# Header-only diagnostics, available without linking the ECC or Python runtime.
add_library(ecos_diag INTERFACE)
target_include_directories(ecos_diag INTERFACE ${PROJECT_SOURCE_DIR}/src)

add_subdirectory(json)
add_subdirectory(logger)

add_subdirectory(gzip)

if(BUILD_TESTING)
    add_executable(native_diagnostics_test ecos_diag/native_diagnostics_test.cpp)
    target_link_libraries(native_diagnostics_test PRIVATE ecos_diag ecc_logger ifp_logger ipw_logger ista_logger)
    set_target_properties(native_diagnostics_test PROPERTIES
        CXX_STANDARD 17
        RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
    )
    add_test(NAME native_diagnostics COMMAND native_diagnostics_test)
endif()
