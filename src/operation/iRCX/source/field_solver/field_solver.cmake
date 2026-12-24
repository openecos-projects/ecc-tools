# Build the 3D FDM and FRW solvers directly into iRCX (2D FDM and FieldStackAdapter
# are provided by ircx_sfs_fdm2d and ircx_field_stack to avoid duplicate symbols).
set(IRCX_FIELD_SOLVER_DIR "${CMAKE_CURRENT_LIST_DIR}")

set(IRCX_FIELD_SOLVER_SOURCES
    ${IRCX_FIELD_SOLVER_DIR}/sfs/src/sfs/internal/FlatBvh3D.cpp
    ${IRCX_FIELD_SOLVER_DIR}/sfs/src/sfs/internal/OctreeCand3D.cpp
    ${IRCX_FIELD_SOLVER_DIR}/sfs/src/sfs/fdm/FDM3DSolver.cpp
    ${IRCX_FIELD_SOLVER_DIR}/sfs/src/sfs/fdm/LinearSolver3D.cpp
    ${IRCX_FIELD_SOLVER_DIR}/sfs/src/sfs/frw/SpatialIndex.cpp
    ${IRCX_FIELD_SOLVER_DIR}/sfs/src/sfs/frw/GreenTable.cpp
    ${IRCX_FIELD_SOLVER_DIR}/sfs/src/sfs/frw/LayeredGreenTable.cpp
    ${IRCX_FIELD_SOLVER_DIR}/sfs/src/sfs/frw/GaussianSurface.cpp
    ${IRCX_FIELD_SOLVER_DIR}/sfs/src/sfs/frw/CompiledScene3D.cpp
    ${IRCX_FIELD_SOLVER_DIR}/sfs/src/sfs/frw/FRW2DSolver.cpp
    ${IRCX_FIELD_SOLVER_DIR}/sfs/src/sfs/frw/FRW3DSolver.cpp
    ${IRCX_FIELD_SOLVER_DIR}/captab/CaptabCommon.cpp
    ${IRCX_FIELD_SOLVER_DIR}/captab/CaptabSceneFactory.cpp
    ${IRCX_FIELD_SOLVER_DIR}/captab/CaptabGenerator.cpp
    ${IRCX_FIELD_SOLVER_DIR}/captab/PreRouteCaptabGenerator.cpp
    ${IRCX_FIELD_SOLVER_DIR}/captab/v2/CharacterizationScene.cpp
    ${IRCX_FIELD_SOLVER_DIR}/captab/v2/SamplingPlan.cpp
    ${IRCX_FIELD_SOLVER_DIR}/captab/v2/CapLibraryBuilder.cpp
    ${IRCX_FIELD_SOLVER_DIR}/frw/LayoutSceneBuilder.cpp
    ${IRCX_FIELD_SOLVER_DIR}/frw/FRWCapExtractor.cpp
)

set(IRCX_FIELD_SOLVER_PUBLIC_INCLUDES
    ${IRCX_FIELD_SOLVER_DIR}/sfs/include
    ${IRCX_FIELD_SOLVER_DIR}/model
    ${IRCX_FIELD_SOLVER_DIR}/process
    ${IRCX_FIELD_SOLVER_DIR}/captab
    ${IRCX_FIELD_SOLVER_DIR}/frw
)

set(IRCX_FIELD_SOLVER_PRIVATE_INCLUDES
    ${IRCX_FIELD_SOLVER_DIR}/sfs/src/sfs
    ${IRCX_FIELD_SOLVER_DIR}/sfs/src/sfs/frw
)
