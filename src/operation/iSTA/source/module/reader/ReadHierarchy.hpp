// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

namespace eccdb::verilog {
struct VerilogImportPlan;
}

namespace ista {
class Network;
void linkHierarchy(Network& network, const eccdb::verilog::VerilogImportPlan& plan);
}  // namespace ista
