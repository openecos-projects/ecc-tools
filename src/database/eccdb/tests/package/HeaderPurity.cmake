# SPDX-License-Identifier: MulanPSL-2.0

file(GLOB_RECURSE _headers "${SDK_DIR}/*.hpp")
if(NOT _headers)
  message(FATAL_ERROR "No SDK headers found in ${SDK_DIR}")
endif()
foreach(_header IN LISTS _headers)
  file(STRINGS "${_header}" _includes REGEX "^[ \t]*#[ \t]*include")
  foreach(_include IN LISTS _includes)
    if(NOT _include MATCHES "^#[ \t]*include[ \t]+(<(atomic|compare|cstdint|filesystem|memory|optional|span|stdexcept|string|string_view|vector|eccdb_c/[a-z_]+[.]h)>|\"(Database|Editors|Error|Ids|Views)[.]hpp\")$")
      message(FATAL_ERROR "Unexpected include in ${_header}: ${_include}")
    endif()
  endforeach()
endforeach()
