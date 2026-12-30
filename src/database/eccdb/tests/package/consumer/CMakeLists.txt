# SPDX-License-Identifier: MulanPSL-2.0

cmake_minimum_required(VERSION 3.20)
project(eccdb_sdk_consumer LANGUAGES CXX)

find_package(EccDB CONFIG REQUIRED COMPONENTS sdk)

get_target_property(_sdk_libraries EccDB::sdk INTERFACE_LINK_LIBRARIES)
if(NOT _sdk_libraries STREQUAL "EccDB::c")
  message(FATAL_ERROR "Unexpected EccDB::sdk link interface: ${_sdk_libraries}")
endif()
if(CMAKE_DISABLE_FIND_PACKAGE_Boost AND Boost_FOUND)
  message(FATAL_ERROR "EccDB::sdk unexpectedly found Boost")
endif()

enable_testing()
add_executable(eccdb_sdk_consumer main.cpp)
set_target_properties(eccdb_sdk_consumer PROPERTIES CXX_EXTENSIONS OFF)
set(ECCDB_CONSUMER_TARGET eccdb_sdk_consumer)
include(${CMAKE_CURRENT_SOURCE_DIR}/CheckConsumerIncludes.cmake)
target_link_libraries(eccdb_sdk_consumer PRIVATE EccDB::sdk)
add_test(NAME eccdb_sdk_consumer COMMAND eccdb_sdk_consumer)
