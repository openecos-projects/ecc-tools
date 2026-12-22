add_compile_options(-w)
include_directories(${CMAKE_CURRENT_SOURCE_DIR})

add_subdirectory(aocv)
add_subdirectory(gdsii)
add_subdirectory(verilog)
add_subdirectory(liberty)
add_subdirectory(vcd)
add_subdirectory(spef)
