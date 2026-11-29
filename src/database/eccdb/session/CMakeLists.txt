add_library(eccdb_session ChipSession.cpp)
eccdb_storage_target(eccdb_session)
set_target_properties(eccdb_session PROPERTIES EXPORT_NAME session)
target_include_directories(eccdb_session PUBLIC
  $<BUILD_INTERFACE:${ECCDB_ECC_TOOLS_ROOT}/src/database/data/geometry>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/eccdb/session>
)
target_link_libraries(eccdb_session PUBLIC eccdb_core)
