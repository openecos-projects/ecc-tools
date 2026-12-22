cmake_minimum_required(VERSION 3.11)

SET(CMAKE_CXX_STANDARD 20)

SET(CMAKE_BUILD_TYPE "Release")

AUX_SOURCE_DIRECTORY(./ SRC)

ADD_LIBRARY(aocv-parser STATIC ${SRC})

TARGET_INCLUDE_DIRECTORIES(aocv-parser
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${HOME_UTILITY}
)

TARGET_LINK_LIBRARIES(aocv-parser PUBLIC ecc_logger)

if(BUILD_TESTING)
    find_package(GTest REQUIRED)
    add_executable(aocv_liberty_test test/AocvLibertyTest.cc)
    target_link_libraries(aocv_liberty_test PRIVATE aocv-parser liberty GTest::gtest_main)
    add_test(NAME aocv_liberty_test COMMAND aocv_liberty_test)
endif()
