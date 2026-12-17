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
#include <memory>
namespace icts {
class DataManager;
class Design;
class ClockLayout;
// The best accepted depth and the last under-compensated depth can differ.
class GatedBranchSearch
{
 public:
  GatedBranchSearch(int limit, double initial, double target);
  auto nextDepth() const -> int { return _depth; }
  auto observe(double skew, bool safe, bool overshot) -> bool;

 private:
  int _depth = 1;
  int _lower = 0;
  int _upper;
  double _lower_skew;
  double _best;
  double _target;
};

auto balanceGatedBranches(DataManager& dm, std::unique_ptr<Design>& design, ClockLayout& layout) -> void;
}  // namespace icts
