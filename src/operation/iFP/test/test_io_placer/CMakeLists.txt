add_executable(test_ifp_io_placer test_io_placer.cpp)

target_link_libraries(test_ifp_io_placer
    PRIVATE
    ifp_interface
    ifp_io_placer
    ifp_die_builder
    ifp_toolkit
    idm
)

add_test(NAME test_ifp_io_placer
    COMMAND test_ifp_io_placer ${CMAKE_CURRENT_BINARY_DIR}/io_placer
)
