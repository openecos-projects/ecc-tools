find_package(ZLIB REQUIRED)

add_library(ircx_signoff_cap_table
    signoff/CapLibrary.cpp
    signoff/CapLibraryIO.cpp
)
target_link_libraries(ircx_signoff_cap_table PUBLIC ZLIB::ZLIB)
target_include_directories(ircx_signoff_cap_table PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_features(ircx_signoff_cap_table PUBLIC cxx_std_20)

add_library(ircx_cap_table INTERFACE)
target_link_libraries(ircx_cap_table INTERFACE ircx_logger ircx_signoff_cap_table)
target_include_directories(ircx_cap_table INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_features(ircx_cap_table INTERFACE cxx_std_20)
