add_library(ista_logger
    ${ISTA_TOOLKIT}/logger/Logger.cpp
)

target_link_libraries(ista_logger
    PRIVATE ecos_diag
    PUBLIC
    ista_common
)

target_include_directories(ista_logger
    PUBLIC
    ${ISTA_TOOLKIT}/logger
)
