# SPDX-License-Identifier: MulanPSL-2.0

# A dependency installed on the system is visible even to a clean consumer.
include(CheckIncludeFileCXX)
check_include_file_cxx("entt/entt.hpp" ECCDB_SYSTEM_ENTT)
check_include_file_cxx("boost/pfr.hpp" ECCDB_SYSTEM_PFR)
target_compile_definitions(${ECCDB_CONSUMER_TARGET} PRIVATE
  ECCDB_SYSTEM_ENTT=$<BOOL:${ECCDB_SYSTEM_ENTT}>
  ECCDB_SYSTEM_PFR=$<BOOL:${ECCDB_SYSTEM_PFR}>)
