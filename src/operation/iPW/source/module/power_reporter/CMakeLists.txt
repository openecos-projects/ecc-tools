add_library(ipw_power_reporter
    ${IPW_MODULE}/power_reporter/PowerReporter.cpp
    ${IPW_MODULE}/power_reporter/InstancePowerReport.cpp
    ${IPW_MODULE}/power_reporter/PowerGeometry.cpp
)

target_link_libraries(ipw_power_reporter
    PUBLIC
    ecc_replay_capture
    power_dataset
    ipw_data_manager
    ipw_toolkit
)

target_include_directories(ipw_power_reporter
    PUBLIC
    ${IPW_MODULE}/power_reporter
)
