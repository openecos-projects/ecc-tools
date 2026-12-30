// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <span>

#include "library/ViaPlacement.h"

namespace eccdb {

class TechRegistry;
struct PlanarGeometry;

void validateLibraryViaPlacements(const TechRegistry& tech_registry, std::span<const LibraryViaPlacement> placements);
void validateLibraryLayerGeometry(const TechRegistry& tech_registry, TechLayerId layer, const PlanarGeometry& geometry);

}  // namespace eccdb
