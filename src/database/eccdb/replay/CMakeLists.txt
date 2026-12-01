# SPDX-License-Identifier: MulanPSL-2.0

add_library(eccdb_replay STATIC ReplayCapture.cpp ReplayGeometry.cpp)
target_include_directories(eccdb_replay PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(eccdb_replay PUBLIC EccDB::core)

if(BUILD_TESTING)
  add_executable(GeometrySpefDisplayTest test/GeometrySpefDisplayTest.cpp)
  target_link_libraries(GeometrySpefDisplayTest PRIVATE eccdb_replay)
  target_compile_options(GeometrySpefDisplayTest PRIVATE -UNDEBUG)
  add_test(NAME GeometrySpefDisplayTest COMMAND GeometrySpefDisplayTest)

  if(UNIX)
    add_executable(ReplayCaptureGateTest test/ReplayCaptureGateTest.cpp)
    target_link_libraries(ReplayCaptureGateTest PRIVATE eccdb_replay)
    target_compile_options(ReplayCaptureGateTest PRIVATE -UNDEBUG)
    add_test(NAME ReplayCaptureGateTest COMMAND ReplayCaptureGateTest)
  endif()
endif()
