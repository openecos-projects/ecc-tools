// SPDX-License-Identifier: MulanPSL-2.0
#include "DFConfig.hpp"

#include <cctype>
#include <filesystem>
#include <sstream>

#include "Logger.hpp"

namespace imj {
namespace {

bool parsePGConnections(DFConfig& df_config, std::string pg_connect_list_string)
{
  std::map<std::string, std::string> child_net_name_to_top_net_name_map;
  int32_t string_size = static_cast<int32_t>(pg_connect_list_string.size());
  int32_t begin_idx = 0;
  int32_t end_idx = string_size - 1;
  while (begin_idx < string_size && std::isspace(static_cast<unsigned char>(pg_connect_list_string[begin_idx]))) {
    begin_idx++;
  }
  while (end_idx >= begin_idx && std::isspace(static_cast<unsigned char>(pg_connect_list_string[end_idx]))) {
    end_idx--;
  }
  if (begin_idx > end_idx) {
    return true;
  }
  if (pg_connect_list_string[begin_idx] == '{') {
    int32_t brace_depth = 0;
    int32_t outer_end_idx = -1;
    for (int32_t idx = begin_idx; idx <= end_idx; idx++) {
      if (pg_connect_list_string[idx] == '{') {
        brace_depth++;
      } else if (pg_connect_list_string[idx] == '}') {
        brace_depth--;
        if (brace_depth == 0) {
          outer_end_idx = idx;
          break;
        }
      }
      if (brace_depth < 0) {
        MJLOG.error(Loc::current(), "The -pg_connect option has unmatched braces.");
        return false;
      }
    }
    if (brace_depth != 0) {
      MJLOG.error(Loc::current(), "The -pg_connect option has unmatched braces.");
      return false;
    }
    if (outer_end_idx == end_idx) {
      pg_connect_list_string = pg_connect_list_string.substr(begin_idx + 1, end_idx - begin_idx - 1);
      string_size = static_cast<int32_t>(pg_connect_list_string.size());
    }
  }

  int32_t string_idx = 0;
  while (string_idx < string_size) {
    while (string_idx < string_size && std::isspace(static_cast<unsigned char>(pg_connect_list_string[string_idx]))) {
      string_idx++;
    }
    if (string_idx == string_size) {
      break;
    }

    std::string pg_connect_string;
    if (pg_connect_list_string[string_idx] == '{') {
      int32_t begin_idx = ++string_idx;
      int32_t brace_depth = 1;
      while (string_idx < string_size && brace_depth > 0) {
        if (pg_connect_list_string[string_idx] == '{') {
          brace_depth++;
        } else if (pg_connect_list_string[string_idx] == '}') {
          brace_depth--;
        }
        string_idx++;
      }
      if (brace_depth != 0) {
        MJLOG.error(Loc::current(), "The -pg_connect option has unmatched braces.");
        return false;
      }
      pg_connect_string = pg_connect_list_string.substr(begin_idx, string_idx - begin_idx - 1);
    } else {
      pg_connect_string = pg_connect_list_string.substr(string_idx);
      string_idx = string_size;
    }

    std::istringstream pg_connect_stream(pg_connect_string);
    std::vector<std::string> pg_net_name_list;
    std::string pg_net_name;
    while (pg_connect_stream >> pg_net_name) {
      if (pg_net_name.find('{') != std::string::npos || pg_net_name.find('}') != std::string::npos) {
        MJLOG.error(Loc::current(), "The -pg_connect option has invalid nested braces.");
        return false;
      }
      pg_net_name_list.push_back(pg_net_name);
    }
    if (pg_net_name_list.size() < 2) {
      MJLOG.error(Loc::current(), "Each -pg_connect group must contain one top net and at least one child net.");
      return false;
    }

    DFPGConnect pg_connect;
    pg_connect.set_top_net_name(pg_net_name_list.front());
    for (int32_t pg_net_idx = 1; pg_net_idx < static_cast<int32_t>(pg_net_name_list.size()); pg_net_idx++) {
      std::string& child_net_name = pg_net_name_list[pg_net_idx];
      std::map<std::string, std::string>::iterator child_net_iter = child_net_name_to_top_net_name_map.find(child_net_name);
      if (child_net_iter != child_net_name_to_top_net_name_map.end() && child_net_iter->second != pg_connect.get_top_net_name()) {
        MJLOG.error(Loc::current(), "The child PG net maps to multiple top nets: ", child_net_name);
        return false;
      }
      child_net_name_to_top_net_name_map[child_net_name] = pg_connect.get_top_net_name();
      pg_connect.get_child_net_name_list().push_back(child_net_name);
    }
    df_config.get_pg_connect_list().push_back(pg_connect);
  }
  return true;
}

}  // namespace

bool readFlattenDefConfig(DFConfig& df_config, const std::map<std::string, std::any>& config_map)
{
  auto config_iter = config_map.find("-hierarchy");
  if (config_iter == config_map.end()) {
    MJLOG.error(Loc::current(), "The -hierarchy option is required.");
    return false;
  }
  const std::string* hierarchy_def_path_list_ptr = std::any_cast<std::string>(&config_iter->second);
  if (hierarchy_def_path_list_ptr == nullptr || hierarchy_def_path_list_ptr->empty()) {
    MJLOG.error(Loc::current(), "The -hierarchy option is empty.");
    return false;
  }

  std::istringstream hierarchy_def_path_stream(*hierarchy_def_path_list_ptr);
  std::string hierarchy_def_path;
  while (hierarchy_def_path_stream >> hierarchy_def_path) {
    std::filesystem::path def_path = std::filesystem::absolute(hierarchy_def_path).lexically_normal();
    if (!std::filesystem::exists(def_path)) {
      MJLOG.error(Loc::current(), "Cannot find hierarchy DEF file: ", def_path.string());
      return false;
    }
    df_config.get_hierarchy_def_path_list().push_back(def_path.string());
  }
  if (df_config.get_hierarchy_def_path_list().empty()) {
    MJLOG.error(Loc::current(), "The -hierarchy option must contain at least one DEF path.");
    return false;
  }

  config_iter = config_map.find("-pg_connect");
  if (config_iter != config_map.end()) {
    const std::string* pg_connect_list_string_ptr = std::any_cast<std::string>(&config_iter->second);
    if (pg_connect_list_string_ptr == nullptr || !parsePGConnections(df_config, *pg_connect_list_string_ptr)) {
      return false;
    }
  }

  return true;
}

}  // namespace imj
