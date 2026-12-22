# SPDX-License-Identifier: MulanPSL-2.0

add_library(ecc_replay_capture STATIC ReplayCapture.cpp ReplayGeometry.cpp)
target_include_directories(ecc_replay_capture PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(ecc_replay_capture PUBLIC EccDB::core)

if(BUILD_TESTING)
  add_executable(GeometrySpefDisplayTest test/GeometrySpefDisplayTest.cpp)
  target_link_libraries(GeometrySpefDisplayTest PRIVATE ecc_replay_capture)
  target_compile_options(GeometrySpefDisplayTest PRIVATE -UNDEBUG)
  add_test(NAME GeometrySpefDisplayTest COMMAND GeometrySpefDisplayTest)

  if(UNIX)
    add_executable(ReplayCaptureGateTest test/ReplayCaptureGateTest.cpp)
    target_link_libraries(ReplayCaptureGateTest PRIVATE ecc_replay_capture)
    target_compile_options(ReplayCaptureGateTest PRIVATE -UNDEBUG)
    add_test(NAME ReplayCaptureGateTest COMMAND ReplayCaptureGateTest)
  endif()
endif()
