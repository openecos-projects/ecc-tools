add_executable(test_ifp_config
    test_config.cpp
    test_idb_sync.cpp
    test_io_cell_export.cpp
    test_io_ring_export.cpp
)

target_link_libraries(test_ifp_config
    PRIVATE
    ifp_interface
    ifp_toolkit
    idm
)

add_test(NAME test_ifp_config COMMAND test_ifp_config ${CMAKE_CURRENT_BINARY_DIR}/config)
