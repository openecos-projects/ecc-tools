add_executable(test_ifp_pdn_generator
    pdn/Mesh.cpp
    pdn/Repair.cpp
    pdn/Vias.cpp
    pdn/IOCore.cpp
)

target_link_libraries(test_ifp_pdn_generator
    PRIVATE
    ifp_interface
    ifp_pdn_generator
    ifp_toolkit
    idm
)

file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/test_pdn_generator)
add_test(NAME test_ifp_pdn_generator
    COMMAND test_ifp_pdn_generator ${CMAKE_CURRENT_BINARY_DIR}/test_pdn_generator/pdn_generator
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/test_pdn_generator
)

add_executable(test_ifp_macro_placer macro_placer.cpp)
target_link_libraries(test_ifp_macro_placer PRIVATE ifp_interface ifp_macro_placer ifp_toolkit)
add_test(NAME test_ifp_macro_placer COMMAND test_ifp_macro_placer)

add_executable(test_ifp_phy_placer phy_placer.cpp)

target_link_libraries(test_ifp_phy_placer
    PRIVATE
    ifp_interface
    ifp_macro_placer
    ifp_phy_placer
    ifp_toolkit
)

file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/test_phy_placer)
add_test(NAME test_ifp_phy_placer
    COMMAND test_ifp_phy_placer
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/test_phy_placer
)

add_executable(test_ifp_config config.cpp)

target_link_libraries(test_ifp_config
    PRIVATE
    ifp_interface
    ifp_toolkit
    idm
)

file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/test_config)
add_test(NAME test_ifp_config
    COMMAND test_ifp_config ${CMAKE_CURRENT_BINARY_DIR}/test_config/config
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/test_config
)

add_executable(test_ifp_io_placer io_placer.cpp)

target_link_libraries(test_ifp_io_placer
    PRIVATE
    ifp_interface
    ifp_io_placer
    ifp_die_builder
    ifp_toolkit
    idm
)

file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/test_io_placer)
add_test(NAME test_ifp_io_placer
    COMMAND test_ifp_io_placer ${CMAKE_CURRENT_BINARY_DIR}/test_io_placer/io_placer
    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/test_io_placer
)
