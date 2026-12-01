add_library(icts_source_data_manager_constraints INTERFACE)

target_link_libraries(icts_source_data_manager_constraints INTERFACE icts_source_data_manager_spatial)

target_include_directories(icts_source_data_manager_constraints INTERFACE ${ICTS_DATA_MANAGER_CONSTRAINTS} ${ICTS_DATA_MANAGER})

if(DEBUG_ICTS_SOURCE_DATA_MANAGER_CONSTRAINTS)
  if(MSVC)
    target_compile_options(icts_source_data_manager_constraints INTERFACE /Zi /Od /Ob0)
  else()
    target_compile_options(icts_source_data_manager_constraints INTERFACE -g3 -O0 -fno-inline -fno-omit-frame-pointer)
  endif()
endif()
