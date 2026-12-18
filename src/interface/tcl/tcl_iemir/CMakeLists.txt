add_library(tcl_iemir
    tcl_iemir.cpp
)

target_link_libraries(tcl_iemir
    PUBLIC
        tcl
    PRIVATE
        iemir_interface
)

target_include_directories(tcl_iemir
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
)
