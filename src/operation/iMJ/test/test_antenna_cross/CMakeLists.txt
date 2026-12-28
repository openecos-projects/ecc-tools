# The cross-check is optional: it needs python3 and a klayout binary on PATH.
# The native regression for the same bug lives in test_antenna_reporting
# (testRulelessLayerAreaAccumulates) and always runs.

find_package(Python3 COMPONENTS Interpreter QUIET)
find_program(KLAYOUT_BIN klayout)

if(Python3_Interpreter_FOUND AND KLAYOUT_BIN)
    add_test(
        NAME test_imj_antenna_cross
        COMMAND
            ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/run_cross_check.py
            --ecc-bin $<TARGET_FILE:ecc_bin>
            --klayout ${KLAYOUT_BIN}
            --src ${CMAKE_CURRENT_SOURCE_DIR}
            --data ${CMAKE_CURRENT_SOURCE_DIR}/data
            --work ${CMAKE_CURRENT_BINARY_DIR}/cross_work
    )
    set_tests_properties(test_imj_antenna_cross PROPERTIES TIMEOUT 600)
else()
    message(STATUS "test_imj_antenna_cross: skipped (python3 and/or klayout not found)")
endif()
