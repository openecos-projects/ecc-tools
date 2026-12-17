find_package(ZLIB REQUIRED)
add_library(ecc_gzip GzipStream.cpp)
target_include_directories(ecc_gzip PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(ecc_gzip PUBLIC ZLIB::ZLIB)
