if(DEBUG_IRT_SPACING_OPTIMIZER)
    message(STATUS "RT: DEBUG_IRT_SPACING_OPTIMIZER")
    set(CMAKE_BUILD_TYPE "Debug")
else()
    message(STATUS "RT: RELEASE_IRT_SPACING_OPTIMIZER")
    set(CMAKE_BUILD_TYPE "Release")
endif()

add_library(irt_spacing_optimizer
    ## module spacing_optimizer
    ${IRT_MODULE}/spacing_optimizer/SpacingOptimizer.cpp
)

target_link_libraries(irt_spacing_optimizer
    PUBLIC
    irt_data_manager
    irt_module
    irt_toolkit
)

target_include_directories(irt_spacing_optimizer
    PUBLIC
    ${IRT_MODULE}/spacing_optimizer
)
