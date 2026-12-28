/**
 * @file   StaConfigMap.h
 * @brief  iSTA configuration map from a JSON file or a key/value dict
 *
 * Shared by ecc_py's init_sta and the native placement timing session.
 */

#pragma once

#include <any>
#include <map>
#include <string>

namespace python_interface {

/// Read the "STA" section of a JSON config into config_map. False if the file cannot be opened.
bool initStaConfigMapByJSON(const std::string& config, std::map<std::string, std::any>& config_map);
/// Overlay the non-empty entries of config_dict onto config_map.
void initStaConfigMapByDict(std::map<std::string, std::string>& config_dict, std::map<std::string, std::any>& config_map);

}  // namespace python_interface
