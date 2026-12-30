// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include "PatternCapConfig.hpp"
#include "RCXHeader.hpp"

namespace ircx {

class Corner
{
 public:
  Corner() = default;
  ~Corner() = default;
  // getter
  std::string& get_corner_name() { return _corner_name; }
  const std::string& get_corner_name() const { return _corner_name; }
  std::vector<double>& get_tmpr_list() { return _tmpr_list; }
  const std::vector<double>& get_tmpr_list() const { return _tmpr_list; }
  std::string& get_process_file_path() { return _process_file_path; }
  const std::string& get_process_file_path() const { return _process_file_path; }
  std::string& get_captab_file_path() { return _captab_file_path; }
  const std::string& get_captab_file_path() const { return _captab_file_path; }
  PatternCapConfig& get_pattern_cap_config() { return _pattern_cap_config; }
  const PatternCapConfig& get_pattern_cap_config() const { return _pattern_cap_config; }
  // setter
  void set_corner_name(const std::string& corner_name) { _corner_name = corner_name; }
  void set_tmpr_list(const std::vector<double>& tmpr_list) { _tmpr_list = tmpr_list; }
  void set_process_file_path(const std::string& process_file_path) { _process_file_path = process_file_path; }
  void set_captab_file_path(const std::string& captab_file_path) { _captab_file_path = captab_file_path; }
  void set_pattern_cap_config(const PatternCapConfig& pattern_cap_config) { _pattern_cap_config = pattern_cap_config; }
  // function

 private:
  std::string _corner_name;
  std::vector<double> _tmpr_list;
  std::string _process_file_path;
  std::string _captab_file_path;
  PatternCapConfig _pattern_cap_config;
};

}  // namespace ircx
