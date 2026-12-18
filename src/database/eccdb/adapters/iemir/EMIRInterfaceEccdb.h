// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#pragma once

#include "Design.hpp"

namespace eccdb {
class DatabaseContext;
}

namespace eccdb::adapters {

[[nodiscard]] iemir::Design extractEmirDesign(DatabaseContext& context, bool include_top_def_sources);

}  // namespace eccdb::adapters
