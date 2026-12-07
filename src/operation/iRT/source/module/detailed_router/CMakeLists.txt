if(DEBUG_IRT_DETAILED_ROUTER)
    message(STATUS "RT: DEBUG_IRT_DETAILED_ROUTER")
    set(CMAKE_BUILD_TYPE "Debug")
else()
    message(STATUS "RT: RELEASE_IRT_DETAILED_ROUTER")
    set(CMAKE_BUILD_TYPE "Release")
endif()

set(IRT_DETAILED_ROUTER ${IRT_MODULE}/detailed_router)

add_library(irt_detailed_router
    ${IRT_MODULE}/detailed_router/DetailedRouter.cpp
    ${IRT_DETAILED_ROUTER}/DRReplay.cpp
    ${IRT_DETAILED_ROUTER}/refinement/DRRefinement.cpp
)

target_link_libraries(irt_detailed_router
    PUBLIC
    irt_data_manager
    irt_module
    irt_toolkit
    PRIVATE
    irt_replay_routing
)

target_include_directories(irt_detailed_router
    PUBLIC
    ${IRT_MODULE}/detailed_router/dr_data_manager
    ${IRT_MODULE}/detailed_router
)
