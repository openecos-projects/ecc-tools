# SPDX-License-Identifier: MulanPSL-2.0

execute_process(COMMAND "${NM}" -D --defined-only "${LIBRARY}"
  COMMAND_ERROR_IS_FATAL ANY OUTPUT_VARIABLE symbols OUTPUT_STRIP_TRAILING_WHITESPACE)
string(REPLACE "\n" ";" symbols "${symbols}")
set(count 0)
foreach(line IN LISTS symbols)
  if(line MATCHES " [A-Za-z] eccdb_[A-Za-z0-9_]+@@ECCDB_C_1\\.0$")
    math(EXPR count "${count} + 1")
  elseif(NOT line MATCHES " [A-Za-z] (_init|_fini|__bss_start|_edata|_end|ECCDB_C_1\\.0)$")
    message(FATAL_ERROR "Unexpected dynamic symbol: ${line}")
  endif()
endforeach()
if(count EQUAL 0)
  message(FATAL_ERROR "No versioned C ABI symbols found")
endif()
message(STATUS "${count} exported eccdb_* symbols, 0 non-ABI exports")
