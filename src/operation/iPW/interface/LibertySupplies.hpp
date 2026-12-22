// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

namespace eccdb {
class LibCell;
}
namespace ipw {
class TimingCell;
void wrapLibertySupplies(TimingCell& cell, eccdb::LibCell& raw_cell);
void normalizeLibertyPowerTables(TimingCell& cell);
}  // namespace ipw
