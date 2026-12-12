add_executable(test_ifp_pdn_generator
    test_pdn_generator.cpp
    test_pdn_fixtures.cpp
    test_pdn_mesh.cpp
    test_pdn_repair.cpp
    test_pdn_vias.cpp
    test_pdn_via_export.cpp
    test_io_core.cpp
    test_io_core_perimeter.cpp
)

target_link_libraries(test_ifp_pdn_generator
    PRIVATE
    ifp_interface
    ifp_pdn_generator
    ifp_toolkit
    idm
)

add_test(NAME test_ifp_pdn_generator
    COMMAND test_ifp_pdn_generator ${CMAKE_CURRENT_BINARY_DIR}/pdn_generator
)
