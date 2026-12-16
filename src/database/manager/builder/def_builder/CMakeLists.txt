add_library(def_builder
    def_read.cpp
    def_write.cpp
)

target_include_directories(def_builder
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${HOME_DATABASE}/data/design
        ${HOME_DATABASE}/data/design/db_design
        ${HOME_DATABASE}/data/design/db_layout
        ${HOME_DATABASE}/manager/service/def_service
        ${HOME_DATABASE}/manager/service/lef_service
        ${HOME_DATABASE}/basic/geometry
)

target_include_directories(def_builder
    SYSTEM PUBLIC
        ${HOME_THIRDPARTY}/lefdef/def
        ${HOME_THIRDPARTY}/lefdef/def/def
        ${HOME_THIRDPARTY}/lefdef/def/defzlib
)

target_link_libraries(def_builder PRIVATE def defzlib geometry_db ecc_logger)

if(BUILD_TESTING)
  find_package(ZLIB REQUIRED)

  add_executable(def_writer_escaped_name_test
      validation/def_writer_escaped_name_test.cpp
  )
  target_link_libraries(def_writer_escaped_name_test PRIVATE def_builder def_service idb ecc_logger)
  add_test(NAME def_writer_escaped_name_test COMMAND def_writer_escaped_name_test)

  add_executable(def_reader_error_test
      validation/def_reader_error_test.cpp
  )
  target_link_libraries(def_reader_error_test PRIVATE def_builder def_service data_process idb ecc_logger ZLIB::ZLIB)
  add_test(NAME def_reader_error_test COMMAND def_reader_error_test)
  add_executable(idb_ndr_test validation/idb_ndr_test.cpp)
  target_link_libraries(idb_ndr_test PRIVATE def_builder lef_builder def_service lef_service data_process idb ecc_logger ZLIB::ZLIB)
  add_test(NAME idb_ndr_test COMMAND idb_ndr_test)
  add_executable(idb_special_routing_test validation/idb_special_routing_test.cpp)
  target_include_directories(idb_special_routing_test SYSTEM PRIVATE ${HOME_THIRDPARTY}/json)
  target_link_libraries(idb_special_routing_test PRIVATE gds_builder json_builder gdstk::gdstk def_builder lef_builder def_service lef_service data_process idb ecc_logger ZLIB::ZLIB)
  add_test(NAME idb_special_routing_test COMMAND idb_special_routing_test)

  add_executable(def_flush_point_test
      validation/def_flush_point_test.cpp
  )
  target_link_libraries(def_flush_point_test PRIVATE def_builder def_service idb ecc_logger)
  add_test(NAME def_flush_point_test COMMAND def_flush_point_test)
endif()
