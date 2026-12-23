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
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <tuple>

#include "FPHeader.hpp"
#include "PGLayerPair.hpp"

namespace ifp {

struct IOPowerLocation
{
  std::string net_name;
  std::string layer_name;
  int32_t layer_order;
  int32_t x;
  int32_t y;
  int64_t center_distance;

  bool preferredTo(const IOPowerLocation& other) const
  {
    if (layer_order != other.layer_order) return layer_order > other.layer_order;
    return std::tie(center_distance, x, y) < std::tie(other.center_distance, other.x, other.y);
  }
};

struct DedicatedPGConnection
{
  int32_t net_idx = -1;
  std::string net_name;
  std::string pad_instance;
  std::string pad_pin;
  std::string macro_instance;
  std::string macro_pin;
};

class PGModel
{
 public:
  PGModel() = default;
  ~PGModel() = default;
  // getter
  std::string& get_default_power_net_name() { return _default_power_net_name; }
  std::string& get_default_ground_net_name() { return _default_ground_net_name; }
  std::set<std::string>& get_via_key_set() { return _via_key_set; }
  PGLayerPair& get_power_layer_pair() { return _power_layer_pair; }
  std::map<std::string, IOPowerLocation>& get_io_power_locations() { return _io_power_locations; }
  std::map<std::string, std::set<std::pair<int32_t, int32_t>>>& get_power_net_coord_map() { return _power_net_coord_map; }
  std::vector<DedicatedPGConnection>& get_dedicated_pg_connections() { return _dedicated_pg_connections; }

  // const getter
  const std::string& get_default_power_net_name() const { return _default_power_net_name; }
  const std::string& get_default_ground_net_name() const { return _default_ground_net_name; }
  const std::set<std::string>& get_via_key_set() const { return _via_key_set; }
  const PGLayerPair& get_power_layer_pair() const { return _power_layer_pair; }
  const std::map<std::string, std::set<std::pair<int32_t, int32_t>>>& get_power_net_coord_map() const { return _power_net_coord_map; }
  const std::vector<DedicatedPGConnection>& get_dedicated_pg_connections() const { return _dedicated_pg_connections; }
  bool isDedicatedPGNet(int32_t net_idx) const { return _dedicated_pg_net_indices.contains(net_idx); }
  void addDedicatedPGConnection(DedicatedPGConnection connection)
  {
    _dedicated_pg_net_indices.insert(connection.net_idx);
    _dedicated_pg_connections.push_back(std::move(connection));
  }
  void clearDedicatedPGConnections()
  {
    _dedicated_pg_connections.clear();
    _dedicated_pg_net_indices.clear();
  }

  // setter
  void set_default_power_net_name(std::string default_power_net_name) { _default_power_net_name = default_power_net_name; }
  void set_default_ground_net_name(std::string default_ground_net_name) { _default_ground_net_name = default_ground_net_name; }

  // function

 private:
  std::string _default_power_net_name;
  std::string _default_ground_net_name;
  std::set<std::string> _via_key_set;
  PGLayerPair _power_layer_pair;
  std::map<std::string, IOPowerLocation> _io_power_locations;
  std::map<std::string, std::set<std::pair<int32_t, int32_t>>> _power_net_coord_map;
  std::vector<DedicatedPGConnection> _dedicated_pg_connections;
  std::set<int32_t> _dedicated_pg_net_indices;
};

}  // namespace ifp
