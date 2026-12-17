// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the License at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <cctype>
#include <optional>
#include <string_view>

#include "Direction.hpp"
#include "RCXHeader.hpp"

namespace ircx {

class SPEFNameMap
{
 public:
  struct Port
  {
    std::optional<int32_t> index;
    std::string name;
    Direction direction = Direction::kNone;
  };

  SPEFNameMap() = default;
  ~SPEFNameMap() = default;

  // The SPEF reader strips a backslash before an identifier character inside
  // *NAME_MAP values, whereas direct names keep it as a literal backslash.
  static bool canMapName(std::string_view name)
  {
    if (name.empty()) {
      return false;
    }
    for (std::size_t i = 0; i < name.size(); ++i) {
      if (name[i] == '\\' && i + 1 < name.size()) {
        const unsigned char next = static_cast<unsigned char>(name[++i]);
        if (std::isalnum(next) != 0 || next == '_') {
          return false;
        }
      }
    }
    return true;
  }

  std::optional<int32_t> addNet(const std::string& name)
  {
    if (!canMapName(name)) {
      return std::nullopt;
    }
    return addEntry(name, _net_name_to_idx_map, _idx_to_net_name_map);
  }

  std::optional<int32_t> addPort(const std::string& name, Direction direction)
  {
    if (name.empty()) {
      return std::nullopt;
    }
    const auto [it, inserted] = _port_name_to_entry_idx.try_emplace(name, _ports.size());
    if (!inserted) {
      return _ports[it->second].index;
    }
    std::optional<int32_t> mapped_idx;
    if (canMapName(name)) {
      mapped_idx = _next_idx++;
      _port_name_to_idx_map.emplace(name, *mapped_idx);
      _idx_to_port_map.emplace(*mapped_idx, Port{mapped_idx, name, direction});
    }
    _ports.push_back(Port{mapped_idx, name, direction});
    return mapped_idx;
  }

  std::optional<int32_t> addInstance(const std::string& name)
  {
    if (!canMapName(name)) {
      return std::nullopt;
    }
    return addEntry(name, _instance_name_to_idx_map, _idx_to_instance_name_map);
  }

  std::optional<int32_t> findNetIdx(const std::string& name) const { return findIdx(_net_name_to_idx_map, name); }
  std::optional<int32_t> findPortIdx(const std::string& name) const { return findIdx(_port_name_to_idx_map, name); }
  std::optional<int32_t> findInstanceIdx(const std::string& name) const
  {
    return findIdx(_instance_name_to_idx_map, name);
  }

  bool hasPort(const std::string& name) const { return _port_name_to_entry_idx.contains(name); }

  std::optional<Direction> findPortDirection(const std::string& name) const
  {
    const auto it = _port_name_to_entry_idx.find(name);
    if (it == _port_name_to_entry_idx.end()) {
      return std::nullopt;
    }
    return _ports[it->second].direction;
  }

  bool empty() const
  {
    return _idx_to_port_map.empty() && _idx_to_instance_name_map.empty() && _idx_to_net_name_map.empty();
  }

  bool hasPorts() const { return !_ports.empty(); }

  const std::vector<Port>& get_ports() const { return _ports; }
  const std::map<int32_t, std::string>& get_idx_to_net_name_map() const { return _idx_to_net_name_map; }
  const std::map<int32_t, Port>& get_idx_to_port_map() const { return _idx_to_port_map; }
  const std::map<int32_t, std::string>& get_idx_to_instance_name_map() const { return _idx_to_instance_name_map; }

 private:
  template <typename EntryMap, typename... ExtraArgs>
  int32_t addEntry(const std::string& name, std::unordered_map<std::string, int32_t>& index_map, EntryMap& entry_map,
                   ExtraArgs&&... extra_args)
  {
    const auto [it, inserted] = index_map.try_emplace(name, _next_idx);
    if (inserted) {
      entry_map.try_emplace(_next_idx, name, std::forward<ExtraArgs>(extra_args)...);
      ++_next_idx;
    }
    return it->second;
  }

  static std::optional<int32_t> findIdx(const std::unordered_map<std::string, int32_t>& index_map,
                                        const std::string& name)
  {
    const auto it = index_map.find(name);
    if (it == index_map.end()) {
      return std::nullopt;
    }
    return it->second;
  }

  std::unordered_map<std::string, int32_t> _net_name_to_idx_map;
  std::unordered_map<std::string, int32_t> _port_name_to_idx_map;
  std::unordered_map<std::string, std::size_t> _port_name_to_entry_idx;
  std::unordered_map<std::string, int32_t> _instance_name_to_idx_map;
  std::vector<Port> _ports;
  std::map<int32_t, std::string> _idx_to_net_name_map;
  std::map<int32_t, Port> _idx_to_port_map;
  std::map<int32_t, std::string> _idx_to_instance_name_map;
  int32_t _next_idx = 1;
};

}  // namespace ircx
