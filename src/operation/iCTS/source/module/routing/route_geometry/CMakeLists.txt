add_library(
  icts_source_module_routing_route_geometry
  STATIC
  ClockRouteObstacles.cc
  PinLocation.cc
)

target_link_libraries(
  icts_source_module_routing_route_geometry
  PUBLIC
  icts_source_data_manager_wire
  icts_source_toolkit_geometry
  PRIVATE
  icts_source_data_manager_design
)

target_include_directories(icts_source_module_routing_route_geometry PUBLIC ${ICTS_MODULE})

if(DEBUG_ICTS_SOURCE_MODULE_ROUTING_ROUTE_GEOMETRY)
  if(MSVC)
    target_compile_options(icts_source_module_routing_route_geometry PRIVATE /Zi /Od /Ob0)
    target_link_options(icts_source_module_routing_route_geometry PRIVATE /DEBUG)
  else()
    target_compile_options(icts_source_module_routing_route_geometry PRIVATE -g3 -O0 -fno-inline -fno-omit-frame-pointer)
  endif()
endif()
