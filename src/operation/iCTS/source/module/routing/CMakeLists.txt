add_subdirectory(flute)
add_subdirectory(legalization)
add_subdirectory(route_geometry)

add_library(icts_source_module_routing STATIC Router.cc)

target_link_libraries(
  icts_source_module_routing
  PUBLIC
  icts_source_data_manager_wire
  icts_source_module_routing_legalization
  icts_source_toolkit_geometry
  PRIVATE
  icts_source_module_routing_flute
  icts_source_module_routing_route_geometry
  icts_source_toolkit_logger
)

target_include_directories(icts_source_module_routing PUBLIC ${ICTS_MODULE})

if(DEBUG_ICTS_SOURCE_MODULE_ROUTING)
  if(MSVC)
    target_compile_options(icts_source_module_routing PRIVATE /Zi /Od /Ob0)
    target_link_options(icts_source_module_routing PRIVATE /DEBUG)
  else()
    target_compile_options(icts_source_module_routing PRIVATE -g3 -O0 -fno-inline -fno-omit-frame-pointer)
  endif()
endif()
