# Isolate iRT header include paths from iSTA's identically named headers (DataManager.hpp / Logger.hpp / Utility.hpp).
add_library(ieco_irt_native
    source/irt_inc/IrtIncNativeAdapter.cpp
    source/irt_inc/ExactEgrAdapter.cpp
)

target_include_directories(ieco_irt_native
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/source
)

target_link_libraries(ieco_irt_native
    PRIVATE
        idb
        idm
        irt_interface
        irt_global_router
        irt_early_router
)

if(IECO_HAS_OPENSTA)
    # Isolate OpenSTA/Tcl header include paths from iSTA's identically named headers (Liberty/Sdc/Graph).
    add_library(ieco_opensta_backend
        source/opensta_inc/OpenStaIncBackend.cpp
        source/opensta_inc/OpenStaNetworkBridge.cpp
        source/opensta_inc/OpenStaCellModels.cpp
    )

    target_include_directories(ieco_opensta_backend
        PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/include
            ${CMAKE_CURRENT_SOURCE_DIR}/source
            ${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/OpenSTA
    )

    target_link_libraries(ieco_opensta_backend
        PRIVATE
            OpenSTA
            sta_swig
    )
endif()

add_library(ieco
    source/EcoSession.cpp
    source/TimingView.cpp
    source/event_bus/EventBus.cpp
    source/idb_eco/EcoDesignStore.cpp
    source/idb_eco/EcoTransaction.cpp
    source/idb_eco/EcoNetlistOps.cpp
    source/idb_eco/IdbSyncBridge.cpp
    source/ista_inc/IstaIncEngine.cpp
    source/ista_inc/IstaIncModelLoader.cpp
    source/ista_inc/IstaIncDelayKernel.cpp
    source/ista_inc/IstaIncPropagator.cpp
    source/ista_inc/NetRcExtractor.cpp
    source/irt_inc/IrtIncEngine.cpp
)

target_include_directories(ieco
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/source
)

target_link_libraries(ieco
    PUBLIC
        idb
    PRIVATE
        idm
        ieco_irt_native
        ista_interface
        ista_data_manager
        ista_delay_calculator
        ista_dmp_ceff_calculator
        ista_dmp_delay_calculator
        ista_reader
        liberty
        ecc_logger
)

if(IECO_HAS_OPENSTA)
    target_compile_definitions(ieco PRIVATE IECO_HAS_OPENSTA=1)
    target_link_libraries(ieco PRIVATE ieco_opensta_backend)
endif()

add_library(EccTools::ieco ALIAS ieco)

if(BUILD_TESTING)
    add_executable(ieco_smoke_test test/ieco_smoke_test.cpp)
    target_link_libraries(ieco_smoke_test PRIVATE ieco)
    add_test(NAME ieco_smoke_test COMMAND ieco_smoke_test)

    add_executable(ieco_idb_eco_test test/ieco_idb_eco_test.cpp)
    target_link_libraries(ieco_idb_eco_test PRIVATE ieco)
    add_test(NAME ieco_idb_eco_test COMMAND ieco_idb_eco_test)

    add_executable(ieco_ista_inc_test test/ieco_ista_inc_test.cpp)
    target_link_libraries(ieco_ista_inc_test PRIVATE ieco idm ista_interface ista_data_manager)
    add_test(NAME ieco_ista_inc_test COMMAND ieco_ista_inc_test)

    add_executable(ieco_irt_inc_test test/ieco_irt_inc_test.cpp)
    target_link_libraries(ieco_irt_inc_test PRIVATE ieco idm ista_interface ista_data_manager)
    add_test(NAME ieco_irt_inc_test COMMAND ieco_irt_inc_test)

    if(IECO_HAS_OPENSTA)
        add_executable(ieco_opensta_inc_test test/ieco_opensta_inc_test.cpp)
        target_link_libraries(ieco_opensta_inc_test PRIVATE ieco idm ista_interface ista_data_manager)
        add_test(NAME ieco_opensta_inc_test COMMAND ieco_opensta_inc_test)
    endif()
endif()
