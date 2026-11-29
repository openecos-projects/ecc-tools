# Keep the manager entry point for existing consumers. The parser targets and
# sources are owned by the database parser subsystem.
add_subdirectory(../../parsers ${PROJECT_BINARY_DIR}/src/database/parsers)
