find_package(OpenMP REQUIRED)

function(ircx_pattern_lib_tool target source)
  add_executable(${target} ${source})
  target_link_libraries(${target}
    PRIVATE
    ircx_process_parser
    ircx_field_stack
    ircx_sfs_fdm2d
    OpenMP::OpenMP_CXX
  )
  target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
  target_compile_features(${target} PRIVATE cxx_std_20)
  target_compile_options(${target} PRIVATE -Wall -Wextra)
endfunction()

ircx_pattern_lib_tool(ircx_process_dump process_dump.cpp)
ircx_pattern_lib_tool(ircx_pattern_base_solver base_solver.cpp)
ircx_pattern_lib_tool(ircx_pattern_finite_solver finite_solver.cpp)
ircx_pattern_lib_tool(ircx_pattern_grid_solver grid_solver.cpp)
ircx_pattern_lib_tool(ircx_xlayer_retention_solver xlayer_and_retention.cpp)
add_executable(ircx_pack_captab pack_captab.cpp)
target_compile_features(ircx_pack_captab PRIVATE cxx_std_20)
target_compile_options(ircx_pack_captab PRIVATE -Wall -Wextra)

add_custom_target(ircx_pattern_lib_tools
  DEPENDS
    ircx_process_dump
    ircx_pattern_base_solver
    ircx_pattern_finite_solver
    ircx_pattern_grid_solver
    ircx_xlayer_retention_solver
    ircx_pack_captab
)
