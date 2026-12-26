find_package(Threads REQUIRED)

add_library(geometry_builder
    ReplayCapture.cpp
    BlockageEditAdapter.cpp
    ClockTreeCollector.cpp
    layout_edit/LayoutEditGeometry.cpp
    layout_edit/LayoutEditInspect.cpp
    layout_edit/LayoutEditModel.cpp
    layout_edit/LayoutEditVias.cpp
    layout_edit/LayoutWireEditEngine.cpp
    GeometryBuilder.cpp
    GeometryEditSession.cpp
    GeometryEditApplier.cpp
    GeometryEditJson.cpp
    GeometryNameQuery.cpp
    GeometrySnapshotReader.cpp
    GeometrySnapshotExporter.cpp
    GeometrySnapshotV2.cpp
    GeometrySnapshotWorkflow.cpp
    GeometrySnapshotWriter.cpp
    IdbThumbnail.cpp
    InstanceEditAdapter.cpp
    NetWireEditAdapter.cpp
    PinPortEditAdapter.cpp
    RectOwnerEditAdapter.cpp
    StoreGeometrySink.cpp
)

target_include_directories(geometry_builder
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${HOME_DATABASE}/data/geometry
        ${HOME_DATABASE}/data/design
        ${HOME_DATABASE}/data/design/db_design
        ${HOME_DATABASE}/data/design/db_layout
)

target_link_libraries(geometry_builder
    PUBLIC
        geometry_data
        idb
        geometry_db
    PRIVATE
        Threads::Threads
)

add_executable(geometry_builder_tests
    test/GeometryBuilderSinkTest.cpp
)

target_link_libraries(geometry_builder_tests
    PRIVATE
        geometry_builder
)

target_compile_options(geometry_builder_tests PRIVATE -UNDEBUG)
add_test(NAME geometry_builder_tests COMMAND geometry_builder_tests)

if(UNIX)
    add_executable(replay_capture_gate_test test/ReplayCaptureGateTest.cpp)
    target_link_libraries(replay_capture_gate_test PRIVATE geometry_builder)
    target_compile_options(replay_capture_gate_test PRIVATE -UNDEBUG)
    add_test(NAME replay_capture_gate_test COMMAND replay_capture_gate_test)
endif()

add_executable(layout_wire_edit_test test/LayoutWireEditTest.cpp)
target_link_libraries(layout_wire_edit_test PRIVATE geometry_builder def_builder def_service idb ecc_logger)
target_compile_options(layout_wire_edit_test PRIVATE -UNDEBUG)
add_test(NAME layout_wire_edit_test COMMAND layout_wire_edit_test)

add_executable(layout_edit_inspect_test test/LayoutEditInspectTest.cpp)
target_link_libraries(layout_edit_inspect_test PRIVATE geometry_builder)
target_compile_options(layout_edit_inspect_test PRIVATE -UNDEBUG)
add_test(NAME layout_edit_inspect_test COMMAND layout_edit_inspect_test)

add_executable(layout_edit_via_tests test/LayoutEditViasTest.cpp)
target_link_libraries(layout_edit_via_tests PRIVATE geometry_builder def_builder def_service idb ecc_logger)
target_compile_options(layout_edit_via_tests PRIVATE -UNDEBUG)
add_test(NAME layout_edit_via_tests COMMAND layout_edit_via_tests)
