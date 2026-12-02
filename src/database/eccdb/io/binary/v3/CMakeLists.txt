# SPDX-License-Identifier: MulanPSL-2.0

find_package(Threads REQUIRED)
find_library(ECCDB_XXHASH_LIBRARY NAMES xxhash libxxhash.so.0 REQUIRED)
add_library(EccDBV3::xxhash UNKNOWN IMPORTED GLOBAL)
set_target_properties(EccDBV3::xxhash PROPERTIES IMPORTED_LOCATION "${ECCDB_XXHASH_LIBRARY}")
find_path(ECCDB_ZSTD_INCLUDE_DIR zstd.h)
find_library(ECCDB_ZSTD_LIBRARY NAMES zstd)
if(ECCDB_ZSTD_LIBRARY AND NOT ECCDB_ZSTD_INCLUDE_DIR)
  # Use the compiler's implicit include paths as well, including when CMake
  # comes from Nix and the compiler is the host GCC.
  include(CheckIncludeFileCXX)
  check_include_file_cxx(zstd.h ECCDB_ZSTD_SYSTEM_HEADER)
endif()

eccdb_core_module(eccdb_binary_v3
  BinaryV3Archive.cpp
  BinaryV3Reader.cpp
  BinaryV3Writer.cpp
  ChunkData.cpp
  ContainerDetail.cpp
  DesignChunks.cpp
  FloorplanChunk.cpp
  PackChunks.cpp
  RenderChunks.cpp
  RoutingChunk.cpp
  TechLibraryChunks.cpp
)
add_library(EccDB::binary_v3 ALIAS eccdb_binary_v3)
eccdb_storage_target(eccdb_binary_v3_objects)
set_target_properties(eccdb_binary_v3_objects PROPERTIES EXPORT_NAME binary_v3)
target_link_libraries(eccdb_binary_v3_objects PUBLIC eccdb_session_objects PRIVATE
  eccdb_binary_persistence_objects ZLIB::ZLIB EccDBV3::xxhash Threads::Threads)
target_link_libraries(eccdb_core_shared PRIVATE Threads::Threads)
if(ECCDB_ZSTD_LIBRARY AND (ECCDB_ZSTD_INCLUDE_DIR OR ECCDB_ZSTD_SYSTEM_HEADER))
  if(ECCDB_ZSTD_INCLUDE_DIR)
    target_include_directories(eccdb_binary_v3_objects PRIVATE "${ECCDB_ZSTD_INCLUDE_DIR}")
  endif()
  add_library(EccDBV3::zstd UNKNOWN IMPORTED GLOBAL)
  set_target_properties(EccDBV3::zstd PROPERTIES IMPORTED_LOCATION "${ECCDB_ZSTD_LIBRARY}")
  target_link_libraries(eccdb_binary_v3_objects PRIVATE EccDBV3::zstd)
  target_compile_definitions(eccdb_binary_v3_objects PRIVATE ECCDB_V3_HAVE_ZSTD)
endif()
