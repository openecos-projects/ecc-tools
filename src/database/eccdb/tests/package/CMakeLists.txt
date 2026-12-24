# SPDX-License-Identifier: MulanPSL-2.0

add_test(NAME eccdb_sdk_header_purity_test COMMAND "${CMAKE_COMMAND}"
  "-DSDK_DIR=${ECCDB_SOURCE_DIR}/include/eccdb/sdk"
  -P "${CMAKE_CURRENT_SOURCE_DIR}/HeaderPurity.cmake")

if(TARGET eccdb_lef_import AND TARGET eccdb_def_import AND TARGET eccdb_verilog_import)
  add_executable(eccdb_sdk_consumer_test consumer/main.cpp)
  set(ECCDB_CONSUMER_TARGET eccdb_sdk_consumer_test)
  include(${CMAKE_CURRENT_SOURCE_DIR}/consumer/CheckConsumerIncludes.cmake)
  target_link_libraries(eccdb_sdk_consumer_test PRIVATE EccDB::sdk)
  add_test(NAME eccdb_sdk_consumer_test COMMAND eccdb_sdk_consumer_test)
endif()

get_property(sdk_tests DIRECTORY PROPERTY TESTS)
set_tests_properties(${sdk_tests} PROPERTIES LABELS eccdb_core)
