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
// WHETHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "Database.hpp"
namespace ista {
// Owns no graph data. Keeps the existing vertex DFS and FIFO order.
class GraphOrderBuilder
{
 public:
  explicit GraphOrderBuilder(Database& database) : _database(database), _graph(database.graph()) {}
  void build();

 private:
  Database& _database;
  Graph& _graph;
  void cutLoops();
  // Vertices that carry a clock to a sequential or clock-gating cell.
  std::vector<char> findClockTree();
  bool isRegisterClockPin(const std::string& pin_name, bool include_clock_gating);
  bool isClockGateEnable(const Arc& arc, const std::vector<char>& clock_tree) const;
  bool isLatchData(const Arc& arc) const;
  void sortVertices();
  void checkComplete();
};
}  // namespace ista
