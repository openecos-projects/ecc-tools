// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <span>
#include <string_view>

#include "common/GeometryTypes.h"

namespace eccdb {

void validateDesignOrthogonalBoundary(std::span<const Point> boundary, std::string_view object_name);
}  // namespace eccdb
