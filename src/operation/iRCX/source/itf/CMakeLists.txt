cmake_minimum_required(VERSION 3.20)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  project(ircx_itf LANGUAGES CXX)
  include(CTest)
endif()

find_package(FLEX 2.6 REQUIRED)
find_package(BISON 3.7 REQUIRED)
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")
BISON_TARGET(IRCXItfGrammar src/syntax/itf_parser.y "${CMAKE_CURRENT_BINARY_DIR}/generated/itf_parser.cpp"
  DEFINES_FILE "${CMAKE_CURRENT_BINARY_DIR}/generated/itf_parser.hpp"
  COMPILE_FLAGS "-Wall -Werror=conflicts-sr -Werror=conflicts-rr")
FLEX_TARGET(IRCXItfScanner src/syntax/itf_lexer.l "${CMAKE_CURRENT_BINARY_DIR}/generated/itf_scanner.cpp")
ADD_FLEX_BISON_DEPENDENCY(IRCXItfScanner IRCXItfGrammar)

add_library(ircx_itf_model INTERFACE)
target_compile_features(ircx_itf_model INTERFACE cxx_std_20)
target_include_directories(ircx_itf_model INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/model")

add_library(ircx_itf_parser STATIC
  src/Reader.cpp src/Builder.cpp src/ConductorBuilder.cpp src/DielectricBuilder.cpp src/ViaBuilder.cpp
  src/PatternBuilder.cpp src/ConductorGeometry.cpp src/CoverageBuilder.cpp src/TsvBuilder.cpp
  src/TableBuilder.cpp src/ThicknessModelBuilder.cpp src/Defaults.cpp src/StackResolver.cpp
  src/syntax/Syntax.cpp ${BISON_IRCXItfGrammar_OUTPUTS} ${FLEX_IRCXItfScanner_OUTPUTS})
target_link_libraries(ircx_itf_parser PUBLIC ircx_itf_model)
target_include_directories(ircx_itf_parser PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
  PRIVATE src src/syntax "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_compile_options(ircx_itf_parser PRIVATE -Wall -Wextra -Wpedantic)

if(BUILD_TESTING AND CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../../test" "${CMAKE_CURRENT_BINARY_DIR}/test")
endif()
