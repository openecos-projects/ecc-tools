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

#include <map>
#include <string>
#include <vector>

#include "Direction.hpp"
#include "PGSegment.hpp"
#include "PlanarCoord.hpp"

namespace idb {
class IdbLefService;
}

namespace ifp {

bool check(bool condition, const std::string& message);
void addLayer(std::string name, int32_t order, Direction direction);
void addConnect(std::string first_layer, std::string second_layer);
void initFixture(const std::string& directory);
void addLine(std::string net, std::string layer, PGSegmentType type, int32_t x1, int32_t y1, int32_t x2, int32_t y2, int32_t width = 200);
void addVia(std::string net, std::string bottom_layer, std::string top_layer, int32_t x, int32_t y, int32_t width, int32_t height);
bool hasVia(std::string net, std::string bottom_layer, std::string top_layer, int32_t x, int32_t y);
bool hasVerticalSegmentSpanning(const std::string& layer, int32_t x, int32_t y1, int32_t y2);
bool hasVerticalSegmentSpanning(const std::string& net, const std::string& layer, int32_t x, int32_t y1, int32_t y2);
bool hasHorizontalSegmentSpanning(const std::string& layer, int32_t y, int32_t x1, int32_t x2);
bool checkPowerFile(const std::string& directory, const std::map<std::string, std::vector<PlanarCoord>>& expected, const std::string& bottom_layer = "M10",
                    const std::string& top_layer = "M2");
void initPlacementHaloFixture(const std::string& directory);
void addPlacementHaloMacro(int32_t llx, int32_t lly, int32_t urx, int32_t ury, int32_t placement_halo, int32_t routing_halo);
void initRepairReviewFixture(const std::string& directory);
void initFloatingRailFixture(const std::string& directory, int32_t rail_width);
void addIDBViaRule(idb::IdbLefService& lef, std::string bottom_name, std::string cut_name, std::string top_name);

bool testPDNMesh(const std::string& directory);
bool testPDNRepair(const std::string& directory);
bool testPDNVias(const std::string& directory);
bool testPDNViaExport(const std::string& directory);
bool testIOCore(const std::string& directory);
bool testIOCoreMacroPerimeterChannel(const std::string& directory);
bool testPDNRing(const std::string& directory);

}  // namespace ifp
