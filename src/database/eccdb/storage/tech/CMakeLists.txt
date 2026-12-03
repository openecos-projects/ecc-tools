# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

eccdb_core_module(eccdb_tech_layers
  cut_layer/storage/CutLayerLef58AndDensityRules.cpp
  cut_layer/storage/CutLayerStorage.cpp
  implant_layer/storage/ImplantLayerStorage.cpp
  masterslice_layer/storage/MastersliceLayerStorage.cpp
  overlap_layer/storage/OverlapLayerStorage.cpp
  routing_layer/storage/RoutingLayerStorage.cpp
)
eccdb_storage_target(eccdb_tech_layers_objects)
set_target_properties(eccdb_tech_layers_objects PROPERTIES EXPORT_NAME tech_layers)
target_link_libraries(eccdb_tech_layers_objects PUBLIC eccdb_entt)

eccdb_core_module(eccdb_tech_global
  global/storage/TechGlobalStorage.cpp
)
eccdb_storage_target(eccdb_tech_global_objects)
set_target_properties(eccdb_tech_global_objects PROPERTIES EXPORT_NAME tech_global)
target_link_libraries(eccdb_tech_global_objects PUBLIC eccdb_entt)

eccdb_core_module(eccdb_tech_via_master
  via_master/storage/ViaMasterStorage.cpp
)
eccdb_storage_target(eccdb_tech_via_master_objects)
set_target_properties(eccdb_tech_via_master_objects PROPERTIES EXPORT_NAME tech_via_master)
target_link_libraries(eccdb_tech_via_master_objects
  PUBLIC
    eccdb_tech_layers_objects
    eccdb_geometry_objects
)

eccdb_core_module(eccdb_tech_via_rule
  via_rule/storage/ViaRuleStorage.cpp
)
eccdb_storage_target(eccdb_tech_via_rule_objects)
set_target_properties(eccdb_tech_via_rule_objects PROPERTIES EXPORT_NAME tech_via_rule)
target_link_libraries(eccdb_tech_via_rule_objects
  PUBLIC
    eccdb_entt
    eccdb_tech_layers_objects
    eccdb_tech_via_master_objects
)

eccdb_core_module(eccdb_tech_via_rule_generate
  via_rule_generate/storage/ViaRuleGenerateStorage.cpp
)
eccdb_storage_target(eccdb_tech_via_rule_generate_objects)
set_target_properties(eccdb_tech_via_rule_generate_objects PROPERTIES EXPORT_NAME tech_via_rule_generate)
target_link_libraries(eccdb_tech_via_rule_generate_objects PUBLIC eccdb_tech_layers_objects)

eccdb_core_module(eccdb_tech_non_default_rule
  non_default_rule/storage/NonDefaultRuleStorage.cpp
)
eccdb_storage_target(eccdb_tech_non_default_rule_objects)
set_target_properties(eccdb_tech_non_default_rule_objects PROPERTIES EXPORT_NAME tech_non_default_rule)
target_link_libraries(eccdb_tech_non_default_rule_objects
  PUBLIC
    eccdb_entt
    eccdb_geometry_objects
    eccdb_tech_layers_objects
    eccdb_tech_via_master_objects
    eccdb_tech_via_rule_generate_objects
)

eccdb_core_module(eccdb_tech_database
  TechStore.cpp
)
eccdb_storage_target(eccdb_tech_database_objects)
set_target_properties(eccdb_tech_database_objects PROPERTIES EXPORT_NAME tech_database)
target_link_libraries(eccdb_tech_database_objects
  PUBLIC
    eccdb_geometry_objects
    eccdb_tech_global_objects
    eccdb_tech_layers_objects
    eccdb_tech_via_rule_objects
    eccdb_tech_via_rule_generate_objects
    eccdb_tech_via_master_objects
    eccdb_tech_non_default_rule_objects
)
