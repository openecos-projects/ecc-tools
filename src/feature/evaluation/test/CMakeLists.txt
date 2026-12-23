add_executable(eval_map_layout_writer_test
    map_layout_writer_test.cpp
)

target_link_libraries(eval_map_layout_writer_test
    PRIVATE
        eval_util_map_layout_writer
        ecc_logger
)

add_test(NAME eval_map_layout_writer_test COMMAND eval_map_layout_writer_test)

add_executable(eval_map_layout_reference_replay
    map_layout_reference_replay.cpp
)

target_link_libraries(eval_map_layout_reference_replay
    PRIVATE
        ecc_feature
        idm
        ecc_logger
)

set(EVAL_MAP_LAYOUT_REFERENCE_WORKSPACE "" CACHE PATH "ICS55 v2 GCD placement step directory")
if(EVAL_MAP_LAYOUT_REFERENCE_WORKSPACE)
    add_test(NAME eval_map_layout_reference_replay COMMAND eval_map_layout_reference_replay "${EVAL_MAP_LAYOUT_REFERENCE_WORKSPACE}")
endif()
