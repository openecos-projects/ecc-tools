// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <cstdint>
#include <vector>

#include "library/ViaPlacement.h"
#include "library/LibraryTypes.h"
#include "tech/layer/LayerGeometry.h"

namespace eccdb {

// One LEF PORT is a physical connection group below a logical master term:
//   PORT
//     [CLASS {NONE | CORE | BUMP} ;]
//     {LAYER layerName ; [WIDTH width ;] RECT ... ; ... | VIA ... ;} ...
//   END
enum class LibraryMasterPortClass : uint8_t
{
  kNone = 0,
  kCore,
  kBump
};

// One complete LEF PORT and the only payload component on its entity. The
// owner term is maintained by LibraryMasterPortStorage.
struct LibraryMasterPort
{
  LibraryMasterPortClass port_class = LibraryMasterPortClass::kNone;
  std::vector<LayerGeometry> layer_clauses;
  std::vector<LibraryViaPlacement> vias;

  // Storage-managed reverse link to the logical PIN that owns this PORT.
  LibraryMasterTermId term;
};

}  // namespace eccdb
