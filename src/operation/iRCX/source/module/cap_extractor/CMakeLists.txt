if(DEBUG_IRCX_CAP_EXTRACTOR)
    message(STATUS "iRCX: DEBUG_IRCX_CAP_EXTRACTOR")
    set(CMAKE_BUILD_TYPE "Debug")
else()
    message(STATUS "iRCX: RELEASE_IRCX_CAP_EXTRACTOR")
    set(CMAKE_BUILD_TYPE "Release")
endif()

find_package(OpenMP REQUIRED)

add_library(ircx_cap_extractor
    ${IRCX_MODULE}/cap_extractor/CapExtractor.cpp
    ${IRCX_MODULE}/cap_extractor/ce_data_manager/GridNeighborhood.cpp
    ${IRCX_MODULE}/cap_extractor/pattern_cap/PatternCapExtractor.cpp
)

target_link_libraries(ircx_cap_extractor
    PUBLIC
    ircx_data_manager
    ircx_field_stack
    ircx_process_evaluator
    ircx_toolkit
    PRIVATE
    OpenMP::OpenMP_CXX
)

target_include_directories(ircx_cap_extractor
    PUBLIC
    ${IRCX_MODULE}/cap_extractor/ce_data_manager
    ${IRCX_MODULE}/cap_extractor/pattern_cap
    ${IRCX_MODULE}/cap_extractor
)
