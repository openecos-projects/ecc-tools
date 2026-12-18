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

#include <pybind11/pybind11.h>
#include <tcl_util.h>

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace python_interface {

void registerFastEgr(pybind11::module_& m);
void registerExactEgr(pybind11::module_& m);
bool initRT(const std::optional<std::filesystem::path>& config, std::map<std::string, std::string>& config_dict);
bool runERT(const std::optional<std::filesystem::path>& config, const pybind11::dict& config_dict);
bool runRT();
std::string checkGlobalRouteRegion(const std::array<int32_t, 4>& bbox);
std::string checkGlobalRouteRegions(const std::vector<std::array<int32_t, 4>>& bboxes, bool export_overflow_maps = false);
bool destroyRT();

}  // namespace python_interface
