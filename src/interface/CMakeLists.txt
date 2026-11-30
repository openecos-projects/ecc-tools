if(TARGET eccdb_database_owner)
    add_subdirectory(eccdb)
endif()

if(BUILD_PYTHON)
    add_subdirectory(python)
endif()
