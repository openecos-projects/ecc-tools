if(NOT TARGET preroute_rc_types)
    add_library(preroute_rc_types INTERFACE)
    target_include_directories(preroute_rc_types INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/types)
endif()

add_library(ircx_preroute_rc
    ${IRCX_MODULE}/preroute_rc/PreRouteRCEstimator.cpp
)

target_include_directories(ircx_preroute_rc
    PUBLIC
    ${IRCX_MODULE}/preroute_rc
    PRIVATE
    ${IRCX_SOURCE}/cap_table
)

target_link_libraries(ircx_preroute_rc PUBLIC preroute_rc_types)
target_compile_features(ircx_preroute_rc PUBLIC cxx_std_20)

if(MSVC)
    target_compile_options(ircx_preroute_rc PRIVATE /W4)
else()
    target_compile_options(ircx_preroute_rc PRIVATE -Wall -Wextra -Wpedantic)
endif()

# The root build defines idb before iRCX and idm afterwards. Only idb is needed here.
if(TARGET idb)
    add_library(ircx_preroute_rc_context PreRouteRCContext.cpp)
    target_link_libraries(ircx_preroute_rc_context PUBLIC ircx_preroute_rc PRIVATE idb)
    target_include_directories(ircx_preroute_rc_context SYSTEM PRIVATE $<TARGET_PROPERTY:idb,INTERFACE_INCLUDE_DIRECTORIES>)
    if(MSVC)
        target_compile_options(ircx_preroute_rc_context PRIVATE /W4)
    else()
        target_compile_options(ircx_preroute_rc_context PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()
