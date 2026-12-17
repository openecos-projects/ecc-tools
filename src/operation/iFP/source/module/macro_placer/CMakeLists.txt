if(DEBUG_IFP_MACRO_PLACER)
    message(STATUS "iFP: DEBUG_IFP_MACRO_PLACER")
    set(CMAKE_BUILD_TYPE "Debug")
else()
    message(STATUS "iFP: RELEASE_IFP_MACRO_PLACER")
    set(CMAKE_BUILD_TYPE "Release")
endif()

find_package(Eigen3 REQUIRED NO_MODULE)

add_library(ifp_macro_placer
    ${IFP_MODULE}/macro_placer/MacroPlacer.cpp
    ${IFP_MODULE}/macro_placer/AdaptiveHalo.cpp
    ${IFP_MODULE}/macro_placer/AnalyticalPrior.cpp
    ${IFP_MODULE}/macro_placer/CornerGroups.cpp
    ${IFP_MODULE}/macro_placer/SlotOptimization.cpp
    ${IFP_MODULE}/macro_placer/ArrayPerimeter.cpp
    ${IFP_MODULE}/macro_placer/ArrayWalls.cpp
)

target_link_libraries(ifp_macro_placer
    PUBLIC
    ifp_data_manager
    ifp_module
    ifp_toolkit
    PRIVATE Eigen3::Eigen
)

target_include_directories(ifp_macro_placer
    PRIVATE
    ${IFP_MODULE}
    PUBLIC
    ${IFP_MODULE}/macro_placer/mp_data_manager
    ${IFP_MODULE}/macro_placer
)
