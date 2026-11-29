find_package(GTest REQUIRED)
find_package(ZLIB REQUIRED)
include(GoogleTest)

add_executable(GdsDesignExporterTest GdsDesignExporterTest.cpp)
target_link_libraries(GdsDesignExporterTest PRIVATE
  eccdb_gds_export eccdb_database_owner ecc_gds_writer GTest::gtest_main ZLIB::ZLIB)
if(TARGET IdbBuilder)
  target_compile_definitions(GdsDesignExporterTest PRIVATE WP06B2_LEGACY_GDS)
  target_link_libraries(GdsDesignExporterTest PRIVATE IdbBuilder)
endif()
gtest_discover_tests(GdsDesignExporterTest)
