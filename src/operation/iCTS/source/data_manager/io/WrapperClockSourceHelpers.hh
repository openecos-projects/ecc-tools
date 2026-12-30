// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

namespace eccdb {
class LibCell;
}

namespace icts::clock_source {
auto sameIntegratedGateBehavior(eccdb::LibCell& current, eccdb::LibCell& candidate) -> bool;
}  // namespace icts::clock_source
