// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <cstdint>

#include "common/EnttId.h"

namespace eccdb {

// Raw entity handle shared by every object in the technology registry.
enum class TechEntity : uint32_t
{
};

struct TechRoot;
struct TechLayerInfo;
struct TechRoutingLayer;
struct TechCutLayer;
struct TechImplantLayer;
struct TechMastersliceLayer;
struct TechOverlapLayer;
struct TechViaMaster;
struct TechViaRule;
struct TechViaRuleGenerate;
struct TechNonDefaultRule;

using TechRootId = EnttId<TechEntity, TechRoot>;
using TechLayerId = EnttId<TechEntity, TechLayerInfo>;
using TechRoutingLayerId = EnttId<TechEntity, TechRoutingLayer>;
using TechCutLayerId = EnttId<TechEntity, TechCutLayer>;
using TechImplantLayerId = EnttId<TechEntity, TechImplantLayer>;
using TechMastersliceLayerId = EnttId<TechEntity, TechMastersliceLayer>;
using TechOverlapLayerId = EnttId<TechEntity, TechOverlapLayer>;
using TechViaMasterId = EnttId<TechEntity, TechViaMaster>;
using TechViaRuleId = EnttId<TechEntity, TechViaRule>;
using TechViaRuleGenerateId = EnttId<TechEntity, TechViaRuleGenerate>;
using TechNonDefaultRuleId = EnttId<TechEntity, TechNonDefaultRule>;

}  // namespace eccdb
