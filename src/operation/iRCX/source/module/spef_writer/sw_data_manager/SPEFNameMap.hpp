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

#include <optional>

#include "Direction.hpp"
#include "RCXHeader.hpp"

namespace ircx {

class SPEFNameMap
{
 public:
  struct Port
  {
    std::string name;
    Direction direction;
  };

  SPEFNameMap() = default;
  ~SPEFNameMap() = default;

  int32_t addNet(const std::string& name) { return addEntry(name, _net_name_to_idx_map, _idx_to_net_name_map); }

  int32_t addPort(const std::string& name, Direction direction)
  {
    return addEntry(name, _port_name_to_idx_map, _idx_to_port_map, direction);
  }

  int32_t addInstance(const std::string& name)
  {
    return addEntry(name, _instance_name_to_idx_map, _idx_to_instance_name_map);
  }

  std::optional<int32_t> findNetIdx(const std::string& name) const { return findIdx(_net_name_to_idx_map, name); }
  std::optional<int32_t> findPortIdx(const std::string& name) const { return findIdx(_port_name_to_idx_map, name); }
  std::optional<int32_t> findInstanceIdx(const std::string& name) const
  {
    return findIdx(_instance_name_to_idx_map, name);
  }

  Direction getPortDirection(int32_t port_idx) const
  {
    const auto it = _idx_to_port_map.find(port_idx);
    return it == _idx_to_port_map.end() ? Direction::kNone : it->second.direction;
  }

  bool empty() const
  {
    return _idx_to_port_map.empty() && _idx_to_instance_name_map.empty() && _idx_to_net_name_map.empty();
  }

  bool hasPorts() const { return !_idx_to_port_map.empty(); }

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
