cmake_minimum_required(VERSION 3.20)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  project(ircx_process LANGUAGES CXX)
  include(CTest)
endif()

if(NOT TARGET ircx_itf_model)
  add_subdirectory(../itf itf)
endif()

add_library(ircx_process_types INTERFACE)
target_include_directories(ircx_process_types INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/types")
target_link_libraries(ircx_process_types INTERFACE ircx_itf_model)

add_library(ircx_process_evaluator STATIC
  src/ProcessEvaluator.cpp src/ProcessThicknessEvaluator.cpp
  src/ProcessSpatialEvaluator.cpp src/ProcessGeometryValidation.cpp)
target_link_libraries(ircx_process_evaluator PUBLIC ircx_process_types PRIVATE ircx_itf_parser)
target_include_directories(ircx_process_evaluator PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_options(ircx_process_evaluator PRIVATE -Wall -Wextra -Wpedantic)

if(BUILD_TESTING AND CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../../test" "${CMAKE_CURRENT_BINARY_DIR}/test")
endif()
