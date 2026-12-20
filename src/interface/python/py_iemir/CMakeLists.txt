add_library(py_iemir
    py_iemir.cpp
)

target_link_libraries(py_iemir
    PUBLIC
        pybind11::pybind11
    PRIVATE
        ecos_diag
        iemir_interface
)

target_include_directories(py_iemir
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
)
