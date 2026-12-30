# SPDX-License-Identifier: MulanPSL-2.0
add_executable(iemir_ir_em_test ${IEMIR_TEST}/iemir_ir_em_test.cpp)
target_link_libraries(iemir_ir_em_test PRIVATE iemir_core iemir_interface geometry_data)
target_include_directories(iemir_ir_em_test PRIVATE ${IEMIR_SOURCE}/report)
add_test(NAME iemir_ir_em_test COMMAND iemir_ir_em_test)

add_executable(iemir_geometry_test ${IEMIR_TEST}/geometry_test.cpp)
target_link_libraries(iemir_geometry_test PRIVATE iemir_core)
add_test(NAME iemir_geometry_test COMMAND iemir_geometry_test)

add_executable(iemir_idb_adapter_specialnets_test ${IEMIR_TEST}/idb_adapter_specialnets_test.cpp)
target_link_libraries(iemir_idb_adapter_specialnets_test PRIVATE iemir_core iemir_interface idm)
target_include_directories(iemir_idb_adapter_specialnets_test PRIVATE ${IEMIR_SOURCE}/integration)
add_test(NAME iemir_idb_adapter_specialnets_test COMMAND iemir_idb_adapter_specialnets_test)

add_executable(iemir_io_ring_builder_test ${IEMIR_TEST}/io_ring_builder_test.cpp)
target_link_libraries(iemir_io_ring_builder_test PRIVATE iemir_core)
add_test(NAME iemir_io_ring_builder_test COMMAND iemir_io_ring_builder_test)

add_executable(iemir_power_source_test ${IEMIR_TEST}/power_source_test.cpp)
target_link_libraries(iemir_power_source_test PRIVATE iemir_core iemir_interface)
target_include_directories(iemir_power_source_test PRIVATE ${IEMIR_SOURCE}/report)
add_test(NAME iemir_power_source_test COMMAND iemir_power_source_test)

add_executable(iemir_ir_solver_test ${IEMIR_TEST}/ir_linear_solver_test.cpp)
target_link_libraries(iemir_ir_solver_test PRIVATE iemir_core)
add_test(NAME iemir_ir_solver_test COMMAND iemir_ir_solver_test)

add_executable(iemir_ir_analytic_golden_test ${IEMIR_TEST}/ir_analytic_golden_test.cpp)
target_link_libraries(iemir_ir_analytic_golden_test PRIVATE iemir_core)
add_test(NAME iemir_ir_analytic_golden_test COMMAND iemir_ir_analytic_golden_test)

add_executable(iemir_ir_solver_benchmark ${IEMIR_TEST}/ir_solver_benchmark.cpp)
target_link_libraries(iemir_ir_solver_benchmark PRIVATE iemir_core)

add_executable(iemir_supply_current_test ${IEMIR_TEST}/supply_current_test.cpp)
target_link_libraries(iemir_supply_current_test PRIVATE iemir_core iemir_interface gtest)
target_include_directories(iemir_supply_current_test PRIVATE ${IEMIR_SOURCE}/report)
add_test(NAME iemir_supply_current_test COMMAND iemir_supply_current_test)

add_executable(iemir_instance_power_test ${IEMIR_TEST}/instance_power_test.cpp)
target_link_libraries(iemir_instance_power_test PRIVATE iemir_data_manager ecc_gzip)
add_test(NAME iemir_instance_power_test COMMAND iemir_instance_power_test)

find_program(IEMIR_TEST_PYTHON NAMES python3)
if(IEMIR_TEST_PYTHON)
    add_test(NAME iemir_window_power_tcl_test
        COMMAND ${IEMIR_TEST_PYTHON} ${IEMIR_TEST}/window_power_flow_test.py --tcl $<TARGET_FILE:ecc_bin>)
    add_test(NAME iemir_window_ir_command_test
        COMMAND ${IEMIR_TEST_PYTHON} ${IEMIR_TEST}/window_ir_command_test.py $<TARGET_FILE:ecc_bin>)
    add_test(NAME iemir_ploc_command_test
        COMMAND ${IEMIR_TEST_PYTHON} ${IEMIR_TEST}/ploc_command_test.py $<TARGET_FILE:ecc_bin>)
    add_test(NAME iemir_def_source_command_test
        COMMAND ${IEMIR_TEST_PYTHON} ${IEMIR_TEST}/def_source_command_test.py $<TARGET_FILE:ecc_bin>)
    add_test(NAME iemir_em_evaluation_command_test
        COMMAND ${IEMIR_TEST_PYTHON} ${IEMIR_TEST}/em_evaluation_command_test.py $<TARGET_FILE:ecc_bin>)
    if(BUILD_PYTHON)
        add_test(NAME iemir_window_power_flow_test
            COMMAND ${IEMIR_TEST_PYTHON} ${IEMIR_TEST}/window_power_flow_test.py $<TARGET_FILE_DIR:ecc_py>)
        add_test(NAME iemir_ploc_python_test
            COMMAND ${IEMIR_TEST_PYTHON} ${IEMIR_TEST}/ploc_command_test.py
                    $<TARGET_FILE:ecc_bin> $<TARGET_FILE_DIR:ecc_py>)
        add_test(NAME iemir_def_source_python_test
            COMMAND ${IEMIR_TEST_PYTHON} ${IEMIR_TEST}/def_source_command_test.py
                    $<TARGET_FILE:ecc_bin> $<TARGET_FILE_DIR:ecc_py>)
    endif()
endif()
