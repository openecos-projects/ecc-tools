// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include "MJDesignSource.hpp"

namespace eccdb {
class DatabaseContext;

namespace adapters {
bool repairMjAntenna(DatabaseContext& context, imj::MJConfigMap& config);
}
}  // namespace eccdb
