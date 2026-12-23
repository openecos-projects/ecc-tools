if(DEBUG_IRCX_SPEF_WRITER)
    message(STATUS "iRCX: DEBUG_IRCX_SPEF_WRITER")
    set(CMAKE_BUILD_TYPE "Debug")
else()
    message(STATUS "iRCX: RELEASE_IRCX_SPEF_WRITER")
    set(CMAKE_BUILD_TYPE "Release")
endif()

add_library(ircx_spef_writer
    ${IRCX_MODULE}/spef_writer/SPEFSanitizer.cpp
    ${IRCX_MODULE}/spef_writer/SPEFWriter.cpp
    ${IRCX_MODULE}/spef_writer/sw_data_manager/SPEFModelBuilder.cpp
)

find_package(OpenMP REQUIRED)

target_link_libraries(ircx_spef_writer
    PUBLIC
    geometry_data
    ircx_data_manager
    ircx_toolkit
    PRIVATE
    OpenMP::OpenMP_CXX
    geometry_builder
    ecc_gzip
)

target_include_directories(ircx_spef_writer
    PUBLIC
    ${IRCX_MODULE}/spef_writer
    PRIVATE
    ${IRCX_MODULE}/spef_writer/sw_data_manager
)
