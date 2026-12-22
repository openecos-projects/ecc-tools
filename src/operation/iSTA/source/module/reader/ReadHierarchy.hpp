// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

namespace idb::verilog {
struct VerilogImportPlan;
}

namespace ista {
class Network;
void linkHierarchy(Network& network, const idb::verilog::VerilogImportPlan& plan);
}  // namespace ista
