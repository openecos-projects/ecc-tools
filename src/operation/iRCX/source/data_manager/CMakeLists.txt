if(DEBUG_IRCX_DATA_MANAGER)
    message(STATUS "iRCX: DEBUG_IRCX_DATA_MANAGER")
    set(CMAKE_BUILD_TYPE "Debug")
else()
    message(STATUS "iRCX: RELEASE_IRCX_DATA_MANAGER")
    set(CMAKE_BUILD_TYPE "Release")
endif()

add_library(ircx_data_manager
    ${IRCX_DATA_MANAGER}/DataManager.cpp
    ${IRCX_DATA_MANAGER}/ProcessBinding.cpp
)

target_link_libraries(ircx_data_manager
    PUBLIC
    ircx_toolkit
    ircx_itf_parser
    ircx_process_types
    ircx_cap_table
    PRIVATE ircx_field_stack
)

target_include_directories(ircx_data_manager
    PUBLIC
    ${IRCX_DATA_MANAGER}/advance
    ${IRCX_DATA_MANAGER}/basic
    ${IRCX_DATA_MANAGER}
    ${IRCX_SOURCE}/field_solver/model
    ${IRCX_SOURCE}/field_solver/sfs/include
)
