find_package(ZLIB REQUIRED)

add_library(ircx_cap_table_v2
    v2/CapLibraryIO.cpp
)
target_link_libraries(ircx_cap_table_v2 PUBLIC ZLIB::ZLIB)
target_include_directories(ircx_cap_table_v2 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_features(ircx_cap_table_v2 PUBLIC cxx_std_20)

add_library(ircx_cap_table INTERFACE)
target_link_libraries(ircx_cap_table INTERFACE ircx_logger ircx_cap_table_v2)
target_include_directories(ircx_cap_table INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_features(ircx_cap_table INTERFACE cxx_std_20)
