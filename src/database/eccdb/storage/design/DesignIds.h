// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include "common/EnttId.h"
#include "design/schema/DesignEntitySchema.h"

namespace eccdb {

struct DesignRoot;
struct DesignRow;
struct DesignTrackGrid;
struct DesignGCellGrid;
struct DesignInstance;
struct DesignInstanceTerm;
struct DesignInstanceTerms;
struct DesignBlockTerm;
struct DesignBlockPin;
struct DesignNet;
struct DesignWire;
struct DesignVia;
struct DesignNonDefaultRule;
struct DesignRegion;
struct DesignGroup;
struct DesignBlockage;
struct DesignFill;

using DesignRootId = EnttId<DesignEntity, DesignRoot>;
using DesignRowId = EnttId<DesignEntity, DesignRow>;
using DesignTrackGridId = EnttId<DesignEntity, DesignTrackGrid>;
using DesignGCellGridId = EnttId<DesignEntity, DesignGCellGrid>;
using DesignInstanceId = EnttId<DesignEntity, DesignInstance>;
using DesignInstanceTermId = EnttId<DesignEntity, DesignInstanceTerm>;
// A logical block term owns an ordered list of physical block pins.
using DesignBlockTermId = EnttId<DesignEntity, DesignBlockTerm>;
using DesignBlockPinId = EnttId<DesignEntity, DesignBlockPin>;
using DesignNetId = EnttId<DesignEntity, DesignNet>;
using DesignWireId = EnttId<DesignEntity, DesignWire>;
using DesignViaId = EnttId<DesignEntity, DesignVia>;
using DesignNonDefaultRuleId = EnttId<DesignEntity, DesignNonDefaultRule>;
using DesignRegionId = EnttId<DesignEntity, DesignRegion>;
using DesignGroupId = EnttId<DesignEntity, DesignGroup>;
using DesignBlockageId = EnttId<DesignEntity, DesignBlockage>;
using DesignFillId = EnttId<DesignEntity, DesignFill>;

}  // namespace eccdb
