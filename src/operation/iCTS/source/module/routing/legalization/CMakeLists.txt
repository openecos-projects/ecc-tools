add_library(
    icts_source_module_routing_legalization STATIC CellLegalization.cc ClockCellPlacement.cc ClockPlacementOccupancy.cc ClockPlacementGeometry.hh LocalLegalization.cc RowReflow.cc)

target_link_libraries(icts_source_module_routing_legalization PUBLIC icts_source_data_manager_design icts_source_toolkit_geometry PRIVATE
                          icts_source_data_manager_io icts_source_toolkit_logger)

target_include_directories(icts_source_module_routing_legalization PUBLIC ${ICTS_MODULE})

if (DEBUG_ICTS_SOURCE_MODULE_ROUTING_LEGALIZATION)
    if (MSVC)
        target_compile_options(icts_source_module_routing_legalization PRIVATE /Zi /Od /Ob0)
        target_link_options(icts_source_module_routing_legalization PRIVATE /DEBUG)
    else()
        target_compile_options(icts_source_module_routing_legalization PRIVATE -g3 -O0 -fno-inline -fno-omit-frame-pointer)
    endif()
endif()
