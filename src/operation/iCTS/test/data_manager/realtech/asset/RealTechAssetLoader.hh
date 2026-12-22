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
/**
 * @file RealTechAssetLoader.hh
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-04-11
 * @brief Asset probing and environment bootstrap for real-tech tests.
 */

#pragma once

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "data_manager/realtech/setup/RealTechDesignSetup.hh"

namespace icts {
class CtsDesignSource;
}

namespace icts_test::data_manager::realtech::asset {

struct LoadPin
{
  std::string name;
  std::string instance;
  std::string master;
  int x;
  int y;
  bool input;
};

struct LoadNet
{
  std::string name;
  bool clock;
  std::vector<LoadPin> pins;
};

auto LoadedNets() -> const std::vector<LoadNet>&;
auto LoadedSource() -> std::shared_ptr<icts::CtsDesignSource>;
auto BuildRealTechSetupState() -> RealTechSetupState;
auto TryFindRepresentativeRealPinCapProbe() -> std::optional<RealPinCapProbe>;

}  // namespace icts_test::data_manager::realtech::asset
