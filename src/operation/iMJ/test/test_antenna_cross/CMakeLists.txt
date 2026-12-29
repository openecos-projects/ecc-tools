add_executable(imj_antenna_fixture_test antenna_fixture.cpp)
target_link_libraries(imj_antenna_fixture_test PRIVATE
    imj_antenna_checker eccdb_imj_adapter eccdb_core eccdb_lef_import eccdb_def_import)

set(ruleless_data ${IMJ_TEST}/test_antenna_checker/data)
add_test(NAME test_imj_antenna_ruleless COMMAND imj_antenna_fixture_test
    ${ruleless_data}/tech_ruleless.lef ${ruleless_data}/cell.lef ${ruleless_data}/design_ruleless.def.in --check-ruleless)

find_package(Python3 COMPONENTS Interpreter QUIET)
find_program(KLAYOUT_BIN klayout)

if(Python3_Interpreter_FOUND AND KLAYOUT_BIN)
    add_test(
        NAME test_imj_antenna_cross
        COMMAND
            ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_cross_check.py
            --fixture $<TARGET_FILE:imj_antenna_fixture_test>
            --klayout ${KLAYOUT_BIN}
            --src ${CMAKE_CURRENT_SOURCE_DIR}
            --data ${CMAKE_CURRENT_SOURCE_DIR}/data
            --work ${CMAKE_CURRENT_BINARY_DIR}/cross_work
    )
    set_tests_properties(test_imj_antenna_cross PROPERTIES TIMEOUT 600)
else()
    message(STATUS "test_imj_antenna_cross: skipped (python3 and/or klayout not found)")
endif()
