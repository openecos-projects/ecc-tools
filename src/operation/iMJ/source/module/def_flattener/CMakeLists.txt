add_library(imj_def_flattener
    ${IMJ_MODULE}/def_flattener/FlattenDefConfig.cpp
)

target_link_libraries(imj_def_flattener
    PUBLIC
    imj_module
    imj_toolkit
)

target_include_directories(imj_def_flattener
    PUBLIC
    ${IMJ_MODULE}/def_flattener
    ${IMJ_MODULE}/def_flattener/df_data_manager
)
