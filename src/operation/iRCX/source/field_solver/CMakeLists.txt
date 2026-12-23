find_package(Eigen3 REQUIRED NO_MODULE)

set(IRCX_FIELD_SOLVER_DIR "${CMAKE_CURRENT_SOURCE_DIR}")

# Lightweight process-to-field-stack adapter (no idm dependency), shared by
# cap_extractor, interface, and pattern_lib_builder.
add_library(ircx_field_stack
    ${IRCX_FIELD_SOLVER_DIR}/process/FieldStackAdapter.cpp
)

target_link_libraries(ircx_field_stack
    PUBLIC
    ircx_data_manager
    ircx_process_model
)

target_include_directories(ircx_field_stack
    PUBLIC
    ${IRCX_FIELD_SOLVER_DIR}/sfs/include
    ${IRCX_FIELD_SOLVER_DIR}/model
    ${IRCX_FIELD_SOLVER_DIR}/process
)

# Standalone 2D FDM core library (shared by interface and pattern_lib_builder).
add_library(ircx_sfs_fdm2d
    ${IRCX_FIELD_SOLVER_DIR}/sfs/src/sfs/core/Status.cpp
    ${IRCX_FIELD_SOLVER_DIR}/sfs/src/sfs/core/Config.cpp
    ${IRCX_FIELD_SOLVER_DIR}/sfs/src/sfs/core/Scene.cpp
    ${IRCX_FIELD_SOLVER_DIR}/sfs/src/sfs/core/SceneBuilder.cpp
    ${IRCX_FIELD_SOLVER_DIR}/sfs/src/sfs/fdm/TensorGrid.cpp
    ${IRCX_FIELD_SOLVER_DIR}/sfs/src/sfs/fdm/FDM2DSolver.cpp
)

target_link_libraries(ircx_sfs_fdm2d
    PUBLIC
    Eigen3::Eigen
)

target_include_directories(ircx_sfs_fdm2d
    PUBLIC
    ${IRCX_FIELD_SOLVER_DIR}/sfs/include
    PRIVATE
    ${IRCX_FIELD_SOLVER_DIR}/sfs/src/sfs
)
