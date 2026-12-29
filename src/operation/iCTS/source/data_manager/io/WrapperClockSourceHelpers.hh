// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

namespace idb {
class LibCell;
}

namespace icts::clock_source {
auto sameIntegratedGateBehavior(idb::LibCell& current, idb::LibCell& candidate) -> bool;
}  // namespace icts::clock_source
