add_subdirectory(data_builder)
add_subdirectory(def_builder)
add_subdirectory(lef_builder)
add_subdirectory(verilog_builder)
add_subdirectory(gds_builder)
add_subdirectory(json_builder)
add_subdirectory(geometry_builder)

if(BUILD_STATIC_LIB)
    add_library(IdbBuilder
        builder.cpp
        buildNet.cpp
        buildBus.cpp
        buildLefData.cpp
    )
else()
    add_library(IdbBuilder SHARED
        builder.cpp
        buildNet.cpp
        buildBus.cpp
        buildLefData.cpp
    )

endif()

target_link_libraries(IdbBuilder def_service def_builder lef_service lef_builder verilog_builder gds_builder json_builder geometry_builder data_process geometry_db ecc_logger)

target_include_directories(IdbBuilder
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/def_builder
        ${CMAKE_CURRENT_SOURCE_DIR}/lef_builder
        ${CMAKE_CURRENT_SOURCE_DIR}/verilog_builder
        ${CMAKE_CURRENT_SOURCE_DIR}/json_builder
        ${CMAKE_CURRENT_SOURCE_DIR}/gds_builder
        ${CMAKE_CURRENT_SOURCE_DIR}/data_builder
        ${HOME_DATABASE}/data/design
        ${HOME_DATABASE}/data/design/db_design
        ${HOME_DATABASE}/data/design/db_layout
        ${HOME_DATABASE}/manager/service/def_service
        ${HOME_DATABASE}/manager/service/lef_service
        ${HOME_UTILITY}
)

if(BUILD_TESTING)
    add_executable(idb_overhaul_test validation/idb_overhaul_test.cpp)
    target_link_libraries(idb_overhaul_test PRIVATE IdbBuilder def_builder verilog_builder data_process idb ecc_logger)
    foreach(case IN ITEMS fanout geometry_pg net_instances stream_archive_export replace_master_scale bus_lifecycle merge_wire_segments)
        add_test(NAME idb_overhaul_${case} COMMAND idb_overhaul_test ${case})
    endforeach()
endif()

install(TARGETS IdbBuilder
    LIBRARY DESTINATION ${ECC_INSTALL_LIB_DIR}
    RUNTIME DESTINATION ${ECC_INSTALL_LIB_DIR})
